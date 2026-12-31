#include "embedded.h"
#include "windows_tables.h"
#include <SDL3/SDL.h>
#include <windows.h>
#include <algorithm>
#include <cerrno>
#include <ctime>
#include <cwctype>
#include <fcntl.h>
#include <fnmatch.h>
#include <strings.h>
#include <string>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <vector>

namespace
{
namespace fs = std::filesystem;

thread_local DWORD last_error = 0;

DWORD error_of(int code)
{
    switch (code)
    {
    case 0: return ERROR_SUCCESS;
    case ENOENT: return ERROR_FILE_NOT_FOUND;
    case ENOTDIR: return ERROR_PATH_NOT_FOUND;
    case EACCES: case EPERM: case EROFS: case EISDIR: return ERROR_ACCESS_DENIED;
    case EBADF: return ERROR_INVALID_HANDLE;
    case ENOMEM: return ERROR_NOT_ENOUGH_MEMORY;
    case EEXIST: return ERROR_FILE_EXISTS;
    case ENOSPC: case EDQUOT: return ERROR_DISK_FULL;
    case EINVAL: return ERROR_INVALID_PARAMETER;
    default: return ERROR_GEN_FAILURE;
    }
}

BOOL result(bool ok)
{
    if (!ok)
        last_error = error_of(errno);
    return ok;
}

// A file handle is its descriptor plus one, so that neither null nor INVALID_HANDLE_VALUE names a file.
int descriptor(HANDLE file)
{
    return static_cast<int>(reinterpret_cast<intptr_t>(file)) - 1;
}

HANDLE handle(int file)
{
    return file < 0 ? INVALID_HANDLE_VALUE : reinterpret_cast<HANDLE>(static_cast<intptr_t>(file) + 1);
}

// Windows counts 100 ns steps since 1601.
constexpr uint64_t unix_epoch = 116444736000000000ull;

FILETIME file_time(uint64_t ticks)
{
    return {static_cast<DWORD>(ticks), static_cast<DWORD>(ticks >> 32)};
}

FILETIME file_time(const timespec& time)
{
    return file_time(unix_epoch + static_cast<uint64_t>(time.tv_sec) * 10000000ull + static_cast<uint64_t>(time.tv_nsec) / 100);
}

uint64_t ticks_of(const FILETIME& time)
{
    return static_cast<uint64_t>(time.dwHighDateTime) << 32 | time.dwLowDateTime;
}

SYSTEMTIME system_time(const tm& parts, unsigned milliseconds)
{
    return {static_cast<WORD>(parts.tm_year + 1900), static_cast<WORD>(parts.tm_mon + 1), static_cast<WORD>(parts.tm_wday), static_cast<WORD>(parts.tm_mday),
            static_cast<WORD>(parts.tm_hour), static_cast<WORD>(parts.tm_min), static_cast<WORD>(parts.tm_sec), static_cast<WORD>(milliseconds)};
}

long zone_offset()
{
    const time_t now = time(nullptr);
    tm parts{};
    localtime_r(&now, &parts);
    return parts.tm_gmtoff;
}

struct Search
{
    std::vector<WIN32_FIND_DATAA> found;
    size_t next = 0;
};

// The wide character of a byte, and the byte of a wide character or -1.
const uint16_t* page_table(UINT page)
{
    return page == 437 || page == CP_OEMCP ? oem_to_wide : latin_to_wide;
}

int byte_of(UINT page, uint32_t character)
{
    if (character < 128)
        return static_cast<int>(character);
    const uint16_t* table = page_table(page);
    for (int i = 128; i < 256; ++i)
    {
        if (table[i] == character)
            return i;
    }
    return -1;
}

template<typename T> int length_of(const T* text)
{
    int count = 0;
    while (text[count])
        ++count;
    return count + 1;
}

template<typename T> int to_wide(UINT page, DWORD flags, const char* text, int bytes, T* out, int capacity)
{
    if (!text || !bytes)
    {
        last_error = ERROR_INVALID_PARAMETER;
        return 0;
    }
    if (bytes < 0)
        bytes = length_of(text);
    int count = 0;
    auto put = [&](uint32_t character)
    {
        if (capacity && count < capacity)
            out[count] = static_cast<T>(character);
        ++count;
    };
    for (int i = 0; i < bytes; ++i)
    {
        const uint8_t lead = static_cast<uint8_t>(text[i]);
        if (page != CP_UTF8 || lead < 0x80)
        {
            put(page == CP_UTF8 ? lead : page_table(page)[lead]);
            continue;
        }
        const int extra = lead >= 0xf0 && lead < 0xf5 ? 3 : lead >= 0xe0 ? 2 : lead >= 0xc2 ? 1 : 0;
        uint32_t character = lead & (0x3f >> extra);
        bool good = extra && lead < 0xf5 && i + extra < bytes;
        for (int k = 1; good && k <= extra; ++k)
        {
            good = (text[i + k] & 0xc0) == 0x80;
            character = character << 6 | (text[i + k] & 0x3f);
        }
        if (!good)
        {
            if (flags & MB_ERR_INVALID_CHARS)
            {
                last_error = ERROR_NO_UNICODE_TRANSLATION;
                return 0;
            }
            put(0xfffd);
            continue;
        }
        i += extra;
        if (character > 0xffff && sizeof(T) == 2)
        {
            put(0xd800 + ((character - 0x10000) >> 10));
            put(0xdc00 + ((character - 0x10000) & 0x3ff));
        }
        else
            put(character);
    }
    if (capacity && count > capacity)
    {
        last_error = ERROR_INSUFFICIENT_BUFFER;
        return 0;
    }
    return count;
}

uint16_t type_of(DWORD kind, uint32_t character)
{
    const int byte = byte_of(CP_ACP, character);
    if (byte < 0)
        return kind == CT_CTYPE1 && std::iswalpha(static_cast<wint_t>(character)) ? 0x300 : 0;
    return kind == CT_CTYPE1 ? character_type_1[byte] : kind == CT_CTYPE2 ? character_type_2[byte] : character_type_4[byte];
}

struct Weight
{
    uint32_t alphabetic, special;
    uint8_t diacritic, letter_case;
};

Weight weight_of(uint32_t character)
{
    const int byte = byte_of(CP_ACP, character);
    if (byte < 0)
        return {0xf0000000u + character, 0, 2, 2};
    return {sort_alphabetic[byte], sort_special[byte], sort_diacritic[byte], sort_case[byte]};
}

template<typename Reader> int compare(DWORD flags, int a_count, int b_count, Reader reader)
{
    // Letters decide first, then accents, then case, then the punctuation Windows skips in a word sort.
    std::vector<Weight> weights[2];
    for (int side = 0; side < 2; ++side)
    {
        const int count = side ? b_count : a_count;
        for (int i = 0; i < count; ++i)
        {
            const uint32_t character = reader(side, i);
            if (character)
                weights[side].push_back(weight_of(character));
        }
    }
    auto order = [&](auto value, bool skip_zero)
    {
        std::vector<uint32_t> keys[2];
        for (int side = 0; side < 2; ++side)
        {
            for (const Weight& weight : weights[side])
            {
                if (const uint32_t key = value(weight); key || !skip_zero)
                    keys[side].push_back(key);
            }
        }
        return keys[0] < keys[1] ? CSTR_LESS_THAN : keys[1] < keys[0] ? CSTR_GREATER_THAN : CSTR_EQUAL;
    };
    auto decided = order([](const Weight& w) { return w.alphabetic; }, true);
    if (decided == CSTR_EQUAL)
        decided = order([](const Weight& w) { return w.alphabetic ? static_cast<uint32_t>(w.diacritic) : 0u; }, true);
    if (decided == CSTR_EQUAL && !(flags & NORM_IGNORECASE))
        decided = order([](const Weight& w) { return w.alphabetic ? static_cast<uint32_t>(w.letter_case) : 0u; }, true);
    if (decided == CSTR_EQUAL)
        decided = order([](const Weight& w) { return w.special; }, false);
    return decided;
}

uint32_t change_case(uint32_t character, DWORD flags)
{
    const int byte = byte_of(CP_ACP, character);
    if (byte >= 0)
        return latin_to_wide[flags & LCMAP_LOWERCASE ? latin_lower[byte] : flags & LCMAP_UPPERCASE ? latin_upper[byte] : byte];
    const wint_t wide = static_cast<wint_t>(character);
    return static_cast<uint32_t>(flags & LCMAP_LOWERCASE ? std::towlower(wide) : flags & LCMAP_UPPERCASE ? std::towupper(wide) : wide);
}

// The sort key has the same order as compare, as bytes.
template<typename Reader> std::vector<uint8_t> sort_key(DWORD flags, int count, Reader reader)
{
    std::vector<uint8_t> letters, accents, cases, special;
    for (int i = 0; i < count; ++i)
    {
        const uint32_t character = reader(i);
        if (!character)
            continue;
        const Weight weight = weight_of(character);
        for (int shift = 24; shift >= 0; shift -= 8)
        {
            if (const uint8_t part = static_cast<uint8_t>(weight.alphabetic >> shift))
                letters.push_back(part);
        }
        if (weight.alphabetic)
        {
            accents.push_back(weight.diacritic);
            cases.push_back(weight.letter_case);
        }
        else
            special.insert(special.end(), {static_cast<uint8_t>(weight.special >> 8), static_cast<uint8_t>(weight.special)});
    }
    auto trim = [](std::vector<uint8_t>& part)
    {
        while (!part.empty() && part.back() == 2)
            part.pop_back();
    };
    trim(accents);
    trim(cases);
    if (flags & NORM_IGNORECASE)
        cases.clear();
    std::vector<uint8_t> key = letters;
    for (const auto* part : {&accents, &cases})
    {
        key.push_back(1);
        key.insert(key.end(), part->begin(), part->end());
    }
    key.insert(key.end(), {1, 1});
    key.insert(key.end(), special.begin(), special.end());
    key.push_back(0);
    return key;
}

template<typename T> int map_string(UINT page, DWORD flags, const T* text, int count, T* out, int capacity)
{
    if (!text || !count)
    {
        last_error = ERROR_INVALID_PARAMETER;
        return 0;
    }
    if (count < 0)
        count = length_of(text);
    auto read = [&](int i) -> uint32_t
    {
        if constexpr (sizeof(T) == 1)
            return page_table(page)[static_cast<uint8_t>(text[i])];
        else
            return text[i];
    };
    if (flags & LCMAP_SORTKEY)
    {
        const std::vector<uint8_t> key = sort_key(flags, count, read);
        if (!capacity)
            return static_cast<int>(key.size());
        if (static_cast<size_t>(capacity) < key.size())
        {
            last_error = ERROR_INSUFFICIENT_BUFFER;
            return 0;
        }
        std::memcpy(out, key.data(), key.size());
        return static_cast<int>(key.size());
    }
    if (!capacity)
        return count;
    if (capacity < count)
    {
        last_error = ERROR_INSUFFICIENT_BUFFER;
        return 0;
    }
    for (int i = 0; i < count; ++i)
    {
        const uint32_t changed = change_case(read(i), flags);
        if constexpr (sizeof(T) == 1)
        {
            const int byte = byte_of(page, changed);
            out[i] = byte < 0 ? text[i] : static_cast<T>(byte);
        }
        else
            out[i] = static_cast<T>(changed);
    }
    return count;
}

std::string narrow_mode(const wchar_t* mode, bool& temporary)
{
    std::string text;
    for (; *mode; ++mode)
    {
        if (*mode == L'T' || *mode == L'D')
            temporary = true;
        else
            text += static_cast<char>(*mode);
    }
    return text;
}

template<typename T> const Embedded_file* find_embedded(const T* name)
{
    const uintptr_t id = reinterpret_cast<uintptr_t>(name);
    for (const Embedded_file* file = embedded_files; file->data; ++file)
    {
        if (id < 0x10000)
        {
            if (!file->name && file->id == static_cast<int>(id))
                return file;
            continue;
        }
        if (!file->name)
            continue;
        size_t i = 0;
        while (name[i] && file->name[i] && std::towupper(static_cast<wint_t>(name[i])) == std::towupper(static_cast<wint_t>(file->name[i])))
            ++i;
        if (!name[i] && !file->name[i])
            return file;
    }
    last_error = ERROR_FILE_NOT_FOUND;
    return nullptr;
}
}

