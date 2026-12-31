#pragma once
// The few GDI+ calls that draw the equipment wheel and the interaction prompts, on FreeType. Pictures are straight-alpha
// BGRA, a transform only scales, and every font is the Barlow face inside the program.
#include <windows.h>
#include <memory>

using ULONG_PTR = uintptr_t;

namespace Gdiplus
{
enum Status { Ok, GenericError };
enum { PixelFormat32bppARGB = 1 };
enum InterpolationMode { InterpolationModeHighQualityBicubic };
enum PixelOffsetMode { PixelOffsetModeHighQuality };
enum SmoothingMode { SmoothingModeAntiAlias };
enum TextRenderingHint { TextRenderingHintAntiAlias, TextRenderingHintAntiAliasGridFit };
enum FlushIntention { FlushIntentionSync };
enum Unit { UnitPixel };
enum FontStyle { FontStyleRegular, FontStyleBold };
enum StringAlignment { StringAlignmentNear, StringAlignmentCenter };
enum { StringFormatFlagsMeasureTrailingSpaces = 0x800 };

struct GdiplusStartupInput
{
};
inline Status GdiplusStartup(ULONG_PTR* token, const GdiplusStartupInput*, void*)
{
    *token = 1;
    return Ok;
}
inline void GdiplusShutdown(ULONG_PTR) {}

struct PointF
{
    float X = 0, Y = 0;
    PointF() = default;
    PointF(float x, float y) : X(x), Y(y) {}
};
struct RectF
{
    float X = 0, Y = 0, Width = 0, Height = 0;
};
struct Rect
{
    int X, Y, Width, Height;
    Rect(int x, int y, int width, int height) : X(x), Y(y), Width(width), Height(height) {}
};
struct Color
{
    uint8_t a, r, g, b;
    Color(int alpha, int red, int green, int blue) : a(uint8_t(alpha)), r(uint8_t(red)), g(uint8_t(green)), b(uint8_t(blue)) {}
};
struct SolidBrush
{
    Color color;
    explicit SolidBrush(Color c) : color(c) {}
};
struct FontFamily
{
    explicit FontFamily(const wchar_t*) {}
    bool IsAvailable() const { return true; }
    static const FontFamily* GenericSansSerif()
    {
        static const FontFamily family(L"");
        return &family;
    }
};
struct Font
{
    float size;
    bool bold;
    Font(const FontFamily*, float pixels, int style, Unit) : size(pixels), bold(style == FontStyleBold) {}
};
struct StringFormat
{
    StringAlignment horizontal = StringAlignmentNear, vertical = StringAlignmentNear;
    bool tight = false; // without the sixth of an em that GDI+ otherwise leaves on both sides
    StringFormat() = default;
    explicit StringFormat(const StringFormat* other) : StringFormat(*other) {}
    static const StringFormat* GenericTypographic()
    {
        static const StringFormat format = []
        {
            StringFormat result;
            result.tight = true;
            return result;
        }();
        return &format;
    }
    void SetAlignment(StringAlignment value) { horizontal = value; }
    void SetLineAlignment(StringAlignment value) { vertical = value; }
    int GetFormatFlags() const { return 0; }
    void SetFormatFlags(int) {}
};
struct Bitmap
{
    int width, height, pitch;
    std::unique_ptr<uint8_t[]> own;
    uint8_t* pixels;
    Bitmap(int w, int h) : width(w), height(h), pitch(w * 4), own(new uint8_t[size_t(w) * h * 4]()), pixels(own.get()) {}
    Bitmap(int w, int h, int bytes_per_row, int, uint8_t* data) : width(w), height(h), pitch(bytes_per_row), pixels(data) {}
    UINT GetWidth() const { return UINT(width); }
    UINT GetHeight() const { return UINT(height); }
};
struct Graphics
{
    Bitmap& target;
    float scale_x = 1, scale_y = 1;
    explicit Graphics(Bitmap* bitmap) : target(*bitmap) {}
    void SetInterpolationMode(InterpolationMode) {}
    void SetPixelOffsetMode(PixelOffsetMode) {}
    void SetSmoothingMode(SmoothingMode) {}
    void SetTextRenderingHint(TextRenderingHint) {}
    void Flush(FlushIntention) {}
    void ScaleTransform(float x, float y)
    {
        scale_x *= x;
        scale_y *= y;
    }
    Status DrawImage(Bitmap* image, const Rect& to, int x, int y, int width, int height, Unit);
    Status FillRectangle(const SolidBrush* brush, float x, float y, float width, float height);
    Status FillRectangle(const SolidBrush* brush, int x, int y, int width, int height) { return FillRectangle(brush, float(x), float(y), float(width), float(height)); }
    Status MeasureString(const wchar_t* text, int count, const Font* font, PointF origin, const StringFormat* format, RectF* box);
    Status MeasureString(const wchar_t* text, int count, const Font* font, PointF origin, RectF* box) { return MeasureString(text, count, font, origin, nullptr, box); }
    Status DrawString(const wchar_t* text, int count, const Font* font, PointF origin, const StringFormat* format, const SolidBrush* brush);
};
}
