#include "gpu.h"
#include "release.h"
#include "aether.h"
#include "textures.h"
#include "terrain.h"
#include "terrain_dxil.h"
#include "terrain_spirv.h"
#include "compress_dxil.h"
#include "compress_spirv.h"
#include "camera.h"
#include "focus.h"
#include "wheel.h"
#include "frame_stats.h"
#include "game.h"
#include "threads.h"
#include "host.h"
#include "bloom_down_dxil.h"
#include "bloom_down_spirv.h"
#include "bloom_up_dxil.h"
#include "bloom_up_spirv.h"
#include "fixed_fragment_dxil.h"
#include "fixed_fragment_spirv.h"
#include "fixed_vertex_dxil.h"
#include "particle_vertex_dxil.h"
#include "fixed_vertex_spirv.h"
#include "light_world_dxil.h"
#include "light_world_spirv.h"
#include "occlusion_denoise_dxil.h"
#include "occlusion_denoise_spirv.h"
#include "occlusion_main_dxil.h"
#include "occlusion_main_spirv.h"
#include "occlusion_prepass_dxil.h"
#include "occlusion_prepass_spirv.h"
#include "occlusion_temporal_dxil.h"
#include "occlusion_temporal_spirv.h"
#include "shadow_fragment_dxil.h"
#include "shadow_fragment_spirv.h"
#include "shadow_opaque_dxil.h"
#include "shadow_opaque_spirv.h"
#include "shadow_vertex_dxil.h"
#include "shadow_vertex_spirv.h"
#include "present_dxil.h"
#include "present_spirv.h"
#include "screen_shadow_dxil.h"
#include "screen_shadow_spirv.h"
#include "sky_light_dxil.h"
#include "sky_light_spirv.h"
#include "volumetric_lighting_dxil.h"
#include "volumetric_lighting_spirv.h"
#include "shaders/bend/bend_sss_cpu.h"
#include "screen_vertex_dxil.h"
#include "screen_vertex_spirv.h"
#include "upscaling.h"
#include "frame_generation.h"
#include "motion_blur_dxil.h"
#include "motion_blur_spirv.h"
#include "tone_map_dxil.h"
#include "tone_map_spirv.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cfloat>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <future>
#include <map>
#include <mutex>
#include <numeric>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <immintrin.h>
#include <windows.h>
#ifdef _WIN32
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#else
#include "linux/video_memory.h"
using DXGI_QUERY_VIDEO_MEMORY_INFO = Video_memory;
#endif

struct Gpu_mesh_buffers
{
    SDL_GPUBuffer* vertices = nullptr;
    SDL_GPUBuffer* indices = nullptr;
};

struct World_setup
{
    std::future<std::unique_ptr<Upscaler>> upscaler;
    std::future<std::unique_ptr<Aether>> gi;
};

struct Gpu_texture
{
    SDL_GPUTexture* handle = nullptr;
    Gpu_format format = Gpu_format::bgra8;
    uint32_t width = 0, height = 0;
    bool pending = false; // used by a recorded draw that has not been submitted
    bool drawn_into = false; // by the game, such as a character's shadow
    uint32_t average = 0xff888888; // fallback for traced surfaces without a visible G-buffer sample
    bool painted_shadow = false; // the game's picture of a shadow, laid on the ground under a tree
    Gpu_texture* parallax = nullptr;
    Gpu_texture* properties = nullptr;
    Gpu_texture* material = nullptr; // of the player's: gpu_texture_material
    // Set for the picture with HDR on. The texture itself holds display values, which may pass 1; the world goes into
    // the scene, without a limit at white, until the interface starts.
    Gpu_texture* scene = nullptr;
    Gpu_texture* bloom[5] = {};
    // A picture without a world, such as the main menu, is drawn here instead, in 8 bits. The original adds light to
    // white there and relies on white being the most a picture can hold, after every single draw.
    Gpu_texture* page = nullptr;
    Gpu_texture* parked = nullptr;
    std::unique_ptr<Upscaler> standby; // only the classic screen can hold an inactive context
    std::unique_ptr<Aether> standby_gi;
    std::unique_ptr<World_setup> starting;
    bool begun = false, paged = false;        // something was drawn in this picture; it goes to the page
    bool resolved = false;                    // this picture's scene has been tone mapped
    bool world = false, had_world = false;    // the world was drawn in this picture, in the last one
    Deferred* deferred = nullptr;             // set for the picture with the advanced renderer: the surfaces of its solid world
};

// Matches Settings in shaders/ambient_occlusion.hlsli.
struct Occlusion_settings
{
    float previous_from_view[16];
    float projection[4], previous_projection[4];
    uint32_t size[2], frame, reset;
    uint32_t step_size, final_pass;
    float radius, padding;
};

// A solid object of the world: what tells it from others, and its matrix.
struct Solid
{
    float position[3];
    uint32_t vertex_count, index_count;
    const Gpu_texture* texture;
    float matrix[16];
};

struct Occlusion
{
    Gpu_texture* visibility[2] = {}; // the accumulated history: this picture's and the last one's, by Deferred::current
    Gpu_texture* meta[2] = {};
    Gpu_texture* packed = nullptr;
    Gpu_texture* raw = nullptr;
    Gpu_texture* smoothed[2] = {};
    uint32_t frame = 0;
    bool history = false; // the last picture had it
    Occlusion_settings settings = {};
};

constexpr uint32_t shadow_cascades = 4; // matches shaders/shadow.hlsli
// Matches Settings in shaders/light_world.hlsl from shadow_maps on.
struct Shadow_settings
{
    float maps[shadow_cascades][16];
    float light[4];
    float texels[4];
    float sun[4]; // how strong the sun and the light around it are to each other, linear
    float up[4];
};

struct Pose
{
    float matrix[16], centre[3] = {};
    bool used = false;
    size_t first = 0, count = 0;
};

// Match each pose to its nearest unused instance from the previous frame.
// Keep each frame's entries in submission order and reuse the storage.
struct Pose_table
{
    struct Entry
    {
        uint64_t key;
        Pose pose;
        uint32_t next;
    };
    struct Bucket { uint32_t first, last; };
    std::vector<Entry> entries;
    static constexpr unsigned bucket_bits = 12;
    std::vector<Bucket> buckets = std::vector<Bucket>(1u << bucket_bits);

    Pose_table()
    {
        entries.reserve(2048);
    }

    bool empty() const { return entries.empty(); }
    void clear()
    {
        entries.clear();
        std::fill(buckets.begin(), buckets.end(), Bucket{});
    }

    Bucket& bucket(uint64_t key)
    {
        return buckets[(key * 0x9e3779b97f4a7c15ull) >> (64 - bucket_bits)];
    }

    void add(uint64_t key, const Pose& pose)
    {
        Bucket& b = bucket(key);
        entries.push_back({key, pose, 0});
        const uint32_t index = (uint32_t)entries.size();
        if (b.last)
            entries[b.last - 1].next = index;
        else
            b.first = index;
        b.last = index;
    }
};

// A live settings change can require a different set of render targets.
static std::array<bool, 9> target_options()
{
    const auto& o = game->options;
    return {o.hdr, o.ambient_occlusion, o.shadows, o.screen_space_shadows, o.volumetric_lighting,
            o.motion_blur, o.tessellation, o.grass, o.aether_gi};
}

// The surfaces of the solid world, lit once they are all drawn.
struct Deferred
{
    std::array<bool, 9> settings = target_options();
    std::unique_ptr<Upscaler> upscaler;
    Gpu_texture* scaled_depth = nullptr;
    float previous_from_view[16] = {};
    bool followed = false;
    uint64_t blur_time = 0;
    Gpu_texture* albedo = nullptr;
    Gpu_texture* light = nullptr;
    Gpu_texture* specular = nullptr;
    Gpu_texture* motion = nullptr; // unjittered UV delta to previous frame, previous view depth and validity
    Gpu_texture* geometry[2] = {}; // this picture's and the last one's, by `current`
    uint32_t current = 0;
    bool done = false; // lit; whatever follows in this picture is drawn over it
    std::vector<Solid> solids, previous_solids;
    Pose_table poses, previous_poses;
    // All skinned positions share two frame allocations. Pose offsets survive growth.
    std::vector<std::array<float, 3>> positions, previous_positions;
    Camera_view camera, previous_camera;
    uint32_t scene = 0, history_generation = 0;
    float jitter[2] = {}, jitter_delta[2] = {};
    std::vector<Gpu_surface> surfaces;
    SDL_GPUBuffer* surface_buffer = nullptr;
    SDL_GPUTransferBuffer* surface_upload = nullptr;
    float projection[4] = {}, previous_projection[4] = {}; // x scale, y scale, x offset, y offset, over the whole target
    std::unique_ptr<Aether> aether;
    Gpu_texture* indirect = nullptr;
    Gpu_texture* screen_shadow = nullptr;
    Gpu_texture* sky[2] = {};
    uint32_t sky_scene = 0, sky_index = 0;
    bool sky_valid = false;
    Gpu_texture* scattering = nullptr; // half-resolution sunlit air and the depth of its receiver
    Occlusion* occlusion = nullptr; // with ambient occlusion on
    float farthest = 0; // how far the camera sees, in centimetres
    Shadow_settings shadow = {}; // light[3] is 0 without shadows
};

namespace
{
struct Command
{
    const Gpu_mesh* mesh = nullptr;
    bool bounded = false, compact = false, cached = false;
    float low[3] = {}, high[3] = {};
    bool generated = false;
    bool clear = false;
    bool light = false; // lights the surfaces drawn so far into the target
    bool start = false; // the picture's first surface
    bool resolve = false; // tone maps the target's scene into it
    bool held = false; // see-through, drawn among the solid world: waits until that is lit
    uint32_t clear_flags = 0, clear_colour = 0, clear_stencil = 0;
    float clear_depth = 1;
    uint32_t first_vertex = 0, first_index = 0, index_count = 0;
    Gpu_draw draw;
};

struct Upload
{
    Gpu_texture* texture;
    uint32_t level, width, height;
    std::vector<uint8_t> data;
};

struct Bytes_less
{
    template<typename T> bool operator()(const T& a, const T& b) const
    {
        return std::memcmp(&a, &b, sizeof(T)) < 0;
    }
};

SDL_GPUDevice* device = nullptr;
Terrain_batch terrain;
float wind_time = 0, previous_wind_time = 0;
SDL_GPUComputePipeline* terrain_pipeline = nullptr;
SDL_GPUBuffer* terrain_buffer = nullptr;
uint32_t terrain_capacity = 0;
SDL_GPUComputePipeline* compressor = nullptr;
bool whole_blocks = false; // Direct3D 12 copies whole compressed blocks, Vulkan a small level's own size
bool anisotropic_point_mips = false; // Direct3D 12 can filter anisotropically within one mip level; Windows 10 and older drivers cannot
SDL_GPUShader* vertex_shader = nullptr;
SDL_GPUShader* particle_shader = nullptr;
SDL_GPUShader* fragment_shader = nullptr;
SDL_GPUTextureFormat depth_format = SDL_GPU_TEXTUREFORMAT_INVALID;
Gpu_texture* blank = nullptr;
std::map<Gpu_pipeline_state, SDL_GPUGraphicsPipeline*, Bytes_less> pipelines;
std::map<Gpu_sampler_state, SDL_GPUSampler*, Bytes_less> samplers;

std::vector<Command> commands;
struct Caster
{
    const Gpu_mesh_buffers* buffers;
    const float* view;
    uint32_t first_vertex, first_index, index_count, tiles;
    SDL_GPUTextureSamplerBinding source;
    float cut;
};
std::vector<Caster> casters;
std::vector<uint32_t> caster_order;
SDL_GPUBuffer* caster_views = nullptr; // where each caster stands, one instance of the shadow pass
SDL_GPUBuffer* caster_draws = nullptr;
SDL_GPUTransferBuffer* caster_upload = nullptr;
uint32_t caster_views_capacity = 0, caster_draws_capacity = 0, caster_upload_capacity = 0;
// The level's solid geometry (see occluders.h), and what of it the picture leaves out: rooms behind portals the camera cannot
// see through still keep the sun and the sky out of those it can.
std::vector<Gpu_occluder> level_geometry;
// How a see-through part of the level casts, as learned from the engine's own draw of it.
struct Cut
{
    bool known = false, casts = false, solid = false;
    const Gpu_texture* texture = nullptr;
    SDL_GPUSampler* sampler = nullptr;
    float least = 0;
};
using Shape = std::array<uint32_t, 4>; // its number of vertices and the first of them
struct Shape_hash
{
    size_t operator()(const Shape& shape) const { return ((shape[1] * 31 + shape[2]) * 31 + shape[3]) * 31 + shape[0]; }
};
Shape shape_of(uint32_t vertices, const float* first)
{
    Shape shape = {vertices};
    std::memcpy(&shape[1], first, 12);
    return shape;
}
std::unordered_map<Shape, Cut, Shape_hash> cuts;
std::unordered_multimap<Shape, const Gpu_occluder*, Shape_hash> fixture_parts;
std::vector<Lamp_fixture> fixtures;
uint32_t cuts_unknown = 0;
struct Hidden_caster
{
    const Gpu_mesh* mesh;
    const Cut* cut;
    uint32_t emission, object;
    float view[16];
};
std::vector<Hidden_caster> hidden_casters;
std::vector<Command> held; // in the order the game drew them, over the surfaces of held_over
Deferred* held_over = nullptr;
Gpu_texture* held_target = nullptr;
// One writer per queue. The model worker never borrows the renderer's
// geometry staging area or retires a fence owned by the game thread.
struct Upload_batch
{
    std::vector<Upload> items;
    size_t bytes = 0;
    SDL_GPUFence* previous = nullptr;
    SDL_GPUTransferBuffer* staging = nullptr;
};
Upload_batch frame_uploads, model_uploads;
bool snow_scene = false, dense_snow = false, resize_staging = false;
// DrawPageStrips submits many unchanged ranges from mutable pages.
// Keep one bounded, append-only copy of verified strips per scene. New
// sections use the normal frame transfer and never overwrite an older draw.
struct Strip_cache
{
    static constexpr uint32_t vertex_limit = 196608;
    static constexpr uint32_t index_limit = 1048576;
    struct Entry
    {
        uint32_t vertex, vertices, index, indices, source;
        bool bounded = false, tracked = false;
        uint64_t prefix = 0, key = 0;
        float low[3], high[3], sum[3];
    };
    std::array<Entry, 16384> slots;
    std::vector<uint16_t> slot;
    std::vector<std::array<float, 3>> positions;
    std::vector<uint8_t> raw_vertices, raw_indices;
    std::vector<Gpu_vertex> vertices;
    std::vector<uint32_t> indices;
    uint32_t vertex_count = 0, index_count = 0, source_bytes = 0;
    uint32_t uploaded_vertices = 0, uploaded_indices = 0;
    Gpu_mesh_buffers buffers;

    void clear()
    {
        slots.fill({});
        vertex_count = index_count = source_bytes = 0;
        uploaded_vertices = uploaded_indices = 0;
    }

