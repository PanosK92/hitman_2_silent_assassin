#pragma once
#include "game.h"
#include <atomic>
#include <functional>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// The player's own textures: a PNG file anywhere in the textures folder beside the executable takes the place of the
// game's texture of that name, at any size. With <name>_normal, <name>_roughness and <name>_metallic of the same size beside
// it, it is a material: the file itself is then the albedo, and the advanced renderer lights it physically.
struct Texture_file
{
    std::atomic<bool> loaded = false; // or failed, which leaves no levels
    void finish()
    {
        loaded = true;
        loaded.notify_all();
    }
    std::function<bool()> source_unchanged;
    bool compressed = false;
    bool reduced = false; // skipped larger mips to fit the current scene
    void limit_side(uint32_t maximum);
    std::vector<std::vector<uint8_t>> properties; // second BC5 chain, roughness and metallic
    uint32_t width = 0, height = 0;
    std::vector<std::vector<uint8_t>> levels; // blue, green, red, alpha
    std::vector<std::vector<uint8_t>> material; // roughness, normal y, normal x, metallic; empty without all three
    std::vector<std::vector<uint8_t>> parallax; // optional R8 height, white is highest
};

bool gpu_compression_available();
bool gpu_compress(Texture_file& file);

// The high resolution page stays uncompressed to preserve text coverage.
std::shared_ptr<Texture_file> texture_ui(std::vector<uint8_t> pixels, uint32_t side);

// Finds the files, if the player wants them used. Makes the folder if it is missing.
void textures_start();
unsigned texture_queue_limit();
// Learns the name of every texture RenderD3D.dll makes, once that is in memory.
void textures_watch(Cpu& c);
// Starts loading the player's file for a texture; null without one.
std::shared_ptr<Texture_file> texture_replacement(const std::string& name, uint32_t original_side, uint32_t maximum);
// A negative minimum height disables subdivision. Only inspect pixels for plausible ground textures.
float texture_tessellation(const std::string& name);
bool texture_grass_candidate(const std::string& name);
bool texture_is_grass(uint32_t format, uint32_t width, uint32_t height, const std::vector<uint8_t>& data);
// Whether the game's texture is a painted shadow. The game names all of those so.
bool texture_is_shadow(const std::string& name);
// Writes one of the game's textures to cache/textures, unless it is there. The format is Direct3D's; what is not compressed comes as blue,
// green, red, alpha.
void texture_save(const std::string& name, uint32_t format, uint32_t width, uint32_t height, std::vector<uint8_t> data);

std::shared_ptr<Texture_file> model_material(const std::filesystem::path& base);
struct Gpu_texture;
Gpu_texture* texture_artwork(std::string name, bool mipmaps);
Gpu_texture* upload_override(Texture_file& file, bool model = false);