DWORD GetLastError()
{
    return last_error;
}

void SetLastError(DWORD error)
{
    last_error = error;
}

HANDLE CreateFileW(const char* path, DWORD access, DWORD, void*, DWORD disposition, DWORD, HANDLE)
{
    const bool reads = access & (GENERIC_READ | GENERIC_ALL), writes = access & (GENERIC_WRITE | GENERIC_ALL);
    int flags = O_CLOEXEC | (writes ? (reads ? O_RDWR : O_WRONLY) : O_RDONLY);
    if (disposition == CREATE_NEW)
        flags |= O_CREAT | O_EXCL;
    else if (disposition == CREATE_ALWAYS)
        flags |= O_CREAT | O_TRUNC;
    else if (disposition == OPEN_ALWAYS)
        flags |= O_CREAT;
    else if (disposition == TRUNCATE_EXISTING)
        flags |= O_TRUNC;
    const int file = ::open(path, flags, 0666);
    struct stat info{};
    if (file >= 0 && ::fstat(file, &info) == 0 && S_ISDIR(info.st_mode))
    {
        ::close(file);
        last_error = ERROR_ACCESS_DENIED;
        return INVALID_HANDLE_VALUE;
    }
    result(file >= 0);
    return handle(file);
}

BOOL CloseHandle(HANDLE file)
{
    return result(::close(descriptor(file)) == 0);
}

