#include "settings.h"
#include "recompilation_launcher.h"
#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace
{
namespace fs = std::filesystem;
constexpr const char* steam_app = "6850";

std::string read_text(const fs::path& path)
{
    std::ifstream file(path, std::ios::binary);
    std::ostringstream text;
    text << file.rdbuf();
    return text.str();
}

#ifdef _WIN32
fs::path steam_folder()
{
    wchar_t text[1024];
    DWORD size = sizeof(text);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, text, &size) != ERROR_SUCCESS)
        return {};
    return fs::path(text);
}

// Steam gives Proton Unix paths even when the launcher is a Windows process.
// Proton exposes the Linux filesystem as Z:, including secondary Steam libraries.
fs::path steam_path(std::wstring path)
{
    if (!path.empty() && path.front() == L'/')
        path.insert(0, L"Z:");
    return fs::path(path).make_preferred();
}
#else
// Valve's package, then Debian's, Flatpak and Snap.
std::vector<fs::path> steam_folders()
{
    std::vector<fs::path> result;
    const char* home = std::getenv("HOME");
    if (!home)
        return result;
    for (const char* folder : {".steam/steam", ".local/share/Steam", ".steam/debian-installation", ".var/app/com.valvesoftware.Steam/.local/share/Steam", "snap/steam/common/.local/share/Steam"})
    {
        std::error_code missing;
        const fs::path path = fs::canonical(fs::path(home) / folder, missing);
        if (!missing)
            result.push_back(path);
    }
    return result;
}
#endif

bool fits(const Setting& setting, const std::string& value)
{
    bool valid = std::find(setting.choices.begin(), setting.choices.end(), value) != setting.choices.end();
    if (setting.choices.empty())
    {
        char* end = nullptr;
        const double number = std::strtod(value.c_str(), &end);
        valid = !value.empty() && !*end && number >= setting.low && number <= setting.high;
    }
    return valid;
}
}

