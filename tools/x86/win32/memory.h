#pragma once
#include <cstdint>

// The guest's 4 GiB address space, reserved as one host region so guest pointers are plain offsets.
// Shared by the Windows PE ports; each game provides game.h (game->c, fatal, log_line).
// Layout: 0x00010000 thread environment block, 0x00100000-0x00400000 main stack, 0x00400000 the executable,
// 0x01000000-0x7f000000 VirtualAlloc reservations and the native heap, 0x7f000000 native thunks.
constexpr uint32_t teb_address = 0x00010000;
constexpr uint32_t stack_bottom = 0x00100000;
constexpr uint32_t stack_top = 0x00400000;
constexpr uint32_t arena_base = 0x01000000;
constexpr uint32_t arena_end = 0x7f000000;
constexpr uint32_t thunk_base = 0x7f000000;
constexpr uint32_t thunk_capacity = 0x4000;

uint8_t* memory_reserve();
void memory_commit(uint32_t address, uint32_t size);
void memory_decommit(uint32_t address, uint32_t size);
bool memory_committed(uint32_t address);

// Address ranges for VirtualAlloc reservations, 64 KiB granular.
uint32_t region_reserve(uint32_t size, uint32_t preferred);
bool region_release(uint32_t address);
uint32_t region_size(uint32_t address);

// The heap behind HeapAlloc and the native objects the game is handed (surfaces, buffers, COM objects).
uint32_t heap_alloc(uint32_t size, bool zero = false);
void heap_free(uint32_t address);
uint32_t heap_realloc(uint32_t address, uint32_t size, bool zero = false);
uint32_t heap_size(uint32_t address);
bool heap_owns(uint32_t address);
