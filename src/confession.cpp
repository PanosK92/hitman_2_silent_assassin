#include "game.h"
#include "confession.h"
#include <cstring>
#include <io.h>
#include <fstream>
#include <memory>
#include <miniz.h>
#include <share.h>

namespace
{
using Bytes = std::vector<uint8_t>;

uint32_t read(const Bytes& data, size_t offset)
{
    uint32_t value;
    std::memcpy(&value, data.data() + offset, 4);
    return value;
}

void put(Bytes& data, size_t offset, uint32_t value)
{
    std::memcpy(data.data() + offset, &value, 4);
}

bool compress_scene(Bytes& file, const Bytes& scene)
{
    file.resize(9 + mz_compressBound((mz_ulong)scene.size()));
    const size_t packed = tdefl_compress_mem_to_mem(file.data() + 9, file.size() - 9, scene.data(), scene.size(), TDEFL_DEFAULT_MAX_PROBES);
    if (packed == 0)
        return false;
    file.resize(packed + 9);
    put(file, 0, uint32_t(scene.size()));
    put(file, 4, uint32_t(file.size()));
    return true;
}

// The English PC map has thirteen In_Church streams but only eight CharacterSound
// objects on the sequence. Give this list its own class table and serialized data.
// Both references are file offsets. Other objects and their offsets stay intact.
bool extend_scene(Bytes& file)
{
    Bytes scene(587552);
    if (read(file, 0) != scene.size() || read(file, 4) != file.size() ||
        tinfl_decompress_mem_to_mem(scene.data(), scene.size(), file.data() + 9, file.size() - 9, 0) != scene.size())
        return false;

    constexpr size_t list = 0x3ee7c, header = 55, stride = 61, classes = 0x2a4c;
    if (read(scene, 0x3f0bc) != list || read(scene, list) != 544 || read(scene, 0x3f0b0) != classes || read(scene, classes) != 9)
        return false;
    struct Cue { unsigned model, sound, frame; };
    // Model indexes preserve the actor, sound properties and final cue marker.
    // Start frames at 25 Hz allow the preceding WAV to finish before each reply.
    constexpr Cue cues[] = {
        {0, 0xf009, 0}, {1, 0xf05c, 55}, {2, 0xf0af, 130}, {1, 0xf102, 210},
        {3, 0xf155, 343}, {4, 0xf1a8, 623}, {3, 0xf1fb, 1050}, {4, 0xf24e, 1089},
        {3, 0xf2a1, 1346}, {4, 0xeeba, 1390}, {5, 0xef0e, 1731}, {6, 0xef62, 1910}, {7, 0xefb6, 2282}
    };
    const size_t start = scene.size(), size = header + std::size(cues) * stride + 1;
    const size_t table = start + ((size + 3) & ~size_t(3));
    scene.resize(table + 12 + std::size(cues) * 8);
    put(scene, 0x3f0bc, uint32_t(start));
    put(scene, 0x3f0b0, uint32_t(table));
    std::memcpy(scene.data() + start, scene.data() + list, header);
    std::memcpy(scene.data() + table, scene.data() + classes, 12);
    put(scene, start, uint32_t(size));
    put(scene, table, uint32_t(std::size(cues) + 1));
    scene[start + size - 1] = 0xff;
    for (size_t i = 0; i < std::size(cues); ++i)
    {
        const auto& cue = cues[i];
        const size_t row = start + header + i * stride;
        std::memcpy(scene.data() + table + 12 + i * 8, scene.data() + classes + 12, 8);
        std::memcpy(scene.data() + row, scene.data() + list + header + cue.model * stride, stride);
        put(scene, row + 6, cue.sound);
        put(scene, row + 16, cue.frame / 1500);
        put(scene, row + 21, cue.frame / 25 % 60);
        put(scene, row + 26, cue.frame % 25);
    }
    constexpr float end_frame = 2580;
    std::memcpy(scene.data() + 0x3edd4, &end_frame, 4);
    // Camera03 stores separate translation and rotation controller rates.
    // Traverse the original 1,750-frame pan once, with no wrap on the last frame.
    constexpr float rate = 25.f * 1749.f / end_frame;
    for (size_t offset : {0x3ec4c, 0x3eca4})
        std::memcpy(scene.data() + offset, &rate, 4);
    return compress_scene(file, scene);
}

// Preserve the nine existing English captions, including 4b. Insert the four
// transcribed replies into the sorted In_Church subtree of the LOC dictionary.
void add_captions(Bytes& file)
{
    constexpr size_t start = 54932, end = 55896, first = start + 33;
    Bytes entries(1 + 12 * 4);
    entries[0] = 13;
    size_t count = 0;
    auto add = [&](const uint8_t* from, const uint8_t* to)
    {
        if (count)
            put(entries, 1 + (count - 1) * 4, uint32_t(entries.size() - 49));
        entries.insert(entries.end(), from, to);
        ++count;
    };
    auto line = [&](const char* text, size_t size)
    {
        const auto* bytes = reinterpret_cast<const uint8_t*>(text);
        add(bytes, bytes + size);
    };
    constexpr char ten[] = "10b\0\1I understand, my son. You are very special. In this place your past is forgiven and your secret is safe. You are forgiven, my son. Go with God.";
    constexpr char seven[] = "7a\0\1I gave what I had.";
    constexpr char eight[] = "8b\0\1Well, blessed is he who considers the poor. Your troubled life is over. You have found peace and forgiveness here.";
    constexpr char nine[] = "9a\0\1You're the only one I've told.";
    line(ten, sizeof(ten));
    add(file.data() + first, file.data() + first + read(file, start + 1));
    for (size_t i = 1; i < 9; ++i)
        add(file.data() + first + read(file, start + 1 + (i - 1) * 4), file.data() + (i == 8 ? end : first + read(file, start + 1 + i * 4)));
    line(seven, sizeof(seven));
    line(eight, sizeof(eight));
    line(nine, sizeof(nine));
    file.erase(file.begin() + start, file.begin() + end);
    file.insert(file.begin() + start, entries.begin(), entries.end());
    // Siblings following Hitman in C0-1, and Monologue following Dialogue.
    for (size_t offset : {42022, 42026, 42030, 42034, 52875})
        put(file, offset, read(file, offset) + uint32_t(entries.size() - (end - start)));
}

bool rebuild_confession(mz_zip_archive& in, mz_zip_archive& out)
{
    bool scene = false, captions = false, sound = false;
    for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&in); ++i)
    {
        mz_zip_archive_file_stat entry{};
        if (!mz_zip_reader_file_stat(&in, i, &entry))
            return false;
        // Only touch the known English map. Preserve every other member, including
        // the camera keys and the sound bank, byte for byte in compressed form.
        const std::string_view name(entry.m_filename);
        const bool gms = name == "SCENES/C0-1/C0-1__MAIN.GMS";
        if (!gms && name != "SCENES/C0-1/C0-1__MAIN.LOC")
        {
            if (name == "SCENES/C0-1/C0-1__MAIN.SND")
                sound = entry.m_crc32 == 0xe3e4cc73;
            if (!mz_zip_writer_add_from_zip_reader(&out, &in, i))
                return false;
            continue;
        }
        if (entry.m_crc32 != (gms ? 0xf580986d : 0x82887da7) || entry.m_uncomp_size != (gms ? 144237 : 57267))
            return false;
        Bytes bytes(size_t(entry.m_uncomp_size));
        if (!mz_zip_reader_extract_to_mem(&in, i, bytes.data(), bytes.size(), 0))
            return false;
        if (gms)
        {
            if (!extend_scene(bytes))
                return false;
            scene = true;
        }
        else
        {
            add_captions(bytes);
            captions = true;
        }
        if (!mz_zip_writer_add_mem(&out, entry.m_filename, bytes.data(), bytes.size(), MZ_BEST_SPEED))
            return false;
    }
    return scene && captions && sound && mz_zip_writer_finalize_archive(&out);
}

