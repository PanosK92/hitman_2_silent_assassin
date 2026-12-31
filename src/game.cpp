#include "files.h"
#include "game.h"
#include "gpu.h"
#include "release.h"
#include "impacts.h"
#include "camera.h"
#include "animations.h"
#include "gauntlet.h"
#include "finish.h"
#include "gear.h"
#include "disguises.h"
#include "injury.h"
#include "bullets.h"
#include "imports.h"
#include "memory.h"
#include "menu.h"
#include "seh.h"
#include "textures.h"
#include "threads.h"
#include "uncensored.h"
#include "wheel_clock.h"
#include "x86_ops.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <cctype>
#include <cstdarg>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <windows.h>

// The translator writes one table per module; the names carry the module's suffix.
#define TRANSLATED_MODULE(suffix) \
    extern const uint64_t code_fnv_##suffix; \
    extern const uint32_t code_base_##suffix; \
    extern const uint32_t code_pages_##suffix; \
    void register_pages_##suffix(PageFunction* table);
TRANSLATED_MODULE(hitman2)
TRANSLATED_MODULE(render_d3d)
TRANSLATED_MODULE(jpegdll)
TRANSLATED_MODULE(p5dll)
#undef TRANSLATED_MODULE

uint32_t audio_stream_page(Cpu& c, uint32_t pc);
uint32_t audio_residue_page(Cpu& c, uint32_t pc);
uint32_t navigation_page(Cpu& c, uint32_t pc);
uint32_t route_page(Cpu& c, uint32_t pc);
uint32_t render_page_b(Cpu& c, uint32_t pc);
uint32_t render_sort_links(Cpu& c, uint32_t pc);
uint32_t render_basis_page(Cpu& c, uint32_t pc);
uint32_t render_points(Cpu& c, uint32_t pc);
uint32_t render_billboards(Cpu& c, uint32_t pc);
uint32_t render_quad_indices(Cpu& c, uint32_t pc);
uint32_t render_vertex_lighting(Cpu& c, uint32_t pc);
uint32_t render_first_morph(Cpu& c, uint32_t pc);

Game* game = nullptr;

uint32_t page_00422000(Cpu& c, uint32_t pc);
uint32_t page_00426000(Cpu& c, uint32_t pc);
uint32_t page_005b0000(Cpu& c, uint32_t pc);

// Resolve a local object reference (0x422b00 -> 0x426bf0 -> 0x426b80 -> 0x5b2890).
// Retain the stack scratch bytes and use the original final test for flags.
static uint32_t local_reference(Cpu& c, uint32_t pc)
{
    if (pc != 0x422b00)
        return page_00422000(c, pc);
    c.r[1] = c.rd32(c.r[1] + 4);
    const uint32_t sp = c.r[4], id = c.rd32(sp + 4);
    if (!(id & 0x40000000))
        return 0x426bf0;
    const uint32_t table = c.rd32(c.r[1] + 0x14);
    const uint32_t record = c.rd32(table + 4) + (id & 0x3fffffff);
    c.wr32(sp - 4, id);
    c.wr32(sp - 8, 0x426bfa);
    c.wr32(sp - 12, c.r[6]);
    c.wr32(sp - 16, c.r[7]);
    c.wr32(sp - 20, 0x426ba3);
    c.r[1] = c.rd32(record + 0x3c);
    c.r[0] = c.r[1] & 0x04000000 ? 0 : record;
    return page_00426000(c, 0x426bfa);
}

// 0x5b08a0 calls the iterator through virtual slot 0x54. Only combine
// ordinary entries inside a block, leaving block changes and ends intact.
static uint32_t next_reference(Cpu& c, uint32_t pc)
{
    if (pc != 0x5b08a0 || c.rd32(c.rd32(c.r[1]) + 0x54) != 0x5b08c0)
        return page_005b0000(c, pc);
    const uint32_t sp = c.r[4], iter = c.rd32(sp + 4);
    const uint32_t block = c.rd32(iter), slot = c.rd32(iter + 4);
    if (!block || slot == c.rd32(c.r[1] + 0x10) || slot == c.rd32(c.rd32(c.r[1] + 8) + 8))
        return page_005b0000(c, pc);
    c.wr32(sp - 4, iter);
    c.wr32(sp - 8, 0x5b08aa);
    c.wr32(sp - 12, c.r[6]);
    c.wr32(sp - 16, c.r[7]);
    c.r[2] = iter;
    c.r[1] = c.rd32(c.r[1] + 0x18) + slot;
    c.r[0] = block + slot * 4 + 0x10;
    c.wr32(iter + 4, c.r[1]);
    return page_005b0000(c, 0x5b08aa);
}

