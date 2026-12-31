#include "occluders.h"
#include "gpu.h"
#include "imports.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <emmintrin.h>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace
{
constexpr uint32_t system_import = 0x006625d4; // where hitman2.exe keeps the address of g_pSysInterface

// A node of the scene: 0x70 bytes, starting with its 3x3 rotation. That keeps the images of z, y and x, in this order (0x5c0ea0).
constexpr uint32_t node_size = 0x70, node_position = 0x24, node_centre = 0x30, node_flags = 0x3c, node_radius = 0x4c, node_owner = 0x54, node_next_object = 0x5e, node_next_group = 0x60, node_model = 0x68;
constexpr uint32_t node_other = 0x2000; // its data is not a model
constexpr uint32_t node_hidden = 0xc00;
// Stands in a room, which draws it (0x42fd30). The walk of a group (0x4327b0) passes over it.
constexpr uint32_t node_in_room = 0x200000;
// Its owner.
constexpr uint32_t owner_node = 8, owner_kind = 0xc, owner_flags = 0x30, owner_groups = 0x50, owner_objects = 0x54;
constexpr uint32_t owner_draw = 0xdc, draw_own_model = 0x0043b990; // in its method table, and what most classes have there
// Draws a body in its pose, for each class that has one.
constexpr uint32_t draw_body[] = {0x0047b1f0, 0x00483090, 0x0045a620, 0x00508940, 0x005118f0};
constexpr uint32_t kind_flags = 0x23, kind_group = 0x100000, kind_room = 0x100021, owner_off = 0x400;
// The engine never draws the whole scene (0x433170). Each room that it sees draws what belongs to it, the nodes of its list
// and one more group that it names, such as what stands outdoors. The root is a room too, but only draws its own objects and list.
// The other groups in it are helpers, and are never seen.
constexpr uint32_t room_list = 0xaf, room_names = 0xb3, group_hidden = 0x800, node_of_reference = 0x00422af0;

// A part of a model. Vertices are 36 bytes, FVF 0x152, in one array for each frame of a morph. Its strips share them.
constexpr uint32_t part_category = 2, part_next = 8, part_vertices = 0x16, part_vertex_data = 0x1c, part_flags = 0x28, part_details = 0x38, part_strips = 0x44, part_frames = 0x58;
constexpr uint32_t part_skinned = 1; // posed as it is drawn
// RenderD3D sets its blending from these (0x100061d0).
constexpr uint32_t part_blended = 0x402607, part_no_depth = 0x40000, part_never = 0x800000;

// Glacier paints light into the vertices of bulbs and diffusers. A shade can
// use the very same plaster texture as the walls, even in the same room.
enum class Fixture { none, lamp, bulb_on };
Fixture lamp_fixture(Cpu& c, uint32_t owner)
{
    const uint32_t label = owner ? c.rd32(owner + 4) : 0;
    if (!label)
        return Fixture::none;
    std::string name((const char*)c.host(label));
    for (char& ch : name)
        if (ch >= 'A' && ch <= 'Z')
            ch += 'a' - 'A';
    auto has = [&](const char* word) { return name.find(word) != std::string::npos; };
    if (has("off") || has("nolight") || has("broken") || has("shatter") || has("remain") || has("glow"))
        return Fixture::none;
    if (has("bulp_on") || has("bulb_on"))
        return Fixture::bulb_on;
    if (has("lamp") || has("bulb") || has("bulp") || has("lantern") || has("chandelier") || has("light_on") ||
        has("lightball") || has("lighthouse") || has("light_panel") || has("boxlight"))
        return Fixture::lamp;
    return Fixture::none;
}

uint32_t lamp_tint(Cpu& c, uint32_t at, uint32_t models, Fixture fixture)
{
    const uint32_t flags = c.rd32(at + part_flags);
    // Opaque and translucent prelit parts. The stem, rim and broken glass
    // take vertex lighting (0x80). Some explicitly switched-on bulbs do too.
    const bool relit = (flags & 0x80) != 0;
    if (fixture == Fixture::none || (relit && fixture != Fixture::bulb_on) || (flags & ~0x681a83u) != 0x10)
        return 0;
    const uint32_t count = c.rd16(at + part_vertices), data = c.rd32(at + part_vertex_data);
    if (!data || count < 3)
        return 0;
    uint32_t red = 0, green = 0, blue = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        const uint32_t tint = c.rd32(models + data + 36 * i + 24);
        red += (tint >> 16) & 255;
        green += (tint >> 8) & 255;
        blue += tint & 255;
    }
    // Some sockets are prelit too. They are dark or a neutral mid-grey,
    // while paper shades can be quite dim but have a painted colour.
    const uint32_t peak = std::max({red, green, blue});
    if (peak < 100 * count || (!(flags & 0x80000) && peak < 200 * count && peak - std::min({red, green, blue}) < 6 * count))
        return 0;
    // Mark bulbs whose painted tint the engine overwrites before drawing.
    return (uint32_t(relit) << 24) | (red / count << 16) | (green / count << 8) | (blue / count);
}

