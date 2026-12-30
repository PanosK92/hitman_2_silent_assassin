#include "files.h"
#include "host.h"
#include "imports.h"
#include "memory.h"
#include "threads.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <map>
#include <windows.h>

// KERNEL32 and ADVAPI32: what the C runtimes and the game ask of Windows, apart from files (files.cpp), threads
// (threads.cpp) and exceptions (seh.cpp). The guest sees Windows XP with a US English locale.
namespace
{
constexpr uint32_t process_heap = 0x00ee0000;
constexpr uint32_t system_module_base = 0x60000000;

std::vector<std::string> system_modules;
std::map<uint32_t, std::string> atoms;

uint32_t guest_static_string(const std::string& text)
{
    const uint32_t address = heap_alloc((uint32_t)text.size() + 1, true);
    guest_write_string(address, text, (uint32_t)text.size() + 1);
    return address;
}

uint32_t fail(Cpu& c, uint32_t error, uint32_t result, unsigned arguments)
{
    thread_last_error() = error;
    return ret_stdcall(c, result, arguments);
}

uint32_t host_result(Cpu& c, uint32_t value, unsigned arguments)
{
    if (!value)
        thread_last_error() = ::GetLastError();
    return ret_stdcall(c, value, arguments);
}

template<typename T> T* guest_pointer(Cpu& c, uint32_t address)
{
    return address ? reinterpret_cast<T*>(c.host(address)) : nullptr;
}

uint32_t GetVersion(Cpu& c)
{
    return ret_stdcall(c, 0x0a280105u, 0);
}

uint32_t GetVersionExA(Cpu& c)
{
    const uint32_t info = arg(c, 0);
    c.wr32(info + 4, 5);
    c.wr32(info + 8, 1);
    c.wr32(info + 12, 2600);
    c.wr32(info + 16, VER_PLATFORM_WIN32_NT);
    guest_write_string(info + 20, "Service Pack 3", 128);
    return ret_stdcall(c, 1, 1);
}

uint32_t HeapCreate(Cpu& c)
{
    return ret_stdcall(c, process_heap + 0x1000, 3);
}

uint32_t HeapDestroy(Cpu& c)
{
    return ret_stdcall(c, 1, 1);
}

uint32_t GetProcessHeap(Cpu& c)
{
    return ret_stdcall(c, process_heap, 0);
}

uint32_t HeapAlloc(Cpu& c)
{
    return ret_stdcall(c, heap_alloc(arg(c, 2), (arg(c, 1) & HEAP_ZERO_MEMORY) != 0), 3);
}

uint32_t HeapReAlloc(Cpu& c)
{
    const uint32_t flags = arg(c, 1), address = arg(c, 2), size = arg(c, 3);
    if (flags & HEAP_REALLOC_IN_PLACE_ONLY)
        return ret_stdcall(c, heap_size(address) >= size ? address : 0, 4);
    return ret_stdcall(c, heap_realloc(address, size, (flags & HEAP_ZERO_MEMORY) != 0), 4);
}

uint32_t HeapFree(Cpu& c)
{
    heap_free(arg(c, 2));
    return ret_stdcall(c, 1, 3);
}

uint32_t HeapSize(Cpu& c)
{
    const uint32_t size = heap_size(arg(c, 2));
    return ret_stdcall(c, size ? size : 0xffffffffu, 3);
}

uint32_t LocalAlloc(Cpu& c)
{
    return ret_stdcall(c, heap_alloc(arg(c, 1), (arg(c, 0) & LMEM_ZEROINIT) != 0), 2);
}

uint32_t LocalFree(Cpu& c)
{
    heap_free(arg(c, 0));
    return ret_stdcall(c, 0, 1);
}

uint32_t VirtualAlloc(Cpu& c)
{
    uint32_t address = arg(c, 0);
    const uint32_t size = arg(c, 1), type = arg(c, 2);
    if ((type & MEM_RESERVE) || (!address && (type & MEM_COMMIT)))
    {
        address = region_reserve(size, address);
        if (!address)
            return fail(c, ERROR_NOT_ENOUGH_MEMORY, 0, 4);
    }
    if (type & MEM_COMMIT)
    {
        if (!region_size(address))
            return fail(c, ERROR_INVALID_ADDRESS, 0, 4);
        const uint32_t start = address & ~0xfffu;
        memory_commit(start, (address + size - start + 0xfff) & ~0xfffu);
    }
    return ret_stdcall(c, address, 4);
}

uint32_t VirtualFree(Cpu& c)
{
    const uint32_t address = arg(c, 0), size = arg(c, 1), type = arg(c, 2);
    if (type & MEM_RELEASE)
        return ret_stdcall(c, region_release(address) ? 1 : 0, 3);
    if (type & MEM_DECOMMIT)
        memory_decommit(address & ~0xfffu, size);
    return ret_stdcall(c, 1, 3);
}

uint32_t VirtualQuery(Cpu& c)
{
    const uint32_t address = arg(c, 0) & ~0xfffu, out = arg(c, 1);
    if (arg(c, 2) < 28)
        return fail(c, ERROR_BAD_LENGTH, 0, 3);
    const bool committed = memory_committed(address);
    uint32_t end = address;
    while (end < 0xfffff000u && memory_committed(end) == committed)
        end += 0x1000;
    const Module* module = module_at(address);
    c.wr32(out, address);
    c.wr32(out + 4, module ? module->base : address);
    c.wr32(out + 8, PAGE_READWRITE);
    c.wr32(out + 12, end - address);
    c.wr32(out + 16, committed ? MEM_COMMIT : MEM_FREE);
    c.wr32(out + 20, committed ? PAGE_READWRITE : PAGE_NOACCESS);
    c.wr32(out + 24, module ? MEM_IMAGE : MEM_PRIVATE);
    return ret_stdcall(c, 28, 3);
}

bool readable(uint32_t address, uint32_t size)
{
    if (!size)
        return true;
    const uint64_t last = (uint64_t)address + size - 1;
    if (last > 0xffffffffull)
        return false;
    for (uint64_t page = address >> 12; page <= last >> 12; ++page)
    {
        if (!memory_committed((uint32_t)(page << 12)))
            return false;
    }
    return true;
}

uint32_t is_bad_pointer(Cpu& c)
{
    return ret_stdcall(c, readable(arg(c, 0), arg(c, 1)) ? 0 : 1, 2);
}

uint32_t IsBadCodePtr(Cpu& c)
{
    return ret_stdcall(c, readable(arg(c, 0), 1) ? 0 : 1, 1);
}

uint32_t ReadProcessMemory(Cpu& c)
{
    const uint32_t size = arg(c, 3);
    const bool ok = readable(arg(c, 1), size);
    if (ok)
        std::memmove(c.host(arg(c, 2)), c.host(arg(c, 1)), size);
    if (arg(c, 4))
        c.wr32(arg(c, 4), ok ? size : 0);
    return ok ? ret_stdcall(c, 1, 5) : fail(c, ERROR_PARTIAL_COPY, 0, 5);
}

// A Windows DLL has no code here, only the native functions registered under its name.
std::string system_module_key(std::string name)
{
    const size_t slash = name.find_last_of("\\/");
    if (slash != std::string::npos)
        name = name.substr(slash + 1);
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char ch) { return (char)std::tolower(ch); });
    if (name.find('.') == std::string::npos)
        name += ".dll";
    return name;
}

