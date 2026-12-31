#include "occluders.h"
#include "gpu.h"
#include "imports.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

namespace
{
constexpr uint32_t system_import = 0x006625d4; // where hitman2.exe keeps the address of g_pSysInterface

// A node of the scene: 0x70 bytes, starting with its 3x3 rotation.
constexpr uint32_t node_size = 0x70, node_position = 0x24, node_flags = 0x3c, node_owner = 0x54, node_next_object = 0x5e, node_next_group = 0x60, node_model = 0x68;
constexpr uint32_t node_other = 0x2000; // its data is not a model
constexpr uint32_t node_hidden = 0x200c00; // what the engine's own walk (0x4327b0) passes over
// Its owner.
constexpr uint32_t owner_node = 8, owner_kind = 0xc, owner_flags = 0x30, owner_groups = 0x50, owner_objects = 0x54;
constexpr uint32_t owner_draw = 0xdc, draw_own_model = 0x0043b990; // in its method table, and what most classes have there
constexpr uint32_t kind_flags = 0x23, kind_group = 0x100000, owner_off = 0x400;

// A part of a model. Vertices are 36 bytes, FVF 0x152, in one array for each frame of a morph. Its strips share them.
constexpr uint32_t part_category = 2, part_next = 8, part_vertices = 0x16, part_vertex_data = 0x1c, part_flags = 0x28, part_details = 0x38, part_strips = 0x44, part_frames = 0x58;
constexpr uint32_t part_skinned = 1; // posed as it is drawn
// RenderD3D sets its blending from these (0x100061d0).
constexpr uint32_t part_blended = 0x402607, part_no_depth = 0x40000, part_never = 0x800000;

struct Part
{
    uint32_t vertices = 0, data = 0, strips = 0;
    std::array<float, 3> first = {};
    Gpu_mesh mesh;
    bool solid = false;
};

struct Place
{
    float turn[9], position[3];
};

std::unordered_map<uint32_t, std::unique_ptr<Part>> parts; // by address in the level's data
std::vector<std::unique_ptr<Part>> old_parts; // their place holds another now, but a frame can still use them
std::vector<Gpu_mesh_buffers*> packs;
std::vector<Part*> fresh;
std::vector<Gpu_occluder> found;

struct Walk
{
    Cpu& c;
    uint32_t nodes, models, objects = 0;

    Place place_of(uint32_t node, const Place& parent)
    {
        float local[12];
        std::memcpy(local, c.host(node), sizeof(local));
        Place place;
        for (int row = 0; row < 4; ++row)
        {
            float* to = row < 3 ? place.turn + row * 3 : place.position;
            for (int axis = 0; axis < 3; ++axis)
            {
                to[axis] = row < 3 ? 0 : parent.position[axis];
                for (int k = 0; k < 3; ++k)
                    to[axis] += local[row * 3 + k] * parent.turn[k * 3 + axis];
            }
        }
        return place;
    }

    uint32_t kind_of(uint32_t node)
    {
        const uint32_t owner = c.rd32(node + node_owner);
        return owner ? c.rd32(c.rd32(owner + owner_kind) + kind_flags) : 0;
    }

    // Each class draws itself. Lights keep another record in place of a model, and those of rooms and portals are never seen.
    bool draws_model(uint32_t node)
    {
        const uint32_t owner = c.rd32(node + node_owner);
        return !owner || c.rd32(c.rd32(owner) + owner_draw) == draw_own_model;
    }

