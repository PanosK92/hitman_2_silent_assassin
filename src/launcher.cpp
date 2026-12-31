#include "launcher.h"
#include "uncensored.h"
#include "release/cache.h"
#include "release_identity.h"
#include "frame_generation.h"
#include "recompilation_launcher.h"
#include "settings.h"
#include <algorithm>
#include <cmath>
#include <iterator>
#include <stdexcept>

// The game's side of the shared launcher. Every option is here; the game's own options menu is not used.
namespace
{
using namespace recompilation_launcher;

const Section sections[] =
{
    {L"Display", L"Game, monitor and window", L"\xE7F4"},
    {L"Graphics", L"The advanced renderer and its effects", L"\xE790"},
    {L"Camera", L"How much you see, and from how far", L"\xE722"},
    {L"Detail", L"The game's own detail options", L"\xE9E9"},
    {L"Sound", L"Volumes and subtitles", L"\xE767"},
    {L"Controls", L"Mouse and controller", L"\xE962"},
    {L"Mods", L"Optional gameplay changes", L"\xE7B8"},
    {L"Cut Content", L"Select a restoration to read its story.", L"\xE8C6"},
    {L"Bug fixes", L"Corrections to the original game", L"\xE73E"},
    {L"Cheats", L"Live gameplay shortcuts. Mission progress and inventory can be saved.", L"\xE945"},
    {L"Maintenance", L"Package cleanup", L"\xE90F"},
};

const std::map<std::string, const wchar_t*> labels =
{
    {"display", L"Monitor"}, {"window_mode", L"Window mode"}, {"aspect_ratio", L"Aspect ratio"}, {"resolution", L"Resolution"}, {"vsync", L"VSync"}, {"advanced_renderer", L"Advanced renderer"}, {"upscaler", L"Upscaling"}, {"upscaler_quality", L"Upscaling quality"}, {"frame_generation", L"Frame generation"}, {"hdr", L"HDR"}, {"ambient_occlusion", L"Ambient occlusion"}, {"shadows", L"Real-time shadows"}, {"custom_textures", L"Load custom textures"}, {"frame_limit", L"FPS limit"}, {"gamma", L"Gamma"}, {"skip_intros", L"Skip intros"},
    {"hd_fonts", L"HD fonts"}, {"screen_space_shadows", L"Screen-space shadows"}, {"tessellation", L"Tessellation"}, {"grass", L"3D grass"},
    {"aether_gi", L"Aether GI (path tracing)"},
    {"motion_blur", L"Motion blur"},
    {"volumetric_lighting", L"Volumetric lighting"},
    {"persistent_hit_decals", L"Persistent hit decals"},
    {"cheat_finish_mission", L"Finish mission"},
    {"cheat_all_weapons", L"All weapons"},
    {"cheat_infinite_ammo", L"Infinite ammo"},
    {"cheat_no_reload", L"No reload"},
    {"cheat_infinite_health", L"Infinite health"},
    {"cheat_ignore_player", L"Guards ignore you"},
    {"cheat_silent_steps", L"Silent footsteps"},
    {"cheat_double_speed", L"Double speed"},
    {"cheat_noclip", L"No clip"},
    {"screenshots", L"Screenshots"},
    {"backend", L"Graphics API"}, {"texture_resolution", L"Texture detail"}, {"texture_filtering", L"Texture filtering"}, {"bump_mapping", L"Bump mapping"}, {"object_detail", L"Object detail"}, {"shadow_detail", L"Shadow detail"},
    {"draw_distance", L"Draw distance"}, {"weather_effects", L"Weather effects"}, {"blood", L"Blood"},
    {"sound_effects_volume", L"Sound effects"}, {"music_volume", L"Music"}, {"speech_volume", L"Speech"}, {"eax", L"EAX room effects"}, {"sound_channels", L"Sound channels"}, {"subtitles", L"Subtitles"},
    {"field_of_view", L"Field of view"}, {"camera_distance", L"Camera distance"},
    {"mouse_speed", L"Mouse speed"}, {"invert_mouse", L"Invert mouse"},
    {"controller", L"Controller"},
    {"modern_controls", L"Modern controls"},
    {"modern_inventory", L"Modern inventory"},
    {"modern_sneaking", L"Modern sneaking"},
    {"modern_animations", L"Modern animations"},
    {"restrained_guard_response", L"Restrained guard response"},
    {"fair_night_vision", L"Fair night vision"},
    {"hold_to_aim", L"Hold to aim"},
    {"shoulder_carry", L"Shoulder carry"},
    {"dismemberment", L"Dismemberment"},
    {"weapon_sling", L"Weapon sling"},
    {"realistic_bullet_speed", L"Realistic bullet speed"},
    {"reduce_bullet_knockback", L"Reduce bullet knockback"},
    {"focus_interactions", L"Focus interactions"},
    {"remastered_weapons", L"Remastered weapons"},
    {"remaster_props", L"Remaster props"},
    {"confession", L"Restored confession"},
    {"training", L"Diana\u2019s laptop tip"},
    {"extended_training", L"Extended training"},
    {"intro_monologue", L"Opening monologue"},
    {"hidden_valley_gauntlet", L"Hidden Valley Gauntlet"},
    {"restored_rosary", L"Rosary beads"},
    {"poison_syringe", L"Poison syringe"},
    {"restored_disguises", L"Restored disguises"},
    {"uncensored", L"Uncensored"},
};

const std::map<std::string, std::map<std::string, const wchar_t*>> choice_labels =
{
    {"aspect_ratio", {{"0", L"4:3"}, {"1", L"16:9"}, {"2", L"21:9"}, {"3", L"16:10"}}},
    {"resolution", {{"480", L"480p"}, {"720", L"720p"}, {"1080", L"1080p"}, {"1440", L"1440p"}, {"2160", L"4K"}}},
    {"frame_limit", {{"0", L"Unlimited"}}},
    {"upscaler", {{"off", L"Off (native)"}, {"dlss", L"NVIDIA DLSS"}, {"xess", L"Intel XeSS"}, {"fsr", L"AMD FSR"}}},
    {"upscaler_quality", {{"native_aa", L"Native AA / DLAA"}, {"ultra_quality_plus", L"Ultra Quality Plus"}, {"ultra_quality", L"Ultra Quality"}, {"quality", L"Quality"}, {"balanced", L"Balanced"}, {"performance", L"Performance"}, {"ultra_performance", L"Ultra Performance"}}},
    {"frame_generation", {{"2", L"2\u00D7"}, {"3", L"3\u00D7"}, {"4", L"4\u00D7"}, {"5", L"5\u00D7"}, {"6", L"6\u00D7"}}},
    {"backend", {{"direct3d12", L"DirectX 12"}}},
    {"texture_resolution", {{"3", L"Low"}, {"2", L"Medium"}, {"1", L"High"}, {"0", L"Highest"}}},
    {"object_detail", {{"0", L"Low"}, {"1", L"Medium"}, {"2", L"High"}}},
    {"shadow_detail", {{"0", L"Low"}, {"1", L"Medium"}, {"2", L"High"}}},
    {"draw_distance", {{"0.5", L"Very near"}, {"0.8", L"Near"}, {"1", L"Normal"}, {"1.2", L"Far"}}},
};

// Shown in place of the settings file's text, which explains the numbers it holds.
const std::map<std::string, const wchar_t*> summaries =
{
    {"display", L"The monitor the game opens on; 0 is the first."}, {"aspect_ratio", L"Shape of the picture. 4:3 is the original."},
    {"frame_limit", L"Most pictures a second. With VSync on, never above your monitor's refresh rate."},
    {"texture_resolution", L"How sharp textures are."}, {"object_detail", L"How detailed objects are. Medium is the original."}, {"shadow_detail", L"How detailed shadows are."}, {"draw_distance", L"How far the game draws."},
};

std::vector<Field> restore()
{
    const Settings settings = settings_read(settings_file());
    std::vector<Field> fields(1);
    fields[0].section = "game";
    fields[0].key = "path";
    fields[0].label = L"Game";
    fields[0].kind = Kind::disc;
    fields[0].restart = true;
    fields[0].value = settings.executable.u8string();
    int category = -1;
    std::string section;
    for (const Setting& setting : settings_list())
    {
        if (section != setting.section)
        {
            section = setting.section;
            ++category;
            if (section == "graphics")
            {
                Field notice;
                notice.kind = Kind::notice;
                notice.section = "launcher";
                notice.key = "hardware_notice";
                notice.category = category;
                notice.rank = -3;
                notice.label = L"Enhanced graphics are off by default for a reason";
                notice.summary = L"Only touch this section if you know about computers and how strong yours is. Old PC or onboard graphics? Leave it alone.";
                notice.caution = notice.wide = notice.transient = notice.live = notice.ignores_master = true;
                fields.push_back(std::move(notice));
            }
        }
        Field f;
        f.section = section;
        f.key = setting.key;
        f.label = labels.at(setting.key);
        f.help = setting.help;
        if (f.key == "controller")
            f.help =
                "Xbox button names. Move with the left stick and look with the right. Hold LB to run, B to sneak or the left stick button to crouch. "
                "Press the right stick for first person. LT aims with Hold to aim enabled. RT fires or uses an item. X reloads and Y draws or holsters.\n\n"
                "A interacts. Hold A and use the D-pad up or down to choose an action. Left and right lean. Back opens the map. Start pauses.\n\n"
                "RB opens inventory. Point with the right stick or cycle with the D-pad. A equips, X drops and B cancels. "
                "In menus either stick moves the pointer. A clicks and B goes back.";
        else if (f.key == "confession")
            f.help =
                "The confession at Gontranno uses eight of thirteen recordings in the English game. The scene skips one of Father Vittorio's replies "
                "even though its subtitle survives. Four more recordings have no captions.\n\n"
                "In the longer exchange, 47 explains what he gave to charity and tells Vittorio how closely he has guarded his secret. "
                "The numbered recordings show where the five lines belong. The files give no reason for the cuts.\n\n"
                "Start The Gontranno Sanctuary and follow Vittorio to confession. The original camera pan lasts about 33 seconds longer. "
                "Subtitles include four new transcriptions. Requires the original English PC scene files.";
        else if (f.key == "training")
            f.help =
                "In the garden shed at Gontranno, Diana teaches 47 how to use his laptop. The game includes a separate recording and subtitle "
                "in which she explains what it means when the laptop flashes and beeps. The training script skips that tip.\n\n"
                "Its place among the other training recordings suggests it was meant to help new players notice incoming messages. "
                "The files give no reason for the omission.\n\n"
                "Start The Gontranno Sanctuary and follow the tutorial to the shed. Listen after Diana's first briefing to hear her original tip. "
                "It adds no new task and leaves the laptop controls unchanged.";
        else if (f.key == "extended_training")
            f.help =
                "Diana recorded two short instructions for the tutorial at Gontranno. The English game keeps the recordings and their captions "
                "alongside her other lessons but skips both when you play.\n\n"
                "The wording suggests Diana originally gave more guidance on picking up items and practising with them. "
                "We restored her pickup prompt after The Tool Shed and her practice prompt after Scare Crow.\n\n"
                "Start The Gontranno Sanctuary and follow the tutorial. Practice remains optional. Diana's laptop tip has its own switch.";
        else if (f.key == "intro_monologue")
            f.help =
                "The monastery sound bank contains a recording of 47 in the confessional. His English caption is filed under Intro. "
                "The opening sequence ends with 47 praying, yet the sound list for that shot contains only two effects.\n\n"
                "The caption suggests the opening once had a spoken ending. We restored the recording and subtitle to the prayer scene. "
                "We chose the timing because the original cue is missing.\n\n"
                "Start a new game and let the opening sequence finish.";
        else if (f.key == "hidden_valley_gauntlet")
            f.help =
                "Both snow maps retain the title Hidden Valley Gauntlet. Their terrain sections run from 01 to 12 across both maps, "
                "and an unused C3-2 mission controller survives alongside C3-2a and C3-2b.\n\n"
                "These clues suggest the developers once planned the approach to the castle as one operation. "
                "We joined Hidden Valley and At the Gates into a single run with one results screen at the castle.\n\n"
                "Start Hidden Valley to continue automatically at the pass. The next map loads with its own guards and objectives. "
                "Your health, compatible ninja disguise, normal loadout, statistics and remaining saves carry over. "
                "Restart applies to the current map. The timer covers both legs on uninterrupted runs. You can still start At the Gates separately.";
        else if (f.key == "restored_rosary")
            f.help =
                "The original inventory contains a name and description for rosary beads. When 47 prepares the wire, "
                "the game still checks for a rosary sound cue.\n\n"
                "This restores the inventory text and replaces the fiber wire with a rosary. "
                "The beads and cross follow 47’s hands during the original animation. "
                "The model is included and works with Remastered weapons off.";
        else if (f.key == "poison_syringe")
            f.help =
                "The inventory lists a close combat syringe with poison. The game also checks for poison by name during a close attack "
                "and has animations for preparing, using and missing with a syringe. No complete equippable version survives.\n\n"
                "We connected those clips to a new item using the scalpel slot, a rebuilt syringe model and the game's "
                "close combat rules. We kept the normal victim reaction because the named poison clip is missing. The starting kit is our reconstruction.\n\n"
                "Select the syringe and approach from behind as with the wire. Terminal Hospitality keeps its original scalpel and mission items.";
        else if (f.key == "restored_disguises")
            f.help =
                "In Kirov Park Meeting, two soldiers have no outfit links even though other soldiers wearing the same uniform have both. "
                "Three bodyguards offer the other suit despite the mission containing both versions.\n\n"
                "This may have been an oversight while placing the guards. The files do not tell us why these links differ. "
                "We used the outfits already in the park and kept the original suspicion rules.\n\n"
                "Start Kirov Park Meeting and use Take clothes on a fallen guard. The two soldiers can now supply uniforms "
                "and the three bodyguards give you the suit they wear.";
        else if (f.key == "uncensored")
            f.help = std::string(uncensored_ready(uncensored_folder()) ? "Ready." : "Not active yet: the restoration files are missing from this package.") +
                "\n\nSteam's version 1.02 edits the three Gurdwara missions. This brings back the original scenes.\n\n"
                "Temple City Ambush: five female cult members, gurdwara in the briefing, the Kali lines, "
                "and a slur that 1.02 mutes.\n\n"
                "The Death of Hannelore: three bottles, a guard's line, and the original posters and boxes.\n\n"
                "Terminal Hospitality: the Hindu carvings, posters and PharmaShiva boxes, plus two spoken lines.\n\n"
                "Every other mission keeps using your Steam files. A save made inside one of these missions keeps the version "
                "it was made in, so restart the mission after switching.";
        f.summary = summaries.count(f.key) ? summaries.at(f.key) : wide(setting.help);
        f.initial = setting.initial;
        f.value = settings[setting.key];
        f.category = category;
        f.rank = (int)fields.size();
        // watch_settings in host.cpp takes these over.
        const bool models = f.key == "remastered_weapons" || f.key == "remaster_props";
        f.live = section == "cheats" || models || (section == "graphics" && f.key != "upscaler" && f.key != "upscaler_quality" && f.key != "frame_generation") || section == "camera" || f.key == "gamma" || f.key == "screenshots" || f.key == "controller";
        f.immediate = models || section == "cheats";
        f.restart = !f.live;
#ifndef _WIN32
        // These need DirectX 12.
        if (f.key == "backend" || f.key == "upscaler" || f.key == "upscaler_quality" || f.key == "frame_generation" || f.key == "aether_gi")
        {
            f.unavailable = true;
            f.summary = f.key == "backend" ? L"The Linux version always uses Vulkan." : L"Needs DirectX 12, which only Windows has.";
        }
#endif
        f.choices = setting.choices;
        f.dropdown = f.key == "upscaler_quality";
        f.kind = f.choices.empty() ? Kind::slider : f.choices.front() == "false" ? Kind::toggle : Kind::choice;
        f.wide = true;
        if (f.kind == Kind::slider)
        {
            f.immediate = f.live;
            f.minimum = (float)setting.low;
            f.maximum = (float)setting.high;
            f.whole = setting.low == std::floor(setting.low);
            f.step = !f.whole ? 0.1f : setting.high == 100 ? 5.f : 1.f;
        }
        fields.push_back(std::move(f));
    }
    return fields;
}

void save(const std::vector<Field>& fields)
{
    Settings settings;
    settings.executable = std::filesystem::u8path(fields.at(0).value);
    for (size_t i = 1; i < fields.size(); ++i)
        if (!fields[i].transient)
            settings.values[fields[i].key] = fields[i].value;
    settings_write(settings_file(), settings);
}

std::wstring segment_label(const Field& f, const std::string& value)
{
    const auto names = choice_labels.find(f.key);
    if (names != choice_labels.end() && names->second.count(value))
        return names->second.at(value);
    std::wstring label = wide(value);
    label[0] = towupper(label[0]);
    return label;
}

std::wstring slider_text(const Field& f)
{
    return wide(f.value) + (f.section == "sound" ? L"%" : f.key == "field_of_view" ? L"\x00B0" : f.key == "camera_distance" ? L" m" : L"");
}

// Offers only what the chosen upscaler can do on this PC's GPU.
void refresh([[maybe_unused]] std::vector<Field>& fields, const Field*)
{
#ifdef _WIN32
    const auto find = [&](const char* key) -> Field& { return *std::find_if(fields.begin(), fields.end(), [&](const Field& f) { return f.key == key; }); };
    const std::string upscaler = find("backend").value == "vulkan" ? "off" : find("upscaler").value;
    const unsigned most = frame_generation::maximum_multiplier(upscaler);
    Field& generation = find("frame_generation");
    generation.unavailable = most < 2;
    generation.summary = most > 1 ? L"Adds pictures for smoother motion. Up to " + std::to_wstring(most) + L"\u00D7 with this upscaler. Auto fits your monitor and FPS limit." :
                         find("backend").value == "vulkan" ? L"Needs DirectX 12." :
                         upscaler == "off" ? L"Choose an upscaler first." : L"DLSS frame generation needs an RTX 40 or 50. Choose FSR or XeSS as the upscaler instead.";
    // Without an upscaler the choice stays for when one returns.
    if (upscaler == "off")
        return;
    generation.choices = {"off"};
    if (most > 1)
        generation.choices.push_back("auto");
    for (unsigned i = 2; i <= most; ++i)
        generation.choices.push_back(std::to_string(i));
    if (std::find(generation.choices.begin(), generation.choices.end(), generation.value) == generation.choices.end())
        generation.value = generation.choices.back();
#endif
}

Config configuration()
{
    Config config;
    // Local builds carry the placeholder version 0.0, which also keeps the updater from replacing them.
    const bool local_build = std::wstring_view(RELEASE_WIDE(RELEASE_VERSION)) == L"0.0";
    config.title = local_build ? L"Hitman 2: Silent Assassin (local build)" : L"Hitman 2: Silent Assassin v" RELEASE_WIDE(RELEASE_VERSION);
    config.hero_resource = 5;
    config.wordmark = L"HITMAN 2";
    config.subtitle = L"SILENT ASSASSIN";
    config.disc_prompt = L"Choose hitman2.exe in your game folder";
    config.disc_filter = L"Hitman 2: Silent Assassin (hitman2.exe)\0hitman2.exe\0All files\0*.*\0";
    config.cleanup_warning =
        L"Delete the entire cache, including all saves and settings?\n\n"
        L"This permanently deletes your saves, settings, logs, runtime files and prepared game data. "
        L"Your original installation and custom files stay untouched. The next launch rebuilds the cache.";
    config.cleanup_detail = L"Permanently deletes the whole cache, including saves and settings. Keeps your original game and custom files.";
    config.cleanup_summary = L"Delete cache, saves and settings";
    config.sections.assign(std::begin(sections), std::end(sections));
    config.graphics_master = "advanced_renderer";
    config.merge_settings = true;
    config.restore = restore;
    config.save = save;
    config.refresh = refresh;
    config.segment_label = segment_label;
    config.summary = [](const Field& f) { return f.summary; };
    config.slider_text = slider_text;
    config.launch_command = [](const std::vector<Field>& fields)
    {
        if (!std::filesystem::is_regular_file(std::filesystem::u8path(fields.at(0).value)))
            throw std::runtime_error("Choose hitman2.exe in your game folder first.");
        return quote(executable().wstring()) + L" --play --allow-vulkan-retry";
    };
    config.retry_launch_code = retry_vulkan_exit;
    config.retry_launch_command = quote(executable().wstring()) + L" --play --backend vulkan";
    return config;
}
}

int run_launcher()
{
    return run(configuration());
}

int verify_launcher()
{
    validate(configuration(), restore());
    std::printf("Launcher configuration is valid; game: %s\n", settings_read(settings_file()).executable.u8string().c_str());
    return 0;
}

int clear_player_data()
{
    const auto root = settings_file().parent_path();
    recompilation_launcher::check_cache_tree(root);
    std::filesystem::remove_all(root);
    std::puts("Cache, saves and settings deleted.");
    return 0;
}
