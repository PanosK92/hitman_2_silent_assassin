#include "focus.h"
#include "host.h"
#include "wheel.h"
#include "camera.h"
#include "imports.h"
#include "memory.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>
#include "confession.h"

#pragma comment(lib, "gdiplus.lib")

namespace
{
constexpr uint32_t hud_update = 0x534bd0, list_draw = 0x55acf0;
constexpr uint32_t action_list = 0xc20, menu = 0xd69, input = 0xcb6;
constexpr uint32_t rows = 0x9a, count = 0x96, selected = 0x26aa, visible_row = 0x26a2, first_row = 0x26a6;
uint32_t hud = 0;
bool hud_updated = false;
// The game queues HUD windows before submitting the scene to the GPU. The
// most recently presented camera matches what the player is pointing at.
Camera_view view;
bool captured = false;
float sx, sy, ox, oy;

struct Prompt
{
    std::string text, key;
    float x = 0.5f, y = 0.72f;
    Gpu_texture* texture = nullptr;
    int width = 0, height = 0;
};

std::vector<Prompt> prompts;
bool pending = false;

void resize_prompts(size_t size)
{
    for (size_t i = size; i < prompts.size(); ++i)
        gpu_texture_release(prompts[i].texture);
    prompts.resize(size);
}

bool readable(uint32_t address, uint32_t length)
{
    return address >= 0x10000 && address + length > address && memory_committed(address) && memory_committed(address + length - 1);
}

// Follow the same action handle the HUD dispatches on release. Convert the local
// origin of the owning geometry to world space, including moving parents.
bool project(Cpu& c, uint32_t handle, float& x, float& y)
{
    if (!handle)
        return false;
    c.r[1] = handle;
    const uint32_t action = call_guest(0x40cac0, {}, true);
    if (!action)
        return false;
    const uint32_t kind = c.rd32(action + 0x72), owner = c.rd32(action + 0x6e);
    if (!readable(owner, 12))
        return false;
    uint32_t node = c.rd32(owner + 8);
    float p[3] = {};
    // Game nodes use X/Z reversed within every parent, including identity
    // nodes. Match 0x5bc3e0 then convert once to the renderer's coordinates.
    for (int depth = 0; ; ++depth)
    {
        if (depth == 32 || !readable(node, 0x54))
            return false;
        const float local[] = {p[2], p[1], p[0]};
        for (int i = 0; i < 3; ++i)
        {
            const uint32_t at = node + i * 4;
            p[i] = c.rdf32(at + 36) + local[0] * c.rdf32(at) + local[1] * c.rdf32(at + 12) + local[2] * c.rdf32(at + 24);
        }
        node = c.rd32(node + 0x50);
        if (!node)
            break;
    }
    std::swap(p[0], p[2]);
    // Door pivots sit on the floor. Fallen actors use their ground pivot.
    p[1] += kind == 2 || kind == 3 || kind == 11 ? 145 : 15;
    float eye[3] = {};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            eye[i] += view.axes[i][j] * (p[j] - view.position[j]);
    if (!(eye[2] > 1))
        return false;
    x = 0.5f + 0.5f * (sx * eye[0] / eye[2] + ox);
    y = 0.5f - 0.5f * (sy * eye[1] / eye[2] + oy);
    return std::isfinite(x) && std::isfinite(y);
}

// Rasterise only when the label or output resolution changes. The game thread
// uploads the straight-alpha result through the same path as other HUD images.
std::wstring wide(const std::string& name)
{
    wchar_t text[96] = {};
    MultiByteToWideChar(CP_ACP, 0, name.c_str(), -1, text, 96);
    return text;
}

bool label(Prompt& prompt, const std::string& text, const std::string& key_name, int pixels)
{
    using namespace Gdiplus;
    if (!hud_graphics())
        return false;
    Gpu_texture*& texture = prompt.texture;
    if (texture && prompt.height == pixels && prompt.key == key_name && prompt.text == text)
        return true;
    const bool active = !key_name.empty();
    const float h = float(pixels);
    FontFamily family(L"Segoe UI");
    Font action(&family, h * 0.39f, FontStyleBold, UnitPixel);
    Font key(&family, h * 0.35f, FontStyleBold, UnitPixel);
    const std::wstring name = wide(text), binding = wide(key_name);
    Bitmap sample(1, 1);
    Graphics measure(&sample);
    auto extent = [&](const std::wstring& text, Font& font)
    {
        RectF box;
        measure.MeasureString(text.c_str(), -1, &font, PointF(), &box);
        return box.Width;
    };
    const float cap = active ? std::max(h * 0.72f, extent(binding, key) + h * 0.22f) : 0;
    const float title = extent(name, action);
    const int w = int(std::ceil(cap + title + h * 0.55f));
    std::vector<uint8_t> data(size_t(w) * pixels * 4);
    Bitmap bitmap(w, pixels, w * 4, PixelFormat32bppARGB, data.data());
    Graphics g(&bitmap);
    g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
    SolidBrush plate(Color(active ? 222 : 180, 10, 13, 17)), paper(Color(255, 248, 249, 250)), ink(Color(255, 10, 13, 17)), hint(Color(255, 205, 211, 218));
    g.FillRectangle(&plate, 0, 0, w, pixels);
    if (active)
        g.FillRectangle(&paper, h * 0.14f, h * 0.14f, cap, h * 0.72f);
    StringFormat format;
    format.SetAlignment(StringAlignmentCenter);
    format.SetLineAlignment(StringAlignmentCenter);
    auto draw = [&](const std::wstring& text, Font& font, float x, SolidBrush& colour)
    {
        return g.DrawString(text.c_str(), -1, &font, PointF(x, h * 0.47f), &format, &colour) == Ok;
    };
    if (active && !draw(binding, key, h * 0.14f + cap / 2, ink))
        return false;
    if (!draw(name, action, cap + h * 0.28f + title / 2, active ? paper : hint))
        return false;
    g.Flush(FlushIntentionSync);
    if (texture)
        gpu_texture_release(texture);
    prompt.width = w;
    prompt.height = pixels;
    prompt.text = text;
    prompt.key = key_name;
    texture = gpu_texture_create(Gpu_format::bgra8, w, pixels, 1, false);
    if (!texture)
        return false;
    gpu_texture_upload(texture, 0, w, pixels, data);
    return true;
}

std::string action_key(Cpu& c)
{
    const uint32_t action = c.rd32(hud + input);
    if (!readable(action, 0x25))
        return {};
    const uint32_t binding = c.rd32(action + 0x21);
    if (!readable(binding, 8) || !readable(c.rd32(binding + 4), 20))
        return {};
    const uint32_t code = c.rd32(c.rd32(binding + 4) + 16);
    if (code == 0x11 && host_controller_active())
        return "A";
    if (code >= 0x94 && code <= 0x98)
        return "M" + std::to_string(code - 0x93);
    if (code >= 0x53)
        return {};
    char key[64] = {};
    if (!GetKeyNameTextA((code + 1) << 16, key, 64))
        return {};
    return key;
}

bool choose(Cpu& c, uint32_t list)
{
    const uint32_t n = c.rd32(list + count);
    if (!n || c.rd8(list + 0x2768) || (c.rd8(hud + menu) & 0x0e))
        return true; // Empty, hidden, or another menu owns the controls.
    if (n > 32)
        return false;
    const std::string binding = action_key(c);
    if (binding.empty())
        return false;

    // Keep one entry for every stock row, in dispatch order. A missing node
    // only affects its own anchor. These actions remain available by cycling.
    resize_prompts(n);
    const bool holding = (c.rd8(hud + menu) & 1) != 0;
    const uint32_t current = c.rd32(list + selected);
    uint32_t active = current < n ? current : 0;
    float best = std::numeric_limits<float>::max();
    for (uint32_t i = 0; i < n; ++i)
    {
        Prompt& p = prompts[i];
        const uint32_t handle = c.rd32(list + rows + i * 72);
        if (!view.known || !sx || !sy || !project(c, handle, p.x, p.y))
        {
            p.x = 0.5f;
            p.y = 0.72f;
            continue;
        }
        // Distance to the view axis in angle space. Strict comparison keeps
        // the game's priority when several actions have the same target.
        const float dx = (2 * p.x - 1) / sx, dy = (2 * p.y - 1) / sy;
        const float score = dx * dx + dy * dy;
        if (!holding && score < best)
        {
            best = score;
            active = i;
        }
    }

    const int size = std::max(34, game->options.draw_height / 19);
    for (uint32_t i = 0; i < n; ++i)
    {
        const std::string text = guest_string(list + rows + i * 72 + 4, 64);
        if (!label(prompts[i], text, i == active ? binding : "", size))
            return false;
    }
    if (!holding && current != active)
    {
        const uint32_t first = active < c.rd32(list + 0x275a) ? 0 : active;
        c.wr32(list + selected, active);
        c.wr32(list + visible_row, active - first);
        c.wr32(list + first_row, first);
    }
    pending = true;
    return true;
}

uint32_t update_focus(Cpu& c)
{
    hud_updated = true;
    hud = c.r[1];
    const uint32_t result = call_guest(hud_update, {}, true);
    host_inventory((c.rd8(hud + menu) & 6) != 0);
    if (game->options.modern_inventory)
        wheel_update(c, hud);
    return ret_stdcall(c, result, 0);
}

uint32_t draw_list(Cpu& c)
{
    const uint32_t list = c.r[1];
    if (readable(hud, menu + 1) && list == c.rd32(hud + action_list) && choose(c, list))
        return ret_stdcall(c, 0, 4);
    c.r[1] = list;
    return ret_stdcall(c, call_guest(list_draw, {arg(c, 0), arg(c, 1), arg(c, 2), arg(c, 3)}, true), 4);
}
}