    Part& part_of(uint32_t at)
    {
        auto& known = parts[at];
        const uint32_t count = c.rd16(at + part_vertices), data = c.rd32(at + part_vertex_data), strips = c.rd32(at + part_strips);
        std::array<float, 3> first = {};
        if (count && data)
            std::memcpy(first.data(), c.host(models + data), sizeof(first));
        if (known && known->vertices == count && known->data == data && known->strips == strips && known->first == first)
            return *known;
        if (known)
            old_parts.push_back(std::move(known));
        known = std::make_unique<Part>();
        known->vertices = count;
        known->data = data;
        known->strips = strips;
        known->first = first;
        const uint32_t flags = c.rd32(at + part_flags);
        if (c.rd16(at) == part_skinned || count < 3 || !data || !strips || c.rd32(at + part_frames) > 1 || (flags & (part_blended | part_no_depth | part_never)))
            return *known;
        Gpu_mesh& mesh = known->mesh;
        for (uint32_t strip = c.rd16(models + strips), from = models + strips + 2; strip; --strip)
        {
            const uint32_t length = c.rd16(from);
            from += 2;
            for (uint32_t i = 0; i + 2 < length; ++i)
            {
                const uint32_t a = c.rd16(from + i * 2), b = c.rd16(from + i * 2 + 2), d = c.rd16(from + i * 2 + 4);
                if (a == b || b == d || a == d)
                    continue;
                if (std::max({a, b, d}) >= count)
                    return *known;
                mesh.indices.insert(mesh.indices.end(), {a, i & 1 ? d : b, i & 1 ? b : d});
            }
            from += length * 2;
        }
        if (mesh.indices.empty())
            return *known;
        mesh.vertices.resize(count);
        for (uint32_t i = 0; i < count; ++i)
        {
            const uint32_t vertex = models + data + i * 36;
            std::memcpy(mesh.vertices[i].position, c.host(vertex), 12);
            std::memcpy(mesh.vertices[i].normal, c.host(vertex + 12), 12);
            std::memcpy(mesh.vertices[i].uv[0], c.host(vertex + 28), 8);
        }
        known->solid = true;
        fresh.push_back(known.get());
        return *known;
    }

    void visit_object(uint32_t node, const Place& parent)
    {
        const uint32_t model = c.rd32(node + node_model);
        ++objects;
        if (!model || (c.rd32(node + node_flags) & node_other) || !draws_model(node))
            return;
        Place place = place_of(node, parent);
        std::swap_ranges(place.turn, place.turn + 3, place.turn + 6); // models lie across their node: x along its third axis
        for (uint32_t offset = model; offset; offset = c.rd32(models + offset + part_next))
        {
            const uint32_t at = models + offset;
            const Part& part = part_of(at);
            // A model far away can use another level of detail. All of them tell whether the picture holds it.
            Gpu_occluder& added = found.emplace_back();
            added.mesh = part.solid && (c.rd16(at + part_category) || (c.rd32(at + part_details) & 1)) ? &part.mesh : nullptr;
            added.object = objects;
            added.vertices = part.vertices;
            std::copy(part.first.begin(), part.first.end(), added.first);
            std::memcpy(added.world, &place, sizeof(added.world));
        }
    }

    void visit(uint32_t owner, const Place& place)
    {
        for (uint32_t node = c.rd32(owner + owner_objects); node && !(kind_of(node) & kind_group);)
        {
            if (!(c.rd32(node + node_flags) & node_hidden))
                visit_object(node, place);
            const uint32_t next = c.rd16(node + node_next_object);
            node = next ? nodes + (next - 1) * node_size : 0;
        }
        for (uint32_t node = c.rd32(owner + owner_groups); node && (kind_of(node) & kind_group); node = c.rd32(node + node_next_group))
        {
            const uint32_t group = c.rd32(node + node_owner);
            if (!(c.rd32(node + node_flags) & node_hidden) && !(c.rd32(group + owner_flags) & owner_off))
                visit(group, place_of(node, place));
        }
    }
};
}

void occluders_collect(Cpu& c)
{
    found.clear();
    if (!game->options.shadows)
        return;
    const uint32_t system = c.rd32(c.rd32(system_import));
    const uint32_t scene = c.rd32(system + 0x98), models = c.rd32(system + 0x18a0);
    const uint32_t root = scene ? c.rd32(scene + 0xad8) : 0, data = models ? c.rd32(models + 0x20) : 0;
    if (!root || !data)
        return;
    const uint32_t pool = c.rd32(scene + 4), self = c.r[1];
    c.r[1] = pool;
    const uint32_t nodes = call_guest(c.rd32(c.rd32(pool) + 0x4c), {}, true);
    c.r[1] = self;
    Walk walk = {c, nodes, data};
    const Place still = {{1, 0, 0, 0, 1, 0, 0, 0, 1}, {0, 0, 0}};
    const uint32_t node = c.rd32(root + owner_node);
    walk.visit(root, node ? walk.place_of(node, still) : still);
    if (!fresh.empty())
    {
        std::vector<Gpu_mesh*> meshes;
        for (Part* part : fresh)
            meshes.push_back(&part->mesh);
        if (Gpu_mesh_buffers* pack = gpu_load_meshes(meshes))
            packs.push_back(pack);
        fresh.clear();
    }
    gpu_set_occluders(found);
}

void occluders_reset()
{
    found.clear();
    gpu_set_occluders({});
    for (Gpu_mesh_buffers* pack : packs)
        gpu_release_meshes(pack);
    packs.clear();
    fresh.clear();
    parts.clear();
    old_parts.clear();
}
