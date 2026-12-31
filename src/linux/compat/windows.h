#pragma once
// The part of the Windows API that the port itself calls, for Linux. Only Linux builds have this folder in their include
// path. Structures the game reads keep their Windows layout, because they are copied into its memory.
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>

using BYTE = uint8_t;
using WORD = uint16_t;
using DWORD = uint32_t;
using UINT = uint32_t;
using INT = int32_t;
using LONG = int32_t;
using SHORT = int16_t;
using BOOL = int32_t;
using LCID = uint32_t;
using WCHAR = char16_t;
using ULONGLONG = uint64_t;
using HRESULT = int32_t;
using HANDLE = void*;
using HGLOBAL = void*;
using HMODULE = void*;
using HKL = void*;
struct Embedded_file;
using HRSRC = const Embedded_file*;

#define FALSE 0
#define TRUE 1
#define INVALID_HANDLE_VALUE (reinterpret_cast<HANDLE>(intptr_t(-1)))
#define CALLBACK
#define WINAPI
#define LOWORD(value) (uint16_t((value) & 0xffff))
#define HIWORD(value) (uint16_t(((value) >> 16) & 0xffff))

// Errors
enum : DWORD
{
    ERROR_SUCCESS = 0, ERROR_FILE_NOT_FOUND = 2, ERROR_PATH_NOT_FOUND = 3, ERROR_ACCESS_DENIED = 5, ERROR_INVALID_HANDLE = 6,
    ERROR_NOT_ENOUGH_MEMORY = 8, ERROR_NO_MORE_FILES = 18, ERROR_GEN_FAILURE = 31, ERROR_SHARING_VIOLATION = 32, ERROR_NOT_SUPPORTED = 50,
    ERROR_FILE_EXISTS = 80, ERROR_INVALID_PARAMETER = 87, ERROR_DISK_FULL = 112, ERROR_INSUFFICIENT_BUFFER = 122, ERROR_MOD_NOT_FOUND = 126,
    ERROR_PROC_NOT_FOUND = 127, ERROR_NEGATIVE_SEEK = 131, ERROR_DIR_NOT_EMPTY = 145, ERROR_ALREADY_EXISTS = 183, ERROR_ENVVAR_NOT_FOUND = 203,
    ERROR_MORE_DATA = 234, ERROR_NO_MORE_ITEMS = 259, ERROR_MR_MID_NOT_FOUND = 317, ERROR_NOT_OWNER = 288, ERROR_NO_UNICODE_TRANSLATION = 1113,
    ERROR_TOO_MANY_POSTS = 298, ERROR_BAD_LENGTH = 24, ERROR_PARTIAL_COPY = 299, ERROR_INVALID_ADDRESS = 487, ERROR_CLASS_DOES_NOT_EXIST = 1411
};
DWORD GetLastError();
void SetLastError(DWORD error);

// Memory flags the game passes
enum : DWORD
{
    MEM_COMMIT = 0x1000, MEM_RESERVE = 0x2000, MEM_DECOMMIT = 0x4000, MEM_RELEASE = 0x8000, MEM_FREE = 0x10000, MEM_PRIVATE = 0x20000,
    MEM_MAPPED = 0x40000, MEM_IMAGE = 0x1000000, PAGE_NOACCESS = 1, PAGE_READONLY = 2, PAGE_READWRITE = 4, PAGE_EXECUTE_READWRITE = 0x40,
    HEAP_REALLOC_IN_PLACE_ONLY = 0x10, HEAP_ZERO_MEMORY = 8, LMEM_ZEROINIT = 0x40, GMEM_ZEROINIT = 0x40
};