uint32_t system_module(const std::string& name)
{
    static const char* const known[] = {"kernel32.dll", "user32.dll", "gdi32.dll", "advapi32.dll", "d3d8.dll", "dsound.dll", "dinput8.dll"};
    const std::string key = system_module_key(name);
    if (std::none_of(std::begin(known), std::end(known), [&](const char* k) { return key == k; }))
        return 0;
    auto found = std::find(system_modules.begin(), system_modules.end(), key);
    if (found == system_modules.end())
        found = system_modules.insert(system_modules.end(), key);
    return system_module_base + 0x10000 * (uint32_t)(found - system_modules.begin());
}

uint32_t LoadLibraryA(Cpu& c)
{
    const std::string name = guest_string(arg(c, 0));
    if (Module* module = module_load(name))
        return ret_stdcall(c, module->base, 1);
    const uint32_t handle = system_module(name);
    log_line("LoadLibraryA(\"%s\"): %s", name.c_str(), handle ? "native" : "not found");
    return handle ? ret_stdcall(c, handle, 1) : fail(c, ERROR_MOD_NOT_FOUND, 0, 1);
}

uint32_t FreeLibrary(Cpu& c)
{
    // Translated modules stay loaded; the game only frees them on its way out.
    if (Module* module = module_at(arg(c, 0)))
        --module->references;
    return ret_stdcall(c, 1, 1);
}