using Stream = std::unique_ptr<FILE, decltype(&fclose)>;

HANDLE duplicate_read_handle(FILE* stream)
{
    HANDLE file;
    if (fseek(stream, 0, SEEK_SET) ||
        !DuplicateHandle(GetCurrentProcess(), (HANDLE)_get_osfhandle(_fileno(stream)),
                         GetCurrentProcess(), &file, GENERIC_READ, FALSE, 0))
        return INVALID_HANDLE_VALUE;
    return file;
}

HANDLE archive(const std::filesystem::path& source, const char* prefix, bool (*rebuild)(mz_zip_archive&, mz_zip_archive&))
{
    // The game seeks freely inside the ZIP. Keep a temporary copy only as long
    // as its guest handle is open. Never overwrite an existing cache file.
    const auto temp = game->cache / (prefix + std::to_string(GetCurrentProcessId()) + ".tmp");
    Stream input(_wfsopen(source.c_str(), L"rb", _SH_DENYNO), fclose);
    Stream output(_wfsopen(temp.c_str(), L"w+bxTD", _SH_DENYNO), fclose);
    mz_zip_archive in{}, out{};
    if (!input || !output || !mz_zip_reader_init_cfile(&in, input.get(), 0, 0))
        return INVALID_HANDLE_VALUE;
    const bool writer = mz_zip_writer_init_cfile(&out, output.get(), 0);
    const bool ready = writer && rebuild(in, out);
    if (writer)
        mz_zip_writer_end(&out);
    mz_zip_reader_end(&in);
    return ready ? duplicate_read_handle(output.get()) : INVALID_HANDLE_VALUE;
}

