#include "release.h"
#include "recompilation_launcher.h"
#include <SDL3/SDL.h>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <spawn.h>
#include <sstream>
#include <stdexcept>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern char** environ;

namespace hitman
{
namespace
{
namespace fs = std::filesystem;

constexpr const char* repository = "PanosK92/hitman_2_silent_assassin";
constexpr const char* asset = "hitman_2_silent_assassin_linux";
constexpr const char* checksums = "SHA256SUMS.txt";
constexpr const char* title = "Hitman 2: Silent Assassin";
constexpr const char* suffix = ".hm2_update";

std::atomic<bool> stopping = false;
std::thread worker;

struct Sha256
{
    std::array<uint32_t, 8> state = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::array<uint8_t, 64> block = {};
    uint64_t size = 0;

    void compress()
    {
        static constexpr uint32_t constants[64] =
        {
            0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
            0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
            0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
            0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
        };
        auto turn = [](uint32_t value, int by) { return value >> by | value << (32 - by); };
        uint32_t words[64];
        for (int i = 0; i < 16; ++i)
        {
            std::memcpy(&words[i], &block[size_t(i) * 4], 4);
            words[i] = __builtin_bswap32(words[i]);
        }
        for (int i = 16; i < 64; ++i)
        {
            const uint32_t a = words[i - 15], b = words[i - 2];
            words[i] = words[i - 16] + (turn(a, 7) ^ turn(a, 18) ^ a >> 3) + words[i - 7] + (turn(b, 17) ^ turn(b, 19) ^ b >> 10);
        }
        auto s = state;
        for (int i = 0; i < 64; ++i)
        {
            const uint32_t first = s[7] + (turn(s[4], 6) ^ turn(s[4], 11) ^ turn(s[4], 25)) + ((s[4] & s[5]) ^ (~s[4] & s[6])) + constants[i] + words[i];
            const uint32_t second = (turn(s[0], 2) ^ turn(s[0], 13) ^ turn(s[0], 22)) + ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
            s = {first + second, s[0], s[1], s[2], s[3] + first, s[4], s[5], s[6]};
        }
        for (size_t i = 0; i < 8; ++i)
            state[i] += s[i];
    }

    void add(const uint8_t* data, size_t count)
    {
        for (size_t i = 0; i < count; ++i)
        {
            block[size++ % 64] = data[i];
            if (size % 64 == 0)
                compress();
        }
    }

