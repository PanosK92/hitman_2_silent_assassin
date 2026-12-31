#include "focus.h"
#include "wheel.h"
#include "game.h"
#include "gear.h"
#include "gpu.h"
#include "host.h"
#include <algorithm>
#include <cmath>
#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>

namespace
{
constexpr float turn = 6.283185307f;
constexpr int slots = 8;
constexpr uint32_t hud_flags = 0xd69;

struct Item
{
    uint32_t list, row;
    std::string label, name;
    bool weapon;
};

struct Wheel
{
    uint32_t hud = 0;
    std::vector<Item> items;
    int current = 0, drawn = -1;
    bool updated = false;
    int32_t last_x, last_y, last_scroll;
    float x = 0, y = 0;
    uint32_t held = 0;
    bool equip = false, cancel = false;
};
Wheel wheel;
bool block_shot = false;
std::atomic<bool> cancel_request = false;

uint32_t resolve(Cpu& c, uint32_t reference)
{
    c.r[1] = c.rd32(c.rd32(0x6a6c5c) + 0x98);
    return call_guest(0x422b00, {reference}, true);
}

// 0x538f60 populates two SelectList components. Use their final
// sorted, localized entries, including restored names and paired pistols.
void read_group(Cpu& c, bool weapon)
{
    const uint32_t ref = c.rd32(wheel.hud + (weapon ? 0xc04 : 0xbfc));
    const uint32_t object = resolve(c, ref);
    if (!object)
        return;
    c.r[1] = object;
    const uint32_t list = call_guest(c.rd32(c.rd32(object) + 0xe8), {0x691190}, true);
    if (!list)
        return;
    const uint32_t count = c.rd32(wheel.hud + (weapon ? 0xc08 : 0xc00));
    if (count > 128)
        return;
    for (uint32_t i = 0; i < count; ++i)
    {
        c.r[1] = list;
        const uint32_t row = call_guest(c.rd32(c.rd32(list) + 0xd8), {i}, true);
        if (!row)
            continue;
        const uint32_t node = resolve(c, c.rd32(row));
        std::string name;
        if (node)
        {
            c.r[1] = node;
            const uint32_t model = call_guest(c.rd32(c.rd32(node) + 0x2c4), {}, true);
            if (model && c.rd32(model + 4))
                name = guest_string(c.rd32(model + 4), 96);
        }
        if (ref == c.rd32(wheel.hud + 0xbf8) && i == c.rd32(list + 0xd6))
            wheel.current = int(wheel.items.size());
        auto label = guest_string(row + 4, 64);
        if (label.empty())
            label = name;
        CharUpperBuffA(label.data(), DWORD(label.size()));
        wheel.items.push_back({list, i, std::move(label), std::move(name), weapon});
    }
}

uint32_t buttons()
{
    return (host_virtual_key_down(VK_LEFT) || host_virtual_key_down(VK_UP) || host_virtual_key_down('A') || host_virtual_key_down('W') ? 1 : 0)
        | (host_virtual_key_down(VK_RIGHT) || host_virtual_key_down(VK_DOWN) || host_virtual_key_down('D') || host_virtual_key_down('S') ? 2 : 0)
        | (host_virtual_key_down(VK_RETURN) || host_mouse_button(0) ? 4 : 0)
        | (host_virtual_key_down(VK_ESCAPE) ? 8 : 0);
}

void select_item()
{
    int32_t x, y, scroll;
    host_mouse_motion(x, y, scroll);
    const float dx = float(x - wheel.last_x), dy = float(y - wheel.last_y);
    const int n = int(wheel.items.size());
    const uint32_t keys = buttons(), pressed = keys & ~wheel.held;
    wheel.held = keys;
    const int step = (wheel.last_scroll - scroll) / 120 + int((pressed & 2) != 0) - int((pressed & 1) != 0);
    wheel.last_x = x;
    wheel.last_y = y;
    wheel.last_scroll = scroll;
    if (step)
    {
        wheel.current = (wheel.current + step % n + n) % n;
        wheel.x = wheel.y = 0;
    }
    else
    {
        float x_axis, y_axis;
        if (host_wheel_stick(x_axis, y_axis))
        {
            wheel.x = 90 * x_axis;
            wheel.y = 90 * y_axis;
        }
        else
        {
            wheel.x += dx;
            wheel.y += dy;
        }
        const float distance = std::hypot(wheel.x, wheel.y);
        if (distance >= 12)
        {
            const int page = wheel.current / slots * slots;
            const int size = std::min(slots, n - page);
            const int index = int(std::round(std::atan2(wheel.x, -wheel.y) * size / turn));
            wheel.current = page + (index + size) % size;
            const float scale = std::min(1.0f, 90 / distance);
            wheel.x *= scale;
            wheel.y *= scale;
        }
    }
    wheel.cancel = cancel_request.exchange(false) || (pressed & 8);
    wheel.equip = (pressed & 4) && !wheel.cancel;
    const Item& item = wheel.items[wheel.current];
    Cpu& c = current_cpu();
    // The HUD sends MSG_SCROLLLISTCLOSE to the active group and dispatches
    // the selected row's existing handle through MSG_USEITEM / DropItem.
    c.wr32(wheel.hud + 0xbf8, c.rd32(wheel.hud + (item.weapon ? 0xc04 : 0xbfc)));
    c.wr8(wheel.hud + hud_flags, (c.rd8(wheel.hud + hud_flags) & ~6) | (item.weapon ? 4 : 2));
    c.wr32(item.list + 0xd6, item.row);
}
}

