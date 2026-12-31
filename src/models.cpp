#include "models.h"
#include "gear.h"
#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstring>
#include <execution>
#include <fstream>
#include <meshoptimizer.h>
#include <sstream>
#include <windows.h>

// The packed render-only format produced by tools/weapons/export.py.
namespace
{
struct Header
{
    uint32_t magic, matches, vertices, indices;
};
struct Packed_section
{
    uint64_t signature;
    uint32_t count, emit;
};
struct Vertex
{
    float position[3], normal[3], uv[2];
};
static_assert(sizeof(Header) == 16 && sizeof(Packed_section) == 16 && sizeof(Vertex) == 32);

// The same four tiles as the optional finishes atlas. Keep the rosary usable
// on a clean install, independently of the other weapon models.
Gpu_texture* rosary_material()
{
    Texture_file file;
    file.width = file.height = 64;
    auto& colour = file.levels.emplace_back(64 * 64 * 4);
    auto& material = file.material.emplace_back(64 * 64 * 4);
    auto tile = [&](int index, uint32_t rgb, uint8_t roughness, uint8_t metal)
    {
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x)
            {
                const int at = ((index / 4 * 16 + y) * 64 + index % 4 * 16 + x) * 4;
                const uint32_t pixel = 0xff000000 | rgb;
                std::memcpy(colour.data() + at, &pixel, 4);
                material[at] = roughness;
                material[at + 1] = material[at + 2] = 128;
                material[at + 3] = metal;
            }
    };
    tile(5, 0x7b4325, 114, 0);   // walnut
    tile(6, 0x80301b, 75, 0);    // rosewood
    tile(10, 0xfabc4b, 78, 250); // gold
    tile(11, 0xc89f5b, 97, 240); // brass
    return upload_override(file, true);
}

// FVF 0x152 retains position and UV when software lighting rewrites its colour.
// Check three corners as well as the count, since weapons share many textures
// with unrelated scene objects and several LODs have identical counts.
// The engine bends scenery in the wind. Six UV pairs stay stable while
// all three position coordinates can change between frames.
uint64_t signature(const void* data, uint32_t count, bool scenery)
{
    const auto* vertex = static_cast<const uint8_t*>(data);
    uint64_t key = count;
    for (unsigned i = 0; i < (scenery ? 6u : 3u); ++i, vertex += 36)
        for (unsigned offset : {0, 4, 8, 28, 32})
        {
            if (scenery && offset < 28)
                continue;
            uint32_t bits;
            std::memcpy(&bits, vertex + offset, 4);
            key = (key ^ bits) * 1099511628211ull;
        }
    return key;
}
}

// The cross is at the origin. Bead centres are one centimetre apart along Z.
// Group each pair of beads and its links once so a shorter grip can use a
// prefix of the same resident index buffer, even at lower detail levels.
void Model_pack::Level::order_strand()
{
    std::array<std::vector<uint32_t>, 28> pairs;
    for (size_t i = 0; i < indices.size(); i += 3)
    {
        float end = 0;
        for (size_t j = i; j < i + 3; ++j)
            end = std::max(end, std::abs(vertices[indices[j]].position[2]));
        auto& pair = pairs[std::min<size_t>(std::lround(end), pairs.size() - 1)];
        pair.insert(pair.end(), indices.begin() + i, indices.begin() + i + 3);
    }
    indices.clear();
    for (const auto& pair : pairs)
    {
        indices.insert(indices.end(), pair.begin(), pair.end());
        strand_indices.push_back((uint32_t)indices.size());
    }
}

