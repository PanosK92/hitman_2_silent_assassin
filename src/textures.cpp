#include "gpu.h"
#include "textures.h"
#include "fonts.h"
#include "d3d8.h"
#include "imports.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <fstream>
#include <mutex>
#include <semaphore>
#include <set>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <windows.h>

namespace
{
// RenderD3D.dll makes a texture from an entry of the level's .TEX file with this method. Its arguments are the entry,
// whose second method gives the name, and the renderer's record, which holds the Direct3D texture afterwards.
constexpr uint32_t create_texture = 0x10011550, create_texture_slot = 0x10042854;
constexpr uint32_t record_texture = 0x38;
constexpr uint32_t largest_side = 16384;

std::unordered_map<std::string, std::filesystem::path> files;

std::unordered_map<std::string, float> tessellation;

std::string lower(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char letter) { return (char)std::tolower(letter); });
    return text;
}

// Fonts are named after a path; a file cannot hold those characters.
std::string file_name(std::string name)
{
    for (char& letter : name)
    {
        if (std::strchr("<>:\"/\\|?*", letter) || (unsigned char)letter < 32)
            letter = '_';
    }
    return name;
}

// A 4K PBR set needs several hundred MiB while decoded. Keep the original
// four workers on small machines and leave CPU time for the guest and driver.
unsigned texture_workers()
{
    static const unsigned count = std::clamp(std::thread::hardware_concurrency() / 2, 4u,
        SDL_GetSystemRAM() >= 24000 ? 12u : SDL_GetSystemRAM() >= 12000 ? 7u : 4u);
    return count;
}

// Reading and writing pictures happens on these threads, so that the game does not wait. They live as long as the game.
void run_later(std::function<void()> work, bool background = false)
{
    struct Queue
    {
        std::mutex lock;
        std::condition_variable wake;
        std::deque<std::function<void()>> work, background;
    };
    static Queue& queue = []() -> Queue&
    {
        Queue& made = *new Queue;
        for (unsigned i = 0; i < texture_workers(); ++i)
        {
            // Keep a lane open for the first menu page even during a cold
            // start with dozens of pending high-resolution model sheets.
            std::thread([&made, foreground = i == 0]
            {
                for (;;)
                {
                    std::unique_lock<std::mutex> hold(made.lock);
                    made.wake.wait(hold, [&] { return !made.work.empty() || (!foreground && !made.background.empty()); });
                    // Menu and scene requests take priority over model preloading.
                    auto& requests = made.work.empty() ? made.background : made.work;
                    auto next = std::move(requests.front());
                    requests.pop_front();
                    hold.unlock();
                    next();
                }
            }).detach();
        }
        return made;
    }();
    {
        std::lock_guard<std::mutex> hold(queue.lock);
        (background ? queue.background : queue.work).push_back(std::move(work));
    }
    if (background)
        queue.wake.notify_all();
    else
        queue.wake.notify_one();
}

// Scalar maps only need the green channel. Avoid expanding them to a second
// RGBA surface and then copying that whole surface into another allocation.
std::vector<uint8_t> picture_pixels(SDL_Surface* surface, uint32_t& width, uint32_t& height, bool scalar)
{
    std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> image(surface, SDL_DestroySurface);
    if (!image)
        return {};
    if ((uint32_t)std::max(image->w, image->h) > largest_side)
    {
        SDL_SetError("Texture larger than %u", largest_side);
        return {};
    }
    width = (uint32_t)image->w;
    height = (uint32_t)image->h;
    std::vector<uint8_t> pixels((size_t)width * height * (scalar ? 1 : 4));
    const bool green_second = image->format == SDL_PIXELFORMAT_RGBA32 || image->format == SDL_PIXELFORMAT_BGRA32 ||
                              image->format == SDL_PIXELFORMAT_RGB24 || image->format == SDL_PIXELFORMAT_BGR24;
    if ((scalar && !green_second) || SDL_ISPIXELFORMAT_INDEXED(image->format))
    {
        image.reset(SDL_ConvertSurface(image.get(), SDL_PIXELFORMAT_ARGB8888));
        if (!image)
            return {};
    }
    if (scalar)
    {
        const int stride = SDL_BYTESPERPIXEL(image->format);
        for (uint32_t y = 0; y < height; ++y)
        {
            const auto* row = static_cast<const uint8_t*>(image->pixels) + (size_t)y * image->pitch;
            for (uint32_t x = 0; x < width; ++x)
                pixels[(size_t)y * width + x] = row[stride * x + 1];
        }
    }
    else if (!SDL_ConvertPixels(image->w, image->h, image->format, image->pixels, image->pitch,
                                SDL_PIXELFORMAT_ARGB8888, pixels.data(), image->w * 4))
        return {};
    return pixels;
}