    void prepare()
    {
        if (buffers.vertices)
            return;
        SDL_GPUBufferCreateInfo v = {SDL_GPU_BUFFERUSAGE_VERTEX, vertex_limit * sizeof(Gpu_vertex), 0};
        SDL_GPUBufferCreateInfo i = {SDL_GPU_BUFFERUSAGE_INDEX, index_limit * 4, 0};
        buffers.vertices = SDL_CreateGPUBuffer(device, &v);
        if (!buffers.vertices)
            return;
        buffers.indices = SDL_CreateGPUBuffer(device, &i);
        if (!buffers.indices)
        {
            SDL_ReleaseGPUBuffer(device, buffers.vertices);
            buffers.vertices = nullptr;
            return;
        }
        slot.resize(vertex_limit);
        positions.resize(vertex_limit);
        raw_vertices.resize(vertex_limit * 36);
        raw_indices.resize(index_limit * 2);
        vertices.resize(vertex_limit);
        indices.resize(index_limit);
    }
};
Strip_cache strips;

std::vector<Gpu_vertex> frame_vertices;
size_t used_vertices = 0, used_indices = 0;
uint32_t billboard_first = 0, billboard_indices = 0;
// Snow can draw over a million packed vertices. Append them directly
// to a cycling SDL transfer buffer while the guest stream is current.
// The vector handles overflow and devices without that reservation.
SDL_GPUTransferBuffer* snow_upload = nullptr;
uint8_t* snow_map = nullptr;
uint32_t snow_bytes = 0;
uint32_t snow_capacity = 0;
struct Particle_uniforms
{
    float corners[4][4], tint[4];
};
struct Particle_run
{
    Particle_uniforms uniforms;
    uint32_t offset, count;
};
static_assert(sizeof(Gpu_particle) == 24);
std::vector<Particle_run> particle_runs;
std::vector<uint8_t> frame_billboards;
constexpr uint32_t billboard_stride = 36;
uint32_t billboard_base = 0;
std::vector<uint32_t> frame_indices;
std::vector<Gpu_texture*> released;
std::vector<Deferred*> released_surfaces;
SDL_GPUBuffer* vertex_buffer = nullptr;
SDL_GPUBuffer* index_buffer = nullptr;
uint32_t vertex_capacity = 0, index_capacity = 0;
SDL_GPUTransferBuffer* geometry_upload = nullptr;
uint32_t upload_capacity = 0;

constexpr SDL_GPUTextureFormat wide_format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
constexpr SDL_GPUTextureFormat bloom_format = SDL_GPU_TEXTUREFORMAT_R11G11B10_UFLOAT;
SDL_GPUShader* screen_vertex = nullptr;
SDL_GPUShader* present_fragment = nullptr;
SDL_GPUGraphicsPipeline* bloom_down = nullptr;
SDL_GPUGraphicsPipeline* bloom_up = nullptr;
SDL_GPUGraphicsPipeline* tone_map = nullptr;
SDL_GPUGraphicsPipeline* sdr_resolve = nullptr;
SDL_GPUGraphicsPipeline* blur_resolve[2] = {};
SDL_GPUSampler* smooth = nullptr;

constexpr SDL_GPUTextureFormat geometry_format = SDL_GPU_TEXTUREFORMAT_R32G32_FLOAT;
constexpr SDL_GPUTextureFormat surface_format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
SDL_GPUGraphicsPipeline* light_world[2][2] = {}; // into display values, into the HDR scene
constexpr float occlusion_radius = 150; // the game measures in centimetres
SDL_GPUComputePipeline* screen_shadow_pipeline = nullptr;
SDL_GPUComputePipeline* sky_pipeline = nullptr;
SDL_GPUComputePipeline* scattering_pipeline = nullptr;
SDL_GPUComputePipeline* occlusion_prepass = nullptr;
SDL_GPUComputePipeline* occlusion_main = nullptr;
SDL_GPUComputePipeline* occlusion_temporal = nullptr;
SDL_GPUComputePipeline* occlusion_denoise = nullptr;
SDL_GPUSampler* exact = nullptr;

// Real-time shadows. The game lights only its characters, so the world's shadows follow a light on those.
constexpr uint32_t shadow_size = 3072; // matches shaders/shadow.hlsli
SDL_GPUShader* shadow_vertex = nullptr;
SDL_GPUShader* shadow_fragment = nullptr;
SDL_GPUShader* shadow_opaque = nullptr;
SDL_GPUTexture* shadow_map = nullptr;
SDL_GPUGraphicsPipeline* shadow_depth[2] = {};
// The light and a fixed point of the world, both in view space and carried along as the camera moves.
struct Shadow_light
{
    bool known = false, shared = false; // shared: the level's own, final
    float direction[3] = {-0.35f, -0.85f, -0.4f}; // usable immediately, even in rooms without a sun
    float strength = 1, around = 0.25;   // its own and of the light around it, linear
};
Shadow_light shadow_light;
Shadow_light cascade_light;

// Keep legacy lighting available when switching the enhanced shadows off.
const Shadow_light& active_light()
{
    return game->options.shadows ? cascade_light : shadow_light;
}
uint32_t scene_generation = 0;
bool briefing_scene = false, loadout = false;
SDL_GPUTexture* blue_noise = nullptr;
SDL_GPUTexture* occluders = nullptr;
std::map<SDL_GPUTextureFormat, SDL_GPUGraphicsPipeline*> present_pipelines;
// The window's output. The main thread keeps these current; the game thread tone maps for the headroom.
SDL_GPUPresentMode present_mode = SDL_GPU_PRESENTMODE_VSYNC;
bool hdr_window = false;
float window_white = 0;              // SDR white in nits, 0 without HDR
std::atomic<float> window_headroom{1}; // the brightest the monitor shows, in units of SDR white

// The finished picture, copied here so the game can draw the next one while the window shows it.
std::mutex shown_lock;
std::condition_variable shown_signal;
SDL_GPUTexture* shown = nullptr;
uint32_t shown_width = 0, shown_height = 0;
bool shown_wide = false; // drawn with HDR on
uint64_t shown_number = 0, displayed_number = 0;

// What frame generation needs besides the finished picture: the world before the HUD went over it, its depth and its motion.
struct World_picture
{
    SDL_GPUTexture* plain = nullptr;
    SDL_GPUTexture* depth = nullptr;
    SDL_GPUTexture* motion = nullptr;
    uint32_t width = 0, height = 0;
    bool wide = false, ready = false;
    frame_generation::Frame frame;
};
World_picture drawn_world;             // the game thread's
World_picture shown_world;             // the one that belongs to `shown`, under shown_lock
SDL_GPUTexture* window_plain = nullptr; // shown_world.plain as the window shows it
uint32_t window_plain_width = 0, window_plain_height = 0;
SDL_GPUTextureFormat window_plain_format = SDL_GPU_TEXTUREFORMAT_INVALID;
uint32_t picture_event = 0; // wakes the main thread for a finished picture
// What the player wants. game->options holds what the current picture is drawn with.
std::atomic<Graphics_choice> chosen_graphics;

[[noreturn]] void failed(const char* what)
{
    fatal("Graphics: %s failed: %s", what, SDL_GetError());
}

SDL_GPUTextureFormat native_format(Gpu_format format)
{
    switch (format)
    {
    case Gpu_format::r8: return SDL_GPU_TEXTUREFORMAT_R8_UNORM;
    case Gpu_format::bc1: return SDL_GPU_TEXTUREFORMAT_BC1_RGBA_UNORM;
    case Gpu_format::bc2: return SDL_GPU_TEXTUREFORMAT_BC2_RGBA_UNORM;
    case Gpu_format::bc4: return SDL_GPU_TEXTUREFORMAT_BC4_R_UNORM;
    case Gpu_format::bc5: return SDL_GPU_TEXTUREFORMAT_BC5_RG_UNORM;
    case Gpu_format::bc7: return SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM;
    case Gpu_format::bc3: return SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM;
    case Gpu_format::depth: return depth_format;
    default: return SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
    }
}

SDL_GPUShader* create_shader(SDL_GPUShaderStage stage, const void* dxil, size_t dxil_size, const void* spirv, size_t spirv_size, uint32_t sampler_count, uint32_t buffer_count = 0, uint32_t uniform_count = 1)
{
    const bool direct3d = (SDL_GetGPUShaderFormats(device) & SDL_GPU_SHADERFORMAT_DXIL) != 0;
    SDL_GPUShaderCreateInfo info = {};
    info.code = static_cast<const Uint8*>(direct3d ? dxil : spirv);
    info.code_size = direct3d ? dxil_size : spirv_size;
    info.format = direct3d ? SDL_GPU_SHADERFORMAT_DXIL : SDL_GPU_SHADERFORMAT_SPIRV;
    info.entrypoint = "main";
    info.stage = stage;
    info.num_samplers = sampler_count;
    info.num_storage_buffers = buffer_count;
    info.num_uniform_buffers = uniform_count;
    SDL_GPUShader* shader = SDL_CreateGPUShader(device, &info);
    if (!shader)
        failed("creating a shader");
    return shader;
}

SDL_GPUBlendFactor blend_factor(uint32_t value)
{
    switch (value)
    {
    case 1: return SDL_GPU_BLENDFACTOR_ZERO;
    case 2: return SDL_GPU_BLENDFACTOR_ONE;
    case 3: return SDL_GPU_BLENDFACTOR_SRC_COLOR;
    case 4: return SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_COLOR;
    case 5: return SDL_GPU_BLENDFACTOR_SRC_ALPHA;
    case 6: return SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
    case 7: return SDL_GPU_BLENDFACTOR_DST_ALPHA;
    case 8: return SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_ALPHA;
    case 9: return SDL_GPU_BLENDFACTOR_DST_COLOR;
    case 10: return SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_COLOR;
    case 11: return SDL_GPU_BLENDFACTOR_SRC_ALPHA_SATURATE;
    default: fatal("Blend factor %u has no native implementation yet", value);
    }
}

// Alpha uses the alpha of a colour factor.
SDL_GPUBlendFactor alpha_factor(uint32_t value)
{
    return blend_factor(value == 3 ? 5 : value == 4 ? 6 : value == 9 ? 7 : value == 10 ? 8 : value == 11 ? 2 : value);
}

SDL_GPUGraphicsPipeline* pipeline_of(Gpu_pipeline_state state)
{
    // Fixed function state retains the previous draw's factors after blending
    // is disabled. They do not distinguish opaque pipeline variants.
    if (!state.blend)
    {
        state.source = 2;
        state.destination = state.blend_operation = 1;
    }
    if (state.surface)
        state.wide = 0; // G-buffer formats are fixed.
    auto found = pipelines.find(state);
    if (found != pipelines.end())
        return found->second;
    // Compare functions, stencil and blend operations share Direct3D's order.
    auto compare = [](uint32_t value) { return (SDL_GPUCompareOp)(SDL_GPU_COMPAREOP_NEVER + value - 1); };
    auto stencil = [](uint32_t value) { return (SDL_GPUStencilOp)(SDL_GPU_STENCILOP_KEEP + value - 1); };
    SDL_GPUVertexBufferDescription buffer = {0, sizeof(Gpu_vertex), SDL_GPU_VERTEXINPUTRATE_VERTEX, 0};
    SDL_GPUVertexAttribute attributes[] =
    {
        {0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, offsetof(Gpu_vertex, position)},
        {1, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, offsetof(Gpu_vertex, normal)},
        {2, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, offsetof(Gpu_vertex, diffuse)},
        {3, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, offsetof(Gpu_vertex, specular)},
        {4, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, offsetof(Gpu_vertex, uv[0])},
        {5, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, offsetof(Gpu_vertex, uv[1])},
        {6, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, offsetof(Gpu_vertex, uv[2])},
        {7, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, offsetof(Gpu_vertex, uv[3])},
    };
    if (state.billboard == 2)
    {
        buffer.pitch = sizeof(Gpu_particle);
        buffer.input_rate = SDL_GPU_VERTEXINPUTRATE_INSTANCE;
        attributes[1] = {1, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, offsetof(Gpu_particle, u)};
    }
    else if (state.billboard)
    {
        // Missing position W and UV Z become one and zero. The first two
        // normal components are both positive zero, so also supply absent
        // specular and extra UVs from those bytes.
        buffer.pitch = billboard_stride;
        attributes[0].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3;
        attributes[1].offset = attributes[3].offset = 12;
        attributes[2].offset = 24;
        for (int i = 4; i < 8; ++i)
        {
            attributes[i].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2;
            attributes[i].offset = i == 4 ? 28 : 12;
        }
    }
    SDL_GPUColorTargetDescription targets[5] = {};
    SDL_GPUColorTargetDescription& target = targets[0];
    target.format = state.wide ? wide_format : SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
    target.blend_state.enable_blend = state.blend != 0;
    // Direct3D 8's BOTHSRCALPHA and BOTHINVSRCALPHA set both factors.
    const uint32_t source = state.source == 12 ? 5 : state.source == 13 ? 6 : state.source;
    const uint32_t destination = state.source == 12 ? 6 : state.source == 13 ? 5 : state.destination;
    target.blend_state.src_color_blendfactor = blend_factor(source);
    target.blend_state.dst_color_blendfactor = blend_factor(destination);
    target.blend_state.src_alpha_blendfactor = alpha_factor(source);
    target.blend_state.dst_alpha_blendfactor = alpha_factor(destination);
    target.blend_state.color_blend_op = (SDL_GPUBlendOp)(SDL_GPU_BLENDOP_ADD + state.blend_operation - 1);
    target.blend_state.alpha_blend_op = target.blend_state.color_blend_op;
    target.blend_state.enable_color_write_mask = true;
    target.blend_state.color_write_mask = (SDL_GPUColorComponentFlags)state.colour_write;

    if (state.surface)
    {
        // Texture, light, specular, geometry, motion. Preserve the packed
        // receiver normal in the texture's alpha when layering terrain.
        const bool shadow = state.surface == surface_shadow, layer = state.surface == surface_layer;
        targets[1] = target;
        targets[1].format = wide_format;
        target.blend_state.enable_blend = layer;
        target.format = targets[2].format = surface_format;
        targets[3].format = geometry_format;
        targets[4].format = wide_format;
        for (SDL_GPUColorTargetDescription& written : targets)
        {
            written.blend_state.enable_color_write_mask = true;
            if (layer)
                written.blend_state.color_write_mask = &written == &target ? 0x7 : 0;
            else
                written.blend_state.color_write_mask = !shadow || &written == &targets[1] ? 0xf : 0;
        }
    }

    SDL_GPUGraphicsPipelineCreateInfo info = {};
    info.vertex_shader = state.billboard == 2 ? particle_shader : vertex_shader;
    info.fragment_shader = fragment_shader;
    info.vertex_input_state = {&buffer, 1, attributes, state.billboard == 2 ? 2u : (Uint32)std::size(attributes)};
    info.primitive_type = state.topology == 1 ? SDL_GPU_PRIMITIVETYPE_POINTLIST : state.topology == 2 ? SDL_GPU_PRIMITIVETYPE_LINELIST : SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    info.rasterizer_state.fill_mode = state.fill == 2 ? SDL_GPU_FILLMODE_LINE : SDL_GPU_FILLMODE_FILL;
    // D3DCULL_CW drops clockwise triangles and D3DCULL_CCW counter-clockwise ones.
    info.rasterizer_state.front_face = state.cull == 2 ? SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE : SDL_GPU_FRONTFACE_CLOCKWISE;
    info.rasterizer_state.cull_mode = state.cull == 1 ? SDL_GPU_CULLMODE_NONE : SDL_GPU_CULLMODE_BACK;
    info.rasterizer_state.enable_depth_clip = true;
    if (state.depth_bias)
    {
        info.rasterizer_state.enable_depth_bias = true;
        info.rasterizer_state.depth_bias_constant_factor = -(float)state.depth_bias * 16;
        info.rasterizer_state.depth_bias_slope_factor = -(float)state.depth_bias * 0.25f;
    }
    info.depth_stencil_state.enable_depth_test = state.depth_test != 0;
    info.depth_stencil_state.enable_depth_write = state.depth_test && state.depth_write;
    info.depth_stencil_state.compare_op = compare(state.depth_function);
    info.depth_stencil_state.enable_stencil_test = state.stencil != 0;
    info.depth_stencil_state.compare_mask = (Uint8)state.stencil_mask;
    info.depth_stencil_state.write_mask = (Uint8)state.stencil_write_mask;
    info.depth_stencil_state.front_stencil_state = {stencil(state.stencil_fail), stencil(state.stencil_pass), stencil(state.stencil_depth_fail), compare(state.stencil_function)};
    info.depth_stencil_state.back_stencil_state = info.depth_stencil_state.front_stencil_state;
    info.target_info.color_target_descriptions = targets;
    info.target_info.num_color_targets = state.surface ? 5 : 1;
    info.target_info.has_depth_stencil_target = state.has_depth != 0;
    info.target_info.depth_stencil_format = depth_format;
    SDL_GPUGraphicsPipeline* pipeline = SDL_CreateGPUGraphicsPipeline(device, &info);
    if (!pipeline && state.billboard != 2)
        failed("creating a pipeline");
    pipelines[state] = pipeline;
    return pipeline;
}

SDL_GPUSampler* sampler_of(const Gpu_sampler_state& state)
{
    auto found = samplers.find(state);
    if (found != samplers.end())
        return found->second;
    auto address = [](uint32_t value) { return value == 1 ? SDL_GPU_SAMPLERADDRESSMODE_REPEAT : value == 2 ? SDL_GPU_SAMPLERADDRESSMODE_MIRRORED_REPEAT : SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE; };
    SDL_GPUSamplerCreateInfo info = {};
    info.min_filter = state.minify >= 2 ? SDL_GPU_FILTER_LINEAR : SDL_GPU_FILTER_NEAREST;
    info.mag_filter = state.magnify >= 2 ? SDL_GPU_FILTER_LINEAR : SDL_GPU_FILTER_NEAREST;
    info.mipmap_mode = state.mip >= 2 ? SDL_GPU_SAMPLERMIPMAPMODE_LINEAR : SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
    info.address_mode_u = address(state.address_u);
    info.address_mode_v = address(state.address_v);
    info.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    info.mip_lod_bias = state.bias;
    info.enable_anisotropy = state.minify == 3 && state.anisotropy > 1;
    // SDL combines these filters without checking the result. Direct3D 12 removes the device (0x887A0001) for one it does
    // not know, and CreateSampler reports nothing, so the next unrelated call fails instead.
    if (info.enable_anisotropy && whole_blocks)
    {
        if (info.mag_filter == SDL_GPU_FILTER_NEAREST)
            info.enable_anisotropy = false; // no such filter exists; keep the sharp magnification
        else if (!anisotropic_point_mips)
            info.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_LINEAR;
    }
    info.max_anisotropy = (float)state.anisotropy;
    info.max_lod = state.mip ? 1000.0f : 0.0f;
    SDL_GPUSampler* sampler = SDL_CreateGPUSampler(device, &info);
    if (!sampler)
        failed("creating a sampler");
    samplers[state] = sampler;
    return sampler;
}

bool grow(SDL_GPUBuffer*& buffer, uint32_t& capacity, uint32_t needed, SDL_GPUBufferUsageFlags usage, bool reserve = false, bool fit_scene = false)
{
    if (needed == capacity || (!fit_scene && needed <= capacity))
        return true;
    const uint32_t size = fit_scene ? needed : std::max(needed, std::max(capacity * 2, 1u << 20));
    const SDL_GPUBufferCreateInfo info = {usage, size, 0};
    auto* fresh = SDL_CreateGPUBuffer(device, &info);
    if (!fresh)
    {
        if (reserve)
            return false;
        failed("creating a buffer");
    }
    if (buffer)
        SDL_ReleaseGPUBuffer(device, buffer);
    capacity = size;
    buffer = fresh;
    return true;
}

// Collect offsets, not spans. Later draws can move the frame allocations.
// Once the batch closes, overlap the CPU triangle expansion with the renderer's
// uploads, opaque draws and shadow passes. Only this worker writes the BLAS input.
struct Trace_draw
{
    Aether* scene;
    const Gpu_mesh* mesh;
    float view[16];
    uint32_t colour, properties, emission;
    uint32_t vertex, vertices, index, indices, patch, patches;
    bool cached;
};
std::vector<Trace_draw> trace_draws;
std::future<void> tracing;

// Roughness and metalness use the outside bytes. The middle two identify
// the fixture for a local shadow ray, independent of the material's tint.
uint32_t trace_properties(uint32_t material, uint32_t object)
{
    return (material & 0xff0000ffu) | (object <= 0xffff ? object << 8 : 0);
}

void expand_triangles()
{
    static std::vector<Aether::Geometry> batch;
    Aether* scene = trace_draws.front().scene;
    for (const auto& d : trace_draws)
    {
        const auto vertices = d.mesh ? std::span<const Gpu_vertex>(d.mesh->vertices)
                                     : std::span<const Gpu_vertex>(d.cached ? strips.vertices : frame_vertices).subspan(d.vertex, d.vertices);
        const auto indices = d.mesh ? std::span<const uint32_t>(d.mesh->indices).first(d.indices)
                                    : std::span<const uint32_t>(d.cached ? strips.indices : frame_indices).subspan(d.index, d.indices);
        const auto patches = std::span<const Terrain_patch>(terrain.patches).subspan(d.patch, d.patches);
        if (d.scene != scene)
        {
            scene->add_batch(batch);
            batch.clear();
            scene = d.scene;
        }
        batch.push_back({d.view, vertices, indices, d.colour, d.properties, d.emission, patches, {}});
        if (d.mesh)
            batch.back().positions = d.mesh->positions;
    }
    scene->add_batch(batch);
    batch.clear();
    scene->stage_vertices();
}

void start_triangles()
{
    if (!tracing.valid() && !trace_draws.empty())
        tracing = std::async(std::launch::async | std::launch::deferred, expand_triangles);
}

void finish_triangles()
{
    if (tracing.valid())
        tracing.get();
    trace_draws.clear();
}

void run_uploads(SDL_GPUCommandBuffer* buffer, Upload_batch& batch, bool textures_only = false)
{
    const auto& uploads = batch.items;
    // Both formats share one vertex buffer. Align each stream to
    // its own stride so the index buffer and ordinary draws stay unchanged.
    const uint32_t ordinary = textures_only ? 0 : (uint32_t)(used_vertices * sizeof(Gpu_vertex));
    const uint32_t direct = textures_only ? 0 : snow_bytes;
    const uint32_t extra = textures_only ? 0 : uint32_t(frame_billboards.size());
    uint32_t vertex_bytes = ordinary;
    if (direct || extra)
    {
        billboard_base = (ordinary + billboard_stride - 1) / billboard_stride;
        const uint32_t end = billboard_base * billboard_stride + direct + extra;
        vertex_bytes = ((end + sizeof(Gpu_vertex) - 1) / sizeof(Gpu_vertex)) * sizeof(Gpu_vertex);
    }
    const uint32_t index_bytes = textures_only ? 0 : (uint32_t)(used_indices * 4);
    // Block-compressed copies need offsets aligned to a block; Direct3D 12 likes 512 bytes.
    auto align = [](uint32_t value) { return (value + 511) & ~511u; };
    if (!textures_only)
    {
        // Layout changes only GPU offsets and grass counts. Trace input
        // uses just the immutable corners and edge flags.
        terrain.layout();
        start_triangles();
    }
    const uint32_t patch_bytes = textures_only ? 0 : (uint32_t)terrain.patches.size() * sizeof(Terrain_patch);
    const uint32_t staged_vertices = direct ? ordinary + extra : vertex_bytes;
    const uint32_t new_vertices = textures_only ? 0 : uint32_t((strips.vertex_count - strips.uploaded_vertices) * sizeof(Gpu_vertex));
    const uint32_t new_indices = textures_only ? 0 : (strips.index_count - strips.uploaded_indices) * 4;
    uint32_t total = align(staged_vertices) + align(index_bytes) + align(patch_bytes) + align(new_vertices) + align(new_indices);
    for (const Upload& upload : uploads)
        total += align((uint32_t)upload.data.size());
    if (!total)
        return;
    // Reuse the geometry staging allocation, cycling while earlier frames are
    // in flight. Large texture loads do not set the persistent buffer size.
    const bool independent = &batch == &model_uploads;
    // Cycle a load-local transfer buffer instead of allocating and discarding
    // several GiB of driver memory across a large mission. The previous
    // fence limits this to two concurrent copies. Allow for mip alignment.
    constexpr uint32_t capacity = 136u << 20;
    const bool pooled = textures_only && total >= (64u << 20) && total <= capacity;
    const bool transient = !pooled && (independent || (!uploads.empty() && total > upload_capacity));
    SDL_GPUTransferBuffer* transfer = independent ? nullptr : geometry_upload;
    if (pooled)
    {
        if (!batch.staging)
        {
            const SDL_GPUTransferBufferCreateInfo info = {SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, capacity, 0};
            batch.staging = SDL_CreateGPUTransferBuffer(device, &info);
        }
        transfer = batch.staging;
    }
    else if (independent || total > upload_capacity)
    {
        const uint32_t size = transient ? total : std::max(total, std::max(upload_capacity * 2, 1u << 20));
        SDL_GPUTransferBufferCreateInfo info = {SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, size, 0};
        transfer = SDL_CreateGPUTransferBuffer(device, &info);
        if (!transient)
        {
            if (geometry_upload)
                SDL_ReleaseGPUTransferBuffer(device, geometry_upload);
            geometry_upload = transfer;
            upload_capacity = size;
        }
    }
    uint8_t* bytes = transfer ? static_cast<uint8_t*>(SDL_MapGPUTransferBuffer(device, transfer, !transient)) : nullptr;
    if (!bytes)
        failed("creating an upload buffer");
    if (ordinary)
        std::memcpy(bytes, frame_vertices.data(), ordinary);
    if (extra)
        std::memcpy(bytes + (direct ? ordinary : billboard_base * billboard_stride), frame_billboards.data(), extra);
    if (index_bytes)
        std::memcpy(bytes + align(staged_vertices), frame_indices.data(), index_bytes);
    uint32_t at = align(staged_vertices) + align(index_bytes);
    if (patch_bytes)
    {
        std::memcpy(bytes + at, terrain.patches.data(), patch_bytes);
        at += align(patch_bytes);
    }
    if (new_vertices)
    {
        std::memcpy(bytes + at, strips.vertices.data() + strips.uploaded_vertices, new_vertices);
        at += align(new_vertices);
        std::memcpy(bytes + at, strips.indices.data() + strips.uploaded_indices, new_indices);
        at += align(new_indices);
    }
    for (const Upload& upload : uploads)
    {
        std::memcpy(bytes + at, upload.data.data(), upload.data.size());
        at += align((uint32_t)upload.data.size());
    }
    SDL_UnmapGPUTransferBuffer(device, transfer);
    if (direct)
    {
        SDL_UnmapGPUTransferBuffer(device, snow_upload);
        snow_map = nullptr;
        snow_bytes = 0;
    }
    SDL_GPUCopyPass* pass = SDL_BeginGPUCopyPass(buffer);
    if (vertex_bytes)
    {
        grow(vertex_buffer, vertex_capacity, vertex_bytes + terrain.vertices * sizeof(Gpu_vertex), SDL_GPU_BUFFERUSAGE_VERTEX | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE);
        auto copy = [&](SDL_GPUTransferBuffer* source, uint32_t offset, uint32_t destination, uint32_t size)
        {
            const SDL_GPUTransferBufferLocation from = {source, offset};
            const SDL_GPUBufferRegion to = {vertex_buffer, destination, size};
            SDL_UploadToGPUBuffer(pass, &from, &to, destination == 0);
        };
        copy(transfer, 0, 0, direct ? ordinary : vertex_bytes);
        if (direct)
        {
            const uint32_t base = billboard_base * billboard_stride;
            copy(snow_upload, 0, base, direct);
            if (extra)
                copy(transfer, ordinary, base + direct, extra);
        }
    }
    if (index_bytes)
    {
        grow(index_buffer, index_capacity, index_bytes + terrain.indices * 4, SDL_GPU_BUFFERUSAGE_INDEX | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE);
        const SDL_GPUTransferBufferLocation from = {transfer, align(staged_vertices)};
        const SDL_GPUBufferRegion to = {index_buffer, 0, index_bytes};
        SDL_UploadToGPUBuffer(pass, &from, &to, true);
    }
    at = align(staged_vertices) + align(index_bytes);
    if (patch_bytes)
    {
        grow(terrain_buffer, terrain_capacity, patch_bytes, SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ);
        const SDL_GPUTransferBufferLocation from = {transfer, at};
        const SDL_GPUBufferRegion to = {terrain_buffer, 0, patch_bytes};
        SDL_UploadToGPUBuffer(pass, &from, &to, true);
        at += align(patch_bytes);
    }
    if (new_vertices)
    {
        const SDL_GPUTransferBufferLocation v = {transfer, at}, i = {transfer, at + align(new_vertices)};
        const SDL_GPUBufferRegion to_v = {strips.buffers.vertices, uint32_t(strips.uploaded_vertices * sizeof(Gpu_vertex)), new_vertices};
        const SDL_GPUBufferRegion to_i = {strips.buffers.indices, strips.uploaded_indices * 4, new_indices};
        SDL_UploadToGPUBuffer(pass, &v, &to_v, to_v.offset == 0);
        SDL_UploadToGPUBuffer(pass, &i, &to_i, to_i.offset == 0);
        strips.uploaded_vertices = strips.vertex_count;
        strips.uploaded_indices = strips.index_count;
        at += align(new_vertices) + align(new_indices);
    }
    for (const Upload& upload : uploads)
    {
        SDL_GPUTextureTransferInfo from = {transfer, at, 0, 0};
        SDL_GPUTextureRegion to = {};
        to.texture = upload.texture->handle;
        to.mip_level = upload.level;
        const uint32_t mask = whole_blocks && upload.texture->format != Gpu_format::bgra8 && upload.texture->format != Gpu_format::r8 ? 3 : 0;
        to.w = (upload.width + mask) & ~mask;
        to.h = (upload.height + mask) & ~mask;
        to.d = 1;
        SDL_UploadToGPUTexture(pass, &from, &to, false);
        at += align((uint32_t)upload.data.size());
    }
    SDL_EndGPUCopyPass(pass);
    if (transient)
        SDL_ReleaseGPUTransferBuffer(device, transfer);
    if (patch_bytes)
    {
        struct Layout
        {
            uint32_t vertex, index;
            float time, previous;
        };
        const Layout base = {(uint32_t)(vertex_bytes / sizeof(Gpu_vertex)), (uint32_t)used_indices, wind_time, previous_wind_time};
        // A frame of resident strips may have no dynamic input to cycle
        // the terrain targets. Cycle them at the compute write instead.
        if (!vertex_bytes)
            grow(vertex_buffer, vertex_capacity, terrain.vertices * sizeof(Gpu_vertex), SDL_GPU_BUFFERUSAGE_VERTEX | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE);
        if (!index_bytes)
            grow(index_buffer, index_capacity, terrain.indices * 4, SDL_GPU_BUFFERUSAGE_INDEX | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE);
        const SDL_GPUStorageBufferReadWriteBinding targets[] = {{vertex_buffer, !vertex_bytes}, {index_buffer, !index_bytes}};
        SDL_GPUComputePass* compute = SDL_BeginGPUComputePass(buffer, nullptr, 0, targets, 2);
        SDL_BindGPUComputePipeline(compute, terrain_pipeline);
        SDL_BindGPUComputeStorageBuffers(compute, 0, &terrain_buffer, 1);
        SDL_PushGPUComputeUniformData(buffer, 0, &base, sizeof(base));
        SDL_DispatchGPUCompute(compute, (uint32_t)terrain.patches.size(), 1, 1);
        SDL_EndGPUComputePass(compute);
        for (Command& command : commands)
            if (command.generated)
            {
                command.first_vertex = base.vertex;
                const uint32_t end = command.first_index + command.index_count;
                const uint32_t first = terrain.patches[command.first_index].index;
                command.index_count = (end == terrain.patches.size() ? terrain.indices : terrain.patches[end].index) - first;
                command.first_index = base.index + first;
            }
    }
}

// SDL's Direct3D 12 code gives a command buffer room for 2048 samplers. Past that it writes outside its memory or leaves
// tables pointing at the old ones, which hangs the graphics device, so a long picture is handed over in parts.
constexpr uint32_t most_samplers = 1900;
uint32_t samplers_written = 0;

bool samplers_fit(uint32_t count)
{
    return samplers_written + count <= most_samplers;
}

// Between passes only.
void hand_over(SDL_GPUCommandBuffer*& buffer)
{
    if (!SDL_SubmitGPUCommandBuffer(buffer))
        failed("submitting part of a frame");
    buffer = SDL_AcquireGPUCommandBuffer(device);
    if (!buffer)
        failed("starting a command buffer");
    samplers_written = 0;
}

SDL_GPURenderPass* begin_pass(SDL_GPUCommandBuffer* buffer, const Gpu_draw& draw, const Command* clear, bool start)
{
    SDL_GPUColorTargetInfo targets[5] = {};
    SDL_GPUColorTargetInfo& colour = targets[0];
    colour.texture = draw.target->handle;
    colour.load_op = SDL_GPU_LOADOP_LOAD;
    colour.store_op = SDL_GPU_STOREOP_STORE;
    if (const Deferred* deferred = draw.deferred)
    {
        const Gpu_texture* surfaces[] = {deferred->albedo, deferred->light, deferred->specular, deferred->geometry[deferred->current], deferred->motion};
        for (size_t i = 0; i < std::size(surfaces); ++i)
        {
            targets[i] = {};
            targets[i].texture = surfaces[i]->handle;
            targets[i].load_op = start ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
            targets[i].store_op = SDL_GPU_STOREOP_STORE;
        }
    }
    SDL_GPUDepthStencilTargetInfo depth = {};
    if (draw.depth)
    {
        depth.texture = draw.depth->handle;
        depth.load_op = depth.stencil_load_op = SDL_GPU_LOADOP_LOAD;
        depth.store_op = depth.stencil_store_op = SDL_GPU_STOREOP_STORE;
    }
    if (clear && (clear->clear_flags & 1))
    {
        const uint32_t argb = clear->clear_colour;
        colour.load_op = SDL_GPU_LOADOP_CLEAR;
        auto channel = [&](int shift)
        {
            return ((argb >> shift) & 0xff) / 255.0f;
        };
        colour.clear_color = {channel(16), channel(8), channel(0), (argb >> 24) / 255.0f};
    }
    if (clear && (clear->clear_flags & 2))
    {
        depth.load_op = SDL_GPU_LOADOP_CLEAR;
        depth.clear_depth = clear->clear_depth;
    }
    if (clear && (clear->clear_flags & 4))
    {
        depth.stencil_load_op = SDL_GPU_LOADOP_CLEAR;
        depth.clear_stencil = (Uint8)clear->clear_stencil;
    }
    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(buffer, targets, draw.deferred ? 5 : 1, draw.depth ? &depth : nullptr);
    if (!pass)
        failed("starting a render pass");
    return pass;
}

SDL_GPUGraphicsPipeline* screen_pipeline(SDL_GPUShader* fragment, SDL_GPUTextureFormat format, bool add, bool over = false)
{
    SDL_GPUColorTargetDescription target = {};
    target.format = format;
    target.blend_state.enable_blend = add || over;
    target.blend_state.src_color_blendfactor = target.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
    target.blend_state.src_alpha_blendfactor = target.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
    if (over)
    {
        target.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        target.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
    }
    target.blend_state.color_blend_op = target.blend_state.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
    SDL_GPUGraphicsPipelineCreateInfo info = {};
    info.vertex_shader = screen_vertex;
    info.fragment_shader = fragment;
    info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    info.target_info.color_target_descriptions = &target;
    info.target_info.num_color_targets = 1;
    SDL_GPUGraphicsPipeline* pipeline = SDL_CreateGPUGraphicsPipeline(device, &info);
    if (!pipeline)
        failed("creating a screen pipeline");
    return pipeline;
}

// Draws one triangle over `target`, or over `place` in it with black around.
template<typename Uniforms = float[4]>
void draw_screen(SDL_GPUCommandBuffer* buffer, SDL_GPUGraphicsPipeline* pipeline, SDL_GPUTexture* target, bool keep, std::initializer_list<SDL_GPUTexture*> sources, const Uniforms& settings, const uint32_t* place = nullptr)
{
    SDL_GPUColorTargetInfo colour = {};
    colour.texture = target;
    colour.load_op = keep ? SDL_GPU_LOADOP_LOAD : SDL_GPU_LOADOP_CLEAR;
    colour.clear_color = {0, 0, 0, 1};
    colour.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(buffer, &colour, 1, nullptr);
    if (!pass)
        failed("starting a screen pass");
    SDL_BindGPUGraphicsPipeline(pass, pipeline);
    if (place)
    {
        const SDL_GPUViewport viewport = {(float)place[0], (float)place[1], (float)place[2], (float)place[3], 0, 1};
        SDL_SetGPUViewport(pass, &viewport);
    }
    std::vector<SDL_GPUTextureSamplerBinding> bindings;
    for (SDL_GPUTexture* source : sources)
        bindings.push_back({source, bindings.size() < 2 ? smooth : exact});
    SDL_BindGPUFragmentSamplers(pass, 0, bindings.data(), (Uint32)bindings.size());
    SDL_PushGPUFragmentUniformData(buffer, 0, &settings, sizeof(settings));
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
}

float chosen_view();
uint64_t pictures_shown = 0;

// The finished world: bloom from what is brighter than white, then the tone map.
void run_resolve(SDL_GPUCommandBuffer* buffer, const Gpu_texture& screen)
{
    Deferred& deferred = *screen.deferred;
    SDL_GPUTexture* result = nullptr;
    if (deferred.upscaler && deferred.done && !deferred.upscaler->failed)
        result = deferred.upscaler->resolve(buffer, screen.scene->handle, deferred.geometry[deferred.current]->handle, deferred.motion->handle,
                                            deferred.projection, deferred.previous_projection, deferred.previous_from_view, !deferred.followed);
    SDL_GPUTexture* scene = result ? result : screen.scene->handle;
    const bool hdr = game->options.hdr;
    auto finish = [&](SDL_GPUTexture* glow)
    {
        // The motion and depth buffers are at render resolution. The upscaler's
        // output is already unjittered, linear and at display resolution.
        const float tone[4] = {hdr ? window_headroom.load() : 1.f, hdr ? 0.05f : 0.f, result ? 1.f : 0.f, hdr ? 0.f : 1.f};
        if (game->options.motion_blur)
        {
            const uint64_t now = SDL_GetTicksNS();
            const float seconds = float(now - deferred.blur_time) * 1e-9f;
            deferred.blur_time = now;
            if (deferred.done && deferred.followed && seconds > 0 && seconds < 0.1f && !chosen_view() && (!deferred.upscaler || result))
            {
                const float w = float(deferred.motion->width), h = float(deferred.motion->height);
                // Hold exposure at 1/120 s across frame rates and limit extrapolation.
                struct
                {
                    float tone[4], output[4], render[4], projection[4], previous_projection[4], previous_from_view[16];
                } settings = {{}, {float(screen.width), float(screen.height), std::min(1.5f, 1.f / (120 * seconds)), 0},
                              {w, h, deferred.jitter[0], deferred.jitter[1]}, {}, {}, {}};
                std::copy_n(tone, 4, settings.tone);
                std::copy_n(deferred.projection, 4, settings.projection);
                std::copy_n(deferred.previous_projection, 4, settings.previous_projection);
                std::copy_n(deferred.previous_from_view, 16, settings.previous_from_view);
                settings.previous_projection[2] += 2 * deferred.jitter_delta[0] / w;
                settings.previous_projection[3] -= 2 * deferred.jitter_delta[1] / h;
                draw_screen(buffer, blur_resolve[hdr], screen.handle, false,
                            {scene, glow, deferred.geometry[deferred.current]->handle, deferred.motion->handle}, settings);
                return;
            }
        }
        draw_screen(buffer, hdr ? tone_map : sdr_resolve, screen.handle, false, {scene, glow}, tone);
    };
    if (!hdr)
    {
        finish(scene);
        return;
    }
    const Gpu_texture* from = screen.scene;
    for (const Gpu_texture* to : screen.bloom)
    {
        const float settings[4] = {1.0f / from->width, 1.0f / from->height, from == screen.scene ? 1.0f : 0.0f, 0};
        draw_screen(buffer, bloom_down, to->handle, false, {from->handle}, settings);
        from = to;
    }
    for (size_t i = std::size(screen.bloom) - 1; i > 0; --i)
    {
        from = screen.bloom[i];
        const float settings[4] = {1.0f / from->width, 1.0f / from->height, 0, 0};
        draw_screen(buffer, bloom_up, screen.bloom[i - 1]->handle, true, {from->handle}, settings);
    }
    finish(screen.bloom[0]->handle);
}

SDL_GPUTexture* world_texture(SDL_GPUTextureFormat format, uint32_t width, uint32_t height, SDL_GPUTextureUsageFlags usage = SDL_GPU_TEXTUREUSAGE_SAMPLER)
{
    SDL_GPUTextureCreateInfo info = {};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = format;
    info.usage = usage;
    info.width = width;
    info.height = height;
    info.layer_count_or_depth = info.num_levels = 1;
    SDL_GPUTexture* texture = SDL_CreateGPUTexture(device, &info);
    if (!texture)
        failed("creating a frame generation picture");
    return texture;
}

// Keeps the resolved world for frame generation, before the HUD is drawn over it.
void keep_world(SDL_GPUCommandBuffer* buffer, const Gpu_texture& screen)
{
    const Deferred& deferred = *screen.deferred;
    if (!frame_generation::active() || !deferred.upscaler || !deferred.done || deferred.upscaler->failed)
        return;
    const Upscaler::Inputs inputs = deferred.upscaler->inputs();
    const uint32_t width = deferred.upscaler->width, height = deferred.upscaler->height;
    World_picture& world = drawn_world;
    frame_generation::Frame& frame = world.frame;
    if (!world.plain || world.width != screen.width || world.height != screen.height || world.wide != game->options.hdr || frame.width != width || frame.height != height)
    {
        for (SDL_GPUTexture* old : {world.plain, world.depth, world.motion})
            if (old)
                SDL_ReleaseGPUTexture(device, old);
        world.wide = game->options.hdr;
        world.width = screen.width;
        world.height = screen.height;
        world.plain = world_texture(world.wide ? wide_format : SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, screen.width, screen.height);
        world.depth = world_texture(SDL_GPU_TEXTUREFORMAT_R32_FLOAT, width, height);
        world.motion = world_texture(SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT, width, height);
    }
    SDL_GPUCopyPass* pass = SDL_BeginGPUCopyPass(buffer);
    const auto copy = [&](SDL_GPUTexture* source, SDL_GPUTexture* target, uint32_t w, uint32_t h)
    {
        const SDL_GPUTextureLocation from = {source, 0, 0, 0, 0, 0}, to = {target, 0, 0, 0, 0, 0};
        SDL_CopyGPUTextureToTexture(pass, &from, &to, w, h, 1, false);
    };
    copy(screen.handle, world.plain, screen.width, screen.height);
    copy(inputs.depth, world.depth, width, height);
    copy(inputs.motion, world.motion, width, height);
    SDL_EndGPUCopyPass(pass);

    // The game measures in centimetres, the vendors in metres. Near and far match upscale_prepare.hlsl.
    frame = {};
    frame.width = width;
    frame.height = height;
    frame.milliseconds = inputs.milliseconds;
    frame.reset = !deferred.followed;
    const float size[2] = {(float)width, -(float)height};
    float now[4], before[4]; // the projections without their jitter
    for (int i = 0; i < 2; ++i)
    {
        frame.jitter[i] = deferred.jitter[i];
        now[i] = deferred.projection[i];
        now[i + 2] = deferred.projection[i + 2] - 2 * deferred.jitter[i] / size[i];
        before[i] = deferred.previous_projection[i];
        before[i + 2] = deferred.previous_projection[i + 2] - 2 * (deferred.jitter[i] - deferred.jitter_delta[i]) / size[i];
    }
    const float depth_scale = frame.far_plane / (frame.far_plane - frame.near_plane), depth_offset = -frame.near_plane * depth_scale;
    const float to_clip[16] = {now[0], 0, 0, 0, 0, now[1], 0, 0, now[2], now[3], depth_scale, 1, 0, 0, depth_offset, 0};
    const float to_old_clip[16] = {before[0], 0, 0, 0, 0, before[1], 0, 0, before[2], before[3], depth_scale, 1, 0, 0, depth_offset, 0};
    const float from_clip[16] = {1 / now[0], 0, 0, 0, 0, 1 / now[1], 0, 0, 0, 0, 0, 1 / depth_offset, -now[2] / now[0], -now[3] / now[1], 1, -depth_scale / depth_offset};
    std::copy_n(to_clip, 16, frame.view_to_clip);
    if (frame.reset)
    {
        for (int i = 0; i < 4; ++i)
            frame.clip_to_previous_clip[i * 5] = 1;
    }
    else
    {
        const auto multiply = [](const float* a, const float* b, float* out)
        {
            for (int i = 0; i < 16; ++i)
                for (int j = 0; j < 4; ++j)
                    out[i] += a[i / 4 * 4 + j] * b[j * 4 + i % 4];
        };
        float change[16], to_old_view[16] = {};
        std::copy_n(deferred.previous_from_view, 16, change);
        for (int i = 12; i < 15; ++i)
            change[i] *= 0.01f;
        multiply(from_clip, change, to_old_view);
        multiply(to_old_view, to_old_clip, frame.clip_to_previous_clip);
    }
    frame.field_of_view = 2 * std::atan(1 / std::abs(now[1]));
    frame.aspect = std::abs(now[1] / now[0]);
    if (deferred.camera.known)
    {
        for (int i = 0; i < 3; ++i)
        {
            frame.position[i] = deferred.camera.position[i] * 0.01f;
            frame.right[i] = deferred.camera.axes[0][i];
            frame.up[i] = deferred.camera.axes[1][i];
            frame.forward[i] = deferred.camera.axes[2][i];
        }
    }
    world.ready = true;
}

SDL_GPUComputePipeline* compute_pipeline(const void* dxil, size_t dxil_size, const void* spirv, size_t spirv_size, uint32_t sources, uint32_t targets, bool buffers = false, uint32_t threads_x = 8, uint32_t threads_y = 8)
{
    const bool direct3d = (SDL_GetGPUShaderFormats(device) & SDL_GPU_SHADERFORMAT_DXIL) != 0;
    SDL_GPUComputePipelineCreateInfo info = {};
    info.code = static_cast<const Uint8*>(direct3d ? dxil : spirv);
    info.code_size = direct3d ? dxil_size : spirv_size;
    info.format = direct3d ? SDL_GPU_SHADERFORMAT_DXIL : SDL_GPU_SHADERFORMAT_SPIRV;
    info.entrypoint = "main";
    if (buffers)
    {
        info.num_readonly_storage_buffers = sources;
        info.num_readwrite_storage_buffers = targets;
    }
    else
    {
        info.num_samplers = sources;
        info.num_readwrite_storage_textures = targets;
    }
    info.num_uniform_buffers = 1;
    info.threadcount_x = threads_x;
    info.threadcount_y = threads_y;
    info.threadcount_z = 1;
    SDL_GPUComputePipeline* pipeline = SDL_CreateGPUComputePipeline(device, &info);
    if (!pipeline && !buffers)
        failed("creating a compute pipeline");
    return pipeline;
}

void run_compute(SDL_GPUCommandBuffer* buffer, SDL_GPUComputePipeline* pipeline, const std::vector<SDL_GPUStorageTextureReadWriteBinding>& targets, std::initializer_list<SDL_GPUTexture*> sources, const Occlusion_settings& settings)
{
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(buffer, targets.data(), (Uint32)targets.size(), nullptr, 0);
    if (!pass)
        failed("starting a compute pass");
    SDL_BindGPUComputePipeline(pass, pipeline);
    std::vector<SDL_GPUTextureSamplerBinding> bindings;
    for (SDL_GPUTexture* source : sources)
        bindings.push_back({source, exact});
    SDL_BindGPUComputeSamplers(pass, 0, bindings.data(), (Uint32)bindings.size());
    SDL_PushGPUComputeUniformData(buffer, 0, &settings, sizeof(settings));
    SDL_DispatchGPUCompute(pass, (settings.size[0] + 7) / 8, (settings.size[1] + 7) / 8, 1);
    SDL_EndGPUComputePass(pass);
}

// CORTAO: see shaders/ambient_occlusion.hlsli for the passes.
SDL_GPUTexture* run_occlusion(SDL_GPUCommandBuffer* buffer, const Deferred& deferred)
{
    const Occlusion& occlusion = *deferred.occlusion;
    auto whole = [](const Gpu_texture* texture, uint32_t level = 0)
    {
        SDL_GPUStorageTextureReadWriteBinding binding = {};
        binding.texture = texture->handle;
        binding.mip_level = level;
        return binding;
    };
    Occlusion_settings settings = occlusion.settings;
    const uint32_t now = deferred.current, before = now ^ 1;
    SDL_GPUTexture* geometry = deferred.geometry[now]->handle;
    std::vector<SDL_GPUStorageTextureReadWriteBinding> levels;
    for (uint32_t level = 0; level < 8; ++level)
        levels.push_back(whole(occlusion.packed, level));
    run_compute(buffer, occlusion_prepass, levels, {geometry}, settings);
    run_compute(buffer, occlusion_main, {whole(occlusion.raw)}, {geometry, occlusion.packed->handle, blue_noise, occluders}, settings);
    run_compute(buffer, occlusion_temporal, {whole(occlusion.visibility[now]), whole(occlusion.meta[now])}, {geometry, deferred.geometry[before]->handle, occlusion.raw->handle, occlusion.visibility[before]->handle, occlusion.meta[before]->handle}, settings);
    const Gpu_texture* from = occlusion.visibility[now];
    for (uint32_t i = 0; i < 3; ++i)
    {
        settings.step_size = 1u << i;
        settings.final_pass = i == 2;
        const Gpu_texture* to = occlusion.smoothed[i & 1];
        run_compute(buffer, occlusion_denoise, {whole(to)}, {geometry, from->handle, occlusion.meta[now]->handle}, settings);
        from = to;
    }
    return from->handle;
}

SDL_GPUGraphicsPipeline* shadow_pipeline(bool masked)
{
    SDL_GPUGraphicsPipeline*& pipeline = shadow_depth[masked];
    if (pipeline)
        return pipeline;
    const SDL_GPUVertexBufferDescription streams[] =
    {
        {0, sizeof(Gpu_vertex), SDL_GPU_VERTEXINPUTRATE_VERTEX, 0},
        {1, 16 * sizeof(float), SDL_GPU_VERTEXINPUTRATE_INSTANCE, 0},
    };
    const SDL_GPUVertexAttribute attributes[] =
    {
        {0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, offsetof(Gpu_vertex, position)},
        {4, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, offsetof(Gpu_vertex, uv[0])},
        {8, 1, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, 0},
        {9, 1, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, 16},
        {10, 1, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, 32},
        {11, 1, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, 48},
    };
    SDL_GPUGraphicsPipelineCreateInfo info = {};
    info.vertex_shader = shadow_vertex;
    info.fragment_shader = masked ? shadow_fragment : shadow_opaque;
    info.vertex_input_state = {streams, (Uint32)std::size(streams), attributes, (Uint32)std::size(attributes)};
    info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    // Camera winding would drop thin walls, leaves and the far side of vehicles.
    info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    info.rasterizer_state.enable_depth_bias = true;
    info.rasterizer_state.depth_bias_slope_factor = 0.8f;
    info.depth_stencil_state.enable_depth_test = info.depth_stencil_state.enable_depth_write = true;
    info.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_LESS;
    info.target_info.has_depth_stencil_target = true;
    info.target_info.depth_stencil_format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
    pipeline = SDL_CreateGPUGraphicsPipeline(device, &info);
    if (!pipeline)
        failed("creating a shadow pipeline");
    return pipeline;
}

// Project the current (already skinned) model bounds onto each light-space axis.
// Test only the sides of the tile, never camera depth or the viewer's frustum.
// Compute-generated vertices can extend beyond the original mesh.
// Every light-space axis is a row of dot products with the centre and the half extents of the bounds.
uint32_t shadow_tiles(const float* view, const float* minimum, const float* maximum, const Shadow_settings& shadow)
{
    // Include the widest filter footprint at the smaller local tile resolution.
    constexpr float margin = 16.0f * 4 / shadow_size;
    const __m128 rows[4] = {_mm_loadu_ps(view), _mm_loadu_ps(view + 4), _mm_loadu_ps(view + 8), _mm_loadu_ps(view + 12)};
    const __m128 half = _mm_set1_ps(0.5f), sign = _mm_set1_ps(-0.0f);
    // The box in the view: its centre and its three half edges.
    __m128 centre = rows[3], edges[3];
    for (int i = 0; i < 3; ++i)
    {
        centre = _mm_add_ps(centre, _mm_mul_ps(rows[i], _mm_mul_ps(half, _mm_set1_ps(minimum[i] + maximum[i]))));
        edges[i] = _mm_mul_ps(rows[i], _mm_mul_ps(half, _mm_set1_ps(maximum[i] - minimum[i])));
    }
    uint32_t tiles = 0;
    for (uint32_t map = 0; map < shadow_cascades; ++map)
    {
        const float* m = shadow.maps[map];
        const __m128 into[4] = {_mm_loadu_ps(m), _mm_loadu_ps(m + 4), _mm_loadu_ps(m + 8), _mm_loadu_ps(m + 12)};
        auto turn = [&](__m128 v)
        {
            return _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(v, v, 0x00), into[0]), _mm_mul_ps(_mm_shuffle_ps(v, v, 0x55), into[1])), _mm_mul_ps(_mm_shuffle_ps(v, v, 0xaa), into[2]));
        };
        const __m128 middle = _mm_add_ps(turn(centre), into[3]);
        __m128 reach = _mm_andnot_ps(sign, turn(edges[0]));
        reach = _mm_add_ps(reach, _mm_andnot_ps(sign, turn(edges[1])));
        reach = _mm_add_ps(reach, _mm_andnot_ps(sign, turn(edges[2])));
        const __m128 off = _mm_andnot_ps(sign, middle);
        // Outside when its nearest side is past the edge of the tile, across or up.
        if (_mm_movemask_ps(_mm_cmpgt_ps(_mm_sub_ps(off, reach), _mm_set1_ps(1 + margin))) & 3)
            continue;
        tiles |= 1u << map;
        if (map + 1 == shadow_cascades)
            break;
        // A surface looks into the first map that holds it, and only blends into the next one from 0.85 of the way to its edge
        // (shadow.hlsli). What casts well inside of that is never looked up in the larger maps. Leave room for the filter there.
        const float inner = 0.84f - 36.0f * 2 / shadow_size * shadow.texels[map + 1] / shadow.texels[map];
        const __m128 farthest = _mm_add_ps(off, reach);
        const __m128 depth_low = _mm_sub_ps(middle, reach), depth_high = _mm_add_ps(middle, reach);
        if (!(_mm_movemask_ps(_mm_cmpge_ps(farthest, _mm_set1_ps(inner))) & 3) && (_mm_movemask_ps(_mm_cmpgt_ps(depth_low, _mm_setzero_ps())) & 4) && (_mm_movemask_ps(_mm_cmplt_ps(depth_high, _mm_set1_ps(1))) & 4))
            break;
    }
    return tiles;
}

