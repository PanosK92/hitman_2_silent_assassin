#include "release.h"
#include "threads.h"
#include "frame_stats.h"
#include "imports.h"
#include "memory.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <windows.h>

namespace
{
struct Object
{
    enum class Kind
    {
        event,
        mutex,
        thread,
    };
    Kind kind = Kind::event;
    bool manual = false;
    bool signalled = false;
    // Mutex.
    uint32_t owner = 0;
    uint32_t depth = 0;
    // Thread.
    uint32_t id = 0;
    uint32_t exit_code = STILL_ACTIVE;
    int suspended = 0;
};

struct Thread_state
{
    Cpu* cpu = nullptr;
    uint32_t id = 0;
    uint32_t last_error = 0;
    uint32_t blocks_left = 4096;
    bool sound_thread = false;
    bool file_reader = false;
    uint64_t refill_deadline = 0;
    uint32_t tls[tls_slot_count] = {};
};
thread_local Thread_state self;

// The guest lock hands over in arrival order, so a busy thread cannot starve the others.
std::mutex turn_lock;
std::condition_variable turn_signal;
uint64_t next_ticket = 0;
uint64_t serving = 0;
std::atomic<uint32_t> waiting = 0;
std::atomic<uint64_t> decoder_deadline = 0;

void guest_lock_take(bool resume = false)
{
    std::unique_lock<std::mutex> hold(turn_lock);
    const uint64_t ticket = next_ticket++;
    // A music refill decodes 131072 bytes (743 ms at 44.1 kHz stereo).
    // When yielding inside the decoder, prefer to resume during GPU recording.
    // Limit each deferral to 4.5 ms and stop deferring after 60 ms, even
    // during loading or when there are no pictures to submit.
    if (resume && self.sound_thread && self.cpu->eip - 0x618000u < 0x10000u)
        decoder_deadline = std::min<uint64_t>(self.refill_deadline, SDL_GetTicksNS() + 4500000);
    ++waiting;
    turn_signal.wait(hold, [&] { return serving == ticket; });
    --waiting;
    if (self.sound_thread)
    {
        decoder_deadline = 0;
        if (!resume)
            self.refill_deadline = SDL_GetTicksNS() + 60000000;
    }
    frame_stats_wait(false);
}

void guest_lock_release(bool idle = true)
{
    if (idle)
        frame_stats_wait(true);
    {
        std::lock_guard<std::mutex> hold(turn_lock);
        ++serving;
    }
    turn_signal.notify_all();
}

std::mutex object_lock;
std::condition_variable object_signal;
std::map<uint32_t, std::shared_ptr<Object>> objects;
std::map<std::string, uint32_t> named_mutexes;
uint32_t next_object = 0x00100000;
uint32_t next_thread_id = 0x104;
bool tls_used[tls_slot_count];

uint32_t object_add(std::shared_ptr<Object> object)
{
    std::lock_guard<std::mutex> hold(object_lock);
    const uint32_t handle = next_object;
    next_object += 4;
    objects[handle] = std::move(object);
    return handle;
}

std::shared_ptr<Object> object_of(uint32_t handle)
{
    std::lock_guard<std::mutex> hold(object_lock);
    auto found = objects.find(handle);
    return found == objects.end() ? nullptr : found->second;
}

// With object_lock held: whether the calling thread's wait on the object is satisfied, taking it if so.
bool object_take(Object& object)
{
    if (object.kind == Object::Kind::mutex)
    {
        if (object.owner && object.owner != self.id)
            return false;
        object.owner = self.id;
        ++object.depth;
        return true;
    }
    if (!object.signalled)
        return false;
    if (object.kind == Object::Kind::event && !object.manual)
        object.signalled = false;
    return true;
}

// A thread environment block and stack for a new guest thread.
void set_up_stack(Cpu& c, uint32_t teb, uint32_t bottom, uint32_t top)
{
    memory_commit(teb, 0x2000);
    memory_commit(bottom, top - bottom);
    c.wr32(teb + 0x00, 0xffffffffu);
    c.wr32(teb + 0x04, top);
    c.wr32(teb + 0x08, bottom);
    c.wr32(teb + 0x18, teb);
    c.wr32(teb + 0x20, 0x100);
    c.wr32(teb + 0x24, self.id);
    c.wr32(teb + 0x30, teb_address + 0x1000);
    c.fs_base = teb;
    c.r[4] = top - 0x100;
}

void run_thread(std::shared_ptr<Object> object, uint32_t start, uint32_t parameter, uint32_t stack_size)
{
    {
        std::unique_lock<std::mutex> hold(object_lock);
        object_signal.wait(hold, [&] { return object->suspended == 0 || game->quit; });
    }
    Cpu c;
    c.mem = game->c.mem;
    self = {};
    self.cpu = &c;
    self.id = object->id;
    self.sound_thread = start == 0x5ea7d0;
    self.file_reader = start == 0x5f9e20;
    guest_lock_take();
    uint32_t code = 0;
    uint32_t region = 0;
    if (!game->quit)
    {
        try
        {
            const uint32_t stack = std::max<uint32_t>((stack_size + 0xffff) & ~0xffffu, 0x100000);
            region = region_reserve(stack + 0x10000, 0);
            if (!region)
                fatal("No address space for a guest thread's stack");
            set_up_stack(c, region, region + 0x10000, region + 0x10000 + stack);
            code = call_guest(start, {parameter}, true);
        }
        catch (const Thread_exit& request)
        {
            code = request.code;
        }
        catch (const Exit_request& request)
        {
            log_line("The game exited with code %u from thread 0x%x", request.code, self.id);
            game->quit = true;
        }
        catch (const std::exception& e)
        {
            log_line("The game stopped in thread 0x%x: %s", self.id, e.what());
            hitman::crash_context("Guest worker stopped");
            hitman::write_crash_report(std::string(e.what()) + "\n");
            game->quit = true;
        }
    }
    if (region)
        region_release(region);
    {
        std::lock_guard<std::mutex> hold(object_lock);
        object->exit_code = code;
        object->signalled = true;
    }
    object_signal.notify_all();
    guest_lock_release();
}

uint32_t wait(uint32_t handle, uint32_t timeout)
{
    // Windows fails a wait on no handle; the sound code makes one when it has no device.
    if (!handle)
        return WAIT_FAILED;
    std::shared_ptr<Object> object = object_of(handle);
    if (!object)
        fatal("Waiting on handle 0x%x has no native implementation yet", handle);
    {
        std::lock_guard<std::mutex> hold(object_lock);
        if (object_take(*object))
            return WAIT_OBJECT_0;
    }
    if (!timeout)
        return WAIT_TIMEOUT;
    bool taken = false;
    {
        Guest_unlocked unlocked;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout);
        std::unique_lock<std::mutex> hold(object_lock);
        while (!(taken = object_take(*object)) && !game->quit)
        {
            if (timeout == INFINITE)
                object_signal.wait_for(hold, std::chrono::milliseconds(100));
            else if (object_signal.wait_until(hold, deadline) == std::cv_status::timeout)
            {
                taken = object_take(*object);
                break;
            }
        }
    }
    if (game->quit)
        throw Thread_exit{0};
    return taken ? WAIT_OBJECT_0 : WAIT_TIMEOUT;
}