BOOL ReadFile(HANDLE file, void* data, DWORD bytes, DWORD* done, void*)
{
    DWORD total = 0;
    while (total < bytes)
    {
        const ssize_t got = ::read(descriptor(file), static_cast<uint8_t*>(data) + total, bytes - total);
        if (got < 0 && errno == EINTR)
            continue;
        if (got < 0)
        {
            *done = total;
            return result(false);
        }
        if (!got)
            break;
        total += static_cast<DWORD>(got);
    }
    *done = total;
    return TRUE;
}

BOOL WriteFile(HANDLE file, const void* data, DWORD bytes, DWORD* done, void*)
{
    DWORD total = 0;
    while (total < bytes)
    {
        const ssize_t put = ::write(descriptor(file), static_cast<const uint8_t*>(data) + total, bytes - total);
        if (put < 0 && errno == EINTR)
            continue;
        if (put < 0)
        {
            *done = total;
            return result(false);
        }
        total += static_cast<DWORD>(put);
    }
    *done = total;
    return TRUE;
}

DWORD SetFilePointer(HANDLE file, LONG low, LONG* high, DWORD from)
{
    const int64_t distance = high ? static_cast<int64_t>(static_cast<uint64_t>(static_cast<uint32_t>(*high)) << 32 | static_cast<uint32_t>(low)) : low;
    const off_t place = ::lseek(descriptor(file), distance, from == FILE_BEGIN ? SEEK_SET : from == FILE_CURRENT ? SEEK_CUR : SEEK_END);
    if (place < 0)
    {
        last_error = errno == EINVAL ? static_cast<DWORD>(ERROR_NEGATIVE_SEEK) : error_of(errno);
        return INVALID_SET_FILE_POINTER;
    }
    if (high)
        *high = static_cast<LONG>(place >> 32);
    return static_cast<DWORD>(place);
}

