#include "finish.h"
#include "cheats.h"
#include "host.h"
#include "wheel.h"
#include <windows.h>

namespace
{
PageFunction level_page;

// 0x505250 is the level controller's input tick, including the three
// missions with custom updates that call the base implementation.
uint32_t level_input(Cpu& c, uint32_t pc)
{
    if (pc != 0x505250)
        return level_page(c, pc);

    const uint32_t level = c.r[1];
    cheats_update(c, level);

    // Sample even while disabled or paused so a held key can't cross into
    // gameplay. Require a release in each newly loaded controller.
    static uint32_t previous_level = 0;
    static bool held = false;
    const bool down = host_virtual_key_down(VK_F8);
    const bool pressed = down && !held && previous_level == level;
    previous_level = level;
    held = down;
    if (!pressed || !game->options.cheat_finish_mission)
        return level_page(c, pc);

    // The retail controller tables from C1-1 through C8-1 exclude the
    // tutorial and hub. Check the pause bit, pending load, failure, menus,
    // map, results and inventory flags used by 0x505250 and 0x505d60.
    const uint32_t table = c.rd32(level);
    const uint32_t db = c.rd32(c.rd32(0x6a6c5c) + 0x98);
    if (table < 0x6531c8 || table > 0x654900 || c.rd8(db + 0xb9c) ||
        c.rd32(level + 0x255) || c.rd8(level + 0x259) || c.rd16(level + 0x25a) || wheel_open())
        return level_page(c, pc);

    c.r[1] = db;
    const uint32_t player = call_guest(0x422b00, {c.rd32(level + 0x94)}, true);
    c.r[1] = level;
    if (!player || c.rdf32(player + 0xd72) <= 0)
        return level_page(c, pc);

    // Tail-call the mission's own success handler like the +0x7a message
    // at 0x5049b5. This also honors the Gauntlet hand-off and the finale.
    log_line("Cheats: finishing mission (controller 0x%x)", table);
    return c.rd32(table + 0xc4);
}
}

void register_finish(std::vector<PageFunction>& pages)
{
    level_page = pages[0x505];
    pages[0x505] = level_input;
}