bool wheel_open()
{
    return wheel.hud != 0 && !cancel_request;
}

void wheel_cancel()
{
    cancel_request = true;
}

bool wheel_action(uint32_t caller, bool& down)
{
    down = false;
    if (caller == 0x51abfd)
    {
        if (!host_mouse_button(0))
            block_shot = false;
        return wheel.hud || block_shot;
    }
    if (!wheel.hud || wheel.items.empty())
        return false;
    if (caller == 0x5356a5)
        select_item();
    if (caller >= 0x5356a5 && caller <= 0x535ad2)
        return true;
    if (caller == 0x535b57)
    {
        down = wheel.equip;
        if (down)
            block_shot = host_mouse_button(0);
        return down || wheel.cancel;
    }
    if (caller == 0x536484 && wheel.cancel)
        return down = true;
    return false;
}

void wheel_update(Cpu& c, uint32_t hud)
{
    if (!(c.rd8(hud + hud_flags) & 6))
    {
        wheel.hud = 0;
        return;
    }
    if (wheel.hud != hud)
    {
        wheel = {};
        wheel.hud = hud;
        read_group(c, true);
        read_group(c, false);
        if (wheel.items.empty())
        {
            wheel.hud = 0;
            return;
        }
        wheel.held = buttons();
        host_mouse_motion(wheel.last_x, wheel.last_y, wheel.last_scroll);
        cancel_request = false;

        // Hide the conventional inventory furniture activated by 0x5392e0.
        // The HUD still owns selection, access checks and all exit paths.
        c.r[1] = hud + 0xcda;
        call_guest(0x544b00, {}, true);
        const uint32_t group = resolve(c, c.rd32(hud + 0x164));
        if (group)
        {
            c.r[1] = group;
            call_guest(c.rd32(c.rd32(group) + 0xc8), {1}, true);
        }
        c.r[1] = c.rd32(hud + 0xc18);
        call_guest(c.rd32(c.rd32(c.r[1]) + 0xc0), {1}, true);
        for (uint32_t window : {0xc1c, 0x126})
        {
            c.r[1] = c.rd32(hud + window);
            call_guest(c.rd32(c.rd32(c.r[1]) + 0x238), {}, true);
        }
    }
    wheel.updated = true;
}