// Bind one pair of buffers per contiguous set of draws from the same pack.
// Ordinary D3D8 draws and generated terrain still use the frame's buffers.
const Gpu_mesh_buffers* buffers_of(const Command& command)
{
    return command.mesh ? command.mesh->buffers : command.cached && !command.generated ? &strips.buffers : nullptr;
}

void bind_geometry(SDL_GPURenderPass* pass, const Gpu_mesh_buffers*& bound, const Gpu_mesh_buffers* buffers)
{
    if (buffers == bound)
        return;
    const SDL_GPUBufferBinding vertices = {buffers ? buffers->vertices : vertex_buffer, 0};
    const SDL_GPUBufferBinding indices = {buffers ? buffers->indices : index_buffer, 0};
    SDL_BindGPUVertexBuffers(pass, 0, &vertices, 1);
    SDL_BindGPUIndexBuffer(pass, &indices, SDL_GPU_INDEXELEMENTSIZE_32BIT);
    bound = buffers;
}

void prepare_shadows()
{
    if (!shadow_map)
    {
        SDL_GPUTextureCreateInfo info = {};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
        info.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        // The last column holds four half-resolution cascades for nearby casters
        // on the camera's side of the building shell.
        info.width = shadow_size * (shadow_cascades + 1);
        info.height = shadow_size;
        info.layer_count_or_depth = 1;
        info.num_levels = 1;
        shadow_map = SDL_CreateGPUTexture(device, &info);
        if (!shadow_map)
            failed("creating the shadow maps");
        shadow_pipeline(false);
        shadow_pipeline(true);
    }
}

uint32_t source_bucket(uint32_t vertices, const float* first)
{
    uint32_t bits[3];
    std::memcpy(bits, first, sizeof(bits));
    return (((bits[0] * 31 + bits[1]) * 31 + bits[2]) * 31 + vertices) * 2654435761u >> 20;
}

float dot3(const float* a, const float* b)
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

// Finds the objects of the level that the picture does not hold. An object that it holds is drawn whole, and casts from there
// with its generated or replaced surface.
void find_hidden_casters(const Deferred& deferred)
{
    hidden_casters.clear();
    if (level_geometry.empty() || !deferred.camera.known || (!deferred.shadow.light[3] && !deferred.aether))
        return;
    static std::array<uint32_t, 4096> buckets;
    static std::vector<std::pair<uint32_t, uint32_t>> chain; // command, next
    buckets.fill(0);
    chain.clear();
    for (uint32_t i = 0; i < commands.size(); ++i)
    {
        const Gpu_draw& draw = commands[i].draw;
        if (commands[i].clear || commands[i].light || commands[i].resolve || !draw.source_vertices)
            continue;
        uint32_t& bucket = buckets[source_bucket(draw.source_vertices, draw.source_first)];
        chain.push_back({i, bucket});
        bucket = (uint32_t)chain.size();
    }
    const Camera_view& camera = deferred.camera;
    for (size_t first = 0, last; first < level_geometry.size(); first = last)
    {
        const Gpu_occluder& object = level_geometry[first];
        float view[16] = {};
        for (int row = 0; row < 4; ++row)
        {
            for (int axis = 0; axis < 3; ++axis)
            {
                for (int k = 0; k < 3; ++k)
                    view[row * 4 + axis] += (object.world[row][k] - (row == 3 ? camera.position[k] : 0)) * camera.axes[axis][k];
            }
        }
        view[15] = 1;
        bool drawn = false;
        for (last = first; last < level_geometry.size() && level_geometry[last].object == object.object; ++last)
        {
            const Gpu_occluder& part = level_geometry[last];
            for (uint32_t at = drawn ? 0 : buckets[source_bucket(part.vertices, part.first)]; at && !drawn; at = chain[at - 1].second)
            {
                const Gpu_draw& draw = commands[chain[at - 1].first].draw;
                if (draw.source_vertices != part.vertices || std::memcmp(draw.source_first, part.first, sizeof(part.first)))
                    continue;
                // RenderD3D draws some layers a thousandth nearer the camera, to keep them on what is behind them.
                const float* seen = draw.vertex.world_view;
                const float away = dot3(view + 12, view + 12), nearer = away > 1 ? std::clamp(dot3(seen + 12, view + 12) / away, 0.998f, 1.0f) : 1;
                drawn = true;
                for (int i = 0; i < 16; ++i)
                    drawn = drawn && std::abs(seen[i] - view[i] * (i >= 12 && i < 15 ? nearer : 1)) < (i < 12 ? 0.002f : 0.5f);
            }
        }
        for (size_t i = first; i < last && !drawn; ++i)
        {
            const Gpu_occluder& part = level_geometry[i];
            if (!part.mesh || !part.mesh->buffers)
                continue;
            const Cut* cut = nullptr;
            if (part.see_through)
            {
                const auto known = cuts.find(shape_of(part.vertices, part.first));
                if (known == cuts.end() || !known->second.casts)
                    continue;
                cut = &known->second;
            }
            hidden_casters.push_back({part.mesh, cut, part.emission, part.object});
            std::copy_n(view, 16, hidden_casters.back().view);
        }
    }
}

void add_hidden_casters(const Deferred& deferred)
{
    for (const Hidden_caster& hidden : hidden_casters)
    {
        const Gpu_mesh& mesh = *hidden.mesh;
        uint32_t tiles = shadow_tiles(hidden.view, mesh.low, mesh.high, deferred.shadow);
        if (!tiles)
            continue;
        float diagonal = 0;
        for (int i = 0; i < 3; ++i)
        {
            const float length = mesh.high[i] - mesh.low[i];
            diagonal += (hidden.view[4 * i] * hidden.view[4 * i] + hidden.view[4 * i + 1] * hidden.view[4 * i + 1] + hidden.view[4 * i + 2] * hidden.view[4 * i + 2]) * length * length;
        }
        if (diagonal < 650 * 650 && (!hidden.cut || hidden.cut->solid))
            tiles |= tiles << shadow_cascades;
        Caster& caster = casters.emplace_back();
        caster = {mesh.buffers, hidden.view, mesh.first_vertex, mesh.first_index, (uint32_t)mesh.indices.size(), tiles, {}, 0};
        if (hidden.cut && hidden.cut->texture)
        {
            caster.source = {hidden.cut->texture->handle, hidden.cut->sampler};
            caster.cut = hidden.cut->least;
        }
    }
}

// Aether's rays meet them too: a roof keeps the sky out, whether the camera sees it or not.
void trace_hidden_casters(const Deferred& deferred)
{
    if (!deferred.aether || hidden_casters.empty())
        return;
    if (tracing.valid())
        finish_triangles();
    constexpr float reach = 6000;
    for (const Hidden_caster& hidden : hidden_casters)
    {
        if (hidden.cut)
            continue;
        const Gpu_mesh& mesh = *hidden.mesh;
        float distance = 0, radius = 0;
        for (int axis = 0; axis < 3; ++axis)
        {
            float centre = hidden.view[12 + axis];
            for (int k = 0; k < 3; ++k)
                centre += hidden.view[k * 4 + axis] * (mesh.low[k] + mesh.high[k]) * 0.5f;
            distance += centre * centre;
            radius += (mesh.high[axis] - mesh.low[axis]) * (mesh.high[axis] - mesh.low[axis]) * 0.25f;
        }
        if (std::sqrt(distance) - std::sqrt(radius) > reach)
            continue;
        Trace_draw& trace = trace_draws.emplace_back();
        trace = {};
        trace.scene = deferred.aether.get();
        trace.mesh = &mesh;
        std::copy_n(hidden.view, 16, trace.view);
        trace.colour = 0xff888888;
        trace.properties = trace_properties(204, hidden.object);
        trace.emission = hidden.emission;
        trace.indices = (uint32_t)mesh.indices.size();
        trace.vertices = (uint32_t)mesh.positions.size();
    }
}

// Draws the solid world recorded so far into the shadow maps.
float least_alpha(const Gpu_draw& draw, bool leaves)
{
    return std::max(draw.fragment.test[1], leaves ? 128u : 1u) / 255.0f;
}

void learn_cut(const Gpu_draw& draw, bool solid, bool leaves)
{
    const auto found = cuts.find(shape_of(draw.source_vertices, draw.source_first));
    if (found == cuts.end() || found->second.casts)
        return;
    // The engine can draw a part in several layers, of which one casts.
    Cut& cut = found->second;
    cuts_unknown -= !cut.known;
    cut = {true, solid || leaves, solid};
    if (cut.casts && draw.textures[0] && (leaves || draw.fragment.test[0]))
    {
        cut.texture = draw.textures[0];
        cut.sampler = sampler_of(draw.samplers[0]);
        cut.least = least_alpha(draw, leaves);
    }
}

void run_shadows(SDL_GPUCommandBuffer*& buffer, const Deferred& deferred)
{
    SDL_GPUDepthStencilTargetInfo depth = {};
    depth.texture = shadow_map;
    depth.clear_depth = 1;
    depth.load_op = SDL_GPU_LOADOP_CLEAR;
    depth.store_op = SDL_GPU_STOREOP_STORE;
    depth.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
    depth.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
    SDL_GPURenderPass* pass = nullptr;
    SDL_GPUGraphicsPipeline* bound = nullptr;
    const Gpu_mesh_buffers* geometry = nullptr;
    const Caster* previous_mask = nullptr;
    auto start = [&](uint32_t map, bool local)
    {
        // Each tile has a disjoint viewport and scissor on the same
        // depth target. Only a command buffer handover needs a new pass.
        if (!pass)
        {
            pass = SDL_BeginGPURenderPass(buffer, nullptr, 0, &depth);
            if (!pass)
                failed("starting the shadow pass");
            depth.load_op = SDL_GPU_LOADOP_LOAD;
            const SDL_GPUBufferBinding streams[] = {{vertex_buffer, 0}, {caster_views, 0}}, indices = {index_buffer, 0};
            SDL_BindGPUVertexBuffers(pass, 0, streams, 2);
            SDL_BindGPUIndexBuffer(pass, &indices, SDL_GPU_INDEXELEMENTSIZE_32BIT);
            bound = nullptr;
            geometry = nullptr;
            previous_mask = nullptr;
        }
        const int side = local ? shadow_size / 2 : shadow_size;
        const int left = local ? shadow_size * shadow_cascades + (map % 2) * side : map * side;
        const int top = local ? (map / 2) * side : 0;
        const SDL_GPUViewport viewport = {(float)left, (float)top, (float)side, (float)side, 0, 1};
        const SDL_Rect inside = {left, top, side, side};
        SDL_SetGPUViewport(pass, &viewport);
        SDL_SetGPUScissor(pass, &inside);
        SDL_PushGPUVertexUniformData(buffer, 0, deferred.shadow.maps[map], 16 * sizeof(float));
    };
    // A full tile and its smaller local tile use exactly the same
    // projection. Classify each draw once and share the bounds test.
    casters.clear();
    bool lit = false;
    for (const Command& command : commands)
    {
        const Gpu_draw& draw = command.draw;
        if (command.light)
            lit = draw.deferred == &deferred;
        const bool solid = draw.deferred == &deferred && draw.pipeline.surface == surface_finished;
        // Leaves are blended and drawn after the solid world, but still hide what is behind them.
        // A blended grass verge is a ground transition. Only the blades
        // have a silhouette above the road.
        const bool leaves = lit && draw.fragment.scene[2] == surface_over && draw.pipeline.depth_write && !draw.grass;
        if (cuts_unknown && draw.source_vertices && (lit || draw.deferred == &deferred) && !command.mesh && !(command.generated && draw.grass) && !command.clear && !command.light && !command.resolve && command.index_count)
            learn_cut(draw, solid, leaves);
        if (command.clear || command.light || command.resolve || !command.index_count || (!solid && !leaves))
            continue;
        const float* view = draw.vertex.world_view;
        // Falling snow and rain is made in front of the camera and moves along with it.
        static constexpr float of_camera[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        if (leaves && std::equal(view, view + 16, of_camera))
            continue;
        const bool test = command.bounded && !command.generated && !view[3] && !view[7] && !view[11] && view[15] == 1;
        uint32_t tiles = test ? shadow_tiles(view, command.low, command.high, deferred.shadow) : (1u << shadow_cascades) - 1;
        if (!tiles)
            continue;
        if (solid && !command.generated && command.compact) // by size alone, as for those that the picture does not hold
            tiles |= tiles << shadow_cascades;
        Caster& caster = casters.emplace_back();
        caster = {buffers_of(command), view, command.first_vertex, command.first_index, command.index_count, tiles, {}, 0};
        if (draw.textures[0] && (leaves || draw.fragment.test[0]))
        {
            caster.source = {draw.textures[0]->handle, sampler_of(draw.samplers[0])};
            caster.cut = least_alpha(draw, leaves);
        }
    }
    add_hidden_casters(deferred);
    // Depth alone does not mind the order. Put together what shares its geometry and texture, so that the processor
    // hands over a list for each group and tile in place of thousands of draws.
    auto group = [](const Caster& caster) { return std::tuple(caster.source.texture, caster.source.sampler, caster.cut, caster.buffers); };
    std::vector<uint32_t>& order = caster_order;
    order.resize(casters.size());
    std::iota(order.begin(), order.end(), 0u);
    std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return group(casters[a]) < group(casters[b]); });
    struct Run
    {
        const Caster* caster;
        uint32_t tile, first, count;
    };
    static std::vector<Run> runs;
    static std::vector<SDL_GPUIndexedIndirectDrawCommand> draws;
    runs.clear();
    draws.clear();
    for (uint32_t tile = 0; tile < shadow_cascades * 2; ++tile)
    {
        for (const uint32_t index : order)
        {
            const Caster& caster = casters[index];
            if (!(caster.tiles & (1u << tile)))
                continue;
            if (runs.empty() || runs.back().tile != tile || group(*runs.back().caster) != group(caster))
                runs.push_back({&caster, tile, (uint32_t)draws.size(), 0});
            draws.push_back({caster.index_count, 1, caster.first_index, (Sint32)caster.first_vertex, index});
            ++runs.back().count;
        }
    }
    const uint32_t view_bytes = (uint32_t)(casters.size() * 16 * sizeof(float)), draw_bytes = (uint32_t)(draws.size() * sizeof(draws[0]));
    if (!draws.empty())
    {
        grow(caster_views, caster_views_capacity, view_bytes, SDL_GPU_BUFFERUSAGE_VERTEX);
        grow(caster_draws, caster_draws_capacity, draw_bytes, SDL_GPU_BUFFERUSAGE_INDIRECT);
        if (!caster_upload || caster_upload_capacity < view_bytes + draw_bytes)
        {
            if (caster_upload)
                SDL_ReleaseGPUTransferBuffer(device, caster_upload);
            caster_upload_capacity = std::max(caster_upload_capacity * 2, std::max(view_bytes + draw_bytes, 1u << 20));
            const SDL_GPUTransferBufferCreateInfo info = {SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, caster_upload_capacity, 0};
            caster_upload = SDL_CreateGPUTransferBuffer(device, &info);
        }
        uint8_t* bytes = caster_upload ? static_cast<uint8_t*>(SDL_MapGPUTransferBuffer(device, caster_upload, true)) : nullptr;
        if (!bytes)
            failed("creating an upload buffer");
        for (size_t i = 0; i < casters.size(); ++i)
            std::memcpy(bytes + i * 16 * sizeof(float), casters[i].view, 16 * sizeof(float));
        std::memcpy(bytes + view_bytes, draws.data(), draw_bytes);
        SDL_UnmapGPUTransferBuffer(device, caster_upload);
        SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(buffer);
        const SDL_GPUTransferBufferLocation from[] = {{caster_upload, 0}, {caster_upload, view_bytes}};
        const SDL_GPUBufferRegion to[] = {{caster_views, 0, view_bytes}, {caster_draws, 0, draw_bytes}};
        for (int i = 0; i < 2; ++i)
            SDL_UploadToGPUBuffer(copy, &from[i], &to[i], true);
        SDL_EndGPUCopyPass(copy);
    }
    for (uint32_t tile = 0, at = 0; tile < shadow_cascades * 2; ++tile)
    {
        const bool local = tile >= shadow_cascades;
        const uint32_t map = tile % shadow_cascades;
        start(map, local);
        for (; at < runs.size() && runs[at].tile == tile; ++at)
        {
            const Caster& caster = *runs[at].caster;
            const bool masked = caster.source.texture != nullptr;
            const bool bind_mask = masked && (!previous_mask ||
                previous_mask->source.texture != caster.source.texture ||
                previous_mask->source.sampler != caster.source.sampler);
            if (bind_mask && !samplers_fit(1))
            {
                SDL_EndGPURenderPass(pass);
                pass = nullptr;
                hand_over(buffer);
                start(map, local);
            }
            bind_geometry(pass, geometry, caster.buffers);
            SDL_GPUGraphicsPipeline* pipeline = shadow_pipeline(masked);
            if (bound != pipeline)
            {
                SDL_BindGPUGraphicsPipeline(pass, pipeline);
                bound = pipeline;
            }
            if (bind_mask)
            {
                ++samplers_written;
                SDL_BindGPUFragmentSamplers(pass, 0, &caster.source, 1);
            }
            if (masked && (!previous_mask || previous_mask->cut != caster.cut))
            {
                const float cut[4] = {caster.cut};
                SDL_PushGPUFragmentUniformData(buffer, 0, cut, sizeof(cut));
            }
            previous_mask = masked ? &caster : nullptr;
            SDL_DrawGPUIndexedPrimitivesIndirect(pass, caster_draws, runs[at].first * (uint32_t)sizeof(draws[0]), runs[at].count);
        }
    }
    SDL_EndGPURenderPass(pass);
}

// Bend Studio's screen-space shadows, using the directional light and projection of this view.
// The depth buffer for this pass is 10 / view Z. A directional light projects to depth zero.
bool run_screen_shadows(SDL_GPUCommandBuffer* buffer, const Deferred& deferred)
{
    Gpu_texture& mask = *deferred.screen_shadow;
    const float* d = deferred.shadow.light;
    const float* p = deferred.projection;
    float projection[4] = {-d[0] * p[0] - d[2] * p[2], -d[1] * p[1] - d[2] * p[3], 0, -d[2]};
    if (!std::isfinite(projection[0]) || !std::isfinite(projection[1]) || !std::isfinite(projection[3]))
        return false;
    // Bound the vanishing point at grazing angles, where float coordinates lose subpixel precision.
    const float limit = std::max(std::abs(projection[0]) * mask.width, std::abs(projection[1]) * mask.height) / 2000000.0f;
    if (std::abs(projection[3]) < limit)
        projection[3] = std::copysign(limit, projection[3]);

    int size[2] = {(int)mask.width, (int)mask.height}, origin[2] = {};
    const auto list = Bend::BuildDispatchList(projection, size, origin, size);
    if (!list.DispatchCount)
        return false;

    // Parts of a wave may lie beyond the viewport. Leave uncovered pixels fully lit.
    SDL_GPUColorTargetInfo clear = {};
    clear.texture = mask.handle;
    clear.clear_color = {1, 1, 1, 1};
    clear.load_op = SDL_GPU_LOADOP_CLEAR;
    clear.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass* reset = SDL_BeginGPURenderPass(buffer, &clear, 1, nullptr);
    if (!reset)
        failed("clearing screen-space shadows");
    SDL_EndGPURenderPass(reset);

    SDL_GPUStorageTextureReadWriteBinding output = {};
    output.texture = mask.handle;
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(buffer, &output, 1, nullptr, 0);
    if (!pass)
        failed("starting screen-space shadows");
    SDL_BindGPUComputePipeline(pass, screen_shadow_pipeline);
    const SDL_GPUTextureSamplerBinding input = {deferred.geometry[deferred.current]->handle, exact};
    SDL_BindGPUComputeSamplers(pass, 0, &input, 1);
    struct
    {
        float light[4];
        int offset[2], dimensions[2];
    } settings = {{}, {}, {size[0], size[1]}};
    std::copy_n(list.LightCoordinate_Shader, 4, settings.light);
    for (int i = 0; i < list.DispatchCount; ++i)
    {
        const auto& dispatch = list.Dispatch[i];
        std::copy_n(dispatch.WaveOffset_Shader, 2, settings.offset);
        SDL_PushGPUComputeUniformData(buffer, 0, &settings, sizeof(settings));
        SDL_DispatchGPUCompute(pass, dispatch.WaveCount[0], dispatch.WaveCount[1], dispatch.WaveCount[2]);
    }
    SDL_EndGPUComputePass(pass);
    return true;
}

