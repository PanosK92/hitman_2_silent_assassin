#pragma once
#include <SDL3/SDL.h>
#include <array>
#include <filesystem>
#include <memory>

// This game's identity for NVIDIA's runtimes.
constexpr const char* ngx_project = "bedf35af-91b4-4116-8f8f-7c4c9ea3f64a";

// Unpacks a vendor file from the executable into the cache and returns its path. Throws if it cannot.
std::filesystem::path upscaling_file(int id, const wchar_t* filename);

struct Upscaler
{
    // What the last resolve gave the provider, at render resolution. Frame generation reads it as well.
    struct Inputs
    {
        SDL_GPUTexture* depth = nullptr;
        SDL_GPUTexture* motion = nullptr;
        float milliseconds = 0;
    };

    uint32_t width = 0, height = 0;
    std::array<float, 2> jitter = {};
    bool failed = false;
    struct Context;
    std::unique_ptr<Context> context;

    static const char* status();
    Upscaler();
    ~Upscaler();
    static std::unique_ptr<Upscaler> create(SDL_GPUDevice* device, uint32_t width, uint32_t height,
                                            std::unique_ptr<Upscaler> previous, bool prepare, bool active);
    void next_frame(bool reset);
    Inputs inputs() const;
    SDL_GPUTexture* resolve(SDL_GPUCommandBuffer* buffer, SDL_GPUTexture* colour, SDL_GPUTexture* geometry, SDL_GPUTexture* motion,
                            const float* projection, const float* previous_projection, const float* previous_from_view,
                            bool reset);
};