namespace
{
using namespace Gdiplus;

// Scale-independent silhouettes. Match templates, not translated display names.
enum Icon
{
    binoculars, wire, bottle, key, blade, pistol, pistol_sd, paired, paired_silenced, rifle, equipment, icon_count
};

Icon symbol_for(const Item& item)
{
    auto has = [&](const char* word) { return item.name.find(word) != std::string::npos; };
    if (has("Binocular"))
        return binoculars;
    if (has("Fiber") || has("Wire"))
        return wire;
    if (has("Chloro") || has("Bottle") || has("Poison"))
        return bottle;
    if (has("LockPick") || has("Key"))
        return key;
    if (has("Knife") || has("Katana") || has("Sword") || has("Scalpel"))
        return blade;
    if (has("Beretta") || has("baller") || has("Eagle") || has("Revolver") || has("Pistol") || has("Python") || has("Ruger") || has("PSM"))
    {
        const bool quiet = has("Silenced") || has("SD");
        if (has("baller"))
            return quiet ? paired_silenced : paired;
        return quiet ? pistol_sd : pistol;
    }
    if (has("Gun") || has("Rifle") || has("Shotgun") || has("Smg"))
        return rifle;
    return equipment;
}

void icon(Graphics& g, Icon symbol)
{
    SolidBrush ink(Color(255, 249, 250, 251)), cut(Color(255, 34, 37, 42));
    Pen line(Color(255, 249, 250, 251), 4);
    Pen fine(Color(255, 34, 37, 42), 3);
    auto shape = [&](std::initializer_list<Point> points)
    {
        g.FillPolygon(&ink, points.begin(), int(points.size()));
    };
    if (symbol == binoculars)
    {
        g.FillRectangle(&ink, -25, -16, 50, 33);
        for (int x : {-32, 32})
        {
            g.FillRectangle(&ink, x - 13, -40, 26, 9);
            shape({{x-15,-28},{x+15,-28},{x+24,15},{x+24,27},{x-24,27},{x-24,15}});
            g.FillRectangle(&ink, x - 24, 30, 48, 8);
            g.DrawLine(&fine, x - 13, 14, x - 7, -18);
        }
        g.FillEllipse(&cut, -6, -6, 12, 12);
    }
    else if (symbol == wire)
    {
        g.DrawBezier(&line, -47, 0, -65, -58, 64, -58, 47, 0);
        for (int x : {-46, 46})
        {
            g.FillRectangle(&ink, x - 8, -6, 16, 52);
            for (int y = 4; y <= 36; y += 8)
                g.DrawLine(&fine, x - 8, y, x + 4, y);
        }
    }
    else if (symbol == bottle)
    {
        g.FillRectangle(&ink, -13, -47, 26, 10);
        shape({{-10,-34},{10,-34},{10,-25},{25,-14},{25,40},{20,45},{-20,45},{-25,40},{-25,-14},{-10,-25}});
        g.FillRectangle(&cut, -22, -9, 44, 39);
        g.FillRectangle(&ink, -4, -2, 8, 25);
        g.FillRectangle(&ink, -13, 7, 26, 7);
    }
    else if (symbol == key)
    {
        g.RotateTransform(-23);
        g.DrawEllipse(&line, -65, -14, 29, 29);
        g.FillRectangle(&ink, -36, -6, 57, 12);
        g.FillRectangle(&ink, 20, -3, 47, 6);
        g.FillRectangle(&ink, 60, -12, 8, 12);
        g.RotateTransform(50);
        g.FillRectangle(&ink, -35, -7, 55, 14);
        g.FillRectangle(&ink, 18, -3, 45, 6);
        g.FillRectangle(&ink, 56, -12, 8, 12);
    }
    else if (symbol == blade)
    {
        g.RotateTransform(-25);
        g.FillRectangle(&ink, -77, -8, 54, 16);
        g.FillRectangle(&ink, -21, -17, 6, 34);
        shape({{-12,-11},{78,-11},{56,5},{29,12},{-12,12}});
    }
    else if (symbol >= pistol && symbol <= paired_silenced)
    {
        const bool pair = symbol >= paired, silenced = symbol == pistol_sd || symbol == paired_silenced;
        if (pair)
        {
            g.ScaleTransform(0.76f, 0.76f);
            g.TranslateTransform(27, -27);
        }
        if (silenced)
            g.TranslateTransform(-25.f, 0.f);
        for (int i = 0; i <= int(pair); ++i)
        {
            shape({{-52,-33},{54,-33},{54,-17},{36,-17},{36,-10},{15,-10},{12,8},{-18,8},{-25,37},{-59,37},{-43,-10},{-56,-14}});
            g.FillRectangle(&ink, 40, -38, 9, 7);
            g.FillRectangle(&cut, -14, -10, 24, 14);
            g.FillRectangle(&ink, -7, -11, 4, 11);
            g.DrawLine(&fine, -45, -17, 37, -17);
            for (int x = -44; x < -25; x += 6)
                g.DrawLine(&fine, x, -21, x + 3, -30);
            if (silenced)
            {
                g.FillRectangle(&ink, 54, -29, 8, 8);
                g.FillRectangle(&ink, 62, -34, 51, 18);
            }
            g.TranslateTransform(-54, 52);
        }
    }
    else if (symbol == rifle)
    {
        g.RotateTransform(-18);
        shape({{-86,-2},{-51,-2},{-37,-12},{42,-12},{42,1},{8,1},{14,26},{-3,26},{-8,2},{-21,2},{-28,24},{-40,24},{-32,2},{-45,3},{-86,21}});
        g.FillRectangle(&ink, 41, -10, 47, 6);
        g.FillRectangle(&ink, -15, -19, 8, 9);
        g.FillRectangle(&ink, -32, -25, 47, 9);
        g.FillRectangle(&ink, 12, -29, 13, 17);
    }
    else
    {
        g.DrawRectangle(&line, -21, -32, 42, 30);
        g.FillRectangle(&ink, -52, -20, 104, 58);
        g.DrawLine(&fine, -52, 4, 52, 4);
        for (int x : {-30, 30})
            g.FillRectangle(&cut, x - 4, -3, 8, 16);
    }
}

// Two complete rings, the hub and caption, the silhouettes and the two
// sizes of the game's character set. Cut sectors out of either ring in
// the draw. No bitmap work or texture uploads as the selection changes.
constexpr int atlas_width = 1760, atlas_height = 2088;
Gpu_texture* atlas = nullptr;
std::vector<Gpu_vertex> vertices;
std::vector<uint32_t> indices;

struct Alphabet
{
    int top, cell, columns, height;
    float advance[256] = {};