uint32_t GetModuleHandleA(Cpu& c)
{
    if (!arg(c, 0))
        return ret_stdcall(c, module_find("hitman2.exe")->base, 1);
    const std::string name = guest_string(arg(c, 0));
    if (const Module* module = module_find(name))
        return ret_stdcall(c, module->base, 1);
    const uint32_t handle = system_module(name);
    return handle ? ret_stdcall(c, handle, 1) : fail(c, ERROR_MOD_NOT_FOUND, 0, 1);
}

uint32_t GetModuleFileNameA(Cpu& c)
{
    const Module* module = arg(c, 0) ? module_at(arg(c, 0)) : nullptr;
    const std::string path = module && module->is_dll ? std::string(guest_install) + "\\" + module->name : guest_program;
    const uint32_t capacity = arg(c, 2);
    guest_write_string(arg(c, 1), path, capacity);
    return ret_stdcall(c, (uint32_t)std::min<size_t>(path.size(), capacity ? capacity - 1 : 0), 3);
}

uint32_t GetProcAddress(Cpu& c)
{
    const uint32_t handle = arg(c, 0);
    const std::string name = arg(c, 1) >> 16 ? guest_string(arg(c, 1)) : "#" + std::to_string(arg(c, 1));
    uint32_t address = 0;
    if (const Module* module = module_at(handle))
        address = module_export(*module, name);
    else if (handle >= system_module_base && (handle - system_module_base) / 0x10000 < system_modules.size())
    {
        const std::string& dll = system_modules[(handle - system_module_base) / 0x10000];
        if (import_lookup(dll, name))
            address = import_address(dll, name);
        else
            log_line("GetProcAddress(%s, \"%s\"): reported as absent", dll.c_str(), name.c_str());
    }
    return address ? ret_stdcall(c, address, 2) : fail(c, ERROR_PROC_NOT_FOUND, 0, 2);
}

uint32_t GetStartupInfoA(Cpu& c)
{
    std::memset(c.host(arg(c, 0)), 0, 68);
    c.wr32(arg(c, 0), 68);
    return ret_stdcall(c, 0, 1);
}

uint32_t GetCommandLineA(Cpu& c)
{
    static const uint32_t text = guest_static_string(std::string("\"") + guest_program + "\"");
    return ret_stdcall(c, text, 0);
}

uint32_t GetEnvironmentStrings(Cpu& c)
{
    static const uint32_t empty = heap_alloc(16, true);
    return ret_stdcall(c, empty, 0);
}

uint32_t FreeEnvironmentStrings(Cpu& c)
{
    return ret_stdcall(c, 1, 1);
}

uint32_t GetEnvironmentVariableA(Cpu& c)
{
    return fail(c, ERROR_ENVVAR_NOT_FOUND, 0, 3);
}

uint32_t SetEnvironmentVariableA(Cpu& c)
{
    return ret_stdcall(c, 1, 2);
}

uint32_t GetStdHandle(Cpu& c)
{
    return ret_stdcall(c, 0xffffffffu, 1);
}

uint32_t SetStdHandle(Cpu& c)
{
    return ret_stdcall(c, 1, 2);
}

uint32_t SetHandleCount(Cpu& c)
{
    return ret_stdcall(c, arg(c, 0), 1);
}

uint32_t SetConsoleCtrlHandler(Cpu& c)
{
    return ret_stdcall(c, 1, 2);
}

uint32_t GetACP(Cpu& c)
{
    return ret_stdcall(c, 1252, 0);
}

uint32_t GetOEMCP(Cpu& c)
{
    return ret_stdcall(c, 437, 0);
}

UINT code_page(uint32_t requested)
{
    return requested == CP_ACP || requested == CP_THREAD_ACP ? 1252 : requested == CP_OEMCP ? 437 : requested;
}

LCID locale(uint32_t requested)
{
    return requested == LOCALE_SYSTEM_DEFAULT || requested == LOCALE_USER_DEFAULT ? 0x0409 : requested;
}

uint32_t GetCPInfo(Cpu& c)
{
    CPINFO info;
    if (!::GetCPInfo(code_page(arg(c, 0)), &info))
        return host_result(c, 0, 2);
    std::memcpy(c.host(arg(c, 1)), &info, sizeof(info));
    return ret_stdcall(c, 1, 2);
}

