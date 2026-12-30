#include "injury.h"
#include "imports.h"
#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace
{
constexpr uint32_t actor_table = 0x6558b8;
uint32_t update_actor;
constexpr uint32_t icon_slot = 0x659400 + 0x6c;
std::unordered_map<uint32_t, bool> enemy_icons;

// 541370 reads the class even when difficulty hides the marker. Its
// owner (+6e) is the parent of the Ground actor. Cache the class, never
// the component or a string pointer into a transient scene archive.
uint32_t classify(Cpu& c)
{
    const uint32_t icon = c.r[1], owner = c.rd32(icon + 0x6e);
    if (owner)
    {
        const auto name = guest_string(c.rd32(icon + 0x72), 64);
        const uint32_t node = c.rd32(owner + 8);
        if (node && !name.empty())
            enemy_icons[node] = !_stricmp(name.c_str(), "Icon_Enemy") || !_stricmp(name.c_str(), "Icon_Police") ||
                                !_stricmp(name.c_str(), "Icon_Target");
    }
    return 0x541370;
}

struct Injury
{
    uint32_t skeleton = 0;
    bool left = false, right = false, leg = false;
    bool falling = false;
};
std::unordered_map<uint32_t, Injury> injuries;

uint32_t method(Cpu& c, uint32_t object, uint32_t offset, std::initializer_list<uint32_t> args = {})
{
    c.r[1] = object;
    return call_guest(c.rd32(c.rd32(object) + offset), args, true);
}

bool unsupported(Cpu& c, const Injury& wound, uint32_t item)
{
    if (!item)
        return false;
    if (wound.right || wound.leg)
        return true;
    // A pistol can still be held in the right hand when the left is lost.
    const uint32_t type = method(c, item, 0x2c4);
    return type && method(c, type, 0x2e4) == 2;
}

// Only intercept an injured actor's requests to equip a new hand item.
// Pass drops, the death inventory handoff and other actors through.
uint32_t queue(Cpu& c)
{
    const uint32_t actor = c.r[1], action = arg(c, 0);
    const auto found = injuries.find(actor);
    if (found != injuries.end() && found->second.skeleton == c.rd32(actor + 0x6c) && c.rd32(actor + 0x574))
    {
        const Injury& wound = found->second;
        if (action == 11 || (action == 7 && (wound.left || wound.leg)))
            return ret_stdcall(c, 0, 2);
        if (action == 8 && arg(c, 1))
        {
            c.r[1] = c.rd32(c.rd32(0x6a6c5c) + 0x98);
            const uint32_t item = call_guest(0x422b00, {arg(c, 1)}, true);
            const bool block = unsupported(c, wound, item);
            c.r[1] = actor;
            if (block)
                return ret_stdcall(c, 0, 2);
        }
    }
    return 0x47f020;
}

// Keep the hip pair free for the floor and collision solver. Pull only the
// shoulder pair towards a seated pose. Do not create permanent pins, which
// would otherwise conflict with the carrier and persist into a save.
void support(Cpu& c, uint32_t skeleton)
{
    const uint32_t rig = c.rd32(skeleton + 0x264);
    const uint32_t solver = rig ? c.rd32(rig + 0x17f) : 0;
    if (!solver || c.rd32(solver + 0x28) != 16)
        return;
    const uint32_t points = c.rd32(solver + 0xf);
    if (!points)
        return;
    // The hips can roll sideways on a slope. Level both shoulders above
    // their midpoint and keep the natural shoulder width.
    const uint32_t hips = points + 5 * 0x34 + 0xc;
    const float dx = c.rdf32(hips + 0x34) - c.rdf32(hips);
    const float dz = c.rdf32(hips + 0x3c) - c.rdf32(hips + 8);
    const float width = std::max(1.f, std::sqrt(dx * dx + dz * dz));
    for (uint32_t i : {2u, 3u})
    {
        const uint32_t shoulder = points + i * 0x34;
        const float side = (i == 2 ? -18.f : 18.f) / width;
        for (uint32_t axis : {0u, 4u, 8u})
        {
            const float center = (c.rdf32(hips + axis) + c.rdf32(hips + 0x34 + axis)) * 0.5f;
            const float target = center + (axis == 4 ? 44.f : side * (axis == 0 ? dx : dz));
            const float delta = std::clamp((target - c.rdf32(shoulder + 0xc + axis)) * 0.75f, -12.f, 12.f);
            for (uint32_t sample : {0u, 0xcu, 0x18u})
            {
                const uint32_t value = shoulder + sample + axis;
                c.wrf32(value, c.rdf32(value) + delta);
            }
            const uint32_t velocity = shoulder + 0x24 + axis;
            c.wrf32(velocity, c.rdf32(velocity) * 0.25f);
        }
    }
}

uint32_t update(Cpu& c)
{
    const uint32_t actor = c.r[1];
    auto it = injuries.find(actor);
    if (it == injuries.end())
        return update_actor;
    Injury& wound = it->second;
    if (!wound.skeleton || !c.rd32(actor + 0x574) || c.rd32(actor + 0x6c) != wound.skeleton || c.rd32(actor + 0x762))
    {
        injuries.erase(it);
        return update_actor;
    }
    const uint32_t right = method(c, actor, 0x4d4), left = method(c, actor, 0x4d0);
    const bool drop = unsupported(c, wound, right);
    if (drop)
        method(c, actor, 0x460, {right});
    if (left && (wound.left || wound.leg))
        method(c, actor, 0x460, {left});
    if (wound.leg && !wound.falling && !drop && !left)
    {
        // The projectile handler starts this same solver. Never send the
        // InventoryOwnerDied message or change the script's life state.
        method(c, actor, 0x32c, {1, 1, 0});
        wound.falling = c.rd32(wound.skeleton + 0x264) != 0;
    }
    if (wound.falling)
        support(c, wound.skeleton);
    c.r[1] = actor;
    return update_actor;
}
}

