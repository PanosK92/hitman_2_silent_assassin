#pragma once
#include <cstdint>
#include <span>
#include <vector>
#include <array>

// The graphics device: SDL_GPU, Direct3D 12 first. The game thread records draws in Direct3D 8's terms; they are
// submitted when the picture is presented, or earlier when something they use is about to change. The main thread
// shows finished pictures in the window.
struct Gpu_texture;
struct Deferred;

enum class Gpu_format
{
    bgra8,
    r8,
    bc1,
    bc2,
    bc3,
    bc4,
    bc5,
    bc7,
    depth,
};

struct Gpu_vertex
{
    float position[4] = {0, 0, 0, 1};
    float normal[3] = {};
    uint32_t diffuse = 0xffffffffu;
    uint32_t specular = 0;
    float uv[4][3] = {};
};

struct Gpu_light
{
    float diffuse[4], specular[4], ambient[4], position[4], direction[4], attenuation[4], cone[4];
};

// Matches Lighting in shaders/lighting.hlsli.
struct Gpu_lighting
{
    uint32_t use[4], sources[4];
    float material_diffuse[4], material_ambient[4], material_specular[4], material_emissive[4], scene_ambient[4];
    Gpu_light lights[8];
};

// Match the constant buffers in shaders/fixed_vertex.hlsl and fixed_fragment.hlsl.
struct Gpu_vertex_uniforms
{
    float world_view[16], projection[16], texture_transform[4][16];
    float viewport[4];
    uint32_t mode[4], coordinates[4][4];
    float previous_world_view[16], previous_projection[4], motion[4];
    Gpu_lighting lighting; // separate uniform shared with the fragment stage
};

constexpr unsigned marks_per_section = 16;
struct Gpu_fragment_uniforms
{
    float texture_factor[4], fog_colour[4], fog[4];
    uint32_t test[4], colour[4][4], alpha[4][4], result[4][4];
    float bump[4][4];
    uint32_t scene[4]; // HDR scene (2 for a draw that multiplies it), a physical material, Surface_kind, index of the surface; set by gpu_draw
    float impacts[marks_per_section][4]; // skinned hit centres in view space
};

// What a draw of the world leaves for the lighting pass; the values in shaders/fixed_fragment.hlsl.
enum Surface_kind : uint32_t
{
    surface_none,     // drawn straight into the picture
    surface_finished, // its colour cannot be split into texture and light
    surface_split,    // texture and finished light
    surface_lit,      // texture and vertex colour, for the lighting pass to light
    surface_shadow,   // darkens the light already there
    surface_over,     // blended over the lit world, with real-time shadows of its own
    surface_grass,    // two-sided, translucent leaf lighting
    surface_layer,    // blend a terrain transition into the albedo only
};

// The part of a surface that is the same for a whole draw. Matches Surface in shaders/light_world.hlsl.
struct Gpu_surface
{
    float fog_colour[4], fog[4];
    uint32_t use[4]; // per-pixel lighting, physical material, lit model, surface type (1 grass, 2 finished, 3/4 foliage, 5 lamp)
    Gpu_lighting lighting;
};

// Everything a pipeline is built from, in Direct3D 8's own values. Compared as bytes, so it has no padding.
struct Gpu_pipeline_state
{
    uint32_t topology = 4; // 1 points, 2 lines, 4 triangles
    uint32_t fill = 3, cull = 3;
    uint32_t blend = 0, source = 2, destination = 1, blend_operation = 1;
    uint32_t depth_test = 0, depth_write = 0, depth_function = 4, depth_bias = 0;
    uint32_t stencil = 0, stencil_fail = 1, stencil_depth_fail = 1, stencil_pass = 1, stencil_function = 8, stencil_mask = 0xff, stencil_write_mask = 0xff;
    uint32_t colour_write = 0xf;
    uint32_t has_depth = 0;
    uint32_t wide = 0; // the target holds floating point; set by gpu_draw
    uint32_t billboard = 0; // 1 packed FVF 0x152, 2 instanced point stream
    uint32_t surface = 0; // Surface_kind: solid, shadow or terrain layer; set by gpu_draw
};

struct Gpu_sampler_state
{
    uint32_t address_u = 1, address_v = 1, magnify = 1, minify = 1, mip = 0, anisotropy = 1;
    float bias = 0;
};

// Flags shared with the fragment shader's material word.
enum class Tile_mode : uint8_t { authored = 0, natural = 8, blocks = 32, courses = 64, roof = 128 };

struct Gpu_draw
{
    Gpu_texture* target = nullptr;
    Gpu_texture* depth = nullptr;
    Deferred* deferred = nullptr; // drawn into these surfaces instead of the target; set by gpu_draw
    float tessellation = -1; // minimum height in centimetres, negative for unlisted materials
    bool grass = false;
    bool replacement_weapon = false;
    bool stock_cypress = false, thin_leaves = false;
    Tile_mode tiling = Tile_mode::authored;
    Gpu_pipeline_state pipeline;
    Gpu_texture* textures[4] = {};
    Gpu_sampler_state samplers[4];
    float viewport[6] = {}; // x, y, width, height, minimum and maximum depth
    uint32_t stencil_reference = 0;
    uint32_t source_vertices = 0; // of the game's own mesh, whatever is drawn in its place
    uint32_t emission = 0;
    uint32_t fixture = 0; // includes non-emitting fittings on a lit lamp
    float source_first[3] = {};
    Gpu_vertex_uniforms vertex;
    Gpu_fragment_uniforms fragment;
};

