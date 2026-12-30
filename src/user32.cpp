#include "host.h"
#include "imports.h"
#include "threads.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <map>
#include <windows.h>

// USER32 and GDI32: the game's windows, all shown as the one SDL window, and their message loop. Input and close
// messages go to the window that has the focus.
namespace
{
constexpr uint32_t desktop_window = 0x00010000;
constexpr uint32_t screen_dc = 0x00020020;
constexpr int32_t window_procedure_index = -4; // GWL_WNDPROC, which 64-bit Windows headers leave out
// The game sees a desktop of exactly the size it draws.
uint32_t desktop_width()
{
    return (uint32_t)game->options.width;
}

uint32_t desktop_height()
{
    return (uint32_t)game->options.height;
}

struct Window_class
{
    uint32_t procedure = 0;
    std::vector<uint8_t> definition;
};

struct Window
{
    uint32_t procedure = 0;
    uint32_t parent = 0;
    int32_t x = 0, y = 0, width = 0, height = 0;
    std::map<int32_t, uint32_t> values;
};

struct Queued
{
    uint32_t window;
    Window_message message;
};

std::map<std::string, Window_class> classes;
std::map<uint32_t, Window> windows;
std::vector<Queued> posted;
uint32_t next_window = 0x00010010;
uint32_t focus = 0;
bool quit_posted = false;
uint32_t quit_code = 0;
std::map<std::string, uint32_t> registered_messages;

std::string lower(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char ch) { return (char)std::tolower(ch); });
    return text;
}

// A class is named by a string or by the atom RegisterClassExA returned.
std::string class_name(uint32_t name)
{
    if (name >> 16)
        return lower(guest_string(name));
    uint32_t index = 0xc100;
    for (const auto& [key, unused] : classes)
    {
        if (index++ == name)
            return key;
    }
    return {};
}

Window* window_of(uint32_t handle)
{
    auto found = windows.find(handle);
    return found == windows.end() ? nullptr : &found->second;
}

uint32_t send(uint32_t handle, uint32_t message, uint32_t wparam, uint32_t lparam)
{
    Window* window = window_of(handle);
    if (!window || !window->procedure)
        return 0;
    return call_guest(window->procedure, {handle, message, wparam, lparam}, true);
}

uint32_t RegisterClassExA(Cpu& c)
{
    const uint32_t wc = arg(c, 0);
    Window_class added;
    added.procedure = c.rd32(wc + 8);
    added.definition.assign(c.host(wc), c.host(wc) + 48);
    const std::string name = lower(guest_string(c.rd32(wc + 40)));
    classes[name] = added;
    return ret_stdcall(c, 0xc100 + (uint32_t)std::distance(classes.begin(), classes.find(name)), 1);
}

uint32_t UnregisterClassA(Cpu& c)
{
    return ret_stdcall(c, classes.erase(class_name(arg(c, 0))) ? 1 : 0, 2);
}

uint32_t GetClassInfoExA(Cpu& c)
{
    auto found = classes.find(class_name(arg(c, 1)));
    if (found == classes.end())
    {
        thread_last_error() = ERROR_CLASS_DOES_NOT_EXIST;
        return ret_stdcall(c, 0, 3);
    }
    std::memcpy(c.host(arg(c, 2)), found->second.definition.data(), 48);
    return ret_stdcall(c, 1, 3);
}

uint32_t CreateWindowExA(Cpu& c)
{
    const std::string name = class_name(arg(c, 1));
    auto found = classes.find(name);
    if (found == classes.end())
        fatal("CreateWindowExA for unregistered class \"%s\"", name.c_str());
    Window window;
    window.procedure = found->second.procedure;
    window.parent = arg(c, 8);
    auto placed = [](uint32_t value, int32_t otherwise) { return value == 0x80000000u ? otherwise : (int32_t)value; };
    window.x = placed(arg(c, 4), 0);
    window.y = placed(arg(c, 5), 0);
    window.width = placed(arg(c, 6), 800);
    window.height = placed(arg(c, 7), 600);
    window.values[GWL_EXSTYLE] = arg(c, 0);
    window.values[GWL_STYLE] = arg(c, 3);
    const uint32_t handle = next_window;
    next_window += 0x10;
    windows[handle] = window;
    log_line("CreateWindowExA(\"%s\", style 0x%08x, %d,%d %dx%d) = 0x%x", name.c_str(), arg(c, 3), window.x, window.y, window.width, window.height, handle);

    // CREATESTRUCTA for the creation messages: the arguments in reverse order.
    const uint32_t arguments = c.r[4] + 4;
    const uint32_t create = c.r[4] - 64;
    const unsigned order[] = {11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0};
    for (unsigned i = 0; i < 12; ++i)
        c.wr32(create + 4 * i, c.rd32(arguments + 4 * order[i]));
    const uint32_t saved_esp = c.r[4];
    c.r[4] = create - 16;
    const bool accepted = send(handle, WM_NCCREATE, 0, create) != 0 && send(handle, WM_CREATE, 0, create) != 0xffffffffu;
    c.r[4] = saved_esp;
    if (!accepted)
    {
        windows.erase(handle);
        return ret_stdcall(c, 0, 12);
    }
    if (!focus)
        focus = handle;
    return ret_stdcall(c, handle, 12);
}