BOOL SetEndOfFile(HANDLE file)
{
    const off_t place = ::lseek(descriptor(file), 0, SEEK_CUR);
    return result(place >= 0 && ::ftruncate(descriptor(file), place) == 0);
}

BOOL FlushFileBuffers(HANDLE file)
{
    return result(::fsync(descriptor(file)) == 0);
}

DWORD GetFileSize(HANDLE file, DWORD* high)
{
    struct stat info{};
    if (!result(::fstat(descriptor(file), &info) == 0))
        return 0xffffffffu;
    if (high)
        *high = static_cast<DWORD>(static_cast<uint64_t>(info.st_size) >> 32);
    return static_cast<DWORD>(info.st_size);
}

BOOL GetFileTime(HANDLE file, FILETIME* created, FILETIME* read, FILETIME* written)
{
    struct stat info{};
    if (!result(::fstat(descriptor(file), &info) == 0))
        return FALSE;
    *created = file_time(info.st_mtim); // Linux has no portable creation time
    *read = file_time(info.st_atim);
    *written = file_time(info.st_mtim);
    return TRUE;
}

BOOL SetFileAttributesW(const char* path, DWORD attributes)
{
    struct stat info{};
    if (!result(::stat(path, &info) == 0))
        return FALSE;
    const mode_t mode = attributes & FILE_ATTRIBUTE_READONLY ? info.st_mode & ~static_cast<mode_t>(0222) : info.st_mode | 0200;
    return result(::chmod(path, mode & 07777) == 0);
}

