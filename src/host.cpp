#include "host.h"
#include "wheel.h"
#include "audio.h"
#include "files.h"
#include "frame_stats.h"
#include "game.h"
#include "gpu.h"
#include "settings.h"
#include "threads.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>

namespace
{
std::mutex message_lock;
std::condition_variable message_signal;
std::deque<Window_message> messages;
std::atomic<uint8_t> keyboard[256];
std::atomic<uint8_t> virtual_keys[256];
std::atomic<bool> absolute_pointer = false, pointer_outside = false;
std::atomic<int32_t> pointer_x = 0, pointer_y = 0;
SDL_Window* window = nullptr;
HKL us_layout = nullptr;
uint64_t start_ms = 0;

constexpr size_t kept_events = 4096;
struct Input_queue
{
    std::deque<Input_event> events;
    uint64_t first = 0;
    uint32_t signal = 0;
};
std::mutex input_lock;
Input_queue input_queues[2];
double motion_x = 0, motion_y = 0, motion_wheel = 0;
std::atomic<uint8_t> mouse_buttons[8];
std::atomic<bool> capture_wanted = false;
enum class Mouse_mode { idle, menu, play };
std::atomic<Mouse_mode> mouse_mode = Mouse_mode::idle;
bool pointer_free = false, resume_click = false, mouse_key_held = false;

void release_mouse_buttons();

void record_input(Input_kind kind, uint32_t offset, uint32_t data)
{
    uint32_t signal = 0;
    {
        std::lock_guard<std::mutex> hold(input_lock);
        Input_queue& queue = input_queues[(int)kind];
        queue.events.push_back({offset, data, host_ticks()});
        if (queue.events.size() > kept_events)
        {
            queue.events.pop_front();
            ++queue.first;
        }
        signal = queue.signal;
    }
    if (signal)
        event_signal(signal);
}

// Adds a movement and records its whole counts; DirectInput has no fractions.
void record_motion(double& total, double change, uint32_t offset)
{
    int32_t counts = 0;
    {
        std::lock_guard<std::mutex> hold(input_lock);
        const int32_t before = (int32_t)total;
        total += change;
        counts = (int32_t)total - before;
    }
    if (counts)
        record_input(Input_kind::mouse, offset, (uint32_t)counts);
}
// Windows' own tables give the scan code and virtual key of each SDL key on a US layout.
struct Key
{
    uint8_t dik = 0;
    uint8_t vk = 0;
};

Key key_of(const SDL_KeyboardEvent& event)
{
    Key key;
    // SDL passes on the Windows scan code, with 0xe0 in the high byte for extended keys; DirectInput sets bit 7.
    key.dik = (uint8_t)((event.raw & 0x7f) | ((event.raw & 0xff00) ? 0x80 : 0));
    key.vk = (uint8_t)::MapVirtualKeyExW(event.raw & 0x7f, MAPVK_VSC_TO_VK, us_layout);
    if (event.raw & 0xff00)
    {
        switch (event.scancode)
        {
        case SDL_SCANCODE_UP: key.vk = VK_UP; break;
        case SDL_SCANCODE_DOWN: key.vk = VK_DOWN; break;
        case SDL_SCANCODE_LEFT: key.vk = VK_LEFT; break;
        case SDL_SCANCODE_RIGHT: key.vk = VK_RIGHT; break;
        case SDL_SCANCODE_HOME: key.vk = VK_HOME; break;
        case SDL_SCANCODE_END: key.vk = VK_END; break;
        case SDL_SCANCODE_PAGEUP: key.vk = VK_PRIOR; break;
        case SDL_SCANCODE_PAGEDOWN: key.vk = VK_NEXT; break;
        case SDL_SCANCODE_INSERT: key.vk = VK_INSERT; break;
        case SDL_SCANCODE_DELETE: key.vk = VK_DELETE; break;
        case SDL_SCANCODE_KP_DIVIDE: key.vk = VK_DIVIDE; break;
        default: break;
        }
    }
    return key;
}

bool renderer_key_held = false, noclip_key_held = false;
bool screenshot_key_held = false;

void toggle_option(bool renderer)
{
    const bool enabled = renderer ? gpu_toggle_renderer() : !game->options.cheat_noclip;
    if (!renderer)
        game->options.cheat_noclip = enabled;
    try
    {
        const auto path = settings_file();
        Settings settings = settings_read(path);
        settings.values[renderer ? "advanced_renderer" : "cheat_noclip"] = enabled ? "true" : "false";
        settings_write(path, settings);
        std::puts("SETTINGS_CHANGED");
        std::fflush(stdout);
    }
    catch (const std::exception& problem)
    {
        log_line("Ctrl+%c applied for this session only: %s", renderer ? 'G' : 'N', problem.what());
    }
}

void handle_key(const SDL_KeyboardEvent& event)
{
    const Key key = key_of(event);
    if (key.vk == VK_F10 && (screenshot_key_held || (game->options.screenshots && event.down && !event.repeat && !keyboard[key.dik])))
    {
        if (!screenshot_key_held)
            gpu_screenshot();
        screenshot_key_held = event.down;
        return;
    }
    if (key.vk == 'M' && (mouse_key_held || (event.down && !event.repeat && !keyboard[key.dik] &&
        ((event.mod & SDL_KMOD_CTRL) || keyboard[0x1d] || keyboard[0x9d]) && mouse_mode == Mouse_mode::play)))
    {
        if (!mouse_key_held)
        {
            pointer_free = !pointer_free;
            release_mouse_buttons();
        }
        mouse_key_held = event.down;
        return;
    }
    if (key.vk == 'G' || key.vk == 'N')
    {
        bool& held = key.vk == 'G' ? renderer_key_held : noclip_key_held;
        // Consume repeats and key-up even if Ctrl was released first. Scripts supply only raw scan codes.
        if (held)
        {
            held = event.down;
            return;
        }
        if (event.down && !event.repeat && !keyboard[key.dik] &&
            ((event.mod & SDL_KMOD_CTRL) || keyboard[0x1d] || keyboard[0x9d]) && !(event.mod & (SDL_KMOD_ALT | SDL_KMOD_SHIFT)))
        {
            held = true;
            toggle_option(key.vk == 'G');
            return;
        }
    }
    if (key.dik)
    {
        keyboard[key.dik] = event.down ? 0x80 : 0;
        if (!event.repeat)
            record_input(Input_kind::keyboard, key.dik, event.down ? 0x80 : 0);
    }
    if (!key.vk)
        return;
    virtual_keys[key.vk] = event.down ? 0x80 : 0;
    const bool system = key.vk == VK_F10 || key.vk == VK_MENU || (event.mod & SDL_KMOD_ALT);
    const uint32_t lparam = 1u | ((uint32_t)(key.dik & 0x7f) << 16) | (key.dik & 0x80 ? 1u << 24 : 0) | (event.repeat ? 1u << 30 : 0) | (event.down ? 0 : 3u << 30);
    host_post_message(event.down ? (system ? WM_SYSKEYDOWN : WM_KEYDOWN) : (system ? WM_SYSKEYUP : WM_KEYUP), key.vk, lparam);
}

void handle_button(const SDL_MouseButtonEvent& event)
{
    // DirectInput numbers left, right, middle; SDL numbers left, middle, right.
    const uint32_t button = event.button == SDL_BUTTON_RIGHT ? 1 : event.button == SDL_BUTTON_MIDDLE ? 2 : event.button - 1u;
    if (button < 8)
    {
        mouse_buttons[button] = event.down ? 0x80 : 0;
        record_input(Input_kind::mouse, 12 + button, event.down ? 0x80 : 0);
    }
    const uint32_t lparam = ((uint32_t)pointer_y << 16) | ((uint32_t)pointer_x & 0xffff);
    if (event.button == SDL_BUTTON_LEFT)
    {
        virtual_keys[VK_LBUTTON] = event.down ? 0x80 : 0;
        host_post_message(event.down ? WM_LBUTTONDOWN : WM_LBUTTONUP, event.down ? MK_LBUTTON : 0, lparam);
    }
    else if (event.button == SDL_BUTTON_RIGHT)
    {
        virtual_keys[VK_RBUTTON] = event.down ? 0x80 : 0;
        host_post_message(event.down ? WM_RBUTTONDOWN : WM_RBUTTONUP, event.down ? MK_RBUTTON : 0, lparam);
    }
}

// A release outside a free window may never reach us. Release the corresponding
// DirectInput buttons and Windows messages together so aim/fire cannot stick.
void release_mouse_buttons()
{
    for (uint8_t i = 0; i < 8; ++i)
    {
        if (!mouse_buttons[i])
            continue;
        SDL_MouseButtonEvent up{};
        up.button = i == 1 ? SDL_BUTTON_RIGHT : i == 2 ? SDL_BUTTON_MIDDLE : i + 1;
        handle_button(up);
    }
}

// Window coordinates to the game's own pixels.
void move_pointer(float x, float y)
{
    int width = 0, height = 0;
    SDL_GetWindowSize(window, &width, &height);
    uint32_t place[4];
    host_picture_rect((uint32_t)std::max(width, 1), (uint32_t)std::max(height, 1), place);
    pointer_x = std::clamp((int32_t)((x - place[0]) * game->options.width / place[2]), 0, game->options.width - 1);
    pointer_y = std::clamp((int32_t)((y - place[1]) * game->options.height / place[3]), 0, game->options.height - 1);
    absolute_pointer = !SDL_GetWindowRelativeMouseMode(window);
}

// Chooses the size of the picture and the size the game is told. Ultrawide takes the monitor's own shape when it is one, as in Sega GT Online.
void choose_size(SDL_DisplayID display)
{
    Options& options = game->options;
    const SDL_DisplayMode* mode = SDL_GetDesktopDisplayMode(display);
    if (!mode)
        throw std::runtime_error(SDL_GetError());
    const float density = mode->pixel_density > 0 ? mode->pixel_density : 1;
    const double monitor_width = mode->w * density, monitor_height = mode->h * density;
    double shape = options.aspect_ratio == "1" ? 16.0 / 9 : options.aspect_ratio == "2" ? 21.0 / 9 : options.aspect_ratio == "3" ? 16.0 / 10 : 4.0 / 3;
    if (options.aspect_ratio == "2" && monitor_width / monitor_height >= 2.25 && monitor_width / monitor_height <= 2.6)
        shape = monitor_width / monitor_height;
    double lines = 0;
    if (options.resolution != "auto")
        lines = std::stoi(options.resolution);
    else
        lines = std::min(monitor_height, monitor_width / shape) * (options.window_mode == "windowed" ? 0.8 : 1);
    options.draw_height = std::max(480, (int)std::lround(lines / 2) * 2);
    options.draw_width = (int)std::lround(options.draw_height * shape / 2) * 2;
    options.height = 600; // d3d8_enter_scene changes it for the main menu
    options.width = (int)std::lround(options.height * shape / 2) * 2;
}

bool apply_window_mode(const std::string& mode)
{
    if (mode == "windowed")
        return SDL_SetWindowFullscreen(window, false);
    SDL_DisplayMode exclusive = {};
    const SDL_DisplayID display = SDL_GetDisplayForWindow(window);
    const SDL_DisplayMode* desktop = SDL_GetDesktopDisplayMode(display);
    // Without a mode of its own a fullscreen window is borderless.
    const bool own_mode = mode == "fullscreen" && desktop && SDL_GetClosestFullscreenDisplayMode(display, desktop->w, desktop->h, desktop->refresh_rate, true, &exclusive);
    return SDL_SetWindowFullscreenMode(window, own_mode ? &exclusive : nullptr) && SDL_SetWindowFullscreen(window, true);
}

void toggle_fullscreen()
{
    const bool fullscreen = (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0;
    const std::string mode = fullscreen ? "windowed" : game->options.window_mode == "fullscreen" ? "fullscreen" : "borderless";
    if (!apply_window_mode(mode))
        log_line("The window cannot change to %s: %s", mode.c_str(), SDL_GetError());
}

void open_window()
{
    int count = 0;
    SDL_DisplayID* displays = SDL_GetDisplays(&count);
    const SDL_DisplayID display = displays && game->options.display < count ? displays[game->options.display] : SDL_GetPrimaryDisplay();
    SDL_free(displays);
    choose_size(display);
    // The window keeps the picture's shape and fits on the monitor.
    int width = game->options.draw_width, height = game->options.draw_height;
    SDL_Rect usable = {};
    if (SDL_GetDisplayUsableBounds(display, &usable) && usable.w > 0 && usable.h > 0)
    {
        const double scale = std::min({1.0, usable.w * 0.95 / width, usable.h * 0.92 / height});
        width = (int)std::lround(width * scale);
        height = (int)std::lround(height * scale);
    }
    SDL_SetHint(SDL_HINT_MOUSE_AUTO_CAPTURE, "0");
    SDL_SetHintWithPriority(SDL_HINT_MOUSE_RELATIVE_SYSTEM_SCALE, "0", SDL_HINT_OVERRIDE);
    SDL_SetHintWithPriority(SDL_HINT_MOUSE_RELATIVE_SPEED_SCALE, "1", SDL_HINT_OVERRIDE);
    SDL_SetHintWithPriority(SDL_HINT_MOUSE_RELATIVE_WARP_MOTION, "0", SDL_HINT_OVERRIDE);
    window = SDL_CreateWindow(window_title, width, height, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_HIDDEN);
    if (!window)
        throw std::runtime_error(SDL_GetError());
    SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED_DISPLAY(display), SDL_WINDOWPOS_CENTERED_DISPLAY(display));
    if (!SDL_getenv("HM2_UNATTENDED") || !SDL_getenv("HM2_HIDDEN"))
        SDL_ShowWindow(window);
    if (game->options.window_mode != "windowed" && !apply_window_mode(game->options.window_mode))
        log_line("The window cannot be %s: %s", game->options.window_mode.c_str(), SDL_GetError());
    log_line("Drawing at %dx%d, %s", game->options.draw_width, game->options.draw_height, game->options.window_mode.c_str());
}

// Takes over graphics options changed in the launcher while the game runs, by watching the settings file.
void watch_settings()
{
    static uint64_t checked = 0;
    if (SDL_GetTicks() - checked < 10) // the launcher saves while a slider is dragged
        return;
    checked = SDL_GetTicks();
    // Include edits made during startup, before the first event pump.
    static std::filesystem::file_time_type seen = game->settings_time;
    static int failures = 0;
    std::error_code error;
    const std::filesystem::file_time_type modified = std::filesystem::last_write_time(settings_file(), error);
    if (error || modified == seen)
        return;
    seen = modified;
    try
    {
        const Settings settings = settings_read(settings_file());
        gpu_choose({settings["advanced_renderer"] == "true", settings["hdr"] == "true", settings["ambient_occlusion"] == "true", settings["shadows"] == "true",
                    settings["screen_space_shadows"] == "true", settings["volumetric_lighting"] == "true", settings["tessellation"] == "true", settings["grass"] == "true", settings["aether_gi"] == "true",
                    settings["custom_textures"] == "true", settings["motion_blur"] == "true", settings["remastered_weapons"] == "true", settings["remaster_props"] == "true"});
        game->options.gamma = std::stof(settings["gamma"]); // gpu_show uses it, on this thread
        game->options.set_cheats(settings);
        game->options.screenshots = settings["screenshots"] == "true";
        game->options.field_of_view = std::stof(settings["field_of_view"]);
        game->options.camera_distance = std::stof(settings["camera_distance"]);
        failures = 0;
    }
    catch (const std::exception& problem)
    {
        // The launcher may be replacing the file.
        if (++failures < 10)
        {
            seen = {};
            return;
        }
        failures = 0;
        log_line("The changed settings are not used: %s", problem.what());
    }
}

void handle_event(const SDL_Event& event)
{
    switch (event.type)
    {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
        if ((event.key.key == SDLK_RETURN || event.key.key == SDLK_KP_ENTER) && (event.key.mod & SDL_KMOD_ALT))
        {
            if (event.key.down && !event.key.repeat)
                toggle_fullscreen();
            break;
        }
        handle_key(event.key);
        break;
    case SDL_EVENT_WINDOW_MOUSE_LEAVE:
        pointer_outside = !SDL_GetWindowRelativeMouseMode(window);
        absolute_pointer = false;
        if (pointer_outside)
        {
            release_mouse_buttons();
        }
        break;
    case SDL_EVENT_WINDOW_MOUSE_ENTER:
        pointer_outside = false;
        break;
    case SDL_EVENT_MOUSE_MOTION:
        // SDL supplies unaccelerated raw counts in relative mode. Never
        // derive a turn from the desktop position or the release warp.
        if ((!event.motion.windowID || (SDL_GetWindowRelativeMouseMode(window) &&
            (SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS))) && !pointer_free)
        {
            record_motion(motion_x, event.motion.xrel, 0);
            record_motion(motion_y, event.motion.yrel, 4);
        }
        if (event.motion.windowID && !SDL_GetWindowRelativeMouseMode(window))
            move_pointer(event.motion.x, event.motion.y);
        host_post_message(WM_MOUSEMOVE, 0, ((uint32_t)pointer_y << 16) | ((uint32_t)pointer_x & 0xffff));
        break;
    case SDL_EVENT_MOUSE_WHEEL:
        record_motion(motion_wheel, event.wheel.y * 120.0, 8);
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        if (event.button.button == SDL_BUTTON_LEFT && (resume_click || (event.button.down && pointer_free && mouse_mode == Mouse_mode::play)))
        {
            resume_click = event.button.down;
            pointer_free = false;
            break;
        }
        if (pointer_free && mouse_mode == Mouse_mode::play)
            break;
        if (event.button.windowID && !SDL_GetWindowRelativeMouseMode(window))
            move_pointer(event.button.x, event.button.y);
        handle_button(event.button);
        break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
        host_post_message(WM_ACTIVATEAPP, 1, 0);
        break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        // HM2_KEEP_ACTIVE keeps unattended tests running behind other windows.
        if (SDL_getenv("HM2_KEEP_ACTIVE"))
            break;
        absolute_pointer = false;
        release_mouse_buttons();
        mouse_key_held = resume_click = false;
        wheel_cancel();
        renderer_key_held = noclip_key_held = false;
        screenshot_key_held = false;
        for (auto& key : keyboard)
            key = 0;
        for (auto& key : virtual_keys)
            key = 0;
        host_post_message(WM_ACTIVATEAPP, 0, 0);
        break;
    default:
        break;
    }
}

// HM2_INPUT plays input into an unattended run: "<seconds> key <scan code in hex>", "<seconds> click", "<seconds> right" or
// "<seconds> point <x> <y>" in window coordinates or "move <x> <y>" by that much, separated by semicolons. A key or button is held for a tenth of a second.
struct Scripted_input
{
    uint64_t at;
    SDL_Event event;
};

std::vector<Scripted_input> scripted_inputs()
{
    std::vector<Scripted_input> result;
    std::istringstream script(SDL_getenv("HM2_INPUT") ? SDL_getenv("HM2_INPUT") : "");
    for (std::string entry; std::getline(script, entry, ';');)
    {
        std::istringstream words(entry);
        double seconds = 0;
        std::string what;
        words >> seconds >> what;
        const uint64_t at = (uint64_t)(seconds * 1000);
        SDL_Event event = {};
        if (what == "point")
        {
            event.type = SDL_EVENT_MOUSE_MOTION;
            event.motion.windowID = SDL_GetWindowID(window);
            words >> event.motion.x >> event.motion.y;
            result.push_back({at, event});
            continue;
        }
        if (what == "move")
        {
            event.type = SDL_EVENT_MOUSE_MOTION;
            words >> event.motion.xrel >> event.motion.yrel;
            result.push_back({at, event});
            continue;
        }
        const bool key = what == "key";
        uint32_t code = 0;
        words >> std::hex >> code;
        for (const bool down : {true, false})
        {
            event = {};
            event.type = key ? (down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP) : (down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP);
            if (key)
            {
                event.key.raw = (uint16_t)code;
                event.key.down = down;
            }
            else
            {
                event.button.button = what == "right" ? SDL_BUTTON_RIGHT : SDL_BUTTON_LEFT;
                event.button.down = down;
            }
            result.push_back({down ? at : at + 100, event});
        }
    }
    std::stable_sort(result.begin(), result.end(), [](const Scripted_input& a, const Scripted_input& b) { return a.at < b.at; });
    return result;
}
}

