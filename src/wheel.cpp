#include "focus.h"
#include "wheel.h"
#include "game.h"
#include "gear.h"
#include "gpu.h"
#include "host.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>
#include <span>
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
    int current = 0;
    bool updated = false;
    int32_t last_x, last_y, last_scroll;
    float x = 0, y = 0;
    uint32_t held = 0;
    bool equip = false, cancel = false;
    // What is on screen, easing towards the selection.
    int page = -1;
    float shown = 0, angle = 0, lift[slots] = {};
    std::chrono::steady_clock::time_point drawn;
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

// The cells of resources/wheel_icons.png, in the order of tools/wheel_icons.py.
enum Icon
{
    beretta, beretta_sd, ballers, ballers_sd, eagle, python, psm, ruger, sawn, shotgun, spas12, mp5, mp5sd, uzi, aksu, m4, m60, r93, dragunov, wa2000,
    custom, barrett, crossbow, kitchen, combat, scalpel, katana, axe, golf, chloroform, fiber_wire, rosary, syringe, poison, smoke, remote, remote_case,
    car_case, binoculars, lockpick, key, keycard, phone, device, goggles, flashlight, document, package, bottle, glass, lighter, camera, plate, briefcase,
    money, icon_count
};

struct Icon_match
{
    const char* part;
    Icon icon;
};

// Template names, not translated display names. The first match wins, so the specific names come first.
constexpr Icon_match icon_matches[] = {
    {"Beretta92Silenced", beretta_sd}, {"Beretta", beretta}, {"HardballerSilenced", ballers_sd}, {"baller", ballers}, {"Eagle", eagle},
    {"Python", python}, {"PSM", psm}, {"Ruger", ruger}, {"SawnOff", sawn}, {"Shotgun", shotgun}, {"Spas", spas12}, {"MP5SD", mp5sd}, {"MP5", mp5},
    {"Uzi", uzi}, {"AKSU", aksu}, {"M4A1", m4}, {"M60", m60}, {"R93", r93}, {"Dragunov", dragunov}, {"WaltherCustom", custom}, {"Walther", wa2000},
    {"Barrett", barrett}, {"RifleSniperCross", crossbow}, {"KitchenKnife", kitchen}, {"Knife", combat}, {"Scalpel", scalpel}, {"Sword", katana},
    {"Katana", katana}, {"CombatAxe", axe}, {"Golf", golf}, {"Chloro", chloroform}, {"FiberWire", fiber_wire}, {"Rosary", rosary}, {"Fish", plate},
    {"Syringe", syringe}, {"Poison", poison}, {"Smoke", smoke}, {"BombRemoteControl", remote}, {"BombRemote", remote_case}, {"Bomb", car_case},
    {"Binocular", binoculars}, {"LockPick", lockpick}, {"KeyCard", keycard}, {"Badge", keycard}, {"Key", key}, {"Phone", phone},
    {"Pager", device}, {"Device", device}, {"Transmitter", device}, {"Guidance", device}, {"SwitchPower", device}, {"Nightvision", goggles},
    {"Flashlight", flashlight}, {"Lighter", lighter}, {"Map", document}, {"Note", document}, {"Invitation", document}, {"Cheque", document},
    {"Combination", document}, {"Brochure", document}, {"Bottle", bottle}, {"DrinkingGlass", glass}, {"Camera", camera}, {"Sushi", plate},
    {"Appetizer", plate}, {"MainCourse", plate}, {"Sausages", plate}, {"Tray", plate}, {"Suitcase", briefcase}, {"Dollar", money},
};

Icon icon_for(const Item& item)
{
    for (const Icon_match& match : icon_matches)
    {
        if (item.name.find(match.part) == std::string::npos)
            continue;
        // Restored items keep the template of the one they stand in for.
        if (match.icon == fiber_wire && game->options.restored_rosary)
            return rosary;
        if (match.icon == scalpel && gear_syringe())
            return syringe;
        return match.icon;
    }
    return package;
}