HANDLE FindFirstFileA(const char* pattern, WIN32_FIND_DATAA* found)
{
    const fs::path path(pattern);
    std::string wanted = path.filename().string();
    const fs::path folder = path.parent_path();
    if (wanted == "*.*")
        wanted = "*"; // also matches names without a dot, as on Windows
    const bool wildcard = wanted.find_first_of("*?") != std::string::npos;
    // Only * and ? are special in a Windows pattern.
    std::string expression;
    for (const char ch : wanted)
    {
        if (ch == '[' || ch == ']' || ch == '\\')
            expression += '\\';
        expression += ch;
    }
    std::vector<std::string> names;
    std::error_code error;
    for (const auto& entry : fs::directory_iterator(folder, error))
        names.push_back(entry.path().filename().string());
    if (error)
    {
        last_error = ERROR_PATH_NOT_FOUND;
        return INVALID_HANDLE_VALUE;
    }
    std::sort(names.begin(), names.end(), [](const std::string& a, const std::string& b) { return ::strcasecmp(a.c_str(), b.c_str()) < 0; });
    if (wildcard)
        names.insert(names.begin(), {".", ".."});
    auto search = std::make_unique<Search>();
    for (const std::string& name : names)
    {
        struct stat info{};
        if (name.size() >= sizeof(found->cFileName) || ::fnmatch(expression.c_str(), name.c_str(), FNM_CASEFOLD) || ::stat((folder / name).c_str(), &info))
            continue;
        WIN32_FIND_DATAA data{};
        const bool is_folder = S_ISDIR(info.st_mode);
        data.dwFileAttributes = is_folder ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_ARCHIVE;
        if (!(info.st_mode & 0200))
            data.dwFileAttributes |= FILE_ATTRIBUTE_READONLY;
        data.ftCreationTime = data.ftLastWriteTime = file_time(info.st_mtim);
        data.ftLastAccessTime = file_time(info.st_atim);
        if (!is_folder)
        {
            data.nFileSizeHigh = static_cast<DWORD>(static_cast<uint64_t>(info.st_size) >> 32);
            data.nFileSizeLow = static_cast<DWORD>(info.st_size);
        }
        std::memcpy(data.cFileName, name.c_str(), name.size() + 1);
        search->found.push_back(data);
    }
    if (search->found.empty())
    {
        last_error = ERROR_FILE_NOT_FOUND;
        return INVALID_HANDLE_VALUE;
    }
    *found = search->found[search->next++];
    return search.release();
}

BOOL FindNextFileA(HANDLE search, WIN32_FIND_DATAA* found)
{
    auto& state = *static_cast<Search*>(search);
    if (state.next >= state.found.size())
    {
        last_error = ERROR_NO_MORE_FILES;
        return FALSE;
    }
    *found = state.found[state.next++];
    return TRUE;
}

BOOL FindClose(HANDLE search)
{
    delete static_cast<Search*>(search);
    return TRUE;
}

BOOL GetDiskFreeSpaceExW(const char* folder, ULARGE_INTEGER* available, ULARGE_INTEGER* total, ULARGE_INTEGER* free)
{
    struct statvfs info{};
    if (!result(::statvfs(folder, &info) == 0))
        return FALSE;
    available->QuadPart = static_cast<uint64_t>(info.f_bavail) * info.f_frsize;
    total->QuadPart = static_cast<uint64_t>(info.f_blocks) * info.f_frsize;
    free->QuadPart = static_cast<uint64_t>(info.f_bfree) * info.f_frsize;
    return TRUE;
}

FILE* _wfopen(const char* path, const wchar_t* mode)
{
    return _wfsopen(path, mode, _SH_DENYNO);
}

FILE* _wfsopen(const char* path, const wchar_t* mode, int)
{
    bool temporary = false;
    const std::string text = narrow_mode(mode, temporary) + "e"; // not inherited by a started program
    FILE* file = std::fopen(path, text.c_str());
    // An unlinked file lives until its last handle closes, even after a crash.
    if (file && temporary)
        ::unlink(path);
    return file;
}

int _fileno(FILE* file)
{
    return ::fileno(file);
}

intptr_t _get_osfhandle(int file)
{
    return reinterpret_cast<intptr_t>(handle(file));
}

HANDLE GetCurrentProcess()
{
    return INVALID_HANDLE_VALUE;
}

DWORD GetCurrentProcessId()
{
    return static_cast<DWORD>(::getpid());
}

BOOL DuplicateHandle(HANDLE, HANDLE file, HANDLE, HANDLE* copy, DWORD, BOOL, DWORD)
{
    const int own = ::fcntl(descriptor(file), F_DUPFD_CLOEXEC, 0);
    *copy = handle(own);
    return result(own >= 0);
}

int _wcsicmp(const char* path, const wchar_t* text)
{
    auto plain = [](uint32_t character) { return character == '/' ? uint32_t('\\') : static_cast<uint32_t>(std::towlower(static_cast<wint_t>(character))); };
    for (;; ++path, ++text)
    {
        const uint32_t a = plain(static_cast<uint8_t>(*path)), b = plain(static_cast<uint32_t>(*text));
        if (a != b || !a)
            return a < b ? -1 : a > b;
    }
}