    std::string finish()
    {
        const uint64_t bits = __builtin_bswap64(size * 8);
        const uint8_t one = 0x80, zero = 0;
        add(&one, 1);
        while (size % 64 != 56)
            add(&zero, 1);
        add(reinterpret_cast<const uint8_t*>(&bits), 8);
        char text[65];
        for (size_t i = 0; i < 8; ++i)
            std::snprintf(text + i * 8, 9, "%08x", state[i]);
        return text;
    }
};

std::string sha256(const fs::path& path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return {};
    Sha256 hash;
    std::vector<char> part(1 << 20);
    while (file.read(part.data(), static_cast<std::streamsize>(part.size())) || file.gcount())
        hash.add(reinterpret_cast<const uint8_t*>(part.data()), static_cast<size_t>(file.gcount()));
    return hash.finish();
}

// "1.24" or "v1.24" as 1024, and 0 for anything else.
int version_number(const std::string& text)
{
    int major = 0, minor = 0, used = 0;
    const char* start = text.c_str() + (!text.empty() && text[0] == 'v');
    if (std::sscanf(start, "%4d.%3d%n", &major, &minor, &used) != 2 || start[used] || major < 0 || minor < 0)
        return 0;
    return major * 1000 + minor;
}

std::string json_text(const std::string& json, const std::string& key, size_t from, size_t to = std::string::npos)
{
    size_t at = json.find("\"" + key + "\"", from);
    if (at == std::string::npos || at >= to)
        return {};
    at = json.find('"', json.find(':', at));
    if (at == std::string::npos)
        return {};
    std::string value;
    for (++at; at < json.size() && json[at] != '"'; ++at)
    {
        if (json[at] == '\\')
            ++at;
        value += json[at];
    }
    return value;
}

struct Release
{
    std::string tag, program, sums;
};

bool parse_release(const std::string& json, Release& release)
{
    release.tag = json_text(json, "tag_name", 0);
    for (size_t at = json.find("\"assets\""); at != std::string::npos;)
    {
        at = json.find("\"name\"", at);
        if (at == std::string::npos)
            break;
        const size_t next = json.find("\"name\"", at + 6);
        const std::string name = json_text(json, "name", at), url = json_text(json, "browser_download_url", at, next);
        // Only this project's own release files are ever downloaded.
        if (url.starts_with(std::string("https://github.com/") + repository + "/releases/download/"))
        {
            if (name == asset)
                release.program = url;
            else if (name == checksums)
                release.sums = url;
        }
        at = next;
    }
    return version_number(release.tag) && !release.program.empty() && !release.sums.empty();
}

std::string expected_hash(const std::string& sums)
{
    std::istringstream lines(sums);
    for (std::string line; std::getline(lines, line);)
    {
        std::istringstream words(line);
        std::string hash, name;
        words >> hash >> name;
        if (!name.empty() && name[0] == '*')
            name.erase(0, 1);
        if (name == asset && hash.size() == 64 && hash.find_first_not_of("0123456789abcdef") == std::string::npos)
            return hash;
    }
    return {};
}

bool download(const std::string& url, const fs::path& path, const char* seconds)
{
    const char* const arguments[] = {"curl", "-fsSL", "--proto", "=https", "--proto-redir", "=https", "--connect-timeout", "10", "--max-time", seconds, "-A", "hitman_2_silent_assassin", "-o", path.c_str(), url.c_str(), nullptr};
    pid_t child = 0;
    if (::posix_spawnp(&child, "curl", nullptr, nullptr, const_cast<char* const*>(arguments), environ))
        return false;
    int status = 0;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR)
    {
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

std::string read_text(const fs::path& path)
{
    std::ifstream file(path, std::ios::binary);
    std::ostringstream text;
    text << file.rdbuf();
    return text.str();
}

void check_for_update()
{
    const fs::path self = recompilation_launcher::executable(), file = self.string() + suffix;
    struct Cleanup
    {
        fs::path path;
        ~Cleanup()
        {
            std::error_code ignored;
            fs::remove(path, ignored);
        }
    } cleanup{file};
    Release release;
    if (!download(std::string("https://api.github.com/repos/") + repository + "/releases/latest", file, "20") || stopping ||
        !parse_release(read_text(file), release) || version_number(release.tag) <= version_number(HM2_VERSION))
        return;
    const SDL_MessageBoxButtonData buttons[] = {{SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, "Update now"}, {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, "Later"}};
    const std::string text = "Version " + release.tag + " is available. You have v" HM2_VERSION ".\n\nDownload it and restart?";
    const SDL_MessageBoxData box = {SDL_MESSAGEBOX_INFORMATION, nullptr, title, text.c_str(), 2, buttons, nullptr};
    int choice = 0;
    if (stopping || !SDL_ShowMessageBox(&box, &choice) || choice != 1)
        return;
    std::string hash;
    if (download(release.sums, file, "20"))
        hash = expected_hash(read_text(file));
    if (hash.empty() || !download(release.program, file, "900") || sha256(file) != hash)
    {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, title, "The update could not be downloaded and verified. Your current version is unchanged.", nullptr);
        return;
    }
    if (stopping)
        return;
    if (::chmod(file.c_str(), 0755) || ::rename(file.c_str(), self.c_str()))
    {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, title, "The update could not replace this program. Move it to a folder you can write to.", nullptr);
        return;
    }
    const char* const arguments[] = {self.c_str(), nullptr};
    ::execv(self.c_str(), const_cast<char* const*>(arguments));
}
}

bool matches_sha256(const fs::path& path, std::string_view expected)
{
    return sha256(path) == expected;
}

void begin_updates()
{
    // Local developer builds must never update over a freshly compiled program.
    if (std::strcmp(HM2_VERSION, "0.0") && !std::getenv("HM2_UNATTENDED"))
        worker = std::thread(check_for_update);
}

void end_updates()
{
    stopping = true;
    if (worker.joinable())
        worker.detach();
}

// Offline smoke test using the exact asset names and version format published by CI.
void verify_release()
{
    const std::string prefix = std::string("https://github.com/") + repository + "/releases/download/v9.25/", hash(64, 'a');
    const std::string json = "{\"tag_name\":\"v9.25\",\"assets\":[{\"name\":\"other\",\"browser_download_url\":\"https://example.invalid/other\"},"
        "{\"name\":\"" + std::string(asset) + "\",\"size\":123,\"browser_download_url\":\"" + prefix + asset + "\"},"
        "{\"name\":\"SHA256SUMS.txt\",\"browser_download_url\":\"" + prefix + "SHA256SUMS.txt\"}]}";
    Release release;
    Sha256 known;
    known.add(reinterpret_cast<const uint8_t*>("abc"), 3);
    if (!parse_release(json, release) || version_number(release.tag) != 9025 || version_number("v1.24-rc") || release.program != prefix + asset ||
        expected_hash(hash + "  " + asset + "\n") != hash || !expected_hash(hash + "  " + asset + ".bak\n").empty() ||
        known.finish() != "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad")
        throw std::runtime_error("Release metadata check failed.");
    std::printf("Release v%s, Linux asset and SHA-256 metadata verified offline.\n", HM2_VERSION);
}
}
