// Steam.dll uses a 32-bit cdecl ABI. Ask exactly the same questions as the
// original game, including under Proton, without depending on PowerShell.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdio>

int wmain(int argc, wchar_t** argv)
{
    if (argc != 2)
        return 1;
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
    HMODULE steam = LoadLibraryExW(argv[1], nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!steam)
        return 2;
    auto startup = reinterpret_cast<int (__cdecl*)(unsigned, void*)>(GetProcAddress(steam, "SteamStartup"));
    auto subscribed = reinterpret_cast<int (__cdecl*)(unsigned, int*, int*, void*)>(GetProcAddress(steam, "SteamIsAppSubscribed"));
    auto cleanup = reinterpret_cast<int (__cdecl*)(void*)>(GetProcAddress(steam, "SteamCleanup"));
    if (!startup || !subscribed || !cleanup)
        return 3;
    alignas(8) unsigned char error[1024]{};
    int owns = 0, reserved = 0, checked = 0;
    const int started = startup(0xe, error);
    if (started)
    {
        checked = subscribed(6850, &owns, &reserved, error);
        cleanup(error);
    }
    std::printf("%d %d %d\n", started, checked, owns);
    return started && checked && owns ? 0 : 4;
}
