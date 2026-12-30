#pragma once
#include "game.h"

// Guest threads and the objects they wait on. Each guest thread has its own host thread, Cpu, stack and thread
// environment block, but only the holder of the guest lock runs: translated code is not atomic instruction by
// instruction, and the original ran on one processor.

// Thrown to end the game or the calling guest thread from any depth of native and guest calls.
struct Exit_request
{
    uint32_t code;
};
struct Thread_exit
{
    uint32_t code;
};

// Sets up the first guest thread (game->c) on the calling host thread and takes the guest lock.
void threads_start_main();
// Share one per-thread countdown across nested callbacks. Fetch its
// address once per dispatch loop instead of once per translated block.
uint32_t& guest_dispatch_budget();
// Called between translated blocks: lets another guest thread run when one has been waiting for its turn.
void guest_lock_poll();
bool guest_file_reader();

// The CPU is busy recording GPU commands but needs no guest memory.
struct Guest_unlocked_for_graphics
{
    Guest_unlocked_for_graphics();
    ~Guest_unlocked_for_graphics();

private:
    bool active;
};

uint32_t* thread_tls_slots();
constexpr uint32_t tls_slot_count = 64;
uint32_t& thread_last_error();

// Signals an event from native code (sound notifications); closes a thread, event or mutex handle.
void event_signal(uint32_t handle);
bool object_close(uint32_t handle);

void threads_register();
