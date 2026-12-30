#include "release.h"
#include "release_identity.h"
#include "release/updater.inl"
#include <stdexcept>

namespace hitman
{
bool matches_sha256(const std::filesystem::path& path, std::string_view expected)
{
    std::string digest;
    return compute_file_sha256_hex(path, digest) && digest == expected;
}

void begin_updates()
{
    int count = 0;
    if (auto args = CommandLineToArgvW(GetCommandLineW(), &count))
    {
        finish_pending_update_cleanup(count, args);
        LocalFree(args);
    }
    // Local developer builds must never update over a freshly compiled executable.
    if (std::string(RELEASE_VERSION) != "0.0" && !std::getenv("HM2_UNATTENDED"))
        start_background_update_check();
}

void end_updates()
{
    stop_background_update_check();
}

// Offline smoke test using the exact asset names and version format published by CI.
void verify_release()
{
    const std::string prefix = "https://github.com/" + wide_to_utf8(RELEASE_REPO) + "/releases/download/v9.25/";
    const std::string assets =
        "{\"tag_name\":\"v9.25\",\"assets\":["
        "{\"name\":\"other.exe\",\"browser_download_url\":\"https://example.invalid/other.exe\"},"
        "{\"name\":\"" RELEASE_ASSET "\",\"size\":123,\"browser_download_url\":\"" + prefix + RELEASE_ASSET "\"},"
        "{\"name\":\"SHA256SUMS.txt\",\"browser_download_url\":\"" + prefix + "SHA256SUMS.txt\"}]}";
    ReleaseInfo info;
    const std::string checksum(64, 'a');
    std::string result;
    if (!parse_release_json(assets, info) || info.version.minor != 25 ||
        !parse_version(RELEASE_VERSION).valid || is_newer_version(parse_version(RELEASE_VERSION)) ||
        parse_version("v1.24-rc").valid ||
        !extract_expected_sha256(checksum + "  " RELEASE_ASSET "\r\n", RELEASE_ASSET, result) ||
        result != checksum || extract_expected_sha256(checksum + "  " RELEASE_ASSET ".bak", RELEASE_ASSET, result))
        throw std::runtime_error("Release metadata check failed.");
    std::printf("Release v%s, Windows asset and SHA-256 metadata verified offline.\n", RELEASE_VERSION);
}
}
