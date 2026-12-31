#include "uncensored.h"
#include "files.h"
#include "imports.h"
#include "memory.h"
#include "recompilation_launcher.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <fstream>
#include <miniz.h>
#include <optional>
#include <vector>
#include <windows.h>

namespace
{
namespace fs = std::filesystem;

// 1.02 draws the names and messages of its HUD with a text class that 1.01 did not have yet. A scene lists how many objects
// of each class it may hold and how many of them the program may create, and nothing beyond that can be created, so a 1.01
// scene leaves the HUD without its texts. These are the numbers in 1.02's own Gurdwara scenes.
constexpr uint32_t blur_text = 0x200432, blur_text_created = 8, blur_text_objects = 10, blur_text_size = 0x140;
constexpr uint32_t character_group = 0x43484f42; // CHOB
constexpr uint32_t scene_size = 0x41d820, scene_groups = 0x427480;

PageFunction size_page = nullptr, groups_page = nullptr;
std::atomic<bool> old_scene = false;
std::optional<bool> saved_version; // of the save being loaded, until its mission opens

std::string lower(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char ch) { return (char)std::tolower(ch); });
    return text;
}

bool files_ready()
{
    static const bool ready = []
    {
        const bool found = uncensored_ready(uncensored_folder());
        if (game->options.uncensored)
            log_line("Uncensored: %s", found ? "using the 1.01 Gurdwara missions" : "no complete English 1.01 files, using the install's");
        return found;
    }();
    return ready;
}

// Adds up the objects of a scene and their bytes, from its list of classes: (count, bytes, list, entries).
uint32_t size_with_text(Cpu& c, uint32_t pc)
{
    if (pc == scene_size && old_scene)
    {
        const uint32_t count = arg(c, 0), bytes = arg(c, 1), list = arg(c, 2), entries = arg(c, 3);
        bool found = false;
        for (uint32_t i = 0; i < entries; ++i)
            found |= c.rd32(list + i * 12) == blur_text;
        if (!found)
        {
            c.wr32(count, c.rd32(count) + blur_text_objects);
            c.wr32(bytes, c.rd32(bytes) + blur_text_objects * blur_text_size);
        }
    }
    return size_page(c, pc);
}

// Copies the scene's list of what the program may create. The header has the offset of the groups at +0x20, each with its
// tag, first entry and number of entries, and of the entries at +0x24, each with a class and a number. Both start with a count.
uint32_t groups_with_text(Cpu& c, uint32_t pc)
{
    if (pc == scene_groups && old_scene)
    {
        const uint32_t header = arg(c, 0);
        if (c.rd32(header + 0x20) && c.rd32(header + 0x24))
        {
            const uint32_t groups = header + c.rd32(header + 0x20), entries = header + c.rd32(header + 0x24);
            const uint32_t group_count = c.rd32(groups), count = c.rd32(entries);
            uint32_t at = 0;
            bool found = false;
            for (uint32_t i = 0; i < group_count; ++i)
            {
                const uint32_t group = groups + 4 + i * 12;
                if (c.rd32(group) == character_group)
                    at = c.rd32(group + 4) + c.rd32(group + 8);
            }
            for (uint32_t i = 0; i < count; ++i)
                found |= c.rd32(entries + 4 + i * 8) == blur_text;
            constexpr uint32_t capacity = 256;
            if (at && at <= count && count < capacity && !found)
            {
                static const uint32_t longer = heap_alloc(4 + capacity * 8, true);
                c.wr32(longer, count + 1);
                for (uint32_t i = 0; i < count; ++i)
                {
                    const uint32_t from = entries + 4 + i * 8, to = longer + 4 + (i < at ? i : i + 1) * 8;
                    c.wr32(to, c.rd32(from));
                    c.wr32(to + 4, c.rd32(from + 4));
                }
                c.wr32(longer + 4 + at * 8, blur_text);
                c.wr32(longer + 8 + at * 8, blur_text_created);
                for (uint32_t i = 0; i < group_count; ++i)
                {
                    const uint32_t group = groups + 4 + i * 12;
                    if (c.rd32(group) == character_group)
                        c.wr32(group + 8, c.rd32(group + 8) + 1);
                    else if (c.rd32(group + 4) >= at)
                        c.wr32(group + 4, c.rd32(group + 4) + 1);
                }
                c.wr32(header + 0x24, longer - header);
                log_line("Uncensored: added the HUD text class to the scene");
            }
        }
    }
    return groups_page(c, pc);
}
}

fs::path uncensored_folder()
{
    const fs::path folder = recompilation_launcher::executable().parent_path() / "cache" / "uncensored";
    if (uncensored_ready(folder))
        return folder;
    const HRSRC entry = FindResourceW(nullptr, MAKEINTRESOURCEW(8), MAKEINTRESOURCEW(10));
    const DWORD size = entry ? SizeofResource(nullptr, entry) : 0;
    const auto* data = size ? static_cast<const char*>(LockResource(LoadResource(nullptr, entry))) : nullptr;
    if (!data)
        return folder;
    mz_zip_archive zip{};
    if (!mz_zip_reader_init_mem(&zip, data, size, 0))
        return folder;
    for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&zip); ++i)
    {
        mz_zip_archive_file_stat info{};
        if (!mz_zip_reader_file_stat(&zip, i, &info))
            break;
        const fs::path name = fs::u8path(info.m_filename);
        if (name.has_root_path() || std::find(name.begin(), name.end(), "..") != name.end())
            break;
        const fs::path file = folder / name;
        std::error_code error;
        fs::create_directories(file.parent_path(), error);
        std::vector<char> bytes(static_cast<size_t>(info.m_uncomp_size));
        if (!mz_zip_reader_extract_to_mem(&zip, i, bytes.data(), bytes.size(), 0))
            break;
        std::ofstream out(file, std::ios::binary);
        out.write(bytes.data(), (std::streamsize)bytes.size());
        if (!out)
            break;
    }
    mz_zip_reader_end(&zip);
    return folder;
}

