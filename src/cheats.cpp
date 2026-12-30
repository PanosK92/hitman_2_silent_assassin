#include "cheats.h"
#include "camera.h"
#include "wheel.h"
#include <string_view>

void Options::set_cheats(const Settings& settings)
{
    cheat_finish_mission = settings["cheat_finish_mission"] == "true";
    cheat_all_weapons = settings["cheat_all_weapons"] == "true";
    cheat_infinite_ammo = settings["cheat_infinite_ammo"] == "true";
    cheat_no_reload = settings["cheat_no_reload"] == "true";
    cheat_infinite_health = settings["cheat_infinite_health"] == "true";
    cheat_ignore_player = settings["cheat_ignore_player"] == "true";
    cheat_silent_steps = settings["cheat_silent_steps"] == "true";
    cheat_double_speed = settings["cheat_double_speed"] == "true";
    cheat_noclip = settings["cheat_noclip"] == "true";
}

namespace
{
bool granted = false;

uint32_t method(Cpu& c, uint32_t object, uint32_t slot, std::initializer_list<uint32_t> args = {})
{
    c.r[1] = object;
    return call_guest(c.rd32(c.rd32(object) + slot), args, true);
}

uint32_t resolve(Cpu& c, uint32_t db, uint32_t ref)
{
    c.r[1] = db;
    return call_guest(0x422b00, {ref}, true);
}

// Follow the original GiveAll walk (49c390) but only visit weapon templates.
// The unfiltered 49c4b0 also gives mission keys, disguises and scripted items.
unsigned grant_group(Cpu& c, uint32_t level, uint32_t group)
{
    unsigned weapons = 0;
    for (uint32_t node = c.rd32(group + 0x50); node; node = c.rd32(node + 0x60))
    {
        c.r[1] = node;
        if (!call_guest(0x4279c0, {}, true))
            break;
        const uint32_t object = c.rd32(node + 0x54);
        c.r[1] = node;
        if (!(call_guest(0x5bc820, {0x1007d4}, true) & 0xff))
        {
            c.r[1] = node;
            if (call_guest(0x5bc820, {0x100001}, true) & 0xff)
                weapons += grant_group(c, level, object);
            continue;
        }
        const uint32_t name = c.rd32(object + 4);
        if (!name)
            continue;
        const std::string_view type((const char*)c.host(name));
        if (type.find("FakeAmmo") != type.npos || type.find("_PICKUP") != type.npos)
            continue;
        // LevelControl's normal loadout grant checks ownership, creates the
        // correct item and supplies the weapon's own ammunition type.
        c.r[1] = level;
        if (call_guest(0x506290, {name}, true))
            ++weapons;
    }
    return weapons;
}

void give_weapons(Cpu& c, uint32_t db, uint32_t level)
{
    c.r[1] = db;
    const uint32_t scene = call_guest(0x420a60, {}, true);
    if (!scene)
        return;
    c.push32(0);
    method(c, scene, 0x88, {0x6874b0, c.r[4]}); // WeaponsGroup
    const uint32_t ref = c.rd32(c.r[4]);
    c.r[4] += 4;
    const uint32_t group = resolve(c, db, ref);
    if (!group)
        return;
    granted = true;
    const unsigned weapons = grant_group(c, level, group);
    log_line("Cheats: %u weapon templates in the player's inventory", weapons);
}

void fill_clip(Cpu& c, uint32_t weapon)
{
    if (!weapon || !(method(c, weapon, 0x1cc, {0x1007d2}) & 0xff))
        return;
    const uint32_t capacity = method(c, weapon, 0x340);
    if (capacity && capacity != 0xffffffff && method(c, weapon, 0x338) < capacity)
        method(c, weapon, 0x33c, {capacity});
}
}

void cheats_scene(const std::string& archive)
{
    if (archive.find("__main.zip") != std::string::npos)
        granted = false;
}

void cheats_update(Cpu& c, uint32_t level)
{
    const auto& options = game->options;
    const uint32_t db = c.rd32(c.rd32(0x6a6c5c) + 0x98);
    // Only override original flags while active. Restore their pre-cheat
    // values on the game thread when switching off, including live edits.
    static bool health = false, ammo = false;
    static uint32_t original_health;
    static uint8_t original_ammo;
    if (options.cheat_infinite_health || camera_flight_protected())
    {
        if (!health)
            original_health = c.rd32(0x6a960c);
        c.wrf32(0x6a960c, 1.f); // 519390, GodMode
        health = true;
    }
    else if (health)
    {
        c.wr32(0x6a960c, original_health);
        health = false;
    }
    if (options.cheat_infinite_ammo)
    {
        if (!ammo)
            original_ammo = c.rd8(db + 0xb98);
        c.wr8(db + 0xb98, 1); // 47ff40, InfAmmo
        ammo = true;
    }
    else if (ammo)
    {
        c.wr8(db + 0xb98, original_ammo);
        ammo = false;
    }

    const bool all = options.cheat_all_weapons;
    if (!all)
        granted = false;
    const bool grant = all && !granted;
    const bool refill = options.cheat_no_reload;
    if ((!grant && !refill) || c.rd8(db + 0xb9c) || c.rd8(level + 0x255) || wheel_open())
        return;

    const Cpu saved = c;
    const uint32_t player = resolve(c, db, c.rd32(level + 0x94));
    if (player && c.rd32(player) == 0x656b08)
    {
        if (grant)
            give_weapons(c, db, level);
        if (refill)
        {
            fill_clip(c, method(c, player, 0x4dc));
            fill_clip(c, method(c, player, 0x4d8));
        }
    }
    c = saved;
}