// The icons, two sizes of the game's character set and a white patch for the plain shapes, in the wheel's own units.
// Everything else is triangles, so selecting and animating needs no bitmap work or texture uploads.
constexpr int icon_width = 270, icon_height = 135, icon_columns = 8;
constexpr int atlas_width = 2160, atlas_height = 1432;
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
Alphabet title_font{945, 56, 38, 38}, body_font{1281, 32, 67, 20};

PointF icon_center(int i)
{
    return PointF(icon_width * (i % icon_columns + 0.5f), icon_height * (i / icon_columns + 0.5f));
}

void paint(Graphics& g, Bitmap& icons)
{
    g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
    g.SetPixelOffsetMode(PixelOffsetModeHighQuality);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetTextRenderingHint(TextRenderingHintAntiAlias);
    constexpr int rows = (icon_count + icon_columns - 1) / icon_columns;
    g.DrawImage(&icons, Rect(0, 0, icon_width * icon_columns, icon_height * rows), 0, 0, INT(icons.GetWidth()), INT(icons.GetHeight()), UnitPixel);

    SolidBrush white(Color(255, 255, 255, 255));
    g.FillRectangle(&white, 0, atlas_height - 20, 20, 20);
    StringFormat format(StringFormat::GenericTypographic());
    format.SetAlignment(StringAlignmentCenter);
    format.SetLineAlignment(StringAlignmentCenter);
    format.SetFormatFlags(format.GetFormatFlags() | StringFormatFlagsMeasureTrailingSpaces);
    for (Alphabet* alphabet : {&body_font, &title_font})
    {
        // Proton may have none of these, so end with whatever sans serif it offers.
        std::unique_ptr<FontFamily> face;
        for (const wchar_t* name : {L"Bahnschrift SemiBold", L"Bahnschrift", L"Segoe UI Semibold", L"Segoe UI"})
        {
            face = std::make_unique<FontFamily>(name);
            if (face->IsAvailable())
                break;
        }
        const FontFamily* family = face->IsAvailable() ? face.get() : FontFamily::GenericSansSerif();
        Font font(family, float(alphabet->height), FontStyleRegular, UnitPixel);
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
}

constexpr uint32_t white = 0xfffafbfcu, muted = 0xffa3abb5u, idle = 0xffc6ccd4u, ink = 0xff12151au, red = 0xffe5253au, glass_inner = 0xb40c0f14u, glass_outer = 0xd40c0f14u;

// Opacity of the whole wheel, and half a pixel in its units for the soft edges.
float fade = 1, feather = 0.5f;

uint32_t mix(uint32_t a, uint32_t b, float t)
{
    uint32_t result = 0;
    for (int shift = 0; shift < 32; shift += 8)
    {
        const float x = float((a >> shift) & 0xff), y = float((b >> shift) & 0xff);
        result |= uint32_t(std::lround(x + (y - x) * t)) << shift;
    }
    return result;
}

void vertex(float x, float y, float u, float v, uint32_t colour)
{
    Gpu_vertex& out = vertices.emplace_back();
    out.position[0] = x;
    out.position[1] = y;
    out.uv[0][0] = u / atlas_width;
    out.uv[0][1] = v / atlas_height;
    out.diffuse = (colour & 0xffffff) | uint32_t(std::lround((colour >> 24) * fade)) << 24;
}

void solid(float x, float y, uint32_t colour)
{
    vertex(x, y, 10, atlas_height - 10, colour);
}

void quad()
{
    const uint32_t a = uint32_t(vertices.size()) - 4;
    indices.insert(indices.end(), {a, a+1, a+2, a+2, a+1, a+3});
}

void sprite(float x, float y, PointF pos, float half_w, float half_h, uint32_t colour, float scale)
{
    for (float dy : {-half_h, half_h})
        for (float dx : {-half_w, half_w})
            vertex(x + dx * scale, y + dy * scale, pos.X + dx, pos.Y + dy, colour);
    quad();
}

// Part of a ring, shaded from its inner to its outer edge. The gap at both ends keeps its width towards the centre.
void band(float angle, float half, float gap, float r0, float r1, uint32_t inner, uint32_t outer)
{
    const bool whole = half > turn / 2 - 0.001f;
    const int steps = std::max(3, int(std::ceil(half / turn * 240)));
    const uint32_t start = uint32_t(vertices.size()), columns = uint32_t(steps + 3);
    const float radii[] = {r0 - feather, r0 + feather, r1 - feather, r1 + feather};
    for (int row = 0; row < 4; ++row)
    {
        const float r = std::max(radii[row], 0.01f);
        const float soft = whole ? 0 : std::min(feather / r, half / 2);
        const float side = whole ? half : std::max(half - gap / 2 / r, soft);
        const uint32_t colour = row < 2 ? inner : outer;
        for (int i = -1; i <= steps + 1; ++i)
        {
            const float t = float(std::clamp(i, 0, steps)) / steps;
            const float a = angle + (side - soft) * (2 * t - 1) + (i < 0 ? -2 * soft : i > steps ? 2 * soft : 0);
            const bool edge = row == 0 || row == 3 || (!whole && (i < 0 || i > steps));
            solid(r * std::sin(a), -r * std::cos(a), edge ? colour & 0xffffff : colour);
        }
    }
    for (uint32_t row = 0; row < 3; ++row)
        for (uint32_t i = 0; i + 1 < columns; ++i)
        {
            const uint32_t a = start + row * columns + i, b = a + columns;
            indices.insert(indices.end(), {a, a + 1, b, b, a + 1, b + 1});
        }
}

void disc(float x, float y, float r, uint32_t colour)
{
    const size_t start = vertices.size();
    band(0, turn / 2, 0, -1, r, colour, colour);
    for (size_t i = start; i < vertices.size(); ++i)
    {
        vertices[i].position[0] += x;
        vertices[i].position[1] += y;
    }
}

void rounded(float x, float y, float width, float height, float r, uint32_t colour)
{
    const uint32_t start = uint32_t(vertices.size());
    constexpr int arc = 6, count = 4 * (arc + 1);
    solid(x, y, colour);
    for (int i = 0; i < count; ++i)
    {
        const int corner = i / (arc + 1);
        const float a = turn / 4 * (corner + float(i % (arc + 1)) / arc), nx = std::cos(a), ny = std::sin(a);
        const float cx = x + (corner == 0 || corner == 3 ? 1 : -1) * (width / 2 - r), cy = y + (corner < 2 ? 1 : -1) * (height / 2 - r);
        solid(cx + nx * (r - feather), cy + ny * (r - feather), colour);
        solid(cx + nx * (r + feather), cy + ny * (r + feather), colour & 0xffffff);
        const uint32_t p = start + 1 + 2 * i, q = start + 1 + 2 * ((i + 1) % count);
        indices.insert(indices.end(), {start, p, q, p, p + 1, q, q, p + 1, q + 1});
    }
}

float text_width(const std::string& label, const Alphabet& alphabet, float height, float tracking = 0)
{
    float width = 0;
    for (unsigned char ch : label)
        width += alphabet.advance[ch] * height / alphabet.height + tracking;
    return width - tracking;
}

// Centred on x, and made smaller when wider than the cap.
void text(const std::string& label, float x, float y, const Alphabet& alphabet, float height, float cap, uint32_t colour, float tracking = 0)
{
    const float width = text_width(label, alphabet, height, tracking);
    const float fit = std::min(1.f, cap / std::max(1.f, width)), scale = height / alphabet.height * fit;
    x -= width * fit / 2;
    const float half = alphabet.cell / 2.f - 1;
    for (unsigned char ch : label)
    {
        const float advance = alphabet.advance[ch] * scale;
        if (ch > 32)
            sprite(x + advance / 2, y, alphabet.at(ch), half, half, colour, scale);
        x += advance + tracking * fit;
    }
}

struct Hint
{
    const char* key;
    const char* action;
};

// Key caps in the style of the action prompts, for whichever device is in use.
void hints(float y)
{
    static constexpr Hint keyboard[] = {{"LMB", "Equip"}, {"SCROLL", "Cycle"}, {"ESC", "Cancel"}};
    static constexpr Hint controller[] = {{"A", "Equip"}, {"D-PAD", "Cycle"}, {"B", "Cancel"}, {"X", "Drop"}};
    const std::span<const Hint> list = host_controller_active() ? std::span<const Hint>(controller) : std::span<const Hint>(keyboard);
    constexpr float cap_text = 15, action_text = 19, cap_height = 27, between = 36, gap = 10;
    const auto cap_width = [&](const Hint& hint) { return std::max(cap_height, text_width(hint.key, body_font, cap_text, 0.6f) + 18); };
    float width = -between;
    for (const Hint& hint : list)
        width += cap_width(hint) + gap + text_width(hint.action, body_font, action_text) + between;
    float x = -width / 2;
    for (const Hint& hint : list)
    {
        const float cap = cap_width(hint), action = text_width(hint.action, body_font, action_text);
        rounded(x + cap / 2, y, cap, cap_height, 5, 0xf0f4f5f7u);
        text(hint.key, x + cap / 2, y, body_font, cap_text, 200, ink, 0.6f);
        x += cap + gap;
        text(hint.action, x + action / 2, y, body_font, action_text, 300, white);
        x += action + between;
    }
}

void layout(uint32_t width, uint32_t height)
{
    const int total = int(wheel.items.size()), page = wheel.current / slots, first = page * slots;
    const int n = std::min(slots, total - first), chosen = wheel.current - first;

    // Ease towards the selection. A new page starts in place.
    const auto now = std::chrono::steady_clock::now();
    const bool fresh = wheel.page != page;
    const float seconds = wheel.page < 0 ? 0 : std::min(0.1f, std::chrono::duration<float>(now - wheel.drawn).count());
    const float follow = fresh ? 1 : 1 - std::exp(-seconds * 24), target = turn * chosen / n;
    wheel.drawn = now;
    wheel.page = page;
    wheel.shown = std::min(1.f, wheel.shown + seconds / 0.14f);
    wheel.angle += std::remainder(target - wheel.angle, turn) * follow;
    for (int i = 0; i < n; ++i)
        wheel.lift[i] += ((i == chosen ? 1.f : 0.f) - wheel.lift[i]) * follow;
    const float eased = 1 - (1 - wheel.shown) * (1 - wheel.shown) * (1 - wheel.shown);

    const float size = std::min(width, height) * 0.94f * (0.95f + 0.05f * eased) / 1000;
    vertices.clear();
    indices.clear();
    fade = eased;
    feather = 0.6f / size;

    const float half = turn / 2 / n, gap = n > 1 ? 6.f : 0.f;
    constexpr float inner = 222, outer = 418;
    for (int i = 0; i < n; ++i)
    {
        const float angle = turn * i / n;
        band(angle, half, gap, inner, outer, glass_inner, glass_outer);
        band(angle, half, gap, outer - 1.6f, outer, 0x38ffffffu, 0x38ffffffu);
    }
    band(wheel.angle, half, gap, inner, outer + 5, 0x10e5253au, 0x9ce5253au);
    band(wheel.angle, half, gap, outer + 5, outer + 11, red, red);
    for (int i = 0; i < n; ++i)
    {
        const float angle = turn * i / n, lift = wheel.lift[i], r = 320 + 4 * lift;
        sprite(r * std::sin(angle), -r * std::cos(angle), icon_center(icon_for(wheel.items[first + i])), icon_width / 2.f, icon_height / 2.f,
               mix(idle, white, lift), 0.64f + 0.06f * lift);
    }

    const Item& current = wheel.items[wheel.current];
    constexpr float hub = 208;
    disc(0, 0, hub, 0xd80a0d11u);
    band(0, turn / 2, 0, hub - 1.4f, hub, 0x30ffffffu, 0x30ffffffu);
    band(wheel.angle, 0.13f, 0, hub - 3.5f, hub + 0.5f, red, red);
    text(current.weapon ? "WEAPON" : "EQUIPMENT", 0, -122, body_font, 17, 260, muted, 4);
    sprite(0, -34, icon_center(icon_for(current)), icon_width / 2.f, icon_height / 2.f, white, 1);
    text(current.label, 0, 72, title_font, 38, 340, white, 0.8f);
    text(std::to_string(wheel.current + 1) + " / " + std::to_string(total), 0, 114, body_font, 18, 200, muted, 1);
    const int pages = (total + slots - 1) / slots;
    for (int i = 0; pages > 1 && i < pages; ++i)
        disc((i - (pages - 1) / 2.f) * 17, 146, i == page ? 4.2f : 3.2f, i == page ? red : 0x70ffffffu);
    hints(474);

    const float x = width / 2.f - 0.5f, y = height / 2.f - 0.5f - 0.03f * 1000 * size;
    for (auto& v : vertices)
    {
        v.position[0] = x + v.position[0] * size;
        v.position[1] = y + v.position[1] * size;
    }

    // Darken the scene, drawn before everything else.
    const uint32_t shade = uint32_t(vertices.size());
    for (float v : {-0.5f, height - 0.5f})
        for (float u : {-0.5f, width - 0.5f})
            solid(u, v, 0x6605070au);
    indices.insert(indices.begin(), {shade, shade + 1, shade + 2, shade + 2, shade + 1, shade + 3});
}
}

