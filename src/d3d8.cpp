#include "game.h"
#include "impacts.h"
#include "gpu.h"
#include "occluders.h"
#include "models.h"
#include "gear.h"
#include "cheats.h"
#include "disguises.h"
#include "injury.h"
#include "aether.h"
#include "textures.h"
#include "fonts.h"
#include "menu.h"
#include "host.h"
#include "focus.h"
#include "wheel.h"
#include "imports.h"
#include "animations.h"
#include "memory.h"
#include <algorithm>
#include <immintrin.h>
#include <SDL3/SDL_cpuinfo.h>
#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <deque>
#include <SDL3/SDL_timer.h>
#include <set>
#include <span>

// Direct3D 8 as RenderD3D.dll uses it, on the graphics device in gpu.cpp. Resources live in guest memory, where the
// game locks them; named textures are uploaded during scene loading. Shaders are reported as absent, so
// the game takes its fixed-function path.
namespace
{
constexpr uint32_t D3DERR_NOTAVAILABLE = 0x8876086au;
constexpr uint32_t D3DERR_INVALIDCALL = 0x8876086cu;
constexpr uint32_t stage_count = 4;
constexpr uint32_t light_count = 8;

enum Format : uint32_t
{
    a8r8g8b8 = 21, x8r8g8b8 = 22, r5g6b5 = 23, x1r5g5b5 = 24, a1r5g5b5 = 25, a4r4g4b4 = 26, a8 = 28, l8 = 50, a8l8 = 51,
    x8l8v8u8 = 62, // a bump texture: how far to push the next texture's coordinates, and its brightness
    d16 = 80, d24s8 = 75, d24x8 = 77, index16 = 101, index32 = 102,
    dxt1 = 0x31545844, dxt2 = 0x32545844, dxt3 = 0x33545844, dxt4 = 0x34545844, dxt5 = 0x35545844,
};

uint32_t vtable_d3d = 0, vtable_device = 0, vtable_texture = 0, vtable_surface = 0, vtable_vertex_buffer = 0, vtable_index_buffer = 0;

bool compressed(uint32_t format)
{
    return (format & 0xffffff) == 0x545844;
}

bool depth_stencil(uint32_t format)
{
    return format == d16 || format == d24s8 || format == d24x8;
}

uint32_t pixel_bytes(uint32_t format)
{
    switch (format)
    {
    case a8r8g8b8: case x8r8g8b8: case x8l8v8u8: case d24s8: case d24x8: return 4;
    case r5g6b5: case x1r5g5b5: case a1r5g5b5: case a4r4g4b4: case a8l8: case d16: return 2;
    case a8: case l8: return 1;
    default: fatal("Direct3D format %u has no native implementation yet", format);
    }
}

bool texture_format(uint32_t format)
{
    switch (format)
    {
    case a8r8g8b8: case x8r8g8b8: case r5g6b5: case x1r5g5b5: case a1r5g5b5: case a4r4g4b4: case a8: case l8: case a8l8: case x8l8v8u8:
    case dxt1: case dxt2: case dxt3: case dxt4: case dxt5: return true;
    default: return false;
    }
}

uint32_t pitch_of(uint32_t format, uint32_t width)
{
    if (compressed(format))
        return std::max(1u, (width + 3) / 4) * (format == dxt1 ? 8 : 16);
    return (width * pixel_bytes(format) + 3) & ~3u;
}

uint32_t rows_of(uint32_t format, uint32_t height)
{
    return compressed(format) ? std::max(1u, (height + 3) / 4) : height;
}

// One level of a texture, or a surface of its own.
struct Image
{
    uint32_t format = 0, width = 0, height = 0, pitch = 0;
    uint32_t memory = 0; // guest copy; 0 for a drawing target, which the game does not lock
    bool changed = false;

