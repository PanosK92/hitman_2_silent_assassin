#pragma once
#include <filesystem>

namespace startup
{
    void load_sdl();
    void prepare(const std::filesystem::path& install);
}