std::vector<uint8_t> read_picture(const std::filesystem::path& path, uint32_t& width, uint32_t& height, bool scalar = false)
{
    auto pixels = picture_pixels(SDL_LoadPNG(path.u8string().c_str()), width, height, scalar);
    if (pixels.empty())
        log_line("Texture %s could not be used: %s", path.u8string().c_str(), SDL_GetError());
    return pixels;
}

// The picture and its smaller levels, each the average of four pixels of the last.
std::vector<std::vector<uint8_t>> with_levels(std::vector<uint8_t> picture, uint32_t width, uint32_t height, size_t channels = 4)
{
    std::vector<std::vector<uint8_t>> levels;
    levels.push_back(std::move(picture));
    while (width > 1 || height > 1)
    {
        const std::vector<uint8_t>& from = levels.back();
        const uint32_t half_width = std::max(1u, width / 2), half_height = std::max(1u, height / 2);
        std::vector<uint8_t> half((size_t)half_width * half_height * channels);
        for (uint32_t y = 0; y < half_height; ++y)
        {
            const size_t top = (size_t)(y * 2) * width, bottom = (size_t)std::min(y * 2 + 1, height - 1) * width;
            for (uint32_t x = 0; x < half_width; ++x)
            {
                const size_t left = x * 2, right = std::min(x * 2 + 1, width - 1);
                for (size_t i = 0; i < channels; ++i)
                    half[((size_t)y * half_width + x) * channels + i] = (uint8_t)((from[(top + left) * channels + i] + from[(top + right) * channels + i] +
                        from[(bottom + left) * channels + i] + from[(bottom + right) * channels + i] + 2) / 4);
            }
        }
        levels.push_back(std::move(half));
        width = half_width;
        height = half_height;
    }
    return levels;
}

// Averaging hides fine relief from the smaller levels, which would leave cut and engraved metal glossier the farther it is.
// What the normals of a level spread around their mean becomes roughness instead (Toksvig, with the GGX width).
void keep_relief(std::vector<std::vector<uint8_t>>& levels, uint32_t width, uint32_t height)
{
    for (size_t level = 1; level < levels.size(); ++level)
    {
        const auto& from = levels[level - 1];
        auto& to = levels[level];
        const uint32_t half_width = std::max(1u, width / 2), half_height = std::max(1u, height / 2);
        for (uint32_t y = 0; y < half_height; ++y)
        {
            for (uint32_t x = 0; x < half_width; ++x)
            {
                float sum[3] = {}, spread = 0;
                for (int corner = 0; corner < 4; ++corner)
                {
                    const uint32_t from_x = std::min(x * 2 + (corner & 1), width - 1), from_y = std::min(y * 2 + corner / 2, height - 1);
                    const uint8_t* pixel = &from[((size_t)from_y * width + from_x) * 4];
                    const float side = pixel[2] / 127.5f - 256 / 255.f, up = pixel[1] / 127.5f - 256 / 255.f, rough = pixel[0] / 255.f;
                    sum[0] += side / 4;
                    sum[1] += up / 4;
                    sum[2] += std::sqrt(std::max(0.f, 1 - side * side - up * up)) / 4;
                    spread += rough * rough * rough * rough / 4;
                }
                const float length = std::clamp(std::sqrt(sum[0] * sum[0] + sum[1] * sum[1] + sum[2] * sum[2]), 0.01f, 1.f);
                spread += (1 - length * length) / (3 * length - length * length * length);
                uint8_t* pixel = &to[((size_t)y * half_width + x) * 4];
                pixel[2] = (uint8_t)std::clamp((sum[0] / length + 256 / 255.f) * 127.5f + 0.5f, 0.f, 255.f);
                pixel[1] = (uint8_t)std::clamp((sum[1] / length + 256 / 255.f) * 127.5f + 0.5f, 0.f, 255.f);
                pixel[0] = (uint8_t)(std::pow(std::min(spread, 1.f), 0.25f) * 255 + 0.5f);
            }
        }
        width = half_width;
        height = half_height;
    }
}

