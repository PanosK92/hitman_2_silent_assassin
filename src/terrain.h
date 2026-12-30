#pragma once
#include "gpu.h"
#include <cstddef>
#include <list>

// One compute group per source triangle. The output follows
// the game's geometry in the same buffers, so shadow maps see the same silhouette.
struct Terrain_patch
{
    Gpu_vertex corners[3];
    uint32_t vertex, index, edges, blades, seed;
};

struct Terrain_batch
{
    std::vector<Terrain_patch> patches;
    uint32_t vertices = 0, indices = 0, blades = 0;

    void layout();
    bool layer(const Gpu_draw& draw) const { return base(draw) != nullptr; }
    void add(const Gpu_draw& draw, std::span<const Gpu_vertex> points, std::span<const uint32_t> triangles, bool grass);

private:
    struct Mesh
    {
        std::vector<Gpu_vertex> points;
        std::vector<uint32_t> triangles;
        std::vector<Terrain_patch> patches;
        std::size_t bytes;
        uint64_t id, parent, batch;
        float matrix[16];
    };
    const Mesh* base(const Gpu_draw& draw) const;
    uint64_t sequence = 0, batch = 1;
    std::list<Mesh> meshes;
    std::size_t mesh_bytes = 0;
};
