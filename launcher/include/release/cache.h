#pragma once
#include "recompilation_launcher.h"
#include <algorithm>
#include <stdexcept>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace recompilation_launcher
{
namespace fs = std::filesystem;
inline bool is_redirected_entry(const fs::path& path)
{
#ifdef _WIN32
    std::wstring query = path.wstring();
    std::replace(query.begin(), query.end(), L'/', L'\\');
    while (query.size() > 1 && query.back() == L'\\')
    {
        if (query.size() == 3 && query[1] == L':')
            break;
        query.pop_back();
    }
    if (query.size() >= MAX_PATH && query.size() >= 3 && query[1] == L':' && query[2] == L'\\')
        query = L"\\\\?\\" + query;
    const DWORD attributes = GetFileAttributesW(query.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_REPARSE_POINT))
        return false;
    WIN32_FIND_DATAW data{};
    const HANDLE find = FindFirstFileW(query.c_str(), &data);
    if (find == INVALID_HANDLE_VALUE)
        return true;
    FindClose(find);
    // Reject only name-surrogate reparse points (symlinks and junctions/mount points).
    // Non-redirecting filters such as OneDrive Cloud Files, WOF compression, or NTFS deduplication stay inside cache.
    return IsReparseTagNameSurrogate(data.dwReserved0) != 0;
#else
    std::error_code ec;
    return fs::is_symlink(path, ec);
#endif
}

inline void check_cache_tree(const fs::path& root)
{
    auto check = [](const fs::path& path)
    {
        if (is_redirected_entry(path))
            throw std::runtime_error("Redirected cache entry: " + recompilation_launcher::utf8(path.wstring()));
    };
    check(root);
    if (fs::is_directory(root))
        for (const auto& entry : fs::recursive_directory_iterator(root))
            check(entry.path());
}
}