    PointF at(int ch) const
    {
        const int i = ch - 32;
        return PointF(float(cell * (i % columns) + cell / 2), float(top + cell * (i / columns) + cell / 2));
    }
};
Alphabet title_font{1296, 68, 25, 43}, caption_font{1908, 36, 48, 21};

PointF symbol_center(int i)
{
    return PointF(520.f + 200 * (i % 6), 944.f + 128 * (i / 6));
}

void paint(Graphics& g)
{
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
    SolidBrush panel(Color(212, 11, 15, 20)), center(Color(235, 10, 13, 18)), scarlet(Color(255, 239, 42, 57));
    LinearGradientBrush red(Point(0, 0), Point(0, 880), Color(248, 228, 25, 46), Color(250, 153, 5, 22));
    Pen border(Color(110, 226, 231, 239), 1.5f), rim(Color(255, 245, 246, 248), 5);
    for (int i = 0; i < 2; ++i)
    {
        const int x = 440 + 880 * i, r = i ? 427 : 416;
        GraphicsPath ring;
        ring.AddEllipse(x - r, 440 - r, r * 2, r * 2);
        ring.AddEllipse(x - 210, 230, 420, 420);
        if (i)
        {
            g.FillPath(&red, &ring);
            g.DrawEllipse(&rim, x - r, 440 - r, r * 2, r * 2);
        }
        else
            g.FillPath(&panel, &ring);
        g.DrawPath(&border, &ring);
    }
    g.DrawLine(&border, 1740, 900, 1740, 1117);
    g.FillEllipse(&center, 7, 887, 402, 402);
    g.DrawEllipse(&border, 7, 887, 402, 402);
    g.FillRectangle(&scarlet, 180, 1042, 56, 5);
    for (int i = 0; i < icon_count; ++i)
    {
        const PointF pos = symbol_center(i);
        const auto saved = g.Save();
        g.TranslateTransform(pos.X, pos.Y);
        icon(g, Icon(i));
        g.Restore(saved);
    }
    SolidBrush white(Color(255, 255, 255, 255));
    FontFamily face(L"Segoe UI");
    StringFormat format(StringFormat::GenericTypographic());
    format.SetAlignment(StringAlignmentCenter);
    format.SetLineAlignment(StringAlignmentCenter);
    format.SetFormatFlags(format.GetFormatFlags() | StringFormatFlagsMeasureTrailingSpaces);
    for (Alphabet* alphabet : {&caption_font, &title_font})
    {
        Font font(&face, float(alphabet->height), FontStyleBold, UnitPixel);
        for (int i = 32; i < 256; ++i)
        {
            const char byte = char(i);
            wchar_t ch = L'?';
            MultiByteToWideChar(CP_ACP, 0, &byte, 1, &ch, 1);
            RectF box;
            g.MeasureString(&ch, 1, &font, PointF(), &format, &box);
            alphabet->advance[i] = box.Width;
            g.DrawString(&ch, 1, &font, alphabet->at(i), &format, &white);
        }
    }
    Font footer(&face, 24, FontStyleBold, UnitPixel);
    g.FillRectangle(&center, 707, 1146, 706, 50);
    g.DrawString(L"SCROLL   Cycle          LMB / ENTER   Equip          ESC   Cancel", -1, &footer, PointF(1060, 1170), &format, &white);
}

constexpr uint32_t white = 0xfffafafbu, muted = 0xffbbc0c8u;

void vertex(float x, float y, float u, float v, uint32_t colour = 0xffffffffu)
{
    Gpu_vertex& out = vertices.emplace_back();
    out.position[0] = x;
    out.position[1] = y;
    out.uv[0][0] = u / atlas_width;
    out.uv[0][1] = v / atlas_height;
    out.diffuse = colour;
}

void quad()
{
    const uint32_t a = uint32_t(vertices.size()) - 4;
    indices.insert(indices.end(), {a, a+1, a+2, a+2, a+1, a+3});
}

void sprite(float x, float y, PointF pos, float half_w, float half_h, uint32_t colour = 0xffffffffu, float scale = 1)
{
    for (float dy : {-half_h, half_h})
        for (float dx : {-half_w, half_w})
            vertex(x + dx * scale, y + dy * scale, pos.X + dx, pos.Y + dy, colour);
    quad();
}

void text(const std::string& label, float x, float y, const Alphabet& alphabet, float height, float cap, uint32_t colour)
{
    float width = 0;
    for (unsigned char ch : label)
        width += alphabet.advance[ch];
    const float scale = std::min(height / alphabet.height, cap / std::max(1.f, width + alphabet.height / 3.f));
    x -= width * scale / 2;
    const float half = alphabet.cell / 2.f - 1;
    for (unsigned char ch : label)
    {
        const float advance = alphabet.advance[ch] * scale;
        if (ch > 32)
            sprite(x + advance / 2, y, alphabet.at(ch), half, half, colour, scale);
        x += advance;
    }
}

void sector(float angle, int n, bool active)
{
    const float half = turn * (0.5f / n - 0.65f / 360);
    const float u = active ? 1320.f : 440.f;
    // Twelve degrees per triangle keeps the chord outside the painted rim.
    const uint32_t start = uint32_t(vertices.size());
    vertex(0, 0, u, 440);
    const int steps = (30 + n - 1) / n;
    for (int i = 0; i <= steps; ++i)
    {
        const float a = angle - half + 2 * half * i / steps;
        const float x = 434 * std::sin(a), y = -434 * std::cos(a);
        vertex(x, y, u + x, 440 + y);
        if (i)
            indices.insert(indices.end(), {start, start + i, start + i + 1});
    }
    for (float a : {angle - half, angle + half})
    {
        const float x = std::sin(a), y = -std::cos(a);
        for (float r : {210.f, active ? 427.f : 416.f})
            for (float d : {-4.f, 4.f})
                vertex(x * r - y * d, y * r + x * d, 1740 + d, 690 + r);
        quad();
    }
}

void layout(uint32_t width, uint32_t height)
{
    vertices.clear();
    indices.clear();
    const int total = int(wheel.items.size()), first = wheel.current / slots * slots;
    const int n = std::min(slots, total - first);
    for (int i = 0; i < n; ++i)
    {
        const float angle = turn * i / n;
        const bool active = first + i == wheel.current;
        const Item& item = wheel.items[first + i];
        const float x = 312 * std::sin(angle), y = -312 * std::cos(angle);
        sector(angle, n, active);
        sprite(x, y - 17, symbol_center(symbol_for(item)), 98, 62);
        text(item.label, x, y + 53, caption_font, 21, n > 6 ? 160.f : 186.f, active ? white : muted);
    }
    sprite(0, 0, PointF(208, 1088), 205, 205);
    const Item& current = wheel.items[wheel.current];
    text(current.weapon ? "W E A P O N" : "E Q U I P M E N T", 0, -74, caption_font, 21, 290, muted);
    text(current.label, 0, 0, title_font, 43, 365, white);
    text(std::to_string(wheel.current + 1) + "   /   " + std::to_string(total), 0, 76, caption_font, 25, 210, muted);
    sprite(0, 468, PointF(1060, 1170), 357, 30);
    const float size = std::round(std::min(width, height) * 0.94f);
    const float x = std::round((width - size) / 2) - 0.5f;
    const float y = std::round((height - size) / 2) - 0.5f;
    for (auto& v : vertices)
    {
        v.position[0] = x + (500 + v.position[0]) * size / 1000;
        v.position[1] = y + (470 + v.position[1]) * size / 1000;
    }
}
}