constexpr const char* material_kinds[] = {"normal", "roughness", "metallic"};

// The three other pictures of a material, packed into one.
std::vector<uint8_t> read_material(const std::filesystem::path (&paths)[3], uint32_t width, uint32_t height)
{
    std::vector<uint8_t> packed;
    for (int kind = 0; kind < 3; ++kind)
    {
        uint32_t own_width = 0, own_height = 0;
        auto pixels = read_picture(paths[kind], own_width, own_height, kind != 0);
        if (pixels.empty() || own_width != width || own_height != height)
        {
            log_line("Texture %s is not the size of its albedo; the material is not used", paths[kind].u8string().c_str());
            return {};
        }
        if (kind == 0)
            packed = std::move(pixels);
        else
            for (size_t i = 0; i < pixels.size(); ++i)
                packed[4 * i + (kind == 1 ? 0 : 3)] = pixels[i];
    }
    return packed;
}

// Direct3D's compressed formats: blocks of 4x4 pixels with two colours and what lies between them.
std::vector<uint8_t> unpack(uint32_t format, uint32_t width, uint32_t height, const std::vector<uint8_t>& data)
{
    const char kind = (char)(format >> 24);
    const size_t block_size = kind == '1' ? 8 : 16;
    const uint32_t across = std::max(1u, (width + 3) / 4);
    std::vector<uint8_t> pixels((size_t)width * height * 4);
    for (uint32_t y = 0; y < height; ++y)
    {
        for (uint32_t x = 0; x < width; ++x)
        {
            const uint8_t* block = data.data() + ((size_t)(y / 4) * across + x / 4) * block_size;
            const uint8_t* colours = block + block_size - 8;
            const uint32_t at = y % 4 * 4 + x % 4;
            const uint32_t ends[2] = {(uint32_t)colours[0] | (uint32_t)colours[1] << 8, (uint32_t)colours[2] | (uint32_t)colours[3] << 8};
            const uint32_t choice = colours[4 + y % 4] >> (x % 4 * 2) & 3;
            const bool four = kind != '1' || ends[0] > ends[1];
            uint8_t* pixel = pixels.data() + ((size_t)y * width + x) * 4;
            for (int i = 0; i < 3; ++i)
            {
                const uint32_t shift = i == 0 ? 0 : i == 1 ? 5 : 11, most = i == 1 ? 63 : 31;
                const uint32_t a = (ends[0] >> shift & most) * 255 / most, b = (ends[1] >> shift & most) * 255 / most;
                pixel[i] = (uint8_t)(choice == 0 ? a : choice == 1 ? b : four ? (choice == 2 ? (2 * a + b) / 3 : (a + 2 * b) / 3) : choice == 2 ? (a + b) / 2 : 0);
            }
            pixel[3] = !four && choice == 3 ? 0 : 255;
            if (kind == '2' || kind == '3')
                pixel[3] = (uint8_t)((block[at / 2] >> (at % 2 * 4) & 15) * 17);
            else if (kind == '4' || kind == '5')
            {
                uint64_t bits = 0;
                std::memcpy(&bits, block + 2, 6);
                const uint32_t a = block[0], b = block[1], pick = (uint32_t)(bits >> (at * 3)) & 7;
                pixel[3] = (uint8_t)(pick == 0 ? a : pick == 1 ? b : a > b ? ((8 - pick) * a + (pick - 1) * b) / 7 : pick == 6 ? 0 : pick == 7 ? 255 : ((6 - pick) * a + (pick - 1) * b) / 5);
            }
        }
    }
    return pixels;
}