const std::vector<Setting>& settings_list()
{
    static const std::vector<std::string> on_off = {"false", "true"};
    static const std::vector<Setting> list =
    {
        {"display", "display", "0", "Zero-based monitor index.", {}, 0, 15},
        {"display", "window_mode", "windowed", "Windowed, borderless or fullscreen. Alt+Enter toggles fullscreen. Menus leave the pointer free. Gameplay uses raw mouse input. Press Ctrl+M to free the pointer and click inside to resume without firing.", {"windowed", "borderless", "fullscreen"}},
        {"display", "aspect_ratio", "0", "Shape of the picture. 0 is the original 4:3, 3 is 16:10, 1 is 16:9, 2 is 21:9.", {"0", "3", "1", "2"}},
        {"display", "resolution", "2160", "Lines the game draws. Auto follows the monitor.", {"auto", "480", "720", "1080", "1440", "2160"}},
        {"display", "backend", "auto", "Graphics API. Auto uses DirectX 12, and Vulkan where that is missing.", {"auto", "direct3d12", "vulkan"}},
        {"display", "vsync", "true", "Show each picture on the monitor's refresh, without tearing.", on_off},
        {"display", "frame_limit", "0", "Pictures shown per second at most. 0 is unlimited; VSync still holds them to the monitor's refresh rate.", {"0", "30", "60", "120", "144", "165", "240"}},
        {"display", "gamma", "1", "Gamma correction. Higher is brighter; 1 is the original.", {}, 0.5, 2},
        {"display", "screenshots", "true", "press f10 to save a numbered png beside the game executable. hdr is converted to srgb.", on_off},
        {"display", "skip_intros", "true", "Skip the logos and intro films and start at the main menu.", on_off},
        {"display", "hd_fonts", "true", "Redraw menu, HUD and subtitle text at high resolution using the game's own font. Keeps the original text size and spacing.", on_off},
        {"graphics", "advanced_renderer", "false", "Master switch for modern graphics. Enables deferred shading, per-pixel motion vectors, texture compression and caching. Compatible maps add PBR, parallax and seamless anti-tiling. HDR, AO, shadows, volumetric lighting, motion blur, GI, grass, tessellation and upscaling follow your settings and GPU support. Ctrl+G switches to the original renderer and back.", on_off},
        {"graphics", "upscaler", "off", "Reconstruct a lower-resolution 3D scene with the selected GPU upscaler. Requires DirectX 12 and a supported GPU and driver. Falls back to native resolution if unavailable. DLSS requires NVIDIA RTX.", {"off", "dlss", "xess", "fsr"}},
        {"graphics", "upscaler_quality", "quality", "Native AA uses DLAA, XeSS AA or FSR Native AA. Ultra Quality Plus requires XeSS. Ultra Quality requires XeSS or a compatible DLSS driver. Unsupported modes revert to native rendering.", {"native_aa", "ultra_quality_plus", "ultra_quality", "quality", "balanced", "performance", "ultra_performance"}},
        {"graphics", "frame_generation", "off", "Show extra pictures between the drawn ones, made by the chosen upscaler. A number is how many are shown for each one drawn: DLSS up to 6 on RTX 50 and 2 on RTX 40, XeSS up to 4 on Intel GPUs and 2 elsewhere, FSR 2. Auto fills the monitor's refresh rate from the FPS limit, or from 60 FPS without one. Motion looks smoother, controls do not respond faster. Requires DirectX 12, the advanced renderer and an upscaler.", {"off", "auto", "2", "3", "4", "5", "6"}},
        {"graphics", "hdr", "false", "Keep light brighter than white. Shown as HDR when Windows HDR is on, tone mapped otherwise.", on_off},
        {"graphics", "ambient_occlusion", "false", "Soft shadow where surfaces meet and in corners (CORTAO).", on_off},
        {"graphics", "shadows", "false", "Cascaded shadows cover the visible world. Moving models also cast short shadows under roofs. Replaces the original shadow cards.", on_off},
        {"graphics", "screen_space_shadows", "false", "Adds fine contact shadows from objects visible on screen. Requires real-time shadows.", on_off},
        {"graphics", "motion_blur", "false", "Blur moving objects and camera pans using per-pixel motion. Menus and the HUD stay sharp. Requires the advanced renderer.", on_off},
        {"graphics", "volumetric_lighting", "false", "Scatter sunlight and the active sky's colour through the air. Trees, roofs and walls break the light into shafts. Requires real-time shadows.", on_off},
        {"graphics", "persistent_hit_decals", "false", "Keep small bullet marks on characters as they move, fall or are carried. Each mesh section keeps its latest 16 marks independently. Requires the advanced renderer and Blood.", on_off},
        {"graphics", "tessellation", "false", "Subdivides selected surfaces to smooth angular silhouettes, starting with the cliffs in Sicily.", on_off},
        {"graphics", "aether_gi", "false", "Traces diffuse light bouncing between surfaces with Spartan's Aether screen probes. Requires the advanced renderer and Direct3D 12 with DXR 1.1. GPU intensive.", on_off},
        {"graphics", "grass", "false", "Grows individual blades of grass on grassy ground detected in the scene.", on_off},
        {"graphics", "custom_textures", "false", "Use the pictures in the textures folder instead of the game's own.", on_off},
        {"camera", "field_of_view", "90", "How wide you see, in degrees. 90 is the default. Select 67 for the original camera angle.", {}, 50, 120},
        {"camera", "camera_distance", "3", "How far the camera stays behind you, in metres. 3 is the original. Walls still push it closer.", {}, 1.5, 10},
        {"detail", "texture_resolution", "0", "Texture detail. 0 is the most detailed, 3 the least.", {"3", "2", "1", "0"}},
        {"detail", "texture_filtering", "anisotropic", "How textures are smoothed with distance.", {"bilinear", "trilinear", "anisotropic"}},
        {"detail", "bump_mapping", "true", "Bump mapped reflections, which ripple over uneven surfaces.", on_off},
        {"detail", "object_detail", "2", "Detail of objects. 0 is low, 1 is the original, 2 is high.", {"0", "1", "2"}},
        {"detail", "shadow_detail", "2", "Shadow detail. 0 is low, 2 is high.", {"0", "1", "2"}},
        {"detail", "draw_distance", "1.2", "How far the game draws. 1 is normal.", {"0.5", "0.8", "1", "1.2"}},
        {"detail", "weather_effects", "true", "Rain, snow and other weather.", on_off},
        {"detail", "blood", "true", "Show blood.", on_off},
        {"sound", "sound_effects_volume", "100", "Sound effects volume in percent.", {}, 0, 100},
        {"sound", "music_volume", "100", "Music volume in percent.", {}, 0, 100},
        {"sound", "speech_volume", "100", "Speech volume in percent.", {}, 0, 100},
        {"sound", "eax", "true", "EAX room effects: echo that fits the room, and sounds muffled behind walls.", on_off},
        {"sound", "sound_channels", "64", "Sounds that can play at once. 16 is the original.", {"16", "32", "64"}},
        {"sound", "subtitles", "true", "Show subtitles.", on_off},
        {"controls", "mouse_speed", "0.8", "Mouse speed. 0.8 is the original.", {}, 0.1, 5},
        {"controls", "invert_mouse", "false", "Move the mouse forward to look down.", on_off},
        {"controls", "controller", "true", "Use a controller in menus and during play. Connect or disconnect it any time. The keyboard and mouse stay active.", on_off},
        {"mods", "modern_controls", "true", "Orbit freely with the mouse and move relative to the camera with WASD, even with a weapon drawn. Face the crosshair while firing.", on_off},
        {"mods", "modern_inventory", "true", "Press Tab to open or close the radial equipment wheel. Time slows while you choose. Point or cycle to an item, then left-click or press Enter to equip. Press Esc to cancel.", on_off},
        {"mods", "modern_sneaking", "true", "Move 80% faster while sneaking or crouching. Ease between walking and the lower stance. Keep footsteps quiet even when run and sneak overlap.", on_off},
        {"mods", "modern_animations", "true", "Adjust 47's hips and legs so his feet follow uneven ground while standing or moving. Other characters and scripted scenes keep their original poses.", on_off},
        {"mods", "restrained_guard_response", "true", "Guards can still grow suspicious and investigate a close, unarmed walk-by. They hold fire on first recognition. Threats, sustained trespassing, previous alerts and scripted encounters can still provoke an attack.", on_off},
        {"mods", "fair_night_vision", "true", "Fixes guards who spot you from nowhere in Hidden Valley and At the Gates. The original game gave most of them up to 25 times normal night vision, and some could see 100 m, so hiding in the dark did nothing. Some players found that unfair. Now they see like guards in other missions, 50 m at most. Turn this off for the original challenge.", on_off},
        {"mods", "hold_to_aim", "true", "Hold the right mouse button to raise a drawn firearm and zoom in slightly in third person. Left click fires. Press Tab to open or close the inventory. Turn this off to restore right-click inventory.", on_off},
        {"mods", "shoulder_carry", "true", "Use Drag Body to lift a body onto your shoulder. Look where you want it to land and use Drop Body for a short forward toss.", on_off},
        {"mods", "dismemberment", "true", "An enemy's hand or lower leg can detach on a direct hit. MI95 90%, sawn-off 80%, double-barreled shotgun and SP12 75%, M60 30%, SVD, W2000, W2000 Custom and R93 25%, Deagle .50 15%, Revolver 10%. One roll per limb per blast. Requires Blood and a compatible model.", on_off},
        {"mods", "weapon_sling", "true", "Carry one long gun in your hands and one on your back. Pick up a second to sling the first, then select either in the inventory to swap. A third replaces the gun in your hands. Finish the mission with both to collect eligible weapons in the shed.", on_off},
        {"mods", "focus_interactions", "true", "Aim at nearby objects to highlight an action. Tap Action to use it, or hold Action and cycle with the mouse wheel or movement keys, then release.", on_off},
        {"mods", "remastered_weapons", "true", "Switch weapon models and materials live, including in the inventory. Separately restored items stay enabled. Missing models keep their original appearance. The advanced renderer enables physical shading.", on_off},
        {"mods", "remaster_props", "true", "Switch supported scenery models and materials live at every distance. The advanced renderer scatters sunlight through the cypress foliage in Sicily. Missing props keep their original appearance.", on_off},
        {"cut_content", "confession", "true", "Hear more of 47's conversation with Father Vittorio at Gontranno.", on_off},
        {"cut_content", "training", "true", "Hear Diana explain the laptop alerts in the opening mission.", on_off},
        {"cut_content", "extended_training", "true", "Hear more of Diana's guidance around the monastery.", on_off},
        {"cut_content", "intro_monologue", "true", "Hear the unused recording of 47 at the start of the story.", on_off},
        {"cut_content", "hidden_valley_gauntlet", "true", "Continue through the valley to the castle as a single operation.", on_off},
        {"cut_content", "restored_rosary", "true", "Equip the rosary mentioned in the inventory files.", on_off},
        {"cut_content", "restored_disguises", "true", "Restore missing soldier uniforms and match bodyguard suits in Kirov Park Meeting.", on_off},
        {"cut_content", "poison_syringe", "true", "Bring back the second syringe listed in the inventory.", on_off},
        {"cut_content", "uncensored", "true", "Undo the edits Steam's version 1.02 made to the three Gurdwara missions.", on_off},
        {"bug_fixes", "realistic_bullet_speed", "true", "Use faster bullet travel based on the weapon. Turn off to restore the original projectile speeds.", on_off},
        {"bug_fixes", "reduce_bullet_knockback", "true", "The original game adds a strong push to a body with every bullet hit. Reduce that push so bodies fall closer to where they were hit. Damage and explosions are unchanged. Turn off for the original force.", on_off},
        {"cheats", "cheat_finish_mission", "false", "Press F8 during a mission to finish with your current stats. This saves normal campaign progress. Excludes training and the sanctuary hub.", on_off},
        {"cheats", "cheat_all_weapons", "false", "Add the available weapons once per mission or when switched on. Cycle through the inventory with the mouse wheel. Turning this off leaves granted weapons in your inventory. They can carry over on completion.", on_off},
        {"cheats", "cheat_infinite_ammo", "false", "Keep unlimited reserve ammunition. Reload normally or combine with No reload.", on_off},
        {"cheats", "cheat_no_reload", "false", "Keep both equipped guns loaded, including dual pistols. Does not require Infinite ammo.", on_off},
        {"cheats", "cheat_infinite_health", "false", "Enable the game's god mode to prevent damage to 47. Mission objectives and scripted failures still apply.", on_off},
        {"cheats", "cheat_ignore_player", "false", "Avoid detection by guards. Scripted events and mission objectives still apply.", on_off},
        {"cheats", "cheat_silent_steps", "false", "Silence your footsteps even when running. Other sounds can still attract attention.", on_off},
        {"cheats", "cheat_double_speed", "false", "Move twice as fast on foot without speeding up the rest of the game.", on_off},
        {"cheats", "cheat_noclip", "false", "Toggle ghost flight here or with Ctrl+N. Use WASD to fly, Space to rise, Ctrl to descend and Shift to boost. Return to open ground before turning it off.", on_off},
    };
    return list;
}