int _stricmp(const char* a, const char* b)
{
    return ::strcasecmp(a, b);
}

int _strnicmp(const char* a, const char* b, size_t count)
{
    return ::strncasecmp(a, b, count);
}

void GetLocalTime(SYSTEMTIME* time)
{
    timespec now{};
    ::clock_gettime(CLOCK_REALTIME, &now);
    tm parts{};
    ::localtime_r(&now.tv_sec, &parts);
    *time = system_time(parts, static_cast<unsigned>(now.tv_nsec / 1000000));
}

void GetSystemTime(SYSTEMTIME* time)
{
    timespec now{};
    ::clock_gettime(CLOCK_REALTIME, &now);
    tm parts{};
    ::gmtime_r(&now.tv_sec, &parts);
    *time = system_time(parts, static_cast<unsigned>(now.tv_nsec / 1000000));
}

void GetSystemTimeAsFileTime(FILETIME* time)
{
    timespec now{};
    ::clock_gettime(CLOCK_REALTIME, &now);
    *time = file_time(now);
}

// The current offset stands for the whole year, which is what the game's file dates and clock need.
DWORD GetTimeZoneInformation(TIME_ZONE_INFORMATION* zone)
{
    *zone = {};
    zone->Bias = static_cast<LONG>(-zone_offset() / 60);
    return 0;
}

BOOL FileTimeToLocalFileTime(const FILETIME* from, FILETIME* to)
{
    *to = file_time(ticks_of(*from) + static_cast<uint64_t>(zone_offset() * 10000000ll));
    return TRUE;
}

BOOL FileTimeToSystemTime(const FILETIME* from, SYSTEMTIME* to)
{
    const int64_t ticks = static_cast<int64_t>(ticks_of(*from) - unix_epoch);
    time_t seconds = ticks / 10000000;
    int64_t rest = ticks % 10000000;
    if (rest < 0)
    {
        rest += 10000000;
        --seconds;
    }
    tm parts{};
    ::gmtime_r(&seconds, &parts);
    *to = system_time(parts, static_cast<unsigned>(rest / 10000));
    return TRUE;
}

BOOL FileTimeToDosDateTime(const FILETIME* from, WORD* date, WORD* time)
{
    // MS-DOS keeps even seconds, rounded up.
    const uint64_t ticks = ticks_of(*from) + 19999999;
    const FILETIME rounded = file_time(ticks - ticks % 20000000);
    SYSTEMTIME parts{};
    FileTimeToSystemTime(&rounded, &parts);
    if (parts.wYear < 1980 || parts.wYear > 2107)
    {
        last_error = ERROR_INVALID_PARAMETER;
        return FALSE;
    }
    *date = static_cast<WORD>((parts.wYear - 1980) << 9 | parts.wMonth << 5 | parts.wDay);
    *time = static_cast<WORD>(parts.wHour << 11 | parts.wMinute << 5 | parts.wSecond / 2);
    return TRUE;
}

BOOL DosDateTimeToFileTime(WORD date, WORD time, FILETIME* to)
{
    tm parts{};
    parts.tm_year = (date >> 9) + 80;
    parts.tm_mon = (date >> 5 & 15) - 1;
    parts.tm_mday = date & 31;
    parts.tm_hour = time >> 11;
    parts.tm_min = time >> 5 & 63;
    parts.tm_sec = (time & 31) * 2;
    if (parts.tm_mon < 0 || parts.tm_mon > 11 || !parts.tm_mday || parts.tm_hour > 23 || parts.tm_min > 59 || parts.tm_sec > 59)
    {
        last_error = ERROR_INVALID_PARAMETER;
        return FALSE;
    }
    *to = file_time(timespec{::timegm(&parts), 0});
    return TRUE;
}

ULONGLONG GetTickCount64()
{
    timespec now{};
    ::clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<ULONGLONG>(now.tv_sec) * 1000 + static_cast<ULONGLONG>(now.tv_nsec) / 1000000;
}

BOOL GetCPInfo(UINT page, CPINFO* info)
{
    *info = {page == CP_UTF8 ? 4u : 1u, {'?', 0}, {}};
    return TRUE;
}

int MultiByteToWideChar(UINT page, DWORD flags, const char* text, int bytes, WCHAR* out, int capacity)
{
    return to_wide(page, flags, text, bytes, out, capacity);
}

