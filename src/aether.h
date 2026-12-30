#pragma once
#include "gpu.h"
#include "camera.h"
#include <SDL3/SDL_gpu.h>
#include <memory>

// Model-space point lights the original renderer used for this vertex buffer.
struct Lamp
{
    float centre[3], radius, colour[3], inner;
};

const std::vector<Lamp>* vertex_lamps(uint32_t address, const Gpu_vertex& first);
void forget_lamps(uint32_t address = 0, uint32_t bytes = 0);

struct Terrain_patch;

// One Aether scene per deferred world.
struct Aether
{
    static std::unique_ptr<Aether> prepare_pipelines(SDL_GPUDevice* device, bool standby = false);
    virtual bool initialize(uint32_t width, uint32_t height) = 0;
    virtual ~Aether() = default;
    virtual void add_lamps(const float* view, const std::vector<Lamp>& sources) = 0;
    struct Geometry
    {
        const float* view;
        std::span<const Gpu_vertex> vertices;
        std::span<const uint32_t> indices;
        uint32_t colour, properties;
        std::span<const Terrain_patch> patches;
        std::span<const std::array<float, 3>> positions;
    };
    virtual void add_batch(std::span<const Geometry> draws) = 0;
    virtual void stage_vertices() = 0;
    virtual bool render(SDL_GPUCommandBuffer* commands, SDL_GPUTexture* geometry, SDL_GPUTexture* previous, SDL_GPUTexture* albedo,
                        SDL_GPUTexture* light, SDL_GPUTexture* motion, SDL_GPUTexture* output, const float* projection,
                        const Camera_view& camera, const float* direction, float strength, float ambient, uint32_t level) = 0;
};