// Files
enum : DWORD
{
    GENERIC_READ = 0x80000000u, GENERIC_WRITE = 0x40000000u, GENERIC_EXECUTE = 0x20000000u, GENERIC_ALL = 0x10000000u,
    FILE_READ_DATA = 1, FILE_WRITE_DATA = 2, FILE_APPEND_DATA = 4, FILE_SHARE_READ = 1, FILE_SHARE_WRITE = 2, FILE_SHARE_DELETE = 4,
    CREATE_NEW = 1, CREATE_ALWAYS = 2, OPEN_EXISTING = 3, OPEN_ALWAYS = 4, TRUNCATE_EXISTING = 5,
    FILE_ATTRIBUTE_READONLY = 1, FILE_ATTRIBUTE_HIDDEN = 2, FILE_ATTRIBUTE_DIRECTORY = 0x10, FILE_ATTRIBUTE_ARCHIVE = 0x20,
    FILE_ATTRIBUTE_NORMAL = 0x80, INVALID_FILE_ATTRIBUTES = 0xffffffffu,
    FILE_BEGIN = 0, FILE_CURRENT = 1, FILE_END = 2, INVALID_SET_FILE_POINTER = 0xffffffffu,
    FILE_TYPE_UNKNOWN = 0, FILE_TYPE_DISK = 1, FILE_TYPE_CHAR = 2
};
struct FILETIME
{
    DWORD dwLowDateTime, dwHighDateTime;
};
struct SYSTEMTIME
{
    WORD wYear, wMonth, wDayOfWeek, wDay, wHour, wMinute, wSecond, wMilliseconds;
};
struct WIN32_FIND_DATAA
{
    DWORD dwFileAttributes;
    FILETIME ftCreationTime, ftLastAccessTime, ftLastWriteTime;
    DWORD nFileSizeHigh, nFileSizeLow, dwReserved0, dwReserved1;
    char cFileName[260];
    char cAlternateFileName[14];
};
static_assert(sizeof(WIN32_FIND_DATAA) == 320);
union ULARGE_INTEGER
{
    uint64_t QuadPart;
};
HANDLE CreateFileW(const char* path, DWORD access, DWORD share, void* security, DWORD disposition, DWORD flags, HANDLE pattern);
BOOL CloseHandle(HANDLE file);
BOOL ReadFile(HANDLE file, void* data, DWORD bytes, DWORD* done, void* overlapped);
BOOL WriteFile(HANDLE file, const void* data, DWORD bytes, DWORD* done, void* overlapped);
DWORD SetFilePointer(HANDLE file, LONG low, LONG* high, DWORD from);
BOOL SetEndOfFile(HANDLE file);
BOOL FlushFileBuffers(HANDLE file);
DWORD GetFileSize(HANDLE file, DWORD* high);
BOOL GetFileTime(HANDLE file, FILETIME* created, FILETIME* read, FILETIME* written);
BOOL SetFileAttributesW(const char* path, DWORD attributes);
HANDLE FindFirstFileA(const char* pattern, WIN32_FIND_DATAA* found);
BOOL FindNextFileA(HANDLE search, WIN32_FIND_DATAA* found);
BOOL FindClose(HANDLE search);
BOOL GetDiskFreeSpaceExW(const char* folder, ULARGE_INTEGER* available, ULARGE_INTEGER* total, ULARGE_INTEGER* free);

// The C runtime's file calls that take wide text. Paths are UTF-8 here.
FILE* _wfopen(const char* path, const wchar_t* mode);
enum { _SH_DENYNO = 0x40 };
FILE* _wfsopen(const char* path, const wchar_t* mode, int share); // T and D: gone once closed
int _fileno(FILE* file);
intptr_t _get_osfhandle(int file);
HANDLE GetCurrentProcess();
DWORD GetCurrentProcessId();
BOOL DuplicateHandle(HANDLE from, HANDLE file, HANDLE to, HANDLE* copy, DWORD access, BOOL inherit, DWORD options);
// Without case, and with either slash.
int _wcsicmp(const char* path, const wchar_t* text);
int _stricmp(const char* a, const char* b);
int _strnicmp(const char* a, const char* b, size_t count);

// Time
struct TIME_ZONE_INFORMATION
{
    LONG Bias;
    WCHAR StandardName[32];
    SYSTEMTIME StandardDate;
    LONG StandardBias;
    WCHAR DaylightName[32];
    SYSTEMTIME DaylightDate;
    LONG DaylightBias;
};
static_assert(sizeof(TIME_ZONE_INFORMATION) == 172);
void GetLocalTime(SYSTEMTIME* time);
void GetSystemTime(SYSTEMTIME* time);
void GetSystemTimeAsFileTime(FILETIME* time);
DWORD GetTimeZoneInformation(TIME_ZONE_INFORMATION* zone);
BOOL FileTimeToLocalFileTime(const FILETIME* from, FILETIME* to);
BOOL FileTimeToSystemTime(const FILETIME* from, SYSTEMTIME* to);
BOOL FileTimeToDosDateTime(const FILETIME* from, WORD* date, WORD* time);
BOOL DosDateTimeToFileTime(WORD date, WORD time, FILETIME* to);
ULONGLONG GetTickCount64();