void host_picture_rect(uint32_t window_width, uint32_t window_height, uint32_t out[4])
{
    const double scale = std::min((double)window_width / game->options.draw_width, (double)window_height / game->options.draw_height);
    out[2] = std::clamp((uint32_t)std::lround(game->options.draw_width * scale), 1u, window_width);
    out[3] = std::clamp((uint32_t)std::lround(game->options.draw_height * scale), 1u, window_height);
    out[0] = (window_width - out[2]) / 2;
    out[1] = (window_height - out[3]) / 2;
}

SDL_Window* host_window()
{
    return window;
}

void host_post_message(uint32_t message, uint32_t wparam, uint32_t lparam)
{
    {
        std::lock_guard<std::mutex> hold(message_lock);
        messages.push_back({message, wparam, lparam});
    }
    message_signal.notify_all();
}

bool host_peek_message(Window_message& out, bool remove)
{
    std::lock_guard<std::mutex> hold(message_lock);
    if (messages.empty())
        return false;
    out = messages.front();
    if (remove)
        messages.pop_front();
    return true;
}

bool host_wait_message(uint32_t milliseconds)
{
    std::unique_lock<std::mutex> hold(message_lock);
    message_signal.wait_for(hold, std::chrono::milliseconds(milliseconds), [] { return !messages.empty() || game->quit; });
    return !messages.empty();
}