    void describe(uint32_t wanted_format, uint32_t wanted_width, uint32_t wanted_height, bool with_memory)
    {
        format = wanted_format;
        width = wanted_width;
        height = wanted_height;
        pitch = pitch_of(format, width);
        if (with_memory)
            memory = heap_alloc(size(), true);
    }
    uint32_t size() const { return pitch * rows_of(format, height); }
};

struct Texture;
std::set<Texture*> disabled_textures;
struct Replacement
{
    std::shared_ptr<Texture_file> file;
    Gpu_texture* gpu = nullptr;
    bool shadow = false;
    bool standby = false, deferred = false;
    std::function<bool()> source_unchanged;
    ~Replacement() { gpu_texture_release(gpu); }
};

// The weak index alone never keeps a material alive, even when
// different objects in the same scene share it.
std::map<std::string, std::weak_ptr<Replacement>> materials;
std::deque<std::shared_ptr<Replacement>> loading;
uint32_t named_count = 0, material_count = 0;
uint64_t preload_start = 0, standby_budget = 0;
uint64_t material_budget = UINT64_MAX, upload_bytes = 0;
uint32_t reduced_count = 0, fallback_count = 0;

// Leave enough space for later surfaces on large maps. Recheck after decoding
// since earlier requests may still have been queued.
uint32_t material_limit()
{
    if (!material_budget)
        return 0;
    if (material_budget < (128ull << 20))
        return 512;
    if (material_budget < (512ull << 20))
        return 1024;
    if (material_budget < (1ull << 30))
        return 2048;
    return UINT32_MAX;
}

enum class Screen_art { none, loading, briefing, portrait, logo };

struct Texture : Com_object
{
    std::shared_ptr<int> lifetime;
    std::vector<Image> levels;
    std::map<uint32_t, uint32_t> surfaces; // level to guest surface
    Gpu_texture* gpu = nullptr;
    std::shared_ptr<Replacement> replacement;
    std::string pending_name;
    bool hd_ui = false;
    int menu_anchor = 0;
    Screen_art picture = Screen_art::none;
    Gpu_texture* artwork = nullptr;
    bool pointer = false;
    float tessellation = -1;
    bool grass = false;
    bool stock_cypress = false;
    Tile_mode tiling = Tile_mode::authored;
    bool painted_shadow = false;
    uint32_t usage = 0, pool = 0;
    void destroyed() override
    {
        lifetime.reset();
        gpu_texture_release(gpu);
        gpu_texture_release(artwork);
        gpu = nullptr;
        artwork = nullptr;
        replacement.reset();
        if (!pending_name.empty())
        {
            disabled_textures.erase(this);
            pending_name.clear();
        }
        for (Image& level : levels)
        {
            if (level.memory)
                heap_free(level.memory);
            level.memory = 0;
        }
    }
};

struct Surface : Com_object
{
    double scale[2] = {1, 1}; // keep full-target viewport edges exact before conversion to float
    Texture* texture = nullptr; // set for a texture's level
    uint32_t level = 0;
    Image own;
    Gpu_texture* gpu = nullptr;
    uint32_t usage = 0, pool = 0;
    Image& image() { return texture ? texture->levels[level] : own; }
    Gpu_texture* target() { return texture ? texture->gpu : gpu; }
    void destroyed() override
    {
        gpu_texture_release(gpu);
        gpu = nullptr;
        if (own.memory)
            heap_free(own.memory);
        own.memory = 0;
    }
};

struct Buffer : Com_object
{
    uint32_t memory = 0, size = 0, usage = 0, format = 0, pool = 0;
    void destroyed() override
    {
        forget_lamps(memory, size);
        heap_free(memory);
        memory = 0;
    }
};

// Everything a state block can hold, by kind, index and sub-index.
enum class State_kind
{
    render,
    stage,
    texture,
    transform,
    material,
    light,
    light_enable,
    viewport,
    vertex_shader,
    stream,
    indices,
};
using State_key = std::array<uint32_t, 3>;
using State_value = std::vector<uint32_t>;
using State_block = std::map<State_key, State_value>;

struct Direct3d : Com_object
{
};

struct Device : Com_object
{
    uint32_t parent = 0, focus_window = 0, behaviour = 0;
    std::array<uint32_t, 13> presentation = {};
    Surface* back_buffer = nullptr;
    Surface* depth_buffer = nullptr;
    Surface* target = nullptr;
    Surface* depth = nullptr;
    State_block state;
    // The live map owns the values for the device's lifetime. Nodes remain at fixed addresses
    // across insertions, so draws and repeated setters can index them directly.
    State_value* render[256] = {};
    State_value* stages[8][32] = {};
    // Draws read dozens of scalar states. Keep these words together while
    // the state map remains authoritative for block capture and playback.
    uint32_t render_words[256] = {};
    uint32_t stage_words[8][32] = {};
    State_value* transforms[257] = {};
    State_value* bindings[(unsigned)State_kind::indices + 1][8] = {};
    std::map<uint32_t, State_block> blocks;
    uint32_t next_block = 1;
    bool recording = false;
    State_block recorded;
    Model_pack weapons, props;
    std::future<void> loading_models;
    uint32_t sort_links = 0;
    std::vector<std::shared_ptr<Replacement>> reloading;
    unsigned reload_frames = 0;
    void destroyed() override
    {
        reloading.clear();
        region_release(sort_links);
        if (loading_models.valid())
            loading_models.get();
        weapons.release();
        props.release();
    }
};
Device* device = nullptr;

float as_float(uint32_t value)
{
    float result;
    std::memcpy(&result, &value, 4);
    return result;
}

uint32_t as_bits(float value)
{
    uint32_t result;
    std::memcpy(&result, &value, 4);
    return result;
}

void log_once(const std::string& text)
{
    static std::set<std::string> seen;
    if (seen.insert(text).second)
        log_line("%s", text.c_str());
}

State_key key_of(State_kind kind, uint32_t index = 0, uint32_t sub = 0)
{
    return {(uint32_t)kind, index, sub};
}

State_value** state_slot(State_kind kind, uint32_t index, uint32_t sub)
{
    switch (kind)
    {
    case State_kind::render: return index < 256 ? &device->render[index] : nullptr;
    case State_kind::stage: return index < 8 && sub < 32 ? &device->stages[index][sub] : nullptr;
    case State_kind::transform: return index <= 256 ? &device->transforms[index] : nullptr;
    default: return index < 8 ? &device->bindings[(unsigned)kind][index] : nullptr;
    }
}

const State_value& state_value(State_kind kind, uint32_t index = 0, uint32_t sub = 0)
{
    static const State_value empty;
    if (auto slot = state_slot(kind, index, sub))
        return *slot ? **slot : empty;
    auto found = device->state.find(key_of(kind, index, sub));
    return found == device->state.end() ? empty : found->second;
}

uint32_t state_number(State_kind kind, uint32_t index = 0, uint32_t sub = 0)
{
    const State_value& value = state_value(kind, index, sub);
    return value.empty() ? 0 : value[0];
}

uint32_t render_state(uint32_t index)
{
    return index < 256 ? device->render_words[index] : state_number(State_kind::render, index);
}

uint32_t stage_state(uint32_t stage, uint32_t index)
{
    return stage < 8 && index < 32 ? device->stage_words[stage][index] : state_number(State_kind::stage, stage, index);
}

void drop(Com_object* object)
{
    if (object && --object->references == 0)
        object->destroyed();
}

// Replaces what the device keeps in `slot`.
void hold(Surface*& slot, Surface* surface)
{
    if (surface)
        ++surface->references;
    drop(slot);
    slot = surface;
}

void state_apply(const State_key& key, std::span<const uint32_t> value)
{
    const State_kind kind = (State_kind)key[0];
    auto slot = state_slot(kind, key[1], key[2]);
    if (slot && !*slot)
        *slot = &device->state[key];
    State_value& current = slot ? **slot : device->state[key];
    if (kind == State_kind::texture || kind == State_kind::stream || kind == State_kind::indices)
    {
        // Retain the binding only when it changes. The stride or base may still need updating.
        const uint32_t old_object = current.empty() ? 0 : current[0], new_object = value.empty() ? 0 : value[0];
        if (old_object != new_object)
        {
            if (new_object)
                ++com_lookup(new_object)->references;
            if (old_object)
                drop(com_lookup(old_object));
        }
    }
    if (slot && kind == State_kind::render)
        device->render_words[key[1]] = value.empty() ? 0 : value[0];
    if (slot && kind == State_kind::stage)
        device->stage_words[key[1]][key[2]] = value.empty() ? 0 : value[0];
    if (value.size() == 1 && current.size() == 1)
        current[0] = value[0];
    else
        current.assign(value.begin(), value.end());
}

void state_apply(const State_key& key, std::initializer_list<uint32_t> value)
{
    state_apply(key, std::span<const uint32_t>(value));
}

void state_set(State_kind kind, uint32_t index, uint32_t sub, std::span<const uint32_t> value)
{
    const State_key key = key_of(kind, index, sub);
    if (device->recording)
        device->recorded[key].assign(value.begin(), value.end());
    else
        state_apply(key, value);
}

void state_set(State_kind kind, uint32_t index, uint32_t sub, std::initializer_list<uint32_t> value)
{
    state_set(kind, index, sub, std::span<const uint32_t>(value));
}

template<size_t count> std::array<uint32_t, count> read_words(Cpu& c, uint32_t at)
{
    std::array<uint32_t, count> value;
    std::memcpy(value.data(), c.host(at), count * 4);
    return value;
}

void write_words(Cpu& c, uint32_t at, const State_value& value)
{
    std::memcpy(c.host(at), value.data(), value.size() * 4);
}

void default_state()
{
    const uint32_t one = as_bits(1.0f);
    const std::pair<uint32_t, uint32_t> render[] =
    {
        {7, device->depth ? 1u : 0u}, {8, 3}, {9, 2}, {14, 1}, {15, 0}, {16, 1}, {19, 2}, {20, 1}, {22, 3}, {23, 4}, {24, 0}, {25, 8}, {26, 0}, {27, 0}, {28, 0}, {29, 0},
        {34, 0}, {35, 0}, {36, 0}, {37, one}, {38, one}, {47, 0}, {48, 0}, {52, 0}, {53, 1}, {54, 1}, {55, 1}, {56, 8}, {57, 0}, {58, 0xffffffff}, {59, 0xffffffff}, {60, 0xffffffff},
        {136, 1}, {137, 1}, {139, 0}, {140, 0}, {141, 1}, {142, 1}, {143, 0}, {145, 1}, {146, 2}, {147, 0}, {148, 0}, {151, 0}, {152, 0}, {154, one}, {161, 1}, {162, 0xffffffff}, {168, 0xf}, {171, 1},
    };
    for (const auto& [index, value] : render)
        state_apply(key_of(State_kind::render, index), {value});
    for (uint32_t stage = 0; stage < 8; ++stage)
    {
        const std::pair<uint32_t, uint32_t> stages[] =
        {
            {1, stage ? 1u : 4u}, {2, 2}, {3, 1}, {4, stage ? 1u : 2u}, {5, 2}, {6, 1}, {7, 0}, {8, 0}, {9, 0}, {10, 0}, {11, stage}, {13, 1}, {14, 1}, {15, 0}, {16, 1}, {17, 1}, {18, 0}, {19, 0}, {20, 0}, {21, 1}, {22, 0}, {23, 0}, {24, 0}, {25, 1}, {26, 1}, {27, 1}, {28, 1},
        };
        for (const auto& [index, value] : stages)
            state_apply(key_of(State_kind::stage, stage, index), {value});
        state_apply(key_of(State_kind::texture, stage), {0});
    }
    State_value identity(16, 0);
    for (int i = 0; i < 4; ++i)
        identity[i * 5] = one;
    for (const uint32_t index : {2, 3, 16, 17, 18, 19, 20, 21, 22, 23, 256})
        state_apply(key_of(State_kind::transform, index), identity);
    State_value material(17, 0);
    std::fill_n(material.begin(), 4, one);
    state_apply(key_of(State_kind::material), material);
    state_apply(key_of(State_kind::vertex_shader), {0});
    state_apply(key_of(State_kind::stream), {0, 0});
    state_apply(key_of(State_kind::indices), {0, 0});
}

void reset_viewport()
{
    const Image& image = device->target->image();
    state_apply(key_of(State_kind::viewport), {0, 0, image.width, image.height, 0, as_bits(1.0f)});
}

// Textures ------------------------------------------------------------------------------------------------------------

Gpu_format gpu_format(uint32_t format)
{
    switch (format)
    {
    case dxt1: return Gpu_format::bc1;
    case dxt2: case dxt3: return Gpu_format::bc2;
    case dxt4: case dxt5: return Gpu_format::bc3;
    default: return depth_stencil(format) ? Gpu_format::depth : Gpu_format::bgra8;
    }
}

uint32_t to_argb(uint32_t format, const uint8_t* at)
{
    const uint32_t word = format == a8 || format == l8 ? at[0] : at[0] | at[1] << 8;
    auto five = [](uint32_t value) { value &= 31; return value << 3 | value >> 2; };
    switch (format)
    {
    case r5g6b5: return 0xff000000u | five(word >> 11) << 16 | ((word >> 5 & 63) << 2 | (word >> 9 & 3)) << 8 | five(word);
    case x1r5g5b5: return 0xff000000u | five(word >> 10) << 16 | five(word >> 5) << 8 | five(word);
    case a1r5g5b5: return (word & 0x8000 ? 0xff000000u : 0) | five(word >> 10) << 16 | five(word >> 5) << 8 | five(word);
    case a4r4g4b4: return (word >> 12) * 0x11000000u | (word >> 8 & 15) * 0x110000u | (word >> 4 & 15) * 0x1100u | (word & 15) * 0x11u;
    case a8: return word << 24;
    case l8: return 0xff000000u | word * 0x010101u;
    case a8l8: return (word >> 8) << 24 | (word & 0xff) * 0x010101u;
    default: fatal("Direct3D texture format %u has no native implementation yet", format);
    }
}

std::vector<uint8_t> upload_data(Cpu& c, const Image& image)
{
    const uint8_t* from = c.host(image.memory);
    if (compressed(image.format))
        return std::vector<uint8_t>(from, from + image.size());
    std::vector<uint8_t> data((size_t)image.width * image.height * 4);
    for (uint32_t y = 0; y < image.height; ++y)
    {
        const uint8_t* row = from + y * image.pitch;
        uint32_t* out = reinterpret_cast<uint32_t*>(data.data()) + (size_t)y * image.width;
        if (image.format == a8r8g8b8)
            std::memcpy(out, row, image.width * 4);
        else if (image.format == x8r8g8b8)
        {
            std::memcpy(out, row, image.width * 4);
            for (uint32_t x = 0; x < image.width; ++x)
                out[x] |= 0xff000000u;
        }
        else if (image.format == x8l8v8u8)
        {
            // The two signed values are stored from 0 to 255, so that filtering between them stays right.
            std::memcpy(out, row, image.width * 4);
            for (uint32_t x = 0; x < image.width; ++x)
                out[x] = (out[x] ^ 0x8080u) | 0xff000000u;
        }
        else
        {
            const uint32_t bytes = pixel_bytes(image.format);
            for (uint32_t x = 0; x < image.width; ++x)
                out[x] = to_argb(image.format, row + x * bytes);
        }
    }
    return data;
}

void upload_original(Cpu& c, Texture* texture)
{
    for (uint32_t i = 0; i < texture->levels.size(); ++i)
    {
        Image& level = texture->levels[i];
        if (!level.changed)
            continue;
        level.changed = false;
        gpu_texture_upload(texture->gpu, i, level.width, level.height, upload_data(c, level));
    }
}

// Decoder threads can work on the next batch while this one uploads.
// Do not retain an entire level of uncompressed mip chains in host memory.
void upload_next()
{
    auto material = std::move(loading.front());
    loading.pop_front();
    auto& file = material->file;
    file->loaded.wait(false);
    if (!file->levels.empty() && material.use_count() > 1)
    {
        if (!material->standby && !file->material.empty())
            file->limit_side(material_limit());
        // Count whole mip chains and allow 64 KiB of alignment per resource.
        uint64_t bytes = 0;
        for (const auto* chain : {&file->levels, &file->material, &file->properties, &file->parallax})
        {
            if (!chain->empty())
                bytes += 65536;
            for (const auto& level : *chain)
                bytes += level.size();
        }
        if (material->standby || !file->material.empty())
        {
            uint64_t& remaining = material->standby ? standby_budget : material_budget;
            if (bytes > remaining)
            {
                // The original has already been uploaded and remains visible.
                material->deferred = true;
                remaining = 0;
                ++fallback_count;
                file.reset();
                return;
            }
            remaining -= bytes;
        }
        upload_bytes += bytes;
        reduced_count += file->reduced;
        material->gpu = upload_override(*file);
        if (!file->reduced)
            material->source_unchanged = std::move(file->source_unchanged);
        if (material->gpu && material->shadow)
            gpu_texture_painted_shadow(material->gpu);
    }
    file.reset();
}

void queue_replacement(Texture* texture, const std::string& name, std::shared_ptr<Texture_file> font = {})
{
    if (!font)
    {
        auto found = materials.find(name);
        if (found != materials.end())
            if (auto existing = found->second.lock(); existing && !existing->deferred)
            {
                texture->replacement = std::move(existing);
                return;
            }
    }
    const auto& original = texture->levels.front();
    auto file = font ? font : texture_replacement(name, std::max(original.width, original.height), material_limit());
    if (!file)
        return;
    auto material = std::make_shared<Replacement>();
    material->file = std::move(file);
    material->shadow = texture->painted_shadow;
    material->standby = !font && !game->options.custom_textures;
    if (!font)
        materials[name] = material;
    texture->replacement = material;
    loading.push_back(std::move(material));
    ++material_count;
    if (loading.size() >= texture_queue_limit())
        upload_next();
}

void finish_preload()
{
    if (!named_count && loading.empty())
        return;
    while (!loading.empty())
        upload_next();
    gpu_finish_uploads();
    log_line("Texture preload: %u originals, %u replacements, GPU ready after %llu ms", named_count,
             material_count, (unsigned long long)(SDL_GetTicks() - preload_start));
    if (material_count)
        log_line("Texture uploads: %llu MiB, %u reduced, %u over budget", (unsigned long long)(upload_bytes >> 20), reduced_count, fallback_count);
    upload_bytes = reduced_count = fallback_count = 0;
    named_count = material_count = 0;
}

Gpu_texture* ready_texture(Cpu& c, Texture* texture)
{
    // Some dynamic surfaces can still be changed through a Direct3D lock.
    upload_original(c, texture);
    if (texture->replacement && (texture->hd_ui || game->options.custom_textures))
    {
        if (texture->replacement->file)
            finish_preload();
        if (texture->replacement->gpu)
            return texture->replacement->gpu;
    }
    return texture->gpu;
}

uint32_t lock_image(Cpu& c, Image& image, uint32_t out, uint32_t rect, uint32_t flags)
{
    if (!image.memory)
        fatal("Locking a Direct3D drawing target has no native implementation yet");
    uint32_t at = image.memory;
    if (rect)
    {
        const uint32_t left = c.rd32(rect), top = c.rd32(rect + 4);
        at += compressed(image.format) ? top / 4 * image.pitch + left / 4 * (image.format == dxt1 ? 8 : 16) : top * image.pitch + left * pixel_bytes(image.format);
    }
    c.wr32(out, image.pitch);
    c.wr32(out + 4, at);
    if (!(flags & 0x10)) // D3DLOCK_READONLY
        image.changed = true;
    return S_OK;
}

void write_description(Cpu& c, uint32_t at, const Image& image, uint32_t type, uint32_t usage, uint32_t pool)
{
    write_words(c, at, {image.format, type, usage, pool, image.size(), 0, image.width, image.height});
}

uint32_t texture_get_level_count(Cpu& c)
{
    return ret_stdcall(c, (uint32_t)com_this<Texture>(c)->levels.size(), 1);
}

uint32_t texture_get_level_desc(Cpu& c)
{
    const Texture* texture = com_this<Texture>(c);
    if (arg(c, 1) >= texture->levels.size())
        return ret_stdcall(c, D3DERR_INVALIDCALL, 3);
    write_description(c, arg(c, 2), texture->levels[arg(c, 1)], 1, texture->usage, texture->pool);
    return ret_stdcall(c, S_OK, 3);
}

uint32_t texture_get_surface_level(Cpu& c)
{
    Texture* texture = com_this<Texture>(c);
    const uint32_t level = arg(c, 1);
    if (level >= texture->levels.size())
        return ret_stdcall(c, D3DERR_INVALIDCALL, 3);
    uint32_t& guest = texture->surfaces[level];
    if (!guest)
    {
        Surface* surface = new Surface;
        surface->texture = texture;
        surface->level = level;
        surface->usage = texture->usage;
        surface->pool = texture->pool;
        guest = com_wrap(surface, vtable_surface);
    }
    else
        ++com_lookup(guest)->references;
    c.wr32(arg(c, 2), guest);
    return ret_stdcall(c, S_OK, 3);
}

uint32_t texture_lock_rect(Cpu& c)
{
    Texture* texture = com_this<Texture>(c);
    if (arg(c, 1) >= texture->levels.size())
        return ret_stdcall(c, D3DERR_INVALIDCALL, 5);
    return ret_stdcall(c, lock_image(c, texture->levels[arg(c, 1)], arg(c, 2), arg(c, 3), arg(c, 4)), 5);
}

uint32_t texture_unlock_rect(Cpu& c)
{
    com_this<Texture>(c);
    return ret_stdcall(c, S_OK, 2);
}

// Uploads happen at the next draw, so there is nothing to load ahead and no order to keep textures in.
uint32_t resource_pre_load(Cpu& c)
{
    return ret_stdcall(c, 0, 1);
}

uint32_t resource_set_priority(Cpu& c)
{
    return ret_stdcall(c, 0, 2);
}

uint32_t texture_get_type(Cpu& c)
{
    return ret_stdcall(c, 3, 1);
}

uint32_t surface_get_desc(Cpu& c)
{
    Surface* surface = com_this<Surface>(c);
    write_description(c, arg(c, 1), surface->image(), 1, surface->usage, surface->pool);
    return ret_stdcall(c, S_OK, 2);
}

uint32_t surface_lock_rect(Cpu& c)
{
    return ret_stdcall(c, lock_image(c, com_this<Surface>(c)->image(), arg(c, 1), arg(c, 2), arg(c, 3)), 4);
}

uint32_t surface_unlock_rect(Cpu& c)
{
    com_this<Surface>(c);
    return ret_stdcall(c, S_OK, 1);
}

uint32_t buffer_lock(Cpu& c)
{
    Buffer* buffer = com_this<Buffer>(c);
    if (arg(c, 1) > buffer->size)
        return ret_stdcall(c, D3DERR_INVALIDCALL, 5);
    c.wr32(arg(c, 3), buffer->memory + arg(c, 1));
    return ret_stdcall(c, S_OK, 5);
}

uint32_t buffer_unlock(Cpu& c)
{
    return ret_stdcall(c, S_OK, 1);
}

// D3DINDEXBUFFER_DESC; the vertex buffer's has the vertex format (kept in `format`) after the size.
uint32_t index_buffer_get_desc(Cpu& c)
{
    const Buffer* buffer = com_this<Buffer>(c);
    write_words(c, arg(c, 1), {buffer->format, 7, buffer->usage, buffer->pool, buffer->size});
    return ret_stdcall(c, S_OK, 2);
}

uint32_t vertex_buffer_get_desc(Cpu& c)
{
    const Buffer* buffer = com_this<Buffer>(c);
    write_words(c, arg(c, 1), {100, 6, buffer->usage, buffer->pool, buffer->size, buffer->format});
    return ret_stdcall(c, S_OK, 2);
}

// The adapter ---------------------------------------------------------------------------------------------------------

void write_capabilities(Cpu& c, uint32_t at)
{
    State_value caps(0xd4 / 4, 0);
    auto set = [&](uint32_t offset, uint32_t value) { caps[offset / 4] = value; };
    set(0x00, 1);          // hardware device
    set(0x0c, 0x00080000); // windowed drawing
    set(0x14, 0x80000001); // present at once or at the next refresh
    set(0x18, 1);
    set(0x1c, 0x0009dfd0 | 0x10000); // system and video memory vertices, textures, hardware transform and lighting
    set(0x20, 0x00000af2); // depth mask, culling, colour write mask, blend operations
    set(0x24, 0x00732191 & ~0x00200000u); // depth test, fog, mip bias, depth bias, anisotropy
    set(0x28, 0xff);
    set(0x2c, 0x1fff);
    set(0x30, 0x1fff);
    set(0x34, 0xff);
    set(0x38, 0x00084208); // smooth colour, specular, alpha, fog
    set(0x3c, 0x00004405 & ~0x2u); // perspective, alpha, projected, mip maps
    set(0x40, 0x07030700); // point, linear and anisotropic minification and magnification; point and linear mips
    set(0x4c, 0x17);       // wrap, mirror, clamp, independent
    set(0x54, 0x1f);
    set(0x58, 4096);
    set(0x5c, 4096);
    set(0x64, 8192);
    set(0x68, 4096);
    set(0x6c, 16);
    set(0x70, as_bits(1e10f));
    set(0x74, as_bits(-1e8f));
    set(0x78, as_bits(-1e8f));
    set(0x7c, as_bits(1e8f));
    set(0x80, as_bits(1e8f));
    set(0x88, 0xff);
    set(0x8c, 8);
    set(0x90, 0x03feffff); // every stage operation except premodulate
    set(0x94, stage_count);
    set(0x98, stage_count);
    set(0x9c, 0x3b);
    set(0xa0, light_count);
    set(0xb0, as_bits(1.0f));
    set(0xb4, 0xfffff);
    set(0xb8, 0xffffff);
    set(0xbc, 1);
    set(0xc0, 255);
    write_words(c, at, caps);
}

uint32_t d3d_get_adapter_count(Cpu& c)
{
    return ret_stdcall(c, 1, 1);
}

uint32_t d3d_get_adapter_identifier(Cpu& c)
{
    const uint32_t at = arg(c, 3);
    std::memset(c.host(at), 0, 1068);
    guest_write_string(at, "native", 512);
    guest_write_string(at + 512, "Native graphics device", 512);
    return ret_stdcall(c, S_OK, 4);
}

uint32_t d3d_get_adapter_mode_count(Cpu& c)
{
    return ret_stdcall(c, 1, 2);
}

void write_mode(Cpu& c, uint32_t at)
{
    write_words(c, at, {(uint32_t)game->options.width, (uint32_t)game->options.height, 60, x8r8g8b8});
}

uint32_t d3d_enum_adapter_modes(Cpu& c)
{
    if (arg(c, 2))
        return ret_stdcall(c, D3DERR_INVALIDCALL, 4);
    write_mode(c, arg(c, 3));
    return ret_stdcall(c, S_OK, 4);
}

uint32_t d3d_get_adapter_display_mode(Cpu& c)
{
    write_mode(c, arg(c, 2));
    return ret_stdcall(c, S_OK, 3);
}

uint32_t d3d_check_device_type(Cpu& c)
{
    return ret_stdcall(c, S_OK, 6);
}

uint32_t d3d_check_device_format(Cpu& c)
{
    const uint32_t usage = arg(c, 4), type = arg(c, 5), format = arg(c, 6);
    bool supported = false;
    if (usage & 2)
        supported = depth_stencil(format) && type == 1;
    else if (usage & 1)
        supported = (format == a8r8g8b8 || format == x8r8g8b8) && (type == 1 || type == 3);
    else
        supported = texture_format(format) && (type == 1 || type == 3);
    log_once("Direct3D format " + std::to_string(format) + ", usage " + std::to_string(usage) + ", type " + std::to_string(type) + (supported ? ": supported" : ": reported as unsupported"));
    return ret_stdcall(c, supported ? S_OK : D3DERR_NOTAVAILABLE, 7);
}

uint32_t d3d_check_multisample(Cpu& c)
{
    return ret_stdcall(c, arg(c, 5) ? D3DERR_NOTAVAILABLE : S_OK, 6);
}

uint32_t d3d_check_depth_match(Cpu& c)
{
    return ret_stdcall(c, depth_stencil(arg(c, 5)) ? S_OK : D3DERR_NOTAVAILABLE, 6);
}

uint32_t d3d_get_device_caps(Cpu& c)
{
    write_capabilities(c, arg(c, 3));
    return ret_stdcall(c, S_OK, 4);
}

Surface* create_target(uint32_t format, uint32_t width, uint32_t height, bool screen = false)
{
    Surface* surface = new Surface;
    surface->own.describe(format, width, height, false);
    surface->usage = depth_stencil(format) ? 2 : 1;
    // Whatever is as large as the game's screen is really as large as the picture.
    const Options& options = game->options;
    if ((int)width == options.width && (int)height == options.height)
    {
        surface->scale[0] = (double)options.draw_width / width;
        surface->scale[1] = (double)options.draw_height / height;
        width = (uint32_t)options.draw_width;
        height = (uint32_t)options.draw_height;
    }
    surface->gpu = screen ? gpu_screen_create(width, height, device->loading_models.valid()) : gpu_texture_create(gpu_format(format), width, height, 1, true);
    com_wrap(surface, vtable_surface);
    return surface;
}

void create_buffers(Cpu& c, uint32_t parameters)
{
    for (uint32_t i = 0; i < 13; ++i)
        device->presentation[i] = c.rd32(parameters + i * 4);
    if (!device->presentation[0] || !device->presentation[1])
    {
        device->presentation[0] = (uint32_t)game->options.width;
        device->presentation[1] = (uint32_t)game->options.height;
    }
    if (!device->presentation[2])
        device->presentation[2] = x8r8g8b8;
    const uint32_t width = device->presentation[0], height = device->presentation[1];
    log_line("Direct3D: %ux%u, format %u, depth format %u, %s", width, height, device->presentation[2], device->presentation[8] ? device->presentation[9] : 0, device->presentation[7] ? "windowed" : "fullscreen");
    device->back_buffer = create_target(device->presentation[2], width, height, true);
    device->depth_buffer = device->presentation[8] ? create_target(device->presentation[9], width, height) : nullptr;
    hold(device->target, device->back_buffer);
    hold(device->depth, device->depth_buffer);
    gpu_clear(device->target->target(), device->depth ? device->depth->target() : nullptr, 7, 0, 1, 0);
}

uint32_t renderer = 0;

uint32_t d3d_create_device(Cpu& c)
{
    if (device)
        fatal("A second Direct3D device has no native implementation yet");
    device = new Device;
    // Separate storage for 65536 draw links, with an uncommitted guard page.
    constexpr uint32_t bytes = 0xc064 + 65536 * 20;
    device->sort_links = region_reserve(bytes + 4096, 0);
    if (!device->sort_links)
        fatal("Could not reserve the RenderD3D sort links");
    memory_commit(device->sort_links, bytes);
    // The front end never needs the 3D packs. Keep the model tables private
    // to this job until the first scene takes ownership on the game thread.
    device->loading_models = std::async(std::launch::async | std::launch::deferred, [owner = device]
    {
        owner->weapons.start("weapons");
        owner->props.start("props", true);
        owner->weapons.finish_loading();
        owner->props.finish_loading();
        gpu_finish_uploads(true);
        log_line("Model packs ready");
    });
    device->parent = arg(c, 0);
    device->focus_window = arg(c, 3);
    device->behaviour = arg(c, 4);
    create_buffers(c, arg(c, 5));
    default_state();
    reset_viewport();
    c.wr32(arg(c, 6), com_wrap(device, vtable_device));
    // The device is stored inside RenderD3D.dll's renderer.
    renderer = arg(c, 6) - 0x1366;
    if (c.rd32(renderer) != 0x100422e0)
        fatal("Direct3D is used by something other than the game's renderer, which has no native implementation yet");
    return ret_stdcall(c, S_OK, 7);
}

// The device ----------------------------------------------------------------------------------------------------------

uint32_t device_ok_1(Cpu& c)
{
    return ret_stdcall(c, S_OK, 1);
}

uint32_t device_begin_scene(Cpu& c)
{
    finish_preload();
    return ret_stdcall(c, S_OK, 1);
}

uint32_t device_get_available_texture_mem(Cpu& c)
{
    return ret_stdcall(c, 256u << 20, 1);
}

uint32_t device_discard_bytes(Cpu& c)
{
    return ret_stdcall(c, S_OK, 2);
}

uint32_t device_get_direct3d(Cpu& c)
{
    ++com_lookup(device->parent)->references;
    c.wr32(arg(c, 1), device->parent);
    return ret_stdcall(c, S_OK, 2);
}

uint32_t device_get_device_caps(Cpu& c)
{
    write_capabilities(c, arg(c, 1));
    return ret_stdcall(c, S_OK, 2);
}

uint32_t device_get_display_mode(Cpu& c)
{
    write_mode(c, arg(c, 1));
    return ret_stdcall(c, S_OK, 2);
}

uint32_t device_get_creation_parameters(Cpu& c)
{
    write_words(c, arg(c, 1), {0, 1, device->focus_window, device->behaviour});
    return ret_stdcall(c, S_OK, 2);
}

// The window draws no pointer of its own while the game runs.
uint32_t device_show_cursor(Cpu& c)
{
    return ret_stdcall(c, 0, 2);
}

uint32_t device_reset(Cpu& c)
{
    drop(device->back_buffer);
    drop(device->depth_buffer);
    create_buffers(c, arg(c, 1));
    default_state();
    reset_viewport();
    return ret_stdcall(c, S_OK, 2);
}

void survey_log();
extern uint64_t survey_pictures;

bool pointer_drawn = false;

uint32_t device_present(Cpu& c)
{
    if (arg(c, 1) || arg(c, 2))
        fatal("Presenting part of the picture has no native implementation yet");
    static uint64_t pictures = 0;
    ++survey_pictures;
    if (++pictures == 1 || pictures % 600 == 0)
    {
        log_line("Picture %llu", (unsigned long long)pictures);
        survey_log();
    }
    const bool custom = game->options.custom_textures;
    if (game->options.persistent_hit_decals || game->options.dismemberment)
        impacts_present();
    if (game->options.modern_animations)
        animations_present();
    host_mouse_frame(hud_active_frame(), pointer_drawn);
    int32_t x, y;
    if (pointer_drawn && host_pointer(x, y))
    {
        // The guest scales pointer movement by MouseSpeed even in menus.
        // Undo that gain only for absolute client positions. Relative gameplay
        // input still reaches the original camera at the selected sensitivity.
        const auto app = c.rd32(0x6a6c5c);
        const float scale = 1.f / std::max(.1f, game->options.mouse_speed);
        c.wr32(app + 0x7e4, as_bits(x * scale));
        c.wr32(app + 0x7e8, as_bits(y * scale));
    }
    pointer_drawn = false;
    gpu_present(device->back_buffer->target());
    if (device->reload_frames && (!--device->reload_frames || !game->options.custom_textures))
        device->reloading.clear();
    // A live settings change may request previously disabled textures.
    // Classic scenes already have them when the saved preference and memory permit.
    if (!custom && game->options.custom_textures && !disabled_textures.empty())
    {
        preload_start = SDL_GetTicks();
        material_budget = gpu_texture_budget();
        for (auto* texture : disabled_textures)
        {
            if (!texture->replacement || texture->replacement->deferred)
                queue_replacement(texture, texture->pending_name);
            texture->pending_name.clear();
        }
        disabled_textures.clear();
        finish_preload();
    }
    return ret_stdcall(c, S_OK, 5);
}

uint32_t hand_out(Cpu& c, Surface* surface, uint32_t out, unsigned arguments)
{
    if (!surface)
    {
        c.wr32(out, 0);
        return ret_stdcall(c, 0x88760866u, arguments); // D3DERR_NOTFOUND
    }
    ++surface->references;
    c.wr32(out, surface->guest);
    return ret_stdcall(c, S_OK, arguments);
}

uint32_t device_get_back_buffer(Cpu& c)
{
    return hand_out(c, device->back_buffer, arg(c, 3), 4);
}

uint32_t device_get_render_target(Cpu& c)
{
    return hand_out(c, device->target, arg(c, 1), 2);
}

uint32_t device_get_depth_surface(Cpu& c)
{
    return hand_out(c, device->depth, arg(c, 1), 2);
}

uint32_t device_set_render_target(Cpu& c)
{
    const uint32_t colour = arg(c, 1), depth = arg(c, 2);
    if (colour)
    {
        Surface* surface = dynamic_cast<Surface*>(com_lookup(colour));
        if (!surface || !surface->target())
            return ret_stdcall(c, D3DERR_INVALIDCALL, 3);
        hold(device->target, surface);
    }
    hold(device->depth, depth ? dynamic_cast<Surface*>(com_lookup(depth)) : nullptr);
    reset_viewport();
    return ret_stdcall(c, S_OK, 3);
}

// The game's own gamma is the launcher's, applied in present.hlsl.
uint32_t device_set_gamma_ramp(Cpu& c)
{
    log_once("Direct3D gamma ramp: left alone");
    return ret_stdcall(c, 0, 3);
}

uint32_t device_create_texture(Cpu& c)
{
    const uint32_t width = arg(c, 1), height = arg(c, 2), usage = arg(c, 4), format = arg(c, 5);
    uint32_t levels = arg(c, 3);
    if (!texture_format(format))
    {
        log_once("CreateTexture format " + std::to_string(format) + ": reported as unsupported");
        return ret_stdcall(c, D3DERR_NOTAVAILABLE, 8);
    }
    if (compressed(format) && ((width | height) & 3))
        fatal("A compressed %ux%u texture has no native implementation yet", width, height);
    uint32_t full = 1;
    while (std::max(width, height) >> full)
        ++full;
    levels = levels ? std::min(levels, full) : full;
    Texture* texture = new Texture;
    texture->usage = usage;
    texture->pool = arg(c, 6);
    for (uint32_t i = 0; i < levels; ++i)
    {
        texture->levels.emplace_back();
        texture->levels.back().describe(format, std::max(1u, width >> i), std::max(1u, height >> i), !(usage & 1));
    }
    texture->gpu = gpu_texture_create(gpu_format(format), width, height, levels, (usage & 1) != 0);
    c.wr32(arg(c, 7), com_wrap(texture, vtable_texture));
    return ret_stdcall(c, S_OK, 8);
}

uint32_t create_buffer(Cpu& c, uint32_t vtable)
{
    Buffer* buffer = new Buffer;
    buffer->size = arg(c, 1);
    buffer->usage = arg(c, 2);
    buffer->format = arg(c, 3);
    buffer->pool = arg(c, 4);
    buffer->memory = heap_alloc(buffer->size, true);
    c.wr32(arg(c, 5), com_wrap(buffer, vtable));
    return ret_stdcall(c, S_OK, 6);
}

uint32_t device_create_vertex_buffer(Cpu& c)
{
    return create_buffer(c, vtable_vertex_buffer);
}

uint32_t device_create_index_buffer(Cpu& c)
{
    return create_buffer(c, vtable_index_buffer);
}

uint32_t device_create_render_target(Cpu& c)
{
    c.wr32(arg(c, 6), create_target(arg(c, 3), arg(c, 1), arg(c, 2))->guest);
    return ret_stdcall(c, S_OK, 7);
}

uint32_t device_create_depth_surface(Cpu& c)
{
    c.wr32(arg(c, 5), create_target(arg(c, 3), arg(c, 1), arg(c, 2))->guest);
    return ret_stdcall(c, S_OK, 6);
}

uint32_t device_create_image_surface(Cpu& c)
{
    Surface* surface = new Surface;
    surface->own.describe(arg(c, 3), arg(c, 1), arg(c, 2), true);
    surface->pool = 2;
    c.wr32(arg(c, 4), com_wrap(surface, vtable_surface));
    return ret_stdcall(c, S_OK, 5);
}

uint32_t device_copy_rects(Cpu& c)
{
    Surface* source = dynamic_cast<Surface*>(com_lookup(arg(c, 1)));
    Surface* destination = dynamic_cast<Surface*>(com_lookup(arg(c, 4)));
    const uint32_t rects = arg(c, 2), count = arg(c, 3), points = arg(c, 5);
    Image& from = source->image();
    Image& to = destination->image();
    if (!from.memory || !to.memory)
        fatal("CopyRects with a drawing target has no native implementation yet");
    if (from.format != to.format)
        return ret_stdcall(c, D3DERR_INVALIDCALL, 6);
    const uint32_t block = compressed(from.format) ? 4 : 1;
    const uint32_t bytes = compressed(from.format) ? (from.format == dxt1 ? 8 : 16) : pixel_bytes(from.format);
    for (uint32_t i = 0; i < (rects ? count : 1); ++i)
    {
        const uint32_t left = rects ? c.rd32(rects + i * 16) : 0, top = rects ? c.rd32(rects + i * 16 + 4) : 0;
        const uint32_t right = rects ? c.rd32(rects + i * 16 + 8) : from.width, bottom = rects ? c.rd32(rects + i * 16 + 12) : from.height;
        const uint32_t x = points ? c.rd32(points + i * 8) : left, y = points ? c.rd32(points + i * 8 + 4) : top;
        if (right > from.width || bottom > from.height || x + right - left > to.width || y + bottom - top > to.height)
            return ret_stdcall(c, D3DERR_INVALIDCALL, 6);
        for (uint32_t row = 0; row < (bottom - top + block - 1) / block; ++row)
            std::memmove(c.host(to.memory + (y / block + row) * to.pitch + x / block * bytes), c.host(from.memory + (top / block + row) * from.pitch + left / block * bytes), (right - left + block - 1) / block * bytes);
    }
    to.changed = true;
    return ret_stdcall(c, S_OK, 6);
}

uint32_t device_update_texture(Cpu& c)
{
    Texture* from = dynamic_cast<Texture*>(com_lookup(arg(c, 1)));
    Texture* to = dynamic_cast<Texture*>(com_lookup(arg(c, 2)));
    size_t skip = 0;
    while (skip < from->levels.size() && from->levels[skip].width != to->levels[0].width)
        ++skip;
    for (size_t i = 0; i < to->levels.size() && i + skip < from->levels.size(); ++i)
    {
        const Image& source = from->levels[i + skip];
        Image& target = to->levels[i];
        if (source.format != target.format || source.size() != target.size() || !source.memory || !target.memory)
            return ret_stdcall(c, D3DERR_INVALIDCALL, 3);
        std::memcpy(c.host(target.memory), c.host(source.memory), source.size());
        target.changed = true;
    }
    return ret_stdcall(c, S_OK, 3);
}

uint32_t device_set_transform(Cpu& c)
{
    state_set(State_kind::transform, arg(c, 1), 0, read_words<16>(c, arg(c, 2)));
    return ret_stdcall(c, S_OK, 3);
}

uint32_t device_get_transform(Cpu& c)
{
    write_words(c, arg(c, 2), state_value(State_kind::transform, arg(c, 1)));
    return ret_stdcall(c, S_OK, 3);
}

uint32_t device_set_viewport(Cpu& c)
{
    state_set(State_kind::viewport, 0, 0, read_words<6>(c, arg(c, 1)));
    return ret_stdcall(c, S_OK, 2);
}

uint32_t device_get_viewport(Cpu& c)
{
    write_words(c, arg(c, 1), state_value(State_kind::viewport));
    return ret_stdcall(c, S_OK, 2);
}

uint32_t device_set_material(Cpu& c)
{
    state_set(State_kind::material, 0, 0, read_words<17>(c, arg(c, 1)));
    return ret_stdcall(c, S_OK, 2);
}

uint32_t device_get_material(Cpu& c)
{
    write_words(c, arg(c, 1), state_value(State_kind::material));
    return ret_stdcall(c, S_OK, 2);
}

uint32_t device_set_light(Cpu& c)
{
    state_set(State_kind::light, arg(c, 1), 0, read_words<26>(c, arg(c, 2)));
    return ret_stdcall(c, S_OK, 3);
}

uint32_t device_light_enable(Cpu& c)
{
    state_set(State_kind::light_enable, arg(c, 1), 0, {arg(c, 2) ? 1u : 0u});
    return ret_stdcall(c, S_OK, 3);
}

uint32_t device_set_render_state(Cpu& c)
{
    state_set(State_kind::render, arg(c, 1), 0, {arg(c, 2)});
    return ret_stdcall(c, S_OK, 3);
}

uint32_t device_get_render_state(Cpu& c)
{
    c.wr32(arg(c, 2), render_state(arg(c, 1)));
    return ret_stdcall(c, S_OK, 3);
}

uint32_t device_set_stage_state(Cpu& c)
{
    state_set(State_kind::stage, arg(c, 1), arg(c, 2), {arg(c, 3)});
    return ret_stdcall(c, S_OK, 4);
}

uint32_t device_get_stage_state(Cpu& c)
{
    c.wr32(arg(c, 3), stage_state(arg(c, 1), arg(c, 2)));
    return ret_stdcall(c, S_OK, 4);
}

uint32_t device_set_texture(Cpu& c)
{
    state_set(State_kind::texture, arg(c, 1), 0, {arg(c, 2)});
    return ret_stdcall(c, S_OK, 3);
}

uint32_t device_get_texture(Cpu& c)
{
    const uint32_t guest = state_number(State_kind::texture, arg(c, 1));
    if (guest)
        ++com_lookup(guest)->references;
    c.wr32(arg(c, 2), guest);
    return ret_stdcall(c, S_OK, 3);
}

uint32_t device_validate(Cpu& c)
{
    c.wr32(arg(c, 1), 1);
    return ret_stdcall(c, S_OK, 2);
}

uint32_t device_begin_state_block(Cpu& c)
{
    device->recording = true;
    device->recorded.clear();
    return ret_stdcall(c, S_OK, 1);
}

uint32_t device_end_state_block(Cpu& c)
{
    device->recording = false;
    device->blocks[device->next_block] = device->recorded;
    c.wr32(arg(c, 1), device->next_block++);
    return ret_stdcall(c, S_OK, 2);
}

uint32_t device_create_state_block(Cpu& c)
{
    if (arg(c, 1) != 1) // D3DSBT_ALL
        fatal("State block type %u has no native implementation yet", arg(c, 1));
    device->blocks[device->next_block] = device->state;
    c.wr32(arg(c, 2), device->next_block++);
    return ret_stdcall(c, S_OK, 3);
}

uint32_t device_apply_state_block(Cpu& c)
{
    const auto found = device->blocks.find(arg(c, 1));
    if (found == device->blocks.end())
        return ret_stdcall(c, D3DERR_INVALIDCALL, 2);
    for (const auto& [key, value] : found->second)
        state_apply(key, value);
    return ret_stdcall(c, S_OK, 2);
}

uint32_t device_capture_state_block(Cpu& c)
{
    const auto found = device->blocks.find(arg(c, 1));
    if (found == device->blocks.end())
        return ret_stdcall(c, D3DERR_INVALIDCALL, 2);
    for (auto& [key, value] : found->second)
        value = device->state[key];
    return ret_stdcall(c, S_OK, 2);
}

uint32_t device_delete_state_block(Cpu& c)
{
    device->blocks.erase(arg(c, 1));
    return ret_stdcall(c, S_OK, 2);
}

uint32_t device_set_vertex_shader(Cpu& c)
{
    if (arg(c, 1) & 1)
        fatal("Vertex shader 0x%x has no native implementation yet", arg(c, 1));
    state_set(State_kind::vertex_shader, 0, 0, {arg(c, 1)});
    return ret_stdcall(c, S_OK, 2);
}

uint32_t device_get_vertex_shader(Cpu& c)
{
    c.wr32(arg(c, 1), state_number(State_kind::vertex_shader));
    return ret_stdcall(c, S_OK, 2);
}

uint32_t device_set_pixel_shader(Cpu& c)
{
    if (arg(c, 1))
        fatal("Pixel shader 0x%x has no native implementation yet", arg(c, 1));
    return ret_stdcall(c, S_OK, 2);
}

uint32_t device_set_stream_source(Cpu& c)
{
    if (arg(c, 1))
        fatal("Vertex stream %u has no native implementation yet", arg(c, 1));
    state_set(State_kind::stream, 0, 0, {arg(c, 2), arg(c, 3)});
    return ret_stdcall(c, S_OK, 4);
}

uint32_t device_set_indices(Cpu& c)
{
    state_set(State_kind::indices, 0, 0, {arg(c, 1), arg(c, 2)});
    return ret_stdcall(c, S_OK, 3);
}

// Drawing -------------------------------------------------------------------------------------------------------------

void colour_of(uint32_t argb, float out[4])
{
    for (int i = 0; i < 4; ++i)
        out[i] = ((argb >> (i == 3 ? 24 : 16 - i * 8)) & 0xff) / 255.0f;
}

void multiply(const float a[16], const float b[16], float out[16])
{
    for (int row = 0; row < 4; ++row)
    {
        for (int column = 0; column < 4; ++column)
        {
            float sum = 0;
            for (int i = 0; i < 4; ++i)
                sum += a[row * 4 + i] * b[i * 4 + column];
            out[row * 4 + column] = sum;
        }
    }
}

const float* transform(uint32_t index)
{
    return reinterpret_cast<const float*>(state_value(State_kind::transform, index).data());
}

void read_vertices(Cpu& c, uint32_t fvf, uint32_t at, uint32_t stride, std::span<Gpu_vertex> vertices)
{
    const uint32_t count = (uint32_t)vertices.size();
    if (fvf == 0x152) // The common world layout: XYZ, normal, diffuse, one UV pair.
    {
        for (uint32_t i = 0; i < count; ++i)
        {
            const uint8_t* from = c.host(at + i * stride);
            Gpu_vertex& vertex = vertices[i];
            std::memcpy(vertex.position, from, 12);
            vertex.position[3] = 1;
            std::memcpy(vertex.normal, from + 12, 12);
            std::memcpy(&vertex.diffuse, from + 24, 4);
            vertex.specular = 0;
            std::memset(vertex.uv, 0, sizeof(vertex.uv));
            std::memcpy(vertex.uv[0], from + 28, 8);
        }
        return;
    }
    const uint32_t position = fvf & 0xe, sets = std::min((fvf >> 8) & 15, 8u);
    const uint32_t weights = position >= 6 ? (position - 4) / 2 : 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        const uint8_t* from = c.host(at + i * stride);
        Gpu_vertex& vertex = vertices[i];
        vertex = {};
        auto take = [&](void* to, uint32_t bytes)
        {
            std::memcpy(to, from, bytes);
            from += bytes;
        };
        take(vertex.position, position == 4 ? 16 : 12);
        from += weights * 4;
        if (fvf & 0x10)
            take(vertex.normal, 12);
        if (fvf & 0x20)
            from += 4;
        if (fvf & 0x40)
            take(&vertex.diffuse, 4);
        if (fvf & 0x80)
            take(&vertex.specular, 4);
        for (uint32_t set = 0; set < sets; ++set)
        {
            const uint32_t sizes[] = {2, 3, 4, 1}, size = sizes[(fvf >> (16 + set * 2)) & 3];
            if (set < 4)
                std::memcpy(vertex.uv[set], from, std::min(size, 3u) * 4);
            from += size * 4;
        }
    }
}

