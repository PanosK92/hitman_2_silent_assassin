#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

// The original scene carries both the TrueType face and the glyph placement for its 128-square pages.
void font_archive(const std::filesystem::path& scene);
constexpr uint32_t font_side = 1024;
std::vector<uint8_t> font_page(const std::string& name, const std::vector<uint8_t>& original);