uint32_t DestroyWindow(Cpu& c)
{
    const uint32_t handle = arg(c, 0);
    if (!window_of(handle))
        return ret_stdcall(c, 0, 1);
    send(handle, WM_DESTROY, 0, 0);
    windows.erase(handle);
    if (focus == handle)
        focus = windows.empty() ? 0 : windows.begin()->first;
    return ret_stdcall(c, 1, 1);
}

// Showing the first window activates the application, which Windows reports synchronously.
uint32_t ShowWindow(Cpu& c)
{
    static bool activated = false;
    const uint32_t handle = arg(c, 0);
    if (!activated && arg(c, 1) != SW_HIDE && window_of(handle))
    {
        activated = true;
        send(handle, WM_ACTIVATEAPP, 1, 0);
        send(handle, WM_ACTIVATE, WA_ACTIVE, 0);
    }
    return ret_stdcall(c, 0, 2);
}

uint32_t DefWindowProcA(Cpu& c)
{
    const uint32_t handle = arg(c, 0), message = arg(c, 1);
    if (message == WM_NCCREATE)
        return ret_stdcall(c, 1, 4);
    if (message == WM_CLOSE && window_of(handle))
    {
        send(handle, WM_DESTROY, 0, 0);
        windows.erase(handle);
    }
    return ret_stdcall(c, 0, 4);
}

uint32_t SetWindowLongA(Cpu& c)
{
    Window* window = window_of(arg(c, 0));
    if (!window)
        return ret_stdcall(c, 0, 3);
    const int32_t index = (int32_t)arg(c, 1);
    uint32_t& value = index == window_procedure_index ? window->procedure : window->values[index];
    const uint32_t old = value;
    value = arg(c, 2);
    return ret_stdcall(c, old, 3);
}

uint32_t GetWindowLongA(Cpu& c)
{
    Window* window = window_of(arg(c, 0));
    if (!window)
        return ret_stdcall(c, 0, 2);
    const int32_t index = (int32_t)arg(c, 1);
    return ret_stdcall(c, index == window_procedure_index ? window->procedure : window->values[index], 2);
}

uint32_t SetWindowPos(Cpu& c)
{
    const uint32_t flags = arg(c, 6);
    if (Window* window = window_of(arg(c, 0)))
    {
        if (!(flags & SWP_NOMOVE))
        {
            window->x = (int32_t)arg(c, 2);
            window->y = (int32_t)arg(c, 3);
        }
        if (!(flags & SWP_NOSIZE))
        {
            window->width = (int32_t)arg(c, 4);
            window->height = (int32_t)arg(c, 5);
        }
    }
    return ret_stdcall(c, 1, 7);
}

uint32_t MoveWindow(Cpu& c)
{
    if (Window* window = window_of(arg(c, 0)))
    {
        window->x = (int32_t)arg(c, 1);
        window->y = (int32_t)arg(c, 2);
        window->width = (int32_t)arg(c, 3);
        window->height = (int32_t)arg(c, 4);
    }
    return ret_stdcall(c, 1, 6);
}

void write_rect(Cpu& c, uint32_t at, int32_t left, int32_t top, int32_t right, int32_t bottom)
{
    c.wr32(at, (uint32_t)left);
    c.wr32(at + 4, (uint32_t)top);
    c.wr32(at + 8, (uint32_t)right);
    c.wr32(at + 12, (uint32_t)bottom);
}

// The game's windows have no frame here, so window and client areas are the same.
uint32_t GetWindowRect(Cpu& c)
{
    if (const Window* w = window_of(arg(c, 0)))
        write_rect(c, arg(c, 1), w->x, w->y, w->x + w->width, w->y + w->height);
    else
        write_rect(c, arg(c, 1), 0, 0, desktop_width(), desktop_height());
    return ret_stdcall(c, 1, 2);
}

