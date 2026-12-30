#include "gauntlet.h"
#include "imports.h"
#include <array>
#include <bit>
#include <cmath>
#include <cstring>

namespace
{
constexpr uint32_t valley = 0x653920, gates = 0x653a18;
constexpr uint32_t statistics_message = 0x55c590;
struct Passage
{
    bool pending = false;
    uint32_t seconds = 0;
    std::array<uint32_t, 8> counters{};
    uint32_t saves = 0, remaining = 0;
    float health = 1;
    std::string outfit;
};
Passage passage;
uint32_t exiting = 0;
uint32_t carried_seconds = 0;
uint32_t arriving = 0;

uint32_t resolve(Cpu& c, uint32_t reference)
{
    c.r[1] = c.rd32(c.rd32(0x6a6c5c) + 0x98);
    return call_guest(0x422b00, {reference}, true);
}

// 0x5058b0 assembles a 56-byte result and sends MSG_SHOWSTATS synchronously.
// Accept only the packet from the Hidden Valley exit. Let the original
// statistics writer record this stage for progression without opening the UI.
uint32_t statistics(Cpu& c)
{
    const uint32_t screen = c.r[1], packet = arg(c, 1);
    if (uint16_t(arg(c, 0)) != c.rd16(screen + 0x1c6) || !packet)
        return statistics_message;
    if (!exiting)
    {
        if (carried_seconds && guest_string(packet, 8) == "C3-2b")
        {
            c.wr32(packet + 0x30, c.rd32(packet + 0x30) + carried_seconds);
            carried_seconds = 0;
        }
        return statistics_message;
    }
    if (guest_string(packet, 8) != "C3-2a")
        return statistics_message;

    for (unsigned i = 0; i < passage.counters.size(); ++i)
        passage.counters[i] = c.rd32(packet + 8 + 4 * i);
    passage.seconds = c.rd32(packet + 0x30);
    passage.saves = c.rd32(packet + 0x34);
    passage.remaining = c.rd32(exiting + 0x245);

    const uint32_t player = resolve(c, c.rd32(exiting + 0x94));
    const uint32_t skin = player ? c.rd32(player + 0x1148) : 0;
    if (skin)
        passage.outfit = guest_string(c.rd32(skin + 4), 80);
    if (player)
    {
        const float hp = std::bit_cast<float>(c.rd32(player + 0xd72));
        const float max_hp = std::bit_cast<float>(c.rd32(player + 0xd76));
        if (hp > 0 && hp < max_hp)
            passage.health = hp / max_hp;
    }

    std::memcpy(c.host(0x6b3418), c.host(packet), 0x38);
    c.r[1] = screen;
    call_guest(0x55c8a0, {0}, true);
    passage.pending = true;
    return ret_stdcall(c, 0, 2);
}

// Run the shipped controller first for inventory serialization, level unlocks
// and the map hand-off. Resume through its Continue action at the pass.
uint32_t finish_valley(Cpu& c)
{
    const uint32_t level = c.r[1];
    passage = {};
    exiting = level;
    const uint32_t result = call_guest(0x4faed0, {}, true);
    exiting = 0;
    if (passage.pending)
    {
        c.wr8(level + 0x25a, 0);
        c.r[1] = level;
        call_guest(0x505be0, {}, true);
        log_line("Gauntlet: continuing to At the Gates after %u seconds", passage.seconds);
    }
    return ret_stdcall(c, result, 0);
}

// Each scene has a separate geometry dictionary. Find the matching skin in
// the winter coat's group and let the second controller apply it normally.
uint32_t matching_skin(Cpu& c, uint32_t coat)
{
    if (passage.outfit.empty() || !passage.outfit.ends_with("_HMas"))
        return 0;
    const uint32_t winter = resolve(c, coat);
    const uint32_t node = winter ? c.rd32(winter + 8) : 0;
    const uint32_t parent = node ? c.rd32(node + 0x50) : 0;
    const uint32_t group = parent ? c.rd32(parent + 0x54) : 0;
    if (!group)
        return 0;
    for (uint32_t n = c.rd32(group + 0x50); n; n = c.rd32(n + 0x60))
    {
        const uint32_t model = c.rd32(n + 0x54);
        if (model && guest_string(c.rd32(model + 4), 80) == passage.outfit)
        {
            c.r[1] = c.rd32(c.rd32(0x6a6c5c) + 0x98);
            return call_guest(0x422ae0, {model}, true);
        }
    }
    return 0;
}

// 0x5193bc sends the health bar a percentage after damage. Carry the
// existing wound across the map boundary without playing a damage animation.
void restore_health(Cpu& c, uint32_t player)
{
    if (passage.health >= 1)
        return;
    const float max_hp = std::bit_cast<float>(c.rd32(player + 0xd76));
    c.wr32(player + 0xd72, std::bit_cast<uint32_t>(max_hp * passage.health));
    const uint32_t db = c.rd32(c.rd32(0x6a6c5c) + 0x98);
    c.r[1] = db;
    const uint32_t scene = call_guest(0x420a60, {}, true);
    c.push32(0);
    c.r[1] = scene;
    call_guest(c.rd32(c.rd32(scene) + 0x88), {0x684370, c.r[4]}, true);
    const uint32_t osd = c.pop32();
    if (osd)
    {
        c.r[1] = db;
        const uint32_t message = call_guest(0x41eed0, {0x68d84c, 0, 0x68d2cc, 0x1385}, true);
        c.r[1] = player;
        call_guest(c.rd32(c.rd32(player) + 0x11c), {osd, uint16_t(message), uint32_t(std::ceil(100 * passage.health))}, true);
    }
}

// Character initialization at 0x511970 assigns difficulty-dependent hit
// points after level initialization. Only change the incoming player's HP.
uint32_t spawn_player(Cpu& c)
{
    const uint32_t player = c.r[1];
    if (player != arriving)
        return 0x511970;
    arriving = 0;
    const uint32_t result = call_guest(0x511970, {}, true);
    restore_health(c, player);
    return ret_stdcall(c, result, 0);
}

// Loading a save restores native counters, but we cannot infer which run
// (or standalone Gates save) it came from. Never add an unrelated timer.
uint32_t load_gates(Cpu&)
{
    carried_seconds = 0;
    arriving = 0;
    passage = {};
    return 0x504f70;
}

uint32_t start_gates(Cpu& c)
{
    const uint32_t level = c.r[1];
    carried_seconds = 0;
    const uint32_t winter = c.rd32(level + 0x261);
    if (passage.pending)
    {
        if (const uint32_t skin = matching_skin(c, winter))
            c.wr32(level + 0x261, skin);
        c.r[1] = level;
    }
    const uint32_t result = call_guest(0x4fb100, {}, true);
    c.wr32(level + 0x261, winter);
    if (passage.pending)
    {
        passage.pending = false;
        const uint32_t player = resolve(c, c.rd32(level + 0x94));
        if (player)
        {
            carried_seconds = passage.seconds;
            arriving = player;
            constexpr unsigned fields[] = {0x208, 0x21c, 0x210, 0x20c, 0x218, 0x214};
            for (unsigned i = 0; i < std::size(fields); ++i)
                c.wr32(level + fields[i], passage.counters[2 + i]);
            c.wr32(level + 0x220, passage.counters[1]);
            c.wr32(player + 0x11c7, passage.counters[0]);
            c.wr32(level + 0x245, passage.remaining);
            c.wr32(level + 0x249, passage.saves);
            log_line("Gauntlet: carried forward mission counters and remaining saves");
        }
    }
    return ret_stdcall(c, result, 0);
}
}

void register_gauntlet()
{
    if (!game->options.hidden_valley_gauntlet)
        return;
    Cpu& c = game->c;
    if (c.rd32(gates + 0xc) != 0x504f70 || c.rd32(valley + 0xc4) != 0x4faed0 || c.rd32(gates + 0x6c) != 0x4fb100 ||
        c.rd32(0x65afcc) != statistics_message || c.rd32(0x690700) != 0x68aeec ||
        c.rd32(0x656c54) != 0x511970)
        fatal("Gauntlet: unexpected level controller or title table");
    // The localized AllLevels/Titles/C3-2 key is still in the game. The
    // following field is the original C3-2a scene path, which stays intact.
    c.wr32(0x690700, 0x68aeb4);
    c.wr32(valley + 0xc4, thunk_create("Gauntlet: valley exit", finish_valley));
    c.wr32(gates + 0xc, thunk_create("Gauntlet: load", load_gates));
    c.wr32(gates + 0x6c, thunk_create("Gauntlet: castle approach", start_gates));
    c.wr32(0x65afcc, thunk_create("Gauntlet: results", statistics));
    c.wr32(0x656c54, thunk_create("Gauntlet: health", spawn_player));
}