uint32_t MultiByteToWideChar(Cpu& c)
{
    const int n = ::MultiByteToWideChar(code_page(arg(c, 0)), arg(c, 1), guest_pointer<char>(c, arg(c, 2)), (int)arg(c, 3), guest_pointer<wchar_t>(c, arg(c, 4)), (int)arg(c, 5));
    return host_result(c, (uint32_t)n, 6);
}

uint32_t WideCharToMultiByte(Cpu& c)
{
    const int n = ::WideCharToMultiByte(code_page(arg(c, 0)), arg(c, 1), guest_pointer<wchar_t>(c, arg(c, 2)), (int)arg(c, 3), guest_pointer<char>(c, arg(c, 4)), (int)arg(c, 5),
                                        guest_pointer<char>(c, arg(c, 6)), guest_pointer<BOOL>(c, arg(c, 7)));
    return host_result(c, (uint32_t)n, 8);
}

uint32_t GetStringTypeA(Cpu& c)
{
    const BOOL ok = ::GetStringTypeExA(locale(arg(c, 0)), arg(c, 1), guest_pointer<char>(c, arg(c, 2)), (int)arg(c, 3), guest_pointer<WORD>(c, arg(c, 4)));
    return host_result(c, (uint32_t)ok, 5);
}

uint32_t GetStringTypeW(Cpu& c)
{
    const BOOL ok = ::GetStringTypeW(arg(c, 0), guest_pointer<wchar_t>(c, arg(c, 1)), (int)arg(c, 2), guest_pointer<WORD>(c, arg(c, 3)));
    return host_result(c, (uint32_t)ok, 4);
}

uint32_t LCMapStringA(Cpu& c)
{
    const int n = ::LCMapStringA(locale(arg(c, 0)), arg(c, 1), guest_pointer<char>(c, arg(c, 2)), (int)arg(c, 3), guest_pointer<char>(c, arg(c, 4)), (int)arg(c, 5));
    return host_result(c, (uint32_t)n, 6);
}

uint32_t LCMapStringW(Cpu& c)
{
    const int n = ::LCMapStringW(locale(arg(c, 0)), arg(c, 1), guest_pointer<wchar_t>(c, arg(c, 2)), (int)arg(c, 3), guest_pointer<wchar_t>(c, arg(c, 4)), (int)arg(c, 5));
    return host_result(c, (uint32_t)n, 6);
}

uint32_t CompareStringA(Cpu& c)
{
    const int n = ::CompareStringA(locale(arg(c, 0)), arg(c, 1), guest_pointer<char>(c, arg(c, 2)), (int)arg(c, 3), guest_pointer<char>(c, arg(c, 4)), (int)arg(c, 5));
    return host_result(c, (uint32_t)n, 6);
}

uint32_t CompareStringW(Cpu& c)
{
    const int n = ::CompareStringW(locale(arg(c, 0)), arg(c, 1), guest_pointer<wchar_t>(c, arg(c, 2)), (int)arg(c, 3), guest_pointer<wchar_t>(c, arg(c, 4)), (int)arg(c, 5));
    return host_result(c, (uint32_t)n, 6);
}

uint32_t GetLastError(Cpu& c)
{
    return ret_stdcall(c, thread_last_error(), 0);
}

uint32_t SetLastError(Cpu& c)
{
    thread_last_error() = arg(c, 0);
    return ret_stdcall(c, 0, 1);
}

uint32_t FormatMessageA(Cpu& c)
{
    const uint32_t flags = arg(c, 0);
    char text[512] = {};
    const DWORD n = ::FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, arg(c, 2), 0x0409, text, sizeof(text), nullptr);
    if (!(flags & FORMAT_MESSAGE_FROM_SYSTEM) || !n)
        return fail(c, ERROR_MR_MID_NOT_FOUND, 0, 7);
    if (flags & FORMAT_MESSAGE_ALLOCATE_BUFFER)
        c.wr32(arg(c, 4), guest_static_string(text));
    else
        guest_write_string(arg(c, 4), text, arg(c, 5));
    return ret_stdcall(c, n, 7);
}

uint32_t OutputDebugStringA(Cpu& c)
{
    std::string text = guest_string(arg(c, 0));
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
        text.pop_back();
    log_line("Game: %s", text.c_str());
    return ret_stdcall(c, 0, 1);
}