void wheel_prepare(int width, int height)
{
    if (atlas || !hud_graphics())
        return;
    const HRSRC resource = FindResourceW(nullptr, L"WHEEL_ICONS", MAKEINTRESOURCEW(10));
    const HGLOBAL data = resource ? LoadResource(nullptr, resource) : nullptr;
    SDL_Surface* decoded = data ? SDL_LoadPNG_IO(SDL_IOFromConstMem(LockResource(data), SizeofResource(nullptr, resource)), true) : nullptr;
    SDL_Surface* picture = decoded ? SDL_ConvertSurface(decoded, SDL_PIXELFORMAT_ARGB8888) : nullptr;
    SDL_DestroySurface(decoded);
    if (!picture)
        fatal("Cannot decode the equipment wheel's icons: %s", SDL_GetError());

    // The hub draws icons at full size, the ring at about half, so keep a second level for the ring.
    const float scale = std::clamp(std::min(width, height) * 0.00094f, 0.72f, 2.04f);
    const int w = int(std::ceil(atlas_width * scale / 2)) * 2, h = int(std::ceil(atlas_height * scale / 2)) * 2;
    atlas = gpu_texture_create(Gpu_format::bgra8, w, h, 2, false);
    {
        Bitmap icons(picture->w, picture->h, picture->pitch, PixelFormat32bppARGB, static_cast<BYTE*>(picture->pixels));
        for (int level = 0; level < 2; ++level)
        {
            const int level_w = w >> level, level_h = h >> level;
            std::vector<uint8_t> bytes(size_t(level_w) * level_h * 4);
            {
                Bitmap bitmap(level_w, level_h, level_w * 4, PixelFormat32bppARGB, bytes.data());
                Graphics g(&bitmap);
                g.ScaleTransform(float(level_w) / atlas_width, float(level_h) / atlas_height);
                paint(g, icons);
            }
            gpu_texture_upload(atlas, level, level_w, level_h, std::move(bytes));
        }
    }
    SDL_DestroySurface(picture);
    vertices.reserve(6144);
    indices.reserve(24576);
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
    layout(width, height);
    hud_batch(target, width, height, atlas, vertices, indices);
}