// Text
enum : DWORD
{
    CP_ACP = 0, CP_OEMCP = 1, CP_THREAD_ACP = 3, CP_UTF8 = 65001, LOCALE_USER_DEFAULT = 0x400, LOCALE_SYSTEM_DEFAULT = 0x800,
    MB_PRECOMPOSED = 1, MB_ERR_INVALID_CHARS = 8, CT_CTYPE1 = 1, CT_CTYPE2 = 2, CT_CTYPE3 = 4,
    LCMAP_LOWERCASE = 0x100, LCMAP_UPPERCASE = 0x200, LCMAP_SORTKEY = 0x400, NORM_IGNORECASE = 1, SORT_STRINGSORT = 0x1000,
    CSTR_LESS_THAN = 1, CSTR_EQUAL = 2, CSTR_GREATER_THAN = 3,
    FORMAT_MESSAGE_ALLOCATE_BUFFER = 0x100, FORMAT_MESSAGE_IGNORE_INSERTS = 0x200, FORMAT_MESSAGE_FROM_SYSTEM = 0x1000,
    VER_PLATFORM_WIN32_NT = 2
};
struct CPINFO
{
    UINT MaxCharSize;
    BYTE DefaultChar[2];
    BYTE LeadByte[12];
};
BOOL GetCPInfo(UINT page, CPINFO* info);
int MultiByteToWideChar(UINT page, DWORD flags, const char* text, int bytes, WCHAR* out, int capacity);
int MultiByteToWideChar(UINT page, DWORD flags, const char* text, int bytes, wchar_t* out, int capacity);
int WideCharToMultiByte(UINT page, DWORD flags, const WCHAR* text, int count, char* out, int capacity, const char* missing, BOOL* used_missing);
BOOL GetStringTypeExA(LCID locale, DWORD kind, const char* text, int count, WORD* types);
BOOL GetStringTypeW(DWORD kind, const WCHAR* text, int count, WORD* types);
int LCMapStringA(LCID locale, DWORD flags, const char* text, int count, char* out, int capacity);
int LCMapStringW(LCID locale, DWORD flags, const WCHAR* text, int count, WCHAR* out, int capacity);
int CompareStringA(LCID locale, DWORD flags, const char* a, int a_count, const char* b, int b_count);
int CompareStringW(LCID locale, DWORD flags, const WCHAR* a, int a_count, const WCHAR* b, int b_count);
DWORD FormatMessageA(DWORD flags, const void* source, DWORD message, DWORD language, char* out, DWORD capacity, void* arguments);
DWORD CharUpperBuffA(char* text, DWORD count);

// Keyboard, always with a US layout
enum { MAPVK_VK_TO_VSC = 0, MAPVK_VSC_TO_VK = 1, MAPVK_VK_TO_CHAR = 2, KLF_NOTELLSHELL = 0x80 };
HKL LoadKeyboardLayoutW(const wchar_t* name, UINT flags);
UINT MapVirtualKeyExW(UINT code, UINT kind, HKL layout);
UINT MapVirtualKeyA(UINT code, UINT kind);
int GetKeyNameTextA(LONG key, char* out, int capacity);
int ToAscii(UINT key, UINT scan, const BYTE* state, WORD* out, UINT flags);
enum
{
    VK_LBUTTON = 1, VK_RBUTTON = 2, VK_CANCEL = 3, VK_MBUTTON = 4, VK_XBUTTON1 = 5, VK_XBUTTON2 = 6, VK_BACK = 8, VK_TAB = 9, VK_RETURN = 13,
    VK_SHIFT = 16, VK_CONTROL = 17, VK_MENU = 18, VK_PAUSE = 19, VK_CAPITAL = 20, VK_ESCAPE = 27, VK_SPACE = 32, VK_PRIOR = 33, VK_NEXT = 34,
    VK_END = 35, VK_HOME = 36, VK_LEFT = 37, VK_UP = 38, VK_RIGHT = 39, VK_DOWN = 40, VK_SNAPSHOT = 44, VK_INSERT = 45, VK_DELETE = 46,
    VK_LWIN = 91, VK_RWIN = 92, VK_NUMPAD0 = 96, VK_MULTIPLY = 106, VK_ADD = 107, VK_SUBTRACT = 109, VK_DECIMAL = 110, VK_DIVIDE = 111,
    VK_F1 = 112, VK_F2, VK_F3, VK_F4, VK_F5, VK_F6, VK_F7, VK_F8, VK_F9, VK_F10, VK_F11, VK_F12, VK_NUMLOCK = 144, VK_SCROLL = 145,
    VK_LSHIFT = 160, VK_RSHIFT, VK_LCONTROL, VK_RCONTROL, VK_LMENU, VK_RMENU
};

// Registry and threads
enum : DWORD
{
    REG_SZ = 1, REG_OPENED_EXISTING_KEY = 2, WAIT_OBJECT_0 = 0, WAIT_TIMEOUT = 258, WAIT_FAILED = 0xffffffffu, INFINITE = 0xffffffffu,
    STILL_ACTIVE = 259, CREATE_SUSPENDED = 4
};

