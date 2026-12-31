#include "menu.h"
#include "imports.h"
#include "memory.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <optional>
#include <SDL3/SDL.h>
#include <string>
#include <vector>

// The launcher holds every option, so the main menu and the pause menu go without their Options entry.

float menu_margin()
{
    const Options& options = game->options;
    return options.height == 480 ? std::max(0.f, (options.width - 640) * 0.5f) : 0.f;
}

namespace
{
constexpr uint32_t application = 0x006a6c5c, reference_of = 0x00422ae0;
constexpr uint32_t briefing_init = 0x0052c9d0, briefing_init_slot = 0x00657a3c;
constexpr uint32_t main_menu_open = 0x0054bcc0, main_menu_open_slot = 0x00659e90;
constexpr uint32_t pause_menu_open = 0x005423b0, pause_menu_open_slot = 0x006595a0;

// Slots in the method table of the game's windows. Hiding takes 1 to hide and 0 to show, and covers a window with
// everything inside it; 0xc0 is the window alone.
constexpr uint32_t set_position = 0x74, set_hidden = 0xc0, set_tree_hidden = 0xc8;

// References to the entries the four direction keys lead to.
constexpr uint32_t neighbours = 0x78;

uint32_t call_method(Cpu& c, uint32_t object, uint32_t slot, std::initializer_list<uint32_t> args)
{
    c.r[1] = object;
    return call_guest(c.rd32(c.rd32(object) + slot), args, true);
}

// Windows form a tree: a group's first child is at +0x50 and siblings are linked through their nodes.
uint32_t find_window(Cpu& c, uint32_t group, const std::string& name)
{
    for (uint32_t node = c.rd32(group + 0x50); node; node = c.rd32(node + 0x60))
    {
        const uint32_t window = c.rd32(node + 0x54);
        if (!window)
            continue;
        const uint32_t text = c.rd32(window + 4), kind = c.rd32(c.rd32(window + 0xc) + 0x23);
        if (text && guest_string(text) == name)
            return window;
        if (kind & 0x100000)
        {
            if (const uint32_t inner = find_window(c, window, name))
                return inner;
        }
    }
    return 0;
}

using Place = std::array<uint32_t, 3>;

Place place_of(Cpu& c, uint32_t window)
{
    const uint32_t node = c.rd32(window + 8);
    return {c.rd32(node + 0x24), c.rd32(node + 0x28), c.rd32(node + 0x2c)};
}

float height_of(Cpu& c, uint32_t window)
{
    return std::bit_cast<float>(place_of(c, window)[1]);
}

// Move the window in the game's own layout so hit boxes and keyboard selection follow the label.
void set_window_x(Cpu& c, uint32_t window, float x)
{
    if (!window)
        return;
    static const uint32_t position = heap_alloc(12, true);
    const Place original = place_of(c, window);
    c.wrf32(position, x);
    c.wr32(position + 4, original[1]);
    c.wr32(position + 8, original[2]);
    call_method(c, window, set_position, {position});
}

// 0x52c9d0 sets up the briefing's scroll area and file buttons. LaptopBriefing uses a
// centred 640 x 480 layout even in a 600-line scene. Keep its insets at the picture edges.
uint32_t init_briefing(Cpu& c)
{
    const uint32_t self = c.r[1];
    call_guest(briefing_init, {}, true);
    const uint32_t menu = c.rd32(self + 0x6e);
    const float margin = (game->options.width - 640) * .5f;
    if (margin > 0)
    {
        for (const char* name : {"MissionBriefingTitle", "Briefing", "Objectives"})
            set_window_x(c, find_window(c, menu, name), 23.f - margin);
        set_window_x(c, find_window(c, menu, "FilesTitle"), 594.f + margin);
        set_window_x(c, find_window(c, menu, "Files"), 400.f + margin);

        // Quit and Continue share a parent with Missions, which stays in the middle.
        if (const uint32_t buttons = find_window(c, menu, "Buttons"))
        {
            set_window_x(c, find_window(c, buttons, "1"), -margin);
            set_window_x(c, find_window(c, buttons, "4"), 444.f + margin);
        }
    }
    return ret_stdcall(c, 0, 0);
}

// Hides the entry, leads the direction keys past it and moves every entry below it up by one.
void remove_entry(Cpu& c, uint32_t menu, const char* name)
{
    const uint32_t removed = find_window(c, menu, name);
    if (!removed)
        fatal("The menu %s has no entry %s", guest_string(c.rd32(menu + 4)).c_str(), name);
    c.r[1] = c.rd32(c.rd32(application) + 0x98);
    const uint32_t reference = call_guest(reference_of, {removed}, true);
    std::vector<uint32_t> below;
    const uint32_t group = c.rd32(c.rd32(c.rd32(removed + 8) + 0x50) + 0x54);
    for (uint32_t node = c.rd32(group + 0x50); node; node = c.rd32(node + 0x60))
    {
        const uint32_t entry = c.rd32(node + 0x54);
        if (!entry || entry == removed || c.rd32(c.rd32(entry + 0xc) + 0x23) != c.rd32(c.rd32(removed + 0xc) + 0x23))
            continue;
        for (uint32_t link = neighbours; link < neighbours + 16; link += 4)
        {
            if (c.rd32(entry + link) == reference)
                c.wr32(entry + link, c.rd32(removed + link));
        }
        if (height_of(c, entry) > height_of(c, removed))
            below.push_back(entry);
    }
    std::sort(below.begin(), below.end(), [&](uint32_t a, uint32_t b) { return height_of(c, a) < height_of(c, b); });
    static const uint32_t place = heap_alloc(12, true);
    Place free = place_of(c, removed);
    for (const uint32_t entry : below)
    {
        const Place left = place_of(c, entry);
        for (uint32_t axis = 0; axis < 3; ++axis)
            c.wr32(place + axis * 4, free[axis]);
        call_method(c, entry, set_position, {place});
        free = left;
    }
    call_method(c, removed, set_tree_hidden, {1});
    call_method(c, removed, set_hidden, {1});
    log_line("Menu %s: %s removed", guest_string(c.rd32(menu + 4)).c_str(), name);
}

// Each runs in place of the menu's own opening function, which it calls first.
template<uint32_t open> uint32_t open_without_options(Cpu& c)
{
    const uint32_t self = c.r[1];
    call_guest(open, {arg(c, 0), arg(c, 1)}, true);
    const uint32_t menu = c.rd32(self + 0x6e);
    remove_entry(c, menu, "3Options");
    if constexpr (open == main_menu_open)
    {
        if (menu_margin() > 0)
            set_window_x(c, find_window(c, menu, "Buttons"), 79.f - menu_margin());
    }
    return ret_stdcall(c, 0, 2);
}

// The credits place their text on whole lines of a 480 or 600 line screen, which is a visible jump at higher
// resolutions. Both kinds keep their speed here and move by fractions of a line.
constexpr uint32_t credits_update = 0x0054f790, credits_update_slot = 0x0065a45c;
constexpr uint32_t end_credits_update = 0x0054fc30, end_credits_update_slot = 0x0065a51c;
constexpr uint32_t scroll_to = 0x004c0090, scroll_to_slot = 0x0064f938;
constexpr uint32_t scroll_position = 0xb8, scroll_apply = 0x334;

// Set only while a credits update runs, for its own scroll area. Every other area keeps whole lines.
struct Credits_position
{
    uint32_t area;
    float line;
};
std::optional<Credits_position> credits_position;

// Time since the credits opened, in the game's 1/1024 s. The game's clocks step in whole ticks and drop the rest of
// every picture, so they run slow and unevenly at high frame rates. Add up the performance counter instead while the
// game's clock runs. A stall counts as a tenth of a second at most.
double credits_time(uint32_t opened, uint32_t ticks)
{
    static uint32_t last_opened = 0, last_ticks = 0;
    static uint64_t last_time = 0;
    static double elapsed = 0;
    const uint64_t now = SDL_GetTicksNS();
    if (!last_time || opened != last_opened)
        elapsed = (int32_t)(ticks - opened);
    else if (ticks != last_ticks)
        elapsed += std::min<uint64_t>(now - last_time, SDL_NS_PER_SECOND / 10) * (1024.0 / SDL_NS_PER_SECOND);
    last_opened = opened;
    last_ticks = ticks;
    last_time = now;
    return elapsed;
}

// 0x54f790 counts the pictures of the first second. It then rolls at 120 lines a second, divided by the smallest whole
// number that brings the count to 120 or less, or multiplied by the one that brings it to at least 30.
uint32_t roll_credits(Cpu& c)
{
    const uint32_t self = c.r[1], ticks = c.rd32(c.rd32(application) + 0x28), opened = c.rd32(self + 0xa0);
    if (c.rd32(self + 0xa9) && (int32_t)(ticks - opened) >= 0x400)
    {
        const int pictures = std::max(1, (int)c.rd32(self + 0xa5));
        int factor = 1;
        while (pictures / factor > 120)
            ++factor;
        double speed = 120.0 / factor;
        if (pictures < 30)
            speed = 120.0 * ((29 + pictures) / pictures);
        const double elapsed = credits_time(opened, ticks) - 0x400;
        credits_position = {c.rd32(self + 0xa9), (float)(elapsed * speed / 1024 - 220)};
    }
    c.r[1] = self;
    call_guest(credits_update, {}, true);
    credits_position.reset();
    return ret_stdcall(c, 0, 0);
}

// 0x54fc30 moves 30 lines a second on the simulation clock, from two screens below.
uint32_t roll_end_credits(Cpu& c)
{
    const uint32_t self = c.r[1], app = c.rd32(application);
    const double elapsed = credits_time(c.rd32(self + 0x9e), c.rd32(app + 0x38));
    credits_position = {c.rd32(self + 0xa2), (float)(elapsed * 30 / 1024 - 2.0 * c.rd32(app + 0x68))};
    call_guest(end_credits_update, {}, true);
    credits_position.reset();
    return ret_stdcall(c, 0, 0);
}

// 0x4c0090 rounds the position, stores it and moves the view when it changed.
uint32_t scroll_smoothly(Cpu& c)
{
    const uint32_t area = c.r[1], redraw = arg(c, 1);
    if (!credits_position || credits_position->area != area)
        return scroll_to;
    if (c.rdf32(area + scroll_position) != credits_position->line)
    {
        c.wrf32(area + scroll_position, credits_position->line);
        call_method(c, area, scroll_apply, {redraw});
    }
    return ret_stdcall(c, 0, 2);
}

void replace_method(Cpu& c, uint32_t slot, uint32_t original, const char* name, Native_function function)
{
    if (c.rd32(slot) != original)
        fatal("%s is not where this build expects it", name);
    c.wr32(slot, thunk_create(name, function));
}
}

