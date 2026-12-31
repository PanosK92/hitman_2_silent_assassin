#include "files.h"
#include "d3d8.h"
#include "game.h"
#include "gpu.h"
#include "host.h"
#include "launcher.h"
#include "release.h"
#include "startup.h"
#include "settings.h"
#include "textures.h"
#include "threads.h"
#define SDL_MAIN_HANDLED
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <windows.h>

void kernel32_register();
void user32_register();
void dinput_register();
void dsound_register();

void platform_register()
{
    kernel32_register();
    files_register();
    threads_register();
    user32_register();
    dinput_register();
    dsound_register();
    d3d8_register();
}

namespace
{
int play(int argc, char** argv)
{
    hitman::crash_context("Loading the runtime");
    startup::load_sdl();
    SDL_SetMainReady();
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD))
        throw std::runtime_error(SDL_GetError());
    game = new Game;
    game->package = std::filesystem::u8path(SDL_GetBasePath());
    game->cache = game->package / "cache";
    game->userdata = game->cache / "userdata";
    std::error_code error;
    game->settings_time = std::filesystem::last_write_time(settings_file(), error);
    Settings settings = settings_read(settings_file());
    game->options.install = settings.executable.parent_path();
    game->options.display = std::stoi(settings["display"]);
    game->options.backend = settings["backend"];
    game->options.window_mode = settings["window_mode"];
    game->options.aspect_ratio = settings["aspect_ratio"];
    game->options.resolution = settings["resolution"];
    game->options.vsync = settings["vsync"] == "true";
    game->options.set_cheats(settings);
    game->options.screenshots = settings["screenshots"] == "true";
    game->options.advanced_renderer = settings["advanced_renderer"] == "true";
    game->options.upscaler = settings["upscaler"];
    game->options.upscaler_quality = settings["upscaler_quality"];
    game->options.frame_generation = settings["frame_generation"];
    game->options.hdr = settings["hdr"] == "true";
    game->options.ambient_occlusion = settings["ambient_occlusion"] == "true";
    game->options.shadows = settings["shadows"] == "true";
    game->options.screen_space_shadows = settings["screen_space_shadows"] == "true";
    game->options.motion_blur = settings["motion_blur"] == "true";
    game->options.volumetric_lighting = settings["volumetric_lighting"] == "true";
    game->options.persistent_hit_decals = settings["persistent_hit_decals"] == "true" && settings["blood"] == "true";
    game->options.tessellation = settings["tessellation"] == "true";
    game->options.aether_gi = settings["aether_gi"] == "true";
    game->options.grass = settings["grass"] == "true";
    game->options.hd_fonts = settings["hd_fonts"] == "true";
    game->options.controller = settings["controller"] == "true";
    game->options.modern_controls = settings["modern_controls"] == "true";
    game->options.modern_inventory = settings["modern_inventory"] == "true";
    game->options.modern_sneaking = settings["modern_sneaking"] == "true";
    game->options.modern_animations = settings["modern_animations"] == "true";
    game->options.restrained_guard_response = settings["restrained_guard_response"] == "true";
    game->options.fair_night_vision = settings["fair_night_vision"] == "true";
    game->options.hold_to_aim = settings["hold_to_aim"] == "true";
    game->options.shoulder_carry = settings["shoulder_carry"] == "true";
    game->options.dismemberment = settings["dismemberment"] == "true" && settings["blood"] == "true";
    game->options.weapon_sling = settings["weapon_sling"] == "true";
    game->options.realistic_bullet_speed = settings["realistic_bullet_speed"] == "true";
    game->options.reduce_bullet_knockback = settings["reduce_bullet_knockback"] == "true";
    game->options.focus_interactions = settings["focus_interactions"] == "true";
    game->options.remastered_weapons = settings["remastered_weapons"] == "true";
    game->options.remaster_props = settings["remaster_props"] == "true";
    game->options.confession = settings["confession"] == "true";
    game->options.training = settings["training"] == "true";
    game->options.extended_training = settings["extended_training"] == "true";
    game->options.intro_monologue = settings["intro_monologue"] == "true";
    game->options.hidden_valley_gauntlet = settings["hidden_valley_gauntlet"] == "true";
    game->options.restored_rosary = settings["restored_rosary"] == "true";
    game->options.restored_disguises = settings["restored_disguises"] == "true";
    game->options.poison_syringe = settings["poison_syringe"] == "true";
    game->options.uncensored = settings["uncensored"] == "true";
    game->options.custom_textures = settings["custom_textures"] == "true";
    game->options.save_textures = std::getenv("HM2_SAVE_TEXTURES") != nullptr;
    game->options.gamma = std::stof(settings["gamma"]);
    game->options.field_of_view = std::stof(settings["field_of_view"]);
    game->options.mouse_speed = std::stof(settings["mouse_speed"]);
    game->options.camera_distance = std::stof(settings["camera_distance"]);
    game->options.frame_limit = std::stoi(settings["frame_limit"]);
    for (int i = 2; i < argc; ++i)
    {
        const std::string argument = argv[i];
        if (argument == "--install" && i + 1 < argc)
            game->options.install = std::filesystem::u8path(argv[++i]);
        else if (argument == "--allow-vulkan-retry")
            game->allow_vulkan_retry = true;
        else if (argument == "--mute")
            game->options.mute = true;
        else if (argument == "--backend" && i + 1 < argc)
            game->options.backend = argv[++i];
        else if (argument == "--window-mode" && i + 1 < argc)
            game->options.window_mode = argv[++i];
        else if (argument == "--aspect-ratio" && i + 1 < argc)
            game->options.aspect_ratio = argv[++i];
        else if (argument == "--resolution" && i + 1 < argc)
            game->options.resolution = argv[++i];
        else if (argument == "--vsync" && i + 1 < argc)
            game->options.vsync = std::string(argv[++i]) == "true";
        else if (argument == "--advanced-renderer" && i + 1 < argc)
            game->options.advanced_renderer = std::string(argv[++i]) == "true";
        else if (argument == "--hdr" && i + 1 < argc)
            game->options.hdr = std::string(argv[++i]) == "true";
        else if (argument == "--ambient-occlusion" && i + 1 < argc)
            game->options.ambient_occlusion = std::string(argv[++i]) == "true";
        else if (argument == "--frame-limit" && i + 1 < argc)
            game->options.frame_limit = std::stoi(argv[++i]);
        else
            throw std::runtime_error("Usage: hitman_2_silent_assassin --play [--install <folder>] [--mute] [--backend auto|direct3d12|vulkan] [--window-mode windowed|borderless|fullscreen] [--aspect-ratio 0-3] [--resolution auto|<lines>] [--vsync true|false] [--advanced-renderer true|false] [--hdr true|false] [--ambient-occlusion true|false] [--frame-limit <pictures a second>]");
    }
    settings.values["advanced_renderer"] = game->options.advanced_renderer ? "true" : "false";
    game->options.game_entries = settings_game_entries(settings);
    if (!std::filesystem::is_regular_file(game->options.install / "hitman2.exe"))
        throw std::runtime_error("Hitman 2: Silent Assassin was not found in the chosen folder.");
    startup::prepare(game->options.install);
    std::filesystem::create_directories(game->userdata);
    game->log = _wfopen((game->cache / "hitman_2_silent_assassin.log").c_str(), L"w");
    log_line("Install %s (read only)", game->options.install.u8string().c_str());
    hitman::crash_context("Starting gameplay");
    textures_start();
    try
    {
        const int result = host_run();
        return game->retry_vulkan ? retry_vulkan_exit : result;
    }
    catch (const std::exception& problem)
    {
        if (gpu_retry_vulkan(problem.what()))
            return retry_vulkan_exit;
        hitman::write_crash_report(std::string(problem.what()) + "\n");
        return 1;
    }
}
}

