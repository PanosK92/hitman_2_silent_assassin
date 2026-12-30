#include "imports.h"
#include "memory.h"

namespace
{
constexpr uint32_t show = 0x57a3a0, playing = 0x57a9a0, remove_text = 0x57b5b0;
uint32_t pending_dialog = 0;
const char* advice = nullptr;

// The Tool Shed introduces pickups, then the scarecrow gives the player
// something to practise on. Respect the lesson triggers and their order.
const char* follow_up(std::string_view path)
{
    if (game->options.training && path == "C0-1/Diana/Hitman/Training_Triggers/Laptop")
        return "/C0-1/Diana/Hitman/Training_advice/9";
    if (game->options.extended_training)
    {
        if (path == "C0-1/Diana/Hitman/Training_Triggers/The_Tool_Shed")
            return "/C0-1/Diana/Hitman/Training_advice/1";
        if (path == "C0-1/Diana/Hitman/Training_Triggers/Scare Crow")
            return "/C0-1/Diana/Hitman/Training_advice/2";
    }
    return nullptr;
}

// A script call has separate input and result stacks. Each slot holds a
// four-byte value and a type tag. ShowText accepts either a C string or
// a script String. IsShowingText always returns a Bool.
uint32_t slot(Cpu& c, uint32_t args, uint32_t offset)
{
    const uint32_t stack = c.rd32(args + offset);
    return c.rd32(c.rd32(stack)) + c.rd32(stack + 4) * 8;
}

uint32_t on_show(Cpu& c)
{
    const uint32_t self = c.r[1], args = arg(c, 0), cell = slot(c, args, 4);
    uint32_t name = c.rd8(cell + 4) == 3 ? c.rd32(cell) : 0;
    if (c.rd8(cell + 4) == 4)
    {
        name = c.rd32(cell);
        c.r[1] = name;
        name = call_guest(c.rd32(c.rd32(name) + 0x34), {}, true);
        c.r[1] = self;
    }
    const std::string path = name ? guest_string(name, 100) : "";
    advice = follow_up(path);
    pending_dialog = advice ? self : 0;
    return ret_stdcall(c, call_guest(show, {args}, true), 1);
}

uint32_t on_check(Cpu& c)
{
    const uint32_t self = c.r[1], args = arg(c, 0);
    const uint32_t result = call_guest(playing, {args}, true);
    if (pending_dialog == self)
    {
        const uint32_t cell = slot(c, args, 8);
        if (!c.rd32(cell))
        {
            // Continue only when the stock prompt naturally finishes. Its
            // script is still waiting here, so it cannot start the next tip
            // or interrupt the additional line. A skip calls RemoveText.
            pending_dialog = 0;
            static const uint32_t key = heap_alloc(64);
            guest_write_string(key, advice, 64);
            // Same voice, volume and timing arguments as ShowText at
            // 0x57a42c. The leading slash selects a voiced locale key.
            c.r[1] = self;
            call_guest(0x57abb0, {key, 1, 0, 0x42c80000, 0x40200000}, true);
            c.fpop();
            c.wr32(cell, 1);
        }
    }
    return ret_stdcall(c, result, 1);
}

uint32_t on_remove(Cpu& c)
{
    if (c.r[1] == pending_dialog)
        pending_dialog = 0;
    return remove_text;
}

uint32_t register_dialog(Cpu& c)
{
    const uint32_t result = call_guest(0x5791d0, {arg(c, 0)}, true);
    // Let the engine create its interface first. Only wrap the three
    // matching methods, leaving all other script callbacks intact.
    if (c.rd32(0x6b3b28) == show && c.rd32(0x6b3b40) == playing && c.rd32(0x6b3b34) == remove_text)
    {
        static const uint32_t start = thunk_create("Training ShowText", on_show);
        static const uint32_t check = thunk_create("Training IsShowingText", on_check);
        static const uint32_t stop = thunk_create("Training RemoveText", on_remove);
        c.wr32(0x6b3b28, start);
        c.wr32(0x6b3b40, check);
        c.wr32(0x6b3b34, stop);
    }
    return ret_stdcall(c, result, 1);
}
}

void training_install(Cpu& c)
{
    if (c.rd32(0x65baac) == 0x5791d0)
        c.wr32(0x65baac, thunk_create("Training registration", register_dialog));
}