bool hud_active_frame()
{
    const bool active = hud_updated;
    hud_updated = false;
    return active;
}

void focus_install(Cpu& c)
{
    if (c.rd32(0x658ad4) != hud_update || c.rd32(0x65ae88) != list_draw)
        fatal("The HUD is not where this build expects it");
    c.wr32(0x658ad4, thunk_create("HUD: action focus", update_focus));
    if (game->options.focus_interactions)
        c.wr32(0x65ae88, thunk_create("HUD: action prompt", draw_list));
}

void focus_camera(const Gpu_draw& draw)
{
    if (!captured)
    {
        captured = true;
        view = camera_view();
        const auto* p = draw.vertex.projection;
        sx = p[0];
        sy = p[5];
        ox = p[8];
        oy = p[9];
    }
}

namespace
{
struct Rect
{
    float x, y, w, h;
};

}

bool hud_graphics()
{
    using namespace Gdiplus;
    struct Graphics_session
    {
        ULONG_PTR token = 0;
        ~Graphics_session()
        {
            if (token)
                GdiplusShutdown(token);
        }
    };
    static Graphics_session session;
    if (!session.token)
    {
        GdiplusStartupInput options;
        if (GdiplusStartup(&session.token, &options, nullptr) != Ok)
            return false;
    }
    return true;
}