// The top level of a block-compressed texture must stay four-pixel aligned.
unsigned skip_levels(uint32_t width, uint32_t height, uint32_t maximum, bool compressed)
{
    unsigned count = 0;
    while (std::max(width, height) > maximum && std::max(width, height) > 1)
    {
        if (compressed && (((width | height) & 7) || std::min(width, height) < 8))
            break;
        width = std::max(1u, width / 2);
        height = std::max(1u, height / 2);
        ++count;
    }
    return count;
}

// Reuse the GPU blocks across levels and runs. The key includes all five paths, including
// absent maps, so adding, replacing or removing a companion invalidates the whole set.
struct Block_cache
{
    std::filesystem::path path;
    std::string key = "HM2BC1\n";

    Block_cache(const std::filesystem::path& colour, const std::filesystem::path (&others)[3], const std::filesystem::path& height)
    {
        std::error_code error;
        for (const auto* p : {&colour, &others[0], &others[1], &others[2], &height})
        {
            if (!p->empty())
            {
                const auto size = std::filesystem::file_size(*p, error);
                if (error)
                    return;
                const auto time = std::filesystem::last_write_time(*p, error);
                if (error)
                    return;
                key += p->u8string() + "\t" + std::to_string(size) + "\t" + std::to_string(time.time_since_epoch().count());
            }
            key += '\n';
        }
        path = game->cache / "compressed";
        // The materials of the model packs have names of their own.
        if (const auto folder = colour.parent_path(); folder == game->package / "weapons" || folder == game->package / "props")
        {
            path /= folder.filename();
            key += "relief\n";
        }
        path /= colour.filename();
        path.replace_extension(".bc");
    }

    bool load(Texture_file& file, uint32_t maximum) const
    {
        if (path.empty())
            return false;
        std::ifstream input(path, std::ios::binary);
        std::string header(key.size(), ' ');
        uint32_t info[3];
        if (!input.read(header.data(), header.size()) || header != key || !input.read(reinterpret_cast<char*>(info), sizeof(info)))
            return false;
        const uint32_t w = info[0], h = info[1], count = info[2];
        if (!w || !h || w > largest_side || h > largest_side || (w | h) % 4 || (count != 1 && count != 3 && count != 4))
            return false;
        // Keep one full-quality disk entry across hardware and quality changes.
        // Seek past unused high mips in every channel, keeping BC alignment.
        const unsigned skip = count > 1 ? skip_levels(w, h, maximum, true) : 0;
        Texture_file result;
        std::vector<std::vector<uint8_t>>* chains[] = {&result.levels, &result.material, &result.properties, &result.parallax};
        for (uint32_t i = 0; i < count; ++i)
        {
            for (uint32_t mip = 0; mip < skip; ++mip)
                input.seekg(uint64_t(w >> mip) * (h >> mip) / (i == 3 ? 2 : 1), std::ios::cur);
            for (uint32_t x = w >> skip, y = h >> skip;; x = std::max(1u, x / 2), y = std::max(1u, y / 2))
            {
                auto& data = chains[i]->emplace_back(((x + 3) / 4) * ((y + 3) / 4) * (i == 3 ? 8 : 16));
                if (!input.read(reinterpret_cast<char*>(data.data()), data.size()))
                    return false;
                if (x == 1 && y == 1)
                    break;
            }
        }
        file.width = w >> skip;
        file.height = h >> skip;
        file.reduced = skip != 0;
        file.levels = std::move(result.levels);
        file.material = std::move(result.material);
        file.properties = std::move(result.properties);
        file.parallax = std::move(result.parallax);
        file.compressed = true;
        return true;
    }

    void save(const Texture_file& file) const
    {
        if (path.empty())
            return;
        std::error_code error;
        std::filesystem::create_directories(path.parent_path(), error);
        std::ofstream output(path, std::ios::binary);
        const uint32_t info[] = {file.width, file.height, file.material.empty() ? 1u : file.parallax.empty() ? 3u : 4u};
        output.write(key.data(), key.size());
        output.write(reinterpret_cast<const char*>(info), sizeof(info));
        for (const auto* chain : {&file.levels, &file.material, &file.properties, &file.parallax})
            for (const auto& data : *chain)
                output.write(reinterpret_cast<const char*>(data.data()), data.size());
        output.close();
        if (!output)
            log_line("Could not cache compressed texture %s", path.filename().u8string().c_str());
    }
};