int main(int argc, char** argv)
{
    hitman::install_crash_report();
    if (std::getenv("HM2_UNATTENDED"))
        hitman::set_crash_dialog_enabled(false);
    int code = 1;
    try
    {
        if (argc > 1 && std::string(argv[1]) == "--play")
        {
            FreeConsole();
            code = play(argc, argv);
        }
        else if (argc == 1 || std::string(argv[1]) == "--launcher" || std::string(argv[1]) == "--cleanup-old")
        {
            FreeConsole();
            hitman::crash_context("Opening the launcher");
            hitman::begin_updates();
            code = run_launcher();
            hitman::end_updates();
        }
        else if (std::string(argv[1]) == "--verify-launcher")
        {
            hitman::set_crash_dialog_enabled(false);
            hitman::verify_release();
            code = verify_launcher();
        }
        else if (argc == 2 && std::string(argv[1]) == "--verify-crash-report")
        {
            code = hitman::verify_crash_report() ? 0 : 1;
        }
        else if (argc == 2 && std::string(argv[1]) == "--clear-assets-confirmed")
            code = clear_player_data();
        else
            throw std::runtime_error("Usage: hitman_2_silent_assassin [--launcher | --verify-launcher | --play [--install <folder>] [--mute]]");
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "%s\n", error.what());
        if (!std::getenv("HM2_UNATTENDED"))
            ::MessageBoxA(nullptr, error.what(), "Hitman 2: Silent Assassin", MB_ICONERROR);
    }
    if (game && game->log)
        std::fflush(game->log);
    // Guest threads may still be running; leave without destroying what they use.
    std::fflush(stdout);
    std::fflush(stderr);
    ::TerminateProcess(::GetCurrentProcess(), (UINT)code);
    return code;
}