// Order the triangles for the GPU and build simpler versions for a distance. Each level starts from the
// one before it, so their errors add up. Leaf cards are separate rectangles that cannot be simplified.
void Model_pack::Mesh::optimize(bool simplify)
{
    const std::vector<Gpu_vertex> vertices = std::move(levels.front().vertices);
    const std::vector<uint32_t> indices = std::move(levels.front().indices);
    levels.clear();
    const float* positions = vertices.front().position;
    constexpr size_t stride = sizeof(Gpu_vertex);
    auto add = [&](std::vector<uint32_t> list, float error)
    {
        meshopt_optimizeVertexCache(list.data(), list.data(), list.size(), vertices.size());
        meshopt_optimizeOverdraw(list.data(), list.data(), list.size(), positions, vertices.size(), stride, 1.05f);
        Level& level = levels.emplace_back();
        level.vertices.resize(vertices.size());
        level.vertices.resize(meshopt_optimizeVertexFetch(level.vertices.data(), list.data(), list.size(), vertices.data(), vertices.size(), stride));
        level.vertices.shrink_to_fit();
        level.indices = std::move(list);
        if (rosary && name == "rosary_strand")
            level.order_strand();
        level.error = error;
    };
    add(indices, 0);
    if (!simplify)
        return;
    struct Attributes
    {
        float normal[3], uv[2];
    };
    std::vector<Attributes> attributes(vertices.size());
    for (size_t i = 0; i < vertices.size(); ++i)
    {
        std::copy_n(vertices[i].normal, 3, attributes[i].normal);
        std::copy_n(vertices[i].uv[0], 2, attributes[i].uv);
    }
    constexpr float weights[] = {0.5f, 0.5f, 0.5f, 1, 1};
    std::vector<uint32_t> list = indices;
    while (levels.size() < 7 && levels.back().indices.size() > 1500)
    {
        const size_t previous = list.size();
        std::vector<uint32_t> next(previous);
        float error = 0;
        next.resize(meshopt_simplifyWithAttributes(next.data(), list.data(), previous, positions, vertices.size(), stride,
                                                   attributes.front().normal, sizeof(Attributes), weights, 5, nullptr, previous / 6 * 3,
                                                   radius * 0.05f, meshopt_SimplifyErrorAbsolute | meshopt_SimplifyPrune, &error));
        if (next.empty() || next.size() > previous * 0.8f)
            break;
        list = std::move(next);
        add(list, levels.back().error + error);
    }
}

// The simplest level whose error stays under half a pixel. Zooming and resolution are part of the projection.
const Model_pack::Level& Model_pack::Mesh::level(const Gpu_draw& draw) const
{
    const float* m = draw.vertex.world_view;
    const float* projection = draw.vertex.projection;
    if (projection[11] == 0)
        return levels.front();
    float scale = 0;
    for (int i = 0; i < 3; ++i)
        scale = std::max(scale, std::sqrt(m[4 * i] * m[4 * i] + m[4 * i + 1] * m[4 * i + 1] + m[4 * i + 2] * m[4 * i + 2]));
    const float depth = (center[0] * m[2] + center[1] * m[6] + center[2] * m[10] + m[14]) * projection[11] - radius * scale;
    if (depth <= 0)
        return levels.front();
    const float pixels = scale * std::abs(projection[5]) * draw.viewport[3] * 0.5f / depth;
    size_t chosen = 0;
    while (chosen + 1 < levels.size() && levels[chosen + 1].error * pixels < 0.5f)
        ++chosen;
    return levels[chosen];
}