uint32_t host_ticks()
{
    return (uint32_t)(SDL_GetTicks() - start_ms) + 10000u;
}

void host_keyboard_state(uint8_t keys[256])
{
    for (int i = 0; i < 256; ++i)
        keys[i] = keyboard[i];
}

bool host_virtual_key_down(uint32_t virtual_key)
{
    return virtual_key < 256 && virtual_keys[virtual_key] != 0;
}

bool host_pointer_outside()
{
    return pointer_outside;
}

bool host_pointer(int32_t& x, int32_t& y)
{
    x = pointer_x;
    y = pointer_y;
    return absolute_pointer;
}

uint64_t host_input_end(Input_kind kind)
{
    std::lock_guard<std::mutex> hold(input_lock);
    const Input_queue& queue = input_queues[(int)kind];
    return queue.first + queue.events.size();
}

bool host_input_event(Input_kind kind, uint64_t number, Input_event& out)
{
    std::lock_guard<std::mutex> hold(input_lock);
    const Input_queue& queue = input_queues[(int)kind];
    if (number < queue.first || number >= queue.first + queue.events.size())
        return false;
    out = queue.events[(size_t)(number - queue.first)];
    return true;
}

void host_input_signal(Input_kind kind, uint32_t event)
{
    std::lock_guard<std::mutex> hold(input_lock);
    input_queues[(int)kind].signal = event;
}