// HM2_VIEW=texture|light|specular|normal|depth|occlusion|shadow|local_shadow|screen_shadow|gi|motion|direct_shadow|material|sunlight|scattered|mirrored
// shows that part of the surfaces instead of the lit world. Several, with commas between, take turns, eight pictures each.
float chosen_view()
{
    static const std::vector<float> views = []
    {
        const char* text = SDL_getenv("HM2_VIEW");
        const char* names[] = {"lit", "texture", "light", "specular", "normal", "depth", "occlusion", "shadow", "local_shadow", "screen_shadow", "gi", "motion", "direct_shadow", "material", "sunlight", "scattered", "mirrored"};
        std::vector<float> chosen;
        std::string_view left = text ? text : "";
        while (!left.empty())
        {
            const size_t end = std::min(left.find(','), left.size());
            for (size_t i = 0; i < std::size(names); ++i)
            {
                if (left.substr(0, end) == names[i])
                    chosen.push_back((float)i);
            }
            left.remove_prefix(std::min(end + 1, left.size()));
        }
        return chosen;
    }();
    return views.empty() ? 0.0f : views[pictures_shown / 8 % views.size()];
}

// Lights the surfaces into the target: see shaders/light_world.hlsl.
void run_light(SDL_GPUCommandBuffer*& buffer, Deferred& deferred, const Gpu_texture& target)
{
    const uint32_t size = (uint32_t)(deferred.surfaces.size() * sizeof(Gpu_surface));
    SDL_GPUTransferBuffer* transfer = deferred.surface_upload;
    void* bytes = SDL_MapGPUTransferBuffer(device, transfer, true);
    if (!bytes)
        failed("creating an upload buffer");
    std::memcpy(bytes, deferred.surfaces.data(), size);
    SDL_UnmapGPUTransferBuffer(device, transfer);
    SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(buffer);
    const SDL_GPUTransferBufferLocation from = {transfer, 0};
    const SDL_GPUBufferRegion to = {deferred.surface_buffer, 0, size};
    SDL_UploadToGPUBuffer(copy, &from, &to, true);
    SDL_EndGPUCopyPass(copy);

    SDL_GPUTexture* occlusion = deferred.occlusion ? run_occlusion(buffer, deferred) : blank->handle;
    const bool shadowed = deferred.shadow.light[3] != 0;
    if (shadowed)
        run_shadows(buffer, deferred);
    if (!samplers_fit(25))
        hand_over(buffer);
    samplers_written += 25;
    finish_triangles();
    const bool indirect = deferred.aether && deferred.aether->render(buffer, deferred.geometry[deferred.current]->handle,
        deferred.geometry[deferred.current ^ 1]->handle, deferred.albedo->handle, deferred.light->handle,
        deferred.motion ? deferred.motion->handle : nullptr, deferred.indirect->handle, deferred.projection,
        deferred.camera, active_light().direction, active_light().strength, active_light().around, deferred.history_generation);
    const bool contact = shadowed && deferred.screen_shadow && run_screen_shadows(buffer, deferred);
    const bool volume = shadowed && deferred.scattering && chosen_view() == 0;
    const float* p = deferred.projection;
    struct
    {
        float world[12];
        Shadow_settings shadow;
    } const settings = {{p[0], p[1], p[2], p[3], (float)target.width, (float)target.height, deferred.occlusion ? 1.0f : 0.0f, game->options.hdr ? 1.0f : 0.0f,
                         chosen_view(), contact ? 1.0f : 0.0f, indirect ? 1.0f : 0.0f, volume ? 1.0f : 0.0f}, deferred.shadow};
    if (volume)
    {
        // Glacier draws the sky into the colour target before solid geometry
        // goes to the G-buffer. Measure it now, before lighting and overlays.
        const auto sky = deferred.sky[deferred.sky_index]->handle;
        const auto previous = deferred.sky[deferred.sky_index ^ 1]->handle;
        // Sample the rendered solar halo only around the projected world sun.
        const auto& light = deferred.shadow.light;
        const float z = std::min(-0.001f, light[2]);
        struct
        {
            uint32_t size[2], history, visible;
            float centre[2], scale[2];
        } sky_settings = {{target.width, target.height}, deferred.sky_valid && deferred.sky_scene == deferred.scene, light[2] < 0,
                          {p[0] * light[0] / z + p[2], p[1] * light[1] / z + p[3]}, {1 / p[0], 1 / p[1]}};
        SDL_GPUStorageTextureReadWriteBinding result = {};
        result.texture = sky;
        SDL_GPUComputePass* measure = SDL_BeginGPUComputePass(buffer, &result, 1, nullptr, 0);
        if (!measure)
            failed("measuring the sky");
        SDL_BindGPUComputePipeline(measure, sky_pipeline);
        const SDL_GPUTextureSamplerBinding samples[] = {{target.handle, exact}, {deferred.geometry[deferred.current]->handle, exact}, {previous, exact}};
        SDL_BindGPUComputeSamplers(measure, 0, samples, 3);
        SDL_PushGPUComputeUniformData(buffer, 0, &sky_settings, sizeof(sky_settings));
        SDL_DispatchGPUCompute(measure, 1, 1, 1);
        SDL_EndGPUComputePass(measure);
        deferred.sky_scene = deferred.scene;
        deferred.sky_valid = true;
        deferred.sky_index ^= 1;

        const Gpu_texture& air = *deferred.scattering;
        SDL_GPUStorageTextureReadWriteBinding output = {};
        output.texture = air.handle;
        SDL_GPUComputePass* trace = SDL_BeginGPUComputePass(buffer, &output, 1, nullptr, 0);
        if (!trace)
            failed("starting volumetric lighting");
        SDL_BindGPUComputePipeline(trace, scattering_pipeline);
        const SDL_GPUTextureSamplerBinding inputs[] = {{deferred.geometry[deferred.current]->handle, exact}, {shadow_map, exact}, {sky, exact}};
        SDL_BindGPUComputeSamplers(trace, 0, inputs, 3);
        SDL_PushGPUComputeUniformData(buffer, 0, &settings, sizeof(settings));
        SDL_DispatchGPUCompute(trace, (air.width + 7) / 8, (air.height + 7) / 8, 1);
        SDL_EndGPUComputePass(trace);
    }
    SDL_GPUColorTargetInfo colour = {};
    colour.texture = target.handle;
    colour.load_op = SDL_GPU_LOADOP_LOAD;
    colour.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(buffer, &colour, 1, nullptr);
    if (!pass)
        failed("starting the lighting pass");
    SDL_BindGPUGraphicsPipeline(pass, light_world[game->options.hdr][volume]);
    const SDL_GPUTextureSamplerBinding sources[] = {{deferred.albedo->handle, exact}, {deferred.light->handle, exact}, {chosen_view() == 11 ? deferred.motion->handle : deferred.specular->handle, exact}, {deferred.geometry[deferred.current]->handle, exact}, {occlusion, exact}, {shadowed ? shadow_map : blank->handle, exact}, {contact ? deferred.screen_shadow->handle : blank->handle, exact}, {indirect ? deferred.indirect->handle : blank->handle, exact}, {volume ? deferred.scattering->handle : blank->handle, exact}};
    SDL_BindGPUFragmentSamplers(pass, 0, sources, (Uint32)std::size(sources));
    SDL_BindGPUFragmentStorageBuffers(pass, 0, &deferred.surface_buffer, 1);
    SDL_PushGPUFragmentUniformData(buffer, 0, &settings, sizeof(settings));
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
}

void run_commands(SDL_GPUCommandBuffer*& buffer)
{
    SDL_GPURenderPass* pass = nullptr;
    const Gpu_texture* target = nullptr;
    const Gpu_texture* depth = nullptr;
    const Deferred* deferred = nullptr;
    SDL_GPUGraphicsPipeline* bound = nullptr;
    const Gpu_mesh_buffers* geometry = nullptr;
    SDL_GPUSampler* fallback = sampler_of({});
    const Gpu_draw* previous = nullptr;
    SDL_GPUTextureSamplerBinding last_bindings[8] = {};
    const Shadow_settings none = {};
    bool packed_stream = false;
    const Shadow_settings* shadow = &none;
    SDL_PushGPUFragmentUniformData(buffer, 1, shadow, sizeof(*shadow));
    for (const Command& command : commands)
    {
        const Gpu_draw& draw = command.draw;
        if (command.resolve || command.light)
        {
            if (pass)
                SDL_EndGPURenderPass(pass);
            pass = nullptr;
            // Count complete SDL sampler tables, including PSO changes.
            // Before shadows, AO consumes 1 + 4 + 5 + 3*3. Resolve uses
            // 3 for upscaler preparation, 9 for bloom and up to 4 for
            // motion blur. run_light reserves its own post-shadow tables.
            constexpr uint32_t pass_samplers = 32;
            if (!samplers_fit(pass_samplers))
                hand_over(buffer);
            samplers_written += pass_samplers;
            if (command.light)
            {
                run_light(buffer, *draw.deferred, *draw.target);
                shadow = &draw.deferred->shadow;
                SDL_PushGPUFragmentUniformData(buffer, 1, shadow, sizeof(*shadow));
            }
            else
            {
                run_resolve(buffer, *draw.target);
                keep_world(buffer, *draw.target);
            }
            continue;
        }
        // The shadow light, for physical materials.
        if (draw.deferred && shadow != &draw.deferred->shadow)
        {
            shadow = &draw.deferred->shadow;
            SDL_PushGPUFragmentUniformData(buffer, 1, shadow, sizeof(*shadow));
        }
        if (!samplers_fit(8))
        {
            if (pass)
                SDL_EndGPURenderPass(pass);
            pass = nullptr;
            hand_over(buffer);
            SDL_PushGPUFragmentUniformData(buffer, 1, shadow, sizeof(*shadow));
        }
        if (!pass || command.clear || draw.target != target || draw.depth != depth || draw.deferred != deferred || command.start)
        {
            if (pass)
                SDL_EndGPURenderPass(pass);
            pass = begin_pass(buffer, draw, command.clear ? &command : nullptr, command.start);
            target = draw.target;
            depth = draw.depth;
            deferred = draw.deferred;
            bound = nullptr;
            geometry = nullptr;
            packed_stream = false;
            previous = nullptr;
            if (vertex_buffer && index_buffer)
            {
                const SDL_GPUBufferBinding vertices = {vertex_buffer, 0}, indices = {index_buffer, 0};
                SDL_BindGPUVertexBuffers(pass, 0, &vertices, 1);
                SDL_BindGPUIndexBuffer(pass, &indices, SDL_GPU_INDEXELEMENTSIZE_32BIT);
            }
        }
        if (command.clear || !command.index_count)
            continue;
        SDL_GPUGraphicsPipeline* pipeline = previous && !std::memcmp(&previous->pipeline, &draw.pipeline, sizeof(draw.pipeline))
            ? bound : pipeline_of(draw.pipeline);
        if (pipeline != bound)
        {
            SDL_BindGPUGraphicsPipeline(pass, pipeline);
            bound = pipeline;
            previous = nullptr;
        }
        bind_geometry(pass, geometry, buffers_of(command));
        // Mixed batches share the upload ring. A packed draw starts at
        // its own byte offset, even if the previous draw had a different
        // stride. Use base instance zero on every backend.
        const bool packed = draw.pipeline.billboard != 0;
        const auto* particles = draw.pipeline.billboard == 2 ? &particle_runs[command.first_vertex] : nullptr;
        if (packed || packed_stream)
        {
            if (!geometry)
            {
                const uint32_t offset = particles ? particles->offset : command.first_vertex;
                const SDL_GPUBufferBinding vertices = {vertex_buffer, packed ? billboard_base * billboard_stride + offset : 0};
                SDL_BindGPUVertexBuffers(pass, 0, &vertices, 1);
            }
            packed_stream = packed;
        }
        const SDL_GPUViewport viewport = {draw.viewport[0], draw.viewport[1], draw.viewport[2], draw.viewport[3], draw.viewport[4], draw.viewport[5]};
        if (!previous || std::memcmp(draw.viewport, previous->viewport, sizeof(draw.viewport)))
            SDL_SetGPUViewport(pass, &viewport);
        if (!previous || draw.stencil_reference != previous->stencil_reference)
            SDL_SetGPUStencilReference(pass, (Uint8)draw.stencil_reference);
        SDL_GPUTextureSamplerBinding bindings[8];
        const bool same_sampling = previous && !std::memcmp(previous->samplers, draw.samplers, sizeof(draw.samplers));
        for (int i = 0; i < 4; ++i)
        {
            auto* sampler = same_sampling ? last_bindings[i].sampler : sampler_of(draw.samplers[i]);
            bindings[i] = {(draw.textures[i] ? draw.textures[i] : blank)->handle, sampler};
        }
        bindings[4] = {draw.fragment.scene[2] == surface_over && shadow_map ? shadow_map : blank->handle, fallback};
        // The forward shadow lookup and the solid material pass are mutually exclusive.
        if (draw.fragment.scene[1] & 2)
            bindings[4] = {draw.textures[0]->parallax->handle, bindings[0].sampler};
        bindings[5] = {(draw.fragment.scene[1] & 1 ? draw.textures[0]->material : blank)->handle, bindings[0].sampler};
        bindings[6] = {(draw.fragment.scene[1] & 4 ? draw.textures[0]->properties : blank)->handle, bindings[0].sampler};
        bindings[7] = {(draw.deferred ? draw.deferred->geometry[draw.deferred->current ^ 1] : blank)->handle, exact};
        // SDL's D3D12 backend writes a new sampler table on a changed
        // texture, sampler or pipeline. Reuse it only within the same pass
        // and pipeline, where no other code touches these bindings.
        if (!previous || std::memcmp(bindings, last_bindings, sizeof(bindings)))
        {
            SDL_BindGPUFragmentSamplers(pass, 0, bindings, 8);
            samplers_written += 8;
            std::memcpy(last_bindings, bindings, sizeof(bindings));
        }
        constexpr uint32_t vertex_bytes = offsetof(Gpu_vertex_uniforms, lighting);
        if (!previous || std::memcmp(&draw.vertex, &previous->vertex, vertex_bytes))
            SDL_PushGPUVertexUniformData(buffer, 0, &draw.vertex, vertex_bytes);
        // Material and light data stay constant across many meshes. Both
        // stages read the same block, independently of changes to UVs or pose.
        const auto& lighting = draw.vertex.lighting;
        if (!previous || std::memcmp(&lighting, &previous->vertex.lighting, sizeof(lighting)))
        {
            SDL_PushGPUVertexUniformData(buffer, 1, &lighting, sizeof(lighting));
            SDL_PushGPUFragmentUniformData(buffer, 2, &lighting, sizeof(lighting));
        }
        if (!previous || std::memcmp(&draw.fragment, &previous->fragment, sizeof(draw.fragment)))
            SDL_PushGPUFragmentUniformData(buffer, 0, &draw.fragment, sizeof(draw.fragment));
        previous = &draw;
        if (particles)
            SDL_PushGPUVertexUniformData(buffer, 2, &particles->uniforms, sizeof(Particle_uniforms));
        SDL_DrawGPUIndexedPrimitives(pass, command.index_count, particles ? particles->count : 1, command.first_index,
                                     packed ? 0 : (Sint32)command.first_vertex, 0);
    }
    if (pass)
        SDL_EndGPURenderPass(pass);
}

// Records the tone mapping of the world into the picture. What follows is drawn over it in display values.
void resolve_scene(Gpu_texture* screen)
{
    Command command;
    command.resolve = true;
    command.draw.target = screen;
    command.draw.textures[0] = screen->scene;
    screen->pending = screen->scene->pending = true;
    screen->resolved = true;
    commands.push_back(command);
}

// The interface is blended over everything without depth, from one texture times the vertex colour. The sky has no
// depth either, but takes its texture times two like the rest of the world.
bool interface_draw(const Gpu_draw& draw)
{
    const Gpu_pipeline_state& state = draw.pipeline;
    const bool over = !state.depth_test || (!state.depth_write && state.depth_function == 8);
    return over && state.blend && state.source == 5 && (state.destination == 6 || state.destination == 2) && draw.fragment.test[2] == 1 && draw.fragment.colour[0][0] == 4;
}

// The matrix from this picture's view space to the last one's, as row vectors: undo `now`, then apply `before`.
void view_change(const float* now, const float* before, float* change)
{
    float inverse[16] = {};
    const float* m = now;
    const float determinant = m[0] * (m[5] * m[10] - m[6] * m[9]) - m[1] * (m[4] * m[10] - m[6] * m[8]) + m[2] * (m[4] * m[9] - m[5] * m[8]);
    const float scale = determinant ? 1 / determinant : 0;
    for (int row = 0; row < 3; ++row)
    {
        for (int column = 0; column < 3; ++column)
        {
            const int a = (column + 1) % 3, b = (column + 2) % 3, c = (row + 1) % 3, d = (row + 2) % 3;
            inverse[row * 4 + column] = (m[a * 4 + c] * m[b * 4 + d] - m[a * 4 + d] * m[b * 4 + c]) * scale;
        }
    }
    for (int column = 0; column < 3; ++column)
        inverse[12 + column] = -(m[12] * inverse[column] + m[13] * inverse[4 + column] + m[14] * inverse[8 + column]);
    inverse[15] = 1;
    for (int row = 0; row < 4; ++row)
    {
        for (int column = 0; column < 4; ++column)
        {
            change[row * 4 + column] = 0;
            for (int i = 0; i < 4; ++i)
                change[row * 4 + column] += inverse[row * 4 + i] * before[i * 4 + column];
        }
    }
}

// Transform current view coordinates into the previous camera's basis. Subtract the
// camera positions before projecting to keep small movements precise far from the origin.
bool find_camera_change(const Deferred& deferred, float* change)
{
    const Camera_view& now = deferred.camera;
    const Camera_view& before = deferred.previous_camera;
    if (now.known && before.known)
    {
        for (int i = 0; i < 3; ++i)
        {
            for (int j = 0; j < 3; ++j)
                change[i * 4 + j] = dot3(now.axes[i], before.axes[j]);
            for (int j = 0; j < 3; ++j)
                change[12 + i] += (now.position[j] - before.position[j]) * before.axes[i][j];
        }
        change[15] = 1;
        return true;
    }

    // Without a camera node, estimate the common motion of stationary objects.
    std::vector<std::array<float, 16>> changes;
    std::vector<bool> used(deferred.previous_solids.size());
    for (const Solid& solid : deferred.solids)
    {
        for (size_t i = 0; i < used.size(); ++i)
        {
            const Solid& previous = deferred.previous_solids[i];
            if (used[i] || std::memcmp(&solid, &previous, offsetof(Solid, matrix)) != 0)
                continue;
            used[i] = true;
            view_change(solid.matrix, previous.matrix, changes.emplace_back().data());
            break;
        }
    }
    int most = 0;
    for (const std::array<float, 16>& one : changes)
    {
        int agreeing = 0;
        for (const std::array<float, 16>& other : changes)
        {
            bool same = true;
            for (int i = 0; i < 16 && same; ++i)
                same = std::fabs(one[i] - other[i]) < (i < 12 ? 0.0005f : 0.5f);
            agreeing += same;
        }
        if (agreeing > most)
        {
            most = agreeing;
            std::copy(one.begin(), one.end(), change);
        }
    }
    return most > 0;
}

void normalise3(float* a)
{
    const float length = std::sqrt(dot3(a, a));
    for (int i = 0; i < 3 && length > 0; ++i)
        a[i] /= length;
}

// The directional light the shadows follow, in the world. It is chosen once in a level and then stays: the level's own light,
// which is the same on every character and comes last on each, or, in a level without one, the last on the first character
// seen. The other lights on a character are lamps near it, and turn as it walks.
void choose_shadow_light(const Deferred& deferred, const Camera_view& camera)
{
    Shadow_light& light = shadow_light;
    if (light.shared)
        return;
    std::vector<const Gpu_lighting*> characters; // each different set of lights
    for (const Command& command : commands)
    {
        const Gpu_lighting& lighting = command.draw.vertex.lighting;
        if (command.clear || command.light || command.resolve || command.draw.deferred != &deferred || !lighting.use[0] || !lighting.use[1])
            continue;
        const size_t size = lighting.use[1] * sizeof(Gpu_light);
        if (std::none_of(characters.begin(), characters.end(), [&](const Gpu_lighting* other) { return other->use[1] == lighting.use[1] && !std::memcmp(other->lights, lighting.lights, size); }))
            characters.push_back(&lighting);
    }
    const Gpu_light* chosen = nullptr;
    for (const Gpu_lighting* character : characters)
    {
        for (uint32_t i = 0; i < character->use[1]; ++i)
        {
            const Gpu_light& one = character->lights[i];
            if (one.position[3] != 3)
                continue;
            const bool shared = std::any_of(characters.begin(), characters.end(), [&](const Gpu_lighting* other)
            {
                return other != character && std::any_of(other->lights, other->lights + other->use[1], [&](const Gpu_light& two) { return two.position[3] == 3 && !std::memcmp(one.diffuse, two.diffuse, 12) && dot3(one.direction, two.direction) > 0.999999f; });
            });
            if (!shared && (light.shared || light.known || character != characters.front()))
                continue;
            chosen = &one;
            light.shared = shared;
        }
    }
    if (!chosen)
        return;
    for (int i = 0; i < 3; ++i)
        light.direction[i] = chosen->direction[0] * camera.axes[0][i] + chosen->direction[1] * camera.axes[1][i] + chosen->direction[2] * camera.axes[2][i];
    normalise3(light.direction);
    // Some levels put a light with negative colours here, to shade the side the sun falls on; that says nothing of the sun.
    auto linear = [](const float* colour) { return std::pow(std::max({colour[0], colour[1], colour[2], 0.0f}), 2.2f); };
    const float strength = linear(chosen->diffuse);
    const bool sun = strength > 0.01f;
    light.strength = sun ? strength : 1;
    light.around = sun ? std::max(linear(chosen->ambient), strength * 0.2f) : 0.25f;
    light.known = true;
    log_line("Shadows follow %s light along %.2f %.2f %.2f, strength %.2f, around it %.2f", light.shared ? "the level's" : "a character's", light.direction[0], light.direction[1], light.direction[2], light.strength, light.around);
}

// Cascaded shadow maps. The view, from the camera to as far as it sees, is cut into slices that grow with distance, and each
// map covers one of them whole. A map is laid around a sphere, whose size does not change as the camera turns.
void place_shadows(Deferred& deferred)
{
    deferred.shadow = {};
    // The inventory may already be drawing its weapon with a different camera.
    // Project the sun in the same view that produced these world surfaces.
    const Camera_view& camera = deferred.camera;
    if (!camera.known)
        return;
    if (!game->options.shadows)
        choose_shadow_light(deferred, camera);
    if (!game->options.shadows && !shadow_light.known)
        normalise3(shadow_light.direction);
    // The world's axes across the light, so that the maps never turn; then all of it as the viewer sees it.
    const float* d = active_light().direction;
    const float off[3] = {std::fabs(d[0]) < 0.7f ? 1.0f : 0.0f, std::fabs(d[0]) < 0.7f ? 0.0f : 1.0f, 0};
    float right[3];
    for (int i = 0; i < 3; ++i)
        right[i] = off[i] - d[i] * dot3(off, d);
    normalise3(right);
    float z[3], x[3], origin[3];
    for (int i = 0; i < 3; ++i)
    {
        z[i] = dot3(d, camera.axes[i]);
        x[i] = dot3(right, camera.axes[i]);
        origin[i] = -dot3(camera.position, camera.axes[i]);
    }
    const float y[3] = {z[1] * x[2] - z[2] * x[1], z[2] * x[0] - z[0] * x[2], z[0] * x[1] - z[1] * x[0]};
    const float farthest = deferred.farthest ? deferred.farthest : 100000;
    const float across = (1 + std::fabs(deferred.projection[2])) / deferred.projection[0], up = (1 + std::fabs(deferred.projection[3])) / deferred.projection[1];
    const float spread = across * across + up * up;
    const float growth = std::pow(farthest / 180, 1.0f / shadow_cascades);
    float slice_start = 0;
    for (uint32_t map = 0; map < shadow_cascades; ++map)
    {
        const float slice_end = 180 * std::pow(growth, map + 1.0f), sum = slice_start + slice_end, length = slice_end - slice_start;
        const bool wide = spread >= length / sum;
        const float ahead = wide ? slice_end : 0.5f * sum * (1 + spread);
        const float radius = wide ? slice_end * std::sqrt(spread) : 0.5f * std::sqrt(length * length + 2 * (slice_end * slice_end + slice_start * slice_start) * spread + sum * sum * spread * spread);
        slice_start = slice_end;
        const float reach = std::ceil(radius * 1.04f), texel = 2 * reach / shadow_size, depth = 2 * (reach + 30000);
        const float centre[3] = {0, 0, ahead};
        const float from_origin[3] = {centre[0] - origin[0], centre[1] - origin[1], centre[2] - origin[2]};
        // Whole texels of the world, so that edges stay still while the camera moves.
        const float middle_x = dot3(origin, x) + std::floor(dot3(from_origin, x) / texel) * texel;
        const float middle_y = dot3(origin, y) + std::floor(dot3(from_origin, y) / texel) * texel;
        float* m = deferred.shadow.maps[map];
        for (int i = 0; i < 3; ++i)
        {
            m[i * 4] = x[i] / reach;
            m[i * 4 + 1] = y[i] / reach;
            m[i * 4 + 2] = z[i] / depth;
        }
        m[12] = -middle_x / reach;
        m[13] = -middle_y / reach;
        m[14] = 0.5f - dot3(centre, z) / depth;
        m[15] = 1;
        deferred.shadow.texels[map] = texel;
    }
    std::copy(z, z + 3, deferred.shadow.light);
    deferred.shadow.sun[0] = active_light().strength;
    deferred.shadow.sun[1] = active_light().around;
    for (int i = 0; i < 3; ++i)
        deferred.shadow.up[i] = camera.axes[i][1];
    deferred.shadow.light[3] = game->options.shadows ? 1.0f : 0.0f; // materials use the direction either way
}

// Leaves, grass and layers of ground, blended over the lit world, take the shadows themselves.
void shadow_over(Gpu_draw& draw, const Deferred& deferred)
{
    const Gpu_pipeline_state& state = draw.pipeline;
    if (deferred.shadow.light[3] && state.blend && state.source == 5 && state.destination == 6 && draw.fragment.fog[3] != 4 && !draw.emission)
        draw.fragment.scene[2] = surface_over;
}

// Records the lighting of the solid world drawn so far, then what was held back.
void light_surfaces(Deferred& deferred, Gpu_texture* target)
{
    find_hidden_casters(deferred);
    trace_hidden_casters(deferred);
    // Opaque input is complete. Start building the ray scene while the
    // camera, cascades and remaining overlays are still being prepared.
    start_triangles();
    float change[16] = {};
    const bool followed = !deferred.previous_poses.empty() && (deferred.occlusion || deferred.upscaler || game->options.motion_blur) && find_camera_change(deferred, change);
    deferred.followed = followed;
    std::copy_n(change, 16, deferred.previous_from_view);
    place_shadows(deferred);
    if (Occlusion* occlusion = deferred.occlusion)
    {
        Occlusion_settings& settings = occlusion->settings;
        settings.reset = !occlusion->history || !followed;
        std::copy(change, change + 16, settings.previous_from_view);
        std::copy(deferred.projection, deferred.projection + 4, settings.projection);
        std::copy(deferred.previous_projection, deferred.previous_projection + 4, settings.previous_projection);
        settings.size[0] = target->width;
        settings.size[1] = target->height;
        settings.frame = occlusion->frame++;
        settings.radius = occlusion_radius;
    }
    Command command;
    command.light = true;
    command.draw.target = target;
    command.draw.deferred = &deferred;
    target->pending = true;
    commands.push_back(command);
    deferred.done = true;
    for (Command& one : held)
    {
        shadow_over(one.draw, deferred);
        commands.push_back(one);
    }
    held.clear();
    held_over = nullptr;
}

// The projection over the whole target, wherever the viewport lies in it, with the half pixel fixed_vertex.hlsl adds, which
// is one of the game's pixels.
void whole_projection(const Gpu_draw& draw, const Gpu_texture* target, float* whole)
{
    const float width = (float)target->width, height = (float)target->height;
    const float* projection = draw.vertex.projection;
    const float* view = draw.viewport;
    const float pixel[2] = {view[2] / draw.vertex.viewport[2], view[3] / draw.vertex.viewport[3]};
    whole[0] = projection[0] * view[2] / width;
    whole[1] = projection[5] * view[3] / height;
    whole[2] = (projection[8] * view[2] + view[0] * 2 + view[2] + pixel[0]) / width - 1;
    whole[3] = 1 + (projection[9] * view[3] - view[1] * 2 - view[3] - pixel[1]) / height;
}

