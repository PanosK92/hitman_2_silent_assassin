#pragma once
#include "game.h"
#include <string>

// Native functions the guest reaches through a guest address: imported Windows functions (through the import
// address table), methods of COM objects the game is handed (through their vtables) and return points of native
// calls into guest code. Each has a thunk address in the thunk range; the dispatcher runs the native function.
uint32_t thunk_create(const std::string& name, Native_function function);
Native_function thunk_function(uint32_t pc);
const char* thunk_name(uint32_t pc);
uint32_t import_missing(Cpu& c);

// Resolves an imported function by DLL and name; null when it has no native implementation yet.
Native_function import_lookup(const std::string& dll, const std::string& name);
// The guest address of an imported function, one per function; calling a missing one stops the game naming it.
uint32_t import_address(const std::string& dll, const std::string& name);

struct Import_entry
{
    const char* dll;
    const char* name;
    Native_function function;
};
void import_register(const Import_entry* entries, size_t count);

// Arguments of a native function entered by a guest call: [esp] is the return address.
inline uint32_t arg(Cpu& c, unsigned index)
{
    return c.rd32(c.r[4] + 4 + 4 * index);
}

inline uint32_t ret_stdcall(Cpu& c, uint32_t value, unsigned arguments)
{
    c.r[0] = value;
    const uint32_t to = c.pop32();
    c.r[4] += 4 * arguments;
    return to;
}

inline uint32_t ret_cdecl(Cpu& c, uint32_t value)
{
    c.r[0] = value;
    return c.pop32();
}

// COM objects handed to the game: [vtable][native object index] in guest memory. Methods are stdcall with `this` as
// the first argument.
struct Com_object
{
    uint32_t guest = 0;
    int references = 1;
    virtual ~Com_object() = default;
    // Called when the last reference goes; the object itself stays so its index never names another object.
    virtual void destroyed() {}
};

struct Com_method
{
    const char* name;
    Native_function function;
};

// A vtable of `count` methods; methods not listed stop the game naming "interface::method".
uint32_t com_vtable(const char* interface_name, std::initializer_list<const char*> methods, std::initializer_list<Com_method> implemented);
uint32_t com_wrap(Com_object* object, uint32_t vtable);
// Another interface of an already wrapped object (what QueryInterface hands out); `guest` keeps naming the first.
uint32_t com_wrap_interface(Com_object* object, uint32_t vtable);
Com_object* com_lookup(uint32_t guest);

template<typename T> T* com_this(Cpu& c)
{
    T* object = dynamic_cast<T*>(com_lookup(arg(c, 0)));
    if (!object)
        fatal("COM method called on an object of the wrong type at 0x%08x", arg(c, 0));
    return object;
}

uint32_t com_add_ref(Cpu& c);
uint32_t com_release(Cpu& c);

struct Guid
{
    uint32_t data1;
    uint16_t data2, data3;
    uint8_t data4[8];
    bool operator==(const Guid& other) const { return std::memcmp(this, &other, sizeof(Guid)) == 0; }
};
Guid guest_guid(uint32_t address);
std::string guid_text(const Guid& guid);

constexpr uint32_t E_NOINTERFACE = 0x80004002u;
constexpr uint32_t E_FAIL = 0x80004005u;
constexpr uint32_t E_NOTIMPL = 0x80004001u;
constexpr uint32_t S_OK = 0;