namespace
{
struct Translation
{
    const char* name;
    uint32_t base; // where the translator placed it
    const uint64_t& code_fnv;
    const uint32_t& code_base;
    void (*register_pages)(PageFunction*);
};

const Translation translations[] =
{
    {"hitman2.exe", 0x00400000, code_fnv_hitman2, code_base_hitman2, register_pages_hitman2},
    {"renderd3d.dll", 0x10000000, code_fnv_render_d3d, code_base_render_d3d, register_pages_render_d3d},
    {"jpegdll.dll", 0x11000000, code_fnv_jpegdll, code_base_jpegdll, register_pages_jpegdll},
    {"p5dll.dll", 0x12000000, code_fnv_p5dll, code_base_p5dll, register_pages_p5dll},
};

// Translated page functions for the whole guest address space, by page number.
std::vector<PageFunction> page_table(1u << 20, nullptr);
std::vector<std::unique_ptr<Module>> modules;
uint32_t guest_return = 0;

std::string lower(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char ch) { return (char)std::tolower(ch); });
    return text;
}

// "C:\HITMAN2\RenderD3D" and "renderd3d.dll" name the same module.
std::string module_key(const std::string& name)
{
    std::string key = lower(name);
    const size_t slash = key.find_last_of("\\/");
    if (slash != std::string::npos)
        key = key.substr(slash + 1);
    if (key.find('.') == std::string::npos)
        key += ".dll";
    return key;
}
}

void log_line(const char* format, ...)
{
    if (!game || !game->log)
        return;
    static std::mutex lock;
    std::lock_guard<std::mutex> hold(lock);
    va_list arguments;
    va_start(arguments, format);
    std::vfprintf(game->log, format, arguments);
    va_end(arguments);
    std::fputc('\n', game->log);
    std::fflush(game->log);
}

void fatal(const char* format, ...)
{
    char text[1024];
    va_list arguments;
    va_start(arguments, format);
    std::vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    if (game)
        log_line("FATAL: %s (thread 0x%x, block 0x%08x, last native %s)", text, thread_current_id(), current_cpu().eip, game->last_native_name);
    throw std::runtime_error(text);
}

std::string guest_string(uint32_t address, size_t limit)
{
    std::string text;
    if (!address)
        return text;
    for (size_t i = 0; i < limit; ++i)
    {
        const char ch = (char)game->c.rd8(address + (uint32_t)i);
        if (!ch)
            break;
        text.push_back(ch);
    }
    return text;
}

void guest_write_string(uint32_t address, const std::string& text, uint32_t capacity)
{
    if (!capacity)
        return;
    const size_t n = std::min<size_t>(text.size(), capacity - 1);
    std::memcpy(game->c.host(address), text.data(), n);
    game->c.wr8(address + (uint32_t)n, 0);
}

static __forceinline uint32_t dispatch(Cpu& c, uint32_t pc, uint32_t& blocks_left)
{
    c.eip = pc;
    if (!--blocks_left)
        guest_lock_poll();
    if (pc - thunk_base < thunk_capacity)
    {
        game->last_native_pc = pc;
        game->last_native_name = thunk_name(pc);
        if (Native_function f = thunk_function(pc))
            return f(c);
        fatal("Jump to an unassigned native thunk 0x%08x", pc);
    }
    if (PageFunction page = page_table[pc >> 12])
        return page(c, pc);
    return c.untranslated(pc);
}

uint32_t call_guest(uint32_t function, std::initializer_list<uint32_t> args, bool stdcall)
{
    Cpu& c = current_cpu();
    const uint32_t saved_esp = c.r[4];
    for (auto it = std::rbegin(args); it != std::rend(args); ++it)
        c.push32(*it);
    c.push32(guest_return);
    uint32_t& blocks_left = guest_dispatch_budget();
    uint32_t pc = function;
    while (pc != guest_return)
        pc = dispatch(c, pc, blocks_left);
    if (!stdcall)
        c.r[4] += 4 * (uint32_t)args.size();
    if (c.r[4] != saved_esp)
        fatal("Guest function 0x%08x left the stack unbalanced (%d bytes)", function, (int)(c.r[4] - saved_esp));
    return c.r[0];
}