uint32_t texture_created(Cpu& c)
{
    const uint32_t entry = arg(c, 0), record = arg(c, 1);
    const uint32_t result = call_guest(create_texture, {entry, record}, true);
    c.r[1] = entry;
    const uint32_t name = call_guest(c.rd32(c.rd32(entry) + 4), {}, true);
    d3d8_name_texture(c, c.rd32(record + record_texture), reinterpret_cast<const char*>(c.host(name)));
    return ret_stdcall(c, result, 2);
}
}

Gpu_texture* texture_artwork(std::string name, bool mipmaps)
{
    std::replace(name.begin(), name.end(), '-', '_');
    const HRSRC resource = FindResourceA(nullptr, name.c_str(), MAKEINTRESOURCEA(10));
    const HGLOBAL data = resource ? LoadResource(nullptr, resource) : nullptr;
    if (!data)
        fatal("Missing artwork for %s", name.c_str());
    Texture_file file;
    auto* stream = SDL_IOFromConstMem(LockResource(data), SizeofResource(nullptr, resource));
    auto pixels = picture_pixels(SDL_LoadPNG_IO(stream, true), file.width, file.height, false);
    if (pixels.empty())
        fatal("Cannot decode artwork for %s: %s", name.c_str(), SDL_GetError());
    if (mipmaps)
        file.levels = with_levels(std::move(pixels), file.width, file.height);
    else
        file.levels.push_back(std::move(pixels));
    return upload_override(file);
}

std::shared_ptr<Texture_file> texture_ui(std::vector<uint8_t> pixels, uint32_t side)
{
    auto file = std::make_shared<Texture_file>();
    file->width = file->height = side;
    file->levels = with_levels(std::move(pixels), side, side);
    file->finish();
    return file;
}

unsigned texture_queue_limit()
{
    return texture_workers() * 2;
}

void textures_start()
{
    const std::filesystem::path folder = game->package / "textures";
    std::error_code error;
    std::filesystem::create_directories(folder, error);
    const auto path = folder / "tessellation.txt";
    if (!std::filesystem::exists(path, error))
    {
        std::ofstream list(path);
        list << "# Texture name without extension, optionally followed by minimum vertical span in cm.\n"
                "# The span keeps flat ground using the same texture out of the cliff pass.\n"
                "H2_C1M_Stone_02a 1000\nH2_C1-1_Ground_01a 1000\nH2_C1-1_Ground_01b 1000\n";
    }
    std::ifstream list(path);
    for (std::string line; std::getline(list, line);)
    {
        std::istringstream entry(line);
        std::string name;
        if (entry >> name && name[0] != '#')
        {
            float height = 0;
            entry >> height;
            tessellation[lower(name)] = height;
        }
    }
    // Index names once so Ctrl+G can enable replacements in the current scene.
    for (auto at = std::filesystem::recursive_directory_iterator(folder, std::filesystem::directory_options::skip_permission_denied, error); !error && at != std::filesystem::recursive_directory_iterator(); at.increment(error))
    {
        if (lower(at->path().extension().u8string()) != ".png")
            continue;
        const std::string name = lower(at->path().stem().u8string());
        if (!files.emplace(name, at->path()).second)
            log_line("Texture %s is there twice; %s is not used", name.c_str(), at->path().u8string().c_str());
    }
    log_line("Textures of the player: %zu", files.size());
}

void textures_watch(Cpu& c)
{
    if (c.rd32(create_texture_slot) != create_texture)
        fatal("Textures: create is not where this build expects it");
    c.wr32(create_texture_slot, thunk_create("Textures: create", texture_created));
}

void Texture_file::limit_side(uint32_t maximum)
{
    const unsigned skip = skip_levels(width, height, maximum, compressed);
    if (!skip)
        return;
    width = std::max(1u, width >> skip);
    height = std::max(1u, height >> skip);
    for (auto* chain : {&levels, &material, &properties, &parallax})
        if (!chain->empty())
            chain->erase(chain->begin(), chain->begin() + skip);
    reduced = true;
}

