#include "files.h"
#include "fonts.h"
#include "d3d8.h"
#include "imports.h"
#include "threads.h"
#include "uncensored.h"
#include <algorithm>
#include <cctype>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <regex>
#include <sstream>
#include <windows.h>
#include "confession.h"

namespace
{
namespace fs = std::filesystem;

struct File
{
    HANDLE host = INVALID_HANDLE_VALUE;
    std::mutex cursor;
    bool writable = false;
    bool intro_stream = false;
    ~File()
    {
        if (host != INVALID_HANDLE_VALUE)
            ::CloseHandle(host);
    }
};

struct Search
{
    std::vector<WIN32_FIND_DATAA> found;
    size_t next = 0;
};

std::map<uint32_t, std::shared_ptr<File>> files;
std::map<uint32_t, Search> searches;
uint32_t next_handle = 0x1000;
std::string current_directory = guest_install;

std::string lower(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char ch) { return (char)std::tolower(ch); });
    return text;
}

// The path below the guest's install directory, without any "." or ".." left. False for a path outside it.
bool relative_path(const std::string& guest, fs::path& relative)
{
    std::string full = guest;
    std::replace(full.begin(), full.end(), '/', '\\');
    if (full.size() < 2 || full[1] != ':')
        full = !full.empty() && full[0] == '\\' ? std::string("C:") + full : current_directory + "\\" + full;
    std::vector<std::string> parts;
    size_t at = 0;
    while (at <= full.size())
    {
        size_t end = full.find('\\', at);
        if (end == std::string::npos)
            end = full.size();
        const std::string part = full.substr(at, end - at);
        at = end + 1;
        if (part.empty() || part == ".")
            continue;
        if (part == "..")
        {
            if (parts.size() > 1)
                parts.pop_back();
            continue;
        }
        // A colon past the drive would name an alternate data stream.
        if (!parts.empty() && part.find(':') != std::string::npos)
            return false;
        parts.push_back(part);
    }
    if (parts.size() < 2 || lower(parts[0]) != "c:" || lower(parts[1]) != "hitman2")
        return false;
    relative.clear();
    for (size_t i = 2; i < parts.size(); ++i)
        relative /= fs::path(parts[i]);
    return true;
}

bool is_file(const fs::path& path)
{
    std::error_code ignored;
    return fs::is_regular_file(path, ignored);
}

bool has_directory(const fs::path& path)
{
    std::error_code ignored;
    return fs::is_directory(path, ignored);
}

uint32_t fail(Cpu& c, uint32_t error, uint32_t result, unsigned arguments)
{
    thread_last_error() = error;
    return ret_stdcall(c, result, arguments);
}

File* file_of(uint32_t handle)
{
    auto found = files.find(handle);
    return found == files.end() ? nullptr : found->second.get();
}