bool Model_pack::read(const std::filesystem::path& path, std::istream& in)
{
    Header header;
    if (!in.read(reinterpret_cast<char*>(&header), sizeof(header)) || header.magic != 0x314d5057 ||
        !header.matches || header.matches > 128 || !header.vertices || header.vertices > 150000 ||
        !header.indices || header.indices > 450000 || header.indices % 3)
        return false;
    std::vector<Packed_section> matches(header.matches);
    std::vector<Vertex> packed(header.vertices);
    auto mesh = std::make_unique<Mesh>();
    Level& whole = mesh->levels.emplace_back();
    auto& vertices = whole.vertices;
    auto& indices = whole.indices;
    indices.resize(header.indices);
    if (!in.read(reinterpret_cast<char*>(matches.data()), sizeof(Packed_section) * matches.size()) ||
        !in.read(reinterpret_cast<char*>(packed.data()), sizeof(Vertex) * packed.size()) ||
        !in.read(reinterpret_cast<char*>(indices.data()), 4 * indices.size()))
        return false;
    for (const auto& m : matches)
        if (m.count < (masked ? 6u : 3u) || m.count >= counts.size() || sections.contains(m.signature) ||
            m.emit > (masked ? 3u : 1u) || (m.emit > 1 && matches.size() != 1))
            return false;
    // Scenery can provide an opaque trunk and a close-only layer of fine sprays.
    mesh->opaque = matches.front().emit == 2;
    mesh->detail = matches.front().emit == 3;
    for (uint32_t index : indices)
        if (index >= packed.size())
            return false;
    vertices.reserve(packed.size());
    for (const Vertex& v : packed)
    {
        for (float a : v.position)
            if (!(std::abs(a) < 1000))
                return false;
        for (float a : v.normal)
            if (!(std::abs(a) <= 1.001f))
                return false;
        if (!(v.uv[0] >= 0 && v.uv[0] <= 1 && v.uv[1] >= 0 && v.uv[1] <= 1))
            return false;
        auto& dest = vertices.emplace_back();
        std::memcpy(dest.position, v.position, sizeof(v.position));
        std::memcpy(dest.normal, v.normal, sizeof(v.normal));
        std::memcpy(dest.uv[0], v.uv, sizeof(v.uv));
    }
    for (const auto& m : matches)
    {
        counts.set(m.count);
        sections.emplace(m.signature, Section{mesh.get(), m.emit != 0});
    }
    // A mesh uses the material of its own name, then that of the weapon it is a part of
    // (eagle_slide: eagle), then the shared finishes.
    std::string name = path.stem().u8string();
    mesh->name = name;
    for (int axis = 0; axis < 3; ++axis)
    {
        auto [lo, hi] = std::minmax_element(packed.begin(), packed.end(), [axis](const Vertex& a, const Vertex& b)
        {
            return a.position[axis] < b.position[axis];
        });
        mesh->center[axis] = (lo->position[axis] + hi->position[axis]) * 0.5f;
        mesh->radius = std::hypot(mesh->radius, (hi->position[axis] - lo->position[axis]) * 0.5f);
    }
    mesh->syringe = name == "poison_syringe";
    mesh->rosary = gear_rosary_model(name);
    // Cypresses inherit MODULATE2X from the original prelit mesh. Their
    // generated vertices have no painted light, so white doubled every
    // channel without GI. Supply a neutral canopy fill for that path.
    if (masked && name.starts_with("cypress_"))
        for (auto& vertex : vertices)
            vertex.diffuse = 0xff606060;
    std::error_code error;
    while (!std::filesystem::exists(path.parent_path() / std::filesystem::u8path(name + ".png"), error))
    {
        const size_t part = name.rfind('_');
        if (part == std::string::npos)
        {
            name = "finishes";
            break;
        }
        name.resize(part);
    }
    // Slides, magazines and pickup variants share sheets. Queue the first
    // occurrence while the remaining meshes are still being read.
    auto [it, inserted] = sheets.try_emplace(name);
    mesh->sheet = &it->second;
    if (inserted && (!mesh->rosary || std::filesystem::exists(path.parent_path() / std::filesystem::u8path(name + ".png"), error)))
        mesh->sheet->pending = model_material(path.parent_path() / std::filesystem::u8path(name));
    meshes.push_back(std::move(mesh));
    return true;
}