void x86_divide_error(Cpu& c, uint32_t pc)
{
    fatal("Divide error at 0x%08x (eax=%08x edx=%08x)", pc, c.r[0], c.r[2]);
}

// A Pentium III, the fastest processor the game's own checks know: MMX and SSE, no 3DNow!.
void x86_cpuid(Cpu& c)
{
    if (c.r[0] == 0)
    {
        c.r[0] = 2;
        c.r[3] = 0x756e6547;
        c.r[2] = 0x49656e69;
        c.r[1] = 0x6c65746e;
        return;
    }
    if (c.r[0] != 1)
    {
        c.r[0] = c.r[1] = c.r[2] = c.r[3] = 0;
        return;
    }
    c.r[0] = 0x068a;
    c.r[3] = 0;
    c.r[1] = 0;
    c.r[2] = (1u << 0) | (1u << 4) | (1u << 8) | (1u << 15) | (1u << 23) | (1u << 24) | (1u << 25);
}

void x86_rdtsc(Cpu& c)
{
    const uint64_t t = SDL_GetPerformanceCounter();
    c.r[0] = (uint32_t)t;
    c.r[2] = (uint32_t)(t >> 32);
}

uint32_t Cpu::unsupported(uint32_t pc, const char* instruction)
{
    fatal("Instruction '%s' at 0x%08x is not translated", instruction, pc);
}

uint32_t Cpu::stop(uint32_t pc, const char* instruction)
{
    fatal("The game reached '%s' at 0x%08x", instruction, pc);
}

// A code address the translator did not reach; it is added to the package's missing_seeds.txt for the next build.
uint32_t Cpu::untranslated(uint32_t pc)
{
    if (game && module_at(pc))
    {
        if (std::FILE* file = _wfopen((game->cache / "missing_seeds.txt").c_str(), L"a"))
        {
            std::fprintf(file, "%08x\n", pc);
            std::fclose(file);
        }
    }
    fatal("Untranslated code at 0x%08x (returning to 0x%08x)", pc, rd32(r[4]));
}

namespace
{
uint64_t fnv(const uint8_t* data, size_t size)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < size; ++i)
        h = (h ^ data[i]) * 0x100000001b3ull;
    return h;
}

template<typename T> T field(const std::vector<uint8_t>& data, size_t offset)
{
    if (offset + sizeof(T) > data.size())
        fatal("A game module is truncated");
    T value;
    std::memcpy(&value, data.data() + offset, sizeof(T));
    return value;
}

void relocate(Cpu& c, uint32_t base, uint32_t table, uint32_t size, uint32_t delta)
{
    const uint32_t end = table + size;
    while (table < end)
    {
        const uint32_t page = c.rd32(table), length = c.rd32(table + 4);
        if (length < 8)
            break;
        for (uint32_t at = table + 8; at < table + length; at += 2)
        {
            const uint16_t entry = c.rd16(at);
            if (entry >> 12 == 3)
            {
                const uint32_t target = base + page + (entry & 0xfff);
                c.wr32(target, c.rd32(target) + delta);
            }
        }
        table += length;
    }
}

// Points the module's import address table at other translated modules or at native functions.
void link_imports(const Module& module, uint32_t import_rva)
{
    Cpu& c = game->c;
    const uint32_t base = module.base;
    for (uint32_t descriptor = base + import_rva; c.rd32(descriptor + 12); descriptor += 20)
    {
        const std::string dll = guest_string(base + c.rd32(descriptor + 12));
        const Module* provider = module_find(dll);
        uint32_t names = base + (c.rd32(descriptor) ? c.rd32(descriptor) : c.rd32(descriptor + 16));
        uint32_t slots = base + c.rd32(descriptor + 16);
        for (; c.rd32(names); names += 4, slots += 4)
        {
            const uint32_t entry = c.rd32(names);
            const std::string name = entry & 0x80000000u ? "#" + std::to_string(entry & 0xffff) : guest_string(base + entry + 2);
            uint32_t target = 0;
            if (provider)
            {
                target = module_export(*provider, name);
                if (!target)
                    fatal("%s imports %s, which %s does not export", module.name.c_str(), name.c_str(), dll.c_str());
            }
            else
                target = import_address(dll, name);
            c.wr32(slots, target);
        }
    }
}