// HM2_SURVEY logs every distinct way the game draws, with its number of draws, each 600 pictures.
std::map<std::string, uint32_t> survey;
uint64_t survey_pictures = 0;

void survey_draw(uint32_t fvf, const Gpu_draw& draw)
{
    static const bool wanted = std::getenv("HM2_SURVEY") != nullptr;
    if (!wanted)
        return;
    const Gpu_pipeline_state& p = draw.pipeline;
    const Gpu_vertex_uniforms& v = draw.vertex;
    const Gpu_fragment_uniforms& f = draw.fragment;
    char text[256];
    std::snprintf(text, sizeof(text), "%s fvf %x light %u n%u src %u%u%u%u spec %u amb %.2f | blend %u %u/%u op%u | z %u%u f%u bias %u st %u/%u | at %u fog %.0f cw %x |", draw.target == device->back_buffer->target() ? "screen" : "texture", fvf, v.lighting.use[0], v.lighting.use[1], v.lighting.sources[0], v.lighting.sources[1], v.lighting.sources[2], v.lighting.sources[3], v.lighting.use[3], v.lighting.scene_ambient[0], p.blend, p.source, p.destination, p.blend_operation, p.depth_test, p.depth_write, p.depth_function, p.depth_bias, p.stencil, p.stencil_function, f.test[0], f.fog[3], p.colour_write);
    std::string key = text;
    std::snprintf(text, sizeof(text), " %s", v.mode[0] ? "transformed" : v.projection[11] != 0 ? "perspective" : "flat");
    key += text;
    for (uint32_t i = 0; i < f.test[2]; ++i)
    {
        std::snprintf(text, sizeof(text), " [%u %x %x a%u %x %x t%u uv%u g%u]", f.colour[i][0], f.colour[i][1], f.colour[i][2], f.alpha[i][0], f.alpha[i][1], f.alpha[i][2], f.result[i][1], v.coordinates[i][0], v.coordinates[i][1]);
        key += text;
    }
    for (uint32_t i = 0; i < v.lighting.use[1]; ++i)
    {
        const Gpu_light& l = v.lighting.lights[i];
        std::snprintf(text, sizeof(text), " L%.0f(%.1f %.1f %.1f a%.1f)", l.position[3], l.diffuse[0], l.diffuse[1], l.diffuse[2], l.ambient[0]);
        key += text;
    }
    ++survey[key];
    static uint64_t in_order = 0;
    if (survey_pictures >= 1500 && survey_pictures < 1501)
        log_line("Order %llu: %s", (unsigned long long)in_order++, key.substr(0, key.find(" L")).c_str());
}

