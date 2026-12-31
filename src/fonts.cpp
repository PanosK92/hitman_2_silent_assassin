#include "fonts.h"
#include "files.h"
#include "game.h"
#include <algorithm>
#include <cstring>
#include <map>
#include <miniz.h>
#include <windows.h>
#ifndef _WIN32
#include <ft2build.h>
#include FT_FREETYPE_H
#endif

namespace
{
using Bytes = std::vector<uint8_t>;

struct Glyph
{
    uint32_t code, texture;
    uint8_t left, top, right, bottom, width, height;
    uint8_t metrics[6];
};
static_assert(sizeof(Glyph) == 20);

struct Page
{
    uint32_t size;
    std::vector<Glyph> glyphs;
};

std::filesystem::path archive;
std::vector<Page> pages;

uint32_t word(const uint8_t* at)
{
    uint32_t result;
    std::memcpy(&result, at, sizeof(result));
    return result;
}

Bytes member(const std::filesystem::path& path, const char* extension)
{
    Bytes data;
    FILE* file = _wfopen(path.c_str(), L"rb");
    if (!file)
        return data;
    mz_zip_archive zip = {};
    if (mz_zip_reader_init_cfile(&zip, file, 0, 0))
    {
        for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&zip); ++i)
        {
            mz_zip_archive_file_stat entry;
            if (!mz_zip_reader_file_stat(&zip, i, &entry) || _stricmp(std::filesystem::path(entry.m_filename).extension().string().c_str(), extension))
                continue;
            if (entry.m_uncomp_size > 64 * 1024 * 1024)
                break;
            data.resize((size_t)entry.m_uncomp_size);
            if (!mz_zip_reader_extract_to_mem(&zip, i, data.data(), data.size(), 0))
                data.clear();
            break;
        }
        mz_zip_reader_end(&zip);
    }
    std::fclose(file);
    return data;
}

// ZGF has its own raw DEFLATE stream inside the scene ZIP. Register the installed game's
// Copperplate Gothic Bold privately for this process. It never needs to be installed in Windows.
struct Face
{
#ifdef _WIN32
    HANDLE resource = nullptr;
#else
    FT_Library library = nullptr;
    FT_Face resource = nullptr;
    Bytes data; // FreeType reads it for as long as the face lives.
#endif
    Face()
    {
        const auto packed = member(host_path(game->options.install, "Scenes/MainMenu.ZIP"), ".ZGF");
        if (packed.size() < 10 || word(packed.data()) < 52 || word(packed.data()) > 4 * 1024 * 1024)
            return;
#ifdef _WIN32
        Bytes data(word(packed.data()));
#else
        data.resize(word(packed.data()));
#endif
        if (tinfl_decompress_mem_to_mem(data.data(), data.size(), packed.data() + 9, packed.size() - 9, 0) != data.size() ||
            std::memcmp(data.data(), "TFGZ", 4) || word(data.data() + 40) != 0x100)
            return;
#ifdef _WIN32
        DWORD count = 0;
        resource = AddFontMemResourceEx(data.data() + 40, (DWORD)data.size() - 40, nullptr, &count);
#else
        if (FT_Init_FreeType(&library) || FT_New_Memory_Face(library, data.data() + 40, (FT_Long)data.size() - 40, 0, &resource))
            resource = nullptr;
#endif
    }
#ifdef _WIN32
    ~Face()
    {
        if (resource)
            RemoveFontMemResourceEx(resource);
    }
#endif
};

// Each PRM font table starts with the version, depth, nominal size, scale, glyph count,
// line height, kerning count and page count. Texture numbers increase in atlas order.
// Offsets vary between scenes, even for faces of the same size.
void read_layout()
{
    const auto prm = member(archive, ".PRM");
    std::map<uint32_t, Page> ordered;
    constexpr uint8_t prefix[] = {1, 0, 0, 0, 8, 0, 0, 0};
    for (size_t offset = 0; offset + 32 <= prm.size(); ++offset)
    {
        const auto* table = prm.data() + offset;
        if (*table != 1 || std::memcmp(table, prefix, sizeof(prefix)) || word(table + 12) != 0x3f800000)
            continue;
        const uint32_t size = word(table + 8), count = word(table + 16), sheets = word(table + 28);
        if (size < 4 || size > 128 || count < 32 || count > 4096 || !sheets || sheets > 64 ||
            offset + 32 + sizeof(Glyph) * count > prm.size() || word(table + 32) != 32)
            continue;
        for (uint32_t i = 0; i < count; ++i)
        {
            Glyph glyph;
            std::memcpy(&glyph, table + 32 + i * sizeof(Glyph), sizeof(glyph));
            if (!glyph.width || !glyph.height || glyph.left < 128 || glyph.top < 128 ||
                glyph.left + glyph.width > 256 || glyph.top + glyph.height > 256)
                continue;
            auto& page = ordered[glyph.texture];
            page.size = size;
            page.glyphs.push_back(glyph);
        }
        offset += 31 + count * sizeof(Glyph);
    }
    for (auto& entry : ordered)
        pages.push_back(std::move(entry.second));
}

constexpr uint32_t scale = font_side / 128;

// One glyph's coverage, cropped to its ink. Zero is empty and Drawing::solid is full.
#ifdef _WIN32
struct Drawing
{
    static constexpr uint32_t solid = 64;
    HDC dc = CreateCompatibleDC(nullptr);
    HFONT font = nullptr;
    HGDIOBJ previous = nullptr;
    Bytes bitmap;
    uint32_t w = 0, h = 0, stride = 0;