// The launcher's graphics options, which it can also change while the game runs.
struct Graphics_choice
{
    bool advanced_renderer, hdr, ambient_occlusion, shadows, screen_space_shadows, volumetric_lighting, tessellation, grass, aether_gi, custom_textures, motion_blur, remastered_weapons, remaster_props;
};

void gpu_start();
bool gpu_retry_vulkan(const char* error);
// Any thread: used from the next picture on. The advanced renderer is the master switch.
void gpu_choose(const Graphics_choice& choice);
bool gpu_toggle_renderer();
// Another level: its shadows follow its own light.
void gpu_reset_strips();
void gpu_enter_level(const char* scene);
void gpu_inventory_menu();
// The way the light of the real-time shadows travels in the world; false without them.
bool gpu_shadow_light(float* direction);
Gpu_texture* gpu_texture_create(Gpu_format format, uint32_t width, uint32_t height, uint32_t levels, bool target);
// The picture the game draws. With HDR on, its world is drawn into a floating point scene without a limit at white, which is tone mapped
// into the picture when the interface starts.
Gpu_texture* gpu_screen_create(uint32_t width, uint32_t height, bool starting);
void gpu_finish_world(Gpu_texture* screen);
// The texture holds a shadow the game lays over the world. Real-time shadows take its place.
void gpu_texture_painted_shadow(Gpu_texture* texture);
// The texture is the albedo of a material, whose roughness, normal and metallic are in the other (blue; green and red; alpha). It is
// released with the texture.
void gpu_texture_material(Gpu_texture* texture, Gpu_texture* material, Gpu_texture* parallax, Gpu_texture* properties);
void gpu_texture_release(Gpu_texture* texture);
// Data in the texture's own format: tightly packed rows of pixels or blocks.
void gpu_texture_upload(Gpu_texture* texture, uint32_t level, uint32_t width, uint32_t height, std::vector<uint8_t> data, bool model = false);
// Submit pending texture copies without disturbing the current frame's commands or geometry.
void gpu_finish_uploads(bool model = false);
// Remaining material budget at scene load, or UINT64_MAX if unavailable.
uint64_t gpu_texture_budget();
// Spare local memory for custom textures when Ctrl+G is the only thing masking them.
uint64_t gpu_standby_budget();
// A rigid replacement model retains the CPU geometry for ray tracing.
struct Gpu_mesh_buffers;
struct Gpu_mesh
{
    // A resident mesh keeps just the first full vertex for draw routing.
    // The GPU has all attributes. GI needs only local-space positions.
    std::vector<std::array<float, 3>> positions;
    std::vector<Gpu_vertex> vertices;
    std::vector<uint32_t> indices;
    const Gpu_mesh_buffers* buffers = nullptr;
    uint32_t first_vertex = 0, first_index = 0;
    float low[3], high[3], sum[3] = {};
};
Gpu_mesh_buffers* gpu_load_meshes(std::span<Gpu_mesh*> meshes);
void gpu_release_meshes(Gpu_mesh_buffers* buffers);
void gpu_draw(const Gpu_draw& draw, const Gpu_mesh& mesh, uint32_t index_count = UINT32_MAX);
// A part of the level's geometry, in the world's space. The parts of one object follow each other.
struct Gpu_occluder
{
    const Gpu_mesh* mesh; // null if it casts no shadow or only the engine knows its shape
    bool see_through;     // casts by the holes in its texture, once that is known
    float world[4][3];    // rotation, then position
    uint32_t object, vertices, emission; // mean RGB of the original luminous surface, zero for ordinary geometry
    float first[3]; // its first vertex, which tells the game's draws of it
};
void gpu_set_occluders(std::span<const Gpu_occluder> level);
// Whether the engine has drawn this see-through part before, and so shown its texture.
bool gpu_cut_known(uint32_t vertices, const float* first);
// Fill one draw directly in this frame's buffers. Submit it before any other GPU operation.
struct Gpu_geometry
{
    std::span<Gpu_vertex> vertices;
    std::span<uint32_t> indices;
};
void gpu_bounds(const Gpu_geometry& geometry, bool cached, float* minimum, float* maximum);
// Returns reusable frame storage. The caller must write every vertex and index.
Gpu_geometry gpu_allocate(size_t vertices, size_t indices);
// Only for zero-based strips with 36-byte vertices and 16-bit indices.
// Empty spans mean no reservation. A hit returns immutable source geometry.
Gpu_geometry gpu_strip(std::span<const uint8_t> vertices, std::span<const uint8_t> indices, bool& hit);
struct Gpu_particle
{
    float origin[3], size, u[2];
};
bool gpu_can_instance_points();
bool gpu_submit_particles(const Gpu_draw& draw, const Gpu_vertex& first, std::span<const Gpu_particle> points,
                          const float* basis, uint32_t colour, bool double_precision, std::span<const uint16_t, 6> quad);

void gpu_submit(const Gpu_draw& draw, Gpu_geometry geometry, uint32_t address, std::span<const uint8_t> billboards = {}, bool cached = false);
void gpu_draw(const Gpu_draw& draw, const std::vector<Gpu_vertex>& vertices, std::span<const uint32_t> indices);
// Clears whole attachments; flags as in IDirect3DDevice8::Clear (1 target, 2 depth, 4 stencil).
void gpu_clear(Gpu_texture* target, Gpu_texture* depth, uint32_t flags, uint32_t colour, float z, uint32_t stencil);
// Submits the frame and hands `target` to the window; waits for the display so the game keeps its pace.
void gpu_present(Gpu_texture* target);
// Main thread: shows the latest picture if there is a new one.
void gpu_show();
// Main thread. Save the last composed frame, draining any pending PNG on shutdown.
void gpu_screenshot();
void gpu_finish_screenshot();