// Window messages and metrics the game knows
enum : UINT
{
    WM_CREATE = 1, WM_DESTROY = 2, WM_MOVE = 3, WM_SIZE = 5, WM_ACTIVATE = 6, WM_SETFOCUS = 7, WM_KILLFOCUS = 8, WM_PAINT = 15, WM_CLOSE = 16,
    WM_QUIT = 18, WM_ERASEBKGND = 20, WM_SHOWWINDOW = 24, WM_ACTIVATEAPP = 28, WM_SETCURSOR = 32, WM_WINDOWPOSCHANGED = 71, WM_NCCREATE = 129,
    WM_NCDESTROY = 130, WM_KEYDOWN = 256, WM_KEYUP = 257, WM_CHAR = 258, WM_SYSKEYDOWN = 260, WM_SYSKEYUP = 261, WM_SYSCHAR = 262,
    WM_COMMAND = 273, WM_SYSCOMMAND = 274, WM_TIMER = 275, WM_MOUSEMOVE = 512, WM_LBUTTONDOWN = 513, WM_LBUTTONUP = 514, WM_LBUTTONDBLCLK = 515,
    WM_RBUTTONDOWN = 516, WM_RBUTTONUP = 517, WM_RBUTTONDBLCLK = 518, WM_MBUTTONDOWN = 519, WM_MBUTTONUP = 520, WM_MOUSEWHEEL = 522,
    MK_LBUTTON = 1, MK_RBUTTON = 2, MK_MBUTTON = 16
};
enum
{
    SM_CXSCREEN = 0, SM_CYSCREEN = 1, SM_CYCAPTION = 4, SM_CXBORDER = 5, SM_CYBORDER = 6, SM_CXFIXEDFRAME = 7, SM_CYFIXEDFRAME = 8,
    SM_CXFULLSCREEN = 16, SM_CYFULLSCREEN = 17, SM_MOUSEPRESENT = 19, SM_CXFRAME = 32, SM_CYFRAME = 33, SM_CMOUSEBUTTONS = 43,
    SM_MOUSEWHEELPRESENT = 75, SM_XVIRTUALSCREEN = 76, SM_YVIRTUALSCREEN = 77, SM_CXVIRTUALSCREEN = 78, SM_CYVIRTUALSCREEN = 79, SM_CMONITORS = 80,
    SM_CXDOUBLECLK = 36, SM_CYDOUBLECLK = 37, GWL_STYLE = -16, GWL_EXSTYLE = -20, SW_HIDE = 0,
    IDOK = 1, IDCANCEL = 2, PM_NOREMOVE = 0, PM_REMOVE = 1
};

enum
{
    SWP_NOSIZE = 1, SWP_NOMOVE = 2, WA_ACTIVE = 1, DLL_PROCESS_ATTACH = 1, HORZRES = 8, VERTRES = 10, BITSPIXEL = 12, PLANES = 14
};
enum : DWORD
{
    ENUM_CURRENT_SETTINGS = 0xffffffffu, ENUM_REGISTRY_SETTINGS = 0xfffffffeu,
    DM_BITSPERPEL = 0x40000, DM_PELSWIDTH = 0x80000, DM_PELSHEIGHT = 0x100000, DM_DISPLAYFREQUENCY = 0x400000
};
struct DEVMODEA
{
    BYTE dmDeviceName[32];
    WORD dmSpecVersion, dmDriverVersion, dmSize, dmDriverExtra;
    DWORD dmFields;
    BYTE dmPrinter[26];
    BYTE dmFormName[32];
    WORD dmLogPixels;
    DWORD dmBitsPerPel, dmPelsWidth, dmPelsHeight, dmDisplayFlags, dmDisplayFrequency, dmUnused[8];
};
static_assert(sizeof(DEVMODEA) == 156 && offsetof(DEVMODEA, dmBitsPerPel) == 104);

// Memory of the computer
struct MEMORYSTATUSEX
{
    DWORD dwLength;
    ULONGLONG ullAvailPhys, ullAvailPageFile;
};
BOOL GlobalMemoryStatusEx(MEMORYSTATUSEX* memory);
// Resources: tools/embed_resources.py puts the files of the .rc scripts into the program.
#define MAKEINTRESOURCEA(id) (reinterpret_cast<const char*>(uintptr_t(id)))
#define MAKEINTRESOURCEW(id) (reinterpret_cast<const wchar_t*>(uintptr_t(id)))
HRSRC FindResourceA(HMODULE module, const char* name, const char* type);
HRSRC FindResourceW(HMODULE module, const wchar_t* name, const wchar_t* type);
HGLOBAL LoadResource(HMODULE module, HRSRC resource);
void* LockResource(HGLOBAL data);
DWORD SizeofResource(HMODULE module, HRSRC resource);

// Process
enum { MB_OK = 0, MB_ICONERROR = 0x10 };
int MessageBoxA(void* window, const char* text, const char* caption, UINT flags);
[[noreturn]] void TerminateProcess(HANDLE process, UINT code);
inline void FreeConsole() {}