uint32_t GetClientRect(Cpu& c)
{
    if (const Window* w = window_of(arg(c, 0)))
        write_rect(c, arg(c, 1), 0, 0, w->width, w->height);
    else
        write_rect(c, arg(c, 1), 0, 0, desktop_width(), desktop_height());
    return ret_stdcall(c, 1, 2);
}

uint32_t AdjustWindowRectEx(Cpu& c)
{
    return ret_stdcall(c, 1, 4);
}

uint32_t offset_point(Cpu& c, int sign)
{
    if (const Window* w = window_of(arg(c, 0)))
    {
        const uint32_t point = arg(c, 1);
        c.wr32(point, c.rd32(point) + (uint32_t)(sign * w->x));
        c.wr32(point + 4, c.rd32(point + 4) + (uint32_t)(sign * w->y));
    }
    return ret_stdcall(c, 1, 2);
}

uint32_t ClientToScreen(Cpu& c)
{
    return offset_point(c, 1);
}

uint32_t ScreenToClient(Cpu& c)
{
    return offset_point(c, -1);
}

uint32_t SetWindowTextA(Cpu& c)
{
    log_line("Window title: \"%s\"", guest_string(arg(c, 1)).c_str());
    return ret_stdcall(c, 1, 2);
}

uint32_t FindWindowA(Cpu& c)
{
    return ret_stdcall(c, 0, 2);
}

uint32_t GetParent(Cpu& c)
{
    const Window* window = window_of(arg(c, 0));
    return ret_stdcall(c, window ? window->parent : 0, 1);
}

uint32_t GetDesktopWindow(Cpu& c)
{
    return ret_stdcall(c, desktop_window, 0);
}

uint32_t SetFocus(Cpu& c)
{
    const uint32_t old = focus;
    if (window_of(arg(c, 0)))
        focus = arg(c, 0);
    return ret_stdcall(c, old, 1);
}

uint32_t SetForegroundWindow(Cpu& c)
{
    return ret_stdcall(c, 1, 1);
}

// Takes the next message: posted ones first, then the host's for the focus window, then the quit message.
bool next_message(Cpu& c, uint32_t out, bool remove)
{
    Queued next{};
    Window_message host;
    if (!posted.empty())
    {
        next = posted.front();
        if (remove)
            posted.erase(posted.begin());
    }
    else if (host_peek_message(host, remove))
        next = {focus, host};
    else if (quit_posted)
    {
        next = {0, {WM_QUIT, quit_code, 0}};
        if (remove)
            quit_posted = false;
    }
    else
        return false;
    int32_t x, y;
    host_pointer(x, y);
    c.wr32(out, next.window);
    c.wr32(out + 4, next.message.message);
    c.wr32(out + 8, next.message.wparam);
    c.wr32(out + 12, next.message.lparam);
    c.wr32(out + 16, host_ticks());
    c.wr32(out + 20, (uint32_t)x);
    c.wr32(out + 24, (uint32_t)y);
    return true;
}

uint32_t PeekMessageA(Cpu& c)
{
    return ret_stdcall(c, next_message(c, arg(c, 0), (arg(c, 4) & PM_REMOVE) != 0) ? 1 : 0, 5);
}

void wait_for_message()
{
    Guest_unlocked unlocked;
    host_wait_message(100);
}

uint32_t GetMessageA(Cpu& c)
{
    while (!next_message(c, arg(c, 0), true))
    {
        if (game->quit)
            throw Thread_exit{0};
        wait_for_message();
    }
    return ret_stdcall(c, c.rd32(arg(c, 0) + 4) != WM_QUIT ? 1 : 0, 4);
}

uint32_t WaitMessage(Cpu& c)
{
    if (posted.empty() && !quit_posted)
        wait_for_message();
    return ret_stdcall(c, 1, 0);
}

uint32_t TranslateMessage(Cpu& c)
{
    const uint32_t msg = arg(c, 0);
    if (c.rd32(msg + 4) != WM_KEYDOWN)
        return ret_stdcall(c, 0, 1);
    BYTE state[256] = {};
    for (int key : {VK_SHIFT, VK_CONTROL, VK_MENU})
        state[key] = host_virtual_key_down((uint32_t)key) ? 0x80 : 0;
    WORD characters[2] = {};
    const int count = ::ToAscii(c.rd32(msg + 8), (c.rd32(msg + 12) >> 16) & 0xff, state, characters, 0);
    if (count == 1)
        posted.push_back({c.rd32(msg), {WM_CHAR, (uint32_t)(characters[0] & 0xff), c.rd32(msg + 12)}});
    return ret_stdcall(c, 1, 1);
}