uint32_t GetCurrentProcess(Cpu& c)
{
    return ret_stdcall(c, 0xffffffffu, 0);
}

// Translated DLLs are only told about loading, never about threads.
uint32_t DisableThreadLibraryCalls(Cpu& c)
{
    return ret_stdcall(c, 1, 1);
}

uint32_t ExitProcess(Cpu& c)
{
    game_exit(arg(c, 0));
}

uint32_t TerminateProcess(Cpu& c)
{
    game_exit(arg(c, 1));
}

uint32_t CloseHandle(Cpu& c)
{
    const uint32_t handle = arg(c, 0);
    return file_close(handle) || object_close(handle) ? ret_stdcall(c, 1, 1) : fail(c, ERROR_INVALID_HANDLE, 0, 1);
}

uint32_t QueryPerformanceCounter(Cpu& c)
{
    c.wr64(arg(c, 0), SDL_GetPerformanceCounter());
    return ret_stdcall(c, 1, 1);
}

uint32_t QueryPerformanceFrequency(Cpu& c)
{
    c.wr64(arg(c, 0), SDL_GetPerformanceFrequency());
    return ret_stdcall(c, 1, 1);
}

uint32_t GetLocalTime(Cpu& c)
{
    ::GetLocalTime(guest_pointer<SYSTEMTIME>(c, arg(c, 0)));
    return ret_stdcall(c, 0, 1);
}

uint32_t GetSystemTime(Cpu& c)
{
    ::GetSystemTime(guest_pointer<SYSTEMTIME>(c, arg(c, 0)));
    return ret_stdcall(c, 0, 1);
}

uint32_t GetSystemTimeAsFileTime(Cpu& c)
{
    ::GetSystemTimeAsFileTime(guest_pointer<FILETIME>(c, arg(c, 0)));
    return ret_stdcall(c, 0, 1);
}

uint32_t GetTimeZoneInformation(Cpu& c)
{
    return ret_stdcall(c, ::GetTimeZoneInformation(guest_pointer<TIME_ZONE_INFORMATION>(c, arg(c, 0))), 1);
}

uint32_t FileTimeToLocalFileTime(Cpu& c)
{
    return host_result(c, ::FileTimeToLocalFileTime(guest_pointer<FILETIME>(c, arg(c, 0)), guest_pointer<FILETIME>(c, arg(c, 1))), 2);
}

uint32_t FileTimeToSystemTime(Cpu& c)
{
    return host_result(c, ::FileTimeToSystemTime(guest_pointer<FILETIME>(c, arg(c, 0)), guest_pointer<SYSTEMTIME>(c, arg(c, 1))), 2);
}

uint32_t FileTimeToDosDateTime(Cpu& c)
{
    return host_result(c, ::FileTimeToDosDateTime(guest_pointer<FILETIME>(c, arg(c, 0)), guest_pointer<WORD>(c, arg(c, 1)), guest_pointer<WORD>(c, arg(c, 2))), 3);
}

uint32_t DosDateTimeToFileTime(Cpu& c)
{
    return host_result(c, ::DosDateTimeToFileTime((WORD)arg(c, 0), (WORD)arg(c, 1), guest_pointer<FILETIME>(c, arg(c, 2))), 3);
}

uint32_t GlobalAddAtomA(Cpu& c)
{
    const std::string name = guest_string(arg(c, 0));
    for (const auto& [atom, text] : atoms)
    {
        if (text == name)
            return ret_stdcall(c, atom, 1);
    }
    const uint32_t atom = 0xc000 + (uint32_t)atoms.size();
    atoms[atom] = name;
    return ret_stdcall(c, atom, 1);
}

uint32_t GlobalDeleteAtom(Cpu& c)
{
    return ret_stdcall(c, 0, 1);
}

uint32_t GlobalGetAtomNameA(Cpu& c)
{
    auto found = atoms.find(arg(c, 0));
    if (found == atoms.end())
        return fail(c, ERROR_INVALID_HANDLE, 0, 3);
    guest_write_string(arg(c, 1), found->second, arg(c, 2));
    return ret_stdcall(c, (uint32_t)std::min<size_t>(found->second.size(), arg(c, 2) ? arg(c, 2) - 1 : 0), 3);
}