void survey_log()
{
    log_line("Survey of %zu ways of drawing", survey.size());
    for (const auto& [key, count] : survey)
        log_line("Survey %u: %s", count, key.c_str());
    survey.clear();
}

// 0x549f40 stretches the 800 x 600 loading picture to the viewport. LaptopBriefing
// centres an unscaled 640 x 480 picture instead. Fit both to the full output height.
float picture_fraction(const Gpu_draw& draw)
{
    return (4.f / 3.f) * draw.viewport[3] / draw.viewport[2];
}

void fit_picture(Gpu_draw& draw, Screen_art picture)
{
    const float width = draw.vertex.viewport[2], height = draw.vertex.viewport[3];
    const bool load_screen = picture == Screen_art::loading;
    const float sx = load_screen ? width / 800 : 1, sy = load_screen ? height / 600 : 1;
    const float x = picture_fraction(draw) * (load_screen ? 1 : width / 640);
    const float y = load_screen ? 1 : height / 480;
    auto* projection = draw.vertex.projection;
    projection[0] *= x;
    projection[5] *= y;
    // Sprite centres are one guest pixel up and left, plus half the change in
    // sprite scale. Account for the D3D8 half-pixel added by fixed_vertex too.
    projection[8] += ((3 - sx) * x - 1) / width;
    projection[9] -= ((3 - sy) * y - 1) / height;
}

// Draw the full-resolution artwork once per layer, at the position of its first tile
// in the game's draw order. Keep live effects, text and buttons in their own passes.
void draw_panel(Gpu_draw draw, Gpu_texture* art, float x, float y, float w, float h, float left = 0, float right = 1)
{
    draw.textures[0] = art;
    auto& sampler = draw.samplers[0];
    sampler.address_u = sampler.address_v = 3;
    sampler.minify = sampler.magnify = sampler.mip = 2;
    draw.vertex.mode[0] = 1;
    draw.vertex.coordinates[0][2] = 0;
    draw.pipeline.cull = 1;
    const auto geometry = gpu_allocate(4, 6);
    for (int i = 0; i < 4; ++i)
    {
        auto& vertex = geometry.vertices[i];
        vertex = {};
        vertex.position[0] = x + (i & 1 ? w : 0) - .5f;
        vertex.position[1] = y + (i & 2 ? h : 0) - .5f;
        vertex.uv[0][0] = i & 1 ? right : left;
        vertex.uv[0][1] = i & 2 ? 1.f : 0.f;
    }
    constexpr uint32_t indices[] = {0, 1, 2, 2, 1, 3};
    std::copy_n(indices, 6, geometry.indices.begin());
    gpu_submit(draw, geometry, 0);
}

// Return true when an entire layer replaces the tiled sprite. On the mission
// screens we still draw the original sprite in the centre.
bool draw_picture(Cpu& c, Gpu_draw& draw, const Texture& tile, uint32_t sprite)
{
    const float width = draw.vertex.viewport[2], height = draw.vertex.viewport[3];
    const float unit = width * picture_fraction(draw) / 640;
    if (tile.picture == Screen_art::portrait || tile.picture == Screen_art::logo)
    {
        // The white left margin of the portrait extends to fill any extra space.
        if (tile.artwork && tile.picture == Screen_art::portrait)
            draw_panel(draw, tile.artwork, 0, 0, width, height, 1 - width / (288 * unit));
        else if (tile.artwork)
            draw_panel(draw, tile.artwork, 0, 16 * height / 480, 432 * unit, 144 * height / 480);
        return true;
    }

    fit_picture(draw, tile.picture);
    if (tile.artwork)
    {
        // Each half is 384 x 600. Stop at its last texel centre to keep the
        // bilinear filter from picking up the opposite side across the join.
        const float extent = 320 * unit, panel = extent * 384 / 400;
        draw_panel(draw, tile.artwork, width * .5f - extent - panel, 0, panel, height, 0, .5f - .5f / 768);
        draw_panel(draw, tile.artwork, width * .5f + extent, 0, panel, height, .5f + .5f / 768, 1);
    }
    // RenderD3D 0x10009fbe adds half a source texel. The last row and column
    // of partial tiles border black padding. Filter only within their UV bounds.
    draw.samplers[0].address_u = draw.samplers[0].address_v = 3;
    const auto& level = tile.levels.front();
    const float w = c.rdf32(sprite + 2 * 36 + 28) * level.width, h = c.rdf32(sprite + 32) * level.height;
    auto* uv = draw.vertex.texture_transform[0];
    std::fill_n(uv, 16, 0.f);
    uv[0] = w > 0 && w < level.width - 1 ? (w - .5f) / w : 1;
    uv[5] = h > 0 && h < level.height - 1 ? (h - .5f) / h : 1;
    draw.vertex.coordinates[0][2] = 2;
    return false;
}

// The bound attachments, viewport, uniforms and pipeline of the current state.
Gpu_draw prepare_draw(Cpu& c, uint32_t fvf, uint32_t primitive, const Texture** picture = nullptr)
{
    Gpu_draw draw;
    std::memset(&draw.vertex, 0, sizeof(draw.vertex));
    std::memset(&draw.fragment, 0, sizeof(draw.fragment));
    if (render_state(151))
        fatal("Vertex blending mode %u has no native implementation yet", render_state(151));
    if (render_state(152))
        fatal("User clip planes have no native implementation yet");
    draw.target = device->target->target();
    draw.depth = device->depth ? device->depth->target() : nullptr;
    const State_value& viewport = state_value(State_kind::viewport);
    for (int i = 0; i < 4; ++i)
    {
        draw.vertex.viewport[i] = (float)viewport[i];
        draw.viewport[i] = (float)(viewport[i] * device->target->scale[i & 1]);
    }
    draw.viewport[4] = as_float(viewport[4]);
    draw.viewport[5] = as_float(viewport[5]);

    Gpu_pipeline_state& pipeline = draw.pipeline;
    pipeline.topology = primitive == 1 ? 1 : primitive <= 3 ? 2 : 4;
    pipeline.fill = render_state(8);
    pipeline.cull = render_state(22);
    pipeline.blend = render_state(27) ? 1 : 0;
    if (pipeline.blend)
    {
        pipeline.source = render_state(19);
        pipeline.destination = render_state(20);
        pipeline.blend_operation = render_state(171);
    }
    pipeline.has_depth = draw.depth ? 1 : 0;
    if (draw.depth && render_state(7))
    {
        pipeline.depth_test = 1;
        pipeline.depth_write = render_state(14) ? 1 : 0;
        pipeline.depth_function = render_state(23);
        pipeline.depth_bias = render_state(47);
    }
    if (draw.depth && render_state(52))
    {
        pipeline.stencil = 1;
        pipeline.stencil_fail = render_state(53);
        pipeline.stencil_depth_fail = render_state(54);
        pipeline.stencil_pass = render_state(55);
        pipeline.stencil_function = render_state(56);
        pipeline.stencil_mask = render_state(58) & 0xff;
        pipeline.stencil_write_mask = render_state(59) & 0xff;
        draw.stencil_reference = render_state(57);
    }
    pipeline.colour_write = render_state(168) & 0xf;
    if (render_state(9) == 1)
        log_once("Flat shading is drawn smooth");

    Gpu_vertex_uniforms& vertex = draw.vertex;
    const bool transformed = (fvf & 0xe) == 4;
    const float* view = transform(2);
    multiply(transform(256), view, vertex.world_view);
    std::memcpy(vertex.projection, transform(3), 64);
    vertex.mode[0] = transformed;
    vertex.lighting.use[0] = render_state(137) && !transformed;
    vertex.mode[1] = render_state(143) ? 1 : 0;
    // A vertex colour the vertex does not have falls back to the material.
    const bool vertex_colours = render_state(141) != 0;
    const uint32_t source_states[] = {145, 146, 147, 148};
    for (int i = 0; i < 4; ++i)
    {
        const uint32_t source = vertex_colours ? render_state(source_states[i]) : 0;
        vertex.lighting.sources[i] = (source == 1 && (fvf & 0x40)) || (source == 2 && (fvf & 0x80)) ? source : 0;
    }
    vertex.lighting.use[2] = render_state(142) ? 1 : 0;
    vertex.lighting.use[3] = render_state(29) ? 1 : 0;
    const float* material = reinterpret_cast<const float*>(state_value(State_kind::material).data());
    std::memcpy(vertex.lighting.material_diffuse, material, 16);
    std::memcpy(vertex.lighting.material_ambient, material + 4, 16);
    std::memcpy(vertex.lighting.material_specular, material + 8, 16);
    std::memcpy(vertex.lighting.material_emissive, material + 12, 16);
    colour_of(render_state(139), vertex.lighting.scene_ambient);
    vertex.lighting.scene_ambient[3] = material[16];
    if (vertex.lighting.use[0])
    {
        for (auto it = device->state.lower_bound(key_of(State_kind::light_enable)); it != device->state.end() && it->first[0] == (uint32_t)State_kind::light_enable; ++it)
        {
            const State_value& light = state_value(State_kind::light, it->first[1]);
            if (!it->second[0] || light.empty())
                continue;
            if (vertex.lighting.use[1] == light_count)
            {
                log_once("More than 8 lights are on; the rest are left out");
                break;
            }
            // D3DLIGHT8: type, diffuse, specular, ambient, position, direction, range, falloff, attenuation 0-2, theta, phi
            const float* from = reinterpret_cast<const float*>(light.data()) + 1;
            Gpu_light& to = vertex.lighting.lights[vertex.lighting.use[1]++];
            std::memcpy(to.diffuse, from, 48);
            for (int i = 0; i < 3; ++i)
            {
                to.position[i] = from[12] * view[i] + from[13] * view[4 + i] + from[14] * view[8 + i] + view[12 + i];
                to.direction[i] = from[15] * view[i] + from[16] * view[4 + i] + from[17] * view[8 + i];
            }
            const float length = std::sqrt(to.direction[0] * to.direction[0] + to.direction[1] * to.direction[1] + to.direction[2] * to.direction[2]);
            for (int i = 0; i < 3 && length > 0; ++i)
                to.direction[i] /= length;
            to.position[3] = (float)light[0];
            to.direction[3] = from[18];
            to.attenuation[0] = from[20];
            to.attenuation[1] = from[21];
            to.attenuation[2] = from[22];
            to.attenuation[3] = from[19];
            to.cone[0] = std::cos(from[23] / 2);
            to.cone[1] = std::cos(from[24] / 2);
            // RenderD3D (0x1001ceb0) gives a model its three strongest lamps in slots 0 to 2 and the level's directional light,
            // the only kind with an ambient part, in slot 3.
            to.cone[2] = light[0] == 3 && (it->first[1] == 3 || to.ambient[0] || to.ambient[1] || to.ambient[2]) ? 1.0f : 0.0f;
        }
    }

    Gpu_fragment_uniforms& fragment = draw.fragment;
    colour_of(render_state(60), fragment.texture_factor);
    colour_of(render_state(34), fragment.fog_colour);
    if (render_state(28))
    {
        const uint32_t mode = render_state(35) ? render_state(35) : transformed ? 0 : render_state(140);
        fragment.fog[0] = as_float(render_state(36));
        fragment.fog[1] = as_float(render_state(37));
        fragment.fog[2] = as_float(render_state(38));
        fragment.fog[3] = mode ? (float)mode : 4.0f;
    }
    fragment.test[0] = render_state(15) ? render_state(25) : 0;
    fragment.test[1] = render_state(24) & 0xff;
    fragment.test[3] = render_state(29) ? 1 : 0;
    for (uint32_t stage = 0; stage < stage_count; ++stage)
    {
        const uint32_t operation = stage_state(stage, 1);
        if (operation <= 1)
            break;
        const uint32_t alpha_operation = std::max(1u, stage_state(stage, 4));
        const bool bump = operation == 22 || operation == 23;
        for (const uint32_t used : {operation, alpha_operation})
        {
            if (used == 17 || (used == 22 || used == 23) && !(bump && used == operation && used != alpha_operation) || used > 26)
                fatal("Texture stage operation %u has no native implementation yet", used);
        }
        if (bump)
        {
            log_once("Bump mapped reflections drawn");
            for (uint32_t i = 0; i < 4; ++i)
                fragment.bump[stage][i] = as_float(stage_state(stage, 7 + i));
            fragment.result[stage][2] = stage_state(stage, 22);
            fragment.result[stage][3] = stage_state(stage, 23);
        }
        fragment.test[2] = stage + 1;
        const uint32_t colour[] = {operation, stage_state(stage, 2), stage_state(stage, 3), stage_state(stage, 26)};
        const uint32_t alpha[] = {alpha_operation, stage_state(stage, 5), stage_state(stage, 6), stage_state(stage, 27)};
        std::memcpy(fragment.colour[stage], colour, 16);
        std::memcpy(fragment.alpha[stage], alpha, 16);
        fragment.result[stage][0] = stage_state(stage, 28);
        bool hd_ui = false;
        const uint32_t guest = state_number(State_kind::texture, stage);
        if (guest)
        {
            Texture* texture = dynamic_cast<Texture*>(com_lookup(guest));
            draw.textures[stage] = ready_texture(c, texture);
            hd_ui = texture->hd_ui;
            if (!stage)
            {
                if (picture && texture->picture != Screen_art::none)
                    *picture = texture;
                pointer_drawn |= texture->pointer;
                if (texture->pointer && host_pointer_outside())
                    pipeline.colour_write = 0;
                if (texture->menu_anchor && menu_margin() > 0)
                {
                    // The gun smoke uses a separate 4:3 viewport. Move the
                    // viewport itself to avoid cutting the effect off at its edge.
                    if (texture->menu_anchor > 0 && viewport[2] == 640)
                        draw.viewport[0] = game->options.draw_width - draw.viewport[2];
                    else
                    {
                        const float offset = 2.f * texture->menu_anchor * menu_margin() / game->options.width;
                        for (int row = 0; row < 16; row += 4)
                            vertex.projection[row] += offset * vertex.projection[row + 3];
                    }
                }
                draw.tessellation = texture->tessellation;
                draw.grass = texture->grass;
                draw.stock_cypress = texture->stock_cypress;
                draw.tiling = texture->tiling;
            }
            fragment.result[stage][1] = 1;
        }
        const uint32_t coordinate = stage_state(stage, 11), flags = stage_state(stage, 24);
        vertex.coordinates[stage][0] = coordinate & 0xffff;
        vertex.coordinates[stage][1] = coordinate >> 16;
        vertex.coordinates[stage][2] = transformed ? 0 : flags & 0xff;
        vertex.coordinates[stage][3] = (flags & 0x100) ? 1 : 0;
        std::memcpy(vertex.texture_transform[stage], transform(16 + stage), 64);
        Gpu_sampler_state& sampler = draw.samplers[stage];
        sampler.address_u = stage_state(stage, 13);
        sampler.address_v = stage_state(stage, 14);
        sampler.magnify = stage_state(stage, 16);
        sampler.minify = stage_state(stage, 17);
        sampler.mip = stage_state(stage, 18);
        sampler.bias = as_float(stage_state(stage, 19));
        if (hd_ui)
        {
            sampler.minify = sampler.magnify = sampler.mip = 2;
            sampler.bias = -0.4f;
        }
        sampler.anisotropy = std::clamp(stage_state(stage, 21), 1u, 16u);
    }
    survey_draw(fvf, draw);
    return draw;
}