uint32_t DispatchMessageA(Cpu& c)
{
    const uint32_t msg = arg(c, 0);
    return ret_stdcall(c, send(c.rd32(msg), c.rd32(msg + 4), c.rd32(msg + 8), c.rd32(msg + 12)), 1);
}

uint32_t SendMessageA(Cpu& c)
{
    return ret_stdcall(c, send(arg(c, 0), arg(c, 1), arg(c, 2), arg(c, 3)), 4);
}

uint32_t PostMessageA(Cpu& c)
{
    posted.push_back({arg(c, 0), {arg(c, 1), arg(c, 2), arg(c, 3)}});
    return ret_stdcall(c, 1, 4);
}

uint32_t PostQuitMessage(Cpu& c)
{
    quit_posted = true;
    quit_code = arg(c, 0);
    return ret_stdcall(c, 0, 1);
}

uint32_t RegisterWindowMessageA(Cpu& c)
{
    const std::string name = guest_string(arg(c, 0));
    const uint32_t added = 0xc000 + (uint32_t)registered_messages.size();
    return ret_stdcall(c, registered_messages.emplace(name, added).first->second, 1);
}

uint32_t MessageBoxA(Cpu& c)
{
    const std::string text = guest_string(arg(c, 1)), caption = guest_string(arg(c, 2));
    log_line("MessageBoxA(\"%s\", \"%s\")", caption.c_str(), text.c_str());
    if (!SDL_getenv("HM2_UNATTENDED"))
    {
        Guest_unlocked unlocked;
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, caption.c_str(), text.c_str(), nullptr);
    }
    return ret_stdcall(c, IDOK, 4);
}

uint32_t LoadCursorA(Cpu& c)
{
    return ret_stdcall(c, 0x00030040, 2);
}

uint32_t LoadIconA(Cpu& c)
{
    return ret_stdcall(c, 0x00030030, 2);
}

uint32_t cursor = 0x00030040;

uint32_t GetCursor(Cpu& c)
{
    return ret_stdcall(c, cursor, 0);
}

uint32_t SetCursor(Cpu& c)
{
    const uint32_t old = cursor;
    cursor = arg(c, 0);
    return ret_stdcall(c, old, 1);
}

uint32_t GetCursorPos(Cpu& c)
{
    int32_t x, y;
    host_pointer(x, y);
    c.wr32(arg(c, 0), (uint32_t)x);
    c.wr32(arg(c, 0) + 4, (uint32_t)y);
    return ret_stdcall(c, 1, 1);
}

uint32_t accept_1(Cpu& c)
{
    return ret_stdcall(c, 1, 1);
}

uint32_t accept_2(Cpu& c)
{
    return ret_stdcall(c, 1, 2);
}

uint32_t ReleaseCapture(Cpu& c)
{
    return ret_stdcall(c, 1, 0);
}

uint32_t GetAsyncKeyState(Cpu& c)
{
    return ret_stdcall(c, host_virtual_key_down(arg(c, 0)) ? 0x8000 : 0, 1);
}

uint32_t GetKeyboardState(Cpu& c)
{
    for (uint32_t key = 0; key < 256; ++key)
        c.wr8(arg(c, 0) + key, host_virtual_key_down(key) ? 0x80 : 0);
    return ret_stdcall(c, 1, 1);
}

uint32_t MapVirtualKeyA(Cpu& c)
{
    return ret_stdcall(c, ::MapVirtualKeyA(arg(c, 0), arg(c, 1)), 2);
}

uint32_t GetKeyNameTextA(Cpu& c)
{
    char text[128] = {};
    ::GetKeyNameTextA((LONG)arg(c, 0), text, sizeof(text));
    guest_write_string(arg(c, 1), text, arg(c, 2));
    return ret_stdcall(c, (uint32_t)std::strlen(text), 3);
}

uint32_t ToAscii(Cpu& c)
{
    const int count = ::ToAscii(arg(c, 0), arg(c, 1), c.host(arg(c, 2)), reinterpret_cast<WORD*>(c.host(arg(c, 3))), arg(c, 4));
    return ret_stdcall(c, (uint32_t)count, 5);
}