uint32_t CreateFileA(Cpu& c)
{
    const std::string name = guest_string(arg(c, 0));
    const uint32_t access = arg(c, 1), disposition = arg(c, 4);
    const bool writing = (access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA)) != 0;
    fs::path relative;
    if (!relative_path(name, relative) || relative.empty())
    {
        log_line("CreateFileA(\"%s\"): outside the game's directory", name.c_str());
        return fail(c, ERROR_PATH_NOT_FOUND, 0xffffffffu, 7);
    }
    const fs::path own = host_path(game->userdata, relative), original = host_path(game->options.install, relative);
    const bool changes = writing || disposition == CREATE_ALWAYS || disposition == CREATE_NEW || disposition == TRUNCATE_EXISTING;
    fs::path source = original;
    auto file = std::make_shared<File>();
    if (changes)
    {
        std::error_code error;
        fs::create_directories(own.parent_path(), error);
        // A file of the install that the game changes is copied first; one it replaces only has to exist.
        const bool shipped = !is_file(own) && is_file(original);
        if (shipped && disposition == CREATE_NEW)
            return fail(c, ERROR_FILE_EXISTS, 0xffffffffu, 7);
        if (shipped && disposition != CREATE_ALWAYS)
        {
            fs::copy_file(original, own, error);
            ::SetFileAttributesW(own.c_str(), FILE_ATTRIBUTE_NORMAL);
        }
        file->host = ::CreateFileW(own.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
        file->writable = true;
    }
    else
    {
        if (is_file(own))
            source = own;
        else if (const fs::path uncensored = uncensored_file(relative); !uncensored.empty())
            source = uncensored;
        if (game->options.intro_monologue)
        {
            file->host = intro_file(source, relative);
            file->intro_stream = _wcsicmp(relative.c_str(), L"streams.wav") == 0;
        }
        if (game->options.confession && _wcsicmp(relative.c_str(), L"SCENES\\C0-1\\C0-1__MAIN.ZIP") == 0)
        {
            file->host = confession_archive(source);
            if (file->host == INVALID_HANDLE_VALUE)
                log_line("Gontranno: confession restoration unavailable for this archive, using the original");
        }
        if (file->host == INVALID_HANDLE_VALUE)
            file->host = ::CreateFileW(source.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    if (file->host == INVALID_HANDLE_VALUE)
    {
        const uint32_t error = ::GetLastError();
        log_line("CreateFileA(\"%s\", 0x%08x, %u): error %u", name.c_str(), access, disposition, error);
        return fail(c, error, 0xffffffffu, 7);
    }
    if (changes || source == own)
        uncensored_save(own, changes);
    font_archive(source);
    d3d8_enter_scene(c, name);
    const uint32_t handle = next_handle;
    next_handle += 4;
    log_line("CreateFileA(\"%s\") = 0x%x%s", name.c_str(), handle, changes ? " (written to userdata)" : source != own && source != original ? " (uncensored)" : "");
    files[handle] = std::move(file);
    thread_last_error() = 0;
    return ret_stdcall(c, handle, 7);
}

uint32_t ReadFile(Cpu& c)
{
    File* file = file_of(arg(c, 0));
    if (!file)
        return fail(c, ERROR_INVALID_HANDLE, 0, 5);
    if (arg(c, 4))
        fatal("Overlapped ReadFile has no native implementation yet");
    const uint32_t destination = arg(c, 1), length = arg(c, 2);
    DWORD done = 0, error = 0;
    std::unique_lock<std::mutex> lock(file->cursor);
    if (guest_file_reader() && !file->writable)
    {
        // The stream worker at 0x5f9e20 signals completion only after the
        // read. Keep the handle alive and serialize its cursor while the
        // disk is busy, touching guest memory only after reacquiring it.
        const auto pending = files.at(arg(c, 0));
        thread_local std::vector<uint8_t> scratch;
        scratch.resize(length);
        {
            Guest_unlocked unlocked;
            if (!::ReadFile(pending->host, scratch.data(), length, &done, nullptr))
                error = ::GetLastError();
            lock.unlock(); // another guest may be waiting to seek this handle
        }
        if (game->quit)
            throw Thread_exit{0};
        if (done)
            std::memcpy(c.host(destination), scratch.data(), done);
    }
    else if (!::ReadFile(file->host, c.host(destination), length, &done, nullptr))
        error = ::GetLastError();
    if (arg(c, 3))
        c.wr32(arg(c, 3), done);
    return error ? fail(c, error, 0, 5) : ret_stdcall(c, 1, 5);
}

uint32_t WriteFile(Cpu& c)
{
    File* file = file_of(arg(c, 0));
    if (!file || !file->writable)
        return fail(c, file ? ERROR_ACCESS_DENIED : ERROR_INVALID_HANDLE, 0, 5);
    if (arg(c, 4))
        fatal("Overlapped WriteFile has no native implementation yet");
    DWORD done = 0;
    const BOOL ok = ::WriteFile(file->host, c.host(arg(c, 1)), arg(c, 2), &done, nullptr);
    if (arg(c, 3))
        c.wr32(arg(c, 3), done);
    return ok ? ret_stdcall(c, 1, 5) : fail(c, ::GetLastError(), 0, 5);
}

uint32_t SetFilePointer(Cpu& c)
{
    File* file = file_of(arg(c, 0));
    if (!file)
        return fail(c, ERROR_INVALID_HANDLE, 0xffffffffu, 4);
    std::lock_guard<std::mutex> lock(file->cursor);
    LONG high = arg(c, 2) ? (LONG)c.rd32(arg(c, 2)) : 0;
    ::SetLastError(0);
    const DWORD low = ::SetFilePointer(file->host, (LONG)arg(c, 1), arg(c, 2) ? &high : nullptr, arg(c, 3));
    if (file->intro_stream && arg(c, 3) == FILE_BEGIN)
        intro_stream_seek(low);
    thread_last_error() = ::GetLastError();
    if (arg(c, 2))
        c.wr32(arg(c, 2), (uint32_t)high);
    return ret_stdcall(c, low, 4);
}

uint32_t SetEndOfFile(Cpu& c)
{
    File* file = file_of(arg(c, 0));
    return ret_stdcall(c, file && file->writable && ::SetEndOfFile(file->host) ? 1 : 0, 1);
}

uint32_t FlushFileBuffers(Cpu& c)
{
    File* file = file_of(arg(c, 0));
    if (file && file->writable)
        ::FlushFileBuffers(file->host);
    return ret_stdcall(c, 1, 1);
}

uint32_t GetFileSize(Cpu& c)
{
    File* file = file_of(arg(c, 0));
    if (!file)
        return fail(c, ERROR_INVALID_HANDLE, 0xffffffffu, 2);
    DWORD high = 0;
    const DWORD low = ::GetFileSize(file->host, &high);
    if (arg(c, 1))
        c.wr32(arg(c, 1), high);
    return ret_stdcall(c, low, 2);
}

uint32_t GetFileTime(Cpu& c)
{
    File* file = file_of(arg(c, 0));
    FILETIME times[3];
    if (!file || !::GetFileTime(file->host, &times[0], &times[1], &times[2]))
        return fail(c, ERROR_INVALID_HANDLE, 0, 4);
    for (unsigned i = 0; i < 3; ++i)
    {
        if (arg(c, 1 + i))
            std::memcpy(c.host(arg(c, 1 + i)), &times[i], sizeof(FILETIME));
    }
    return ret_stdcall(c, 1, 4);
}

uint32_t GetFileType(Cpu& c)
{
    return ret_stdcall(c, file_of(arg(c, 0)) ? FILE_TYPE_DISK : FILE_TYPE_UNKNOWN, 1);
}

uint32_t DeleteFileA(Cpu& c)
{
    const std::string name = guest_string(arg(c, 0));
    fs::path relative;
    if (!relative_path(name, relative) || !is_file(host_path(game->userdata, relative)))
    {
        const bool shipped = !relative.empty() && is_file(host_path(game->options.install, relative));
        if (shipped)
            log_line("DeleteFileA(\"%s\"): refused, the file belongs to the install", name.c_str());
        return fail(c, shipped ? ERROR_ACCESS_DENIED : ERROR_FILE_NOT_FOUND, 0, 1);
    }
    std::error_code error;
    return ret_stdcall(c, fs::remove(host_path(game->userdata, relative), error) ? 1 : 0, 1);
}

uint32_t copy_file(Cpu& c, bool move, bool keep_existing, unsigned arguments)
{
    fs::path from, to;
    if (!relative_path(guest_string(arg(c, 0)), from) || !relative_path(guest_string(arg(c, 1)), to))
        return fail(c, ERROR_PATH_NOT_FOUND, 0, arguments);
    const fs::path own = host_path(game->userdata, from), target = host_path(game->userdata, to);
    const bool ours = is_file(own);
    const fs::path source = ours ? own : host_path(game->options.install, from);
    if (!is_file(source))
        return fail(c, ERROR_FILE_NOT_FOUND, 0, arguments);
    if (keep_existing && (is_file(target) || is_file(host_path(game->options.install, to))))
        return fail(c, ERROR_FILE_EXISTS, 0, arguments);
    std::error_code error;
    fs::create_directories(target.parent_path(), error);
    if (move && ours)
        fs::rename(own, target, error);
    else
        fs::copy_file(source, target, fs::copy_options::overwrite_existing, error);
    return error ? fail(c, ERROR_ACCESS_DENIED, 0, arguments) : ret_stdcall(c, 1, arguments);
}

uint32_t CopyFileA(Cpu& c)
{
    return copy_file(c, false, arg(c, 2) != 0, 3);
}

uint32_t MoveFileA(Cpu& c)
{
    return copy_file(c, true, true, 2);
}

uint32_t CreateDirectoryA(Cpu& c)
{
    fs::path relative;
    if (!relative_path(guest_string(arg(c, 0)), relative))
        return fail(c, ERROR_PATH_NOT_FOUND, 0, 2);
    if (has_directory(host_path(game->userdata, relative)) || has_directory(host_path(game->options.install, relative)))
        return fail(c, ERROR_ALREADY_EXISTS, 0, 2);
    std::error_code error;
    fs::create_directories(host_path(game->userdata, relative), error);
    return error ? fail(c, ERROR_ACCESS_DENIED, 0, 2) : ret_stdcall(c, 1, 2);
}

uint32_t RemoveDirectoryA(Cpu& c)
{
    fs::path relative;
    std::error_code error;
    if (!relative_path(guest_string(arg(c, 0)), relative) || relative.empty() || !has_directory(host_path(game->userdata, relative)))
        return fail(c, ERROR_PATH_NOT_FOUND, 0, 1);
    return fs::remove(host_path(game->userdata, relative), error) ? ret_stdcall(c, 1, 1) : fail(c, ERROR_DIR_NOT_EMPTY, 0, 1);
}

uint32_t GetCurrentDirectoryA(Cpu& c)
{
    const uint32_t capacity = arg(c, 0), length = (uint32_t)current_directory.size();
    if (capacity <= length)
        return ret_stdcall(c, length + 1, 2);
    guest_write_string(arg(c, 1), current_directory, capacity);
    return ret_stdcall(c, length, 2);
}

uint32_t SetCurrentDirectoryA(Cpu& c)
{
    const std::string name = guest_string(arg(c, 0));
    fs::path relative;
    if (!relative_path(name, relative) || (!has_directory(host_path(game->options.install, relative)) && !has_directory(host_path(game->userdata, relative))))
    {
        log_line("SetCurrentDirectoryA(\"%s\"): not found", name.c_str());
        return fail(c, ERROR_PATH_NOT_FOUND, 0, 1);
    }
    current_directory = guest_install;
    if (!relative.empty())
    {
        current_directory += "\\" + relative.string();
        std::replace(current_directory.begin(), current_directory.end(), '/', '\\');
    }
    return ret_stdcall(c, 1, 1);
}

void search_folder(const fs::path& pattern, Search& search)
{
    WIN32_FIND_DATAA data;
    const HANDLE handle = ::FindFirstFileA(pattern.string().c_str(), &data);
    if (handle == INVALID_HANDLE_VALUE)
        return;
    do
    {
        const std::string name = lower(data.cFileName);
        const bool known = std::any_of(search.found.begin(), search.found.end(), [&](const WIN32_FIND_DATAA& f) { return lower(f.cFileName) == name; });
        if (!known)
            search.found.push_back(data);
    }
    while (::FindNextFileA(handle, &data));
    ::FindClose(handle);
}

uint32_t FindFirstFileA(Cpu& c)
{
    const std::string name = guest_string(arg(c, 0));
    fs::path relative;
    Search search;
    if (relative_path(name, relative))
    {
        search_folder(host_path(game->userdata, relative), search);
        search_folder(host_path(game->options.install, relative), search);
    }
    if (search.found.empty())
        return fail(c, ERROR_FILE_NOT_FOUND, 0xffffffffu, 2);
    // WIN32_FIND_DATAA has no pointers, so the guest's layout is the host's.
    std::memcpy(c.host(arg(c, 1)), &search.found[0], sizeof(WIN32_FIND_DATAA));
    search.next = 1;
    const uint32_t handle = next_handle;
    next_handle += 4;
    searches[handle] = std::move(search);
    return ret_stdcall(c, handle, 2);
}

uint32_t FindNextFileA(Cpu& c)
{
    auto found = searches.find(arg(c, 0));
    if (found == searches.end())
        return fail(c, ERROR_INVALID_HANDLE, 0, 2);
    Search& search = found->second;
    if (search.next >= search.found.size())
        return fail(c, ERROR_NO_MORE_FILES, 0, 2);
    std::memcpy(c.host(arg(c, 1)), &search.found[search.next++], sizeof(WIN32_FIND_DATAA));
    return ret_stdcall(c, 1, 2);
}

uint32_t FindClose(Cpu& c)
{
    return ret_stdcall(c, searches.erase(arg(c, 0)) ? 1 : 0, 1);
}

// Free space where the game's writes really go.
uint32_t GetDiskFreeSpaceExA(Cpu& c)
{
    ULARGE_INTEGER available, total, free;
    if (!::GetDiskFreeSpaceExW(game->userdata.c_str(), &available, &total, &free))
        return fail(c, ::GetLastError(), 0, 4);
    const uint64_t values[] = {available.QuadPart, total.QuadPart, free.QuadPart};
    for (unsigned i = 0; i < 3; ++i)
    {
        if (arg(c, 1 + i))
            c.wr64(arg(c, 1 + i), values[i]);
    }
    return ret_stdcall(c, 1, 4);
}
}

void files_set_options(int width, int height)
{
    const fs::path own = game->userdata / "hitman2.ini";
    std::ifstream in(is_file(own) ? own : host_path(game->options.install, "hitman2.ini"), std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    if (!in)
        fatal("hitman2.ini cannot be read");
    in.close();
    std::string result = text.str();
    // One "name value" line each; an entry the file lacks is added at its end.
    Ini_entries entries = game->options.game_entries;
    entries.push_back({"Resolution", std::to_string(width) + "x" + std::to_string(height)});
    entries.push_back({"Window", "1"});
    // HM2_SCENE starts a test in a level, such as C0-1/C0-1__MAIN.gms, instead of the logos or the menu.
    if (const char* scene = std::getenv("HM2_SCENE"))
        entries.push_back({"DefaultScene", scene});
    for (const auto& [name, value] : entries)
    {
        const std::regex entry("(^|\\n)" + name + "(?![A-Za-z])[^\\r\\n]*");
        if (!value)
            result = std::regex_replace(result, entry, "$1");
        else if (std::regex_search(result, entry))
            result = std::regex_replace(result, entry, "$01" + name + " " + *value);
        else
            result += "\r\n" + name + " " + *value + "\r\n";
    }
    std::ofstream out(own, std::ios::binary);
    out << result;
    out.close();
    if (!out)
        fatal("The player's hitman2.ini cannot be written");
}

#ifndef _WIN32
std::filesystem::path host_path(const fs::path& root, const fs::path& relative)
{
    std::error_code ignored;
    fs::path result = root / relative;
    if (fs::exists(result, ignored))
        return result;
    result = root;
    for (const fs::path& part : relative)
    {
        const fs::path exact = result / part;
        if (!fs::exists(exact, ignored))
        {
            const std::string wanted = lower(part.string());
            for (const auto& entry : fs::directory_iterator(result, ignored))
            {
                if (lower(entry.path().filename().string()) != wanted)
                    continue;
                result = entry.path();
                break;
            }
            if (lower(result.filename().string()) == wanted && result != exact.parent_path())
                continue;
        }
        result = exact;
    }
    return result;
}
#endif

bool file_close(uint32_t handle)
{
    return files.erase(handle) != 0 || searches.erase(handle) != 0;
}

void files_register()
{
    static const Import_entry entries[] =
    {
        {"KERNEL32.dll", "CreateFileA", CreateFileA},
        {"KERNEL32.dll", "ReadFile", ReadFile},
        {"KERNEL32.dll", "WriteFile", WriteFile},
        {"KERNEL32.dll", "SetFilePointer", SetFilePointer},
        {"KERNEL32.dll", "SetEndOfFile", SetEndOfFile},
        {"KERNEL32.dll", "FlushFileBuffers", FlushFileBuffers},
        {"KERNEL32.dll", "GetFileSize", GetFileSize},
        {"KERNEL32.dll", "GetFileTime", GetFileTime},
        {"KERNEL32.dll", "GetFileType", GetFileType},
        {"KERNEL32.dll", "DeleteFileA", DeleteFileA},
        {"KERNEL32.dll", "CopyFileA", CopyFileA},
        {"KERNEL32.dll", "MoveFileA", MoveFileA},
        {"KERNEL32.dll", "CreateDirectoryA", CreateDirectoryA},
        {"KERNEL32.dll", "RemoveDirectoryA", RemoveDirectoryA},
        {"KERNEL32.dll", "GetCurrentDirectoryA", GetCurrentDirectoryA},
        {"KERNEL32.dll", "SetCurrentDirectoryA", SetCurrentDirectoryA},
        {"KERNEL32.dll", "FindFirstFileA", FindFirstFileA},
        {"KERNEL32.dll", "FindNextFileA", FindNextFileA},
        {"KERNEL32.dll", "FindClose", FindClose},
        {"KERNEL32.dll", "GetDiskFreeSpaceExA", GetDiskFreeSpaceExA},
    };
    import_register(entries, std::size(entries));
}
