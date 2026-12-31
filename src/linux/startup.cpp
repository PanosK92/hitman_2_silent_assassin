#include "release.h"
#include "release/cache.h"
#include "startup.h"
#include <windows.h>
#include <miniz.h>
#include <array>
#include <cstdlib>
#include <algorithm>
#include <fstream>
#include <spawn.h>
#include <stdexcept>
#include <string_view>
#include <sys/wait.h>
#include <vector>

extern char** environ;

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
    const HRSRC entry = FindResourceW(nullptr, MAKEINTRESOURCEW(id), nullptr);
    if (!entry)
        throw std::runtime_error("The release is incomplete. Download the program again.");
    return {static_cast<const char*>(LockResource(LoadResource(nullptr, entry))), SizeofResource(nullptr, entry)};
}

void write_file(const fs::path& path, std::string_view bytes)
{
    std::ofstream stream(path, std::ios::binary);
    stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    stream.close();
    if (!stream)
        throw std::runtime_error("Cannot write to the game cache. Choose a writable folder with free space.");
}

bool matches(const fs::path& path, std::string_view expected)
{
    return fs::is_regular_file(path) && fs::file_size(path) <= 4 * 1024 * 1024 && hitman::matches_sha256(path, expected);
}

bool ready(const fs::path& directory)
{
    for (const char* file : {"hitman2_unpacked.exe", "hitman2_imports.txt"})
        check_path(directory / file);
    return matches(directory / "hitman2_unpacked.exe", "5c3d6d8e0b331d4a7378466f636796a60d637cec55e2358fb74b97a03ca6355d") &&
           matches(directory / "hitman2_imports.txt", "fa68031abf5966e54a4c465eb7d0a3a7f18dc471662f624c13c569cccde29641");
}

// The archive is part of the program, never an input supplied by the player.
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
        const fs::path name = entry.m_filename;
        if (name.has_root_path() || std::find(name.begin(), name.end(), "..") != name.end())
            throw std::runtime_error("Invalid setup path.");
        fs::create_directories((folder / name).parent_path());
        std::string bytes(static_cast<size_t>(entry.m_uncomp_size), '\0');
        if (!mz_zip_reader_extract_to_mem(&zip, i, bytes.data(), bytes.size(), 0))
            throw std::runtime_error("Cannot unpack the bundled setup tools.");
        write_file(folder / name, bytes);
    }
}
}

namespace startup
{
void load_sdl()
{
    // SDL is part of the program here. The notices belong next to what they cover.
    const fs::path cache = cache_path(), notices = cache / "runtime";
    for (const fs::path& folder : {cache, notices})
    {
        check_path(folder);
        fs::create_directory(folder);
    }
    for (const auto& [id, name] : {std::pair{202, "SDL3-license.txt"}, {204, "unicorn-license.txt"}, {205, "unicorn-2.1.4.tar.gz"}, {303, "Barlow-license.txt"}})
    {
        const auto bytes = resource(id);
        std::error_code error;
        if (fs::file_size(notices / name, error) != bytes.size() || error)
            write_file(notices / name, bytes);
    }
}

void prepare(const fs::path& install)
{
    const fs::path cache = cache_path();
    if (!matches(install / "hitman2.exe", "f85765f1b36734165fc22122050ca39ca1b8873f9b2d430b50a8271cde5d5136"))
        throw std::runtime_error("Please select hitman2.exe from the English Steam v1.02 installation.");
    if (ready(cache))
        return;

    // The original developer preparation tool checks Steam ownership before producing the player's own runtime inputs.
    // Never ship the developer's copy.
    const fs::path folder = cache / ("prepare-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64()));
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
    const std::string script = (folder / "tools/prepare.py").string(), game = fs::absolute(install).string();
    const std::array<const char*, 9> arguments = {"python3", "-B", "-X", "utf8", script.c_str(), "--prepare-cache", "--install", game.c_str(), nullptr};
    ::setenv("PYTHONPATH", folder.c_str(), 1);
    pid_t child = 0;
    if (::posix_spawnp(&child, "python3", nullptr, nullptr, const_cast<char* const*>(arguments.data()), environ))
        throw std::runtime_error("The first start needs Python 3. Install the python3 package and try again.");
    int status = 0;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR)
    {
    }
    ::unsetenv("PYTHONPATH");
    if (!WIFEXITED(status) || WEXITSTATUS(status) || !ready(folder))
        throw std::runtime_error("Game preparation failed. Start Steam, sign in to the account that owns Hitman 2: Silent Assassin, verify the English game files, then try again.");
    for (const char* file : {"hitman2_unpacked.exe", "hitman2_imports.txt"})
        fs::rename(folder / file, cache / file);
}
}