// The registry values the original installer wrote; the player's own registry is neither read nor changed.
constexpr uint32_t game_key = 0x00000e10;
const std::map<std::string, std::string> registry_values = {{"installdir", guest_install}, {"buildnumber", "Build 275"}};

bool is_game_key(std::string name)
{
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char ch) { return (char)std::tolower(ch); });
    while (!name.empty() && name.back() == '\\')
        name.pop_back();
    return name == "software\\eidos interactive\\hitman 2";
}

uint32_t open_key(Cpu& c, uint32_t out, unsigned arguments)
{
    const std::string name = guest_string(arg(c, 1));
    if (!is_game_key(name))
    {
        log_line("Registry key \"%s\": reported as absent", name.c_str());
        return ret_stdcall(c, ERROR_FILE_NOT_FOUND, arguments);
    }
    c.wr32(out, game_key);
    return ret_stdcall(c, ERROR_SUCCESS, arguments);
}

uint32_t RegOpenKeyExA(Cpu& c)
{
    return open_key(c, arg(c, 4), 5);
}

uint32_t RegCreateKeyExA(Cpu& c)
{
    if (arg(c, 8))
        c.wr32(arg(c, 8), REG_OPENED_EXISTING_KEY);
    return open_key(c, arg(c, 7), 9);
}

uint32_t RegQueryValueExA(Cpu& c)
{
    std::string name = guest_string(arg(c, 1));
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char ch) { return (char)std::tolower(ch); });
    auto found = registry_values.find(name);
    if (arg(c, 0) != game_key || found == registry_values.end())
    {
        log_line("Registry value \"%s\": reported as absent", name.c_str());
        return ret_stdcall(c, ERROR_FILE_NOT_FOUND, 6);
    }
    const uint32_t type = arg(c, 3), data = arg(c, 4), size = arg(c, 5);
    const uint32_t needed = (uint32_t)found->second.size() + 1;
    if (type)
        c.wr32(type, REG_SZ);
    const uint32_t capacity = size ? c.rd32(size) : 0;
    if (size)
        c.wr32(size, needed);
    if (data && capacity < needed)
        return ret_stdcall(c, ERROR_MORE_DATA, 6);
    if (data)
        guest_write_string(data, found->second, needed);
    return ret_stdcall(c, ERROR_SUCCESS, 6);
}

uint32_t RegCloseKey(Cpu& c)
{
    return ret_stdcall(c, ERROR_SUCCESS, 1);
}
}

