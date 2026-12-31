#include "gear.h"
#include "imports.h"
#include "memory.h"
#include <cstring>

namespace
{
bool hospital = false;
PageFunction loadout, lookup, combat_type, wildcard, close_action;
struct Caption
{
    std::string original;
    uint32_t replacement;
    bool syringe;
};
std::vector<Caption> captions;

// Keep the scene dictionary names intact. The game finds the inventory model,
// pickup, save record and animation attachments by those names.
void add_captions(const char* original, const char* restored, bool syringe)
{
    const auto add = [=](std::string folder, const char* suffix = "")
    {
        const auto prefix = "AllLevels/Items/" + folder + "/";
        const auto path = prefix + restored + suffix;
        const uint32_t size = (uint32_t)path.size() + 1;
        const uint32_t address = heap_alloc(size);
        guest_write_string(address, path, size);
        captions.push_back({prefix + original + suffix, address, syringe});
    };
    add("ShortNames");
    add("LongNames");
    add("Details", "/Type");
    add("Details", "/FreeText/1");
    add("Details", "/FreeText//1"); // the caption reader appends its own separator
}

uint32_t item_text(Cpu& c, uint32_t pc)
{
    if (pc == 0x428ff0)
    {
        const char* path = (const char*)c.host(arg(c, 0));
        if (*path == '/')
            ++path;
        if (*path == 'A')
            for (const auto& caption : captions)
                if ((!caption.syringe || gear_syringe()) && caption.original == path)
                {
                    c.wr32(c.r[4] + 4, caption.replacement);
                    break;
                }
    }
    return lookup(c, pc);
}

// 504890 grants the fixed kit in every normal loadout. Add one inventory
// reference at the binoculars grant, after the wire. Leave carried items alone.
uint32_t grant(Cpu& c, uint32_t pc)
{
    if (pc == 0x506290 && c.rd32(c.r[4]) == 0x504901 && gear_syringe())
    {
        const uint32_t owner = c.r[1];
        if (!call_guest(0x5068c0, {0x68b6c4}, true))
        {
            c.r[1] = owner;
            call_guest(0x506290, {0x68b6c4}, true);
        }
        c.r[1] = owner;
    }
    return loadout(c, pc);
}

bool scalpel(Cpu& c, uint32_t name)
{
    return name && std::strcmp((const char*)c.host(name), "CloseCombatScalpel") == 0;
}

// Class 9 runs the close grapple (51b352) and its normal target checks.
// The actor still chooses Ub_Prepare_Injektion at 51d399. Limit the wildcard
// match to that call. No NPC Die_Poison clip ships, so keep their normal reaction.
uint32_t weapon_class(Cpu& c, uint32_t pc)
{
    if (pc == 0x473e20 && gear_syringe() && c.rd32(c.r[1] + 0xb8) == 8 && scalpel(c, c.rd32(c.r[1] + 4)))
        return ret_stdcall(c, 9, 0);
    return combat_type(c, pc);
}

uint32_t poison_action(Cpu& c, uint32_t pc)
{
    if (pc == 0x5ac950 && c.r[2] == 0x685ddc && c.rd32(c.r[4]) == 0x51d3a5 && gear_syringe() && scalpel(c, c.r[1]))
        return ret_stdcall(c, 0, 0);
    return wildcard(c, pc);
}

// 519cc9 prepares and 519e36 releases the close action. Use the three
// injection clips already resolved by the actor at 51f512..51f552. The
// action still validates angle, range, target and hit, including misses.
uint32_t injection(Cpu& c, uint32_t pc)
{
    if (pc == 0x5229f0 && gear_syringe())
    {
        const uint32_t caller = c.rd32(c.r[4]);
        if (caller == 0x519cce || caller == 0x519e3b)
        {
            const uint32_t actor = arg(c, 2), self = c.r[1];
            c.r[1] = actor;
            const uint32_t item = call_guest(c.rd32(c.rd32(actor) + 0x4d4), {}, true);
            c.r[1] = self;
            if (item && scalpel(c, c.rd32(item + 4)))
            {
                const bool prepare = caller == 0x519cce;
                const uint32_t animation = c.rd32(actor + (prepare ? 0xf0c : 0xf04));
                const uint32_t miss = c.rd32(actor + 0xf08);
                if (animation && miss)
                {
                    c.wr32(c.r[4] + (prepare ? 24 : 20), animation);
                    c.wr32(c.r[4] + 28, miss);
                }
            }
        }
    }
    return close_action(c, pc);
}
}

void gear_install(std::vector<PageFunction>& pages)
{
    if (game->options.restored_rosary)
        add_captions("CloseCombatFiberWire", "CloseCombatRosary", false);
    if (game->options.poison_syringe)
    {
        add_captions("CloseCombatScalpel", "CloseCombatSyringePoison", true);
        loadout = pages[0x506];
        combat_type = pages[0x473];
        close_action = pages[0x522];
        wildcard = pages[0x5ac];
        pages[0x506] = grant;
        pages[0x473] = weapon_class;
        pages[0x522] = injection;
        pages[0x5ac] = poison_action;
    }
    if (!captions.empty())
    {
        lookup = pages[0x428];
        pages[0x428] = item_text;
    }
}

void gear_scene(const std::string& archive)
{
    // Terminal Hospitality has a real scalpel pickup and a scripted check.
    if (archive.find("__main.zip") != std::string::npos)
        hospital = archive.find("c6-3__main.zip") != std::string::npos;
}

bool gear_syringe()
{
    return game->options.poison_syringe && !hospital;
}

bool gear_rosary_model(const std::string& name)
{
    return name == "rosary" || name == "rosary_handle" || name == "rosary_strand";
}

bool gear_model(const std::string& name)
{
    const auto& options = game->options;
    if (gear_rosary_model(name))
        return options.restored_rosary;
    if (name == "poison_syringe")
        return options.poison_syringe;
    if ((options.restored_rosary && (name == "wire_folded" || name == "wire_handle")) ||
        (options.poison_syringe && name == "scalpel"))
        return false;
    // Ordinary models stay resident so the live switch can enable them.
    return true;
}