int MultiByteToWideChar(UINT page, DWORD flags, const char* text, int bytes, wchar_t* out, int capacity)
{
    return to_wide(page, flags, text, bytes, out, capacity);
}

int WideCharToMultiByte(UINT page, DWORD, const WCHAR* text, int count, char* out, int capacity, const char* missing, BOOL* used_missing)
{
    if (!text || !count)
    {
        last_error = ERROR_INVALID_PARAMETER;
        return 0;
    }
    if (count < 0)
        count = length_of(text);
    if (used_missing)
        *used_missing = FALSE;
    std::string bytes;
    for (int i = 0; i < count; ++i)
    {
        uint32_t character = text[i];
        if (page != CP_UTF8)
        {
            const int byte = byte_of(page, character);
            if (byte < 0 && used_missing)
                *used_missing = TRUE;
            bytes += byte >= 0 ? static_cast<char>(byte) : missing ? *missing : '?';
            continue;
        }
        if (character >= 0xd800 && character < 0xdc00 && i + 1 < count)
            character = 0x10000 + ((character - 0xd800) << 10) + (text[++i] - 0xdc00);
        const int extra = character < 0x80 ? 0 : character < 0x800 ? 1 : character < 0x10000 ? 2 : 3;
        static constexpr uint8_t lead[] = {0, 0xc0, 0xe0, 0xf0};
        bytes += static_cast<char>(lead[extra] | character >> (6 * extra));
        for (int k = extra - 1; k >= 0; --k)
            bytes += static_cast<char>(0x80 | (character >> (6 * k) & 0x3f));
    }
    if (!capacity)
        return static_cast<int>(bytes.size());
    if (bytes.size() > static_cast<size_t>(capacity))
    {
        last_error = ERROR_INSUFFICIENT_BUFFER;
        return 0;
    }
    std::memcpy(out, bytes.data(), bytes.size());
    return static_cast<int>(bytes.size());
}

BOOL GetStringTypeExA(LCID, DWORD kind, const char* text, int count, WORD* types)
{
    if (count < 0)
        count = length_of(text);
    for (int i = 0; i < count; ++i)
        types[i] = type_of(kind, latin_to_wide[static_cast<uint8_t>(text[i])]);
    return TRUE;
}

BOOL GetStringTypeW(DWORD kind, const WCHAR* text, int count, WORD* types)
{
    if (count < 0)
        count = length_of(text);
    for (int i = 0; i < count; ++i)
        types[i] = type_of(kind, text[i]);
    return TRUE;
}

int LCMapStringA(LCID, DWORD flags, const char* text, int count, char* out, int capacity)
{
    return map_string(CP_ACP, flags, text, count, out, capacity);
}

int LCMapStringW(LCID, DWORD flags, const WCHAR* text, int count, WCHAR* out, int capacity)
{
    return map_string(CP_ACP, flags, text, count, out, capacity);
}

int CompareStringA(LCID, DWORD flags, const char* a, int a_count, const char* b, int b_count)
{
    return compare(flags, a_count < 0 ? length_of(a) : a_count, b_count < 0 ? length_of(b) : b_count,
                   [&](int side, int i) -> uint32_t { return latin_to_wide[static_cast<uint8_t>((side ? b : a)[i])]; });
}

int CompareStringW(LCID, DWORD flags, const WCHAR* a, int a_count, const WCHAR* b, int b_count)
{
    return compare(flags, a_count < 0 ? length_of(a) : a_count, b_count < 0 ? length_of(b) : b_count,
                   [&](int side, int i) -> uint32_t { return (side ? b : a)[i]; });
}

