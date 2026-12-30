#include "seh.h"
#include "imports.h"
#include "memory.h"
#include <algorithm>

namespace
{
constexpr uint32_t chain_end = 0xffffffffu;
constexpr uint32_t flag_noncontinuable = 1, flag_unwinding = 2, flag_exit_unwind = 4;
constexpr uint32_t status_unwind = 0xc0000027u;
constexpr uint32_t cpp_exception = 0xe06d7363u;
constexpr uint32_t disposition_continue_execution = 0, disposition_continue_search = 1, disposition_collided_unwind = 3;

// What a walk over the handler chain needs between two handlers, kept on the guest stack below the caller's frame so
// that walks nest and an abandoned one simply disappears with its stack.
namespace state
{
constexpr uint32_t entry_esp = 0, ebx = 4, ebp = 8, esi = 12, edi = 16, target = 20, frame = 24, dispatcher = 28, record = 32;
constexpr uint32_t own_record = 36;                 // EXCEPTION_RECORD, 80 bytes
constexpr uint32_t context = own_record + 80;       // CONTEXT, 0x2cc bytes
constexpr uint32_t size = context + 0x2cc;
}

uint32_t handler_returned = 0;
uint32_t unwind_handler_returned = 0;

uint32_t state_create(Cpu& c)
{
    const uint32_t esp = c.r[4];
    const uint32_t at = (esp - state::size) & ~15u;
    std::memset(c.host(at), 0, state::size);
    c.wr32(at + state::entry_esp, esp);
    c.wr32(at + state::ebx, c.r[3]);
    c.wr32(at + state::ebp, c.r[5]);
    c.wr32(at + state::esi, c.r[6]);
    c.wr32(at + state::edi, c.r[7]);
    c.wr32(at + state::record, at + state::own_record);
    const uint32_t context = at + state::context;
    c.wr32(context + 0x00, 0x00010007);
    c.wr32(context + 0x9c, c.r[7]);
    c.wr32(context + 0xa0, c.r[6]);
    c.wr32(context + 0xa4, c.r[3]);
    c.wr32(context + 0xa8, c.r[2]);
    c.wr32(context + 0xac, c.r[1]);
    c.wr32(context + 0xb0, c.r[0]);
    c.wr32(context + 0xb4, c.r[5]);
    c.wr32(context + 0xb8, c.rd32(esp));
    c.wr32(context + 0xc0, c.get_eflags());
    c.wr32(context + 0xc4, esp);
    return at;
}

// Leaves the native function the state was created in, as a stdcall return.
uint32_t state_leave(Cpu& c, uint32_t at, uint32_t result, unsigned arguments)
{
    c.r[3] = c.rd32(at + state::ebx);
    c.r[5] = c.rd32(at + state::ebp);
    c.r[6] = c.rd32(at + state::esi);
    c.r[7] = c.rd32(at + state::edi);
    c.r[4] = c.rd32(at + state::entry_esp);
    return ret_stdcall(c, result, arguments);
}

// Enters the handler of the state's current frame: handler(record, frame, context, dispatcher), cdecl.
uint32_t enter_handler(Cpu& c, uint32_t at, uint32_t return_thunk)
{
    const uint32_t frame = c.rd32(at + state::frame);
    c.r[4] = at;
    c.push32(at + state::dispatcher);
    c.push32(at + state::context);
    c.push32(frame);
    c.push32(c.rd32(at + state::record));
    c.push32(return_thunk);
    c.df = 0;
    return c.rd32(frame + 4);
}

std::string describe(Cpu& c, uint32_t record)
{
    char text[256];
    const uint32_t code = c.rd32(record), address = c.rd32(record + 12);
    std::snprintf(text, sizeof(text), "exception 0x%08x raised at 0x%08x", code, address);
    if (code == cpp_exception && c.rd32(record + 16) >= 3 && c.rd32(record + 28))
    {
        // ThrowInfo -> catchable types -> the thrown type's descriptor, whose name follows two pointers.
        const uint32_t types = c.rd32(c.rd32(record + 28) + 12);
        const uint32_t descriptor = c.rd32(c.rd32(types + 4) + 4);
        std::snprintf(text, sizeof(text), "C++ exception of type %s raised at 0x%08x", guest_string(descriptor + 8, 128).c_str(), address);
    }
    return text;
}

uint32_t raise_step(Cpu& c, uint32_t at)
{
    if (c.rd32(at + state::frame) == chain_end)
        fatal("Unhandled %s", describe(c, c.rd32(at + state::record)).c_str());
    return enter_handler(c, at, handler_returned);
}

uint32_t raise_continue(Cpu& c)
{
    const uint32_t at = c.r[4] + 16;
    const uint32_t record = c.rd32(at + state::record);
    switch (c.r[0])
    {
    case disposition_continue_execution:
        if (c.rd32(record + 4) & flag_noncontinuable)
            fatal("A handler tried to continue after a noncontinuable %s", describe(c, record).c_str());
        return state_leave(c, at, 0, 4);
    case disposition_continue_search:
        c.wr32(at + state::frame, c.rd32(c.rd32(at + state::frame)));
        return raise_step(c, at);
    default:
        fatal("Exception handler result %u has no native implementation yet", c.r[0]);
    }
}

uint32_t RaiseException(Cpu& c)
{
    const uint32_t code = arg(c, 0), flags = arg(c, 1), count = std::min<uint32_t>(arg(c, 2), 15), values = arg(c, 3);
    const uint32_t at = state_create(c);
    const uint32_t record = at + state::own_record;
    c.wr32(record, code);
    c.wr32(record + 4, flags & flag_noncontinuable);
    c.wr32(record + 12, c.rd32(c.rd32(at + state::entry_esp)));
    c.wr32(record + 16, values ? count : 0);
    for (uint32_t i = 0; values && i < count; ++i)
        c.wr32(record + 20 + 4 * i, c.rd32(values + 4 * i));
    c.wr32(at + state::frame, c.rd32(c.fs_base));
    log_line("%s", describe(c, record).c_str());
    return raise_step(c, at);
}

uint32_t unwind_step(Cpu& c, uint32_t at)
{
    const uint32_t frame = c.rd32(at + state::frame), target = c.rd32(at + state::target);
    if (frame == target || (!target && frame == chain_end))
    {
        c.wr32(c.fs_base, frame);
        return state_leave(c, at, c.rd32(c.rd32(at + state::entry_esp) + 16), 4);
    }
    if (frame == chain_end)
        fatal("Unwinding to frame 0x%08x, which is not in the handler chain", target);
    return enter_handler(c, at, unwind_handler_returned);
}

uint32_t unwind_continue(Cpu& c)
{
    const uint32_t at = c.r[4] + 16;
    uint32_t frame = c.rd32(at + state::frame);
    if (c.r[0] == disposition_collided_unwind)
        frame = c.rd32(at + state::dispatcher);
    else if (c.r[0] != disposition_continue_search)
        fatal("Unwind handler result %u has no native implementation yet", c.r[0]);
    frame = c.rd32(frame);
    c.wr32(at + state::frame, frame);
    c.wr32(c.fs_base, frame);
    return unwind_step(c, at);
}

// RtlUnwind(target frame, target address, record, return value). On x86 it returns to its caller; the target address
// is not used.
uint32_t RtlUnwind(Cpu& c)
{
    const uint32_t target = arg(c, 0), given = arg(c, 2);
    const uint32_t at = state_create(c);
    uint32_t record = given;
    if (!record)
    {
        record = at + state::own_record;
        c.wr32(record, status_unwind);
        c.wr32(record + 12, c.rd32(c.rd32(at + state::entry_esp)));
    }
    c.wr32(record + 4, c.rd32(record + 4) | flag_unwinding | (target ? 0 : flag_exit_unwind));
    c.wr32(at + state::record, record);
    c.wr32(at + state::target, target);
    c.wr32(at + state::frame, c.rd32(c.fs_base));
    return unwind_step(c, at);
}

// The filter only runs for exceptions nothing handles, and those stop the port with their own message.
uint32_t SetUnhandledExceptionFilter(Cpu& c)
{
    static uint32_t filter = 0;
    const uint32_t previous = filter;
    filter = arg(c, 0);
    return ret_stdcall(c, previous, 1);
}

uint32_t UnhandledExceptionFilter(Cpu& c)
{
    fatal("Unhandled %s", describe(c, c.rd32(arg(c, 0))).c_str());
}
}

void seh_register()
{
    handler_returned = thunk_create("exception handler return", raise_continue);
    unwind_handler_returned = thunk_create("unwind handler return", unwind_continue);
    static const Import_entry entries[] =
    {
        {"KERNEL32.dll", "RaiseException", RaiseException},
        {"KERNEL32.dll", "RtlUnwind", RtlUnwind},
        {"KERNEL32.dll", "SetUnhandledExceptionFilter", SetUnhandledExceptionFilter},
        {"KERNEL32.dll", "UnhandledExceptionFilter", UnhandledExceptionFilter},
    };
    import_register(entries, std::size(entries));
}