// The unpacked program has no import directory; the unpacker's list names each slot as "address dll function".
void link_listed_imports(const std::filesystem::path& path)
{
    std::ifstream file(path);
    if (!file)
        fatal("Cannot open %s", path.u8string().c_str());
    std::string slot, dll, name;
    while (file >> slot >> dll >> name)
        game->c.wr32((uint32_t)std::stoul(slot, nullptr, 16), import_address(dll, name));
}

// Maps a module where the translator placed it and checks that its code is exactly what was translated.
Module* map_module(const Translation& translation, const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
        fatal("Cannot open %s", path.u8string().c_str());
    const std::vector<uint8_t> data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const uint32_t pe = field<uint32_t>(data, 0x3c);
    if (field<uint32_t>(data, pe) != 0x00004550 || field<uint16_t>(data, pe + 4) != 0x014c)
        fatal("%s is not a 32-bit x86 Windows module", path.u8string().c_str());
    const uint16_t sections = field<uint16_t>(data, pe + 6);
    const uint16_t optional = field<uint16_t>(data, pe + 20);
    const uint32_t preferred = field<uint32_t>(data, pe + 52);
    const uint32_t headers = field<uint32_t>(data, pe + 84);

    auto module = std::make_unique<Module>();
    module->name = translation.name;
    module->base = translation.base;
    module->size = field<uint32_t>(data, pe + 80);
    module->entry = translation.base + field<uint32_t>(data, pe + 40);
    module->code_base = translation.code_base;
    module->is_dll = (field<uint16_t>(data, pe + 22) & 0x2000) != 0;

    Cpu& c = game->c;
    if (module->base >= arena_base && !region_reserve(module->size, module->base))
        fatal("The address of %s is already taken", translation.name);
    memory_commit(module->base, module->size);
    std::memcpy(c.host(module->base), data.data(), std::min<size_t>(headers, data.size()));
    uint32_t code_size = 0;
    for (uint16_t i = 0; i < sections; ++i)
    {
        const size_t header = pe + 24 + optional + i * 40u;
        const uint32_t virtual_size = field<uint32_t>(data, header + 8);
        const uint32_t address = field<uint32_t>(data, header + 12);
        const uint32_t copy = std::min(field<uint32_t>(data, header + 16), virtual_size);
        const uint32_t raw = field<uint32_t>(data, header + 20);
        if (raw + (uint64_t)copy > data.size())
            fatal("%s is truncated", path.u8string().c_str());
        std::memcpy(c.host(module->base + address), data.data() + raw, copy);
        if (std::memcmp(data.data() + header, ".text", 6) == 0 && module->base + address == translation.code_base)
            code_size = copy;
    }
    if (module->base != preferred)
        relocate(c, module->base, module->base + field<uint32_t>(data, pe + 24 + 136), field<uint32_t>(data, pe + 24 + 140), module->base - preferred);
    if (!code_size || fnv(c.host(translation.code_base), code_size) != translation.code_fnv)
        fatal("%s is not the release this build was translated from", path.u8string().c_str());
    translation.register_pages(page_table.data() + (translation.code_base >> 12));

    modules.push_back(std::move(module));
    Module* loaded = modules.back().get();
    if (const uint32_t imports = field<uint32_t>(data, pe + 24 + 104))
        link_imports(*loaded, imports);
    else
        link_listed_imports(game->cache / "hitman2_imports.txt");
    log_line("Loaded %s at 0x%08x, entry 0x%08x: code matches the translation", translation.name, loaded->base, loaded->entry);
    return loaded;
}
}

Module* module_find(const std::string& name)
{
    const std::string key = module_key(name);
    for (const auto& module : modules)
    {
        if (module->name == key)
            return module.get();
    }
    return nullptr;
}

Module* module_at(uint32_t address)
{
    for (const auto& module : modules)
    {
        if (address - module->base < module->size)
            return module.get();
    }
    return nullptr;
}