DWORD FormatMessageA(DWORD, const void*, DWORD message, DWORD, char* out, DWORD capacity, void*)
{
    struct Text
    {
        DWORD error;
        const char* text;
    };
    static constexpr Text texts[] =
    {
        {ERROR_SUCCESS, "The operation completed successfully.\r\n"},
        {ERROR_FILE_NOT_FOUND, "The system cannot find the file specified.\r\n"},
        {ERROR_PATH_NOT_FOUND, "The system cannot find the path specified.\r\n"},
        {ERROR_ACCESS_DENIED, "Access is denied.\r\n"},
        {ERROR_INVALID_HANDLE, "The handle is invalid.\r\n"},
        {ERROR_NOT_ENOUGH_MEMORY, "Not enough memory resources are available to process this command.\r\n"},
        {ERROR_NO_MORE_FILES, "There are no more files.\r\n"},
        {ERROR_FILE_EXISTS, "The file exists.\r\n"},
        {ERROR_INVALID_PARAMETER, "The parameter is incorrect.\r\n"},
        {ERROR_DISK_FULL, "There is not enough space on the disk.\r\n"},
        {ERROR_MOD_NOT_FOUND, "The specified module could not be found.\r\n"},
        {ERROR_PROC_NOT_FOUND, "The specified procedure could not be found.\r\n"},
        {ERROR_ALREADY_EXISTS, "Cannot create a file when that file already exists.\r\n"},
    };
    for (const Text& entry : texts)
    {
        const size_t size = std::strlen(entry.text);
        if (entry.error != message || size >= capacity)
            continue;
        std::memcpy(out, entry.text, size + 1);
        return static_cast<DWORD>(size);
    }
    last_error = ERROR_MR_MID_NOT_FOUND;
    return 0;
}

DWORD CharUpperBuffA(char* text, DWORD count)
{
    for (DWORD i = 0; i < count; ++i)
        text[i] = static_cast<char>(latin_upper[static_cast<uint8_t>(text[i])]);
    return count;
}

HKL LoadKeyboardLayoutW(const wchar_t*, UINT)
{
    return nullptr;
}

UINT MapVirtualKeyExW(UINT code, UINT kind, HKL)
{
    if (kind == MAPVK_VSC_TO_VK)
        return code < 128 ? scan_to_virtual[code] : 0;
    return code < 256 ? kind == MAPVK_VK_TO_VSC ? virtual_to_scan[code] : virtual_to_character[code] : 0;
}

UINT MapVirtualKeyA(UINT code, UINT kind)
{
    return MapVirtualKeyExW(code, kind, nullptr);
}

int GetKeyNameTextA(LONG key, char* out, int capacity)
{
    if (capacity <= 0)
        return 0;
    std::snprintf(out, static_cast<size_t>(capacity), "%s", key_names[(key >> 16 & 0x7f) | (key & 0x1000000 ? 0x80 : 0)]);
    return static_cast<int>(std::strlen(out));
}

int ToAscii(UINT key, UINT, const BYTE* state, WORD* out, UINT)
{
    if (key > 255)
        return 0;
    const bool shift = state[VK_SHIFT] & 0x80, control = state[VK_CONTROL] & 0x80, caps = state[VK_CAPITAL] & 1;
    if (control && !(state[VK_MENU] & 0x80))
    {
        if (key < 'A' || key > 'Z')
            return 0;
        *out = static_cast<WORD>(key - 'A' + 1);
        return 1;
    }
    const bool letter = key >= 'A' && key <= 'Z';
    const uint8_t character = shift != (caps && letter) ? character_shifted[key] : character_plain[key];
    *out = character;
    return character ? 1 : 0;
}

HRSRC FindResourceA(HMODULE, const char* name, const char*)
{
    return find_embedded(name);
}

HRSRC FindResourceW(HMODULE, const wchar_t* name, const wchar_t*)
{
    return find_embedded(name);
}

HGLOBAL LoadResource(HMODULE, HRSRC resource)
{
    return const_cast<unsigned char*>(resource->data);
}

void* LockResource(HGLOBAL data)
{
    return data;
}

DWORD SizeofResource(HMODULE, HRSRC resource)
{
    return static_cast<DWORD>(resource->end - resource->data);
}

int MessageBoxA(void*, const char* text, const char* caption, UINT flags)
{
    SDL_ShowSimpleMessageBox(flags & MB_ICONERROR ? SDL_MESSAGEBOX_ERROR : SDL_MESSAGEBOX_INFORMATION, caption, text, nullptr);
    return IDOK;
}

void TerminateProcess(HANDLE, UINT code)
{
    std::fflush(nullptr);
    ::_exit(static_cast<int>(code));
}

BOOL GlobalMemoryStatusEx(MEMORYSTATUSEX* memory)
{
    FILE* file = std::fopen("/proc/meminfo", "r");
    if (!file)
        return FALSE;
    unsigned long long available = 0, swap = 0;
    for (char line[256]; std::fgets(line, sizeof(line), file);)
    {
        std::sscanf(line, "MemAvailable: %llu kB", &available);
        std::sscanf(line, "SwapFree: %llu kB", &swap);
    }
    std::fclose(file);
    memory->ullAvailPhys = available * 1024;
    memory->ullAvailPageFile = (available + swap) * 1024;
    return available != 0;
}