struct Part
{
    uint32_t vertices = 0, data = 0, strips = 0;
    std::array<float, 3> first = {};
    Gpu_mesh mesh;
    bool whole = false;       // the mesh holds all of it
    bool see_through = false; // has holes in its texture, or is of glass
    bool moves = false;       // takes its shape as it is drawn
    uint32_t asked = 0, asked_at = 0;
};

struct Place
{
    float turn[9], position[3];
};

// What an object of the level casts with. Nearly all of them never change, so each is only read again every few views, or as
// soon as it gets another model, owner or flags. Those that move, or whose texture is not known yet, are read each time.
struct Standing
{
    uint32_t model = 0, owner = 0, flags = 0;
    bool known = false;
    std::vector<Gpu_occluder> parts;
};
constexpr uint32_t views_between = 8;
std::vector<Standing> standing; // for each node

std::unordered_map<uint32_t, std::unique_ptr<Part>> parts; // by address in the level's data
std::vector<std::unique_ptr<Part>> old_parts; // their place holds another now, but a frame can still use them
std::vector<Gpu_mesh_buffers*> packs;
std::vector<Part*> fresh;
std::vector<Gpu_occluder> found;
std::vector<Posed_occluder> posed;
std::vector<uint32_t> named, references; // by the rooms: nodes of groups, and what the rooms hold for them
std::vector<bool> listed; // by a room, for each node
uint32_t level_views = 0;
constexpr uint32_t most_asked = 60; // the engine can refuse to draw a part, such as one of another level of detail

struct Walk
{
    Cpu& c;
    uint32_t nodes, models, root, objects = 0;

    Place place_of(uint32_t node, const Place& parent)
    {
        float local[12];
        std::memcpy(local, c.host(node), sizeof(local));
        const __m128 turn[3] = {_mm_loadu_ps(parent.turn), _mm_loadu_ps(parent.turn + 3), _mm_loadu_ps(parent.turn + 6)};
        auto image = [&](const float* from, __m128 sum)
        {
            for (int k = 0; k < 3; ++k)
                sum = _mm_add_ps(sum, _mm_mul_ps(_mm_set1_ps(from[k]), turn[k]));
            return sum;
        };
        // Each row overlaps the next one by a float, which is written after it.
        float out[13];
        for (int row = 0; row < 3; ++row)
            _mm_storeu_ps(out + row * 3, image(local + (2 - row) * 3, _mm_setzero_ps()));
        _mm_storeu_ps(out + 9, image(local + 9, _mm_setr_ps(parent.position[0], parent.position[1], parent.position[2], 0)));
        Place place;
        std::memcpy(&place, out, sizeof(place));
        return place;
    }

    uint32_t kind_of(uint32_t node)
    {
        const uint32_t owner = c.rd32(node + node_owner);
        return owner ? c.rd32(c.rd32(owner + owner_kind) + kind_flags) : 0;
    }

    // Each class draws itself. Lights keep another record in place of a model, and those of rooms and portals are never seen.
    uint32_t draw_of(uint32_t node)
    {
        const uint32_t owner = c.rd32(node + node_owner);
        return owner ? c.rd32(c.rd32(owner) + owner_draw) : draw_own_model;
    }