uint32_t WaitForSingleObject(Cpu& c)
{
    return ret_stdcall(c, wait(arg(c, 0), arg(c, 1)), 2);
}

uint32_t CreateEventA(Cpu& c)
{
    auto object = std::make_shared<Object>();
    object->manual = arg(c, 1) != 0;
    object->signalled = arg(c, 2) != 0;
    return ret_stdcall(c, object_add(object), 4);
}

uint32_t set_event(Cpu& c, bool signalled)
{
    std::shared_ptr<Object> object = object_of(arg(c, 0));
    if (!object || object->kind != Object::Kind::event)
    {
        self.last_error = ERROR_INVALID_HANDLE;
        return ret_stdcall(c, 0, 1);
    }
    {
        std::lock_guard<std::mutex> hold(object_lock);
        object->signalled = signalled;
    }
    object_signal.notify_all();
    return ret_stdcall(c, 1, 1);
}

uint32_t SetEvent(Cpu& c)
{
    return set_event(c, true);
}

uint32_t ResetEvent(Cpu& c)
{
    return set_event(c, false);
}

uint32_t CreateMutexA(Cpu& c)
{
    const std::string name = guest_string(arg(c, 2));
    self.last_error = 0;
    if (!name.empty())
    {
        auto found = named_mutexes.find(name);
        if (found != named_mutexes.end())
        {
            self.last_error = ERROR_ALREADY_EXISTS;
            return ret_stdcall(c, found->second, 3);
        }
    }
    auto object = std::make_shared<Object>();
    object->kind = Object::Kind::mutex;
    if (arg(c, 1))
    {
        object->owner = self.id;
        object->depth = 1;
    }
    const uint32_t handle = object_add(object);
    if (!name.empty())
        named_mutexes[name] = handle;
    return ret_stdcall(c, handle, 3);
}