bool uncensored_ready(const fs::path& folder)
{
    // Sizes of the English 1.01 files. Every one differs from its 1.02 counterpart, so a mixed copy is turned down.
    static constexpr std::pair<const wchar_t*, uintmax_t> expected[] =
    {
        {L"streams.wav", 109363483},
        {L"Scenes/C6-1/C6-1_Briefing.WHD", 13440}, {L"Scenes/C6-1/C6-1_Briefing.ZIP", 3278939},
        {L"Scenes/C6-1/C6-1__LOAD.ZIP", 704157},
        {L"Scenes/C6-1/C6-1__MAIN.WAV", 2360080}, {L"Scenes/C6-1/C6-1__MAIN.WHD", 56434}, {L"Scenes/C6-1/C6-1__MAIN.ZIP", 13185655},
        {L"Scenes/C6-2/C6-2_Briefing.WHD", 10687}, {L"Scenes/C6-2/C6-2_Briefing.ZIP", 1492520},
        {L"Scenes/C6-2/C6-2_CUT_CultLeader.ZIP", 907628}, {L"Scenes/C6-2/C6-2__LOAD.ZIP", 803007},
        {L"Scenes/C6-2/C6-2__MAIN.WHD", 48020}, {L"Scenes/C6-2/C6-2__MAIN.ZIP", 11731837},
        {L"Scenes/C6-3/C6-3_Briefing.WHD", 11458}, {L"Scenes/C6-3/C6-3_Briefing.ZIP", 2076975},
        {L"Scenes/C6-3/C6-3_CUT_UNFindsNuke.WHD", 12528}, {L"Scenes/C6-3/C6-3_CUT_UNFindsNuke.ZIP", 2297526},
        {L"Scenes/C6-3/C6-3__LOAD.ZIP", 723728},
        {L"Scenes/C6-3/C6-3__MAIN.WHD", 51789}, {L"Scenes/C6-3/C6-3__MAIN.ZIP", 13321108},
    };
    return std::all_of(std::begin(expected), std::end(expected), [&](const auto& file)
    {
        std::error_code error;
        const auto size = fs::file_size(folder / file.first, error);
        return !error && size == file.second;
    });
}

fs::path uncensored_file(const fs::path& relative)
{
    const bool ready = files_ready();
    std::string name = lower(relative.u8string());
    std::replace(name.begin(), name.end(), '/', '\\');
    const bool mission = name.starts_with("scenes\\c6-");
    // The archive of a scene opens first and decides for the files that go with it.
    if (name.starts_with("scenes\\") && name.ends_with(".zip"))
    {
        const bool wanted = mission && saved_version.value_or(game->options.uncensored);
        if (wanted && saved_version && !ready)
            fatal("This save was made in an uncensored mission. The restoration files could not be unpacked from this executable. Restart the mission, or download the executable again.");
        old_scene = wanted && ready;
        if (name.ends_with("__main.zip"))
            saved_version.reset();
    }
    // A WHD holds offsets into its own release's streams.wav. The game opens that file again after each WHD, so the last WHD
    // tells which release the next streams.wav belongs to.
    static bool old_streams = false;
    if (name.ends_with(".whd"))
        old_streams = mission && old_scene;
    if (!(mission && old_scene) && !(old_streams && name == "streams.wav"))
        return {};
    const fs::path path = host_path(uncensored_folder(), relative);
    std::error_code ignored;
    return fs::is_regular_file(path, ignored) ? path : fs::path();
}

void uncensored_save(const fs::path& own, bool writing)
{
    // A save is <slot>.1, .2, .3 and .blap. Saving writes .3 and then .2, and reads each back. Loading reads .2 before it
    // opens the mission.
    if (lower(own.parent_path().filename().u8string()) != "save")
        return;
    static fs::path written;
    const std::string part = own.extension().u8string();
    fs::path mark = own;
    mark.replace_extension(".uncensored");
    std::error_code ignored;
    if (writing && part == ".3")
    {
        if (old_scene)
            std::ofstream(mark) << "Made in a 1.01 mission.\n";
        else
            fs::remove(mark, ignored);
    }
    else if (part == ".2")
    {
        if (writing)
            written = own;
        else if (written == own)
            written.clear();
        else
            saved_version = fs::is_regular_file(mark, ignored);
    }
}

void uncensored_install(std::vector<PageFunction>& pages)
{
    size_page = pages[scene_size >> 12];
    groups_page = pages[scene_groups >> 12];
    pages[scene_size >> 12] = size_with_text;
    pages[scene_groups >> 12] = groups_with_text;
}