// The game lays a character's shadow on the ground by the place of each point in view space. What leaves the middle of that
// picture where it is runs along the light. Levels that light nothing directly still show their sun this way.
void follow_painted_shadow(const Gpu_draw& draw)
{
    const Camera_view camera = camera_view();
    const float* m = draw.vertex.texture_transform[0];
    const uint32_t* coordinates = draw.vertex.coordinates[0];
    if (!camera.known || coordinates[1] != 2 || coordinates[2] != 3 || !coordinates[3])
        return;
    float a[3], b[3];
    for (int i = 0; i < 3; ++i)
    {
        a[i] = m[i * 4] - 0.5f * m[i * 4 + 2];
        b[i] = m[i * 4 + 1] - 0.5f * m[i * 4 + 2];
    }
    float along[3] = {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
    normalise3(along);
    // The picture's third number grows away from the light.
    const float sign = along[0] * m[2] + along[1] * m[6] + along[2] * m[10] < 0 ? -1.0f : 1.0f;
    for (int i = 0; i < 3; ++i)
        shadow_light.direction[i] = sign * (along[0] * camera.axes[0][i] + along[1] * camera.axes[1][i] + along[2] * camera.axes[2][i]);
    shadow_light.known = true;
    log_line("Shadows follow the game's own shadows along %.2f %.2f %.2f", shadow_light.direction[0], shadow_light.direction[1], shadow_light.direction[2]);
}

// How a solid draw is taken apart. Nearly everything is one texture times the vertex colour.
Surface_kind surface_kind(const Gpu_draw& draw)
{
    const Gpu_fragment_uniforms& fragment = draw.fragment;
    const uint32_t* colour = fragment.colour[0];
    auto from_vertex = [](uint32_t argument) { return argument == 0 || argument == 1; }; // current starts as the vertex colour
    const bool product = colour[0] >= 4 && colour[0] <= 6 && ((colour[1] == 2 && from_vertex(colour[2])) || (colour[2] == 2 && from_vertex(colour[1])));
    if (fragment.test[2] != 1 || !product || !fragment.result[0][1] || fragment.result[0][0] == 5)
        return surface_finished;
    const Gpu_lighting& lighting = draw.vertex.lighting;
    if (!lighting.use[0] || !game->options.hdr)
        return surface_split; // the vertex stage lights it, as in the original
    // Light has to scale with the vertex colour, so that shadows can be blended into that.
    const float* emissive = lighting.material_emissive;
    const bool scales = lighting.sources[0] == 1 && lighting.sources[2] == 1 && lighting.sources[3] == 0 && lighting.sources[1] == 0 && !emissive[0] && !emissive[1] && !emissive[2];
    return scales ? surface_lit : surface_finished;
}

// Whether a solid draw is lit as a physical material. It has to be one texture times light, so that the two can be told apart.
bool physical(const Gpu_draw& draw, Surface_kind kind)
{
    return !draw.emission && (kind == surface_split || kind == surface_lit) && draw.textures[0] && draw.textures[0]->material;
}

// Draws arrive sorted by material. Match the instance as well as the shape:
// a switched-off fixture can share its model with one that is on.
void match_lamp(Gpu_draw& draw, bool prelit)
{
    if (!draw.source_vertices || fixture_parts.empty())
        return;
    const auto [first, last] = fixture_parts.equal_range(shape_of(draw.source_vertices, draw.source_first));
    if (first == last)
        return;
    const Camera_view camera = camera_view();
    const float* view = draw.vertex.world_view + 12;
    for (auto it = first; it != last; ++it)
    {
        const Gpu_occluder& part = *it->second;
        float delta[3];
        for (int axis = 0; axis < 3; ++axis)
            delta[axis] = part.world[3][axis] - camera.position[axis];
        bool matches = camera.known;
        for (int axis = 0; axis < 3; ++axis)
            matches = matches && std::abs(dot3(delta, camera.axes[axis]) - view[axis]) < 1.0f;
        if (matches)
        {
            draw.fixture = part.object;
            if (prelit)
                draw.emission = part.emission;
            return;
        }
    }
}

// The number of the draw's surface in this picture's table, or -1 if that is full.
int surface_index(const Gpu_draw& draw, Surface_kind kind, std::vector<Gpu_surface>& surfaces)
{
    Gpu_surface surface;
    std::memset(&surface, 0, sizeof(surface));
    std::copy(draw.fragment.fog_colour, draw.fragment.fog_colour + 4, surface.fog_colour);
    std::copy(draw.fragment.fog, draw.fragment.fog + 4, surface.fog);
    if (kind == surface_lit)
    {
        surface.use[0] = 1;
        surface.lighting = draw.vertex.lighting;
    }
    else if (draw.vertex.lighting.use[0] && game->options.aether_gi)
        surface.lighting = draw.vertex.lighting; // its lamps, apart from the fill that Aether replaces
    surface.use[1] = physical(draw, kind) ? 1 : 0;
    surface.use[2] = draw.vertex.lighting.use[0];
    surface.use[3] = kind == surface_grass ? 1 : kind == surface_finished ? 2 :
                     draw.stock_cypress ? 3 : draw.thin_leaves ? 4 : draw.emission ? 5 : 0;
    for (size_t i = surfaces.size(); i > 0; --i)
    {
        if (std::memcmp(&surfaces[i - 1], &surface, sizeof(surface)) == 0)
            return (int)i - 1;
    }
    if (surfaces.size() == 256)
    {
        static bool told = false;
        if (!told)
            log_line("More than 256 kinds of surface in a picture; the rest are drawn without the lighting pass");
        told = true;
        return -1;
    }
    surfaces.push_back(surface);
    return (int)surfaces.size() - 1;
}

// Draws the solid world into surfaces. The game draws glows, glass and leaves among it, in an order that changes with the
// camera; they are held back until all of it is lit. The first draw that is not of the world, usually the interface, has
// that done, and everything from there on goes over the lit world as in the original.
void route_surface(Command& command, Deferred& deferred, Gpu_texture* target, const Gpu_vertex& vertex, uint32_t vertex_count)
{
    Gpu_draw& draw = command.draw;
    const Gpu_pipeline_state& state = draw.pipeline;
    // Real-time shadows take the place of the game's own: those of characters, which it draws from textures and on
    // see-through ground again after the solid world, and those painted for trees and buildings.
    const Gpu_texture* texture = draw.textures[0];
    const bool character = texture && texture->drawn_into && state.source == 1 && state.destination == 4 && !state.depth_write;
    if (!game->options.shadows && character && !shadow_light.known)
        follow_painted_shadow(draw);
    const float* projection = draw.vertex.projection;
    const bool in_world = draw.depth && state.depth_test && state.topology == 4 && state.colour_write == 0xf && !draw.vertex.mode[0] && projection[11] == 1 && projection[15] == 0;
    float whole[4];
    whole_projection(draw, target, whole);
    const bool first = deferred.solids.empty(), same_view = first || std::memcmp(whole, deferred.projection, sizeof(whole)) == 0;
    if (in_world && same_view && state.blend && state.source == 5 && state.destination == 6)
        match_lamp(draw, true);
    if (in_world && same_view && state.blend && draw.stock_cypress && draw.fragment.colour[0][0] == 5)
        draw.fragment.scene[1] |= 512;
    if (deferred.done)
    {
        if (in_world && same_view)
            shadow_over(draw, deferred);
        return;
    }
    const bool solid = in_world && same_view && !state.blend && state.depth_write && draw.fragment.fog[3] != 4;
    const bool shadow = held.empty() && in_world && same_view && state.blend && state.source == 1 && (state.destination == 3 || state.destination == 4) && state.blend_operation == 1 && !state.depth_write;
    // The second ground pass fades one texture into another with vertex alpha.
    // Blend just its RGB into the albedo before lighting. Its vertex brightness
    // would otherwise paint dark triangles over an already lit continuous slope.
    if (!first && in_world && same_view && draw.tessellation >= 0 && state.blend && (!state.depth_write || terrain.layer(draw)) &&
        state.source == 5 && state.destination == 6 && state.blend_operation == 1 && !draw.fragment.test[0] &&
        draw.fragment.fog[3] != 4 && surface_kind(draw) == surface_split)
    {
        draw.deferred = &deferred;
        draw.pipeline.surface = surface_layer;
        draw.pipeline.depth_write = 0;
        draw.fragment.scene[2] = surface_split;
        return;
    }
    if (!first && !shadow && in_world && same_view && state.blend && !interface_draw(draw))
    {
        command.held = true;
        held_over = &deferred;
        held_target = target;
        return;
    }
    const Surface_kind kind = solid ? surface_kind(draw) : surface_shadow;
    if (solid)
        match_lamp(draw, kind == surface_split);
    const int index = solid ? surface_index(draw, kind, deferred.surfaces) : 0;
    if ((!solid && !shadow) || index < 0 || (first && !solid))
    {
        if (!first)
            light_surfaces(deferred, target);
        return;
    }
    draw.deferred = &deferred;
    draw.pipeline.surface = solid ? surface_finished : surface_shadow;
    const uint32_t decals = draw.fragment.scene[1] & (63u << 10);
    draw.fragment.scene[1] = solid && physical(draw, kind) ? 1 : 0;
    if (draw.fragment.scene[1] && draw.textures[0]->parallax)
        draw.fragment.scene[1] |= 2;
    if (draw.fragment.scene[1] && draw.textures[0]->properties)
        draw.fragment.scene[1] |= 4;
    draw.fragment.scene[1] |= decals;
    if (solid && draw.vertex.lighting.use[0])
        draw.fragment.scene[1] |= 65536;
    if (draw.emission >> 24)
    {
        // A split draw uses only texture and vertex RGB, leaving the factor
        // free for the source tint of bulbs that received vertex lighting.
        draw.fragment.scene[1] |= 131072;
        for (int i = 0; i < 3; ++i)
            draw.fragment.texture_factor[i] = ((draw.emission >> (16 - 8 * i)) & 255) / 255.0f;
    }
    draw.fragment.scene[2] = kind;
    draw.fragment.scene[3] = (uint32_t)index;
    if (!solid)
        return;
    if (first)
    {
        command.start = true;
        const Camera_view camera = camera_view();
        float distance = 0, alignment = 0;
        for (int i = 0; i < 3; ++i)
        {
            const float step = camera.position[i] - deferred.camera.position[i];
            distance += step * step;
            alignment += camera.axes[2][i] * deferred.camera.axes[2][i];
        }
        if (deferred.scene != scene_generation || camera.known != deferred.camera.known || (camera.known && (distance > 500 * 500 || alignment < 0.5f)) ||
            std::abs(whole[0] - deferred.projection[0]) > 0.25f)
            deferred.previous_poses.clear();
        deferred.previous_camera = deferred.camera;
        deferred.camera = camera;
        deferred.scene = scene_generation;
        if (deferred.previous_poses.empty())
            ++deferred.history_generation; // Reset GI probes along with the upscaler and occlusion.
        for (int i = 0; i < 2; ++i)
        {
            const float jitter = deferred.upscaler ? deferred.upscaler->jitter[i] : 0;
            deferred.jitter_delta[i] = jitter - deferred.jitter[i];
            deferred.jitter[i] = jitter;
        }
        std::copy(deferred.projection, deferred.projection + 4, deferred.previous_projection);
        std::copy(whole, whole + 4, deferred.projection);
        deferred.farthest = 0;
    }
    // The sky is drawn as if there were no end.
    const float farthest = projection[14] / (1 - projection[10]);
    if (farthest > deferred.farthest && farthest < 1000000)
        deferred.farthest = farthest;
    if (!first && deferred.camera.known)
        return;
    Solid entry = {{vertex.position[0], vertex.position[1], vertex.position[2]}, vertex_count, command.index_count, draw.textures[0], {}};
    std::copy(draw.vertex.world_view, draw.vertex.world_view + 16, entry.matrix);
    deferred.solids.push_back(entry);
}

// Decides at the first command of a picture where it goes. A page is only started on a cleared picture, as it does not
// hold what was there before.
void begin_picture(Gpu_texture* screen, bool cleared)
{
    if (screen->begun || !screen->page)
        return;
    screen->begun = true;
    // The loadout combines 2D panels and several depth-writing mesh passes.
    // Keep their depth clear and draws on the same full-resolution target.
    // Otherwise the screen flips between the UI and the scaled world every frame.
    screen->paged = loadout || (!screen->had_world && (screen->paged || cleared));
}

// Whether the target only takes away light. Such a draw must not pass 1, or it would add some.
bool multiplies(const Gpu_pipeline_state& state)
{
    return state.blend && (state.source == 9 || state.destination == 3 || state.destination == 4);
}

// Sends a draw to the scene or, once that is tone mapped, to the picture.
void route_draw(Command& command, const Gpu_vertex& vertex, uint32_t vertex_count)
{
    Gpu_draw& draw = command.draw;
    Gpu_texture* screen = draw.target;
    begin_picture(screen, false);
    // The briefing turntable is often the first and only depth-writing object.
    // Keep it on the interface camera so route_surface cannot replace its studio
    // material with mission lighting, fog, temporal jitter or another tone map.
    const bool turntable = loadout && draw.pipeline.depth_test && draw.pipeline.depth_function != 8 && draw.vertex.projection[11] != 0;
    if (turntable)
    {
        // Fit the rotating assembly between the list and the buttons. Adjust
        // all sections, including the original rounds, around one pivot.
        const float aspect = draw.viewport[2] / std::max(1.f, draw.viewport[3]);
        const float scale = std::min(0.66f, 1.05f / aspect);
        float* projection = draw.vertex.projection;
        for (int i = 0; i < 16; i += 4)
        {
            projection[i] = scale * projection[i] + (0.38f - 0.30f * scale) * projection[i + 3];
            projection[i + 1] = scale * projection[i + 1] + (0.26f * aspect * scale - 0.06f) * projection[i + 3];
        }
    }
    const bool preview = briefing_scene && draw.replacement_weapon;
    if (preview)
        draw.fragment.fog[3] = 0;
    if (screen->paged)
    {
        if (!loadout && !preview && draw.pipeline.depth_test && draw.pipeline.depth_write && draw.fragment.test[2])
            screen->world = true;
        draw.target = screen->page;
        return;
    }
    const bool overlay = preview || (interface_draw(draw) && (screen->world || !screen->had_world));
    if (!screen->resolved && !overlay && screen->deferred && screen->deferred->upscaler)
    {
        const auto& upscaler = *screen->deferred->upscaler;
        for (int i = 0; i < 4; i += 2)
        {
            draw.viewport[i] *= float(upscaler.width) / screen->width;
            draw.viewport[i + 1] *= float(upscaler.height) / screen->height;
        }
        if (draw.depth)
            draw.depth = screen->deferred->scaled_depth;
        if (!draw.vertex.mode[0] && draw.vertex.projection[11] == 1 && draw.vertex.projection[15] == 0)
        {
            draw.vertex.projection[8] += 2 * upscaler.jitter[0] / upscaler.width;
            draw.vertex.projection[9] -= 2 * upscaler.jitter[1] / upscaler.height;
        }
    }
    if (!preview && !turntable && screen->deferred && !screen->resolved)
        route_surface(command, *screen->deferred, screen->scene ? screen->scene : screen, vertex, vertex_count);
    if (!screen->scene)
        return;
    draw.pipeline.wide = game->options.hdr;
    // A picture without a world, such as a menu, is drawn in display values from the start.
    if (!screen->resolved && overlay)
        resolve_scene(screen);
    if (screen->resolved)
        return;
    if (draw.pipeline.depth_test && draw.pipeline.depth_write && draw.fragment.test[2])
        screen->world = true;
    draw.target = screen->scene;
    if (!game->options.hdr)
        return;
    draw.fragment.scene[0] = multiplies(draw.pipeline) ? 2 : 1;
    draw.vertex.mode[2] = 1;
}

void finish_batch()
{
    for (Command& command : commands)
    {
        for (Gpu_texture* texture : {command.draw.target, command.draw.depth, command.draw.textures[0], command.draw.textures[1], command.draw.textures[2], command.draw.textures[3]})
        {
            if (texture)
                texture->pending = false;
        }
    }
    commands.clear();
    frame_uploads.items.clear();
    frame_uploads.bytes = 0;
    terrain.patches.clear();
    terrain.vertices = terrain.indices = terrain.blades = 0;
    used_vertices = 0;
    particle_runs.clear();
    frame_billboards.clear();
    used_indices = 0;
    billboard_indices = 0;
    // SDL keeps a released texture alive until the work that uses it has finished.
    for (Gpu_texture* texture : released)
    {
        SDL_ReleaseGPUTexture(device, texture->handle);
        delete texture;
    }
    released.clear();
    for (Deferred* deferred : released_surfaces)
    {
        if (deferred->surface_buffer)
            SDL_ReleaseGPUBuffer(device, deferred->surface_buffer);
        if (deferred->surface_upload)
            SDL_ReleaseGPUTransferBuffer(device, deferred->surface_upload);
        delete deferred->occlusion;
        delete deferred;
    }
    released_surfaces.clear();
}

void flush()
{
    // What is held back uses this batch's vertices.
    if (held_over)
        light_surfaces(*held_over, held_target);
    if (commands.empty() && frame_uploads.items.empty())
        return;
    SDL_GPUCommandBuffer* buffer = SDL_AcquireGPUCommandBuffer(device);
    if (!buffer)
        failed("starting a command buffer");
    samplers_written = 0;
    run_uploads(buffer, frame_uploads);
    run_commands(buffer);
    if (!SDL_SubmitGPUCommandBuffer(buffer))
        failed("submitting a frame");
    finish_triangles(); // A texture lock can flush a batch before lighting.
    finish_batch();
}

// Keeps the window's output in step with its monitor: HDR is turned on and off in Windows, and the window can move.
// SDL reports scRGB as unsupported for a window that starts as SDR, so the output is HDR10.
void choose_output(bool hdr)
{
    const SDL_PropertiesID window = SDL_GetWindowProperties(host_window());
    const bool wanted = hdr && SDL_GetBooleanProperty(window, SDL_PROP_WINDOW_HDR_ENABLED_BOOLEAN, false) && SDL_WindowSupportsGPUSwapchainComposition(device, host_window(), SDL_GPU_SWAPCHAINCOMPOSITION_HDR10_ST2084);
    static bool chosen = false;
    if (!chosen || wanted != hdr_window)
    {
        if (!SDL_SetGPUSwapchainParameters(device, host_window(), wanted ? SDL_GPU_SWAPCHAINCOMPOSITION_HDR10_ST2084 : SDL_GPU_SWAPCHAINCOMPOSITION_SDR, present_mode))
            log_line("The window's output could not be changed: %s", SDL_GetError());
        hdr_window = wanted;
    }
    const float white = hdr_window ? 80 * SDL_GetFloatProperty(window, SDL_PROP_WINDOW_SDR_WHITE_LEVEL_FLOAT, 1) : 0;
    const float headroom = hdr_window ? std::max(1.0f, SDL_GetFloatProperty(window, SDL_PROP_WINDOW_HDR_HEADROOM_FLOAT, 1)) : 1;
    if (!chosen || white != window_white || headroom != window_headroom)
        log_line("HDR %s, window %s; white %.0f nits, brightest %.2f times white", hdr ? "on" : "off", hdr_window ? "HDR10" : "SDR", white, headroom);
    window_white = white;
    window_headroom = headroom;
    chosen = true;
}

void choose_present_mode()
{
    SDL_GPUPresentMode& mode = present_mode;
    if (!game->options.vsync)
    {
        for (const SDL_GPUPresentMode wanted : {SDL_GPU_PRESENTMODE_MAILBOX, SDL_GPU_PRESENTMODE_IMMEDIATE})
        {
            if (SDL_WindowSupportsGPUPresentMode(device, host_window(), wanted))
                mode = wanted;
        }
    }
    choose_output(game->options.hdr);
    const std::string limit = game->options.frame_limit ? std::to_string(game->options.frame_limit) + " pictures a second" : "none";
    log_line("VSync %s, frame limit %s", mode == SDL_GPU_PRESENTMODE_VSYNC ? "on" : "off", limit.c_str());
}

// Takes over what the player chose. Only between two pictures; true if something changed.
bool apply_options()
{
    Options& options = game->options;
    const Graphics_choice choice = chosen_graphics;
    const bool advanced = choice.advanced_renderer, hdr = advanced && choice.hdr, occlusion = advanced && choice.ambient_occlusion, shadows = advanced && choice.shadows;
    const bool contact = shadows && choice.screen_space_shadows, tessellation = advanced && choice.tessellation, grass = advanced && choice.grass;
    const bool gi = advanced && choice.aether_gi;
    const bool volume = shadows && choice.volumetric_lighting;
    const bool blur = advanced && choice.motion_blur;
    // The model packs are resident. Select the mesh and its material together
    // at the frame boundary, independently of the renderer master switch.
    if (options.remastered_weapons != choice.remastered_weapons || options.remaster_props != choice.remaster_props)
    {
        options.remastered_weapons = choice.remastered_weapons;
        options.remaster_props = choice.remaster_props;
        log_line("Remastered weapons %s, props %s", options.remastered_weapons ? "on" : "off", options.remaster_props ? "on" : "off");
    }
    options.custom_textures = advanced && choice.custom_textures; // Binding changes need no new render targets.
    if (options.advanced_renderer == advanced && options.hdr == hdr && options.ambient_occlusion == occlusion && options.shadows == shadows &&
        options.screen_space_shadows == contact && options.volumetric_lighting == volume && options.motion_blur == blur && options.tessellation == tessellation && options.grass == grass && options.aether_gi == gi)
        return false;
    options.advanced_renderer = advanced;
    options.hdr = hdr;
    options.ambient_occlusion = occlusion;
    options.shadows = shadows;
    options.screen_space_shadows = contact;
    options.volumetric_lighting = volume;
    options.motion_blur = blur;
    options.tessellation = tessellation;
    options.grass = grass;
    options.aether_gi = gi;
    log_line("Advanced renderer %s, HDR %s, ambient occlusion %s, shadows %s, screen space shadows %s, volumetric lighting %s, motion blur %s, tessellation %s, grass %s",
             advanced ? "on" : "off", hdr ? "on" : "off", occlusion ? "on" : "off", shadows ? "on" : "off",
             contact ? "on" : "off", volume ? "on" : "off", blur ? "on" : "off", tessellation ? "on" : "off", grass ? "on" : "off");
    return true;
}

// Holds the game thread until the next picture is due. A picture that is late by more than one starts the count anew.
void limit_frame_rate()
{
    if (game->options.frame_limit <= 0)
        return;
    static uint64_t due = 0;
    const uint64_t period = 1000000000ull / (uint64_t)game->options.frame_limit;
    const uint64_t now = SDL_GetTicksNS();
    due += period;
    if (due + period < now || due > now + period)
        due = now;
    if (due > now)
        SDL_DelayPrecise(due - now);
}

// A texture filled from data in the executable.
SDL_GPUTexture* create_table(int resource, SDL_GPUTextureType type, SDL_GPUTextureFormat format, uint32_t width, uint32_t height, uint32_t depth)
{
    const HRSRC found = FindResourceW(nullptr, MAKEINTRESOURCEW(resource), MAKEINTRESOURCEW(10)); // RCDATA
    const HGLOBAL loaded = found ? LoadResource(nullptr, found) : nullptr;
    if (!loaded)
        fatal("Graphics: table %d is missing from the executable", resource);
    const uint32_t size = SizeofResource(nullptr, found);
    SDL_GPUTextureCreateInfo info = {};
    info.type = type;
    info.format = format;
    info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    info.width = width;
    info.height = height;
    info.layer_count_or_depth = depth;
    info.num_levels = 1;
    SDL_GPUTexture* texture = SDL_CreateGPUTexture(device, &info);
    const SDL_GPUTransferBufferCreateInfo upload = {SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, size, 0};
    SDL_GPUTransferBuffer* transfer = SDL_CreateGPUTransferBuffer(device, &upload);
    void* bytes = transfer ? SDL_MapGPUTransferBuffer(device, transfer, false) : nullptr;
    SDL_GPUCommandBuffer* buffer = SDL_AcquireGPUCommandBuffer(device);
    if (!texture || !bytes || !buffer)
        failed("creating a table");
    std::memcpy(bytes, LockResource(loaded), size);
    SDL_UnmapGPUTransferBuffer(device, transfer);
    SDL_GPUCopyPass* pass = SDL_BeginGPUCopyPass(buffer);
    const SDL_GPUTextureTransferInfo from = {transfer, 0, 0, 0};
    SDL_GPUTextureRegion to = {};
    to.texture = texture;
    to.w = width;
    to.h = height;
    to.d = depth;
    SDL_UploadToGPUTexture(pass, &from, &to, false);
    SDL_EndGPUCopyPass(pass);
    if (!SDL_SubmitGPUCommandBuffer(buffer))
        failed("uploading a table");
    SDL_ReleaseGPUTransferBuffer(device, transfer);
    return texture;
}

void start_occlusion()
{
    occlusion_prepass = compute_pipeline(occlusion_prepass_dxil, sizeof(occlusion_prepass_dxil), occlusion_prepass_spirv, sizeof(occlusion_prepass_spirv), 1, 8);
    occlusion_main = compute_pipeline(occlusion_main_dxil, sizeof(occlusion_main_dxil), occlusion_main_spirv, sizeof(occlusion_main_spirv), 4, 1);
    occlusion_temporal = compute_pipeline(occlusion_temporal_dxil, sizeof(occlusion_temporal_dxil), occlusion_temporal_spirv, sizeof(occlusion_temporal_spirv), 5, 2);
    occlusion_denoise = compute_pipeline(occlusion_denoise_dxil, sizeof(occlusion_denoise_dxil), occlusion_denoise_spirv, sizeof(occlusion_denoise_spirv), 3, 1);
    occluders = create_table(3, SDL_GPU_TEXTURETYPE_3D, SDL_GPU_TEXTUREFORMAT_R16_UNORM, 24, 24, 16);
    blue_noise = create_table(4, SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREFORMAT_R8G8_UNORM, 128, 128, 1);
}

// HM2_CAPTURE="<first>:<every>" writes pictures to cache/captures, for unattended checks.
#ifdef __GNUC__
[[gnu::target("avx,f16c")]]
#endif
void capture(uint64_t number)
{
    pictures_shown = number;
    static uint64_t first = 0, every = 0;
    static const bool wanted = []
    {
        const char* text = SDL_getenv("HM2_CAPTURE");
        unsigned long long a = 0, b = 0;
        const bool valid = text && std::sscanf(text, "%llu:%llu", &a, &b) == 2 && b;
        first = a;
        every = b;
        return valid;
    }();
    if (!wanted || number < first || (number - first) % every)
        return;
    const uint32_t pixels_in = shown_width * shown_height, size = pixels_in * (game->options.hdr ? 8 : 4);
    SDL_GPUTransferBufferCreateInfo info = {SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, size, 0};
    SDL_GPUTransferBuffer* transfer = SDL_CreateGPUTransferBuffer(device, &info);
    SDL_GPUCommandBuffer* buffer = SDL_AcquireGPUCommandBuffer(device);
    SDL_GPUCopyPass* pass = SDL_BeginGPUCopyPass(buffer);
    SDL_GPUTextureRegion from = {};
    from.texture = shown;
    from.w = shown_width;
    from.h = shown_height;
    from.d = 1;
    const SDL_GPUTextureTransferInfo to = {transfer, 0, 0, 0};
    SDL_DownloadFromGPUTexture(pass, &from, &to);
    SDL_EndGPUCopyPass(pass);
    SDL_GPUFence* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(buffer);
    SDL_WaitForGPUFences(device, true, &fence, 1);
    SDL_ReleaseGPUFence(device, fence);
    void* pixels = SDL_MapGPUTransferBuffer(device, transfer, false);
    // XRGB: the back buffer's alpha is not part of the picture.
    std::vector<uint32_t> narrow;
    if (game->options.hdr)
    {
        // The file holds display values up to white; the log says how much of the picture is brighter.
        narrow.resize(pixels_in);
        size_t bright = 0;
        float peak = 0;
        for (uint32_t i = 0; i < pixels_in; ++i)
        {
            float channels[4];
            _mm_storeu_ps(channels, _mm_cvtph_ps(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(static_cast<const uint8_t*>(pixels) + i * 8))));
            const float most = std::max({channels[0], channels[1], channels[2]});
            bright += most > 1.001f;
            peak = std::max(peak, most);
            for (int channel = 0; channel < 3; ++channel)
                narrow[i] |= (uint32_t)std::lround(std::clamp(channels[channel], 0.0f, 1.0f) * 255) << (16 - channel * 8);
        }
        log_line("Capture %llu: %.2f%% brighter than white, up to %.2f times", (unsigned long long)number, 100.0 * bright / pixels_in, std::pow(peak, 2.2f));
    }
    SDL_Surface* surface = SDL_CreateSurfaceFrom((int)shown_width, (int)shown_height, SDL_PIXELFORMAT_XRGB8888, narrow.empty() ? pixels : narrow.data(), (int)shown_width * 4);
    const std::filesystem::path folder = game->cache / "captures";
    std::error_code ignored;
    std::filesystem::create_directories(folder, ignored);
    char name[32];
    std::snprintf(name, sizeof(name), "%06llu.png", (unsigned long long)number);
    if (!surface || !SDL_SavePNG(surface, (folder / name).u8string().c_str()))
        log_line("Could not write the capture: %s", SDL_GetError());
    SDL_DestroySurface(surface);
    SDL_UnmapGPUTransferBuffer(device, transfer);
    SDL_ReleaseGPUTransferBuffer(device, transfer);
}
}

#ifdef _WIN32
static ID3D12Device* native_device()
{
    using Native = void*(SDLCALL*)(SDL_GPUDevice*);
    auto sdl = GetModuleHandleW(L"SDL3.dll");
    auto native = sdl ? reinterpret_cast<Native>(GetProcAddress(sdl, "SDL_DC2_GetD3D12Device_v1")) : nullptr;
    return native ? static_cast<ID3D12Device*>(native(device)) : nullptr;
}