void kernel32_register()
{
    static const Import_entry entries[] =
    {
        {"KERNEL32.dll", "GetVersion", GetVersion},
        {"KERNEL32.dll", "GetVersionExA", GetVersionExA},
        {"KERNEL32.dll", "HeapCreate", HeapCreate},
        {"KERNEL32.dll", "HeapDestroy", HeapDestroy},
        {"KERNEL32.dll", "GetProcessHeap", GetProcessHeap},
        {"KERNEL32.dll", "HeapAlloc", HeapAlloc},
        {"KERNEL32.dll", "HeapReAlloc", HeapReAlloc},
        {"KERNEL32.dll", "HeapFree", HeapFree},
        {"KERNEL32.dll", "HeapSize", HeapSize},
        {"KERNEL32.dll", "LocalAlloc", LocalAlloc},
        {"KERNEL32.dll", "LocalFree", LocalFree},
        {"KERNEL32.dll", "VirtualAlloc", VirtualAlloc},
        {"KERNEL32.dll", "VirtualFree", VirtualFree},
        {"KERNEL32.dll", "VirtualQuery", VirtualQuery},
        {"KERNEL32.dll", "IsBadReadPtr", is_bad_pointer},
        {"KERNEL32.dll", "IsBadWritePtr", is_bad_pointer},
        {"KERNEL32.dll", "IsBadCodePtr", IsBadCodePtr},
        {"KERNEL32.dll", "ReadProcessMemory", ReadProcessMemory},
        {"KERNEL32.dll", "LoadLibraryA", LoadLibraryA},
        {"KERNEL32.dll", "FreeLibrary", FreeLibrary},
        {"KERNEL32.dll", "GetModuleHandleA", GetModuleHandleA},
        {"KERNEL32.dll", "GetModuleFileNameA", GetModuleFileNameA},
        {"KERNEL32.dll", "GetProcAddress", GetProcAddress},
        {"KERNEL32.dll", "GetStartupInfoA", GetStartupInfoA},
        {"KERNEL32.dll", "GetCommandLineA", GetCommandLineA},
        {"KERNEL32.dll", "GetEnvironmentStrings", GetEnvironmentStrings},
        {"KERNEL32.dll", "GetEnvironmentStringsW", GetEnvironmentStrings},
        {"KERNEL32.dll", "FreeEnvironmentStringsA", FreeEnvironmentStrings},
        {"KERNEL32.dll", "FreeEnvironmentStringsW", FreeEnvironmentStrings},
        {"KERNEL32.dll", "GetEnvironmentVariableA", GetEnvironmentVariableA},
        {"KERNEL32.dll", "SetEnvironmentVariableA", SetEnvironmentVariableA},
        {"KERNEL32.dll", "GetStdHandle", GetStdHandle},
        {"KERNEL32.dll", "SetStdHandle", SetStdHandle},
        {"KERNEL32.dll", "SetHandleCount", SetHandleCount},
        {"KERNEL32.dll", "SetConsoleCtrlHandler", SetConsoleCtrlHandler},
        {"KERNEL32.dll", "GetACP", GetACP},
        {"KERNEL32.dll", "GetOEMCP", GetOEMCP},
        {"KERNEL32.dll", "GetCPInfo", GetCPInfo},
        {"KERNEL32.dll", "MultiByteToWideChar", MultiByteToWideChar},
        {"KERNEL32.dll", "WideCharToMultiByte", WideCharToMultiByte},
        {"KERNEL32.dll", "GetStringTypeA", GetStringTypeA},
        {"KERNEL32.dll", "GetStringTypeW", GetStringTypeW},
        {"KERNEL32.dll", "LCMapStringA", LCMapStringA},
        {"KERNEL32.dll", "LCMapStringW", LCMapStringW},
        {"KERNEL32.dll", "CompareStringA", CompareStringA},
        {"KERNEL32.dll", "CompareStringW", CompareStringW},
        {"KERNEL32.dll", "GetLastError", GetLastError},
        {"KERNEL32.dll", "SetLastError", SetLastError},
        {"KERNEL32.dll", "FormatMessageA", FormatMessageA},
        {"KERNEL32.dll", "OutputDebugStringA", OutputDebugStringA},
        {"KERNEL32.dll", "GetCurrentProcess", GetCurrentProcess},
        {"KERNEL32.dll", "ExitProcess", ExitProcess},
        {"KERNEL32.dll", "DisableThreadLibraryCalls", DisableThreadLibraryCalls},
        {"KERNEL32.dll", "TerminateProcess", TerminateProcess},
        {"KERNEL32.dll", "CloseHandle", CloseHandle},
        {"KERNEL32.dll", "QueryPerformanceCounter", QueryPerformanceCounter},
        {"KERNEL32.dll", "QueryPerformanceFrequency", QueryPerformanceFrequency},
        {"KERNEL32.dll", "GetLocalTime", GetLocalTime},
        {"KERNEL32.dll", "GetSystemTime", GetSystemTime},
        {"KERNEL32.dll", "GetSystemTimeAsFileTime", GetSystemTimeAsFileTime},
        {"KERNEL32.dll", "GetTimeZoneInformation", GetTimeZoneInformation},
        {"KERNEL32.dll", "FileTimeToLocalFileTime", FileTimeToLocalFileTime},
        {"KERNEL32.dll", "FileTimeToSystemTime", FileTimeToSystemTime},
        {"KERNEL32.dll", "FileTimeToDosDateTime", FileTimeToDosDateTime},
        {"KERNEL32.dll", "DosDateTimeToFileTime", DosDateTimeToFileTime},
        {"KERNEL32.dll", "GlobalAddAtomA", GlobalAddAtomA},
        {"KERNEL32.dll", "GlobalDeleteAtom", GlobalDeleteAtom},
        {"KERNEL32.dll", "GlobalGetAtomNameA", GlobalGetAtomNameA},
        {"ADVAPI32.dll", "RegOpenKeyExA", RegOpenKeyExA},
        {"ADVAPI32.dll", "RegCreateKeyExA", RegCreateKeyExA},
        {"ADVAPI32.dll", "RegQueryValueExA", RegQueryValueExA},
        {"ADVAPI32.dll", "RegCloseKey", RegCloseKey},
    };
    import_register(entries, std::size(entries));
}