Ini_entries settings_game_entries(const Settings& settings)
{
    const auto flag = [](bool on) -> std::optional<std::string>
    {
        return on ? std::optional<std::string>("1") : std::nullopt;
    };
    const auto number = [&](const char* key)
    {
        return settings[key] == "true" ? "1" : "0";
    };
    // The same entries the game's own options menu sets (0x0054dc00-0x0054e1e6).
    const std::string& filtering = settings["texture_filtering"];
    return
    {
        {"DefaultScene", settings["skip_intros"] == "true" ? "MainMenu.gms" : "AllLevels/Logos.gms"},
        {"TextureResolution", settings["texture_resolution"]},
        {"DisableTrilinearFiltering", flag(filtering != "trilinear")},
        {"Anisotropy", flag(filtering == "anisotropic")},
        {"DisableDXT", std::nullopt}, // Clear old overrides and let the game use native DXT textures.
        {"DisableEMBM", flag(settings["bump_mapping"] == "false")},
        {"LevelOfDetail", settings["object_detail"]},
        {"ShadowDetail", settings["shadow_detail"]},
        {"DrawDistance", settings["draw_distance"]},
        {"WeatherEffects", number("weather_effects")},
        {"NoBlood", flag(settings["blood"] == "false")},
        {"SoundEffectsVolume", settings["sound_effects_volume"]},
        {"MusicVolume", settings["music_volume"]},
        {"SpeechVolume", settings["speech_volume"]},
        {"UseEAX", number("eax")},
        {"NumSoundBuffers", settings["sound_channels"]},
        {"Subtitles", number("subtitles")},
        {"MouseSpeed", settings["mouse_speed"]},
        {"InvertMouse", number("invert_mouse")},
        // The game then never saves options of its own over these (0x00404310, 0x00404d00, 0x00418240).
        {"DisableOptions", "1"},
    };
}