    void add_posed(uint32_t node, const Place& place, bool anywhere = false)
    {
        Posed_occluder& object = posed.emplace_back();
        object = {node, {}, {}, {}, c.rdf32(node + node_radius), anywhere};
        std::copy_n(place.turn, 9, object.turn);
        for (int axis = 0; axis < 3; ++axis)
        {
            object.position[axis] = object.centre[axis] = place.position[axis];
            for (int k = 0; k < 3; ++k)
                object.centre[axis] += c.rdf32(node + node_centre + k * 4) * place.turn[k * 3 + axis];
        }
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
        known->moves = c.rd16(at) == part_skinned || c.rd32(at + part_frames) > 1;
        known->see_through = flags & part_blended;
        if (flags & (part_no_depth | part_never))
            known->moves = false;
        if (known->moves || count < 3 || !data || !strips || (flags & (part_no_depth | part_never)))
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
        known->whole = true;
        fresh.push_back(known.get());
        return *known;
    }

    void visit_object(uint32_t node, const Place& parent)
    {
        const uint32_t model = c.rd32(node + node_model), owner = c.rd32(node + node_owner), flags = c.rd32(node + node_flags);
        const uint32_t number = (node - nodes) / node_size;
        ++objects;
        if (number >= standing.size())
            standing.resize(number + 1);
        Standing& object = standing[number];
        if (object.known && object.model == model && object.owner == owner && object.flags == flags && (number + level_views) % views_between)
        {
            if (object.parts.empty())
                return;
            const Place place = place_of(node, parent);
            for (const Gpu_occluder& part : object.parts)
            {
                Gpu_occluder& added = found.emplace_back(part);
                added.object = objects;
                std::memcpy(added.world, &place, sizeof(added.world));
            }
            return;
        }
        object.parts.clear();
        object.model = model;
        object.owner = owner;
        object.flags = flags;
        object.known = true;
        const uint32_t draw = model && !(flags & node_other) ? draw_of(node) : 0;
        if (!draw || (draw != draw_own_model && std::ranges::find(draw_body, draw) == std::end(draw_body)))
            return;
        const Fixture fixture = draw == draw_own_model ? lamp_fixture(c, owner) : Fixture::none;
        if (!game->options.shadows && fixture == Fixture::none)
            return;
        const Place place = place_of(node, parent);
        if (draw != draw_own_model)
        {
            object.known = false;
            return add_posed(node, place);
        }
        const size_t before = found.size();
        bool moves = false, ask = false;
        for (uint32_t offset = model; offset; offset = c.rd32(models + offset + part_next))
        {
            const uint32_t at = models + offset;
            Part& part = part_of(at);
            const bool casts = c.rd16(at + part_category) || (c.rd32(at + part_details) & 1);
            moves = moves || (part.moves && casts);
            // A model far away can use another level of detail. All of them tell whether the picture holds it.
            Gpu_occluder& added = found.emplace_back();
            added.mesh = part.whole && casts ? &part.mesh : nullptr;
            added.see_through = part.see_through;
            added.object = objects;
            added.vertices = part.vertices;
            added.emission = lamp_tint(c, at, models, fixture);
            std::copy(part.first.begin(), part.first.end(), added.first);
            std::memcpy(added.world, &place, sizeof(added.world));
            // One object of each shape is enough to learn its texture.
            const bool unknown = added.mesh && part.see_through && !gpu_cut_known(part.vertices, part.first.data());
            object.known = object.known && !unknown && !part.moves;
            if (unknown && part.asked < most_asked && part.asked_at != level_views)
            {
                ++part.asked;
                part.asked_at = level_views;
                ask = true;
            }
        }
        if (object.known)
            object.parts.assign(found.begin() + before, found.end());
        if (moves || ask)
            add_posed(node, place, ask);
    }

    bool is_room(uint32_t owner)
    {
        return c.rd32(c.rd32(owner + owner_kind) + kind_flags) == kind_room;
    }

    bool is_listed(uint32_t node)
    {
        const uint32_t i = (node - nodes) / node_size;
        return i < listed.size() && listed[i];
    }

