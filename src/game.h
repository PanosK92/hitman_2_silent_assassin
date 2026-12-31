#pragma once
#include "settings.h"
#include "cpu.h"
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <vector>

using Native_function = uint32_t (*)(Cpu&);

// What the follow camera has in the original: degrees, and metres behind the player. The game's own angle is 67.4.
constexpr float original_field_of_view = 67, original_camera_distance = 3;

struct Options
{
    // The player's install. It is only ever read; everything the game writes goes to Game::userdata.
    std::filesystem::path install;
    int display = 0;
    // The size of the picture, chosen in host_run from its shape, the resolution and the monitor.
    int draw_width = 0, draw_height = 0;
    // The size the game believes in, which sets how large its interface is; d3d8.cpp draws it all at the size above. The main
    // menu was made for 480 lines, and the rest is as large as at the game's default of 800x600.
    int width = 1280;
    int height = 960;
    std::string backend = "auto";
    std::string window_mode = "windowed";
    std::string aspect_ratio = "0";
    std::string resolution = "2160";
    bool vsync = true;
    bool advanced_renderer = false; // the deferred renderer; HDR and ambient occlusion need it
    bool hdr = false;
    bool screenshots = true;
    std::atomic<bool> cheat_finish_mission = false;
    std::atomic<bool> cheat_all_weapons = false;
    std::atomic<bool> cheat_infinite_ammo = false;
    std::atomic<bool> cheat_no_reload = false;
    std::atomic<bool> cheat_infinite_health = false;
    std::atomic<bool> cheat_ignore_player = false;
    std::atomic<bool> cheat_silent_steps = false;
    std::atomic<bool> cheat_double_speed = false;
    std::atomic<bool> cheat_noclip = false;
    void set_cheats(const Settings& settings);
    bool motion_blur = false;
    std::string upscaler = "off", upscaler_quality = "quality";
    std::string frame_generation = "off"; // off, auto, or the pictures shown for each one drawn
    bool ambient_occlusion = false;
    bool shadows = false;
    bool screen_space_shadows = false;
    bool volumetric_lighting = false;
    bool tessellation = false;
    bool grass = false;
    bool aether_gi = false;
    bool hd_fonts = true;
    bool controller = true;
    bool modern_controls = true;
    bool modern_inventory = true;
    bool modern_sneaking = true;
    bool modern_animations = true;
    bool hold_to_aim = true;
    bool shoulder_carry = true;
    bool dismemberment = true;
    bool weapon_sling = true;
    bool focus_interactions = true;
    bool remastered_weapons = true;
    bool remaster_props = true;
    bool confession = true;
    bool training = true;
    bool extended_training = true;
    bool intro_monologue = true;
    bool hidden_valley_gauntlet = true;
    bool restored_rosary = true;
    bool poison_syringe = true;
    bool restored_disguises = true;
    bool uncensored = true; // the original Gurdwara missions, from the files inside the executable
    bool custom_textures = false; // the player's, from the textures folder
    bool save_textures = false;  // the game's own, as PNG files in the cache; HM2_SAVE_TEXTURES
    bool realistic_bullet_speed = true;
    bool reduce_bullet_knockback = true;
    bool persistent_hit_decals = false;
    float gamma = 1; // the original's correction: display values to the power of one over this
    float field_of_view = 90;
    float mouse_speed = 0.8f;
    float camera_distance = original_camera_distance;
    int frame_limit = 0; // pictures a second at most, 0 for no limit
    Ini_entries game_entries; // the options the game itself reads, from hitman2.ini
    bool mute = false;
    bool restrained_guard_response = true;
    bool fair_night_vision = true;
};

// One original module (hitman2.exe or a DLL) translated into this executable.
struct Module
{
    std::string name;
    uint32_t base = 0;
    uint32_t size = 0;
    uint32_t entry = 0;
    uint32_t code_base = 0;
    std::vector<PageFunction> pages;
    int references = 0;
    bool is_dll = false;
};

struct Game
{
    // The first guest thread's processor. Shared runtime code only uses it to reach guest memory; code that needs the
    // running thread's registers takes the Cpu it is given or calls current_cpu().
    Cpu c;
    std::filesystem::path package;
    std::filesystem::path cache;
    std::filesystem::path userdata;
    std::filesystem::file_time_type settings_time{};
    std::FILE* log = nullptr;
    Options options;
    uint32_t last_native_pc = 0;
    const char* last_native_name = "";
    bool allow_vulkan_retry = false;
    std::atomic<bool> retry_vulkan = false;
    std::atomic<bool> quit = false;
};

extern Game* game;

void log_line(const char* format, ...);
[[noreturn]] void fatal(const char* format, ...);

Cpu& current_cpu();
// Runs guest code at `function` on the calling guest thread until it returns; the result is eax. stdcall functions
// remove their own arguments, cdecl ones leave them for the caller.
uint32_t call_guest(uint32_t function, std::initializer_list<uint32_t> args, bool stdcall);

// Modules. module_load maps a DLL the game asks for by name, links its imports and runs its entry point; it returns
// null for a file this port does not translate.
Module* module_load(const std::string& name);
Module* module_find(const std::string& name);
Module* module_at(uint32_t address);
uint32_t module_export(const Module& module, const std::string& name);

// Guest threads each run on a host thread, one at a time: the holder of the guest lock. A native function that blocks
// (a wait, a sleep) releases it for as long as it blocks.
struct Guest_unlocked
{
    Guest_unlocked();
    ~Guest_unlocked();
};
uint32_t thread_create(uint32_t start, uint32_t parameter, uint32_t stack_size, bool suspended, uint32_t& id);
uint32_t thread_current_id();

// The game thread: loads the original program and runs it from its entry point until it exits.
void game_thread_main();
void focus_install(Cpu& c);
void training_install(Cpu& c);
void carry_install(Cpu& c);
void sling_install(Cpu& c, std::vector<PageFunction>& pages);
void bullet_knockback_install(Cpu& c);
void carry_watch_poses(Cpu& c);
// Registers every native replacement of an imported Windows function; runs once guest memory exists.
void platform_register();
[[noreturn]] void game_exit(uint32_t code);
std::string guest_string(uint32_t address, size_t limit = 4096);
void guest_write_string(uint32_t address, const std::string& text, uint32_t capacity);