void host_mouse_motion(int32_t& x, int32_t& y, int32_t& wheel)
{
    std::lock_guard<std::mutex> hold(input_lock);
    x = (int32_t)motion_x;
    y = (int32_t)motion_y;
    wheel = (int32_t)motion_wheel;
}

bool host_mouse_button(uint32_t button)
{
    return button < 8 && mouse_buttons[button] != 0;
}

void host_mouse_frame(bool hud, bool pointer)
{
    const auto mode = pointer ? Mouse_mode::menu : hud ? Mouse_mode::play : Mouse_mode::idle;
    if (mode != mouse_mode)
    {
        log_line("Mouse context: %s", pointer ? "menu" : hud ? "play" : "idle");
        mouse_mode = mode;
    }
}

void host_capture_mouse(bool capture)
{
    capture_wanted = capture;
}

int host_run()
{
    start_ms = SDL_GetTicks();
    open_window();
    // Resolve the scan-code layout before a first key press can block presentation.
    us_layout = ::LoadKeyboardLayoutW(L"00000409", KLF_NOTELLSHELL);
    gpu_start();
    files_set_options(game->options.width, game->options.height);
    audio_start(game->options.mute || SDL_getenv("HM2_MUTE")); // the variable also reaches a game the launcher starts
    std::thread game_thread(game_thread_main);
    uint64_t close_requested = 0, watched = 0;
    const bool watch = SDL_getenv("HM2_WATCH") != nullptr, unattended = SDL_getenv("HM2_UNATTENDED") != nullptr;
    // The guest supplies the only visible cursor inside the client area.
    // SDL restores the system arrow when it leaves the window.
    if (!unattended)
        SDL_HideCursor();
    const std::vector<Scripted_input> script = scripted_inputs();
    size_t scripted = 0;
    while (!game->quit)
    {
        SDL_Event event;
        for (bool any = SDL_WaitEventTimeout(&event, 2); any; any = SDL_PollEvent(&event))
        {
            if (event.type == SDL_EVENT_QUIT && !close_requested)
            {
                close_requested = SDL_GetTicks();
                host_post_message(WM_CLOSE, 0, 0);
            }
            // The player's own mouse and keyboard do not reach an unattended run, only its script does.
            else if (!unattended || event.type < SDL_EVENT_KEY_DOWN || event.type > SDL_EVENT_MOUSE_WHEEL)
                handle_event(event);
        }
        for (; scripted < script.size() && SDL_GetTicks() - start_ms >= script[scripted].at; ++scripted)
        {
            log_line("Scripted input %zu of %zu", scripted + 1, script.size());
            handle_event(script[scripted].event);
        }
        gpu_show();
        watch_settings();
        const auto mode = mouse_mode.load();
        if (mode == Mouse_mode::menu)
            pointer_free = false;
        const bool focused = (SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS) != 0;
        const bool capture = mode == Mouse_mode::play && capture_wanted && !pointer_free && focused && !unattended;
        if (capture)
        {
            absolute_pointer = false;
            pointer_outside = false;
        }
        if (!unattended)
        {
            const bool show = !focused || mode == Mouse_mode::idle || pointer_free;
            if (show != SDL_CursorVisible())
                show ? SDL_ShowCursor() : SDL_HideCursor();
        }
        if (capture != SDL_GetWindowRelativeMouseMode(window))
        {
            const bool changed = SDL_SetWindowRelativeMouseMode(window, capture);
            log_line("Mouse %s%s%s", capture ? "held by the game" : "released", changed ? "" : ": failed, ", changed ? "" : SDL_GetError());
        }
        // HM2_WATCH logs where the first guest thread is every two seconds, to find what a stalled game waits on.
        if (watch && SDL_GetTicks() - watched >= 2000)
        {
            watched = SDL_GetTicks();
            log_line("Watch: block 0x%08x, last native %s; %s", game->c.eip, game->last_native_name, SDL_GetWindowTitle(window));
        }
        if (close_requested && SDL_GetTicks() - close_requested > 3000)
        {
            log_line("The game did not close within three seconds of the window; ending it");
            game->quit = true;
        }
    }
    message_signal.notify_all();
    audio_stop();
    gpu_finish_screenshot();
    // Other guest threads may still be inside the guest's memory, so the process ends without unwinding them.
    game_thread.detach();
    // The graphics device still holds the window; both end with the process.
    SDL_HideWindow(window);
    return 0;
}
