#pragma once
#include <SDL3/SDL.h>
#include <array>
#include <memory>

struct Upscaler
{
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
    SDL_GPUTexture* resolve(SDL_GPUCommandBuffer* buffer, SDL_GPUTexture* colour, SDL_GPUTexture* geometry, SDL_GPUTexture* motion,
                            const float* projection, const float* previous_projection, const float* previous_from_view,
                            bool reset);
};
