#include "terrain.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>

static_assert(sizeof(Terrain_patch) == 68 * sizeof(uint32_t));

namespace
{
uint64_t edge(uint32_t a, uint32_t b)
{
    return (uint64_t)std::min(a, b) << 32 | std::max(a, b);
}

// The game submits strips as triangle lists, including the repeated corners
// between strips. Count real neighbours only, leaving open and split edges linear.
bool triangle(const uint32_t* v)
{
    return v[0] != v[1] && v[1] != v[2] && v[2] != v[0];
}
}

// RenderD3D pulls painted layers towards the eye with a small uniform
// scale on the same model-view matrix. Recover the solid in this batch.
const Terrain_batch::Mesh* Terrain_batch::base(const Gpu_draw& draw) const
{
    if (!draw.pipeline.blend)
        return nullptr;
    const float* m = draw.vertex.world_view;
    for (const Mesh& mesh : meshes)
    {
        if (mesh.batch != batch)
            continue;
        const float* p = mesh.matrix;
        const int k = std::abs(p[0]) > std::abs(p[2]) ? 0 : 2;
        if (std::abs(p[k]) < 0.1f)
            continue;
        const float ratio = m[k] / p[k];
        if (ratio < 0.995f || ratio > 0.99999f)
            continue;
        int j = 0;
        while (j < 15 && std::abs(p[j] * ratio - m[j]) < (j < 12 ? 0.00001f : 0.05f))
            ++j;
        if (j == 15)
            return &mesh;
    }
    return nullptr;
}