// Expand strips and fans into independent primitives in the frame index buffer.
size_t index_count(uint32_t primitive, uint32_t count)
{
    return size_t(count) * (primitive == 1 ? 1 : primitive <= 3 ? 2 : 3);
}

template<typename Corner> void list_indices(uint32_t primitive, uint32_t count, std::span<uint32_t> indices, Corner at)
{
    if (primitive == 1 || primitive == 2 || primitive == 4)
    {
        for (size_t i = 0; i < indices.size(); ++i)
            indices[i] = at((uint32_t)i);
        return;
    }
    uint32_t* out = indices.data();
    for (uint32_t i = 0; i < count; ++i)
    {
        switch (primitive)
        {
        case 3: *out++ = at(i); *out++ = at(i + 1); break;
        case 5: *out++ = at(i); *out++ = at(i + 1 + (i & 1)); *out++ = at(i + 2 - (i & 1)); break;
        case 6: *out++ = at(0); *out++ = at(i + 1); *out++ = at(i + 2); break;
        default: fatal("Direct3D primitive type %u is not valid", primitive);
        }
    }
}

uint32_t corner_count(uint32_t primitive, uint32_t count)
{
    return primitive == 1 ? count : primitive == 2 ? count * 2 : primitive == 3 ? count + 1 : primitive == 4 ? count * 3 : count + 2;
}

uint32_t draw_plain(Cpu& c, uint32_t primitive, uint32_t count, uint32_t vertices, uint32_t stride)
{
    const uint32_t fvf = state_number(State_kind::vertex_shader);
    if (count)
    {
        const auto draw = prepare_draw(c, fvf, primitive);
        const auto geometry = gpu_allocate(corner_count(primitive, count), index_count(primitive, count));
        list_indices(primitive, count, geometry.indices, [](uint32_t corner) { return corner; });
        read_vertices(c, fvf, vertices, stride, geometry.vertices);
        gpu_submit(draw, geometry, fvf == 0x152 && stride == 36 ? vertices : 0);
    }
    return S_OK;
}

// Widen 16-bit lists and strips to the GPU's 32-bit index format.
// Subtracting first wraps out-of-range low indices above the last vertex.
bool expand_indices(bool strip, std::span<uint32_t> indices, const uint8_t* source, uint32_t first, uint32_t vertices)
{
    const __m128i zero = _mm_setzero_si128();
    const __m128i base = _mm_set1_epi16((short)first);
    const __m128i last = _mm_set1_epi16((short)(vertices - 1));
    __m128i excess = zero;
    size_t i = 0;
    if (!strip)
    {
        for (; i + 8 <= indices.size(); i += 8)
        {
            const __m128i packed = _mm_loadu_si128((const __m128i*)(source + i * 2));
            const __m128i local = _mm_sub_epi16(packed, base);
            excess = _mm_or_si128(excess, _mm_subs_epu16(local, last));
            auto* dst = (__m128i*)(indices.data() + i);
            _mm_storeu_si128(dst, _mm_unpacklo_epi16(local, zero));
            _mm_storeu_si128(dst + 1, _mm_unpackhi_epi16(local, zero));
        }
        for (; i < indices.size(); ++i)
        {
            uint16_t value;
            std::memcpy(&value, source + i * 2, sizeof(value));
            const uint32_t index = value - first;
            if (index >= vertices)
                return false;
            indices[i] = index;
        }
        return _mm_movemask_epi8(_mm_cmpeq_epi8(excess, zero)) == 0xffff;
    }
    // Four triangles of a strip use six successive indices.
    const size_t count = indices.size() / 3;
    // The vector load must fit in the strip's count + 2 source indices.
    for (; i + 6 <= count; i += 4)
    {
        const __m128i packed = _mm_loadu_si128((const __m128i*)(source + i * 2));
        const __m128i local = _mm_sub_epi16(packed, base);
        excess = _mm_or_si128(excess, _mm_subs_epu16(local, last));
        // abc bdc cde dfe
        const __m128i a = _mm_shufflelo_epi16(local, _MM_SHUFFLE(1, 2, 1, 0));
        const __m128i b = _mm_shufflelo_epi16(local, _MM_SHUFFLE(3, 2, 2, 3));
        const __m128i d = _mm_shufflelo_epi16(_mm_srli_si128(local, 4), _MM_SHUFFLE(2, 3, 1, 2));
        auto* dst = (__m128i*)(indices.data() + 3 * i);
        _mm_storeu_si128(dst, _mm_unpacklo_epi16(a, zero));
        _mm_storeu_si128(dst + 1, _mm_unpacklo_epi16(b, zero));
        _mm_storeu_si128(dst + 2, _mm_unpacklo_epi16(d, zero));
    }
    if (_mm_movemask_epi8(_mm_cmpeq_epi8(excess, zero)) != 0xffff)
        return false;
    for (; i < count; ++i)
    {
        uint16_t tri[3];
        std::memcpy(tri, source + 2 * i, sizeof(tri));
        if (i & 1)
            std::swap(tri[1], tri[2]);
        for (int j = 0; j < 3; ++j)
        {
            const uint32_t index = tri[j] - first;
            if (index >= vertices)
                return false;
            indices[3 * i + j] = index;
        }
    }
    return true;
}

// The point stream feeds RenderD3D's billboards. The corners use a common
// set of view-space offsets. Only the final stores round to float when
// the guest has selected double precision.
template<class Real>
static void write_billboards(Cpu& c, uint32_t src, uint32_t dst, uint32_t basis, uint32_t colour, uint32_t count)
{
    __m128 corners[3];
    for (unsigned k = 0; k < 3; ++k)
    {
        const uint32_t p = basis + 4 * k;
        corners[k] = _mm_setr_ps(c.rdf32(p), c.rdf32(p + 12), c.rdf32(p + 24), c.rdf32(p + 36));
    }
    for (uint32_t i = 0; i < count; ++i, src += 24)
    {
        __m128 p[4];
        const float size = c.rdf32(src + 12);
        for (unsigned k = 0; k < 3; ++k)
        {
            const float origin = c.rdf32(src + 4 * k);
            if constexpr (sizeof(Real) == 8)
            {
                const __m128d scale = _mm_set1_pd(size), base = _mm_set1_pd(origin);
                const __m128d lo = _mm_cvtps_pd(corners[k]);
                const __m128d hi = _mm_cvtps_pd(_mm_movehl_ps(corners[k], corners[k]));
                p[k] = _mm_movelh_ps(_mm_cvtpd_ps(_mm_add_pd(_mm_mul_pd(lo, scale), base)),
                                    _mm_cvtpd_ps(_mm_add_pd(_mm_mul_pd(hi, scale), base)));
            }
            else
                p[k] = _mm_add_ps(_mm_mul_ps(corners[k], _mm_set1_ps(size)), _mm_set1_ps(origin));
        }
        p[3] = _mm_setzero_ps();
        _MM_TRANSPOSE4_PS(p[0], p[1], p[2], p[3]);
        for (unsigned j = 0; j < 4; ++j, dst += 36)
        {
            std::memcpy(c.host(dst), &p[j], 16);
            const uint32_t u = c.rd32(src + (j == 0 || j == 3 ? 16 : 20));
            const __m128i attrs = _mm_setr_epi32(0, 0x3f800000, colour, u);
            std::memcpy(c.host(dst + 16), &attrs, 16);
            c.wrf32(dst + 32, j < 2 ? 0.f : 1.f);
        }
    }
}

// The point batch, its basis and both dynamic buffers live through a
// synchronous Lock -> Unlock -> DrawIndexedPrimitive at 0x1000a214.
// No other consumer reads these write-only streams. Keep the first quad
// for draw routing and the last for the translated x87 and register state.
struct Particle_batch
{
    uint32_t source, basis, colour, count, vertices, indices, first;
    bool precise;
    uint16_t quad[6];
};
Particle_batch particles = {};

void write_quad_indices(Cpu& c, uint32_t dst, uint32_t base, const uint16_t* pattern, uint32_t n)
{
    uint32_t i = 0;
    if (n >= 4)
    {
        uint16_t indices[24];
        for (unsigned k = 0; k < 24; ++k)
            indices[k] = uint16_t(base + (k / 6) * 4 + pattern[k % 6]);
        __m128i block[3];
        std::memcpy(block, indices, sizeof(block));
        for (; i + 4 <= n; i += 4)
        {
            std::memcpy(c.host(dst + i * 12), block, sizeof(block));
            for (auto& v : block)
                v = _mm_add_epi16(v, _mm_set1_epi16(16));
        }
    }
    for (; i < n; ++i)
        for (unsigned j = 0; j < 6; ++j)
            c.wr16(dst + i * 12 + j * 2, uint16_t(base + i * 4 + pattern[j]));
}

void expand_pending(Cpu& c)
{
    if (!particles.count)
        return;
    const auto& batch = particles;
    if (batch.precise)
        write_billboards<double>(c, batch.source, batch.vertices, batch.basis, batch.colour, batch.count - 1);
    else
        write_billboards<float>(c, batch.source, batch.vertices, batch.basis, batch.colour, batch.count - 1);
    if (batch.indices)
        write_quad_indices(c, batch.indices, batch.first, batch.quad, batch.count - 1);
    particles = {};
}

uint32_t draw_indexed(Cpu& c, uint32_t primitive, uint32_t first, uint32_t vertex_count, uint32_t count, uint32_t indices, bool wide, uint32_t vertices, uint32_t stride)
{
    const uint32_t fvf = state_number(State_kind::vertex_shader);
    if (!count || !vertex_count)
        return S_OK;
    auto corner = [&](uint32_t number)
    {
        const uint32_t index = (wide ? c.rd32(indices + number * 4) : c.rd16(indices + number * 2)) - first;
        if (index >= vertex_count)
            fatal("A Direct3D index points outside its declared vertices");
        return index;
    };
    const uint32_t start = vertices + first * stride;
    const bool sprite = fvf == 0x152 && stride == 36 && vertex_count >= 4 && c.rd32(c.r[4]) == 0x10009fc4;
    const Texture* picture = nullptr;
    auto draw = prepare_draw(c, fvf, primitive, sprite ? &picture : nullptr);
    if (picture && draw_picture(c, draw, *picture, start))
        return S_OK;
    if (fvf == 0x152 && stride == 36)
    {
        draw.source_vertices = vertex_count;
        std::memcpy(draw.source_first, c.host(start), sizeof(draw.source_first));
    }
    // RenderD3D.dll's billboard draw at 0x10009fbe always writes the
    // normal (0,0,1). Keep the exact packed data after reading the first
    // vertex for routing. All other geometry follows normal conversion.
    const bool billboard = vertex_count && c.rd32(c.r[4]) == 0x10009fc4 && fvf == 0x152 && stride == 36 &&
                           draw.pipeline.blend && draw.pipeline.source == 5 && !draw.pipeline.depth_write &&
                           primitive == 4 && draw.tessellation < 0 && !draw.grass;
    if (particles.count)
    {
        const auto& batch = particles;
        if (billboard && !wide && start == batch.vertices && first == batch.first &&
            batch.indices && indices == batch.indices && vertex_count == batch.count * 4 && count == batch.count * 2)
        {
            static_assert(sizeof(Gpu_particle) == 24);
            const auto* points = reinterpret_cast<const Gpu_particle*>(c.host(batch.source));
            float basis[12];
            std::memcpy(basis, c.host(batch.basis), sizeof(basis));
            Gpu_vertex vertex;
            read_vertices(c, fvf, start, stride, {&vertex, 1});
            if (gpu_submit_particles(draw, vertex, {points, batch.count}, basis, batch.colour, batch.precise, batch.quad))
            {
                particles = {};
                return S_OK;
            }
        }
        // Restore the original stream before any model probes or ordinary draw.
        expand_pending(c);
    }
    bool original = false;
    if (fvf == 0x152 && stride == 36 && primitive >= 4 && !device->loading_models.valid())
    {
        if (game->options.weapon_sling)
            device->weapons.draw_sling(draw, start);
        // RenderD3D can issue several strips for one section. Only the first
        // emits the whole replacement. The others still consume the stock draw.
        const uint32_t sp = c.r[4], caller = c.rd32(sp);
        const bool first_strip = caller == 0x1000907d ? c.r[6] == 0 :
                                 caller != 0x10008c52 || c.rd32(sp + 0x34) == c.rd32(sp + 0x38);
        if (device->weapons.draw(draw, vertex_count, c.host(start), original, first_strip) ||
            (!original && device->props.draw(draw, vertex_count, c.host(start), original)))
            return S_OK;
        if (original && game->options.custom_textures)
        {
            // An independent texture-folder override can share the object's
            // material with unrelated scenery. Restore it on this draw only.
            for (uint32_t stage = 0; stage < stage_count; ++stage)
                if (draw.textures[stage])
                    if (auto* texture = dynamic_cast<Texture*>(com_lookup(state_number(State_kind::texture, stage))))
                        draw.textures[stage] = texture->gpu;
        }
    }
    // DrawPageStrips relocks both source pages each frame. Only a byte
    // match permits reuse. The actor path may modify geometry in place.
    Gpu_geometry geometry;
    bool hit = false;
    if (c.rd32(c.r[4]) == 0x1000907d && primitive == 5 && !first && !wide && fvf == 0x152 && stride == 36 &&
        vertex_count <= 65536 && count <= 65536 && !impacts_section(start))
        geometry = gpu_strip({c.host(start), vertex_count * 36}, {c.host(indices), (count + 2) * 2}, hit);
    const bool cached = !geometry.vertices.empty();
    if (!cached)
        geometry = gpu_allocate(billboard ? 1 : vertex_count, index_count(primitive, count));
    if (!hit)
    {
        if ((primitive == 4 || primitive == 5) && !wide && first < 65536 && vertex_count <= 65536 - first && count >= 6)
        {
            if (!expand_indices(primitive == 5, geometry.indices, c.host(indices), first, vertex_count))
                fatal("A Direct3D index points outside its declared vertices");
        }
        else
            list_indices(primitive, count, geometry.indices, corner);
        read_vertices(c, fvf, start, stride, geometry.vertices);
    }
    // 0x42159d asks RenderD3D to fill the progress bar independently of its
    // painted outline. Its untextured quad is already in clip coordinates.
    if (c.rd32(c.r[4]) == 0x100061ab && vertex_count == 4 && !draw.textures[0] && geometry.vertices.front().diffuse == 0xff7f0000)
        draw.vertex.projection[0] *= picture_fraction(draw);
    if (animations_collecting() && c.rd32(c.r[4]) == 0x1000907d && primitive == 5 && fvf == 0x152 &&
        stride == 36 && draw.pipeline.depth_write && draw.pipeline.depth_test && !draw.pipeline.blend && !impacts_section(start))
        animations_surface(geometry, cached, draw.vertex.world_view);
    if (original && game->options.weapon_sling && !draw.pipeline.blend && draw.textures[0])
        if (auto* texture = dynamic_cast<Texture*>(com_lookup(state_number(State_kind::texture, 0))))
            device->weapons.remember_stock(geometry, c.host(start), texture->gpu, texture->lifetime);
    if ((game->options.persistent_hit_decals || game->options.dismemberment) && fvf == 0x152 && stride == 36)
        impacts_draw(start, draw, geometry);
    std::span<const uint8_t> packed;
    if (billboard)
        packed = {c.host(start), vertex_count * 36};
    gpu_submit(draw, geometry, fvf == 0x152 && stride == 36 ? start : 0, packed, cached);
    if (game->options.dismemberment && fvf == 0x152 && stride == 36)
        impacts_pieces(draw);
    return S_OK;
}