Module* module_load(const std::string& name)
{
    if (Module* loaded = module_find(name))
    {
        ++loaded->references;
        return loaded;
    }
    const std::string key = module_key(name);
    for (const Translation& translation : translations)
    {
        if (key != translation.name)
            continue;
        Module* module = map_module(translation, host_path(game->options.install, translation.name));
        module->references = 1;
        if (module->name == "renderd3d.dll")
        {
            page_table[0x1000b] = render_page_b;
            page_table[0x1002d] = render_basis_page;
            page_table[0x1001a] = render_points;
            page_table[0x1001b] = render_sort_links;
            page_table[0x1000a] = render_billboards;
            page_table[0x10009] = render_quad_indices;
            page_table[0x1000f] = render_vertex_lighting;
            page_table[0x10010] = render_first_morph;
            camera_watch_views(game->c);
            if (game->options.shoulder_carry)
                carry_watch_poses(game->c);
            textures_watch(game->c);
        }
        if (!call_guest(module->entry, {module->base, DLL_PROCESS_ATTACH, 0}, true))
            fatal("%s refused to start", translation.name);
        return module;
    }
    return nullptr;
}

uint32_t module_export(const Module& module, const std::string& name)
{
    Cpu& c = game->c;
    const uint32_t pe = module.base + c.rd32(module.base + 0x3c);
    const uint32_t rva = c.rd32(pe + 24 + 96);
    if (!rva)
        return 0;
    const uint32_t directory = module.base + rva;
    const uint32_t functions = module.base + c.rd32(directory + 28);
    uint32_t index = 0xffffffffu;
    if (!name.empty() && name[0] == '#')
        index = (uint32_t)std::stoul(name.substr(1)) - c.rd32(directory + 16);
    else
    {
        const uint32_t names = module.base + c.rd32(directory + 32), ordinals = module.base + c.rd32(directory + 36);
        for (uint32_t i = 0; i < c.rd32(directory + 24); ++i)
        {
            if (guest_string(module.base + c.rd32(names + 4 * i)) == name)
            {
                index = c.rd16(ordinals + 2 * i);
                break;
            }
        }
    }
    if (index >= c.rd32(directory + 20) || !c.rd32(functions + 4 * index))
        return 0;
    return module.base + c.rd32(functions + 4 * index);
}

namespace
{
uint32_t process_return(Cpu& c)
{
    game_exit(c.r[0]);
}
}

void game_thread_main()
{
    std::string error;
    try
    {
        game->c.mem = memory_reserve();
        thunk_create("guest return", nullptr);
        guest_return = thunk_base;
        seh_register();
        platform_register();
        threads_start_main();
        hitman::crash_context("Mapping game modules");
        const Module* program = map_module(translations[0], game->cache / "hitman2_unpacked.exe");
        Cpu& c = game->c;
        page_table[0x5ec] = audio_stream_page;
        page_table[0x61e] = audio_residue_page;
        menu_install(c);
        register_finish(page_table);
        register_gauntlet();
        gear_install(page_table);
        uncensored_install(page_table);
        if (game->options.modern_inventory)
            wheel_clock_install(c, page_table);
        register_disguises(page_table);
        if (game->options.training || game->options.extended_training)
            training_install(c);
        page_table[0x430] = camera_box_page;
        page_table[0x59b] = navigation_page;
        page_table[0x59e] = route_page;
        page_table[0x5c1] = camera_basis_page;
        page_table[0x5bc] = camera_node_page;
        page_table[0x422] = local_reference;
        page_table[0x5b0] = next_reference;
        camera_install(c);
        focus_install(c); // The live HUD also tells the host when to use raw camera input.
        if (game->options.shoulder_carry)
            carry_install(c);
        if (game->options.dismemberment)
            injury_install(c);
        sling_install(c, page_table); // All weapons also uses the holster hook, live.
        if (game->options.modern_animations)
            animations_install(c);
        if (game->options.persistent_hit_decals || game->options.dismemberment)
            impacts_install(c);
        if (game->options.realistic_bullet_speed)
            bullets_install(c);
        if (game->options.reduce_bullet_knockback)
            bullet_knockback_install(c);
        c.wr32(c.rd32(teb_address + 0x30) + 8, program->base);
        c.push32(thunk_create("process return", process_return));
        uint32_t& blocks_left = guest_dispatch_budget();
        hitman::crash_context("Starting the translated program");
        uint32_t pc = program->entry;
        for (;;)
            pc = dispatch(c, pc, blocks_left);
    }
    catch (const Exit_request& request)
    {
        log_line("The game exited with code %u", request.code);
    }
    catch (const std::exception& e)
    {
        error = e.what();
    }
    if (!error.empty())
    {
        log_line("The game stopped: %s", error.c_str());
        if (gpu_retry_vulkan(error.c_str()))
            game->retry_vulkan = true;
        else
            hitman::write_crash_report(error + "\n");
    }
    game->quit = true;
}
