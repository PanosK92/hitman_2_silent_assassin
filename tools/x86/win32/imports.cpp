#include "imports.h"
#include "memory.h"
#include <algorithm>
#include <cctype>
#include <map>
#include <mutex>
#include <vector>

namespace
{
struct Thunk
{
    std::string name;
    Native_function function;
};

std::vector<Thunk> thunks;
std::map<std::string, Native_function> imports;
std::vector<Com_object*> objects(1, nullptr);
std::mutex lock;

std::string lower(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char ch)
    {
        return (char)std::tolower(ch);
    });
    return text;
}
}

uint32_t thunk_create(const std::string& name, Native_function function)
{
    std::lock_guard<std::mutex> hold(lock);
    if (thunks.size() >= thunk_capacity / 4)
        fatal("Out of native thunks");
    thunks.push_back({name, function ? function : import_missing});
    return thunk_base + (uint32_t)(thunks.size() - 1) * 4;
}

Native_function thunk_function(uint32_t pc)
{
    const uint32_t index = (pc - thunk_base) >> 2;
    return index < thunks.size() && !(pc & 3) ? thunks[index].function : nullptr;
}

const char* thunk_name(uint32_t pc)
{
    const uint32_t index = (pc - thunk_base) >> 2;
    return index < thunks.size() ? thunks[index].name.c_str() : "?";
}

uint32_t import_missing(Cpu& c)
{
    fatal("%s (called from 0x%08x) has no native implementation yet", thunk_name(game->last_native_pc), c.rd32(c.r[4]));
}

void import_register(const Import_entry* entries, size_t count)
{
    for (size_t i = 0; i < count; ++i)
        imports[lower(entries[i].dll) + "!" + entries[i].name] = entries[i].function;
}

Native_function import_lookup(const std::string& dll, const std::string& name)
{
    auto found = imports.find(lower(dll) + "!" + name);
    return found == imports.end() ? nullptr : found->second;
}

uint32_t import_address(const std::string& dll, const std::string& name)
{
    static std::map<std::string, uint32_t> addresses;
    const std::string key = lower(dll) + "!" + name;
    auto found = addresses.find(key);
    if (found == addresses.end())
        found = addresses.emplace(key, thunk_create(dll + "!" + name, import_lookup(dll, name))).first;
    return found->second;
}

uint32_t com_vtable(const char* interface_name, std::initializer_list<const char*> methods, std::initializer_list<Com_method> implemented)
{
    const uint32_t table = heap_alloc((uint32_t)methods.size() * 4, true);
    uint32_t slot = 0;
    for (const char* method : methods)
    {
        Native_function function = nullptr;
        for (const Com_method& m : implemented)
        {
            if (std::string(m.name) == method)
                function = m.function;
        }
        game->c.wr32(table + slot * 4, thunk_create(std::string(interface_name) + "::" + method, function));
        ++slot;
    }
    for (const Com_method& m : implemented)
    {
        if (std::find_if(methods.begin(), methods.end(), [&](const char* name) { return std::string(name) == m.name; }) == methods.end())
            fatal("%s has no method %s", interface_name, m.name);
    }
    return table;
}

uint32_t com_wrap_interface(Com_object* object, uint32_t vtable)
{
    std::lock_guard<std::mutex> hold(lock);
    const uint32_t guest = heap_alloc(16, true);
    objects.push_back(object);
    game->c.wr32(guest, vtable);
    game->c.wr32(guest + 4, (uint32_t)(objects.size() - 1));
    return guest;
}

uint32_t com_wrap(Com_object* object, uint32_t vtable)
{
    object->guest = com_wrap_interface(object, vtable);
    return object->guest;
}

Com_object* com_lookup(uint32_t guest)
{
    if (!guest)
        return nullptr;
    const uint32_t index = game->c.rd32(guest + 4);
    std::lock_guard<std::mutex> hold(lock);
    return index < objects.size() ? objects[index] : nullptr;
}

uint32_t com_add_ref(Cpu& c)
{
    Com_object* object = com_lookup(arg(c, 0));
    return ret_stdcall(c, object ? ++object->references : 0, 1);
}

uint32_t com_release(Cpu& c)
{
    Com_object* object = com_lookup(arg(c, 0));
    const int left = object && object->references > 0 ? --object->references : 0;
    if (object && left == 0)
        object->destroyed();
    return ret_stdcall(c, (uint32_t)left, 1);
}

Guid guest_guid(uint32_t address)
{
    Guid guid;
    std::memcpy(&guid, game->c.host(address), sizeof(guid));
    return guid;
}

std::string guid_text(const Guid& g)
{
    char text[64];
    std::snprintf(text, sizeof(text), "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", g.data1, g.data2, g.data3, g.data4[0], g.data4[1],
                  g.data4[2], g.data4[3], g.data4[4], g.data4[5], g.data4[6], g.data4[7]);
    return text;
}