fs::path settings_file()
{
    return recompilation_launcher::executable().parent_path() / "cache" / "settings.ini";
}

fs::path steam_find_game()
{
    std::vector<fs::path> libraries;
    auto add = [&](fs::path path)
    {
        if (path.filename() == "steamapps")
            path = path.parent_path();
        if (path.is_absolute() && std::find(libraries.begin(), libraries.end(), path) == libraries.end())
            libraries.push_back(path);
    };
    auto add_client = [&](const fs::path& steam)
    {
        if (steam.empty())
            return;
        add(steam);
        const std::string listing = read_text(steam / "steamapps" / "libraryfolders.vdf");
        static const std::regex path_entry("\"path\"\\s+\"([^\"]+)\"");
        for (std::sregex_iterator it(listing.begin(), listing.end(), path_entry), end; it != end; ++it)
        {
            const auto path = fs::u8path(std::regex_replace((*it)[1].str(), std::regex("\\\\\\\\"), "\\"));
#ifdef _WIN32
            add(steam_path(path.native()));
#else
            add(path);
#endif
        }
    };
#ifdef _WIN32
    if (const auto* client = _wgetenv(L"STEAM_COMPAT_CLIENT_INSTALL_PATH"))
        add_client(steam_path(client));
    if (const auto* paths = _wgetenv(L"STEAM_COMPAT_LIBRARY_PATHS"))
    {
        std::wistringstream list(paths);
        for (std::wstring path; std::getline(list, path, L':');)
            add(steam_path(path));
    }
    add_client(steam_folder());
#else
    for (const fs::path& steam : steam_folders())
        add_client(steam);
#endif
    static const std::regex folder_entry("\"installdir\"\\s+\"([^\"]+)\"");
    for (const fs::path& library : libraries)
    {
        const std::string manifest = read_text(library / "steamapps" / (std::string("appmanifest_") + steam_app + ".acf"));
        std::smatch folder;
        if (!std::regex_search(manifest, folder, folder_entry))
            continue;
        const fs::path game = (library / "steamapps" / "common" / fs::u8path(folder[1].str()) / "hitman2.exe").make_preferred();
        std::error_code ignored;
        if (fs::is_regular_file(game, ignored))
            return game;
    }
    return {};
}

