#include "bullets.h"
#include "imports.h"
#include <algorithm>
#include <bit>
#include <cmath>

namespace
{
// Resolve the weapon that emitted the shot, even if its owner has since
// equipped something else. Never apply firearm timing to bolts or throws.
float travel_speed(Cpu& c, uint32_t shot)
{
    const Cpu saved = c;
    c.r[1] = c.rd32(c.rd32(0x6a6c5c) + 0x98);
    const uint32_t weapon = call_guest(0x422b00, {c.rd32(shot + 0x30)}, true);
    c.r[1] = weapon;
    const uint32_t type = weapon ? call_guest(c.rd32(c.rd32(weapon) + 0x2c4), {}, true) : 0;
    c = saved;
    if (!type || !c.rd32(type + 4))
        return 0;
    const auto name = guest_string(c.rd32(type + 4), 80);
    float target = 0;
    if (name == "RifleShotgun" || name == "RifleFranchiSpas12" || name == "GunSawnOffShotgun")
        target = 360;
    else if (name.starts_with("Gun") || name.starts_with("SMG"))
    {
        const bool suppressed = name.ends_with("Silenced") || name == "SMGMP5SD6";
        target = suppressed ? 300.f : name.starts_with("SMG") ? 380.f : 340.f;
    }
    else if (name.starts_with("Rifle") && name.find("Cross") == std::string::npos)
        target = name.starts_with("RifleSniper") ? 820.f : 760.f;
    else
        return 0;
    const float original = c.rdf32(shot + 0x20);
    return std::max(original, target + 0.25f * (original - 60));
}

uint32_t update(Cpu& c)
{
    const uint32_t shot = c.r[1];
    const float speed = travel_speed(c, shot);
    if (!(speed > 0) || !std::isfinite(speed))
        return 0x486010;
    const float distance = speed * 100.f * c.rdf32(c.rd32(0x6a6c5c) + 0x40);
    if (!(distance > 0) || !std::isfinite(distance))
        return ret_stdcall(c, 0, 0);

    // Replace the original five metre head start and 100 ms batching.
    // Sweep the entire frame through the native penetration and hit code.
    c.wr32(shot + 0x51, 0);
    const bool hit = (call_guest(0x485e20, {std::bit_cast<uint32_t>(distance)}, true) & 255) != 0;
    c.r[1] = shot;
    if (hit || c.rdf32(shot + 0x24) > c.rdf32(shot + 0x28))
        call_guest(c.rd32(c.rd32(shot) + 0x204), {}, true);
    else
    {
        // Position the visible model exactly at the swept endpoint.
        const uint32_t point = c.r[4] -= 12;
        for (uint32_t i = 0; i < 12; i += 4)
            c.wr32(point + i, c.rd32(shot + 0x45 + i));
        call_guest(c.rd32(c.rd32(shot) + 0x74), {point}, true);
        c.r[4] += 12;
    }
    return ret_stdcall(c, 0, 0);
}
}

void bullets_install(Cpu& c)
{
    constexpr uint32_t slot = 0x649430 + 0x154;
    if (c.rd32(slot) != 0x486010)
        fatal("Unexpected bullet update");
    c.wr32(slot, thunk_create("Realistic bullet speed", update));
}