uint32_t ReleaseMutex(Cpu& c)
{
    std::shared_ptr<Object> object = object_of(arg(c, 0));
    if (!object || object->kind != Object::Kind::mutex || object->owner != self.id)
    {
        self.last_error = ERROR_NOT_OWNER;
        return ret_stdcall(c, 0, 1);
    }
    {
        std::lock_guard<std::mutex> hold(object_lock);
        if (--object->depth == 0)
            object->owner = 0;
    }
    object_signal.notify_all();
    return ret_stdcall(c, 1, 1);
}

uint32_t CreateThread(Cpu& c)
{
    uint32_t id = 0;
    const uint32_t handle = thread_create(arg(c, 2), arg(c, 3), arg(c, 1), (arg(c, 4) & CREATE_SUSPENDED) != 0, id);
    if (arg(c, 5))
        c.wr32(arg(c, 5), id);
    return ret_stdcall(c, handle, 6);
}

uint32_t ExitThread(Cpu& c)
{
    throw Thread_exit{arg(c, 0)};
}

uint32_t ResumeThread(Cpu& c)
{
    std::shared_ptr<Object> object = object_of(arg(c, 0));
    if (!object || object->kind != Object::Kind::thread)
        return ret_stdcall(c, 0xffffffffu, 1);
    int previous = 0;
    {
        std::lock_guard<std::mutex> hold(object_lock);
        previous = object->suspended;
        if (object->suspended > 0)
            --object->suspended;
    }
    object_signal.notify_all();
    return ret_stdcall(c, (uint32_t)previous, 1);
}

uint32_t GetExitCodeThread(Cpu& c)
{
    std::shared_ptr<Object> object = object_of(arg(c, 0));
    if (!object || object->kind != Object::Kind::thread)
        return ret_stdcall(c, 0, 2);
    c.wr32(arg(c, 1), object->exit_code);
    return ret_stdcall(c, 1, 2);
}

// Every guest thread takes equal turns, so priorities have nothing to change.
uint32_t set_thread_priority(Cpu& c)
{
    return ret_stdcall(c, 1, 2);
}

uint32_t GetCurrentThread(Cpu& c)
{
    return ret_stdcall(c, 0xfffffffeu, 0);
}

uint32_t GetCurrentThreadId(Cpu& c)
{
    return ret_stdcall(c, self.id, 0);
}

uint32_t Sleep(Cpu& c)
{
    const uint32_t milliseconds = arg(c, 0);
    {
        Guest_unlocked unlocked;
        const uint64_t end = SDL_GetTicks() + milliseconds;
        if (!milliseconds)
            std::this_thread::yield();
        while (SDL_GetTicks() < end && !game->quit)
            SDL_Delay((uint32_t)std::min<uint64_t>(end - SDL_GetTicks(), 50));
    }
    if (game->quit)
        throw Thread_exit{0};
    return ret_stdcall(c, 0, 1);
}

// Critical sections, kept in the guest's CRITICAL_SECTION: +4 lock count, +8 recursion count, +12 owning thread.
uint32_t InitializeCriticalSection(Cpu& c)
{
    const uint32_t section = arg(c, 0);
    std::memset(c.host(section), 0, 24);
    c.wr32(section + 4, 0xffffffffu);
    return ret_stdcall(c, 0, 1);
}