void menu_install(Cpu& c)
{
    replace_method(c, briefing_init_slot, briefing_init, "Mission briefing: initialise", init_briefing);
    replace_method(c, main_menu_open_slot, main_menu_open, "Main menu: open", open_without_options<main_menu_open>);
    replace_method(c, pause_menu_open_slot, pause_menu_open, "Pause menu: open", open_without_options<pause_menu_open>);
    replace_method(c, credits_update_slot, credits_update, "Credits: update", roll_credits);
    replace_method(c, end_credits_update_slot, end_credits_update, "End credits: update", roll_end_credits);
    replace_method(c, scroll_to_slot, scroll_to, "Scroll area: position", scroll_smoothly);
}

// Rasterise in the original 32 x 32 sprite space. The guest draws a bright
// additive fill and a dark alpha blended outline at the very same hotspot.
std::vector<uint8_t> menu_pointer(bool outline)
{
    struct Point { float x, y; };
    constexpr Point arrow[] = {{1.5f, 1.5f}, {17, 11}, {10.5f, 12}, {15, 19}, {11, 21}, {7, 14}, {2, 19}};
    std::vector<uint8_t> pixels(pointer_side * pointer_side * 4);
    for (unsigned y = 0; y < pointer_side; ++y)
    {
        for (unsigned x = 0; x < pointer_side; ++x)
        {
            const float px = (x + .5f) * 32 / pointer_side, py = (y + .5f) * 32 / pointer_side;
            bool inside = false;
            float distance = 100;
            Point a = arrow[std::size(arrow) - 1];
            for (const Point b : arrow)
            {
                const float dx = b.x - a.x, dy = b.y - a.y;
                if ((a.y > py) != (b.y > py) && px < a.x + dx * (py - a.y) / dy)
                    inside = !inside;
                const float t = std::clamp(((px - a.x) * dx + (py - a.y) * dy) / (dx * dx + dy * dy), 0.f, 1.f);
                const float u = px - a.x - t * dx, v = py - a.y - t * dy;
                distance = std::min(distance, u * u + v * v);
                a = b;
            }
            auto* pixel = pixels.data() + 4 * (y * pointer_side + x);
            pixel[0] = pixel[1] = pixel[2] = outline ? 12 : (inside ? 255 : 0);
            pixel[3] = outline ? (distance < .49f ? 255 : 0) : 255;
        }
    }
    return pixels;
}