Buffer* bound_buffer(State_kind kind)
{
    const uint32_t guest = state_number(kind);
    if (!guest)
        fatal("Direct3D draws from a buffer that is not set");
    return dynamic_cast<Buffer*>(com_lookup(guest));
}

uint32_t device_draw_primitive(Cpu& c)
{
    const uint32_t stride = state_value(State_kind::stream)[1];
    return ret_stdcall(c, draw_plain(c, arg(c, 1), arg(c, 3), bound_buffer(State_kind::stream)->memory + arg(c, 2) * stride, stride), 4);
}

uint32_t device_draw_indexed_primitive(Cpu& c)
{
    const uint32_t stride = state_value(State_kind::stream)[1], base = state_value(State_kind::indices)[1];
    const Buffer* indices = bound_buffer(State_kind::indices);
    const bool wide = indices->format == index32;
    return ret_stdcall(c, draw_indexed(c, arg(c, 1), arg(c, 2), arg(c, 3), arg(c, 5), indices->memory + arg(c, 4) * (wide ? 4 : 2), wide, bound_buffer(State_kind::stream)->memory + base * stride, stride), 6);
}

uint32_t device_draw_primitive_up(Cpu& c)
{
    const uint32_t result = draw_plain(c, arg(c, 1), arg(c, 2), arg(c, 3), arg(c, 4));
    state_apply(key_of(State_kind::stream), {0, 0});
    return ret_stdcall(c, result, 5);
}

uint32_t device_draw_indexed_primitive_up(Cpu& c)
{
    const uint32_t result = draw_indexed(c, arg(c, 1), arg(c, 2), arg(c, 3), arg(c, 4), arg(c, 5), arg(c, 6) == index32, arg(c, 7), arg(c, 8));
    state_apply(key_of(State_kind::stream), {0, 0});
    state_apply(key_of(State_kind::indices), {0, 0});
    return ret_stdcall(c, result, 9);
}

uint32_t device_clear(Cpu& c)
{
    const uint32_t count = arg(c, 1), rects = arg(c, 2), flags = arg(c, 3), colour = arg(c, 4), stencil = arg(c, 6);
    const float z = as_float(arg(c, 5));
    const State_value& viewport = state_value(State_kind::viewport);
    const Image& image = device->target->image();
    Gpu_texture* depth = device->depth ? device->depth->target() : nullptr;
    if (!count && !viewport[0] && !viewport[1] && viewport[2] >= image.width && viewport[3] >= image.height)
    {
        gpu_clear(device->target->target(), depth, flags, colour, z, stencil);
        return ret_stdcall(c, S_OK, 7);
    }
    // Part of the target: draw rectangles that replace colour, depth and stencil.
    Gpu_draw draw;
    std::memset(&draw.vertex, 0, sizeof(draw.vertex));
    std::memset(&draw.fragment, 0, sizeof(draw.fragment));
    draw.target = device->target->target();
    draw.depth = depth;
    draw.vertex.viewport[2] = (float)image.width;
    draw.vertex.viewport[3] = (float)image.height;
    draw.viewport[2] = (float)(image.width * device->target->scale[0]);
    draw.viewport[3] = (float)(image.height * device->target->scale[1]);
    draw.viewport[5] = 1;
    draw.pipeline.cull = 1;
    draw.pipeline.colour_write = flags & 1 ? 0xf : 0;
    draw.pipeline.has_depth = depth ? 1 : 0;
    draw.pipeline.depth_test = draw.pipeline.depth_write = depth && (flags & 2) ? 1 : 0;
    draw.pipeline.depth_function = 8;
    if (depth && (flags & 4))
    {
        draw.pipeline.stencil = 1;
        draw.pipeline.stencil_pass = 3;
        draw.stencil_reference = stencil;
    }
    draw.vertex.mode[0] = 1;
    std::vector<Gpu_vertex> vertices;
    std::vector<uint32_t> indices;
    const float left_limit = (float)viewport[0], top_limit = (float)viewport[1], right_limit = left_limit + viewport[2], bottom_limit = top_limit + viewport[3];
    for (uint32_t i = 0; i < std::max(count, 1u); ++i)
    {
        float edges[4] = {left_limit, top_limit, right_limit, bottom_limit};
        if (count)
        {
            edges[0] = std::max(edges[0], (float)(int32_t)c.rd32(rects + i * 16));
            edges[1] = std::max(edges[1], (float)(int32_t)c.rd32(rects + i * 16 + 4));
            edges[2] = std::min(edges[2], (float)(int32_t)c.rd32(rects + i * 16 + 8));
            edges[3] = std::min(edges[3], (float)(int32_t)c.rd32(rects + i * 16 + 12));
        }
        const uint32_t base = (uint32_t)vertices.size();
        for (int corner = 0; corner < 4; ++corner)
        {
            Gpu_vertex vertex;
            // Undo the half pixel the vertex stage adds, so the edges stay on pixel borders.
            vertex.position[0] = edges[corner & 1 ? 2 : 0] - 0.5f;
            vertex.position[1] = edges[corner & 2 ? 3 : 1] - 0.5f;
            vertex.position[2] = z;
            vertex.diffuse = colour;
            vertices.push_back(vertex);
        }
        indices.insert(indices.end(), {base, base + 1, base + 2, base + 2, base + 1, base + 3});
    }
    gpu_draw(draw, vertices, indices);
    return ret_stdcall(c, S_OK, 7);
}

uint32_t Direct3DCreate8(Cpu& c)
{
    log_line("Direct3DCreate8(%u)", arg(c, 0));
    return ret_stdcall(c, com_wrap(new Direct3d, vtable_d3d), 1);
}
}

// Many walls are wallpaper, panelled trim or atlases. Only vary known
// continuous finishes. Horizontal offsets preserve masonry courses.
static Tile_mode tile_mode(std::string key)
{
    for (char& c : key)
        c = (char)std::tolower((unsigned char)c);
    for (const char* kind : {"_ground_", "_grass_", "_rock_", "_cliff_", "_sand_", "_terrain_", "_road_", "_dirt_", "_plaster_", "_stucco_"})
        if (key.find(kind) != std::string::npos)
            return Tile_mode::natural;
    if (key == "h2_c1m_roof_01a")
        return Tile_mode::roof;
    if (key == "h2_c1m_wall_09a")
        return Tile_mode::blocks;
    if (key == "h2_c1m_wall_01a" || key == "h2_c1m_wall_03a" || key == "h2_c1m_wall_07a" || key == "h2_c1m_wall_11a" ||
        key == "h2_c1m_wood_04b" || key == "h2_c1m_wood_11a" ||
        key == "h2_c1m_stoneornament_08a" || key == "h2_c1m_stoneornament_09a" ||
        key == "h2_c1-1_floor_03a" || key == "h2_c1-1_floor_01a")
        return Tile_mode::courses;
    if (key == "h2_c1m_wall_02a" || key == "h2_c1m_wall_04a" ||
        key == "h2_c1m_wall_08a" || key == "h2_c1m_wall_10a" || key == "h2_c0-1_wall_02" ||
        key.find("_stone_") != std::string::npos)
        return Tile_mode::natural;
    return Tile_mode::authored;
}

void d3d8_name_texture(Cpu& c, uint32_t guest, const std::string& name)
{
    Texture* texture = guest ? dynamic_cast<Texture*>(com_lookup(guest)) : nullptr;
    if (!texture)
        return;
    if (!named_count++)
    {
        preload_start = SDL_GetTicks();
        standby_budget = game->options.custom_textures ? 0 : gpu_standby_budget();
        material_budget = game->options.custom_textures ? gpu_texture_budget() : UINT64_MAX;
    }
    upload_original(c, texture);
    // RenderD3D 0x10011550 names each tile. Only tile zero owns the new artwork.
    if (name.starts_with("MissionBriefing_Background#"))
        texture->picture = Screen_art::briefing;
    else if (name.find("_LoadPicture#") != std::string::npos)
        texture->picture = Screen_art::loading;
    else if (name.starts_with("MainMenu_Background_640x480#"))
        texture->picture = Screen_art::portrait;
    else if (name.starts_with("MainScreen_Logo_01#"))
        texture->picture = Screen_art::logo;
    if (name.ends_with("#0") && texture->picture != Screen_art::none)
    {
        if (texture->picture == Screen_art::portrait || texture->picture == Screen_art::logo)
            texture->artwork = texture_artwork(texture->picture == Screen_art::logo ? "MENU_LOGO" : "MENU_PORTRAIT", true);
        else if (game->options.draw_width * 3 > game->options.draw_height * 4)
            texture->artwork = texture_artwork(name.substr(0, name.size() - 2), false);
    }
    if (name == "Fonts\\COPRGTB.TTF-12#13")
        texture->menu_anchor = -1;
    else if (name == "H2_FX_Screen_01a" || name == "H2_FX_Screen_02a")
        texture->menu_anchor = 1;
    texture->painted_shadow = texture_is_shadow(name);
    if (texture->painted_shadow)
        gpu_texture_painted_shadow(texture->gpu);
    const Image& image = texture->levels.front();
    texture->tessellation = texture_tessellation(name);
    texture->tiling = tile_mode(name);
    texture->stock_cypress = name == "H2_C1M_Plant_11a" || name == "H2_C1M_Plant_14a" || name == "H2_C1M_LOD_05a";
    texture->grass = image.memory && texture_grass_candidate(name) && texture_is_grass(image.format, image.width, image.height, upload_data(c, image));
    if (game->options.save_textures && image.memory)
        texture_save(name, image.format, image.width, image.height, upload_data(c, image));
    if (texture->picture == Screen_art::portrait || texture->picture == Screen_art::logo)
        return;
    if (name == "H2_MousePointer_02_Backlight#0" || name == "H2_MousePointer_02_Border#0")
    {
        texture->pointer = true;
        queue_replacement(texture, name, texture_ui(menu_pointer(name.ends_with("Border#0")), pointer_side));
        texture->hd_ui = true;
        return;
    }
    if (game->options.hd_fonts && name.starts_with("Fonts\\") && image.memory && image.width == 128 && image.height == 128)
    {
        auto pixels = font_page(name, upload_data(c, image));
        if (!pixels.empty())
        {
            queue_replacement(texture, name, texture_ui(std::move(pixels), font_side));
            texture->hd_ui = true;
            return;
        }
    }
    if (game->options.custom_textures)
        queue_replacement(texture, name);
    else
    {
        if (standby_budget)
            queue_replacement(texture, name);
        texture->pending_name = name;
        disabled_textures.insert(texture);
    }
}

void d3d8_enter_scene(Cpu& c, const std::string& file)
{
    std::string name = file;
    for (char& letter : name)
        letter = letter == '/' ? '\\' : (char)std::tolower((unsigned char)letter);
    // Loading a slot reads its .1 and .2 files, drops the scene, reopens
    // the archive and then reads .3. Keep only complete GPU replacements
    // alive across that gap. An ordinary save or cancelled load expires
    // within eight presents, even if no archive follows.
    if (device && name.rfind("save\\", 0) == 0)
    {
        if (name.ends_with(".1") || name.ends_with(".2"))
        {
            if (device->reloading.empty() && game->options.custom_textures && gpu_compression_available())
                for (const auto& pair : materials)
                    if (auto m = pair.second.lock(); m && m->gpu && m->source_unchanged && !m->standby)
                        device->reloading.push_back(std::move(m));
            device->reload_frames = 8;
        }
        if (name.ends_with(".3"))
            device->reloading.clear();
    }
    if (name == "scenes\\inventorymenu.zip")
        gpu_inventory_menu();
    // The menus inside a level open files of their own and keep the level's size.
    if (name.rfind("scenes\\", 0) != 0 || name.size() < 4 || name.compare(name.size() - 4, 4, ".zip") != 0 || name.find("levelmenu") != std::string::npos || name.find("inventorymenu") != std::string::npos || name.find("alwaysgfx") != std::string::npos || name.find("errormessages") != std::string::npos)
        return;
    static std::string level;
    if (device && !device->reloading.empty())
    {
        if (name != level || !game->options.custom_textures || !gpu_compression_available())
            device->reloading.clear();
        else
        {
            auto& held = device->reloading;
            held.erase(std::remove_if(held.begin(), held.end(), [](const auto& m) { return !m->source_unchanged(); }), held.end());
        }
    }
    // This also covers direct scene loads, saves and briefing turntables.
    // Join before measuring free memory for the level's texture budget.
    if (device && device->loading_models.valid() && name != "scenes\\mainmenu.zip")
    {
        const auto begin = SDL_GetTicks();
        if (game->options.modern_inventory)
            wheel_prepare(game->options.draw_width, game->options.draw_height);
        gpu_finish_uploads();
        gpu_finish_world(device->back_buffer->gpu);
        device->loading_models.get();
        log_line("World resources ready after %llu ms at first scene", (unsigned long long)(SDL_GetTicks() - begin));
    }
    animations_reset();
    gpu_reset_strips();
    occluders_reset();
    if (name != level)
        gpu_enter_level(name.c_str());
    level = name;
    impacts_reset();
    cheats_scene(name);
    gear_scene(name);
    disguises_scene(name);
    if (game->options.dismemberment)
        injury_scene(name);
    Options& options = game->options;
    const int height = name == "scenes\\mainmenu.zip" ? 480 : 600;
    const uint32_t application = c.rd32(0x6a6c5c);
    if (height == options.height || !application || !renderer)
        return;
    const int width = (int)std::lround((double)height * options.draw_width / options.draw_height / 2) * 2;
    for (Surface* surface : {device ? device->back_buffer : nullptr, device ? device->depth_buffer : nullptr})
    {
        if (!surface)
            continue;
        surface->own.width = (uint32_t)width;
        surface->own.height = (uint32_t)height;
        surface->scale[0] = (double)options.draw_width / width;
        surface->scale[1] = (double)options.draw_height / height;
    }
    options.width = width;
    options.height = height;
    // The size and its middle, as the game sets them itself (0x00416067-0x00416092).
    c.wr32(application + 0x64, (uint32_t)width);
    c.wr32(application + 0x68, (uint32_t)height);
    c.wr32(application + 0x7e4, as_bits(width * .5f / options.mouse_speed));
    c.wr32(application + 0x7e8, as_bits(height * .5f / options.mouse_speed));
    // The renderer's copies: what it draws with (0x100128c0) and what a device reset would ask for.
    for (const uint32_t at : {0x85u, 0x136au})
    {
        c.wr32(renderer + at, (uint32_t)width);
        c.wr32(renderer + at + 4, (uint32_t)height);
    }
    log_line("The game's screen is %dx%d from here", width, height);
}