uint32_t GetSystemMetrics(Cpu& c)
{
    uint32_t value = 0;
    switch (arg(c, 0))
    {
    case SM_XVIRTUALSCREEN: case SM_YVIRTUALSCREEN: value = 0; break;
    case SM_CMONITORS: value = 1; break;
    case SM_CXSCREEN: case SM_CXFULLSCREEN: case SM_CXVIRTUALSCREEN: value = desktop_width(); break;
    case SM_CYSCREEN: case SM_CYFULLSCREEN: case SM_CYVIRTUALSCREEN: value = desktop_height(); break;
    case SM_CXFRAME: case SM_CYFRAME: case SM_CXFIXEDFRAME: case SM_CYFIXEDFRAME: case SM_CXBORDER: case SM_CYBORDER: case SM_CYCAPTION: break;
    case SM_CXDOUBLECLK: case SM_CYDOUBLECLK: value = 4; break;
    default: fatal("GetSystemMetrics(%u) has no native implementation yet", arg(c, 0));
    }
    return ret_stdcall(c, value, 1);
}

uint32_t SystemParametersInfoA(Cpu& c)
{
    log_line("SystemParametersInfoA(0x%x): the player's settings are left alone", arg(c, 0));
    return ret_stdcall(c, 1, 4);
}

// The one display mode the game is offered, as DEVMODEA: the size chosen in the launcher. It refuses to draw at a size
// that is not listed (0x00416060 then reads a height it never set).
uint32_t EnumDisplaySettingsA(Cpu& c)
{
    const uint32_t index = arg(c, 1);
    if (index && index != ENUM_CURRENT_SETTINGS && index != ENUM_REGISTRY_SETTINGS)
        return ret_stdcall(c, 0, 3);
    const uint32_t mode = arg(c, 2);
    c.wr32(mode + offsetof(DEVMODEA, dmFields), DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY);
    c.wr32(mode + offsetof(DEVMODEA, dmBitsPerPel), 32);
    c.wr32(mode + offsetof(DEVMODEA, dmPelsWidth), desktop_width());
    c.wr32(mode + offsetof(DEVMODEA, dmPelsHeight), desktop_height());
    c.wr32(mode + offsetof(DEVMODEA, dmDisplayFrequency), 60);
    return ret_stdcall(c, 1, 3);
}

uint32_t GetDC(Cpu& c)
{
    return ret_stdcall(c, screen_dc, 1);
}

uint32_t GetDeviceCaps(Cpu& c)
{
    uint32_t value = 0;
    switch (arg(c, 1))
    {
    case HORZRES: value = desktop_width(); break;
    case VERTRES: value = desktop_height(); break;
    case BITSPIXEL: value = 32; break;
    case PLANES: value = 1; break;
    default: fatal("GetDeviceCaps index %u has no native implementation yet", arg(c, 1));
    }
    return ret_stdcall(c, value, 2);
}

uint32_t GetStockObject(Cpu& c)
{
    return ret_stdcall(c, 0x00040050 + arg(c, 0), 1);
}

// wsprintf's own small set of conversions; it has no floating point.
std::string format(Cpu& c, uint32_t text, uint32_t values)
{
    std::string out;
    const std::string pattern = guest_string(text);
    for (size_t i = 0; i < pattern.size(); ++i)
    {
        if (pattern[i] != '%')
        {
            out.push_back(pattern[i]);
            continue;
        }
        std::string conversion = "%";
        while (++i < pattern.size() && std::strchr("-#0123456789.", pattern[i]))
            conversion.push_back(pattern[i]);
        while (i < pattern.size() && (pattern[i] == 'l' || pattern[i] == 'h'))
            ++i;
        if (i >= pattern.size())
            break;
        const char kind = pattern[i];
        if (kind == '%')
        {
            out.push_back('%');
            continue;
        }
        if (!std::strchr("diuxXcsp", kind))
            fatal("wsprintf conversion '%c' has no native implementation yet", kind);
        const uint32_t value = c.rd32(values);
        values += 4;
        char piece[1100];
        if (kind == 's')
            std::snprintf(piece, sizeof(piece), (conversion + "s").c_str(), guest_string(value, 1024).c_str());
        else
            std::snprintf(piece, sizeof(piece), (conversion + (kind == 'p' ? 'X' : kind)).c_str(), value);
        out += piece;
    }
    return out.substr(0, 1023);
}