void wheel_prepare(int width, int height)
{
    if (atlas || !hud_graphics())
        return;
    const float scale = std::clamp(std::min(width, height) * 0.00094f, 0.768f, 1.44f);
    const int w = int(std::ceil(atlas_width * scale)), h = int(std::ceil(atlas_height * scale));
    std::vector<uint8_t> bytes(w * h * 4);
    {
        Bitmap bitmap(w, h, w * 4, PixelFormat32bppARGB, bytes.data());
        Graphics g(&bitmap);
        g.ScaleTransform(float(w) / atlas_width, float(h) / atlas_height);
        paint(g);
    }
    atlas = gpu_texture_create(Gpu_format::bgra8, w, h, 1, false);
    gpu_texture_upload(atlas, 0, w, h, std::move(bytes));
    vertices.reserve(1024);
    indices.reserve(1536);
}

void wheel_present(Gpu_texture* target, uint32_t width, uint32_t height)
{
    if (!wheel.updated)
    {
        wheel.hud = 0;
        return;
    }
    wheel.updated = false;
    if (!wheel_open() || !width || !height || !atlas)
        return;
    static uint32_t last_w = 0, last_h = 0;
    if (wheel.drawn != wheel.current || last_w != width || last_h != height)
    {
        layout(width, height);
        wheel.drawn = wheel.current;
        last_w = width;
        last_h = height;
    }
    hud_batch(target, width, height, atlas, vertices, indices);
}