// D3D12 exposes the adapter LUID. SDL's Vulkan backend exposes a name, so
// only trust a unique DXGI match. Other drivers keep the previous behaviour.
static bool local_memory(DXGI_QUERY_VIDEO_MEMORY_INFO& memory, bool discrete_only, bool allow_vulkan)
{
    using Microsoft::WRL::ComPtr;
    const bool d3d = SDL_strcmp(SDL_GetGPUDeviceDriver(device), "direct3d12") == 0;
    if (!d3d && !allow_vulkan)
        return false;
    const auto dxgi = GetModuleHandleW(L"dxgi.dll");
    if (!dxgi)
        return false;
    auto create = reinterpret_cast<HRESULT(WINAPI*)(REFIID, void**)>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter3> adapter;
    if (!create || FAILED(create(IID_PPV_ARGS(&factory))))
        return false;
    if (d3d)
    {
        auto* gpu = native_device();
        if (!gpu || FAILED(factory->EnumAdapterByLuid(gpu->GetAdapterLuid(), IID_PPV_ARGS(&adapter))))
            return false;
        if (discrete_only)
        {
            D3D12_FEATURE_DATA_ARCHITECTURE architecture = {};
            if (FAILED(gpu->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE, &architecture, sizeof(architecture))) || architecture.UMA)
                return false;
        }
    }
    else
    {
        const char* name = SDL_GetStringProperty(SDL_GetGPUDeviceProperties(device), SDL_PROP_GPU_DEVICE_NAME_STRING, "");
        for (UINT i = 0; ; ++i)
        {
            ComPtr<IDXGIAdapter1> candidate;
            if (FAILED(factory->EnumAdapters1(i, &candidate)))
                break;
            DXGI_ADAPTER_DESC1 desc = {};
            char label[512];
            if (FAILED(candidate->GetDesc1(&desc)) ||
                !WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, label, sizeof(label), nullptr, nullptr) ||
                SDL_strcmp(name, label))
                continue;
            if (adapter || FAILED(candidate.As(&adapter)))
                return false;
        }
    }
    return adapter && SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memory)) && memory.Budget;
}
#else
static bool local_memory(Video_memory& memory, bool, bool allow_vulkan)
{
    return allow_vulkan && video_memory(SDL_GetStringProperty(SDL_GetGPUDeviceProperties(device), SDL_PROP_GPU_DEVICE_NAME_STRING, ""), memory);
}
#endif

// One query at the start of a load. Keep room for targets, acceleration
// structures and the upscaler, which the renderer may create after preloading.
uint64_t gpu_texture_budget()
{
    DXGI_QUERY_VIDEO_MEMORY_INFO memory = {};
    if (!local_memory(memory, false, true))
        return UINT64_MAX;
    const uint64_t reserve = std::clamp<uint64_t>(memory.Budget / 4, 512ull << 20, 3ull << 30);
    const uint64_t free = memory.Budget > memory.CurrentUsage ? memory.Budget - memory.CurrentUsage : 0;
    return free > reserve ? free - reserve : 0;
}

static uint64_t spare_video_memory(bool retaining = false, bool discrete_only = false)
{
    DXGI_QUERY_VIDEO_MEMORY_INFO memory = {};
    if (!local_memory(memory, discrete_only, false))
        return 0;
    // Leave at least 2 GiB for the scene, render targets, DXR and upscaler.
    constexpr uint64_t gib = 1ull << 30;
    const uint64_t reserve = std::max<uint64_t>(2 * gib, memory.Budget / 3);
    const uint64_t free = memory.Budget > memory.CurrentUsage ? memory.Budget - memory.CurrentUsage : 0;
    // An already allocated scene needs no extra reservation while parked.
    if (retaining)
        return memory.Budget >= 8 * gib && free >= 2 * gib ? free : 0;
    return free >= reserve + 2 * gib ? free - reserve : 0;
}

uint64_t gpu_standby_budget()
{
    return chosen_graphics.load().custom_textures && compressor ? spare_video_memory() : 0;
}

bool gpu_compression_available()
{
    return compressor != nullptr;
}

// Keep the upload path identical to the game's DXT uploads. Each loader submits a whole
// material, waits for its own fence and hands only the compressed levels to the game.
bool gpu_compress(Texture_file& file)
{
    if (!compressor || (file.width | file.height) % 4 || (uint64_t)file.width * file.height > 8192u * 8192u)
        return false;
    struct Level
    {
        uint32_t width, height, source, target, kind, properties;
    };
    std::vector<Level> levels;
    using Chain = std::vector<std::vector<uint8_t>>;
    Chain* chains[] = {&file.levels, &file.material, &file.parallax};
    uint32_t input_size = 0, output_size = 0;
    for (uint32_t kind = 0; kind < 3; ++kind)
    {
        uint32_t w = file.width, h = file.height;
        for (const auto& pixels : *chains[kind])
        {
            uint32_t bytes = ((w + 3) / 4) * ((h + 3) / 4) * (kind == 2 ? 8 : 16);
            levels.push_back({w, h, input_size / 4, output_size / 4, kind, (output_size + bytes) / 4});
            input_size += ((uint32_t)pixels.size() + 3) & ~3u;
            output_size += kind == 1 ? 2 * bytes : bytes;
            w = std::max(1u, w / 2);
            h = std::max(1u, h / 2);
        }
    }
    const SDL_GPUTransferBufferCreateInfo up = {SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, input_size, 0};
    const SDL_GPUTransferBufferCreateInfo down = {SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, output_size, 0};
    const SDL_GPUBufferCreateInfo read = {SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ, input_size, 0};
    const SDL_GPUBufferCreateInfo write = {SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE, output_size, 0};
    SDL_GPUTransferBuffer* upload = SDL_CreateGPUTransferBuffer(device, &up);
    SDL_GPUTransferBuffer* download = SDL_CreateGPUTransferBuffer(device, &down);
    SDL_GPUBuffer* input = SDL_CreateGPUBuffer(device, &read);
    SDL_GPUBuffer* output = SDL_CreateGPUBuffer(device, &write);
    auto encode = [&]() -> bool
    {
        if (!upload || !download || !input || !output)
            return false;
        auto* data = static_cast<uint8_t*>(SDL_MapGPUTransferBuffer(device, upload, false));
        if (!data)
            return false;
        size_t index = 0;
        for (const auto* chain : chains)
            for (const auto& pixels : *chain)
                std::memcpy(data + levels[index++].source * 4, pixels.data(), pixels.size());
        SDL_UnmapGPUTransferBuffer(device, upload);
        SDL_GPUCommandBuffer* buffer = SDL_AcquireGPUCommandBuffer(device);
        if (!buffer)
            return false;
        const SDL_GPUTransferBufferLocation from = {upload, 0}, to = {download, 0};
        const SDL_GPUBufferRegion in = {input, 0, input_size}, out = {output, 0, output_size};
        SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(buffer);
        SDL_UploadToGPUBuffer(copy, &from, &in, false);
        SDL_EndGPUCopyPass(copy);
        SDL_GPUStorageBufferReadWriteBinding binding = {};
        binding.buffer = output;
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(buffer, nullptr, 0, &binding, 1);
        SDL_BindGPUComputePipeline(pass, compressor);
        SDL_BindGPUComputeStorageBuffers(pass, 0, &input, 1);
        for (const Level& level : levels)
        {
            SDL_PushGPUComputeUniformData(buffer, 0, &level, sizeof(level));
            SDL_DispatchGPUCompute(pass, (level.width + 31) / 32, (level.height + 31) / 32, 1);
        }
        SDL_EndGPUComputePass(pass);
        copy = SDL_BeginGPUCopyPass(buffer);
        SDL_DownloadFromGPUBuffer(copy, &out, &to);
        SDL_EndGPUCopyPass(copy);
        SDL_GPUFence* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(buffer);
        if (!fence)
            return false;
        frame_stats_wait(true);
        bool finished = SDL_WaitForGPUFences(device, true, &fence, 1);
        frame_stats_wait(false);
        SDL_ReleaseGPUFence(device, fence);
        if (!finished)
            return false;
        data = static_cast<uint8_t*>(SDL_MapGPUTransferBuffer(device, download, false));
        if (!data)
            return false;
        index = 0;
        for (auto* chain : chains)
        {
            for (auto& pixels : *chain)
            {
                const Level& level = levels[index++];
                auto* begin = data + level.target * 4;
                auto* end = data + level.properties * 4;
                pixels = std::vector<uint8_t>(begin, end);
                if (level.kind == 1)
                    file.properties.emplace_back(end, end + (end - begin));
            }
        }
        SDL_UnmapGPUTransferBuffer(device, download);
        return true;
    };
    bool done = encode();
    SDL_ReleaseGPUBuffer(device, input);
    SDL_ReleaseGPUBuffer(device, output);
    SDL_ReleaseGPUTransferBuffer(device, upload);
    SDL_ReleaseGPUTransferBuffer(device, download);
    return done;
}


// D3D12 can create the device and lose it as soon as the first work is
// submitted. Let the launcher start a clean process before a mission begins.
// Never restart an active game or override an explicit backend selection.
bool gpu_retry_vulkan(const char* error)
{
    if (!game->allow_vulkan_retry || game->options.backend != "auto" || !whole_blocks ||
        scene_generation > 1 || (scene_generation && !briefing_scene) ||
        !std::string_view(error).starts_with("Graphics: "))
        return false;
    log_line("Direct3D 12 startup failed: %s", error);
    std::fprintf(stderr, "%s\nDirect3D 12 startup failed. Retrying with Vulkan.\n", error);
    return true;
}

void gpu_start()
{
    // Auto prefers Direct3D 12 and falls back to Vulkan; a backend chosen by name is used or reported as failing.
    gpu_choose({game->options.advanced_renderer, game->options.hdr, game->options.ambient_occlusion, game->options.shadows,
                game->options.screen_space_shadows, game->options.volumetric_lighting, game->options.tessellation, game->options.grass, game->options.aether_gi, game->options.custom_textures, game->options.motion_blur,
                game->options.remastered_weapons, game->options.remaster_props});
    apply_options();
#ifdef _WIN32
    const std::string& backend = game->options.backend;
#else
    const std::string backend = "vulkan"; // the only one here
#endif
    const bool debug = SDL_getenv("HM2_GPU_DEBUG") != nullptr;
    if (backend != "vulkan" && debug)
        hitman::enable_d3d12_dred();
    if (backend != "vulkan")
    {
        const bool hdr = game->options.hdr && SDL_GetBooleanProperty(SDL_GetWindowProperties(host_window()), SDL_PROP_WINDOW_HDR_ENABLED_BOOLEAN, false);
        frame_generation::start(game->options.upscaler, game->options.frame_generation, game->options.frame_limit, hdr);
        device = SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_DXIL, debug, "direct3d12");
    }
    if (!device && backend != "direct3d12")
        device = SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_SPIRV, debug, "vulkan");
    if (!device)
        throw std::runtime_error("The graphics API \"" + backend + "\" could not be started: " + SDL_GetError());
    whole_blocks = SDL_strcmp(SDL_GetGPUDeviceDriver(device), "direct3d12") == 0;
    if (!SDL_ClaimWindowForGPUDevice(device, host_window()))
        failed("claiming the game window");
    choose_present_mode();
    picture_event = SDL_RegisterEvents(1);
    depth_format = SDL_GPUTextureSupportsFormat(device, SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT, SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET)
                       ? SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT
                       : SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT;
    if (SDL_GPUTextureSupportsFormat(device, SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM, SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_SAMPLER) &&
        SDL_GPUTextureSupportsFormat(device, SDL_GPU_TEXTUREFORMAT_BC5_RG_UNORM, SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_SAMPLER) &&
        SDL_GPUTextureSupportsFormat(device, SDL_GPU_TEXTUREFORMAT_BC4_R_UNORM, SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_SAMPLER))
        compressor = compute_pipeline(compress_dxil, sizeof(compress_dxil), compress_spirv, sizeof(compress_spirv), 1, 1, true);
    terrain_pipeline = compute_pipeline(terrain_dxil, sizeof(terrain_dxil), terrain_spirv, sizeof(terrain_spirv), 1, 2, true, 64, 1);
#ifdef _WIN32
    if (whole_blocks)
    {
        auto* native = native_device();
        hitman::set_crash_d3d12_device(native);
        D3D12_FEATURE_DATA_D3D12_OPTIONS19 filters = {};
        anisotropic_point_mips = native && SUCCEEDED(native->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS19, &filters, sizeof(filters))) &&
                                 filters.AnisoFilterWithPointMipSupported;
        D3D12_FEATURE_DATA_D3D12_OPTIONS options = {};
        if (native && SUCCEEDED(native->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options))) &&
            options.DoublePrecisionFloatShaderOps)
        {
            SDL_GPUShaderCreateInfo info = {};
            info.code = particle_vertex_dxil;
            info.code_size = sizeof(particle_vertex_dxil);
            info.format = SDL_GPU_SHADERFORMAT_DXIL;
            info.entrypoint = "main";
            info.stage = SDL_GPU_SHADERSTAGE_VERTEX;
            info.num_uniform_buffers = 3;
            particle_shader = SDL_CreateGPUShader(device, &info);
        }
    }
#endif
    vertex_shader = create_shader(SDL_GPU_SHADERSTAGE_VERTEX, fixed_vertex_dxil, sizeof(fixed_vertex_dxil), fixed_vertex_spirv, sizeof(fixed_vertex_spirv), 0, 0, 2);
    fragment_shader = create_shader(SDL_GPU_SHADERSTAGE_FRAGMENT, fixed_fragment_dxil, sizeof(fixed_fragment_dxil), fixed_fragment_spirv, sizeof(fixed_fragment_spirv), 8, 0, 3);
    shadow_vertex = create_shader(SDL_GPU_SHADERSTAGE_VERTEX, shadow_vertex_dxil, sizeof(shadow_vertex_dxil), shadow_vertex_spirv, sizeof(shadow_vertex_spirv), 0);
    shadow_opaque = create_shader(SDL_GPU_SHADERSTAGE_FRAGMENT, shadow_opaque_dxil, sizeof(shadow_opaque_dxil), shadow_opaque_spirv, sizeof(shadow_opaque_spirv), 0, 0, 0);
    shadow_fragment = create_shader(SDL_GPU_SHADERSTAGE_FRAGMENT, shadow_fragment_dxil, sizeof(shadow_fragment_dxil), shadow_fragment_spirv, sizeof(shadow_fragment_spirv), 1);
    screen_vertex = create_shader(SDL_GPU_SHADERSTAGE_VERTEX, screen_vertex_dxil, sizeof(screen_vertex_dxil), screen_vertex_spirv, sizeof(screen_vertex_spirv), 0);
    Gpu_sampler_state sampling;
    sampling.address_u = sampling.address_v = 3;
    exact = sampler_of(sampling);
    sampling.magnify = sampling.minify = 2;
    smooth = sampler_of(sampling);
    present_fragment = create_shader(SDL_GPU_SHADERSTAGE_FRAGMENT, present_dxil, sizeof(present_dxil), present_spirv, sizeof(present_spirv), 1);
    bloom_down = screen_pipeline(create_shader(SDL_GPU_SHADERSTAGE_FRAGMENT, bloom_down_dxil, sizeof(bloom_down_dxil), bloom_down_spirv, sizeof(bloom_down_spirv), 1), bloom_format, false);
    bloom_up = screen_pipeline(create_shader(SDL_GPU_SHADERSTAGE_FRAGMENT, bloom_up_dxil, sizeof(bloom_up_dxil), bloom_up_spirv, sizeof(bloom_up_spirv), 1), bloom_format, true);
    auto* tone = create_shader(SDL_GPU_SHADERSTAGE_FRAGMENT, tone_map_dxil, sizeof(tone_map_dxil), tone_map_spirv, sizeof(tone_map_spirv), 2);
    tone_map = screen_pipeline(tone, wide_format, false);
    sdr_resolve = screen_pipeline(tone, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, false);
    auto* blur = create_shader(SDL_GPU_SHADERSTAGE_FRAGMENT, motion_blur_dxil, sizeof(motion_blur_dxil), motion_blur_spirv, sizeof(motion_blur_spirv), 4);
    blur_resolve[0] = screen_pipeline(blur, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, false);
    blur_resolve[1] = screen_pipeline(blur, wide_format, false);
    SDL_GPUShader* light_fragment = create_shader(SDL_GPU_SHADERSTAGE_FRAGMENT, light_world_dxil, sizeof(light_world_dxil), light_world_spirv, sizeof(light_world_spirv), 9, 1);
    for (int volume : {0, 1})
    {
        light_world[0][volume] = screen_pipeline(light_fragment, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, false, volume != 0);
        light_world[1][volume] = screen_pipeline(light_fragment, wide_format, false, volume != 0);
    }
    screen_shadow_pipeline = compute_pipeline(screen_shadow_dxil, sizeof(screen_shadow_dxil), screen_shadow_spirv, sizeof(screen_shadow_spirv), 1, 1, false, 64, 1);
    sky_pipeline = compute_pipeline(sky_light_dxil, sizeof(sky_light_dxil), sky_light_spirv, sizeof(sky_light_spirv), 3, 1);
    scattering_pipeline = compute_pipeline(volumetric_lighting_dxil, sizeof(volumetric_lighting_dxil), volumetric_lighting_spirv, sizeof(volumetric_lighting_spirv), 3, 1);
    start_occlusion();
    blank = gpu_texture_create(Gpu_format::bgra8, 1, 1, 1, false);
    gpu_texture_upload(blank, 0, 1, 1, std::vector<uint8_t>(4, 0xff));
    log_line("Graphics: %s", SDL_GetGPUDeviceDriver(device));
    hitman::crash_context(whole_blocks ? "Direct3D 12 renderer ready" : "Vulkan renderer ready");
    frame_stats_start(host_window(), device);
}

namespace
{
Gpu_texture* create_wide(SDL_GPUTextureFormat format, uint32_t width, uint32_t height, SDL_GPUTextureUsageFlags use = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET, uint32_t levels = 1)
{
    SDL_GPUTextureCreateInfo info = {};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = format;
    info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | use;
    info.width = width;
    info.height = height;
    info.layer_count_or_depth = 1;
    info.num_levels = levels;
    Gpu_texture* texture = new Gpu_texture;
    texture->handle = SDL_CreateGPUTexture(device, &info);
    if (!texture->handle)
        failed("creating a picture");
    texture->width = width;
    texture->height = height;
    return texture;
}

Occlusion* create_occlusion(uint32_t width, uint32_t height)
{
    auto storage = [&](SDL_GPUTextureFormat format, uint32_t levels = 1) { return create_wide(format, width, height, SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE, levels); };
    Occlusion* occlusion = new Occlusion;
    for (int i = 0; i < 2; ++i)
    {
        occlusion->visibility[i] = storage(SDL_GPU_TEXTUREFORMAT_R32_FLOAT);
        occlusion->meta[i] = storage(wide_format);
        occlusion->smoothed[i] = storage(SDL_GPU_TEXTUREFORMAT_R32_FLOAT);
    }
    occlusion->packed = storage(SDL_GPU_TEXTUREFORMAT_R32_FLOAT, 8);
    occlusion->raw = storage(SDL_GPU_TEXTUREFORMAT_R32_FLOAT);
    return occlusion;
}
}

namespace
{
// Prepare the common fixed-function draws before the first scene. Other
// combinations still go through the same pipeline lookup when encountered.
void prepare_pipelines(bool advanced, bool hdr)
{
    // Common HUD and menu draws have no depth attachment.
    Gpu_pipeline_state overlay;
    overlay.cull = 1;
    overlay.blend = 1;
    overlay.source = 5; // SRCALPHA
    overlay.destination = 6; // INVSRCALPHA
    overlay.wide = hdr;
    pipeline_of(overlay);
    for (uint32_t cull : {1u, 2u})
    {
        Gpu_pipeline_state state;
        state.cull = cull;
        state.topology = 2; // line list
        pipeline_of(state);
        state.topology = 4;
        pipeline_of(state);

        // Opaque world, layer transitions, cutouts, transparencies and
        // additive particles. Only forward draws can target an HDR surface.
        state.depth_test = state.has_depth = 1;
        auto prepare = [&](uint32_t destination, bool write, Surface_kind surface = surface_none)
        {
            state.surface = surface;
            state.blend = destination != 0;
            state.source = 5;
            state.destination = destination;
            state.depth_write = write;
            pipeline_of(state);
            if (destination && !write && !surface)
            {
                state.billboard = 1;
                pipeline_of(state);
                if (particle_shader)
                {
                    state.billboard = 2;
                    pipeline_of(state);
                }
                state.billboard = 0;
            }
        };
        prepare(0, true);
        if (advanced)
        {
            prepare(0, true, surface_finished);
            if (cull == 2)
                prepare(6, false, surface_layer);
        }
        for (uint32_t wide = 0; wide <= uint32_t(advanced); ++wide)
        {
            state.wide = wide;
            state.depth_function = 4; // LESSEQUAL
            for (bool write : {false, true})
            {
                prepare(6, write);
                prepare(2, write); // ONE
            }
            if (cull == 2)
            {
                state.depth_function = 8; // ALWAYS
                prepare(2, false);
                prepare(6, false);
                prepare(0, false);
            }
        }
    }
}

// Reserve the high-water marks of an outdoor view. Generated blades only
// need device space. SDL cycles mapped buffers while a frame is in flight.
void prepare_geometry(bool snow)
{
    if (tracing.valid())
        finish_triangles();
    constexpr uint32_t mb = 1u << 20;
    // Looking across the valley can expose 5.3M billboard vertices.
    // With room to spare, warm this one scene's largest buffers at load.
    const uint32_t packed = snow ? (dense_snow ? 192 : 48) * mb : 0;
    const uint32_t vertex = 16 * mb + packed;
    const uint32_t index_bytes = (dense_snow ? 40 : snow ? 12 : 8) * mb;
    const bool allocate_snow = snow && packed != snow_capacity && !snow_map;
    if (allocate_snow)
    {
        const SDL_GPUTransferBufferCreateInfo info = {SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, packed, 0};
        if (auto* fresh = SDL_CreateGPUTransferBuffer(device, &info))
        {
            if (snow_upload)
                SDL_ReleaseGPUTransferBuffer(device, snow_upload);
            snow_upload = fresh;
            snow_capacity = packed;
        }
        else if (dense_snow)
        {
            dense_snow = false;
            return prepare_geometry(snow);
        }
    }
    else if (!snow && snow_upload && !snow_map)
    {
        SDL_ReleaseGPUTransferBuffer(device, snow_upload);
        snow_upload = nullptr;
        snow_capacity = 0;
    }
    const uint32_t staging = vertex + index_bytes - (snow_upload ? packed : 0);
    // Touch the backing pages before the first level. A reservation alone
    // still incurs page faults on the first writes to a large point stream.
    auto prepare = [](auto& entries, size_t count)
    {
        if (entries.capacity() < count && entries.empty())
        {
            entries.resize(count);
            entries.clear();
        }
    };
    const bool leaving_snow = !snow && resize_staging;
    if (leaving_snow && !used_vertices && frame_vertices.capacity() > vertex / sizeof(Gpu_vertex))
        std::vector<Gpu_vertex>().swap(frame_vertices);
    // Use the same conservative headroom test as the optional preloads.
    if (!strips.buffers.vertices && spare_video_memory())
        strips.prepare();
    prepare(commands, 2048);
    prepare(casters, 2048);
    prepare(held, snow ? 1024 : 256);
    if (snow && particle_shader)
        particle_runs.reserve(1024);
    if (frame_vertices.size() < 16 * mb / sizeof(Gpu_vertex))
        frame_vertices.resize(16 * mb / sizeof(Gpu_vertex));
    if (snow && !snow_upload)
        prepare(frame_billboards, packed);
    else if (leaving_snow && frame_billboards.empty())
        std::vector<uint8_t>().swap(frame_billboards);
    if (resize_staging && !dense_snow && !used_indices && frame_indices.size() > 12 * mb / sizeof(uint32_t))
        std::vector<uint32_t>().swap(frame_indices);
    if (frame_indices.size() < index_bytes / sizeof(uint32_t))
        frame_indices.resize(index_bytes / sizeof(uint32_t));
    // On large discrete adapters, size the shared buffers once so the first
    // Ctrl+G does not recreate and cycle the geometry pool between pictures.
    const Graphics_choice choice = chosen_graphics;
    const bool standby = !game->options.advanced_renderer && (choice.grass || choice.tessellation) &&
                         spare_video_memory(false, true) >= (4ull << 30);
    const bool grass = game->options.grass || (standby && choice.grass);
    const bool tessellation = game->options.tessellation || (standby && choice.tessellation);
    const uint32_t needed = dense_snow ? 224 * mb : grass ? 128 * mb : vertex + (tessellation ? 16 * mb : 0);
    const uint32_t indices = (dense_snow ? 48 : grass ? 24 : 12) * mb;
    const uint32_t patches = grass || tessellation ? 2 * mb : 0;
    const bool resize = upload_capacity < staging || (resize_staging && upload_capacity != staging);
    const bool fit_scene = resize_staging && (dense_snow || vertex_capacity > 128 * mb || index_capacity > 24 * mb);
    if (!fit_scene && !allocate_snow && !resize && vertex_capacity >= needed && index_capacity >= indices && terrain_capacity >= patches)
        return;
    // Failure to reserve the larger pools leaves normal growth available.
    auto fallback = [snow]()
    {
        if (dense_snow)
        {
            dense_snow = false;
            prepare_geometry(snow);
        }
    };
    // A smaller scene may fit even if the outdoor reservation does not.
    if (!grow(vertex_buffer, vertex_capacity, needed, SDL_GPU_BUFFERUSAGE_VERTEX | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE, true, fit_scene) ||
        !grow(index_buffer, index_capacity, indices, SDL_GPU_BUFFERUSAGE_INDEX | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE, true, fit_scene) ||
        !grow(terrain_buffer, terrain_capacity, patches, SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ, true))
        return fallback();
    if (resize)
    {
        const SDL_GPUTransferBufferCreateInfo info = {SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, staging, 0};
        auto* fresh = SDL_CreateGPUTransferBuffer(device, &info);
        if (!fresh)
            return fallback();
        if (geometry_upload)
            SDL_ReleaseGPUTransferBuffer(device, geometry_upload);
        geometry_upload = fresh;
        upload_capacity = staging;
    }
    // SDL pools the command lists. Allow for the sampler-limited batches
    // of three frames before the first list is returned by the GPU.
    SDL_GPUCommandBuffer* lists[18] = {};
    for (auto& list : lists)
    {
        list = SDL_AcquireGPUCommandBuffer(device);
        if (!list)
            break;
    }
    for (auto* list : lists)
        if (list)
            SDL_CancelGPUCommandBuffer(list);
    // One small copy per buffered frame puts SDL's internal cycling
    // allocations on the loading screen instead of the first turns.
    auto* buffer = SDL_AcquireGPUCommandBuffer(device);
    if (!buffer)
        failed("preparing geometry");
    auto* pass = SDL_BeginGPUCopyPass(buffer);
    for (int i = 0; i < 3; ++i)
    {
        auto* bytes = SDL_MapGPUTransferBuffer(device, geometry_upload, true);
        if (!bytes)
            failed("preparing geometry staging");
        std::memset(bytes, 0, staging);
        SDL_UnmapGPUTransferBuffer(device, geometry_upload);
        for (auto* output : {vertex_buffer, index_buffer, terrain_buffer})
        {
            if (!output)
                continue;
            const SDL_GPUTransferBufferLocation from = {geometry_upload, 0};
            const SDL_GPUBufferRegion to = {output, 0, 4};
            SDL_UploadToGPUBuffer(pass, &from, &to, true);
        }
        if (snow_upload && !snow_map)
        {
            auto* data = SDL_MapGPUTransferBuffer(device, snow_upload, true);
            if (!data)
                failed("preparing snow staging");
            std::memset(data, 0, snow_capacity);
            SDL_UnmapGPUTransferBuffer(device, snow_upload);
            const SDL_GPUTransferBufferLocation from = {snow_upload, 0};
            const SDL_GPUBufferRegion to = {vertex_buffer, 4, 4};
            SDL_UploadToGPUBuffer(pass, &from, &to, false);
        }
    }
    SDL_EndGPUCopyPass(pass);
    // SDL rents uniform blocks from a device pool. Populate it for three
    // busy frames so the first outdoor draws need no new upload heaps.
    const Gpu_vertex_uniforms vertex_data = {};
    const Gpu_fragment_uniforms fragment_data = {};
    for (int i = 0; i < 3 * 1536; ++i)
    {
        SDL_PushGPUVertexUniformData(buffer, 0, &vertex_data, offsetof(Gpu_vertex_uniforms, lighting));
        SDL_PushGPUVertexUniformData(buffer, 1, &vertex_data.lighting, sizeof(Gpu_lighting));
        SDL_PushGPUFragmentUniformData(buffer, 2, &vertex_data.lighting, sizeof(Gpu_lighting));
        SDL_PushGPUFragmentUniformData(buffer, 0, &fragment_data, sizeof(fragment_data));
    }
    if (!SDL_SubmitGPUCommandBuffer(buffer))
        failed("submitting geometry preload");
}
}

