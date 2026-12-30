#include "host.h"
#include "imports.h"
#include "memory.h"
#include "threads.h"
#include <algorithm>
#include <vector>

// DirectInput 8 (IDirectInput8A, IDirectInputDevice8A): the system keyboard and mouse, with immediate and buffered
// data in DirectInput's own standard layouts (c_dfDIKeyboard, c_dfDIMouse, c_dfDIMouse2).
namespace
{
constexpr uint32_t di_buffer_overflow = 1;
constexpr uint32_t dierr_notacquired = 0x8007000cu, dierr_invalidparam = 0x80070057u, dierr_devicenotreg = 0x80040154u;

struct Device : Com_object
{
    Input_kind kind = Input_kind::keyboard;
    bool acquired = false;
    bool exclusive = false;
    uint32_t data_size = 0;
    uint32_t buffer_size = 0;
    uint64_t next_event = 0;   // the first buffered event not read yet
    int32_t read_x = 0, read_y = 0, read_wheel = 0;
};

struct Direct_input : Com_object
{
};

uint32_t vtable_input = 0, vtable_device = 0;

const Guid keyboard_guid = {0x6f1d2b61, 0xd5a0, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
const Guid mouse_guid = {0x6f1d2b60, 0xd5a0, 0x11cf, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};

void write_instance(Cpu& c, uint32_t at, Input_kind kind)
{
    const uint32_t size = c.rd32(at) ? c.rd32(at) : 0x244;
    const bool keyboard = kind == Input_kind::keyboard;
    const Guid& guid = keyboard ? keyboard_guid : mouse_guid;
    std::memset(c.host(at), 0, size);
    c.wr32(at, size);
    std::memcpy(c.host(at + 0x04), &guid, 16);
    std::memcpy(c.host(at + 0x14), &guid, 16);
    c.wr32(at + 0x24, keyboard ? 0x413 : 0x212);
    guest_write_string(at + 0x28, keyboard ? "Keyboard" : "Mouse", 260);
    guest_write_string(at + 0x12c, keyboard ? "Keyboard" : "Mouse", 260);
}

uint32_t input_create_device(Cpu& c)
{
    const Guid guid = guest_guid(arg(c, 1));
    if (!(guid == keyboard_guid) && !(guid == mouse_guid))
    {
        log_line("DirectInput device %s: reported as not registered", guid_text(guid).c_str());
        return ret_stdcall(c, dierr_devicenotreg, 4);
    }
    Device* device = new Device;
    log_line("DirectInput: %s opened", guid == keyboard_guid ? "keyboard" : "mouse");
    device->kind = guid == keyboard_guid ? Input_kind::keyboard : Input_kind::mouse;
    c.wr32(arg(c, 2), com_wrap(device, vtable_device));
    return ret_stdcall(c, S_OK, 4);
}

uint32_t input_enum_devices(Cpu& c)
{
    const uint32_t type = arg(c, 1), callback = arg(c, 2), context = arg(c, 3);
    const uint32_t instance = heap_alloc(0x244, true);
    struct Listed
    {
        Input_kind kind;
        uint32_t device_class, device_type;
    };
    for (const Listed& listed : {Listed{Input_kind::mouse, 2, 0x12}, Listed{Input_kind::keyboard, 3, 0x13}})
    {
        if (type && type != listed.device_class && type != listed.device_type)
            continue;
        write_instance(c, instance, listed.kind);
        if (!call_guest(callback, {instance, context}, true))
            break;
    }
    heap_free(instance);
    return ret_stdcall(c, S_OK, 5);
}

uint32_t input_get_device_status(Cpu& c)
{
    const Guid guid = guest_guid(arg(c, 1));
    return ret_stdcall(c, guid == keyboard_guid || guid == mouse_guid ? S_OK : 1, 2);
}

uint32_t device_get_capabilities(Cpu& c)
{
    const Device* device = com_this<Device>(c);
    const uint32_t caps = arg(c, 1);
    std::memset(c.host(caps + 4), 0, c.rd32(caps) - 4);
    const bool keyboard = device->kind == Input_kind::keyboard;
    c.wr32(caps + 4, 1); // DIDC_ATTACHED
    c.wr32(caps + 8, keyboard ? 0x413 : 0x212);
    c.wr32(caps + 12, keyboard ? 0 : 3);
    c.wr32(caps + 16, keyboard ? 128 : 5);
    return ret_stdcall(c, S_OK, 2);
}

uint32_t device_get_info(Cpu& c)
{
    write_instance(c, arg(c, 1), com_this<Device>(c)->kind);
    return ret_stdcall(c, S_OK, 2);
}

uint32_t device_set_data_format(Cpu& c)
{
    Device* device = com_this<Device>(c);
    device->data_size = c.rd32(arg(c, 1) + 12);
    const bool known = device->kind == Input_kind::keyboard ? device->data_size == 256 : device->data_size == 16 || device->data_size == 20;
    if (!known)
        fatal("A DirectInput data format of %u bytes has no native implementation yet", device->data_size);
    return ret_stdcall(c, S_OK, 2);
}

uint32_t device_set_property(Cpu& c)
{
    Device* device = com_this<Device>(c);
    const uint32_t property = arg(c, 1), value = c.rd32(arg(c, 2) + 16);
    if (property == 1) // DIPROP_BUFFERSIZE
        device->buffer_size = value;
    else if (property != 2 || value != 1) // DIPROP_AXISMODE, relative
        fatal("DirectInput property %u = %u has no native implementation yet", property, value);
    return ret_stdcall(c, S_OK, 3);
}

uint32_t device_get_property(Cpu& c)
{
    Device* device = com_this<Device>(c);
    const uint32_t property = arg(c, 1), at = arg(c, 2) + 16;
    if (property == 1)
        c.wr32(at, device->buffer_size);
    else if (property == 3) // DIPROP_GRANULARITY: one wheel notch, or one count for the movement axes
        c.wr32(at, c.rd32(arg(c, 2) + 8) == 8 ? 120 : 1);
    else
        fatal("Reading DirectInput property %u has no native implementation yet", property);
    return ret_stdcall(c, S_OK, 3);
}

uint32_t device_set_cooperative_level(Cpu& c)
{
    com_this<Device>(c)->exclusive = (arg(c, 2) & 1) != 0;
    return ret_stdcall(c, S_OK, 3);
}

uint32_t device_acquire(Cpu& c)
{
    Device* device = com_this<Device>(c);
    if (device->acquired)
        return ret_stdcall(c, 1, 1); // S_FALSE
    device->acquired = true;
    log_line("DirectInput: %s in use%s", device->kind == Input_kind::keyboard ? "keyboard" : "mouse", device->exclusive ? ", exclusive" : "");
    device->next_event = host_input_end(device->kind);
    if (device->kind == Input_kind::mouse)
    {
        host_mouse_motion(device->read_x, device->read_y, device->read_wheel);
        host_capture_mouse(device->exclusive);
    }
    return ret_stdcall(c, S_OK, 1);
}

uint32_t device_unacquire(Cpu& c)
{
    Device* device = com_this<Device>(c);
    if (device->acquired && device->kind == Input_kind::mouse)
        host_capture_mouse(false);
    device->acquired = false;
    return ret_stdcall(c, S_OK, 1);
}

uint32_t device_get_state(Cpu& c)
{
    Device* device = com_this<Device>(c);
    const uint32_t size = arg(c, 1), out = arg(c, 2);
    if (!device->acquired)
        return ret_stdcall(c, dierr_notacquired, 3);
    if (size != device->data_size)
        return ret_stdcall(c, dierr_invalidparam, 3);
    if (device->kind == Input_kind::keyboard)
    {
        host_keyboard_state(c.host(out));
        return ret_stdcall(c, S_OK, 3);
    }
    std::memset(c.host(out), 0, size);
    int32_t x, y, wheel;
    host_mouse_motion(x, y, wheel);
    c.wr32(out, (uint32_t)(x - device->read_x));
    c.wr32(out + 4, (uint32_t)(y - device->read_y));
    c.wr32(out + 8, (uint32_t)(wheel - device->read_wheel));
    device->read_x = x;
    device->read_y = y;
    device->read_wheel = wheel;
    for (uint32_t button = 0; button < size - 12; ++button)
        c.wr8(out + 12 + button, host_mouse_button(button) ? 0x80 : 0);
    return ret_stdcall(c, S_OK, 3);
}

// Buffered events as DIDEVICEOBJECTDATA. Without an output array the events are only counted and dropped.
uint32_t device_get_data(Cpu& c)
{
    Device* device = com_this<Device>(c);
    const uint32_t size = arg(c, 1), out = arg(c, 2), count = arg(c, 3);
    const bool peek = (arg(c, 4) & 1) != 0;
    if (!device->acquired)
        return ret_stdcall(c, dierr_notacquired, 5);
    if (!device->buffer_size)
        return ret_stdcall(c, 0x80040207u, 5); // DIERR_NOTBUFFERED
    const uint64_t end = host_input_end(device->kind);
    const bool overflow = end - device->next_event > device->buffer_size;
    uint64_t at = overflow ? end - device->buffer_size : device->next_event;
    uint32_t taken = 0;
    for (const uint32_t wanted = c.rd32(count); taken < wanted && at < end; ++at, ++taken)
    {
        Input_event event;
        if (!host_input_event(device->kind, at, event))
            fatal("Buffered input was dropped before the game read it");
        if (!out)
            continue;
        const uint32_t entry = out + taken * size;
        c.wr32(entry, event.offset);
        c.wr32(entry + 4, event.data);
        c.wr32(entry + 8, event.time);
        c.wr32(entry + 12, (uint32_t)at);
        if (size >= 20)
            c.wr32(entry + 16, 0);
    }
    c.wr32(count, taken);
    if (!peek)
        device->next_event = at;
    return ret_stdcall(c, overflow ? di_buffer_overflow : S_OK, 5);
}

uint32_t device_set_event_notification(Cpu& c)
{
    host_input_signal(com_this<Device>(c)->kind, arg(c, 1));
    return ret_stdcall(c, S_OK, 2);
}

uint32_t device_poll(Cpu& c)
{
    return ret_stdcall(c, com_this<Device>(c)->acquired ? 1 : dierr_notacquired, 1); // DI_NOEFFECT: neither device needs polling
}

uint32_t DirectInput8Create(Cpu& c)
{
    if (arg(c, 4))
        fatal("DirectInput8Create with aggregation");
    c.wr32(arg(c, 3), com_wrap(new Direct_input, vtable_input));
    return ret_stdcall(c, S_OK, 5);
}
}

void dinput_register()
{
    vtable_input = com_vtable("IDirectInput8A",
                              {"QueryInterface", "AddRef", "Release", "CreateDevice", "EnumDevices", "GetDeviceStatus", "RunControlPanel", "Initialize", "FindDevice",
                               "EnumDevicesBySemantics", "ConfigureDevices"},
                              {{"AddRef", com_add_ref}, {"Release", com_release}, {"CreateDevice", input_create_device}, {"EnumDevices", input_enum_devices},
                               {"GetDeviceStatus", input_get_device_status}});
    vtable_device = com_vtable("IDirectInputDevice8A",
                               {"QueryInterface", "AddRef", "Release", "GetCapabilities", "EnumObjects", "GetProperty", "SetProperty", "Acquire", "Unacquire", "GetDeviceState",
                                "GetDeviceData", "SetDataFormat", "SetEventNotification", "SetCooperativeLevel", "GetObjectInfo", "GetDeviceInfo", "RunControlPanel", "Initialize",
                                "CreateEffect", "EnumEffects", "GetEffectInfo", "GetForceFeedbackState", "SendForceFeedbackCommand", "EnumCreatedEffectObjects", "Escape", "Poll",
                                "SendDeviceData", "EnumEffectsInFile", "WriteEffectToFile", "BuildActionMap", "SetActionMap", "GetImageInfo"},
                               {{"AddRef", com_add_ref}, {"Release", com_release}, {"GetCapabilities", device_get_capabilities}, {"GetProperty", device_get_property},
                                {"SetProperty", device_set_property}, {"Acquire", device_acquire}, {"Unacquire", device_unacquire}, {"GetDeviceState", device_get_state},
                                {"GetDeviceData", device_get_data}, {"SetDataFormat", device_set_data_format}, {"SetEventNotification", device_set_event_notification},
                                {"SetCooperativeLevel", device_set_cooperative_level}, {"GetDeviceInfo", device_get_info}, {"Poll", device_poll}});
    static const Import_entry entries[] =
    {
        {"DINPUT8.dll", "DirectInput8Create", DirectInput8Create},
    };
    import_register(entries, std::size(entries));
}