static std::shared_ptr<Texture_file> load_override(const std::string& name, const std::filesystem::path& path, const std::filesystem::path (&others)[3], int there, const std::filesystem::path& parallax, uint32_t original_side, uint32_t maximum, bool relief = false)
{
    auto file = std::make_shared<Texture_file>();
    run_later([file, path, others, there, parallax, original_side, maximum, relief]
    {
        std::optional<Block_cache> cache;
        if (gpu_compression_available())
        {
            cache.emplace(path, others, parallax);
            if (cache->load(*file, maximum))
            {
                file->source_unchanged = [path, others, parallax, key = cache->key]
                {
                    Block_cache current(path, others, parallax);
                    return !current.path.empty() && current.key == key;
                };
                log_line("Texture %s: cached GPU blocks", path.filename().u8string().c_str());
                file->finish();
                return;
            }
        }
        std::vector<uint8_t> picture = read_picture(path, file->width, file->height);
        if (!picture.empty())
        {
            file->levels = with_levels(std::move(picture), file->width, file->height);
            if (there == 3)
            {
                std::vector<uint8_t> packed = read_material(others, file->width, file->height);
                if (!packed.empty())
                {
                    file->material = with_levels(std::move(packed), file->width, file->height);
                    if (relief)
                        keep_relief(file->material, file->width, file->height);
                }
                if (!file->material.empty() && !parallax.empty())
                {
                    uint32_t width = 0, height = 0;
                    auto pixels = read_picture(parallax, width, height, true);
                    if (width == file->width && height == file->height && !pixels.empty())
                    {
                        file->parallax = with_levels(std::move(pixels), width, height, 1);
                        log_line("Parallax loaded: %s", parallax.filename().u8string().c_str());
                    }
                    else
                        log_line("Ignoring unreadable or mismatched height map %s", parallax.u8string().c_str());
                }
            }
        }
        if (!file->levels.empty())
        {
            // GPU compression owns temporary upload, download and compute
            // buffers. Bound them independently of the CPU worker count.
            if (cache)
            {
                static std::counting_semaphore<2> slots(2);
                slots.acquire();
                file->compressed = gpu_compress(*file);
                slots.release();
            }
            if (file->compressed && (there != 3 || !file->material.empty()) && (parallax.empty() || !file->parallax.empty()))
                cache->save(*file);
            log_line("Texture %s: %s", path.filename().u8string().c_str(),
                     file->compressed ? "GPU compressed" : "using uncompressed fallback");
        }
        // A full 4K set for every prop exceeds 16 GiB in Sicily. Keep the largest mip on
        // environment sheets and characters, and up to 16x native resolution on small materials.
        const uint32_t limit = std::max(1024u, 16 * original_side);
        if (!file->compressed && !file->material.empty())
            file->limit_side(limit);
        file->finish();
    }, relief);
    log_line("Texture %s: the player's%s", name.c_str(), there == 3 ? ", a material" : there ? "; its material is not complete, so only the colour is used" : "");
    return file;
}

std::shared_ptr<Texture_file> model_material(const std::filesystem::path& base)
{
    const auto file = [&](const char* tail) { return std::filesystem::path(base) += tail; };
    const std::filesystem::path others[] = {file("_normal.png"), file("_roughness.png"), file("_metallic.png")};
    return load_override(base.filename().u8string(), file(".png"), others, 3, {}, 256, UINT32_MAX, true);
}

std::shared_ptr<Texture_file> texture_replacement(const std::string& name, uint32_t original_side, uint32_t maximum)
{
    const auto found = files.find(lower(file_name(name)));
    if (found == files.end())
        return nullptr;
    std::filesystem::path others[3];
    int there = 0;
    for (int kind = 0; kind < 3; ++kind)
    {
        const auto other = files.find(found->first + "_" + material_kinds[kind]);
        if (other == files.end())
            continue;
        others[kind] = other->second;
        ++there;
    }
    // Keep colour-only replacements such as UI pages at full resolution.
    if (there == 3 && !maximum)
        return nullptr;
    const auto depth = files.find(found->first + "_parallax");
    const std::filesystem::path parallax = depth == files.end() ? std::filesystem::path{} : depth->second;
    return load_override(name, found->second, others, there, parallax, original_side, maximum);
}