// Only the monastery carries this line. Borrow the English bank's references
// and use the exact actor cue layout from its first confession line.
Bytes intro_whd;
std::string caption;
std::atomic<ULONGLONG> voice_start = 0;

bool checked_member(mz_zip_archive& zip, const char* name, uint32_t crc, Bytes& data)
{
    const int i = mz_zip_reader_locate_file(&zip, name, nullptr, 0);
    mz_zip_archive_file_stat e{};
    if (i < 0 || !mz_zip_reader_file_stat(&zip, i, &e) || e.m_crc32 != crc || e.m_uncomp_size > 200000)
        return false;
    data.resize(size_t(e.m_uncomp_size));
    return mz_zip_reader_extract_to_mem(&zip, i, data.data(), data.size(), 0);
}

bool uncompress_scene(Bytes& file, Bytes& scene)
{
    return file.size() >= 9 && read(file, 0) == scene.size() && read(file, 4) == file.size() &&
        tinfl_decompress_mem_to_mem(scene.data(), scene.size(), file.data() + 9, file.size() - 9, 0) == scene.size();
}

bool checked_header(const std::filesystem::path& path, uint32_t crc, Bytes& bytes)
{
    std::ifstream file(path, std::ios::binary);
    return file.read(reinterpret_cast<char*>(bytes.data()), bytes.size()) && file.peek() == EOF &&
           mz_crc32(0, bytes.data(), bytes.size()) == crc;
}

bool rebuild_intro(mz_zip_archive& in, mz_zip_archive& out)
{
    const auto scenes = game->options.install / "Scenes";
    const auto source = scenes / "C0-1";
    Stream input(_wfsopen((source / "C0-1__MAIN.ZIP").c_str(), L"rb", _SH_DENYNO), fclose);
    mz_zip_archive monastery{};
    if (!input || !mz_zip_reader_init_cfile(&monastery, input.get(), 0, 0))
        return false;
    Bytes gms, snd, loc, reference(587552);
    const bool found = checked_member(monastery, "SCENES/C0-1/C0-1__MAIN.GMS", 0xf580986d, gms) &&
        checked_member(monastery, "SCENES/C0-1/C0-1__MAIN.LOC", 0x82887da7, loc) &&
        checked_member(monastery, "SCENES/C0-1/C0-1__MAIN.SND", 0xe3e4cc73, snd);
    mz_zip_reader_end(&monastery);
    if (!found || loc.size() != 57267 || snd.size() != 93780 || !uncompress_scene(gms, reference))
        return false;

    Bytes scene(80320), bank, whd(5269), cues(51661);
    constexpr char map_name[] = "SCENES/Intro/IntroSequence.GMS";
    constexpr char bank_name[] = "SCENES/Intro/IntroSequence.SND";
    if (!checked_member(in, map_name, 0xd3791bda, gms) || !uncompress_scene(gms, scene) ||
        !checked_member(in, bank_name, 0x43f1c054, bank) || bank.size() != 4467 ||
        !checked_header(scenes / "Intro" / "IntroSequence.WHD", 0xa14ee117, whd) ||
        !checked_header(source / "C0-1__MAIN.WHD", 0x22a50c7b, cues))
        return false;

    // Append the stream metadata before the WHD terminator, then insert
    // the named SND record and its index ahead of the two effect tables.
    constexpr unsigned wave = 5269 - 8, sound = 0xff7, path_size = 61, record_size = path_size + 16;
    whd.insert(whd.begin() + wave, cues.begin() + 0x9bd4, cues.begin() + 0x9c41);
    put(whd, wave + path_size + 4, wave);
    put(whd, 0, uint32_t(whd.size() - 8));
    put(whd, 4, uint32_t(whd.size()));
    bank.insert(bank.begin() + sound, snd.begin() + 0xf486, snd.begin() + 0xf486 + record_size);
    put(bank, sound + path_size + 4, sound);
    put(bank, sound + path_size + 8, wave + path_size);
    constexpr unsigned table = sound + record_size, extra = table + 64 * 4;
    bank.insert(bank.begin() + extra, 4, 0);
    put(bank, extra, sound + path_size);
    put(bank, 0, uint32_t(bank.size() - 48));
    put(bank, 4, uint32_t(bank.size()));
    put(bank, bank.size() - 48, 65);
    put(bank, bank.size() - 24, table);
    put(bank, bank.size() - 20, extra + 4);
    put(bank, bank.size() - 16, extra + 4 + 17 * 4);

    // Preserve both existing Pray effects. Extend the list rather than the
    // camera shot. At 25 fps, frame 200 starts the breaths, then the line
    // finishes just before the original cut to black at frame 450.
    const size_t row = scene.size(), length = 0x17e + 61;
    const size_t types = row + ((length + 3) & ~size_t(3));
    constexpr char character_sound[] = "ZLIST_CutSequenceCharacterSound";
    scene.resize(types + 36 + sizeof(character_sound));
    std::memcpy(scene.data() + row, scene.data() + 0x5614, 0x17d);
    put(scene, row, uint32_t(length));
    const size_t cue = row + 0x17d;
    std::memcpy(scene.data() + cue, reference.data() + 0x3eeb3, 61);
    put(scene, cue + 1, 0x800000af); // Hero_as_gardener, Pray
    put(scene, cue + 6, sound + path_size);
    put(scene, cue + 21, 8);
    scene[row + length - 1] = 0xff;
    std::memcpy(scene.data() + types, scene.data() + 0x68c, 28);
    put(scene, types, 4);
    put(scene, types + 28, uint32_t(types + 36));
    put(scene, types + 32, 0x3f800000);
    std::memcpy(scene.data() + types + 36, character_sound, sizeof(character_sound));
    put(scene, 0x5794 + 20, uint32_t(types));
    put(scene, 0x5794 + 32, uint32_t(row));
    if (!compress_scene(gms, scene))
        return false;

    for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&in); ++i)
    {
        mz_zip_archive_file_stat entry{};
        if (!mz_zip_reader_file_stat(&in, i, &entry))
            return false;
        const std::string_view name(entry.m_filename);
        const Bytes* data = name == map_name ? &gms : name == bank_name ? &bank : nullptr;
        if (data ? !mz_zip_writer_add_mem(&out, entry.m_filename, data->data(), data->size(), MZ_BEST_SPEED)
                 : !mz_zip_writer_add_from_zip_reader(&out, &in, i))
            return false;
    }
    if (!mz_zip_writer_finalize_archive(&out))
        return false;

    for (const auto& [key, value] : game->options.game_entries)
        if (key == "Subtitles" && value == "1")
            caption.assign(reinterpret_cast<const char*>(loc.data() + 0xdda0), 25);
    intro_whd = std::move(whd);
    return true;
}
}