uint32_t DeleteCriticalSection(Cpu& c)
{
    std::memset(c.host(arg(c, 0)), 0, 24);
    return ret_stdcall(c, 0, 1);
}

uint32_t EnterCriticalSection(Cpu& c)
{
    const uint32_t section = arg(c, 0);
    while (c.rd32(section + 12) && c.rd32(section + 12) != self.id)
    {
        {
            Guest_unlocked unlocked;
            std::unique_lock<std::mutex> hold(object_lock);
            object_signal.wait_for(hold, std::chrono::milliseconds(1));
        }
        if (game->quit)
            throw Thread_exit{0};
    }
    c.wr32(section + 4, c.rd32(section + 4) + 1);
    c.wr32(section + 8, c.rd32(section + 8) + 1);
    c.wr32(section + 12, self.id);
    return ret_stdcall(c, 0, 1);
}

uint32_t LeaveCriticalSection(Cpu& c)
{
    const uint32_t section = arg(c, 0);
    c.wr32(section + 4, c.rd32(section + 4) - 1);
    const uint32_t depth = c.rd32(section + 8) - 1;
    c.wr32(section + 8, depth);
    if (!depth)
    {
        c.wr32(section + 12, 0);
        object_signal.notify_all();
    }
    return ret_stdcall(c, 0, 1);
}

uint32_t TlsAlloc(Cpu& c)
{
    for (uint32_t i = 0; i < tls_slot_count; ++i)
    {
        if (!tls_used[i])
        {
            tls_used[i] = true;
            return ret_stdcall(c, i, 0);
        }
    }
    return ret_stdcall(c, 0xffffffffu, 0);
}

uint32_t TlsFree(Cpu& c)
{
    if (arg(c, 0) < tls_slot_count)
        tls_used[arg(c, 0)] = false;
    return ret_stdcall(c, 1, 1);
}

uint32_t TlsSetValue(Cpu& c)
{
    if (arg(c, 0) >= tls_slot_count)
        return ret_stdcall(c, 0, 2);
    self.tls[arg(c, 0)] = arg(c, 1);
    return ret_stdcall(c, 1, 2);
}

uint32_t TlsGetValue(Cpu& c)
{
    self.last_error = 0;
    return ret_stdcall(c, arg(c, 0) < tls_slot_count ? self.tls[arg(c, 0)] : 0, 1);
}

uint32_t InterlockedIncrement(Cpu& c)
{
    const uint32_t value = c.rd32(arg(c, 0)) + 1;
    c.wr32(arg(c, 0), value);
    return ret_stdcall(c, value, 1);
}

uint32_t InterlockedDecrement(Cpu& c)
{
    const uint32_t value = c.rd32(arg(c, 0)) - 1;
    c.wr32(arg(c, 0), value);
    return ret_stdcall(c, value, 1);
}

uint32_t InterlockedExchange(Cpu& c)
{
    const uint32_t old = c.rd32(arg(c, 0));
    c.wr32(arg(c, 0), arg(c, 1));
    return ret_stdcall(c, old, 2);
}
}

Guest_unlocked::Guest_unlocked()
{
    guest_lock_release();
}

Guest_unlocked::~Guest_unlocked()
{
    guest_lock_take();
}

Guest_unlocked_for_graphics::Guest_unlocked_for_graphics()
{
    active = self.id == 0x104 && waiting.load(std::memory_order_acquire);
    if (active)
        guest_lock_release(false); // keep counting CPU time through command submission
}

Guest_unlocked_for_graphics::~Guest_unlocked_for_graphics()
{
    if (active)
        guest_lock_take();
}

uint32_t& guest_dispatch_budget()
{
    return self.blocks_left;
}

void guest_lock_poll()
{
    self.blocks_left = self.sound_thread ? 512 : 4096;
    if (game->quit && self.id != 0x104)
        throw Thread_exit{0};
    if (const uint32_t count = waiting.load(std::memory_order_acquire))
    {
        // Only the main thread may defer a lone decoder. Other waiters
        // and blocking calls always get the normal ticket handoff.
        if (count == 1 && self.id == 0x104)
        {
            const uint64_t deadline = decoder_deadline.load(std::memory_order_relaxed);
            if (deadline && SDL_GetTicksNS() < deadline)
                return;
        }
        guest_lock_release();
        guest_lock_take(true);
    }
}