Settings settings_read(const fs::path& file)
{
    Settings result;
    for (const Setting& setting : settings_list())
        result.values[setting.key] = setting.initial;
    std::ifstream lines(file, std::ios::binary);
    if (!lines && fs::exists(file))
        throw std::runtime_error("Cannot read the settings"); // being replaced right now
    std::string line;
    while (std::getline(lines, line))
    {
        line = recompilation_launcher::trim(line);
        const size_t split = line.find('=');
        if (line.empty() || line[0] == ';' || line[0] == '[' || split == std::string::npos)
            continue;
        const std::string key = recompilation_launcher::trim(line.substr(0, split)), value = recompilation_launcher::trim(line.substr(split + 1));
        if (key == "path")
        {
            result.executable = fs::u8path(value);
            continue;
        }
        const auto setting = std::find_if(settings_list().begin(), settings_list().end(), [&](const Setting& item) { return key == item.key; });
        // The file may be another version's: what this one does not know is left out, and written no more.
        if (setting != settings_list().end() && fits(*setting, value))
            result.values[key] = value;
    }
    std::error_code ignored;
    if (result.executable.empty() || !fs::is_regular_file(result.executable, ignored))
    {
        const fs::path found = steam_find_game();
        if (!found.empty())
            result.executable = found;
    }
    return result;
}

void settings_write(const fs::path& file, const Settings& settings)
{
    std::ostringstream text;
    text << "; Hitman 2: Silent Assassin settings.\n\n[game]\n; The original hitman2.exe. It is only read; nothing is written beside it.\npath = " << settings.executable.u8string() << "\n";
    std::string section;
    for (const Setting& setting : settings_list())
    {
        if (!fits(setting, settings[setting.key]))
            throw std::runtime_error(std::string("Invalid setting: ") + setting.key);
        if (section != setting.section)
            text << "\n[" << (section = setting.section) << "]\n";
        text << "; " << setting.help << "\n" << setting.key << " = " << settings[setting.key] << "\n";
    }
    fs::create_directories(file.parent_path());
    const fs::path fresh = fs::path(file).concat(".new");
    {
        std::ofstream out(fresh, std::ios::binary);
        out << text.str();
        out.close();
        if (!out)
            throw std::runtime_error("Cannot save the settings");
    }
    // The running game may be reading the file at this moment.
    std::error_code busy;
    for (int attempt = 0; attempt < 20; ++attempt)
    {
        fs::rename(fresh, file, busy);
        if (!busy)
            return;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    throw std::runtime_error("Cannot save the settings: " + busy.message());
}