void hud_batch(Gpu_texture* target, uint32_t w, uint32_t h, Gpu_texture* image, const std::vector<Gpu_vertex>& vertices, const std::vector<uint32_t>& indices)
{
    Gpu_draw d = {};
    d.target = target;
    d.pipeline.blend = 1;
    d.pipeline.source = 5;
    d.pipeline.destination = 6;
    d.pipeline.cull = 1;
    d.vertex.mode[0] = 1;
    d.vertex.viewport[2] = d.viewport[2] = float(w);
    d.vertex.viewport[3] = d.viewport[3] = float(h);
    d.viewport[5] = 1;
    d.fragment.test[2] = 1;
    d.fragment.colour[0][0] = d.fragment.alpha[0][0] = 4;
    d.fragment.colour[0][1] = d.fragment.alpha[0][1] = 2;
    d.fragment.result[0][1] = 1;
    d.textures[0] = image;
    d.samplers[0].magnify = d.samplers[0].minify = d.samplers[0].mip = 2;
    d.samplers[0].address_u = d.samplers[0].address_v = 3;
    gpu_draw(d, vertices, indices);
}

static void hud_image(Gpu_texture* target, uint32_t w, uint32_t h, Gpu_texture* image, float x, float y, float width, float height)
{
    std::vector<Gpu_vertex> vertices(4);
    for (int i = 0; i < 4; ++i)
    {
        auto& v = vertices[i];
        v.uv[0][0] = float(i & 1);
        v.uv[0][1] = float(i >> 1);
        v.position[0] = x + v.uv[0][0] * width - 0.5f;
        v.position[1] = y + v.uv[0][1] * height - 0.5f;
    }
    hud_batch(target, w, h, image, vertices, {0, 1, 2, 2, 1, 3});
}

