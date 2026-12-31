#include <gdiplus.h>
#include <algorithm>
#include <cmath>
#include <cwchar>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_OUTLINE_H
#include <mutex>
#include <vector>

namespace Gdiplus
{
namespace
{
// Adds a straight-alpha colour over a straight-alpha pixel.
void blend(uint8_t* pixel, Color color, float coverage)
{
    const float source = color.a / 255.f * coverage, below = pixel[3] / 255.f, alpha = source + below * (1 - source);
    if (alpha <= 0)
        return;
    const uint8_t channels[] = {color.b, color.g, color.r};
    for (int i = 0; i < 3; ++i)
        pixel[i] = uint8_t(std::lround((channels[i] * source + pixel[i] * below * (1 - source)) / alpha));
    pixel[3] = uint8_t(std::lround(alpha * 255));
}

struct Faces
{
    FT_Library library = nullptr;
    FT_Face regular = nullptr, bold = nullptr;
    Faces()
    {
        if (FT_Init_FreeType(&library))
            return;
        auto open = [&](int id, FT_Face& face)
        {
            const HRSRC file = FindResourceW(nullptr, MAKEINTRESOURCEW(id), nullptr);
            if (!file || FT_New_Memory_Face(library, static_cast<const FT_Byte*>(LockResource(LoadResource(nullptr, file))), FT_Long(SizeofResource(nullptr, file)), 0, &face))
                face = nullptr;
        };
        open(301, regular);
        open(302, bold);
    }
};

std::mutex lock;

FT_Face face_of(const Font& font, float scale_x, float scale_y)
{
    static const Faces faces;
    const FT_Face face = font.bold ? faces.bold : faces.regular;
    if (!face || FT_Set_Char_Size(face, FT_F26Dot6(std::lround(font.size * scale_x * 64)), FT_F26Dot6(std::lround(font.size * scale_y * 64)), 72, 72))
        return nullptr;
    return face;
}

constexpr int load_flags = FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP;

float text_width(FT_Face face, const wchar_t* text, int count)
{
    float width = 0;
    for (int i = 0; i < count; ++i)
    {
        if (!FT_Load_Char(face, FT_ULong(text[i]), load_flags))
            width += float(face->glyph->linearHoriAdvance) / 65536;
    }
    return width;
}

// The weights with which one row or column of a resized picture gathers its source: a cubic filter as wide as the change in size.
struct Weights
{
    int first = 0;
    std::vector<float> values;
};

std::vector<Weights> weights_for(float to, float to_size, float from, float from_size, int target, int limit)
{
    auto cubic = [](float x)
    {
        x = std::abs(x);
        return x < 1 ? (1.5f * x - 2.5f) * x * x + 1 : x < 2 ? ((-0.5f * x + 2.5f) * x - 4) * x + 2 : 0;
    };
    const float ratio = from_size / to_size, width = std::max(1.f, ratio);
    std::vector<Weights> result(static_cast<size_t>(target));
    for (int i = 0; i < target; ++i)
    {
        if (i + 0.5f < to || i + 0.5f > to + to_size)
            continue;
        const float centre = from + (i + 0.5f - to) * ratio;
        Weights& out = result[size_t(i)];
        out.first = std::max(int(std::floor(centre - 2 * width)), 0);
        const int last = std::min(int(std::ceil(centre + 2 * width)), limit - 1);
        float total = 0;
        for (int k = out.first; k <= last; ++k)
        {
            out.values.push_back(cubic((k + 0.5f - centre) / width));
            total += out.values.back();
        }
        for (float& value : out.values)
            value /= total;
    }
    return result;
}
}

Status Graphics::DrawImage(Bitmap* image, const Rect& to, int x, int y, int width, int height, Unit)
{
    const auto columns = weights_for(to.X * scale_x, to.Width * scale_x, float(x), float(width), target.width, image->width);
    const auto rows = weights_for(to.Y * scale_y, to.Height * scale_y, float(y), float(height), target.height, image->height);
    // Colour is weighted by its opacity, so transparent pixels leave no fringe.
    std::vector<float> narrowed(size_t(target.width) * image->height * 4);
    for (int row = 0; row < image->height; ++row)
    {
        const uint8_t* from = image->pixels + ptrdiff_t(row) * image->pitch;
        for (int column = 0; column < target.width; ++column)
        {
            float* out = &narrowed[(size_t(row) * target.width + column) * 4];
            const Weights& part = columns[size_t(column)];
            for (size_t k = 0; k < part.values.size(); ++k)
            {
                const uint8_t* pixel = from + (part.first + k) * 4;
                const float alpha = pixel[3] * part.values[k];
                for (int i = 0; i < 3; ++i)
                    out[i] += pixel[i] * alpha / 255;
                out[3] += alpha;
            }
        }
    }
    for (int row = 0; row < target.height; ++row)
    {
        const Weights& part = rows[size_t(row)];
        if (part.values.empty())
            continue;
        for (int column = 0; column < target.width; ++column)
        {
            if (columns[size_t(column)].values.empty())
                continue;
            float sum[4] = {};
            for (size_t k = 0; k < part.values.size(); ++k)
            {
                const float* from = &narrowed[((part.first + k) * target.width + column) * 4];
                for (int i = 0; i < 4; ++i)
                    sum[i] += from[i] * part.values[k];
            }
            const float alpha = std::clamp(sum[3], 0.f, 255.f);
            if (alpha < 0.5f)
                continue;
            auto channel = [&](int i) { return std::clamp(int(std::lround(sum[i] * 255 / alpha)), 0, 255); };
            blend(target.pixels + ptrdiff_t(row) * target.pitch + column * 4, Color(int(std::lround(alpha)), channel(2), channel(1), channel(0)), 1);
        }
    }
    return Ok;
}

Status Graphics::FillRectangle(const SolidBrush* brush, float x, float y, float width, float height)
{
    const float left = x * scale_x, top = y * scale_y, right = (x + width) * scale_x, bottom = (y + height) * scale_y;
    for (int row = std::max(int(top), 0); row < std::min(int(std::ceil(bottom)), target.height); ++row)
    {
        const float inside = std::min(bottom, row + 1.f) - std::max(top, float(row));
        for (int column = std::max(int(left), 0); column < std::min(int(std::ceil(right)), target.width); ++column)
            blend(target.pixels + ptrdiff_t(row) * target.pitch + column * 4, brush->color, inside * (std::min(right, column + 1.f) - std::max(left, float(column))));
    }
    return Ok;
}

Status Graphics::MeasureString(const wchar_t* text, int count, const Font* font, PointF origin, const StringFormat* format, RectF* box)
{
    std::lock_guard<std::mutex> hold(lock);
    const FT_Face face = face_of(*font, 1, 1);
    if (!face)
        return GenericError;
    const float width = text_width(face, text, count < 0 ? int(std::wcslen(text)) : count) + (format && format->tight ? 0 : font->size / 3);
    *box = {origin.X, origin.Y, width, font->size * face->height / face->units_per_EM};
    return Ok;
}

Status Graphics::DrawString(const wchar_t* text, int count, const Font* font, PointF origin, const StringFormat* format, const SolidBrush* brush)
{
    std::lock_guard<std::mutex> hold(lock);
    const FT_Face face = face_of(*font, scale_x, scale_y);
    if (!face)
        return GenericError;
    if (count < 0)
        count = int(std::wcslen(text));
    const float em = font->size * scale_y / face->units_per_EM;
    float x = origin.X * scale_x, baseline = origin.Y * scale_y + face->ascender * em;
    if (format && format->horizontal == StringAlignmentCenter)
        x -= text_width(face, text, count) / 2;
    else if (!format || !format->tight)
        x += font->size * scale_x / 6;
    if (format && format->vertical == StringAlignmentCenter)
        baseline -= (face->ascender - face->descender) * em / 2;
    for (int i = 0; i < count; ++i)
    {
        if (FT_Load_Char(face, FT_ULong(text[i]), load_flags))
            continue;
        const FT_GlyphSlot glyph = face->glyph;
        const float advance = float(glyph->linearHoriAdvance) / 65536;
        const int whole_x = int(std::floor(x)), whole_y = int(std::floor(baseline));
        // Place the outline at its fraction of a pixel, so spacing stays even.
        FT_Outline_Translate(&glyph->outline, FT_Pos(std::lround((x - whole_x) * 64)), FT_Pos(-std::lround((baseline - whole_y) * 64)));
        if (!FT_Render_Glyph(glyph, FT_RENDER_MODE_NORMAL))
        {
            const FT_Bitmap& bitmap = glyph->bitmap;
            for (int row = 0; row < int(bitmap.rows); ++row)
            {
                const int out_y = whole_y - glyph->bitmap_top + row;
                if (out_y < 0 || out_y >= target.height)
                    continue;
                for (int column = 0; column < int(bitmap.width); ++column)
                {
                    const int out_x = whole_x + glyph->bitmap_left + column;
                    const uint8_t coverage = bitmap.buffer[row * bitmap.pitch + column];
                    if (coverage && out_x >= 0 && out_x < target.width)
                        blend(target.pixels + ptrdiff_t(out_y) * target.pitch + out_x * 4, brush->color, coverage / 255.f);
                }
            }
        }
        x += advance;
    }
    return Ok;
}
}