uint32_t wsprintfA(Cpu& c)
{
    const std::string text = format(c, arg(c, 1), c.r[4] + 12);
    guest_write_string(arg(c, 0), text, 1024);
    return ret_cdecl(c, (uint32_t)text.size());
}

uint32_t wvsprintfA(Cpu& c)
{
    const std::string text = format(c, arg(c, 1), arg(c, 2));
    guest_write_string(arg(c, 0), text, 1024);
    return ret_stdcall(c, (uint32_t)text.size(), 3);
}
}

void user32_register()
{
    static const Import_entry entries[] =
    {
        {"USER32.dll", "RegisterClassExA", RegisterClassExA},
        {"USER32.dll", "UnregisterClassA", UnregisterClassA},
        {"USER32.dll", "GetClassInfoExA", GetClassInfoExA},
        {"USER32.dll", "CreateWindowExA", CreateWindowExA},
        {"USER32.dll", "DestroyWindow", DestroyWindow},
        {"USER32.dll", "ShowWindow", ShowWindow},
        {"USER32.dll", "DefWindowProcA", DefWindowProcA},
        {"USER32.dll", "SetWindowLongA", SetWindowLongA},
        {"USER32.dll", "GetWindowLongA", GetWindowLongA},
        {"USER32.dll", "SetWindowPos", SetWindowPos},
        {"USER32.dll", "MoveWindow", MoveWindow},
        {"USER32.dll", "GetWindowRect", GetWindowRect},
        {"USER32.dll", "GetClientRect", GetClientRect},
        {"USER32.dll", "AdjustWindowRectEx", AdjustWindowRectEx},
        {"USER32.dll", "ClientToScreen", ClientToScreen},
        {"USER32.dll", "ScreenToClient", ScreenToClient},
        {"USER32.dll", "SetWindowTextA", SetWindowTextA},
        {"USER32.dll", "FindWindowA", FindWindowA},
        {"USER32.dll", "GetParent", GetParent},
        {"USER32.dll", "GetDesktopWindow", GetDesktopWindow},
        {"USER32.dll", "SetFocus", SetFocus},
        {"USER32.dll", "SetForegroundWindow", SetForegroundWindow},
        {"USER32.dll", "PeekMessageA", PeekMessageA},
        {"USER32.dll", "GetMessageA", GetMessageA},
        {"USER32.dll", "WaitMessage", WaitMessage},
        {"USER32.dll", "TranslateMessage", TranslateMessage},
        {"USER32.dll", "DispatchMessageA", DispatchMessageA},
        {"USER32.dll", "SendMessageA", SendMessageA},
        {"USER32.dll", "PostMessageA", PostMessageA},
        {"USER32.dll", "PostQuitMessage", PostQuitMessage},
        {"USER32.dll", "RegisterWindowMessageA", RegisterWindowMessageA},
        {"USER32.dll", "MessageBoxA", MessageBoxA},
        {"USER32.dll", "LoadCursorA", LoadCursorA},
        {"USER32.dll", "LoadIconA", LoadIconA},
        {"USER32.dll", "GetCursor", GetCursor},
        {"USER32.dll", "SetCursor", SetCursor},
        {"USER32.dll", "GetCursorPos", GetCursorPos},
        {"USER32.dll", "SetCursorPos", accept_2},
        {"USER32.dll", "ClipCursor", accept_1},
        {"USER32.dll", "SetCapture", accept_1},
        {"USER32.dll", "ReleaseCapture", ReleaseCapture},
        {"USER32.dll", "GetAsyncKeyState", GetAsyncKeyState},
        {"USER32.dll", "GetKeyboardState", GetKeyboardState},
        {"USER32.dll", "MapVirtualKeyA", MapVirtualKeyA},
        {"USER32.dll", "GetKeyNameTextA", GetKeyNameTextA},
        {"USER32.dll", "ToAscii", ToAscii},
        {"USER32.dll", "GetSystemMetrics", GetSystemMetrics},
        {"USER32.dll", "SystemParametersInfoA", SystemParametersInfoA},
        {"USER32.dll", "EnumDisplaySettingsA", EnumDisplaySettingsA},
        {"USER32.dll", "GetDC", GetDC},
        {"USER32.dll", "ReleaseDC", accept_2},
        {"USER32.dll", "wsprintfA", wsprintfA},
        {"USER32.dll", "wvsprintfA", wvsprintfA},
        {"GDI32.dll", "GetDeviceCaps", GetDeviceCaps},
        {"GDI32.dll", "GetStockObject", GetStockObject},
    };
    import_register(entries, std::size(entries));
}