HANDLE confession_archive(const std::filesystem::path& source)
{
    const HANDLE file = archive(source, "confession-", rebuild_confession);
    if (file != INVALID_HANDLE_VALUE)
        log_line("Gontranno: restored five original confession recordings with English captions");
    return file;
}

HANDLE intro_file(const std::filesystem::path& source, const std::filesystem::path& relative)
{
    if (_wcsicmp(relative.extension().c_str(), L".ZIP") == 0)
    {
        voice_start = 0;
        caption.clear();
        intro_whd.clear();
        if (_wcsicmp(relative.c_str(), LR"(SCENES\Intro\IntroSequence.ZIP)") == 0)
        {
            const HANDLE file = archive(source, "prayer-", rebuild_intro);
            if (file == INVALID_HANDLE_VALUE)
            {
                intro_whd.clear();
                caption.clear();
            }
            else
                log_line("Gontranno: restored 47's recording in the opening prayer scene");
            return file;
        }
    }
    if (!intro_whd.empty() && _wcsicmp(relative.c_str(), LR"(SCENES\Intro\IntroSequence.WHD)") == 0)
    {
        static uint32_t open_id = 0;
        const auto temp = game->cache / ("prayer-wave-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(++open_id) + ".tmp");
        Stream output(_wfsopen(temp.c_str(), L"w+bxTD", _SH_DENYNO), fclose);
        if (output && fwrite(intro_whd.data(), 1, intro_whd.size(), output.get()) == intro_whd.size())
            return duplicate_read_handle(output.get());
    }
    return INVALID_HANDLE_VALUE;
}

void intro_stream_seek(DWORD offset)
{
    if (offset == 0x33d210 && !caption.empty())
        voice_start = GetTickCount64();
}

// The original intro has no subtitle window. Start the caption at the
// spoken words after the breaths, and cancel when the next scene loads.
const char* intro_caption()
{
    const auto start = voice_start.load();
    const auto elapsed = GetTickCount64() - start;
    return start && elapsed >= 5300 && elapsed < 8400 ? caption.c_str() : nullptr;
}