Cpu& current_cpu()
{
    return self.cpu ? *self.cpu : game->c;
}

bool guest_file_reader()
{
    return self.file_reader;
}

uint32_t thread_current_id()
{
    return self.id;
}

uint32_t* thread_tls_slots()
{
    return self.tls;
}

uint32_t& thread_last_error()
{
    return self.last_error;
}

uint32_t thread_create(uint32_t start, uint32_t parameter, uint32_t stack_size, bool suspended, uint32_t& id)
{
    auto object = std::make_shared<Object>();
    object->kind = Object::Kind::thread;
    object->manual = true;
    object->suspended = suspended ? 1 : 0;
    next_thread_id += 4;
    id = object->id = next_thread_id;
    const uint32_t handle = object_add(object);
    log_line("Thread 0x%x starts at 0x%08x%s", id, start, suspended ? " (suspended)" : "");
    std::thread(run_thread, object, start, parameter, stack_size).detach();
    return handle;
}

void event_signal(uint32_t handle)
{
    if (std::shared_ptr<Object> object = object_of(handle))
    {
        {
            std::lock_guard<std::mutex> hold(object_lock);
            object->signalled = true;
        }
        object_signal.notify_all();
    }
}

bool object_close(uint32_t handle)
{
    std::lock_guard<std::mutex> hold(object_lock);
    return objects.erase(handle) != 0;
}

void threads_start_main()
{
    self = {};
    self.cpu = &game->c;
    self.id = 0x104;
    guest_lock_take();
    set_up_stack(game->c, teb_address, stack_bottom, stack_top);
}

void game_exit(uint32_t code)
{
    throw Exit_request{code};
}

void threads_register()
{
    static const Import_entry entries[] =
    {
        {"KERNEL32.dll", "WaitForSingleObject", WaitForSingleObject},
        {"KERNEL32.dll", "CreateEventA", CreateEventA},
        {"KERNEL32.dll", "SetEvent", SetEvent},
        {"KERNEL32.dll", "ResetEvent", ResetEvent},
        {"KERNEL32.dll", "CreateMutexA", CreateMutexA},
        {"KERNEL32.dll", "ReleaseMutex", ReleaseMutex},
        {"KERNEL32.dll", "CreateThread", CreateThread},
        {"KERNEL32.dll", "ExitThread", ExitThread},
        {"KERNEL32.dll", "ResumeThread", ResumeThread},
        {"KERNEL32.dll", "GetExitCodeThread", GetExitCodeThread},
        {"KERNEL32.dll", "SetThreadPriority", set_thread_priority},
        {"KERNEL32.dll", "SetThreadPriorityBoost", set_thread_priority},
        {"KERNEL32.dll", "GetCurrentThread", GetCurrentThread},
        {"KERNEL32.dll", "GetCurrentThreadId", GetCurrentThreadId},
        {"KERNEL32.dll", "Sleep", Sleep},
        {"KERNEL32.dll", "InitializeCriticalSection", InitializeCriticalSection},
        {"KERNEL32.dll", "DeleteCriticalSection", DeleteCriticalSection},
        {"KERNEL32.dll", "EnterCriticalSection", EnterCriticalSection},
        {"KERNEL32.dll", "LeaveCriticalSection", LeaveCriticalSection},
        {"KERNEL32.dll", "TlsAlloc", TlsAlloc},
        {"KERNEL32.dll", "TlsFree", TlsFree},
        {"KERNEL32.dll", "TlsSetValue", TlsSetValue},
        {"KERNEL32.dll", "TlsGetValue", TlsGetValue},
        {"KERNEL32.dll", "InterlockedIncrement", InterlockedIncrement},
        {"KERNEL32.dll", "InterlockedDecrement", InterlockedDecrement},
        {"KERNEL32.dll", "InterlockedExchange", InterlockedExchange},
    };
    import_register(entries, std::size(entries));
}
