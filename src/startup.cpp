#include "startup.h"
#include "release/cache.h"
#include <windows.h>
#include <bcrypt.h>
#include <miniz.h>
#include <array>
#include <fstream>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace startup
{
namespace
{
namespace fs = std::filesystem;

fs::path cache_path()
{
    return recompilation_launcher::executable().parent_path() / "cache";
}

void check_path(const fs::path& path)
{
    if (recompilation_launcher::is_redirected_entry(path))
        throw std::runtime_error("The game cache contains a redirected path. Choose a normal writable folder.");
}

std::string_view resource(int id)
{
    HRSRC entry = FindResourceW(nullptr, MAKEINTRESOURCEW(id), MAKEINTRESOURCEW(10));
    DWORD size = entry ? SizeofResource(nullptr, entry) : 0;
    auto* bytes = size ? static_cast<const char*>(LockResource(LoadResource(nullptr, entry))) : nullptr;
    if (!bytes)
        throw std::runtime_error("The release is incomplete. Download the executable again.");
    return {bytes, size};
}

void write_resource(int id, const fs::path& path)
{
    check_path(path);
    const auto bytes = resource(id);
    if (fs::is_regular_file(path) && fs::file_size(path) == bytes.size())
    {
        std::vector<char> data(bytes.size());
        if (std::ifstream(path, std::ios::binary).read(data.data(), data.size()) &&
            std::string_view(data.data(), data.size()) == bytes)
            return;
    }
    auto temp = path.wstring() + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    const HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        throw std::runtime_error("Cannot create the runtime cache. Choose a writable folder.");
    DWORD written = 0;
    bool success = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) && written == bytes.size();
    CloseHandle(file);
    if (!success || !MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
    {
        DeleteFileW(temp.c_str());
        throw std::runtime_error("Cannot update the runtime cache. Close any other copy of the game.");
    }
}

bool matches(const fs::path& path, std::string_view expected)
{
    if (!fs::is_regular_file(path) || fs::file_size(path) > 4 * 1024 * 1024)
        return false;
    std::vector<UCHAR> bytes(static_cast<size_t>(fs::file_size(path)));
    std::array<UCHAR, 32> digest{};
    if (!std::ifstream(path, std::ios::binary).read(reinterpret_cast<char*>(bytes.data()), bytes.size()) ||
        BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, bytes.data(), static_cast<ULONG>(bytes.size()),
                   digest.data(), static_cast<ULONG>(digest.size())) < 0)
        return false;
    constexpr char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < digest.size(); ++i)
        if (expected[2*i] != hex[digest[i] >> 4] || expected[2*i+1] != hex[digest[i] & 15])
            return false;
    return true;
}

bool ready(const fs::path& directory)
{
    for (auto file : {"hitman2_unpacked.exe", "hitman2_imports.txt"})
        check_path(directory / file);
    return matches(directory / "hitman2_unpacked.exe", "5c3d6d8e0b331d4a7378466f636796a60d637cec55e2358fb74b97a03ca6355d") &&
           matches(directory / "hitman2_imports.txt", "fa68031abf5966e54a4c465eb7d0a3a7f18dc471662f624c13c569cccde29641");
}

// The archive is an executable resource, never an input supplied by the player.
void unpack_tool(const fs::path& folder)
{
    const auto data = resource(203);
    mz_zip_archive zip{};
    if (!mz_zip_reader_init_mem(&zip, data.data(), data.size(), 0))
        throw std::runtime_error("Cannot read the bundled setup tools.");
    struct Reader
    {
        mz_zip_archive& zip;
        ~Reader() { mz_zip_reader_end(&zip); }
    } reader{zip};
    for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&zip); ++i)
    {
        mz_zip_archive_file_stat entry{};
        if (!mz_zip_reader_file_stat(&zip, i, &entry))
            throw std::runtime_error("Bad setup archive entry.");
        const fs::path name = fs::u8path(entry.m_filename);
        if (name.has_root_path() || std::find(name.begin(), name.end(), "..") != name.end())
            throw std::runtime_error("Invalid setup path.");
        const auto file = folder / name;
        fs::create_directories(file.parent_path());
        std::vector<char> bytes(static_cast<size_t>(entry.m_uncomp_size));
        if (!mz_zip_reader_extract_to_mem(&zip, i, bytes.data(), bytes.size(), 0))
            throw std::runtime_error("Cannot unpack the bundled setup tools.");
        std::ofstream stream(file, std::ios::binary);
        stream.write(bytes.data(), bytes.size());
        stream.close();
        if (!stream)
            throw std::runtime_error("Cannot save the bundled setup tools. Check disk space.");
    }
}
}

void load_sdl()
{
    const auto cache = cache_path();
    const auto tools = cache / "runtime";
    for (const auto& folder : {cache, tools})
    {
        check_path(folder);
        fs::create_directory(folder);
    }
    const auto dll = tools / "SDL3.dll";
    write_resource(201, dll);
    write_resource(202, tools / "SDL3-license.txt");
    write_resource(204, tools / "unicorn-license.txt");
    write_resource(205, tools / "unicorn-2.1.4.tar.gz");
    write_resource(206, tools / "python-license.txt");
    if (!LoadLibraryExW(dll.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32))
        throw std::runtime_error("Windows could not load the bundled SDL3 runtime.");
}

void prepare(const fs::path& install)
{
    const auto cache = cache_path();
    if (!matches(install / "hitman2.exe", "f85765f1b36734165fc22122050ca39ca1b8873f9b2d430b50a8271cde5d5136"))
        throw std::runtime_error("Please select hitman2.exe from the English Steam v1.02 installation.");
    if (ready(cache))
        return;

    // The original developer preparation tool checks Steam ownership before
    // producing the player's own runtime inputs. Never ship the developer's copy.
    const auto folder = cache / ("prepare-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64()));
    if (!fs::create_directory(folder))
        throw std::runtime_error("Cannot create the first-run folder in the game cache.");
    struct Temporary
    {
        fs::path directory;
        ~Temporary()
        {
            std::error_code ignored;
            fs::remove_all(directory, ignored);
        }
    } cleanup{folder};
    unpack_tool(folder);
    const auto python = folder / "python.exe";
    std::wstring command = recompilation_launcher::quote(python.wstring()) +
        L" -I -B -X utf8 tools/prepare.py --prepare-cache --install " + recompilation_launcher::quote(fs::absolute(install).wstring());
    STARTUPINFOW startup_info{};
    startup_info.cb = sizeof(startup_info);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(python.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                        folder.c_str(), &startup_info, &process))
        throw std::runtime_error("Windows could not start the bundled game preparation tool.");
    CloseHandle(process.hThread);
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hProcess);
    if (code || !ready(folder))
        throw std::runtime_error("Game preparation failed. Start Steam, sign in to the account that owns Hitman 2: Silent Assassin, verify the English game files, then try again.");
    for (auto file : {"hitman2_unpacked.exe", "hitman2_imports.txt"})
        fs::rename(folder / file, cache / file);
}
}