static void draw_prompt(Gpu_texture* target, uint32_t w, uint32_t h, const Prompt& prompt, Rect box)
{
    hud_image(target, w, h, prompt.texture, box.x, box.y, box.w, box.h);
}

void focus_present(Gpu_texture* target, uint32_t w, uint32_t h)
{
    if (game->options.intro_monologue)
    {
        static Prompt line;
        if (const char* text = intro_caption())
        {
            if (label(line, text, "", int(std::round(h * 0.072f))))
                draw_prompt(target, w, h, line, {std::round((float(w) - line.width) / 2), std::round(h * 0.85f), float(line.width), float(line.height)});
        }
        else if (line.texture)
        {
            gpu_texture_release(line.texture);
            line = {};
        }
    }
    hud = 0;
    captured = false;
    if (!pending)
    {
        resize_prompts(0);
        return;
    }
    pending = false;
    // Pack nearby rows vertically. Separate objects retain independent
    // horizontal anchors. Reserve the lower strip for subtitles.
    const float gap = std::round(h * 0.004f);
    const float step = std::floor(std::min(prompts[0].height + gap, h * 0.76f / prompts.size()));
    // With many objects in a pile, use shared row heights. A previous prompt
    // can then occupy at most one candidate row even for unrelated anchors.
    const bool crowded = prompts.size() > 6;
    Rect placed[32];
    int used = 0;
    for (const Prompt& p : prompts)
    {
        const float height = step - gap;
        const float width = std::min(std::round(p.width * height / p.height), w * 0.94f);
        const float x = std::round(std::clamp(p.x * w - width / 2, 0.02f * w, 0.98f * w - width));
        float y = std::round(std::clamp(p.y * h - height * 1.5f, h * 0.07f, h * 0.85f - step));
        if (crowded)
            y = std::round(h * 0.06f) + step * std::floor((y - h * 0.06f) / step);
        for (int j = 0; j <= 4 * used + 2; ++j)
        {
            const float top = y + (j % 2 ? (j + 1) / 2 : -j / 2) * step;
            if (top < h * 0.05f || top + height > h * 0.88f)
                continue;
            bool free = true;
            for (int k = 0; k < used; ++k)
            {
                const Rect& r = placed[k];
                if (r.x + r.w + gap > x && r.x < x + width + gap && std::abs(r.y - top) < step)
                    free = false;
            }
            if (free)
            {
                const Rect box = {x, top, width, height};
                placed[used++] = box;
                draw_prompt(target, w, h, p, box);
                break;
            }
        }
    }
}
