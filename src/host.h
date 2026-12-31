#pragma once
#include <cstdint>

struct SDL_Window;

// The host side: the SDL window and its events on the main thread, while the game runs on its own.
struct Window_message
{
    uint32_t message;
    uint32_t wparam;
    uint32_t lparam;
};

int host_run();
// Where the game's picture sits in the window, in window pixels: x, y, width, height.
void host_picture_rect(uint32_t window_width, uint32_t window_height, uint32_t out[4]);
SDL_Window* host_window();
void host_post_message(uint32_t message, uint32_t wparam, uint32_t lparam);
bool host_peek_message(Window_message& out, bool remove);
bool host_wait_message(uint32_t milliseconds);
uint32_t host_ticks();
// Down state (0x80) by DirectInput key code (DIK_*).
void host_keyboard_state(uint8_t keys[256]);
bool host_virtual_key_down(uint32_t virtual_key);
enum class Input_kind
{
    keyboard,
    mouse,
};

// A key or mouse change as DirectInput reports it: the offset in the device's standard data layout and its value.
struct Input_event
{
    uint32_t offset;
    uint32_t data;
    uint32_t time;
};

// Buffered changes are numbered from the start of the run; the last few thousand are kept.
uint64_t host_input_end(Input_kind kind);
bool host_input_event(Input_kind kind, uint64_t number, Input_event& out);
// The guest event to signal at each change, 0 for none.
void host_input_signal(Input_kind kind, uint32_t event);
// Total movement since the start of the run, and whether a button is down.
void host_mouse_motion(int32_t& x, int32_t& y, int32_t& wheel);
bool host_mouse_button(uint32_t button);
// The game requests exclusive DirectInput even in menus. The HUD and pointer select the actual mode.
void host_mouse_frame(bool hud, bool pointer);
void host_capture_mouse(bool capture);
bool host_pointer_outside();
// Pointer position in the game's screen coordinates. True for a free windowed cursor.
bool host_pointer(int32_t& x, int32_t& y);
void host_inventory(bool open);
bool host_controller_active();
bool host_move_stick(float& x, float& y);
bool host_wheel_stick(float& x, float& y);
