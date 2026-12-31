#include "disguises.h"
#include "imports.h"

namespace
{
constexpr uint32_t read_actor = 0x507e00;
constexpr uint32_t outfit = 0x746, stripped = 0x74a;
bool kirov = false;
uint32_t soldier_suit = 0, soldier_body = 0;

PageFunction script_page;
PageFunction sight_page, hearing_page, fuzzy_page;
constexpr uint32_t hitman_vtable = 0x656b08;
bool snow_mission = false;

// The scripts of Hidden Valley and At the Gates multiply how brightly guards
// see 47 by up to 25 and let some see 100 m. Every other mission keeps the
// multiplier at 1. ZLIST_CheckVisible holds 200 observers of 0x1b0 bytes at
// +0x6be: reference, range in cm, cosine of the half angle, multiplier.
void fair_night_vision(Cpu& c, uint32_t list)
{
    constexpr float longest_range = 5000;
    for (uint32_t i = 0; i < 200; ++i)
    {
        const uint32_t observer = list + 0x6be + i * 0x1b0;
        if (!c.rd32(observer))
            continue;
        if (c.rdf32(observer + 4) > longest_range)
            c.wrf32(observer + 4, longest_range);
        if (c.rdf32(observer + 0xc) > 1)
            c.wrf32(observer + 0xc, 1);
    }
}

uint32_t sight(Cpu& c, uint32_t pc)
{
    // Entry of CheckVisible_UpdatePairs. Checking on each update also covers
    // values set later by a script or restored by a save.
    if (pc == 0x48d2c0 && snow_mission && game->options.fair_night_vision)
        fair_night_vision(c, c.r[1]);
    // CheckVisible_UpdatePairs has just resolved this target. Use its
    // "hidden" path for 47 alone, including the ObjectNotVisible edge.
    // The shipped Invisible flag at 0x6aa05c would hide every target.
    if (pc == 0x48d584 && game->options.cheat_ignore_player && c.rd32(c.r[5]) == hitman_vtable)
    {
        c.wr8(c.r[4] + c.r[3] + 0x1f0, 0);
        pc = 0x48d59e;
    }
    return sight_page(c, pc);
}

uint32_t hearing(Cpu& c, uint32_t pc)
{
    // TrackLnkHM2_DispatchSoundEvents resolves the source before sending
    // each event. Advance to the next record without muting actual audio.
    if (pc == 0x508ca5 && game->options.cheat_ignore_player && c.r[0] && c.rd32(c.r[0]) == hitman_vtable)
        pc = 0x508eb7;
    return hearing_page(c, pc);
}

uint32_t evaluate(Cpu& c, uint32_t pc)
{
    // 0x571990 has converted all nine inputs. Supply a neutral decision
    // and six scores in its scratch space before EvaluateFuzzy can start
    // an attack thread. Keep the normal script output conversions.
    if (pc == 0x571b98 && game->options.cheat_ignore_player)
    {
        c.r[0] = c.r[4] + 0x10;
        for (uint32_t i = 0; i < 7; ++i)
            c.wr32(c.r[0] + i * 4, 0);
        pc = 0x571bb2;
    }
    return fuzzy_page(c, pc);
}

// Actor_EvaluateFuzzy (0x571ca0) keeps its nine script inputs in EBP
// and its mode, player and output in the actor's +0x6ca block (ESI).
bool passing_guard(Cpu& c)
{
    const uint32_t state = c.r[6], inputs = c.r[5];
    if (c.rd32(state + 0x1c) != 2 || !c.rd32(inputs) || c.rdf32(inputs + 0x1c) > 0)
        return false;
    const uint32_t player = c.rd32(state + 0x28);
    const uint32_t flags = c.rd32(player + 0x440);
    if (!(flags & 0x1d) || (flags & ~0x7du) || (c.rd8(player + 0xb61) & 0x20) ||
        c.rd8(player + 0xc95) || c.rd8(player + 0x1163) || c.rd32(player + 0x113a))
        return false;
    // Respect recent running, sneaking, dragging, illegal actions and full
    // trespass. Do not clear any of the player's actual suspicion channels.
    const uint32_t fuzzy = c.rd32(player + 0x125f);
    for (uint32_t channel : {1u, 2u, 4u, 5u, 7u})
        if (c.rdf32(fuzzy + 4 * channel) > 0)
            return false;
    if (c.rdf32(fuzzy + 12) >= 1)
        return false;
    auto root = [&](uint32_t actor) { return c.rd32(c.rd32(actor + 8) + 0x50); };
    const uint32_t a = root(c.r[1]), b = root(player);
    if (!a || !b)
        return false;
    float distance_squared = 0;
    for (uint32_t axis : {36u, 40u, 44u})
    {
        const float delta = c.rdf32(a + axis) - c.rdf32(b + axis);
        distance_squared += delta * delta;
    }
    return distance_squared <= 500 * 500;
}

uint32_t guard_response(Cpu& c, uint32_t pc)
{
    if (pc == 0x43cfb0)
    {
        const uint32_t caller = c.rd32(c.r[4]);
        const bool recognized = caller == 0x57282f && arg(c, 0) == 0x693ec4;
        const bool angry = caller == 0x572c8d && arg(c, 0) == 0x693eb4;
        if ((recognized || angry) && passing_guard(c))
        {
            // Dispatch the game's own Thread_ExamineHitman with its matching
            // decision. Keep warnings, the suspicion meter and sight intact.
            c.wr32(c.r[4] + 4, 0x693ed8);
            c.wr32(c.r[6] + 0x30, 2);
        }
    }
    return script_page(c, pc);
}

// Kirov uses two different bodyguard suits. Look up the first in the same
// wardrobe as the second. Scene references change on each load.
uint32_t matching_suit(Cpu& c, uint32_t reference)
{
    const uint32_t db = c.rd32(c.rd32(0x6a6c5c) + 0x98);
    c.r[1] = db;
    const uint32_t suit = call_guest(0x422b00, {reference}, true);
    if (!suit || guest_string(c.rd32(suit + 4), 64) != "BodyguardMafiaRussian_02_HMas")
        return 0;
    const uint32_t node = c.rd32(suit + 8);
    const uint32_t parent = node ? c.rd32(node + 0x50) : 0;
    const uint32_t group = parent ? c.rd32(parent + 0x54) : 0;
    if (group)
        for (uint32_t n = c.rd32(group + 0x50); n; n = c.rd32(n + 0x60))
        {
            const uint32_t model = c.rd32(n + 0x54);
            if (model && guest_string(c.rd32(model + 4), 64) == "BodyguardMafiaRussian_01_HMas")
            {
                c.r[1] = db;
                return call_guest(0x422ae0, {model}, true);
            }
        }
    return 0;
}

// 0x507e00 reads the two optional outfit references following the actor.
// Leave the native Take Clothes action, alarms and model swap in charge.
uint32_t load_actor(Cpu& c)
{
    if (!kirov)
        return read_actor;
    const uint32_t actor = c.r[1];
    const uint32_t result = call_guest(read_actor, {arg(c, 0)}, true);
    const auto model = guest_string(c.rd32(actor + 0x58), 64);
    const uint32_t suit = c.rd32(actor + outfit), body = c.rd32(actor + stripped);
    if (model == "SoldierRussian_01")
    {
        if (suit && body)
        {
            soldier_suit = suit;
            soldier_body = body;
        }
        else if (!suit && !body && soldier_suit && soldier_body)
        {
            c.wr32(actor + outfit, soldier_suit);
            c.wr32(actor + stripped, soldier_body);
        }
    }
    else if (model == "BodyguardMafiaRussian_01" && suit && body)
    {
        if (const uint32_t match = matching_suit(c, suit))
            c.wr32(actor + outfit, match);
    }
    return ret_stdcall(c, result, 1);
}
}

void disguises_scene(const std::string& archive)
{
    if (archive.ends_with("__main.zip"))
    {
        kirov = archive.ends_with("c2-2__main.zip");
        snow_mission = archive.ends_with("c3-2a__main.zip") || archive.ends_with("c3-2b__main.zip");
        soldier_suit = soldier_body = 0;
    }
}

void register_disguises(std::vector<PageFunction>& pages)
{
    sight_page = pages[0x48d];
    pages[0x48d] = sight;
    hearing_page = pages[0x508];
    pages[0x508] = hearing;
    fuzzy_page = pages[0x571];
    pages[0x571] = evaluate;
    if (game->options.restrained_guard_response)
    {
        script_page = pages[0x43c];
        pages[0x43c] = guard_response;
    }
    if (!game->options.restored_disguises)
        return;
    Cpu& c = game->c;
    if (c.rd32(0x655a70) != read_actor)
        fatal("Restored disguises: unexpected actor reader");
    c.wr32(0x655a70, thunk_create("Restored disguises: outfit links", load_actor));
}