void Model_pack::start(const char* directory, bool cutout)
{
    label = directory;
    masked = cutout;
    const auto folder = game->package / directory;
    std::error_code error;
    std::filesystem::create_directories(folder, error);
    for (auto at = std::filesystem::directory_iterator(folder, error); !error && at != std::filesystem::directory_iterator(); at.increment(error))
    {
        if (at->path().extension() != ".mesh" || meshes.size() >= 128)
            continue;
        if (label == "weapons" && !gear_model(at->path().stem().u8string()))
            continue;
        std::ifstream in(at->path(), std::ios::binary);
        if (!read(at->path(), in))
            log_line("Ignoring invalid model %s", at->path().filename().u8string().c_str());
    }
    // ZPianoWirePart::Draw (0x503630) submits two handles and a third, separate
    // 12-vertex strand. The game orients local Z between the hands and scales
    // just that axis. Older packs only supplied the folded prop and the handles.
    if (label == "weapons" && game->options.restored_rosary)
    {
        for (const char* name : {"rosary", "rosary_handle", "rosary_strand"})
        {
            if (std::any_of(meshes.begin(), meshes.end(), [name](const auto& mesh) { return mesh->name == name; }))
                continue;
            const HRSRC entry = FindResourceA(nullptr, name, MAKEINTRESOURCEA(10));
            const HGLOBAL data = entry ? LoadResource(nullptr, entry) : nullptr;
            if (!data)
                fatal("Missing rosary model %s", name);
            std::istringstream in(std::string(static_cast<const char*>(LockResource(data)), SizeofResource(nullptr, entry)));
            if (!read(folder / (std::string(name) + ".mesh"), in))
                log_line("Could not bind rosary model %s", name);
        }
    }
    // The materials are read at the same time. finish_loading waits for both.
    optimizing = std::async(std::launch::async, [this]
    {
        const auto begin = std::chrono::steady_clock::now();
        std::for_each(std::execution::par, meshes.begin(), meshes.end(), [this](const auto& mesh)
        {
            mesh->optimize(!masked || mesh->opaque);
        });
        size_t whole = 0, simplest = 0;
        for (const auto& mesh : meshes)
        {
            whole += mesh->levels.front().indices.size() / 3;
            simplest += mesh->levels.back().indices.size() / 3;
        }
        if (whole)
            log_line("Detail levels of %s: %zu triangles, simplest %zu, %lld ms", label.c_str(), whole, simplest,
                     (long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count());
    });
    if (!meshes.empty())
        log_line("Remastered %s: %zu meshes, %zu original sections, %zu materials", label.c_str(), meshes.size(), sections.size(), sheets.size());
}

void Model_pack::finish_loading()
{
    const auto begin = std::chrono::steady_clock::now();
    if (optimizing.valid())
        optimizing.get();
    log_line("Waited %lld ms for detail levels", (long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count());
    for (auto& [name, sheet] : sheets)
    {
        if (!sheet.pending)
            continue;
        sheet.pending->loaded.wait(false);
        if (!sheet.pending->levels.empty() && !sheet.pending->material.empty())
        {
            sheet.separate_properties = !sheet.pending->properties.empty();
            sheet.atlas = upload_override(*sheet.pending, true);
        }
        else
            log_line("Incomplete material %s in %s, keeping the original models", name.c_str(), label.c_str());
        sheet.pending.reset();
    }
    std::vector<Gpu_mesh*> resident;
    for (const auto& mesh : meshes)
    {
        if (mesh->rosary && !mesh->sheet->atlas)
        {
            auto& fallback = sheets["<rosary>"];
            if (!fallback.atlas)
                fallback.atlas = rosary_material();
            mesh->sheet = &fallback;
        }
        if (mesh->sheet->atlas)
            for (Level& level : mesh->levels)
                resident.push_back(&level);
    }
    buffers = gpu_load_meshes(resident);
}

void Model_pack::release()
{
    if (optimizing.valid())
        optimizing.get();
    gpu_release_meshes(buffers);
    buffers = nullptr;
    for (auto& [name, sheet] : sheets)
        gpu_texture_release(sheet.atlas);
    sheets.clear();
    sections.clear();
    stock.clear();
    meshes.clear();
}

// Retain the game's own material sections for the back attachment when
// weapon replacements are off. Never keep a texture alive across scenes.
void Model_pack::remember_stock(Gpu_geometry geometry, const void* vertices, Gpu_texture* texture, std::shared_ptr<int>& lifetime)
{
    if (!texture || geometry.vertices.size() >= counts.size() || !counts[geometry.vertices.size()])
        return;
    const uint64_t key = signature(vertices, uint32_t(geometry.vertices.size()), false);
    const auto found = sections.find(key);
    if (found == sections.end())
        return;
    auto& copy = stock[found->second.mesh][key];
    if (!copy.lifetime.expired())
        return;
    if (!lifetime)
        lifetime = std::make_shared<int>(0);
    copy.lifetime = lifetime;
    copy.texture = texture;
    copy.vertices.assign(geometry.vertices.begin(), geometry.vertices.end());
    copy.indices.assign(geometry.indices.begin(), geometry.indices.end());
}

const Model_pack::Section* Model_pack::lookup(uint32_t count, const void* vertices) const
{
    if (count >= counts.size() || !counts[count])
        return nullptr;
    const auto found = sections.find(signature(vertices, count, masked));
    return found == sections.end() ? nullptr : &found->second;
}

bool Model_pack::enabled(const Mesh& mesh) const
{
    if (!mesh.sheet->atlas)
        return false;
    // Only the restored items explicitly selected at launch bypass the
    // weapon switch. The hospital still needs the actual scalpel.
    return masked ? game->options.remaster_props :
           mesh.syringe ? gear_syringe() : mesh.rosary || game->options.remastered_weapons;
}

// RenderD3D 0x1001bd10 resolves PRM offsets against the current scene.
// Every rigid section in a group, including the head, identifies its mesh.
const Model_pack::Mesh* Model_pack::group(const Cpu& c, uint32_t offset) const
{
    if (!offset)
        return nullptr;
    const uint32_t system = c.rd32(c.rd32(0x10042168));
    const uint32_t data = c.rd32(c.rd32(system + 0x18a0) + 0x20), part = data + offset;
    if (!data || c.rd16(part + 2))
        return nullptr;
    const Section* section = lookup(c.rd16(part + 0x16), c.host(data + c.rd32(part + 0x1c)));
    return section ? section->mesh : nullptr;
}

bool Model_pack::replaces_group(const Cpu& c, uint32_t offset) const
{
    const Mesh* mesh = group(c, offset);
    return mesh && enabled(*mesh);
}

void Model_pack::Mesh::bind(Gpu_draw& draw, bool weapon) const
{
    draw.replacement_weapon = weapon;
    draw.textures[0] = sheet->atlas;
    draw.samplers[0].address_u = draw.samplers[0].address_v = 3;
    draw.samplers[0].mip = 2;
    if (!weapon)
        return;
    if (game->options.advanced_renderer)
    {
        // World draws replace these flags in route_surface. The inventory
        // turntable is forward rendered after scene lighting has finished.
        draw.fragment.scene[1] = 1 | 16 | (sheet->separate_properties ? 4 : 0);
    }
    else if ((rosary || !draw.vertex.lighting.use[0]) && draw.fragment.colour[0][0] == 5)
    {
        // MODULATE2X compensates for baked shading on the stock vertices.
        // Our unlit vertices are white, so use MODULATE for the atlas.
        draw.fragment.colour[0][0] = 4;
    }
}

bool Model_pack::draw(const Gpu_draw& source, uint32_t count, const void* vertices, bool& original, bool first_strip) const
{
    const Section* section = lookup(count, vertices);
    if (!section)
        return false;
    const auto& [mesh, emit] = *section;
    if (!enabled(*mesh))
    {
        original = true;
        return false;
    }
    // Reflected highlight passes on the original surface use the same geometry.
    // PBR replaces those too.
    if (emit && first_strip && (masked || !source.pipeline.blend))
    {
        if (mesh->detail)
        {
            const float* m = source.vertex.world_view;
            if (m[12] * m[12] + m[13] * m[13] + m[14] * m[14] > 2500.f * 2500)
                return true;
        }
        Gpu_draw draw = source;
        mesh->bind(draw, !masked);
        if (masked)
            draw.pipeline.cull = 1;
        if (masked && !mesh->opaque)
        {
            draw.pipeline.blend = 0;
            draw.pipeline.depth_write = 1;
            draw.fragment.test[0] = 7; // D3DCMP_GREATEREQUAL
            draw.fragment.test[1] = 128;
            draw.fragment.test[2] = 1;
            draw.fragment.alpha[0][0] = 2; // select texture alpha
            draw.fragment.alpha[0][1] = 2;
        }
        draw.tessellation = -1;
        draw.grass = false;
        draw.stock_cypress = false;
        draw.thin_leaves = masked && !mesh->opaque && source.stock_cypress;
        if (mesh->rosary && mesh->name == "rosary_strand")
        {
            // 0x503cca scales the 22 cm wire along local Z. Let the beads pass
            // through the gloves while keeping the beads and cross rigid.
            float* z = draw.vertex.world_view + 8;
            const float stretch = std::hypot(z[0], z[1], z[2]);
            if (!(stretch > 0))
                return true;
            for (int i = 0; i < 3; ++i)
                z[i] /= stretch;
            const Level& level = mesh->level(draw);
            const auto pairs = std::clamp(std::lround(11 * stretch), 2L, (long)level.strand_indices.size() - 1);
            gpu_draw(draw, level, level.strand_indices[pairs]);
        }
        else
            gpu_draw(draw, mesh->level(draw));
    }
    return true;
}