void d3d8_register()
{
    vtable_d3d = com_vtable("IDirect3D8",
                            {"QueryInterface", "AddRef", "Release", "RegisterSoftwareDevice", "GetAdapterCount", "GetAdapterIdentifier", "GetAdapterModeCount", "EnumAdapterModes",
                             "GetAdapterDisplayMode", "CheckDeviceType", "CheckDeviceFormat", "CheckDeviceMultiSampleType", "CheckDepthStencilMatch", "GetDeviceCaps", "GetAdapterMonitor",
                             "CreateDevice"},
                            {{"AddRef", com_add_ref}, {"Release", com_release}, {"GetAdapterCount", d3d_get_adapter_count}, {"GetAdapterIdentifier", d3d_get_adapter_identifier},
                             {"GetAdapterModeCount", d3d_get_adapter_mode_count}, {"EnumAdapterModes", d3d_enum_adapter_modes}, {"GetAdapterDisplayMode", d3d_get_adapter_display_mode},
                             {"CheckDeviceType", d3d_check_device_type}, {"CheckDeviceFormat", d3d_check_device_format}, {"CheckDeviceMultiSampleType", d3d_check_multisample},
                             {"CheckDepthStencilMatch", d3d_check_depth_match}, {"GetDeviceCaps", d3d_get_device_caps}, {"CreateDevice", d3d_create_device}});
    vtable_device = com_vtable("IDirect3DDevice8",
                               {"QueryInterface", "AddRef", "Release", "TestCooperativeLevel", "GetAvailableTextureMem", "ResourceManagerDiscardBytes", "GetDirect3D", "GetDeviceCaps",
                                "GetDisplayMode", "GetCreationParameters", "SetCursorProperties", "SetCursorPosition", "ShowCursor", "CreateAdditionalSwapChain", "Reset", "Present",
                                "GetBackBuffer", "GetRasterStatus", "SetGammaRamp", "GetGammaRamp", "CreateTexture", "CreateVolumeTexture", "CreateCubeTexture", "CreateVertexBuffer",
                                "CreateIndexBuffer", "CreateRenderTarget", "CreateDepthStencilSurface", "CreateImageSurface", "CopyRects", "UpdateTexture", "GetFrontBuffer", "SetRenderTarget",
                                "GetRenderTarget", "GetDepthStencilSurface", "BeginScene", "EndScene", "Clear", "SetTransform", "GetTransform", "MultiplyTransform", "SetViewport",
                                "GetViewport", "SetMaterial", "GetMaterial", "SetLight", "GetLight", "LightEnable", "GetLightEnable", "SetClipPlane", "GetClipPlane", "SetRenderState",
                                "GetRenderState", "BeginStateBlock", "EndStateBlock", "ApplyStateBlock", "CaptureStateBlock", "DeleteStateBlock", "CreateStateBlock", "SetClipStatus",
                                "GetClipStatus", "GetTexture", "SetTexture", "GetTextureStageState", "SetTextureStageState", "ValidateDevice", "GetInfo", "SetPaletteEntries",
                                "GetPaletteEntries", "SetCurrentTexturePalette", "GetCurrentTexturePalette", "DrawPrimitive", "DrawIndexedPrimitive", "DrawPrimitiveUP",
                                "DrawIndexedPrimitiveUP", "ProcessVertices", "CreateVertexShader", "SetVertexShader", "GetVertexShader", "DeleteVertexShader", "SetVertexShaderConstant",
                                "GetVertexShaderConstant", "GetVertexShaderDeclaration", "GetVertexShaderFunction", "SetStreamSource", "GetStreamSource", "SetIndices", "GetIndices",
                                "CreatePixelShader", "SetPixelShader", "GetPixelShader", "DeletePixelShader", "SetPixelShaderConstant", "GetPixelShaderConstant", "GetPixelShaderFunction",
                                "DrawRectPatch", "DrawTriPatch", "DeletePatch"},
                               {{"AddRef", com_add_ref}, {"Release", com_release}, {"TestCooperativeLevel", device_ok_1}, {"GetAvailableTextureMem", device_get_available_texture_mem},
                                {"ResourceManagerDiscardBytes", device_discard_bytes}, {"GetDirect3D", device_get_direct3d}, {"GetDeviceCaps", device_get_device_caps},
                                {"GetDisplayMode", device_get_display_mode}, {"GetCreationParameters", device_get_creation_parameters}, {"ShowCursor", device_show_cursor},
                                {"Reset", device_reset}, {"Present", device_present}, {"GetBackBuffer", device_get_back_buffer}, {"SetGammaRamp", device_set_gamma_ramp},
                                {"CreateTexture", device_create_texture}, {"CreateVertexBuffer", device_create_vertex_buffer}, {"CreateIndexBuffer", device_create_index_buffer},
                                {"CreateRenderTarget", device_create_render_target}, {"CreateDepthStencilSurface", device_create_depth_surface}, {"CreateImageSurface", device_create_image_surface},
                                {"CopyRects", device_copy_rects}, {"UpdateTexture", device_update_texture}, {"SetRenderTarget", device_set_render_target}, {"GetRenderTarget", device_get_render_target},
                                {"GetDepthStencilSurface", device_get_depth_surface}, {"BeginScene", device_begin_scene}, {"EndScene", device_ok_1}, {"Clear", device_clear},
                                {"SetTransform", device_set_transform}, {"GetTransform", device_get_transform}, {"SetViewport", device_set_viewport}, {"GetViewport", device_get_viewport},
                                {"SetMaterial", device_set_material}, {"GetMaterial", device_get_material}, {"SetLight", device_set_light}, {"LightEnable", device_light_enable},
                                {"SetRenderState", device_set_render_state}, {"GetRenderState", device_get_render_state}, {"BeginStateBlock", device_begin_state_block},
                                {"EndStateBlock", device_end_state_block}, {"ApplyStateBlock", device_apply_state_block}, {"CaptureStateBlock", device_capture_state_block},
                                {"DeleteStateBlock", device_delete_state_block}, {"CreateStateBlock", device_create_state_block}, {"GetTexture", device_get_texture},
                                {"SetTexture", device_set_texture}, {"GetTextureStageState", device_get_stage_state}, {"SetTextureStageState", device_set_stage_state},
                                {"ValidateDevice", device_validate}, {"DrawPrimitive", device_draw_primitive}, {"DrawIndexedPrimitive", device_draw_indexed_primitive},
                                {"DrawPrimitiveUP", device_draw_primitive_up}, {"DrawIndexedPrimitiveUP", device_draw_indexed_primitive_up}, {"SetVertexShader", device_set_vertex_shader},
                                {"GetVertexShader", device_get_vertex_shader}, {"SetStreamSource", device_set_stream_source}, {"SetIndices", device_set_indices},
                                {"SetPixelShader", device_set_pixel_shader}});
    vtable_texture = com_vtable("IDirect3DTexture8",
                                {"QueryInterface", "AddRef", "Release", "GetDevice", "SetPrivateData", "GetPrivateData", "FreePrivateData", "SetPriority", "GetPriority", "PreLoad", "GetType",
                                 "SetLOD", "GetLOD", "GetLevelCount", "GetLevelDesc", "GetSurfaceLevel", "LockRect", "UnlockRect", "AddDirtyRect"},
                                {{"AddRef", com_add_ref}, {"Release", com_release}, {"SetPriority", resource_set_priority}, {"PreLoad", resource_pre_load}, {"GetType", texture_get_type},
                                 {"GetLevelCount", texture_get_level_count}, {"GetLevelDesc", texture_get_level_desc}, {"GetSurfaceLevel", texture_get_surface_level},
                                 {"LockRect", texture_lock_rect}, {"UnlockRect", texture_unlock_rect}});
    vtable_surface = com_vtable("IDirect3DSurface8",
                                {"QueryInterface", "AddRef", "Release", "GetDevice", "SetPrivateData", "GetPrivateData", "FreePrivateData", "GetContainer", "GetDesc", "LockRect", "UnlockRect"},
                                {{"AddRef", com_add_ref}, {"Release", com_release}, {"GetDesc", surface_get_desc}, {"LockRect", surface_lock_rect}, {"UnlockRect", surface_unlock_rect}});
    for (uint32_t* vtable : {&vtable_vertex_buffer, &vtable_index_buffer})
    {
        *vtable = com_vtable(vtable == &vtable_vertex_buffer ? "IDirect3DVertexBuffer8" : "IDirect3DIndexBuffer8",
                             {"QueryInterface", "AddRef", "Release", "GetDevice", "SetPrivateData", "GetPrivateData", "FreePrivateData", "SetPriority", "GetPriority", "PreLoad", "GetType", "Lock",
                              "Unlock", "GetDesc"},
                             {{"AddRef", com_add_ref}, {"Release", com_release}, {"SetPriority", resource_set_priority}, {"PreLoad", resource_pre_load}, {"Lock", buffer_lock},
                              {"Unlock", buffer_unlock}, {"GetDesc", vtable == &vtable_vertex_buffer ? vertex_buffer_get_desc : index_buffer_get_desc}});
    }
    static const Import_entry entries[] =
    {
        {"d3d8.dll", "Direct3DCreate8", Direct3DCreate8},
    };
    import_register(entries, std::size(entries));
}

// RenderD3D.dll 0x1000b1b0..0x1000b345. Skin four influences into the locked
// FVF 0x152 buffer. The fourth weight is implicit and a zero ends the list.
// Match the x87 addition order and the spills of Z and normal to single precision.
template<typename Real>
static void skin_vertices(Cpu& c, uint32_t src, uint32_t dst, uint32_t palette, uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i, src += 52, dst += 36)
    {
        Real x = 0, y = 0;
        float z = 0, normal[3] = {};
        const Real a = c.rdf32(src + 12), b = c.rdf32(src + 16), d = c.rdf32(src + 20);
        const Real weights[] = {a, b, d, Real(1) - ((a + d) + b)};
        for (uint32_t joint = 0; joint < 4 && weights[joint] != 0; ++joint)
        {
            const Real weight = weights[joint];
            const uint32_t matrix = palette + c.rd8(src + 24 + joint) * 16;
            auto dot = [&](uint32_t row, uint32_t vector) -> Real
            {
                const Real vx = c.rdf32(vector), vy = c.rdf32(vector + 4), vz = c.rdf32(vector + 8);
                const Real u = vx * c.rdf32(matrix + row);
                const Real v = vy * c.rdf32(matrix + row + 4);
                const Real w = vz * c.rdf32(matrix + row + 8);
                return row == 32 ? v + (w + u) : u + (v + w);
            };
            x = (dot(0, src) + c.rdf32(matrix + 12)) * weight + x;
            y = (dot(16, src) + c.rdf32(matrix + 28)) * weight + y;
            z = (float)((dot(32, src) + c.rdf32(matrix + 44)) * weight + z);
            for (uint32_t axis = 0; axis < 3; ++axis)
                normal[axis] = (float)(dot(axis * 16, src + 28) * weight + normal[axis]);
        }
        c.wrf32(dst, (float)x);
        c.wrf32(dst + 4, (float)y);
        c.wrf32(dst + 8, z);
        std::memcpy(c.host(dst + 12), normal, sizeof(normal));
        c.wr32(dst + 24, (c.rd32(src + 40) >> 1) & 0x7f7f7f7f);
        c.wr32(dst + 28, c.rd32(src + 44));
        c.wr32(dst + 32, c.rd32(src + 48));
    }
}

// RenderD3D builds the per-material linked lists at 0x1001bd45 and
// 0x1001be6c. Its 2048 links at pool+0xc064 spill into the draw-page
// pointers at pool+0x16064 when looking across the snow in C3-2a.
// Both builders read only the count and link storage through +0x9d.
// Redirect those two fields during the translated block, keeping the
// original buckets, sort order, material calls and per-pass count reset.
uint32_t page_1001b000(Cpu& c, uint32_t pc);

uint32_t render_sort_links(Cpu& c, uint32_t pc)
{
    // Both lists drop parts such as the MP5 magazine at a distance.
    // Keep every part of a replacement. It selects its own LOD on screen.
    const auto remastered = [&](uint32_t object)
    {
        return game->options.remastered_weapons && !device->loading_models.valid() && c.rd8(c.r[0] + 0x20) &&
               device->weapons.replaces_group(c, c.rd32(object + 0x40));
    };
    uint32_t render_object;
    switch (pc)
    {
        case 0x1001bc70:
        case 0x1001bdb0:
            render_object = c.r[1];
            break;
        case 0x1001bce3: // ordinary list, after material lookup
            render_object = c.r[3];
            if (remastered(c.r[6]))
            {
                c.r[1] &= 0xffffff00u; // use LOD 0 in CL, leaving the object's LOD intact
                pc = 0x1001bce6;
            }
            break;
        case 0x1001be17: // indexed list, after material lookup
            render_object = c.r[6];
            if (remastered(c.r[3]))
            {
                c.r[1] = c.rd32(c.r[0] + 0x38);
                c.r[2] = 0; // index of the full-detail section list
                pc = 0x1001be1e;
            }
            break;
        default:
            return page_1001b000(c, pc);
    }

    const uint32_t pool = c.rd32(render_object + 0x9d);
    const uint32_t links = device->sort_links;
    c.wr32(links + 0xc060, c.rd32(pool + 0xc060));
    c.wr32(render_object + 0x9d, links);
    const uint32_t next = page_1001b000(c, pc);
    c.wr32(render_object + 0x9d, pool);
    c.wr32(pool + 0xc060, c.rd32(links + 0xc060));
    return next;
}

uint32_t page_1000b000(Cpu& c, uint32_t pc);

uint32_t render_page_b(Cpu& c, uint32_t pc)
{
    // Return from IDirect3DVertexBuffer8::Lock. Keep the translated failure path.
    if (pc != 0x1000b165 || c.r[0])
        return page_1000b000(c, pc);
    const uint32_t sp = c.r[4], buffer = c.r[6], src = c.r[7];
    const uint32_t count = c.rd32(sp + 0x18), dst = c.rd32(sp + 0x14);
    if (game->options.persistent_hit_decals || game->options.dismemberment)
        impacts_skin(c, dst, count, src);
    if (game->options.weapon_sling)
        sling_skin(c, dst);
    if (count < 2 || c.rdf32(src + (count - 1) * 52 + 12) == 0)
        return page_1000b000(c, pc);
    const uint32_t base = c.rd32(buffer + 8);
    c.wr8(buffer + 0x10, 1);
    c.wr32(sp + 0x24, base);
    c.wr32(buffer + 8, base + count);

    // Execute the last vertex in the translation to leave its complete register,
    // flag, x87 and scratch state intact for Unlock and subsequent indexed draws.
    const uint32_t n = count - 1;
    if ((c.fcw & 0x300) == 0)
        skin_vertices<float>(c, src, dst, sp + 0x7c, n);
    else
        skin_vertices<double>(c, src, dst, sp + 0x7c, n);
    c.r[1] = src + n * 52 + 16;
    c.r[2] = dst + n * 36 + 8;
    c.wr32(sp + 0x10, n * 13);
    c.wr32(sp + 0x1c, 0xfffffff0u - src);
    c.wr32(sp + 0x20, 1);
    return page_1000b000(c, 0x1000b1b0);
}

static __forceinline void store_points(Cpu& c, __m128* point, int outside, uint32_t src,
                                       uint32_t& dst, uint32_t& filled, uint32_t mask, unsigned n)
{
    _MM_TRANSPOSE4_PS(point[0], point[1], point[2], point[3]);
    if (n == 4 && !outside &&
        !((c.rd32(src + 24) | c.rd32(src + 56) | c.rd32(src + 88) | c.rd32(src + 120)) & ~mask))
    {
        // Four accepted points occupy one contiguous group with no holes.
        for (unsigned j = 0; j < 4; ++j)
        {
            std::memcpy(c.host(dst + j * 24), &point[j], 16);
            std::memcpy(c.host(dst + j * 24 + 16), c.host(src + j * 32 + 16), 8);
        }
        dst += 96;
        filled += 4;
        c.cf = 1;
        return;
    }
    for (unsigned j = 0; j < n; ++j, src += 32)
    {
        if (c.rd32(src + 24) & ~mask)
            continue;
        // Clipped points overwrite XYZ but do not advance the stream.
        if (outside & (1 << j))
        {
            std::memcpy(c.host(dst), &point[j], 12);
            continue;
        }
        std::memcpy(c.host(dst), &point[j], 16);
        std::memcpy(c.host(dst + 16), c.host(src + 16), 8);
        dst += 24;
        ++filled;
        c.cf = 1;
    }
}

// RenderD3D.dll 0x1001a620..0x1001a9b6 expands points from four pairs of
// corners, clips them against the view planes and fills a 2048-point stream.
// Every multiply, add and subtraction of XYZ triples goes through a float
// store. The plane dot product alone keeps the active x87 precision.
template<class Real>
static void expand_points(Cpu& c, uint32_t count)
{
    const uint32_t sp = c.r[4], box = c.r[6], mask = c.rd32(sp + 0x110);
    const uint32_t planes = c.rd32(sp + 0xfc), first = c.rd32(sp + 0x100);
    const float threshold = c.rdf32(0x100422c8);
    uint32_t filled = c.rd32(sp + 0x68), dst = c.r[7], src = c.r[5];
    // Work across points. Four neighbouring records have the same volume
    // corners, visibility mask and clip planes.

    for (uint32_t i = 0; i < count; i += 4)
    {
        const uint32_t n = std::min(4u, count - i);
        __m128 x, y, z, size;
        std::memcpy(&x, c.host(src), 16);
        std::memcpy(&y, c.host(src + (n >= 2 ? 32 : 0)), 16);
        std::memcpy(&z, c.host(src + (n >= 3 ? 64 : 0)), 16);
        std::memcpy(&size, c.host(src + (n >= 4 ? 96 : 0)), 16);
        _MM_TRANSPOSE4_PS(x, y, z, size);
        auto interpolate = [&](uint32_t p)
        {
            auto line = [&](uint32_t offset)
            {
                return _mm_add_ps(_mm_mul_ps(x, _mm_set1_ps(c.rdf32(p + offset + 48))), _mm_set1_ps(c.rdf32(p + offset)));
            };
            const __m128 a = line(0), b = line(12), d = line(24), e = line(36);
            const __m128 low = _mm_add_ps(a, _mm_mul_ps(z, _mm_sub_ps(b, a)));
            const __m128 high = _mm_add_ps(d, _mm_mul_ps(z, _mm_sub_ps(e, d)));
            return _mm_add_ps(_mm_mul_ps(y, _mm_sub_ps(high, low)), low);
        };
        __m128 point[4] = {interpolate(box + 16), interpolate(box + 20), interpolate(box + 24), size};
        int outside = 0;
        for (uint32_t k = 0; k < planes; ++k)
        {
            const uint32_t p = first + 16 * k;
            if constexpr (sizeof(Real) == 8)
            {
                const __m128d nx = _mm_set1_pd(c.rdf32(p)), ny = _mm_set1_pd(c.rdf32(p + 4));
                const __m128d nz = _mm_set1_pd(c.rdf32(p + 8)), w = _mm_set1_pd(c.rdf32(p + 12));
                auto reject = [&](__m128 a, __m128 b, __m128 d)
                {
                    const __m128d xz = _mm_add_pd(_mm_mul_pd(_mm_cvtps_pd(a), nx), _mm_mul_pd(_mm_cvtps_pd(d), nz));
                    const __m128d dot = _mm_add_pd(_mm_add_pd(_mm_mul_pd(_mm_cvtps_pd(b), ny), xz), w);
                    return _mm_movemask_pd(_mm_cmpgt_pd(dot, _mm_set1_pd(threshold)));
                };
                outside |= reject(point[0], point[1], point[2]);
                outside |= reject(_mm_movehl_ps(point[0], point[0]), _mm_movehl_ps(point[1], point[1]),
                                  _mm_movehl_ps(point[2], point[2])) << 2;
            }
            else
            {
                const __m128 xz = _mm_add_ps(_mm_mul_ps(point[0], _mm_set1_ps(c.rdf32(p))),
                                            _mm_mul_ps(point[2], _mm_set1_ps(c.rdf32(p + 8))));
                const __m128 dot = _mm_add_ps(_mm_add_ps(_mm_mul_ps(point[1], _mm_set1_ps(c.rdf32(p + 4))), xz),
                                             _mm_set1_ps(c.rdf32(p + 12)));
                outside |= _mm_movemask_ps(_mm_cmpgt_ps(dot, _mm_set1_ps(threshold)));
            }
        }
        store_points(c, point, outside, src, dst, filled, mask, n);
        src += 32 * n;
    }

    c.r[5] = src;
    c.r[7] = dst;
    c.wr32(sp + 0xf8, c.rd32(sp + 0xf8) - count);
    c.wr32(sp + 0x68, filled);
    c.wr32(sp + 0x98, dst);
}