void Terrain_batch::add(const Gpu_draw& draw, std::span<const Gpu_vertex> points, std::span<const uint32_t> triangles, bool grass)
{
    constexpr uint32_t max_groups = 65535;
    std::unordered_map<uint64_t, unsigned> neighbours;
    std::vector<Gpu_vertex> control;
    const size_t first = patches.size();
    const Mesh* source = grass ? nullptr : base(draw);
    const uint64_t parent = source ? source->id : 0;
    auto remember = [&](Mesh& mesh)
    {
        if (!draw.pipeline.blend)
        {
            mesh.batch = batch;
            std::copy_n(draw.vertex.world_view, 16, mesh.matrix);
        }
    };
    if (!grass)
    {
        if (patches.size() + triangles.size() / 3 > max_groups)
            return;
        float low = points.front().position[1], high = low;
        for (const auto& p : points)
        {
            low = std::min(low, p.position[1]);
            high = std::max(high, p.position[1]);
        }
        if (high - low < draw.tessellation)
            return;

        // Only the local mesh determines the control points. Check every byte,
        // including UVs and baked lighting. Grass also depends on the camera.
        for (auto it = meshes.begin(); it != meshes.end(); ++it)
        {
            if (it->parent != parent || it->points.size() != points.size() || it->triangles.size() != triangles.size() ||
                std::memcmp(it->points.data(), points.data(), points.size() * sizeof(Gpu_vertex)) ||
                !std::equal(it->triangles.begin(), it->triangles.end(), triangles.begin()))
                continue;
            patches.insert(patches.end(), it->patches.begin(), it->patches.end());
            remember(*it);
            meshes.splice(meshes.begin(), meshes, it);
            return;
        }
        for (size_t i = 0; i + 2 < triangles.size(); i += 3)
        {
            const uint32_t* v = &triangles[i];
            if (triangle(v))
                for (int j = 0; j < 3; ++j)
                    ++neighbours[edge(v[j], v[(j + 1) % 3])];
        }

        // Edge projection alone passes through every original peak. Relax the
        // closed one-ring along the vertex normal first, retaining UVs and every
        // boundary shared with another draw. Do not move points along a slope.
        struct Ring
        {
            float offset = 0, length = 0;
            uint32_t count = 0;
            bool locked = false;
        };
        std::vector<Ring> rings(points.size());
        for (const auto& [key, count] : neighbours)
        {
            const uint32_t a = uint32_t(key >> 32), b = uint32_t(key);
            if (count != 2)
            {
                rings[a].locked = rings[b].locked = true;
                continue;
            }
            float length = 0;
            for (int k = 0; k < 3; ++k)
            {
                const float d = points[b].position[k] - points[a].position[k];
                rings[a].offset += d * points[a].normal[k];
                rings[b].offset -= d * points[b].normal[k];
                length += d * d;
            }
            rings[a].length += std::sqrt(length);
            rings[b].length += std::sqrt(length);
            ++rings[a].count;
            ++rings[b].count;
        }
        control.assign(points.begin(), points.end());
        for (size_t i = 0; i < control.size(); ++i)
        {
            const Ring& ring = rings[i];
            if (ring.locked || ring.count < 3)
                continue;
            const float bound = ring.length * 0.16f;
            const float offset = std::clamp(ring.offset * 0.48f, -bound, bound) / ring.count;
            for (int k = 0; k < 3; ++k)
                control[i].position[k] += offset * control[i].normal[k];
        }
    }

    for (size_t i = 0; i + 2 < triangles.size(); i += 3)
    {
        const uint32_t* v = &triangles[i];
        if (!triangle(v))
            continue;
        const auto& a = points[v[0]];
        const auto& b = points[v[1]];
        const auto& c = points[v[2]];
        if (!grass)
        {
            uint32_t edges = 0;
            for (int j = 0; j < 3; ++j)
                if (neighbours[edge(v[j], v[(j + 1) % 3])] == 2)
                    edges |= 1u << j;
            patches.push_back({{control[v[0]], control[v[1]], control[v[2]]}, 0, 0, edges, 0, 0});
            continue;
        }

        // Reject steep faces even if their vertex normals are smoothed.
        if (std::min({a.normal[1], b.normal[1], c.normal[1]}) < 0.72f)
            continue;
        // Ignore only triangles wholly behind the camera or outside a side
        // plane, allowing one metre of padding for blade height and shadow.
        const float* view = draw.vertex.world_view;
        const float* projection = draw.vertex.projection;
        unsigned outside = 15;
        for (const auto* p : {a.position, b.position, c.position})
        {
            auto axis = [&](int k) { return p[0]*view[k] + p[1]*view[k+4] + p[2]*view[k+8] + view[k+12]; };
            const float depth = axis(2);
            const float x = axis(0)*projection[0] + depth*projection[8];
            const float y = axis(1)*projection[5] + depth*projection[9];
            const float bx = depth + 100 * (1 + std::abs(projection[0]));
            const float by = depth + 100 * (1 + std::abs(projection[5]));
            outside &= (x < -bx ? 1 : 0) | (x > bx ? 2 : 0) | (y < -by ? 4 : 0) | (y > by ? 8 : 0);
        }
        if (outside)
            continue;
        float u[3], w[3];
        for (int j = 0; j < 3; ++j)
        {
            const float x = a.position[j], y = b.position[j], z = c.position[j];
            u[j] = y - x;
            w[j] = z - x;
        }
        const float x = u[1]*w[2] - u[2]*w[1], y = u[2]*w[0] - u[0]*w[2], z = u[0]*w[1] - u[1]*w[0];
        if (y*y <= x*x + z*z)
            continue;
        if (patches.size() == max_groups)
            return;
        // Projected area in square centimetres. Ignore fully transparent verges.
        if (draw.pipeline.blend && (std::max({a.diffuse, b.diffuse, c.diffuse}) >> 24) <= 12)
            continue;
        const uint32_t count = (uint32_t)std::clamp(std::abs(y) * 0.012f, 2.f, 3072.f);
        patches.push_back({{a, b, c}, 0, 0, draw.pipeline.blend, count, 0});
        blades += count;
    }

    // Cache a copy before layout assigns batch-specific vertex and index offsets.
    if (!grass && patches.size() > first)
    {
        constexpr size_t budget = 8 * 1024 * 1024;
        // A layer omits most triangles of the base, so independently relaxing
        // its open edges exposes polygon-shaped holes. Reuse the exact base
        // triangles, keeping the layer's own UVs and blend weights.
        if (source && patches.size() + source->patches.size() <= max_groups)
        {
            std::vector<const Gpu_vertex*> match;
            for (const auto& point : source->points)
            {
                auto found = std::find_if(points.begin(), points.end(), [&](const Gpu_vertex& v)
                {
                    return !std::memcmp(v.position, point.position, 3 * sizeof(float));
                });
                match.push_back(found == points.end() ? nullptr : &*found);
            }
            if (size_t(std::count(match.begin(), match.end(), nullptr)) < match.size() / 3)
            {
                patches.resize(first);
                size_t patch = 0;
                for (size_t i = 0; i + 2 < source->triangles.size(); i += 3)
                {
                    const uint32_t* v = &source->triangles[i];
                    if (!triangle(v))
                        continue;
                    auto layer = source->patches[patch++];
                    if (!match[v[0]] || !match[v[1]] || !match[v[2]])
                        continue;
                    for (int j = 0; j < 3; ++j)
                    {
                        layer.corners[j].diffuse = match[v[j]]->diffuse;
                        std::memcpy(layer.corners[j].uv, match[v[j]]->uv, sizeof(layer.corners[j].uv));
                    }
                    patches.push_back(layer);
                }
            }
        }
        const size_t bytes = points.size() * sizeof(Gpu_vertex) + triangles.size() * sizeof(uint32_t) +
                             (patches.size() - first) * sizeof(Terrain_patch);
        if (bytes > budget / 2)
            return;
        while (meshes.size() >= 32 || mesh_bytes + bytes > budget)
        {
            mesh_bytes -= meshes.back().bytes;
            meshes.pop_back();
        }
        meshes.push_front({{points.begin(), points.end()}, {triangles.begin(), triangles.end()}, {patches.begin() + first, patches.end()}, bytes, ++sequence, parent, 0, {}});
        remember(meshes.front());
        mesh_bytes += bytes;
    }
}

// Share the available buffer across the entire submitted terrain. Never drop
// the last draw or change a tuft's seed based on distance to the viewer.
void Terrain_batch::layout()
{
    ++batch;
    constexpr uint32_t budget = 260000;
    vertices = indices = 0;
    for (auto& patch : patches)
    {
        patch.vertex = vertices;
        patch.index = indices;
        if (blades > budget && patch.blades)
            patch.blades = 1 + (patch.blades - 1) * (budget - (uint32_t)patches.size()) / blades;
        vertices += patch.blades ? 5 * patch.blades : 45;
        indices += patch.blades ? 9 * patch.blades : 192;
    }
}
