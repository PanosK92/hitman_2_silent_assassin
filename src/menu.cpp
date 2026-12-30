#include "menu.h"
#include "imports.h"
#include "memory.h"
#include <algorithm>
#include <array>
#include <bit>
#include <string>
#include <vector>

// The launcher holds every option, so the main menu and the pause menu go without their Options entry.

namespace
{
constexpr uint32_t application = 0x006a6c5c, reference_of = 0x00422ae0;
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
    remove_entry(c, c.rd32(self + 0x6e), "3Options");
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
    replace_method(c, main_menu_open_slot, main_menu_open, "Main menu: open", open_without_options<main_menu_open>);
    replace_method(c, pause_menu_open_slot, pause_menu_open, "Pause menu: open", open_without_options<pause_menu_open>);
}