static Gpu_texture* create_screen(uint32_t width, uint32_t height, std::unique_ptr<Upscaler> previous, std::unique_ptr<Aether> gi = {}, World_setup* setup = nullptr)
{
    prepare_pipelines(game->options.advanced_renderer, game->options.hdr);
    prepare_geometry(snow_scene);
    if (game->options.shadows)
        prepare_shadows();
    Gpu_texture* screen = game->options.hdr ? create_wide(wide_format, width, height) : gpu_texture_create(Gpu_format::bgra8, width, height, 1, true);
    // Ctrl+G changes the render path, not the requested upscaler. A selected
    // provider can take seconds to initialize, even with a warm driver cache.
    const bool prepare = game->options.advanced_renderer || previous ||
                         (game->options.upscaler != "off" && spare_video_memory());
    if (setup && setup->gi.valid())
        gi = setup->gi.get();
    auto upscaler = setup && setup->upscaler.valid() ? setup->upscaler.get() :
        Upscaler::create(device, width, height, std::move(previous), prepare, game->options.advanced_renderer);
    if (!game->options.advanced_renderer)
    {
        screen->standby = std::move(upscaler);
        screen->standby_gi = std::move(gi);
        return screen;
    }
    Deferred* deferred = screen->deferred = new Deferred;
    // Each surface has an 8-bit index in the G-buffer. Keep a cycling upload
    // and a storage buffer for all 256 entries instead of allocating every pass.
    deferred->surfaces.reserve(256);
    const SDL_GPUBufferCreateInfo storage = {SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ, 256 * sizeof(Gpu_surface), 0};
    const SDL_GPUTransferBufferCreateInfo staging = {SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, storage.size, 0};
    deferred->surface_buffer = SDL_CreateGPUBuffer(device, &storage);
    deferred->surface_upload = SDL_CreateGPUTransferBuffer(device, &staging);
    if (!deferred->surface_buffer || !deferred->surface_upload)
        failed("creating surface buffers");
    deferred->upscaler = std::move(upscaler);
    if (deferred->upscaler)
    {
        width = deferred->upscaler->width;
        height = deferred->upscaler->height;
        deferred->scaled_depth = gpu_texture_create(Gpu_format::depth, width, height, 1, true);
    }
    deferred->albedo = create_wide(surface_format, width, height);
    deferred->light = create_wide(wide_format, width, height);
    deferred->specular = create_wide(surface_format, width, height);
    deferred->motion = create_wide(wide_format, width, height);
    for (Gpu_texture*& geometry : deferred->geometry)
        geometry = create_wide(geometry_format, width, height);
    if (game->options.ambient_occlusion)
        deferred->occlusion = create_occlusion(width, height);
    if (game->options.aether_gi)
    {
        deferred->aether = gi ? std::move(gi) : Aether::prepare_pipelines(device);
        if (deferred->aether && !deferred->aether->initialize(width, height))
            deferred->aether.reset();
        if (deferred->aether)
            deferred->indirect = create_wide(wide_format, width, height, SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
    }
    if (game->options.shadows && game->options.screen_space_shadows)
        deferred->screen_shadow = create_wide(SDL_GPU_TEXTUREFORMAT_R32_FLOAT, width, height, SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET);
    if (game->options.volumetric_lighting)
    {
        for (auto& sky : deferred->sky)
            sky = create_wide(wide_format, 2, 1, SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
        deferred->scattering = create_wide(wide_format, (width + 1) / 2, (height + 1) / 2, SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
    }
    if (!game->options.hdr && !deferred->upscaler && !game->options.motion_blur)
        return screen;
    screen->page = gpu_texture_create(Gpu_format::bgra8, screen->width, screen->height, 1, true);
    if (!game->options.hdr)
    {
        screen->scene = gpu_texture_create(Gpu_format::bgra8, width, height, 1, true);
        return screen;
    }
    screen->scene = create_wide(wide_format, width, height);
    for (Gpu_texture*& level : screen->bloom)
    {
        width = std::max(1u, width / 2);
        height = std::max(1u, height / 2);
        level = create_wide(bloom_format, width, height);
    }
    return screen;
}

static Gpu_texture* menu_screen(uint32_t width, uint32_t height, std::unique_ptr<World_setup> starting)
{
    // Menus rely on 8-bit saturation even when presented through an HDR swapchain.
    auto* page = gpu_texture_create(Gpu_format::bgra8, width, height, 1, true);
    auto* screen = page;
    if (game->options.hdr)
    {
        screen = create_wide(wide_format, width, height);
        screen->page = page;
        screen->paged = true;
    }
    screen->starting = std::move(starting);
    return screen;
}

static Gpu_texture* world_screen(uint32_t width, uint32_t height, World_setup* setup)
{
    Gpu_texture* screen = create_screen(width, height, nullptr, {}, setup);
    // A classic launch with enhanced options selected can compile the
    // first Ctrl+G pipelines during loading. Leave targets, acceleration
    // structures and GI history unallocated until the renderer is active.
    const Graphics_choice choice = chosen_graphics;
    if (!screen->deferred && (choice.aether_gi || choice.shadows || choice.hdr) && spare_video_memory(false, true))
    {
        prepare_pipelines(true, choice.hdr);
        if (choice.shadows)
        {
            shadow_pipeline(false);
            shadow_pipeline(true);
        }
        if (choice.aether_gi && !screen->standby_gi)
            screen->standby_gi = Aether::prepare_pipelines(device, true);
    }
    return screen;
}

Gpu_texture* gpu_screen_create(uint32_t width, uint32_t height, bool starting)
{
    if (!starting)
        return world_screen(width, height, nullptr);
    auto setup = std::make_unique<World_setup>();
    const bool active = game->options.advanced_renderer;
    const Graphics_choice choice = chosen_graphics;
    // These create private contexts on the same device. The render targets,
    // global geometry buffers and draw caches stay on the game thread.
    constexpr auto policy = std::launch::async | std::launch::deferred;
    if (game->options.upscaler != "off" && (active || spare_video_memory()))
        setup->upscaler = std::async(policy, [=] { return Upscaler::create(device, width, height, {}, true, active); });
    if (choice.aether_gi && (active || spare_video_memory(false, true)))
        setup->gi = std::async(policy, [=] { return Aether::prepare_pipelines(device, !active); });
    prepare_geometry(false);
    return menu_screen(width, height, std::move(setup));
}

void gpu_finish_world(Gpu_texture* screen)
{
    if (!screen->starting)
        return;
    flush();
    auto* fresh = world_screen(screen->width, screen->height, screen->starting.get());
    std::swap(*fresh, *screen);
    gpu_texture_release(fresh);
}

Gpu_texture* gpu_texture_create(Gpu_format format, uint32_t width, uint32_t height, uint32_t levels, bool target)
{
    SDL_GPUTextureCreateInfo info = {};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = native_format(format);
    info.usage = format == Gpu_format::depth ? SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET : SDL_GPU_TEXTUREUSAGE_SAMPLER | (target ? SDL_GPU_TEXTUREUSAGE_COLOR_TARGET : 0);
    info.width = width;
    info.height = height;
    info.layer_count_or_depth = 1;
    info.num_levels = levels;
    Gpu_texture* texture = new Gpu_texture;
    texture->handle = SDL_CreateGPUTexture(device, &info);
    if (!texture->handle)
        fatal("Graphics: creating a %ux%u texture of format %d with %u levels failed: %s", width, height, (int)format, levels, SDL_GetError());
    texture->format = format;
    texture->width = width;
    texture->height = height;
    texture->drawn_into = target;
    return texture;
}

void gpu_texture_painted_shadow(Gpu_texture* texture)
{
    texture->painted_shadow = true;
}

void gpu_texture_release(Gpu_texture* texture)
{
    if (!texture)
        return;
    if (texture->parked)
        gpu_texture_release(texture->parked);
    for (auto& [shape, cut] : cuts)
    {
        if (cut.texture != texture)
            continue;
        cut = {};
        ++cuts_unknown;
    }
    released.push_back(texture);
    if (texture->material)
        released.push_back(texture->material);
    if (texture->properties)
        released.push_back(texture->properties);
    if (texture->parallax)
        released.push_back(texture->parallax);
    if (Deferred* deferred = texture->deferred)
    {
        released.insert(released.end(), {deferred->albedo, deferred->light, deferred->specular, deferred->geometry[0], deferred->geometry[1], deferred->motion});
        if (deferred->scaled_depth)
            released.push_back(deferred->scaled_depth);
        if (deferred->indirect)
            released.push_back(deferred->indirect);
        if (deferred->screen_shadow)
            released.push_back(deferred->screen_shadow);
        if (deferred->scattering)
        {
            for (auto sky : deferred->sky)
                released.push_back(sky);
            released.push_back(deferred->scattering);
        }
        if (const Occlusion* occlusion = deferred->occlusion)
            released.insert(released.end(), {occlusion->visibility[0], occlusion->visibility[1], occlusion->meta[0], occlusion->meta[1], occlusion->smoothed[0], occlusion->smoothed[1], occlusion->packed, occlusion->raw});
        texture->deferred = nullptr;
        released_surfaces.push_back(deferred);
    }
    if (texture->page)
        released.push_back(texture->page);
    if (texture->scene)
    {
        released.push_back(texture->scene);
        if (texture->bloom[0])
            released.insert(released.end(), std::begin(texture->bloom), std::end(texture->bloom));
    }
}

void gpu_texture_material(Gpu_texture* texture, Gpu_texture* material, Gpu_texture* parallax, Gpu_texture* properties)
{
    texture->material = material;
    texture->parallax = parallax;
    texture->properties = properties;
}

// Submit complete chunks while decoding the next set. Keep at most one
// previous chunk in flight and drain all uploads before entering the scene.
static void submit_texture_uploads(Upload_batch& batch, bool finish)
{
    auto& previous = batch.previous;
    if (&batch == &frame_uploads && resize_staging)
    {
        prepare_geometry(snow_scene);
        resize_staging = false;
    }
    SDL_GPUFence* next = nullptr;
    if (!batch.items.empty())
    {
        auto* buffer = SDL_AcquireGPUCommandBuffer(device);
        if (!buffer)
            failed("starting texture preload");
        run_uploads(buffer, batch, true);
        next = SDL_SubmitGPUCommandBufferAndAcquireFence(buffer);
        if (!next)
            failed("submitting texture preload");
        batch.items.clear();
        batch.bytes = 0;
    }
    auto retire = [](SDL_GPUFence* fence)
    {
        if (!fence)
            return;
        if (!SDL_WaitForGPUFences(device, true, &fence, 1))
            failed("waiting for texture preload");
        SDL_ReleaseGPUFence(device, fence);
    };
    retire(previous);
    previous = next;
    if (finish)
    {
        retire(previous);
        previous = nullptr;
        if (batch.staging)
        {
            SDL_ReleaseGPUTransferBuffer(device, batch.staging);
            batch.staging = nullptr;
        }
    }
}

void gpu_finish_uploads(bool model)
{
    submit_texture_uploads(model ? model_uploads : frame_uploads, true);
}

void gpu_texture_upload(Gpu_texture* texture, uint32_t level, uint32_t width, uint32_t height, std::vector<uint8_t> data, bool model)
{
    // Recorded draws must still see the old contents.
    if (texture->pending)
        flush();
    if (texture->format == Gpu_format::bgra8 && width && height && width <= 16 && height <= 16 && data.size() >= width * height * 4)
    {
        // Packed materials store metalness in alpha. Forcing opacity here
        // would remove the entire diffuse bounce on uncompressed overrides.
        uint32_t bgra[4] = {};
        for (uint32_t i = 0; i < width * height; ++i)
            for (int j = 0; j < 4; ++j)
                bgra[j] += data[i * 4 + j];
        texture->average = 0;
        for (int j = 0; j < 4; ++j)
            texture->average |= (bgra[j] / (width * height)) << (8 * j);
    }
    // The 1x1 mip is a constant block. Read the endpoints of our compressor's
    // mode 6/5 BC7 or two BC4 channels without decompressing the full texture.
    if (width == 1 && height == 1 && data.size() >= 16)
    {
        if (texture->format == Gpu_format::bc7)
        {
            uint64_t bits;
            std::memcpy(&bits, data.data(), sizeof(bits));
            texture->average = 0xff000000;
            for (int j = 0; j < 3; ++j)
            {
                uint32_t offset = (data[0] & 64 ? 7 : 8) + 14 * j;
                uint32_t value = uint32_t(((bits >> offset) & 127) + ((bits >> (offset + 7)) & 127));
                texture->average |= value << (16 - 8 * j);
            }
        }
        else if (texture->format == Gpu_format::bc5)
            texture->average = data[0] | (uint32_t(data[8]) << 24);
    }
    // The whole level can exceed the 32-bit copy buffer range. Bound staging
    // memory while the previous transfer completes.
    auto& batch = model ? model_uploads : frame_uploads;
    if (batch.bytes + data.size() > (128u << 20))
        submit_texture_uploads(batch, false);
    batch.bytes += data.size();
    batch.items.push_back({texture, level, width, height, std::move(data)});
}

namespace
{
// The game bakes the camera into each draw and skins characters on the CPU.
// Match unchanged topology and UVs, then distinguish instances by world position.
void track_motion(Command& command, std::span<const Gpu_vertex> vertices, std::span<const uint32_t> indices)
{
    Gpu_draw& draw = command.draw;
    if (!draw.deferred || draw.pipeline.surface != surface_finished || !command.index_count)
        return;
    Deferred& world = *draw.deferred;
    auto& uniforms = draw.vertex;
    uint64_t key = reinterpret_cast<uintptr_t>(draw.textures[0]);
    auto append = [&](uint64_t value) { key = (key ^ value) * 1099511628211ull; };
    append(draw.fragment.scene[2]);
    const size_t vertex_count = command.mesh ? command.mesh->positions.size() : vertices.size();
    append(vertex_count);
    append(indices.size());
    Pose pose;
    std::copy_n(uniforms.world_view, 16, pose.matrix);
    float centre[3] = {};
    const bool rigid = command.mesh != nullptr;
    bool deform = !command.generated && !rigid;
    if (rigid)
    {
        // Shared geometry never deforms. Match instances by the same nearest
        // centre test and keep per-object transforms for the motion buffer.
        append(reinterpret_cast<uintptr_t>(command.mesh));
        std::copy_n(command.mesh->sum, 3, centre);
    }
    else
    {
        for (uint32_t i = 0; i < draw.fragment.test[2]; ++i)
            if (uniforms.coordinates[i][0] == 3 && !uniforms.coordinates[i][1])
                deform = false;
        if (deform)
        {
            pose.first = world.positions.size();
            pose.count = vertices.size();
            world.positions.resize(pose.first + pose.count);
        }
        // Geometry is immutable, but a strip can change materials. Reuse
        // the index and UV hash only with the same incoming material key.
        auto* strip = command.cached ? &strips.slots[strips.slot[command.first_vertex]] : nullptr;
        if (strip && strip->tracked && strip->prefix == key)
        {
            key = strip->key;
            std::copy_n(strip->sum, 3, centre);
            if (deform)
                std::copy_n(strips.positions.data() + strip->vertex, pose.count, world.positions.data() + pose.first);
        }
        else
        {
            const uint64_t prefix = key;
            size_t index = 0;
            for (; index + 1 < indices.size(); index += 2)
            {
                uint64_t pair;
                std::memcpy(&pair, indices.data() + index, sizeof(pair));
                append(pair);
            }
            if (index < indices.size())
                append(indices[index]);
            __m128 sum = _mm_setzero_ps();
            for (size_t i = 0; i < vertices.size(); ++i)
            {
                const Gpu_vertex& vertex = vertices[i];
                uint64_t uv;
                std::memcpy(&uv, vertex.uv[0], sizeof(uv));
                append(uv);
                const float* p = vertex.position;
                if (deform)
                    world.positions[pose.first + i] = {p[0], p[1], p[2]};
                if (strip)
                    strips.positions[strip->vertex + i] = {p[0], p[1], p[2]};
                sum = _mm_add_ps(sum, _mm_loadu_ps(p));
            }
            std::memcpy(centre, &sum, sizeof(centre));
            if (strip)
            {
                strip->tracked = true;
                strip->prefix = prefix;
                strip->key = key;
                std::copy_n(centre, 3, strip->sum);
            }
        }
    }
    const Camera_view& camera = world.camera;
    for (int i = 0; i < 3; ++i)
    {
        const float* m = pose.matrix + i;
        float view = m[12] + (centre[0] * m[0] + centre[1] * m[4] + centre[2] * m[8]) / vertex_count;
        if (camera.known)
        {
            pose.centre[i] += camera.position[i];
            for (int j = 0; j < 3; ++j)
                pose.centre[j] += view * camera.axes[i][j];
        }
        else
            pose.centre[i] = view;
    }
    Pose* best = nullptr;
    float nearest = camera.known ? 250.f * 250 : 1e30f;
    auto& previous = world.previous_poses;
    for (uint32_t index = previous.bucket(key).first; index;)
    {
        auto& entry = previous.entries[index - 1];
        index = entry.next;
        Pose& other = entry.pose;
        if (entry.key != key || other.used)
            continue;
        float distance = 0;
        for (int i = 0; i < 3; ++i)
        {
            const float delta = pose.centre[i] - other.centre[i];
            distance += delta * delta;
        }
        if (distance < nearest)
        {
            nearest = distance;
            best = &other;
        }
    }
    uniforms.mode[3] = 0;
    if (best)
    {
        best->used = true;
        std::copy_n(best->matrix, 16, uniforms.previous_world_view);
        std::copy_n(world.previous_projection, 4, uniforms.previous_projection);
        uniforms.motion[2] = 1.f / world.motion->width;
        uniforms.motion[3] = 1.f / world.motion->height;
        for (int i = 0; i < 2; ++i)
            uniforms.motion[i] = world.jitter_delta[i] * uniforms.motion[i + 2];
        uniforms.mode[3] = draw.fragment.scene[2] == surface_grass ? 2 : 1;
        if (deform && best->count == pose.count &&
            std::memcmp(world.previous_positions.data() + best->first, world.positions.data() + pose.first, pose.count * sizeof(world.positions[0])))
        {
            // Use the unused fourth coordinate set for previous skinned positions.
            uniforms.mode[3] = 2;
            // A changed pose needs private UV3 storage. Never modify a
            // strip that another draw or the ray worker can still read.
            if (command.cached)
            {
                auto copy = gpu_allocate(vertices.size(), indices.size());
                std::copy(vertices.begin(), vertices.end(), copy.vertices.begin());
                std::copy(indices.begin(), indices.end(), copy.indices.begin());
                command.first_vertex = uint32_t(used_vertices - vertices.size());
                command.first_index = uint32_t(used_indices - indices.size());
                command.cached = false;
            }
            for (size_t i = 0; i < vertices.size(); ++i)
                std::copy_n(world.previous_positions[best->first + i].data(), 3, frame_vertices[command.first_vertex + i].uv[3]);
        }
    }
    world.poses.add(key, pose);
}
}

// Reject legacy shadow composites before routing. They can arrive both before
// lighting and after it on blended ground. Keep interface and offscreen draws.
bool original_shadow(const Gpu_draw& draw)
{
    const auto& state = draw.pipeline;
    if (!draw.target->deferred || !state.blend || draw.vertex.mode[0] ||
        draw.vertex.projection[11] != 1 || draw.vertex.projection[15] != 0)
        return false;
    for (const Gpu_texture* texture : draw.textures)
        if (texture && texture->painted_shadow)
            return true;
    if (state.depth_write || state.source != 1 || state.blend_operation != 1)
        return false;
    if (state.destination == 4 && draw.textures[0] && draw.textures[0]->drawn_into)
        return true;
    return draw.depth && state.depth_test && state.topology == 4 && state.colour_write == 0xf &&
           (state.destination == 3 || state.destination == 4);
}

void mesh_bounds(std::span<const Gpu_vertex> vertices, const Gpu_mesh* mesh, Strip_cache::Entry* entry, float* minimum, float* maximum)
{
    if (entry && entry->bounded)
    {
        std::copy_n(entry->low, 3, minimum);
        std::copy_n(entry->high, 3, maximum);
    }
    else if (mesh)
    {
        std::copy_n(mesh->low, 3, minimum);
        std::copy_n(mesh->high, 3, maximum);
    }
    else
    {
        __m128 low = _mm_loadu_ps(vertices.front().position), high = low;
        for (const Gpu_vertex& vertex : vertices.subspan(1))
        {
            const __m128 point = _mm_loadu_ps(vertex.position);
            low = _mm_min_ps(point, low);
            high = _mm_max_ps(point, high);
        }
        std::memcpy(minimum, &low, 3 * sizeof(float));
        std::memcpy(maximum, &high, 3 * sizeof(float));
        if (entry)
        {
            entry->bounded = true;
            std::copy_n(minimum, 3, entry->low);
            std::copy_n(maximum, 3, entry->high);
        }
    }
}

// Only nearby props and actors occlude the local fill. Classify a whole draw
// in model space, never individual fragments of its camera-facing silhouette.
void bound_caster(Command& command, std::span<const Gpu_vertex> vertices)
{
    if (vertices.empty() || command.draw.pipeline.surface != surface_finished || !game->options.shadows)
        return;
    command.bounded = true;
    auto* entry = command.cached ? &strips.slots[strips.slot[command.first_vertex]] : nullptr;
    mesh_bounds(vertices, command.mesh, entry, command.low, command.high);
    float diagonal = 0;
    for (int i = 0; i < 3; ++i)
    {
        const float* axis = command.draw.vertex.world_view + 4 * i;
        const float length = command.high[i] - command.low[i];
        diagonal += dot3(axis, axis) * length * length;
    }
    command.compact = diagonal < 650 * 650;
}

void gpu_release_meshes(Gpu_mesh_buffers* buffers)
{
    if (!buffers)
        return;
    flush();
    if (buffers->vertices)
        SDL_ReleaseGPUBuffer(device, buffers->vertices);
    if (buffers->indices)
        SDL_ReleaseGPUBuffer(device, buffers->indices);
    delete buffers;
}

// Upload the complete set of detail levels once. A tree may appear dozens of
// times in a frame, but only the transforms differ between its instances.
Gpu_mesh_buffers* gpu_load_meshes(std::span<Gpu_mesh*> meshes)
{
    size_t vertices = 0, indices = 0;
    for (auto* mesh : meshes)
    {
        if (mesh->vertices.empty() || mesh->indices.empty())
            return nullptr;
        vertices += mesh->vertices.size();
        indices += mesh->indices.size();
    }
    const size_t bytes = vertices * sizeof(Gpu_vertex) + indices * sizeof(uint32_t);
    if (!vertices || !indices || bytes > UINT32_MAX)
        return nullptr;
    const uint32_t vb = uint32_t(vertices * sizeof(Gpu_vertex)), ib = uint32_t(indices * sizeof(uint32_t));
    const SDL_GPUBufferCreateInfo vertex_info = {SDL_GPU_BUFFERUSAGE_VERTEX, vb, 0}, index_info = {SDL_GPU_BUFFERUSAGE_INDEX, ib, 0};
    auto* buffers = new Gpu_mesh_buffers;
    buffers->vertices = SDL_CreateGPUBuffer(device, &vertex_info);
    buffers->indices = SDL_CreateGPUBuffer(device, &index_info);
    const SDL_GPUTransferBufferCreateInfo info = {SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, vb + ib, 0};
    auto* upload = SDL_CreateGPUTransferBuffer(device, &info);
    auto* data = upload && buffers->vertices && buffers->indices ? static_cast<uint8_t*>(SDL_MapGPUTransferBuffer(device, upload, false)) : nullptr;
    if (!data)
    {
        // Fall back to the dynamic geometry path if the entire pack cannot fit.
        if (upload)
            SDL_ReleaseGPUTransferBuffer(device, upload);
        gpu_release_meshes(buffers);
        log_line("Static mesh allocation failed. Using frame buffers.");
        return nullptr;
    }
    uint32_t first_vertex = 0, first_index = 0;
    for (auto* mesh : meshes)
    {
        std::memcpy(data + first_vertex * sizeof(Gpu_vertex), mesh->vertices.data(), mesh->vertices.size() * sizeof(Gpu_vertex));
        std::memcpy(data + vb + first_index * sizeof(uint32_t), mesh->indices.data(), mesh->indices.size() * sizeof(uint32_t));
        mesh->buffers = buffers;
        mesh->first_vertex = first_vertex;
        mesh->first_index = first_index;
        first_vertex += uint32_t(mesh->vertices.size());
        first_index += uint32_t(mesh->indices.size());
        std::copy_n(mesh->vertices.front().position, 3, mesh->low);
        std::copy_n(mesh->low, 3, mesh->high);
        for (const Gpu_vertex& v : mesh->vertices)
            for (int i = 0; i < 3; ++i)
            {
                mesh->low[i] = std::min(mesh->low[i], v.position[i]);
                mesh->high[i] = std::max(mesh->high[i], v.position[i]);
                mesh->sum[i] += v.position[i];
            }
    }
    SDL_UnmapGPUTransferBuffer(device, upload);
    auto* buffer = SDL_AcquireGPUCommandBuffer(device);
    if (!buffer)
        failed("preparing static meshes");
    auto* pass = SDL_BeginGPUCopyPass(buffer);
    const SDL_GPUTransferBufferLocation from_vertices = {upload, 0}, from_indices = {upload, vb};
    const SDL_GPUBufferRegion to_vertices = {buffers->vertices, 0, vb}, to_indices = {buffers->indices, 0, ib};
    SDL_UploadToGPUBuffer(pass, &from_vertices, &to_vertices, false);
    SDL_UploadToGPUBuffer(pass, &from_indices, &to_indices, false);
    SDL_EndGPUCopyPass(pass);
    if (!SDL_SubmitGPUCommandBuffer(buffer))
        failed("uploading static meshes");
    SDL_ReleaseGPUTransferBuffer(device, upload);
    // Keep full CPU geometry for the dynamic fallback if upload failed.
    // Resident packs use clamped UVs. Bounds and motion centres above
    // are computed from the original vertices, in the original order.
    for (auto* mesh : meshes)
    {
        mesh->positions.resize(mesh->vertices.size());
        for (size_t i = 0; i < mesh->vertices.size(); ++i)
            std::memcpy(mesh->positions[i].data(), mesh->vertices[i].position, 3 * sizeof(float));
        std::vector<Gpu_vertex>(1, mesh->vertices.front()).swap(mesh->vertices);
    }
    return buffers;
}

Gpu_geometry gpu_strip(std::span<const uint8_t> vertices, std::span<const uint8_t> indices, bool& hit)
{
    if (!strips.buffers.vertices)
        return {};
    const uint32_t points = uint32_t(vertices.size() / 36);
    const uint32_t elements = uint32_t(indices.size() / 2 - 2) * 3;
    // The page offset separates instances that share a model but have
    // different colours. Always check both byte spans before reuse.
    uint32_t key = uint32_t(reinterpret_cast<uintptr_t>(vertices.data()) >> 2);
    key = (key ^ (points * 31u + elements)) * 2654435761u;
    auto& entry = strips.slots[key >> 18];
    if (entry.vertices)
    {
        if (points != entry.vertices || elements != entry.indices ||
            std::memcmp(strips.raw_vertices.data() + entry.vertex * 36, vertices.data(), vertices.size()) ||
            std::memcmp(strips.raw_indices.data() + entry.source, indices.data(), indices.size()))
            return {};
        hit = true;
    }
    else
    {
        if (strips.vertex_count + points > strips.vertex_limit || strips.index_count + elements > strips.index_limit)
            return {};
        entry = {strips.vertex_count, points, strips.index_count, elements, strips.source_bytes};
        strips.slot[entry.vertex] = uint16_t(key >> 18);
        std::memcpy(strips.raw_vertices.data() + entry.vertex * 36, vertices.data(), vertices.size());
        std::memcpy(strips.raw_indices.data() + entry.source, indices.data(), indices.size());
        strips.vertex_count += points;
        strips.index_count += elements;
        strips.source_bytes += uint32_t(indices.size());
    }
    return {std::span(strips.vertices).subspan(entry.vertex, points), std::span(strips.indices).subspan(entry.index, elements)};
}

void gpu_bounds(const Gpu_geometry& geometry, bool cached, float* minimum, float* maximum)
{
    auto* entry = cached ? &strips.slots[strips.slot[geometry.vertices.data() - strips.vertices.data()]] : nullptr;
    mesh_bounds(geometry.vertices, nullptr, entry, minimum, maximum);
}

Gpu_geometry gpu_allocate(size_t vertices, size_t indices)
{
    // Keep the high water mark. Draws fill these streams completely, so
    // clearing them on every append would write the same memory twice.
    used_vertices += vertices;
    used_indices += indices;
    // The ray worker reads only earlier ranges of both arrays. It must
    // finish before either vector can change size or move.
    if (tracing.valid() && (frame_vertices.size() < used_vertices || frame_indices.size() < used_indices))
        finish_triangles();
    if (frame_vertices.size() < used_vertices)
        frame_vertices.resize(used_vertices);
    if (frame_indices.size() < used_indices)
        frame_indices.resize(used_indices);
    return {std::span(frame_vertices).first(used_vertices).last(vertices), std::span(frame_indices).first(used_indices).last(indices)};
}

void gpu_draw(const Gpu_draw& draw, const std::vector<Gpu_vertex>& vertices, std::span<const uint32_t> indices)
{
    const auto geometry = gpu_allocate(vertices.size(), indices.size());
    std::copy(vertices.begin(), vertices.end(), geometry.vertices.begin());
    std::copy(indices.begin(), indices.end(), geometry.indices.begin());
    gpu_submit(draw, geometry, 0);
}

static void submit(const Gpu_draw& draw, std::span<const Gpu_vertex> vertices, std::span<const uint32_t> indices, uint32_t address, const Gpu_mesh* mesh, std::span<const uint8_t> billboards = {}, bool cached = false, const Particle_uniforms* particles = nullptr)
{
    const size_t first_vertex = mesh ? mesh->first_vertex : cached ? vertices.data() - strips.vertices.data() : used_vertices - vertices.size();
    const size_t first_index = mesh ? mesh->first_index : cached ? indices.data() - strips.indices.data() : used_indices - indices.size();
    if (indices.empty() || (game->options.shadows && original_shadow(draw)))
    {
        if (!mesh && !cached)
        {
            used_vertices = first_vertex;
            used_indices = first_index;
        }
        return;
    }
    if (game->options.focus_interactions && draw.depth && draw.pipeline.depth_write && !draw.vertex.mode[0] && draw.vertex.projection[11])
        focus_camera(draw);
    Command command;
    command.mesh = mesh;
    command.cached = cached;
    command.first_vertex = (uint32_t)first_vertex;
    command.first_index = (uint32_t)first_index;
    command.index_count = (uint32_t)indices.size();
    command.draw = draw;
    if (!billboards.empty())
    {
        // RenderD3D submits the same local quad indices for each snow batch.
        // Share a validated prefix of this frame's longest list. Keep the
        // guest buffer and the original upload when the bytes differ.
        if (command.index_count <= billboard_indices &&
            std::memcmp(frame_indices.data() + billboard_first, indices.data(), indices.size_bytes()) == 0)
        {
            command.first_index = billboard_first;
            used_indices = first_index;
        }
        else if (command.index_count > billboard_indices)
        {
            billboard_first = command.first_index;
            billboard_indices = command.index_count;
        }
        command.draw.pipeline.billboard = particles ? 2 : 1;
        command.first_vertex = snow_bytes + uint32_t(frame_billboards.size());
        if (particles)
        {
            particle_runs.push_back({*particles, command.first_vertex, uint32_t(billboards.size() / sizeof(Gpu_particle))});
            command.first_vertex = uint32_t(particle_runs.size() - 1);
        }
        const bool fits = snow_upload && frame_billboards.empty() && billboards.size() <= snow_capacity - snow_bytes;
        if (fits && !snow_map)
            snow_map = static_cast<uint8_t*>(SDL_MapGPUTransferBuffer(device, snow_upload, true));
        if (fits && snow_map)
        {
            std::memcpy(snow_map + snow_bytes, billboards.data(), billboards.size());
            snow_bytes += uint32_t(billboards.size());
        }
        else
            frame_billboards.insert(frame_billboards.end(), billboards.begin(), billboards.end());
    }
    const uint32_t count = mesh ? uint32_t(mesh->positions.size()) :
                           particles ? uint32_t(billboards.size() / sizeof(Gpu_particle)) * 4 :
                           billboards.empty() ? (uint32_t)vertices.size() : (uint32_t)billboards.size() / billboard_stride;
    route_draw(command, vertices.front(), count);
    bound_caster(command, vertices);
    // Select a wrapped single-stage world surface only. Apply the same UV
    // transform as fixed_vertex before deciding if a material repeats.
    const auto& pass = command.draw;
    const auto& sampler = pass.samplers[0];
    const auto* coordinates = pass.vertex.coordinates[0];
    const bool solid_tile = pass.deferred && (pass.fragment.scene[2] == surface_split || pass.fragment.scene[2] == surface_lit);
    // Transparent ground is held until after lighting. Keep its original alpha
    // and sample its diffuse colour like the solid ground on either side.
    const bool verge = command.held && pass.tiling == Tile_mode::natural &&
                       pass.pipeline.source == 5 && pass.pipeline.destination == 6 && surface_kind(pass) == surface_split;
    if (pass.tiling != Tile_mode::authored && (solid_tile || verge) && !pass.fragment.test[0] &&
        sampler.address_u == 1 && sampler.address_v == 1 && !coordinates[1] && !coordinates[3])
    {
        const float* m = pass.vertex.texture_transform[0];
        for (const auto& vertex : vertices)
        {
            const float* uv = vertex.uv[coordinates[0] & 3];
            const float u = coordinates[2] ? uv[0]*m[0] + uv[1]*m[4] + m[8] : uv[0];
            const float v = coordinates[2] ? uv[0]*m[1] + uv[1]*m[5] + m[9] : uv[1];
            if (u < -0.01f || u > 1.01f || v < -0.01f || v > 1.01f)
            {
                auto& fragment = command.draw.fragment;
                fragment.scene[1] |= (uint32_t)pass.tiling;
                // Adjacent wall panels restart their UVs at different integer
                // offsets. Anchor the variation in the world across those seams.
                // These single-stage draws never use the last two bump stages.
                const Deferred* world = pass.deferred ? pass.deferred : held_over;
                if (world && world->camera.known && pass.tessellation < 0 && !pass.grass)
                {
                    const auto& camera = world->camera;
                    constexpr float axes[2][3] = {{0.0036f, 0, -0.0036f}, {0.0021f, 0.0042f, 0.0021f}};
                    for (int j = 0; j < 2; ++j)
                    {
                        float* axis = fragment.bump[j + 2];
                        for (int i = 0; i < 3; ++i)
                            axis[i] = dot3(camera.axes[i], axes[j]);
                        axis[3] = dot3(camera.position, axes[j]);
                    }
                    fragment.scene[1] |= 256;
                }
                break;
            }
        }
    }
    for (Gpu_texture* texture : {command.draw.target, draw.depth, draw.textures[0], draw.textures[1], draw.textures[2], draw.textures[3]})
    {
        if (texture)
            texture->pending = true;
        if (texture && texture->material)
            texture->material->pending = true;
        if (texture && texture->properties)
            texture->properties->pending = true;
        if (texture && texture->parallax)
            texture->parallax->pending = true;
    }
    auto& queue = command.held ? held : commands;
    if (!billboards.empty())
    {
        queue.push_back(command);
        return;
    }
    const auto& options = game->options;
    const bool tessellate = options.tessellation && draw.tessellation >= 0;
    const bool grass = options.grass && draw.grass && draw.pipeline.depth_write;
    const bool terrain_draw = !mesh && terrain_pipeline && !draw.vertex.mode[0] && !draw.vertex.lighting.use[0] && draw.pipeline.depth_test && draw.pipeline.topology == 4;
    auto generate = [&](bool blades)
    {
        const uint32_t first = (uint32_t)terrain.patches.size();
        if (tracing.valid())
            finish_triangles();
        terrain.add(draw, vertices, indices, blades);
        if (terrain.patches.size() == first)
            return false;
        command.generated = true;
        command.first_index = first;
        command.index_count = (uint32_t)terrain.patches.size() - first;
        return true;
    };
    if (terrain_draw && tessellate)
        generate(false);
    if (command.draw.pipeline.surface == surface_finished && command.draw.deferred && command.draw.deferred->aether &&
        command.index_count && !draw.fragment.test[0])
    {
        // Capture lamp associations while the game's vertex buffer is still
        // current. The worker reads only immutable host geometry and draw data.
        if (tracing.valid())
            finish_triangles();
        auto& trace = trace_draws.emplace_back();
        trace.scene = command.draw.deferred->aether.get();
        trace.mesh = mesh;
        trace.cached = cached;
        std::copy_n(draw.vertex.world_view, 16, trace.view);
        if (const auto* lamps = vertex_lamps(address, vertices.front(), trace.view, command.draw.deferred->camera))
            trace.scene->add_lamps(*lamps, fixtures);
        const Gpu_texture* t = draw.textures[0];
        const Gpu_texture* values = t ? t->properties : nullptr;
        if (!values && t && t->material && t->material->format == Gpu_format::bgra8)
            values = t->material;
        trace.colour = t ? t->average : 0xff888888;
        trace.properties = trace_properties(values ? values->average : 204, command.draw.fixture);
        trace.emission = command.draw.emission;
        trace.vertex = uint32_t(first_vertex);
        trace.vertices = count;
        trace.index = uint32_t(first_index);
        trace.indices = uint32_t(indices.size());
        trace.patch = command.generated ? command.first_index : 0;
        trace.patches = command.generated ? command.index_count : 0;
    }
    if (terrain_draw && grass && !command.generated)
    {
        track_motion(command, vertices, indices);
        queue.push_back(command);
        // Blended verges are normally held until after lighting. Their blades
        // are solid and need the same depth, motion and sun as the rest of the world.
        Deferred* world = command.held ? held_over : command.draw.deferred;
        if (!world || world->done)
            return;
        const int index = surface_index(draw, surface_grass, world->surfaces);
        if (index < 0 || !generate(true))
            return;
        command.start = command.held = false;
        command.draw.deferred = world;
        command.draw.pipeline.surface = surface_finished;
        command.draw.pipeline.blend = 0;
        command.draw.pipeline.cull = 1;
        command.draw.fragment.test[0] = 0;
        command.draw.fragment.scene[1] = 0;
        command.draw.fragment.scene[2] = surface_grass;
        command.draw.fragment.scene[3] = index;
        track_motion(command, vertices, indices);
        commands.push_back(command);
        return;
    }
    track_motion(command, vertices, indices);
    queue.push_back(command);
}

bool gpu_can_instance_points()
{
    return particle_shader && snow_scene;
}

bool gpu_submit_particles(const Gpu_draw& draw, const Gpu_vertex& first, std::span<const Gpu_particle> points,
                          const float* basis, uint32_t colour, bool double_precision, std::span<const uint16_t, 6> quad)
{
    if (!gpu_can_instance_points() || points.empty() || draw.pipeline.surface || !draw.pipeline.blend ||
        draw.pipeline.source != 5 || draw.pipeline.depth_write || draw.tessellation >= 0 || draw.grass)
        return false;
    // Only forward transparent draws qualify. Check both target formats
    // before omitting any guest expansion, since routing can resolve HDR.
    auto state = draw.pipeline;
    state.billboard = 2;
    for (uint32_t wide = 0; wide <= uint32_t(game->options.hdr); ++wide)
    {
        state.wide = wide;
        if (!pipeline_of(state))
            return false;
    }
    Particle_uniforms data = {};
    for (int i = 0; i < 4; ++i)
    {
        std::memcpy(data.corners[i], basis + i * 3, 3 * sizeof(float));
        // Match DXGI UNORM rounding before the pixel shader blends the snow.
        data.tint[i] = float((colour >> (8 * i)) & 255) / 255.f;
    }
    data.corners[0][3] = double_precision ? 1.f : 0.f;
    auto geometry = gpu_allocate(1, 6);
    geometry.vertices.front() = first;
    std::copy(quad.begin(), quad.end(), geometry.indices.begin());
    submit(draw, geometry.vertices, geometry.indices, 0, nullptr,
           {reinterpret_cast<const uint8_t*>(points.data()), points.size_bytes()}, false, &data);
    return true;
}

void gpu_submit(const Gpu_draw& draw, Gpu_geometry geometry, uint32_t address, std::span<const uint8_t> billboards, bool cached)
{
    submit(draw, geometry.vertices, geometry.indices, address, nullptr, billboards, cached);
}

void gpu_draw(const Gpu_draw& draw, const Gpu_mesh& mesh, uint32_t index_count)
{
    const auto indices = std::span<const uint32_t>(mesh.indices).first(std::min<size_t>(index_count, mesh.indices.size()));
    if (mesh.buffers)
        submit(draw, mesh.vertices, indices, 0, &mesh);
    else
        gpu_draw(draw, mesh.vertices, indices);
}

void gpu_clear(Gpu_texture* target, Gpu_texture* depth, uint32_t flags, uint32_t colour, float z, uint32_t stencil)
{
    // Surfaces already drawn are lit before their picture or depth goes away.
    if (target->deferred && !target->deferred->done && !target->deferred->solids.empty() && !target->resolved)
        light_surfaces(*target->deferred, target->scene ? target->scene : target);
    begin_picture(target, (flags & 1) != 0);
    if (target->starting && target->paged)
        target = target->page;
    else if (target->scene)
    {
        if (flags & 1)
            target->resolved = target->world = false;
        if (target->paged)
            target = target->page;
        else if (!target->resolved)
        {
            if (depth && target->deferred->scaled_depth)
                depth = target->deferred->scaled_depth;
            target = target->scene;
        }
    }
    Command command;
    command.clear = true;
    command.clear_flags = depth ? flags : flags & 1;
    command.clear_colour = colour;
    command.clear_depth = z;
    command.clear_stencil = stencil;
    command.draw.target = target;
    command.draw.depth = depth;
    target->pending = true;
    if (depth)
        depth->pending = true;
    commands.push_back(command);
}

void gpu_reset_strips()
{
    if (strips.vertex_count)
    {
        flush();
        strips.clear();
    }
}

void gpu_inventory_menu()
{
    // The same archive also opens over live gameplay.
    loadout = briefing_scene;
}

void gpu_enter_level(const char* scene)
{
    loadout = false;
    // InventoryMenu.zip is shared with the in-game inventory and leaves the enclosing scene intact.
    briefing_scene = std::string_view(scene).ends_with("_briefing.zip") || std::strcmp(scene, "scenes\\mainmenu.zip") == 0;
    const bool snow = std::strstr(scene, "scenes\\c2-") || std::strstr(scene, "scenes\\c3-");
    // Instanced points fit the standard 48 MiB ring. Reserve the large
    // fallback only on discrete GPUs that need CPU-expanded billboards.
    MEMORYSTATUSEX memory = {};
    memory.dwLength = sizeof(memory);
    constexpr uint64_t gib = 1ull << 30;
    const bool dense = device && !particle_shader && std::strstr(scene, "scenes\\c3-2a\\") && GlobalMemoryStatusEx(&memory) &&
                       memory.ullAvailPhys >= 8 * gib && memory.ullAvailPageFile >= 8 * gib &&
                       spare_video_memory(false, true) >= 3 * gib;
    if (snow != snow_scene || dense != dense_snow)
    {
        snow_scene = snow;
        dense_snow = dense;
        resize_staging = true;
    }
    forget_lamps();
    shadow_light = {};
    cascade_light = {};
    // Fixed world-space sun, independent of lamps, shadow projections and portal flags.
    if (std::strstr(scene, "c0-1"))
        cascade_light = {true, true, {-0.47f, -0.80f, 0.36f}};
    else if (std::strstr(scene, "c1-1"))
        // Back-project the disc painted on Anathema's sky through its camera.
        cascade_light = {true, true, {-0.798f, -0.586f, -0.140f}};
    normalise3(cascade_light.direction);
    ++scene_generation;
}

bool gpu_shadow_light(float* direction)
{
    std::copy(cascade_light.direction, cascade_light.direction + 3, direction);
    return game->options.shadows;
}

void gpu_set_occluders(std::span<const Gpu_occluder> level)
{
    fixture_parts.clear();
    fixtures.clear();
    level_geometry.assign(level.begin(), level.end());
    for (size_t first = 0, last; first < level.size(); first = last)
    {
        const uint32_t object = level[first].object;
        bool lit = false;
        for (last = first; last < level.size() && level[last].object == object; ++last)
            lit |= level[last].emission != 0;
        if (!lit)
            continue;
        Lamp_fixture fixture = {object, {FLT_MAX, FLT_MAX, FLT_MAX}, {-FLT_MAX, -FLT_MAX, -FLT_MAX}};
        for (size_t i = first; i < last; ++i)
        {
            const auto& part = level_geometry[i];
            fixture_parts.emplace(shape_of(part.vertices, part.first), &part);
            if (!part.emission || !part.mesh)
                continue;
            for (const auto& p : part.mesh->positions)
                for (int axis = 0; axis < 3; ++axis)
                {
                    const auto& m = part.world;
                    const float v = m[3][axis] + p[0] * m[0][axis] + p[1] * m[1][axis] + p[2] * m[2][axis];
                    fixture.low[axis] = std::min(fixture.low[axis], v);
                    fixture.high[axis] = std::max(fixture.high[axis], v);
                }
        }
        if (fixture.low[0] <= fixture.high[0] && object <= 0xffff)
            fixtures.push_back(fixture);
    }
    if (!level.empty())
        return;
    // The meshes are about to go.
    hidden_casters.clear();
    cuts.clear();
    cuts_unknown = 0;
    finish_triangles();
}

bool gpu_cut_known(uint32_t vertices, const float* first)
{
    const auto [found, added] = cuts.try_emplace(shape_of(vertices, first));
    cuts_unknown += added;
    return found->second.known;
}

void gpu_choose(const Graphics_choice& choice)
{
    chosen_graphics = choice;
}

// The host thread owns the incoming choices. Keep every preference, even when apply_options masks it.
bool gpu_toggle_renderer()
{
    Graphics_choice choice = chosen_graphics;
    choice.advanced_renderer = !choice.advanced_renderer;
    gpu_choose(choice);
    return choice.advanced_renderer;
}

void gpu_present(Gpu_texture* target)
{
    if (game->options.focus_interactions || game->options.intro_monologue)
        focus_present(target, target->width, target->height);
    if (game->options.modern_inventory)
        wheel_present(target, target->width, target->height);
    Deferred* deferred = target->deferred;
    if (deferred && !deferred->done && !deferred->solids.empty() && !target->resolved)
        light_surfaces(*deferred, target->scene ? target->scene : target);
    if (target->scene)
    {
        if (!target->resolved && !target->paged)
            resolve_scene(target);
        target->had_world = target->world;
        target->resolved = target->world = target->begun = false;
    }
    {
        // All draws and uploads are now in host storage. Let a waiting
        // guest worker run while we submit them, then reclaim the guest.
        Guest_unlocked_for_graphics unlocked;
        flush();
    }
    previous_wind_time = wind_time;
    wind_time = float(SDL_GetTicks() * 0.001);
    if (deferred)
    {
        if (deferred->occlusion)
            deferred->occlusion->history = deferred->done;
        if (deferred->upscaler)
            deferred->upscaler->next_frame(!deferred->done);
        deferred->done = false;
        deferred->current ^= 1;
        std::swap(deferred->previous_poses, deferred->poses);
        deferred->poses.clear();
        deferred->previous_positions.swap(deferred->positions);
        deferred->positions.clear();
        deferred->previous_solids.swap(deferred->solids);
        deferred->solids.clear();
        deferred->surfaces.clear();
    }
    uint64_t number = 0;
    {
        frame_stats_wait(true);
        std::lock_guard<std::mutex> hold(shown_lock);
        frame_stats_wait(false);
        const bool wide = game->options.hdr;
        if (!shown || shown_width != target->width || shown_height != target->height || shown_wide != wide)
        {
            if (shown)
                SDL_ReleaseGPUTexture(device, shown);
            SDL_GPUTextureCreateInfo info = {};
            info.type = SDL_GPU_TEXTURETYPE_2D;
            info.format = wide ? wide_format : SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
            shown_wide = wide;
            info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
            info.width = shown_width = target->width;
            info.height = shown_height = target->height;
            info.layer_count_or_depth = 1;
            info.num_levels = 1;
            shown = SDL_CreateGPUTexture(device, &info);
            if (!shown)
                failed("creating the picture");
        }
        SDL_GPUCommandBuffer* buffer = SDL_AcquireGPUCommandBuffer(device);
        if (!buffer)
            failed("starting the presentation command buffer");
        if (target->paged)
        {
            SDL_GPUBlitInfo blit = {};
            blit.source.texture = target->page->handle;
            blit.destination.texture = target->handle;
            blit.source.w = blit.destination.w = target->width;
            blit.source.h = blit.destination.h = target->height;
            blit.load_op = SDL_GPU_LOADOP_DONT_CARE;
            SDL_BlitGPUTexture(buffer, &blit);
        }
        SDL_GPUCopyPass* pass = SDL_BeginGPUCopyPass(buffer);
        const SDL_GPUTextureLocation from = {target->handle, 0, 0, 0, 0, 0}, to = {shown, 0, 0, 0, 0, 0};
        SDL_CopyGPUTextureToTexture(pass, &from, &to, shown_width, shown_height, 1, false);
        SDL_EndGPUCopyPass(pass);
        if (!SDL_SubmitGPUCommandBuffer(buffer))
            failed("submitting the picture");
        std::swap(drawn_world, shown_world);
        drawn_world.ready = false;
        if (target->paged)
            shown_world.ready = false;
        frame_stats_picture();
        number = ++shown_number;
        capture(number);
    }
    const bool retry_native = deferred && deferred->upscaler && deferred->upscaler->failed;
    if (retry_native)
        game->options.upscaler = "off";
    if (apply_options() || retry_native)
    {
        // The game keeps its picture. Retain the upscaler across a renderer
        // change but discard its temporal history with the old render targets.
        auto& previous = deferred ? deferred->upscaler : target->standby;
        Gpu_texture* fresh = target->parked;
        target->parked = nullptr;
        if (fresh && game->options.advanced_renderer && fresh->deferred->settings == target_options() &&
            bool(fresh->deferred->scaled_depth) == bool(previous))
        {
            // Reuse only this screen's own targets. All temporal inputs need
            // a cut, including motion, GI, AO and the previous sky sample.
            auto& world = *fresh->deferred;
            if (previous)
                world.upscaler = Upscaler::create(device, target->width, target->height, std::move(previous), true, true);
            world.previous_poses.clear();
            world.previous_positions.clear();
            world.previous_solids.clear();
            world.followed = world.sky_valid = false;
            world.blur_time = 0;
            world.jitter[0] = world.jitter[1] = 0;
            if (world.occlusion)
                world.occlusion->history = false;
            fresh->paged = false;
        }
        else
        {
            gpu_texture_release(fresh);
            fresh = target->starting ? menu_screen(target->width, target->height, std::move(target->starting)) :
                create_screen(target->width, target->height, std::move(previous), std::move(target->standby_gi));
        }
        fresh->had_world = target->had_world;
        std::swap(*fresh, *target);
        if (!target->deferred && fresh->deferred && !retry_native && spare_video_memory(true))
            target->parked = fresh;
        else
            gpu_texture_release(fresh);
    }
    // The other guest threads run while this one waits for the display. A covered window may never show it.
    {
        Guest_unlocked unlocked;
        limit_frame_rate();
        SDL_Event event = {};
        event.type = picture_event;
        SDL_PushEvent(&event);
        std::unique_lock<std::mutex> hold(shown_lock);
        shown_signal.wait_for(hold, std::chrono::milliseconds(50), [&] { return displayed_number >= number || game->quit; });
    }
    frame_stats_resume();
}

namespace
{
std::future<void> screenshot_writer;

bool save_srgb_png(SDL_Surface* surface, SDL_IOStream* output)
{
    // SDL 3.4 writes only IHDR, IDAT and IEND. Declare the colour space for managed viewers.
    // The fixed sRGB chunk has perceptual intent (0) and its PNG CRC, after the signature and IHDR.
    constexpr size_t header = 8 + 12 + 13;
    constexpr uint8_t srgb[] = {0, 0, 0, 1, 's', 'R', 'G', 'B', 0, 0xae, 0xce, 0x1c, 0xe9};
    SDL_IOStream* png = SDL_IOFromDynamicMem();
    if (!png)
        return false;
    const auto properties = SDL_GetIOProperties(png);
    SDL_SetNumberProperty(properties, SDL_PROP_IOSTREAM_DYNAMIC_CHUNKSIZE_NUMBER, 1024 * 1024);
    const Sint64 length = SDL_SavePNG_IO(surface, png, false) ? SDL_GetIOSize(png) : 0;
    const auto* bytes = static_cast<const uint8_t*>(SDL_GetPointerProperty(properties, SDL_PROP_IOSTREAM_DYNAMIC_MEMORY_POINTER, nullptr));
    const bool saved = bytes && length >= (Sint64)header + 8 &&
        SDL_WriteIO(output, bytes, header) == header &&
        (std::memcmp(bytes + header + 4, "IDAT", 4) != 0 || SDL_WriteIO(output, srgb, sizeof(srgb)) == sizeof(srgb)) &&
        SDL_WriteIO(output, bytes + header, length - header) == length - header;
    SDL_CloseIO(png);
    return saved;
}

void write_screenshot(SDL_Surface* surface)
{
    uint64_t last = 0;
    for (const auto& entry : std::filesystem::directory_iterator(game->package))
    {
        const auto name = entry.path().filename().u8string();
        if (!name.starts_with("screenshot_") || !name.ends_with(".png"))
            continue;
        const char* end = name.data() + name.size() - 4;
        uint64_t index = 0;
        const auto result = std::from_chars(name.data() + 11, end, index);
        if (result.ec == std::errc() && result.ptr == end)
            last = std::max(last, index);
    }
    while (last < UINT64_MAX)
    {
        const auto path = game->package / ("screenshot_" + std::to_string(++last) + ".png");
        // Another instance can save in this folder between the scan and the open.
        SDL_IOStream* output = SDL_IOFromFile(path.u8string().c_str(), "wbx");
        if (!output)
        {
            if (std::filesystem::exists(path))
                continue;
            log_line("Cannot create screenshot: %s", SDL_GetError());
            return;
        }
        const bool saved = save_srgb_png(surface, output);
        if (!SDL_CloseIO(output) || !saved)
        {
            log_line("Cannot save screenshot: %s", SDL_GetError());
            std::error_code ignored;
            std::filesystem::remove(path, ignored);
        }
        else
            log_line("Saved %s", path.filename().u8string().c_str());
        return;
    }
    log_line("No screenshot numbers remain");
}

void finish_show(SDL_GPUCommandBuffer* buffer, std::unique_lock<std::mutex>& hold)
{
    SDL_SubmitGPUCommandBuffer(buffer);
    // The vendor may sleep here, which holds the game's next picture back until the display is ready for it.
    if (frame_generation::active())
        frame_generation::begin_frame();
    displayed_number = shown_number;
    hold.unlock();
    shown_signal.notify_all();
    frame_stats_shown();
}
}

void gpu_finish_screenshot()
{
    if (screenshot_writer.valid())
        screenshot_writer.wait();
}

void gpu_screenshot()
{
    gpu_finish_screenshot();
    std::unique_lock<std::mutex> hold(shown_lock);
    if (!shown)
        return;

    // Draw at the full game resolution, including the HUD and gamma, before window scaling or PQ encoding.
    // An SDR monitor has already received the SDR shoulder during scene resolve.
    const uint32_t width = shown_width, height = shown_height;
    SDL_GPUTextureCreateInfo info = {};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
    info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
    info.width = width;
    info.height = height;
    info.layer_count_or_depth = info.num_levels = 1;
    SDL_GPUTexture* target = SDL_CreateGPUTexture(device, &info);
    const SDL_GPUTransferBufferCreateInfo download = {SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, width * height * 4, 0};
    SDL_GPUTransferBuffer* transfer = target ? SDL_CreateGPUTransferBuffer(device, &download) : nullptr;
    SDL_GPUCommandBuffer* buffer = transfer ? SDL_AcquireGPUCommandBuffer(device) : nullptr;
    SDL_GPUFence* fence = nullptr;
    if (buffer)
    {
        auto& pipeline = present_pipelines[info.format];
        if (!pipeline)
            pipeline = screen_pipeline(present_fragment, info.format, false);
        const float hdr = shown_wide && window_headroom > 1 ? 1.f : 0.f;
        draw_screen(buffer, pipeline, target, false, {shown}, {0, 1 / game->options.gamma, hdr, 0});
        SDL_GPUCopyPass* pass = SDL_BeginGPUCopyPass(buffer);
        const SDL_GPUTextureRegion from = {target, 0, 0, 0, 0, 0, width, height, 1};
        const SDL_GPUTextureTransferInfo to = {transfer, 0, 0, 0};
        SDL_DownloadFromGPUTexture(pass, &from, &to);
        SDL_EndGPUCopyPass(pass);
        fence = SDL_SubmitGPUCommandBufferAndAcquireFence(buffer);
    }
    if (target)
        SDL_ReleaseGPUTexture(device, target);
    hold.unlock();
    if (!fence)
    {
        log_line("Cannot capture screenshot: %s", SDL_GetError());
        if (transfer)
            SDL_ReleaseGPUTransferBuffer(device, transfer);
        return;
    }

    // Keep at most one full-size readback in flight. No wait in the normal display loop.
    auto save = [=]
    {
        const bool ready = SDL_WaitForGPUFences(device, true, &fence, 1);
        SDL_ReleaseGPUFence(device, fence);
        void* pixels = ready ? SDL_MapGPUTransferBuffer(device, transfer, false) : nullptr;
        SDL_Surface* surface = pixels ? SDL_CreateSurfaceFrom(width, height, SDL_PIXELFORMAT_XRGB8888, pixels, width * 4) : nullptr;
        if (surface)
        {
            try
            {
                write_screenshot(surface);
            }
            catch (const std::exception& problem)
            {
                log_line("Cannot write screenshot: %s", problem.what());
            }
            SDL_DestroySurface(surface);
        }
        else
            log_line("Cannot read screenshot: %s", SDL_GetError());
        if (pixels)
            SDL_UnmapGPUTransferBuffer(device, transfer);
        SDL_ReleaseGPUTransferBuffer(device, transfer);
    };
    try
    {
        screenshot_writer = std::async(std::launch::async, save);
    }
    catch (const std::exception&)
    {
        save();
    }
}

void gpu_show()
{
    std::unique_lock<std::mutex> hold(shown_lock);
    if (!shown || displayed_number == shown_number)
        return;
    choose_output(shown_wide);
    SDL_GPUCommandBuffer* buffer = SDL_AcquireGPUCommandBuffer(device);
    if (!buffer)
        return;
    SDL_GPUTexture* swapchain = nullptr;
    uint32_t width = 0, height = 0;
    if (!SDL_AcquireGPUSwapchainTexture(buffer, host_window(), &swapchain, &width, &height))
    {
        SDL_CancelGPUCommandBuffer(buffer);
        return;
    }
    if (!swapchain)
    {
        SDL_SubmitGPUCommandBuffer(buffer);
        return;
    }
    // The picture keeps its shape, with black bars where the window's differs.
    uint32_t place[4];
    host_picture_rect(width, height, place);
    const SDL_GPUTextureFormat format = SDL_GetGPUSwapchainTextureFormat(device, host_window());
    SDL_GPUGraphicsPipeline*& pipeline = present_pipelines[format];
    if (!pipeline)
        pipeline = screen_pipeline(present_fragment, format, false);
    if (frame_generation::active())
    {
        const World_picture& world = shown_world;
        if (world.ready)
        {
            if (!window_plain || window_plain_width != width || window_plain_height != height || window_plain_format != format)
            {
                if (window_plain)
                    SDL_ReleaseGPUTexture(device, window_plain);
                window_plain = world_texture(format, width, height, SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET);
                window_plain_width = width;
                window_plain_height = height;
                window_plain_format = format;
            }
            // The same pass as the finished picture, so the two differ only where the HUD is.
            draw_screen(buffer, pipeline, window_plain, false, {world.plain}, {window_white, 1 / game->options.gamma, 0, 0}, place);
        }
        frame_generation::prepare(buffer, world.ready ? &world.frame : nullptr, world.depth, world.motion, window_plain, place, window_white * window_headroom);
    }
    draw_screen(buffer, pipeline, swapchain, false, {shown}, {window_white, 1 / game->options.gamma, 0, 0}, place);
    finish_show(buffer, hold);
}
