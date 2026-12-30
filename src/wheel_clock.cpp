#include "wheel_clock.h"
#include "wheel.h"
#include "imports.h"

namespace
{
PageFunction pause_page;

// 0x41b890 PauseScene freezes the entire world. Only the inventory's open
// call at 0x5394e7 trades this for slow motion. Leave every other pause alone.
uint32_t inventory_pause(Cpu& c, uint32_t pc)
{
    if (pc == 0x41b890 && c.rd32(c.r[4]) == 0x5394ec)
        return ret_stdcall(c, 0, 1);
    return pause_page(c, pc);
}

// 0x4169c0 advances the scene in 1/1024 s ticks. Let the stock timer handle
// pause, time scaling and clock resets. Keep the UI clock (+0x28) untouched.
uint32_t scene_clock(Cpu& c)
{
    const uint32_t system = c.r[1];
    call_guest(0x4169c0, {}, true);
    static uint32_t remainder = 0;
    const uint32_t elapsed = c.rd32(system + 0x38) - c.rd32(system + 0x3c);
    if (!wheel_open() || elapsed > 1024)
        remainder = 0;
    else if (elapsed)
    {
        // Carry fractional ticks across frames. Account for withheld time
        // in the engine's pause offset so closing never causes a catch-up step.
        const uint32_t step = (elapsed + remainder) / 5;
        remainder = (elapsed + remainder) % 5;
        c.wr32(system + 0x44, c.rd32(system + 0x44) - (elapsed - step));
        c.wr32(system + 0x38, c.rd32(system + 0x3c) + step);
        c.wrf32(system + 0x40, step / 1024.0f);
    }
    return ret_stdcall(c, c.r[0], 0);
}
}

void wheel_clock_install(Cpu& c, std::vector<PageFunction>& pages)
{
    constexpr uint32_t clock_slot = 0x639f48;
    if (c.rd32(clock_slot) != 0x4169c0)
        fatal("Unexpected scene timer in the inventory clock hook");
    pause_page = pages[0x41b];
    pages[0x41b] = inventory_pause;
    c.wr32(clock_slot, thunk_create("Inventory: scene clock", scene_clock));
}