float texture_tessellation(const std::string& name)
{
    auto at = tessellation.find(lower(name));
    return at == tessellation.end() ? -1.f : at->second;
}

bool texture_grass_candidate(const std::string& name)
{
    const auto key = lower(name);
    for (const char* word : {"ground", "grass", "terrain", "meadow", "lawn", "field"})
        if (key.find(word) != std::string::npos)
            return true;
    return false;
}

// Classify the original once, independently of replacement resolution, load timing
// and lighting. Sicily's dry grass is yellow-green, with very little blue.
bool texture_is_grass(uint32_t format, uint32_t width, uint32_t height, const std::vector<uint8_t>& data)
{
    std::vector<uint8_t> decoded;
    if ((format & 0xffffff) == ('D' | 'X' << 8 | 'T' << 16))
        decoded = unpack(format, width, height, data);
    const auto& pixels = decoded.empty() ? data : decoded;
    if (width < 32 || height < 32 || pixels.size() != width * height * 4)
        return false;
    size_t green = 0;
    for (size_t i = 0; i < pixels.size(); i += 4)
    {
        const int blue = pixels[i], g = pixels[i+1], red = pixels[i+2];
        if (pixels[i+3] < 192)
            return false;
        if (g * 100 > red * 86 && g * 100 > blue * 145 && g > 24)
            ++green;
    }
    return green * 2 > width * height;
}

bool texture_is_shadow(const std::string& name)
{
    // "Shadoea" is one of them.
    return lower(name).find("shado") != std::string::npos;
}

void texture_save(const std::string& name, uint32_t format, uint32_t width, uint32_t height, std::vector<uint8_t> data)
{
    static std::set<std::string> saved;
    const std::string file = file_name(name);
    const std::filesystem::path folder = game->cache / "textures", path = folder / std::filesystem::u8path(file + ".png");
    if (!saved.insert(lower(file)).second || std::filesystem::exists(path))
        return;
    std::error_code error;
    std::filesystem::create_directories(folder, error);
    run_later([=, data = std::move(data)]
    {
        std::vector<uint8_t> pixels = (format & 0xffffff) == ('D' | 'X' << 8 | 'T' << 16) ? unpack(format, width, height, data) : data;
        SDL_Surface* surface = SDL_CreateSurfaceFrom((int)width, (int)height, SDL_PIXELFORMAT_ARGB8888, pixels.data(), (int)width * 4);
        if (!surface || !SDL_SavePNG(surface, path.u8string().c_str()))
            log_line("Texture %s could not be saved: %s", path.u8string().c_str(), SDL_GetError());
        SDL_DestroySurface(surface);
    });
}

Gpu_texture* upload_override(Texture_file& file, bool model)
{
    auto upload = [&](Gpu_format format, std::vector<std::vector<uint8_t>>& levels) -> Gpu_texture*
    {
        if (levels.empty())
            return nullptr;
        auto* result = gpu_texture_create(format, file.width, file.height, (uint32_t)levels.size(), false);
        for (uint32_t i = 0; i < levels.size(); ++i)
            gpu_texture_upload(result, i, std::max(1u, file.width >> i), std::max(1u, file.height >> i), std::move(levels[i]), model);
        return result;
    };
    auto* replacement = upload(file.compressed ? Gpu_format::bc7 : Gpu_format::bgra8, file.levels);
    if (!file.material.empty())
    {
        auto* material = upload(file.compressed ? Gpu_format::bc5 : Gpu_format::bgra8, file.material);
        auto* parallax = upload(file.compressed ? Gpu_format::bc4 : Gpu_format::r8, file.parallax);
        auto* properties = upload(Gpu_format::bc5, file.properties);
        gpu_texture_material(replacement, material, parallax, properties);
    }
    return replacement;
}