#ifdef __GNUC__
#pragma GCC push_options
#pragma GCC target("avx")
#endif
// Eight points at a time. The interpolation repeats every rounded step of the game, less the ones whose operands make them
// exact no-ops: most volumes are upright boxes. A plane is tested in single precision with a bound on its error, and in the
// game's double precision when a point is closer to it than that.
__declspec(noinline) static void expand_points_avx(Cpu& c, uint32_t count)
{
    const uint32_t sp = c.r[4], box = c.r[6], mask = c.rd32(sp + 0x110);
    const uint32_t planes = c.rd32(sp + 0xfc), first = c.rd32(sp + 0x100);
    const float threshold = c.rdf32(0x100422c8);
    if (planes > 8)
        return expand_points<double>(c, count);
    // Four edges of the volume: where each starts and how far it goes.
    float base[3][4], delta[3][4];
    bool level[3], same_low[3], same_high[3];
    float lo[3], hi[3];
    for (unsigned axis = 0; axis < 3; ++axis)
    {
        lo[axis] = hi[axis] = c.rdf32(box + 16 + axis * 4);
        for (unsigned corner = 0; corner < 4; ++corner)
        {
            const uint32_t p = box + 16 + corner * 12 + axis * 4;
            const float a = base[axis][corner] = c.rdf32(p), b = a + (delta[axis][corner] = c.rdf32(p + 48));
            lo[axis] = std::min(lo[axis], std::min(a, b));
            hi[axis] = std::max(hi[axis], std::max(a, b));
        }
        lo[axis] -= 1.0f;
        hi[axis] += 1.0f;
        auto same = [&](int i, int j) { return base[axis][i] == base[axis][j] && delta[axis][i] == delta[axis][j]; };
        same_low[axis] = same(0, 1);
        same_high[axis] = same(2, 3);
        level[axis] = same(0, 2) && same(1, 3);
    }
    // Leave out the planes that the whole volume is inside of. Points outside of the unit cube go back to every plane.
    struct Plane
    {
        double exact[4];
        __m256 n[4], outside, inside;
    } tested[8];
    uint32_t active = 0;
    bool gone = false;
    for (uint32_t k = 0; k < planes; ++k)
    {
        float p[4];
        std::memcpy(p, c.host(first + 16 * k), sizeof(p));
        double low = p[3], high = p[3], size = std::abs((double)p[3]) + std::abs((double)threshold);
        for (unsigned axis = 0; axis < 3; ++axis)
        {
            const double a = (double)p[axis] * lo[axis], b = (double)p[axis] * hi[axis];
            low += std::min(a, b);
            high += std::max(a, b);
            size += std::max(std::abs(a), std::abs(b));
        }
        if (high <= threshold)
            continue;
        // Five rounded steps in single precision, each within 2^-24 of the largest sum. Allow more than twice that.
        const float error = float(size * 1e-6);
        gone |= low > threshold;
        Plane& plane = tested[active++];
        for (int i = 0; i < 4; ++i)
        {
            plane.exact[i] = p[i];
            plane.n[i] = _mm256_set1_ps(p[i]);
        }
        plane.outside = _mm256_set1_ps(threshold + error);
        plane.inside = _mm256_set1_ps(threshold - error);
    }
    __m256 wide_base[3][4], wide_delta[3][4];
    for (int axis = 0; axis < 3; ++axis)
    {
        for (int i = 0; i < 4; ++i)
        {
            wide_base[axis][i] = _mm256_set1_ps(base[axis][i]);
            wide_delta[axis][i] = _mm256_set1_ps(delta[axis][i]);
        }
    }
    const __m256 one = _mm256_set1_ps(1), zero = _mm256_setzero_ps();
    const __m128i hidden = _mm_set1_epi32(~mask);
    const __m256d exact_threshold = _mm256_set1_pd(threshold);
    const uint32_t filled = c.rd32(sp + 0x68), dst = c.r[7], src = c.r[5], wide = count & ~7u;
    const uint8_t* from = c.host(src);
    uint8_t* const begin = c.host(dst);
    uint8_t* to = begin;
    for (uint32_t i = 0; i < wide; i += 8, from += 256)
    {
        // Each 128-bit lane holds a group of four consecutive records.
        auto pair = [&](uint32_t offset)
        {
            return _mm256_insertf128_ps(_mm256_castps128_ps256(_mm_loadu_ps((const float*)(from + offset))), _mm_loadu_ps((const float*)(from + offset + 128)), 1);
        };
        const __m256 p0 = pair(0), p1 = pair(32), p2 = pair(64), p3 = pair(96);
        const __m256 xy0 = _mm256_unpacklo_ps(p0, p1), xy1 = _mm256_unpacklo_ps(p2, p3);
        const __m256 zs0 = _mm256_unpackhi_ps(p0, p1), zs1 = _mm256_unpackhi_ps(p2, p3);
        const __m256 x = _mm256_shuffle_ps(xy0, xy1, 0x44), y = _mm256_shuffle_ps(xy0, xy1, 0xee);
        const __m256 z = _mm256_shuffle_ps(zs0, zs1, 0x44), size = _mm256_shuffle_ps(zs0, zs1, 0xee);
        const __m256 lowest = _mm256_min_ps(_mm256_min_ps(x, y), z), highest = _mm256_max_ps(_mm256_max_ps(x, y), z);
        const bool unit = _mm256_movemask_ps(_mm256_and_ps(_mm256_cmp_ps(lowest, zero, _CMP_GE_OQ), _mm256_cmp_ps(highest, one, _CMP_LE_OQ))) == 255;
        if (unit && gone)
            continue;
        auto interpolate = [&](int axis)
        {
            auto line = [&](int corner)
            {
                return _mm256_add_ps(_mm256_mul_ps(x, wide_delta[axis][corner]), wide_base[axis][corner]);
            };
            const __m256 a = line(0);
            const __m256 low = same_low[axis] ? a : _mm256_add_ps(a, _mm256_mul_ps(z, _mm256_sub_ps(line(1), a)));
            if (level[axis])
                return low;
            const __m256 d = line(2);
            const __m256 high = same_high[axis] ? d : _mm256_add_ps(d, _mm256_mul_ps(z, _mm256_sub_ps(line(3), d)));
            return _mm256_add_ps(_mm256_mul_ps(y, _mm256_sub_ps(high, low)), low);
        };
        const __m256 px = interpolate(0), py = interpolate(1), pz = interpolate(2);
        int outside = 0;
        bool exact = !unit;
        for (uint32_t k = 0; k < active && !exact; ++k)
        {
            const Plane& p = tested[k];
            const __m256 dot = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(py, p.n[1]), _mm256_add_ps(_mm256_mul_ps(px, p.n[0]), _mm256_mul_ps(pz, p.n[2]))), p.n[3]);
            const int out = _mm256_movemask_ps(_mm256_cmp_ps(dot, p.outside, _CMP_GT_OQ));
            exact = (out | _mm256_movemask_ps(_mm256_cmp_ps(dot, p.inside, _CMP_LT_OQ))) != 255;
            outside |= out;
        }
        if (exact)
        {
            outside = 0;
            for (uint32_t k = 0; k < planes; ++k)
            {
                float p[4];
                std::memcpy(p, c.host(first + 16 * k), sizeof(p));
                auto reject = [&](__m128 a, __m128 b, __m128 d)
                {
                    const __m256d xz = _mm256_add_pd(_mm256_mul_pd(_mm256_cvtps_pd(a), _mm256_set1_pd(p[0])), _mm256_mul_pd(_mm256_cvtps_pd(d), _mm256_set1_pd(p[2])));
                    const __m256d dot = _mm256_add_pd(_mm256_add_pd(_mm256_mul_pd(_mm256_cvtps_pd(b), _mm256_set1_pd(p[1])), xz), _mm256_set1_pd(p[3]));
                    return _mm256_movemask_pd(_mm256_cmp_pd(dot, exact_threshold, _CMP_GT_OQ));
                };
                outside |= reject(_mm256_castps256_ps128(px), _mm256_castps256_ps128(py), _mm256_castps256_ps128(pz));
                outside |= reject(_mm256_extractf128_ps(px, 1), _mm256_extractf128_ps(py, 1), _mm256_extractf128_ps(pz, 1)) << 4;
            }
        }
        // Write every point where the next one belongs, and move on only past those that stay.
        const __m256 a = _mm256_unpacklo_ps(px, py), b = _mm256_unpackhi_ps(px, py);
        const __m256 d = _mm256_unpacklo_ps(pz, size), e = _mm256_unpackhi_ps(pz, size);
        const __m256 rows[4] = {_mm256_shuffle_ps(a, d, 0x44), _mm256_shuffle_ps(a, d, 0xee), _mm256_shuffle_ps(b, e, 0x44), _mm256_shuffle_ps(b, e, 0xee)};
        auto store = [&](int half, auto row)
        {
            __m128i rest[4];
            for (int j = 0; j < 4; ++j)
                rest[j] = _mm_loadu_si128((const __m128i*)(from + half * 128 + j * 32 + 16));
            const __m128i flags = _mm_unpacklo_epi64(_mm_unpackhi_epi32(rest[0], rest[1]), _mm_unpackhi_epi32(rest[2], rest[3]));
            const int kept = _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(_mm_and_si128(flags, hidden), _mm_setzero_si128()))) & ~(outside >> (half * 4));
            for (int j = 0; j < 4; ++j)
            {
                _mm_storeu_ps((float*)to, row(j));
                _mm_storel_epi64((__m128i*)(to + 16), rest[j]);
                to += 24 * ((kept >> j) & 1);
            }
        };
        store(0, [&](int j) { return _mm256_castps256_ps128(rows[j]); });
        store(1, [&](int j) { return _mm256_extractf128_ps(rows[j], 1); });
    }
    const uint32_t bytes = uint32_t(to - begin);
    if (bytes)
        c.cf = 1;
    c.r[5] = src + wide * 32;
    c.r[7] = dst + bytes;
    c.wr32(sp + 0xf8, c.rd32(sp + 0xf8) - wide);
    c.wr32(sp + 0x68, filled + bytes / 24);
    c.wr32(sp + 0x98, dst + bytes);
    if (count != wide)
        expand_points<double>(c, count - wide);
}
#ifdef __GNUC__
#pragma GCC pop_options
#endif

uint32_t page_1001a000(Cpu& c, uint32_t pc);

uint32_t render_points(Cpu& c, uint32_t pc)
{
    // First scale has returned. End each group on a translated, unmasked
    // point to preserve scratch, flags and x87 state, including batch flushes.
    if (pc != 0x1001a666)
        return page_1001a000(c, pc);
    const uint32_t sp = c.r[4], left = c.rd32(sp + 0xf8), used = c.rd32(sp + 0x68);
    if (left < 2 || used >= 2047)
        return page_1001a000(c, pc);
    // Even if every sample survives, only the translated loop can reach
    // the 2048th point and invoke the device's stream flush callback.
    uint32_t count = std::min(left - 1, 2047 - used);
    const uint32_t mask = c.rd32(sp + 0x110);
    while (count && (c.rd32(c.r[5] + count * 32 + 24) & ~mask))
        --count;
    if (!count)
        return page_1001a000(c, pc);
    static const bool avx = SDL_HasAVX();
    if ((c.fcw & 0x300) == 0)
        expand_points<float>(c, count);
    else if (avx && count >= 8)
        expand_points_avx(c, count);
    else
        expand_points<double>(c, count);
    return page_1001a000(c, 0x1001a620);
}

uint32_t page_1000a000(Cpu& c, uint32_t pc);
uint32_t page_10009000(Cpu& c, uint32_t pc);

// At 0x1000a418 RenderD3D gathers compatible point lists in an array at
// ESP+0xcc. The snowy boat arrival in C2-2 exceeds its 512 entries and
// overwrites the return address. End only the scan at capacity, restoring
// the link before the draw so 0x1000ac9f continues with the next list.
static uint32_t collect_point_lists(Cpu& c)
{
    constexpr uint32_t capacity = (0x8cc - 0xcc) / 4;
    uint32_t last = c.r[7];
    for (uint32_t i = 1; i < capacity; ++i)
    {
        last = c.rd32(last);
        if (!last)
            return page_1000a000(c, 0x1000a402);
    }
    const uint32_t next = c.rd32(last);
    c.wr32(last, 0);
    const uint32_t result = page_1000a000(c, 0x1000a402);
    c.wr32(last, next);
    return result;
}

uint32_t render_billboards(Cpu& c, uint32_t pc)
{
    // A failed or skipped draw returns here without consuming its batch.
    if (pc == 0x1000a219)
        expand_pending(c);
    if (pc == 0x1000a402 && c.rd32(c.r[6] + 0x4c) == 3)
        return collect_point_lists(c);
    if (pc != 0x1000a0a5 || c.r[0] || c.r[3])
        return page_1000a000(c, pc);
    const uint32_t sp = c.r[4], count = c.r[5], buffer = c.r[6];
    const uint32_t basis = c.rd32(sp + 0x4c);
    if (!basis || count < 2 || count > 2048 || c.r[7] != count * 4)
        return page_1000a000(c, pc);
    const uint32_t src = c.rd32(sp + 0x44), dst = c.rd32(sp + 0x10), colour = c.rd32(sp + 0x50);
    const uint32_t first = c.rd32(buffer + 8);
    c.wr32(sp + 0x14, first);
    c.wr8(buffer + 0x10, 1);
    c.wr32(buffer + 8, first + count * 4);
    const uint32_t n = count - 1;
    const bool precise = (c.fcw & 0x300) != 0;
    const uint32_t caller = c.rd32(sp + 0x40);
    if (count >= 16 && src == 0x100dcfe0 && (caller == 0x1001a990 || caller == 0x1001b327 || caller == 0x1001b393) &&
        gpu_can_instance_points())
    {
        const auto* stream = dynamic_cast<Buffer*>(com_lookup(c.rd32(buffer)));
        if (stream && stream->usage == 0x208 && stream->format == 0x152 && stream->size == 0x48000 &&
            first <= 8192 - count * 4 && dst == stream->memory + first * 36)
            particles = {src, basis, colour, count, dst, 0, first, precise, {}};
    }
    const uint32_t emit = particles.count ? 1 : n;
    if (precise)
        write_billboards<double>(c, src, dst, basis, colour, emit);
    else
        write_billboards<float>(c, src, dst, basis, colour, emit);
    c.wr32(sp + 0x1c, basis + 8);
    c.wr32(sp + 0x4c, 1);
    c.r[0] = dst + n * 144 + 8;
    c.r[1] = src + n * 24;
    c.r[7] = colour;
    return page_1000a000(c, 0x1000a0e7);
}

uint32_t render_quad_indices(Cpu& c, uint32_t pc)
{
    // The resident strip table at [ebx+0x34] was built for the original
    // LOD. Feed full-detail weapon sections through the game's dynamic
    // path at 0x1000960d, which reads strips from the PRM itself.
    if (pc == 0x100091ee && c.r[3] && c.rd32(c.r[3] + 0x34) && game->options.remastered_weapons &&
        !device->loading_models.valid() && device->weapons.replaces_group(c, c.r[7] - c.rd32(c.r[4] + 0x24)))
        c.r[3] = 0;
    if (pc != 0x10009f31 || c.r[0] || c.r[6] < 12 || c.r[6] > 2048 * 6 || c.r[6] % 6)
        return page_10009000(c, pc);
    const uint32_t sp = c.r[4], buffer = c.r[7], dst = c.rd32(sp + 0x14);
    const uint32_t first = c.rd32(buffer + 8);
    c.wr32(sp + 0x18, first);
    c.wr8(buffer + 12, 1);
    c.wr32(buffer + 8, first + c.r[6]);
    const uint32_t n = c.r[6] / 6 - 1;
    uint16_t pattern[6];
    std::memcpy(pattern, c.host(0x10048754), sizeof(pattern));
    if (particles.count && c.r[5] == particles.first && c.r[6] == particles.count * 6 &&
        std::all_of(pattern, pattern + 6, [](uint16_t index) { return index < 4; }))
    {
        const auto* stream = dynamic_cast<Buffer*>(com_lookup(c.rd32(buffer)));
        if (stream && stream->usage == 0x228 && stream->format == index16 && stream->size == 0x8000 &&
            first <= 16384 - c.r[6] && dst == stream->memory + first * 2)
        {
            particles.indices = dst;
            std::copy_n(pattern, 6, particles.quad);
        }
    }
    if (!particles.indices)
        write_quad_indices(c, dst, c.r[5], pattern, n);
    c.r[1] = dst + n * 12;
    c.r[2] = 1;
    c.r[5] += n * 4;
    return page_10009000(c, 0x10009f60);
}