    void find_drawn(uint32_t owner)
    {
        if (is_room(owner))
        {
            const uint32_t reference = c.rd32(owner + room_names);
            if (reference && std::ranges::find(references, reference) == references.end())
                references.push_back(reference);
            // Blocks of ranges of nodes (0x44cf10). An odd length tells that another block follows.
            for (uint32_t block = c.rd32(owner + room_list); block;)
            {
                const uint32_t length = c.rd8(block + 8), more = length & 1;
                for (uint32_t at = block + 0xc + more * 4; at + 4 < block + 0xc + length * 4; at += 8)
                {
                    const uint32_t from = ((c.rd32(at) & ~7u) - nodes) / node_size, to = ((c.rd32(at + 4) & ~7u) - nodes) / node_size;
                    if (to >= listed.size())
                        listed.resize(to + 1);
                    for (uint32_t i = from; i <= to; ++i)
                        listed[i] = true;
                }
                block = more ? c.rd32(block + 0xc) : 0;
            }
        }
        for (uint32_t node = c.rd32(owner + owner_groups); node && (kind_of(node) & kind_group); node = c.rd32(node + node_next_group))
            find_drawn(c.rd32(node + node_owner));
    }

    void visit(uint32_t owner, const Place& place, bool on)
    {
        const bool room = is_room(owner);
        on = on || (room && owner != root);
        for (uint32_t node = c.rd32(owner + owner_objects); node && !(kind_of(node) & kind_group);)
        {
            const uint32_t flags = c.rd32(node + node_flags);
            if (!(flags & node_hidden) && (room || (on && !(flags & node_in_room)) || is_listed(node)))
                visit_object(node, place);
            const uint32_t next = c.rd16(node + node_next_object);
            node = next ? nodes + (next - 1) * node_size : 0;
        }
        for (uint32_t node = c.rd32(owner + owner_groups); node && (kind_of(node) & kind_group); node = c.rd32(node + node_next_group))
        {
            const uint32_t group = c.rd32(node + node_owner), flags = c.rd32(node + node_flags);
            const bool drawn = !(flags & node_hidden) && !(c.rd32(group + owner_flags) & owner_off) && ((on && !(flags & node_in_room)) || is_listed(node));
            visit(group, place_of(node, place), drawn || (!(flags & group_hidden) && std::ranges::find(named, node) != named.end()));
        }
    }
};
}

void occluders_collect(Cpu& c)
{
    found.clear();
    posed.clear();
    if (!game->options.advanced_renderer)
        return;
    // Without shadow maps we only collect the fixtures. Revisit the other
    // objects as soon as the user switches shadows back on.
    static bool shadows = false;
    if (shadows != game->options.shadows)
    {
        shadows = game->options.shadows;
        standing.clear();
    }
    ++level_views;
    const uint32_t system = c.rd32(c.rd32(system_import));
    const uint32_t scene = c.rd32(system + 0x98), models = c.rd32(system + 0x18a0);
    const uint32_t root = scene ? c.rd32(scene + 0xad8) : 0, data = models ? c.rd32(models + 0x20) : 0;
    if (!root || !data)
        return;
    const uint32_t pool = c.rd32(scene + 4), self = c.r[1];
    c.r[1] = pool;
    const uint32_t nodes = call_guest(c.rd32(c.rd32(pool) + 0x4c), {}, true);
    c.r[1] = self;
    Walk walk = {c, nodes, data, root};
    references.clear();
    named.clear();
    listed.assign(listed.size(), false);
    walk.find_drawn(root);
    for (const uint32_t reference : references)
    {
        c.r[1] = scene;
        named.push_back(call_guest(node_of_reference, {reference}, true));
    }
    c.r[1] = self;
    const Place world = {{0, 0, 1, 0, 1, 0, 1, 0, 0}, {0, 0, 0}}; // the renderer's has x and z the other way around
    const uint32_t node = c.rd32(root + owner_node);
    walk.visit(root, node ? walk.place_of(node, world) : world, std::ranges::find(named, node) != named.end());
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

std::span<const Posed_occluder> occluders_posed()
{
    return posed;
}

void occluders_reset()
{
    found.clear();
    posed.clear();
    gpu_set_occluders({});
    for (Gpu_mesh_buffers* pack : packs)
        gpu_release_meshes(pack);
    packs.clear();
    fresh.clear();
    parts.clear();
    old_parts.clear();
    listed.clear();
    standing.clear();
}