void injury_install(Cpu& c)
{
    update_actor = c.rd32(actor_table + 0x154);
    if (c.rd32(actor_table + 0x43c) != 0x47f020 || c.rd32(icon_slot) != 0x541370)
        fatal("Limb damage: unexpected actor actions");
    c.wr32(icon_slot, thunk_create("Limb damage: actor class", classify));
    c.wr32(actor_table + 0x154, thunk_create("Limb damage: update", update));
    c.wr32(actor_table + 0x43c, thunk_create("Limb damage: equipment", queue));
}

void injury_scene(const std::string& name)
{
    if (name.ends_with("__main.zip"))
        enemy_icons.clear();
}

void injury_reset()
{
    injuries.clear();
}

bool injury_guard(Cpu& c, uint32_t actor)
{
    if (!actor || c.rd32(actor) != actor_table || !c.rd32(actor + 0x6c))
        return false;
    const uint32_t node = c.rd32(actor + 8);
    if (!node)
        return false;
    const auto icon = enemy_icons.find(c.rd32(node + 0x50));
    if (icon != enemy_icons.end())
        return icon->second;
    // Some scripted combatants have no map icon. Require a combat
    // role and a drawn weapon before accepting an unmarked actor.
    const uint32_t mode = c.rd32(actor + 0x6e6);
    if (mode != 1 && mode != 2)
        return false;
    const Cpu saved = c;
    const bool armed = method(c, actor, 0x4dc) != 0;
    c = saved;
    return armed;
}

void injury_hit(Cpu& c, uint32_t actor, bool leg, bool left)
{
    if (!injury_guard(c, actor) || !c.rd32(actor + 0x574))
        return;
    auto& wound = injuries[actor];
    wound.skeleton = c.rd32(actor + 0x6c);
    if (leg)
        wound.leg = true;
    else if (left)
        wound.left = true;
    else
        wound.right = true;
}
