#include "memory.h"
#include "game.h"
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#else
#include <algorithm>
#include <cstring>
#include <sys/mman.h>
#endif

namespace
{
constexpr uint32_t region_end = 0x40000000;
constexpr uint32_t heap_base = 0x40000000;
constexpr uint32_t heap_end = arena_end;

uint8_t* base = nullptr;
std::vector<uint8_t> committed(1u << 20);
std::map<uint32_t, uint32_t> regions;
std::mutex lock;

// Heap: first fit over address-ordered free blocks, merged on free; sizes kept beside, not in guest memory.
std::map<uint32_t, uint32_t> free_blocks;
std::unordered_map<uint32_t, uint32_t> used_blocks;
uint32_t heap_top = heap_base;

uint32_t round_up(uint32_t value, uint32_t to)
{
    return (value + to - 1) & ~(to - 1);
}

#ifdef _WIN32
uint8_t* reserve_pages(uint64_t size)
{
    return static_cast<uint8_t*>(VirtualAlloc(nullptr, size, MEM_RESERVE, PAGE_NOACCESS));
}

bool commit_pages(uint8_t* start, uint64_t size)
{
    return VirtualAlloc(start, size, MEM_COMMIT, PAGE_READWRITE) != nullptr;
}

void decommit_pages(uint8_t* start, uint64_t size)
{
    VirtualFree(start, size, MEM_DECOMMIT);
}
#else
uint8_t* reserve_pages(uint64_t size)
{
    void* start = ::mmap(nullptr, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return start == MAP_FAILED ? nullptr : static_cast<uint8_t*>(start);
}

bool commit_pages(uint8_t* start, uint64_t size)
{
    return ::mprotect(start, size, PROT_READ | PROT_WRITE) == 0;
}

// A fresh mapping in the same place: committed again, the pages read as zero, as on Windows.
void decommit_pages(uint8_t* start, uint64_t size)
{
    ::mmap(start, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
}
#endif
}

uint8_t* memory_reserve()
{
    base = reserve_pages(0x100000000ull);
    if (!base)
        fatal("Could not reserve the guest's 4 GiB address space");
    return base;
}

void memory_commit(uint32_t address, uint32_t size)
{
    if (!size)
        return;
    const uint32_t first = address >> 12;
    const uint32_t last = (uint32_t)(((uint64_t)address + size - 1) >> 12);
    for (uint32_t page = first; page <= last; ++page)
    {
        if (committed[page])
            continue;
        uint32_t end = page;
        while (end + 1 <= last && !committed[end + 1])
            ++end;
        if (!commit_pages(base + ((uint64_t)page << 12), (uint64_t)(end - page + 1) << 12))
            fatal("Could not commit guest memory at 0x%08x", page << 12);
        for (uint32_t p = page; p <= end; ++p)
            committed[p] = 1;
        page = end;
    }
}

void memory_decommit(uint32_t address, uint32_t size)
{
    if (!size)
        return;
    const uint32_t first = address >> 12;
    const uint32_t last = (uint32_t)(((uint64_t)address + size - 1) >> 12);
    decommit_pages(base + ((uint64_t)first << 12), (uint64_t)(last - first + 1) << 12);
    for (uint32_t p = first; p <= last; ++p)
        committed[p] = 0;
}

bool memory_committed(uint32_t address)
{
    return committed[address >> 12] != 0;
}

uint32_t region_reserve(uint32_t size, uint32_t preferred)
{
    std::lock_guard<std::mutex> hold(lock);
    size = round_up(size, 0x10000);
    auto fits = [&](uint32_t start)
    {
        if (start < arena_base || (uint64_t)start + size > region_end)
            return false;
        auto next = regions.lower_bound(start);
        if (next != regions.end() && next->first < start + size)
            return false;
        if (next != regions.begin())
        {
            auto previous = std::prev(next);
            if (previous->first + previous->second > start)
                return false;
        }
        return true;
    };
    if (preferred)
    {
        preferred &= ~0xffffu;
        if (!fits(preferred))
            return 0;
        regions[preferred] = size;
        return preferred;
    }
    uint32_t start = arena_base;
    for (const auto& [address, length] : regions)
    {
        if (address >= start + size)
            break;
        start = std::max(start, round_up(address + length, 0x10000));
    }
    if ((uint64_t)start + size > region_end)
        return 0;
    regions[start] = size;
    return start;
}

bool region_release(uint32_t address)
{
    std::lock_guard<std::mutex> hold(lock);
    auto found = regions.find(address);
    if (found == regions.end())
        return false;
    memory_decommit(found->first, found->second);
    regions.erase(found);
    return true;
}

uint32_t region_size(uint32_t address)
{
    std::lock_guard<std::mutex> hold(lock);
    auto next = regions.upper_bound(address);
    if (next == regions.begin())
        return 0;
    auto found = std::prev(next);
    return address < found->first + found->second ? found->second : 0;
}

uint32_t heap_alloc(uint32_t size, bool zero)
{
    std::lock_guard<std::mutex> hold(lock);
    const uint32_t need = round_up(size ? size : 1, 16);
    uint32_t address = 0;
    for (auto it = free_blocks.begin(); it != free_blocks.end(); ++it)
    {
        if (it->second < need)
            continue;
        address = it->first;
        const uint32_t remaining = it->second - need;
        free_blocks.erase(it);
        if (remaining)
            free_blocks[address + need] = remaining;
        break;
    }
    if (!address)
    {
        if ((uint64_t)heap_top + need > heap_end)
            return 0;
        address = heap_top;
        heap_top += need;
        memory_commit(address, need);
    }
    used_blocks[address] = need;
    if (zero)
        std::memset(base + address, 0, need);
    return address;
}

void heap_free(uint32_t address)
{
    std::lock_guard<std::mutex> hold(lock);
    auto found = used_blocks.find(address);
    if (found == used_blocks.end())
        return;
    uint32_t start = address, size = found->second;
    used_blocks.erase(found);
    auto next = free_blocks.lower_bound(start);
    if (next != free_blocks.end() && next->first == start + size)
    {
        size += next->second;
        next = free_blocks.erase(next);
    }
    if (next != free_blocks.begin())
    {
        auto previous = std::prev(next);
        if (previous->first + previous->second == start)
        {
            start = previous->first;
            size += previous->second;
            free_blocks.erase(previous);
        }
    }
    free_blocks[start] = size;
}

uint32_t heap_size(uint32_t address)
{
    std::lock_guard<std::mutex> hold(lock);
    auto found = used_blocks.find(address);
    return found == used_blocks.end() ? 0 : found->second;
}

bool heap_owns(uint32_t address)
{
    return heap_size(address) != 0;
}

uint32_t heap_realloc(uint32_t address, uint32_t size, bool zero)
{
    if (!address)
        return heap_alloc(size, zero);
    const uint32_t old = heap_size(address);
    if (!old)
        return 0;
    if (round_up(size ? size : 1, 16) <= old)
        return address;
    const uint32_t moved = heap_alloc(size, zero);
    if (!moved)
        return 0;
    std::memmove(base + moved, base + address, old);
    heap_free(address);
    return moved;
}
