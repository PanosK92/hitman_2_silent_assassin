// Aether GI, the vendor upscalers and frame generation need Direct3D 12. These answer as they do with Vulkan on Windows: absent.
#include "aether.h"
#include "frame_generation.h"
#include "upscaling.h"

struct Upscaler::Context
{
};

Upscaler::Upscaler() = default;
Upscaler::~Upscaler() = default;

const char* Upscaler::status()
{
    return "";
}

std::unique_ptr<Upscaler> Upscaler::create(SDL_GPUDevice*, uint32_t, uint32_t, std::unique_ptr<Upscaler>, bool, bool)
{
    return {};
}

void Upscaler::next_frame(bool)
{
}

Upscaler::Inputs Upscaler::inputs() const
{
    return {};
}

SDL_GPUTexture* Upscaler::resolve(SDL_GPUCommandBuffer*, SDL_GPUTexture* colour, SDL_GPUTexture*, SDL_GPUTexture*, const float*, const float*, const float*, bool)
{
    return colour;
}

std::unique_ptr<Aether> Aether::prepare_pipelines(SDL_GPUDevice*, bool)
{
    return {};
}

namespace frame_generation
{
unsigned maximum_multiplier(const std::string&)
{
    return 1;
}

void start(const std::string&, const std::string&, int, bool)
{
}

bool active()
{
    return false;
}

void begin_frame()
{
}

void prepare(SDL_GPUCommandBuffer*, const Frame*, SDL_GPUTexture*, SDL_GPUTexture*, SDL_GPUTexture*, const uint32_t[4], float)
{
}

uint64_t generated_frames()
{
    return 0;
}

std::string status()
{
    return {};
}
}