    Drawing(const Face&, uint32_t size)
    {
        font = CreateFontW(-(int)size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                           OUT_TT_ONLY_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Copperplate Gothic Bold");
        previous = dc && font ? SelectObject(dc, font) : nullptr;
    }
    ~Drawing()
    {
        if (previous)
            SelectObject(dc, previous);
        if (font)
            DeleteObject(font);
        if (dc)
            DeleteDC(dc);
    }
    bool ready() const
    {
        return previous != nullptr;
    }
    bool draw(uint32_t code);
};

bool Drawing::draw(uint32_t code)
{
    const wchar_t character = (wchar_t)code;
    WORD index = 0;
    if (GetGlyphIndicesW(dc, &character, 1, &index, GGI_MARK_NONEXISTING_GLYPHS) != 1 || index == 0xffff)
        return false;
    MAT2 identity = {};
    identity.eM11.value = identity.eM22.value = 1;
    GLYPHMETRICS metrics = {};
    const UINT format = GGO_GLYPH_INDEX | GGO_GRAY8_BITMAP | GGO_UNHINTED;
    const DWORD bytes = GetGlyphOutlineW(dc, index, format, &metrics, 0, nullptr, &identity);
    if (!bytes || bytes == GDI_ERROR || bytes > 2 * 1024 * 1024)
        return false;
    bitmap.assign(bytes, 0);
    if (GetGlyphOutlineW(dc, index, format, &metrics, bytes, bitmap.data(), &identity) == GDI_ERROR)
        return false;
    w = metrics.gmBlackBoxX;
    h = metrics.gmBlackBoxY;
    stride = (w + 3) & ~3u;
    return w && h && (uint64_t)stride * h <= bytes;
}
#else
struct Drawing
{
    static constexpr uint32_t solid = 255;
    FT_Face face;
    const uint8_t* bitmap = nullptr;
    uint32_t w = 0, h = 0, stride = 0;

    Drawing(const Face& source, uint32_t size) : face(FT_Set_Pixel_Sizes(source.resource, 0, size) ? nullptr : source.resource)
    {
    }
    bool ready() const
    {
        return face != nullptr;
    }
    bool draw(uint32_t code)
    {
        const FT_UInt index = FT_Get_Char_Index(face, code);
        if (!index || FT_Load_Glyph(face, index, FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP | FT_LOAD_RENDER))
            return false;
        const FT_Bitmap& drawn = face->glyph->bitmap;
        bitmap = drawn.buffer;
        w = drawn.width;
        h = drawn.rows;
        stride = (uint32_t)drawn.pitch;
        return w && h;
    }
};
#endif

// Rasterize each glyph from its outline. Leave a small transparent gutter inside its
// rectangle so filtering at the original UV edge never pulls ink from a neighbour.
bool rasterize(Drawing& drawing, const Glyph& glyph, Bytes& page)
{
    if (glyph.code > 0xffff || !drawing.draw(glyph.code))
        return false;
    const uint32_t w = drawing.w, h = drawing.h;
    const uint32_t left = (glyph.left - 128) * scale, top = (glyph.top - 128) * scale;
    const uint32_t width = glyph.width * scale, height = glyph.height * scale;
    const uint32_t margin = scale / 2 - 1;
    for (uint32_t y = margin; y < height - margin; ++y)
    {
        const uint32_t row = (y - margin) * h / (height - 2 * margin);
        for (uint32_t x = margin; x < width - margin; ++x)
        {
            const uint32_t column = (x - margin) * w / (width - 2 * margin);
            page[((top + y) * font_side + left + x) * 4 + 3] = (uint8_t)((drawing.bitmap[row * drawing.stride + column] * 255 + Drawing::solid / 2) / Drawing::solid);
        }
    }
    return true;
}
}

void font_archive(const std::filesystem::path& scene)
{
    if (game->options.hd_fonts && !_wcsicmp(scene.extension().c_str(), L".zip") && scene != archive)
    {
        archive = scene;
        pages.clear();
    }
}

std::vector<uint8_t> font_page(const std::string& name, const std::vector<uint8_t>& original)
{
    uint32_t size = 0, number = 0;
    if (original.size() != 128 * 128 * 4 || std::sscanf(name.c_str(), "Fonts\\COPRGTB.TTF-%u#%u", &size, &number) != 2)
        return {};
    static const Face face;
    if (!face.resource)
    {
        log_line("HD fonts: could not register the game's Copperplate face");
        return {};
    }
    if (pages.empty())
        read_layout();
    if (number >= pages.size() || pages[number].size != size)
    {
        log_line("HD fonts: no matching layout for %s in %s", name.c_str(), archive.filename().u8string().c_str());
        return {};
    }
    Drawing drawing(face, scale * size);
    Bytes pixels;
    if (drawing.ready())
    {
        pixels.assign(font_side * font_side * 4, 255);
        for (size_t i = 3; i < pixels.size(); i += 4)
            pixels[i] = 0;
        uint32_t drawn = 0;
        for (const auto& glyph : pages[number].glyphs)
        {
            if (rasterize(drawing, glyph, pixels))
            {
                ++drawn;
                continue;
            }
            // Game symbols without a Unicode outline retain their original coverage.
            for (uint32_t y = 0; y < glyph.height * scale; ++y)
                for (uint32_t x = 0; x < glyph.width * scale; ++x)
                {
                    const uint32_t u = (glyph.left - 128) * scale + x, v = (glyph.top - 128) * scale + y;
                    pixels[(v * font_side + u) * 4 + 3] = original[(v / scale * 128 + u / scale) * 4 + 3];
                }
        }
        log_line("HD fonts: %s, %u outlines at %ux%u", name.c_str(), drawn, font_side, font_side);
        if (!drawn)
            pixels.clear();
    }
    return pixels;
}
