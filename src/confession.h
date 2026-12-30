#pragma once
#include <filesystem>
#include <windows.h>

// Returns INVALID_HANDLE_VALUE to fall back to the untouched map.
HANDLE confession_archive(const std::filesystem::path& source);
HANDLE intro_file(const std::filesystem::path& source, const std::filesystem::path& relative);
void intro_stream_seek(DWORD offset);
const char* intro_caption();
