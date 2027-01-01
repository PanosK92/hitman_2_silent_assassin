#include "camera.h"
#include "wheel.h"
#include "gpu.h"
#include "occluders.h"
#include "host.h"
#include "imports.h"
#include <SDL3/SDL.h>
#include <windows.h>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

// HM2StickCamera follows the player. Cutscenes, the scope, binoculars and first person have cameras of their own, which
// keep the original's angle and place.

namespace
{
constexpr uint32_t follow_update = 0x004f2ec0, follow_update_slot = 0x00652bc4;
constexpr uint32_t follow_leave = 0x004f2ea0, follow_leave_slot = 0x00652c28;
constexpr uint32_t set_angle = 0x0042ed40; // of a camera, in degrees
constexpr uint32_t farthest = 0x00645bb8;  // the most the follow camera may be away, a constant other code reads too

// In the follow camera: the camera it moves, and the distance it is after in centimetres. In that camera: its angle in radians.
constexpr uint32_t moved_camera = 0x6e, wanted_distance = 0x12c, angle = 0x58;

uint32_t angle_set = 0;      // what this file last set, as the game holds it
uint32_t angle_original = 0; // what the game had before that

void change_angle(Cpu& c, uint32_t camera, float degrees)
{
    c.r[1] = camera;
    call_guest(set_angle, {std::bit_cast<uint32_t>(degrees)}, true);
    angle_set = c.rd32(camera + angle);
}

// The interface's windows are placed in front of the camera by its angle, and work their place out again only when they
// move. These draw them; each also does so when the angle is another than at the window's last drawing.
constexpr uint32_t window_draw = 0x004b8e80, text_draw = 0x004bf570, outlined_draw = 0x00562510;
constexpr uint32_t window_draw_slots[] = {0x0064d2b4, 0x0064d50c, 0x0064ea64, 0x0064eccc, 0x0064ef34, 0x0064ff24, 0x0065045c};
constexpr uint32_t text_draw_slot = 0x0064f46c, outlined_draw_slot = 0x0065b5f4;
constexpr uint32_t place_outdated = 0x95; // in a window, one byte

template<uint32_t draw> uint32_t draw_window(Cpu& c)
{
    static std::unordered_map<uint32_t, uint32_t> drawn_angles;
    const uint32_t self = c.r[1], now = c.rd32(arg(c, 1) + angle);
    uint32_t& drawn = drawn_angles[self];
    if (drawn != now)
        c.wr8(self + place_outdated, 1);
    drawn = now;
    call_guest(draw, {arg(c, 0), arg(c, 1), arg(c, 2), arg(c, 3)}, true);
    return ret_stdcall(c, 0, 4);
}

// RenderD3D.dll starts drawing a view with this method; the camera is its first argument.
constexpr uint32_t start_view = 0x10017610;
constexpr uint32_t start_view_slots[] = {0x10042308, 0x10042c40};
constexpr uint32_t node = 8, node_position = 0x24, node_parent = 0x50; // of a camera; a node starts with the images of its z, y and x

Camera_view current_view;

Camera_view view_of(Cpu& c, uint32_t camera)
{
    auto value = [&](uint32_t at) { return std::bit_cast<float>(c.rd32(at)); };
    Camera_view view;
    float turn[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    for (uint32_t at = c.rd32(camera + node); at; at = c.rd32(at + node_parent))
    {
        // From the node into its parent.
        auto carry = [&](float* vector, bool place)
        {
            float carried[3];
            for (uint32_t i = 0; i < 3; ++i)
                carried[i] = vector[0] * value(at + 24 + i * 4) + vector[1] * value(at + 12 + i * 4) + vector[2] * value(at + i * 4) + (place ? value(at + node_position + i * 4) : 0);
            std::copy(carried, carried + 3, vector);
        };
        for (float* axis : turn)
            carry(axis, false);
        carry(view.position, true);
        view.known = true;
    }
    // The renderer's world has x and z the other way around.
    std::swap(view.position[0], view.position[2]);
    for (int axis = 0; axis < 3; ++axis)
    {
        for (int i = 0; i < 3; ++i)
            view.axes[axis][i] = turn[axis][2 - i];
    }
    return view;
}

uint32_t start_view_watched(Cpu& c)
{
    const uint32_t self = c.r[1];
    current_view = view_of(c, arg(c, 0));
    c.r[1] = self;
    const uint32_t result = call_guest(start_view, {arg(c, 0), arg(c, 1)}, true);
    return ret_stdcall(c, result, 2);
}

// A camera's method that walks the level and draws what lies inside the planes of its view. Each plane is its normal and
// distance inwards, across, up and ahead of the camera, and a list holds the numbers of those that count.
constexpr uint32_t draw_level = 0x00433990;
constexpr uint32_t draw_level_slots[] = {0x0063e7a0, 0x00651e38, 0x00652198, 0x006524e8, 0x00652ab8};
constexpr uint32_t own_root = 0x1c, plane_count = 0x78, plane_list = 0x7c, planes = 0xac, most_planes = 8;

// Methods of RenderD3D.dll: the end of a view, and the drawing of a node's model as it is and in a pose.
constexpr uint32_t end_view = 0x10017b80, draw_model = 0x100175d0, draw_pose = 0x10017590;
constexpr uint32_t end_view_slots[] = {0x1004230c, 0x10042c44};
constexpr uint32_t draw_model_slots[] = {0x10042454, 0x10042d8c}, draw_pose_slots[] = {0x10042458, 0x10042d90};
constexpr uint32_t draw_node = 0x005bcaf0;
uint32_t level_camera = 0; // while it draws the level
std::vector<uint32_t> level_planes; // the numbers of those of its view, before it is stretched
float level_light[3];               // the way the light falls, across, up and ahead of it
std::unordered_set<uint32_t> drawn_nodes; // of the level

// Something outside the view can still throw its shadow into it. The view stretched towards the light holds everything that
// does: it is the view without the planes that lie on the light's side.
uint32_t draw_level_with_casters(Cpu& c)
{
    const uint32_t self = c.r[1], count = c.rd32(self + plane_count);
    // The camera of the interface draws a tree of its own, in which nothing casts.
    if (c.rd32(self + own_root))
        return ret_stdcall(c, call_guest(draw_level, {arg(c, 0)}, true), 1);
    float light[3];
    uint32_t list[most_planes], kept = 0;
    const bool stretch = count <= most_planes && gpu_shadow_light(light);
    level_planes.clear();
    if (stretch)
    {
        const Camera_view view = view_of(c, self);
        float to_light[3] = {};
        for (int i = 0; i < 3; ++i)
        {
            for (int axis = 0; axis < 3; ++axis)
                to_light[axis] -= light[i] * view.axes[axis][i];
        }
        for (int axis = 0; axis < 3; ++axis)
            level_light[axis] = -to_light[axis];
        for (uint32_t i = 0; i < count; ++i)
        {
            list[i] = c.rd32(self + plane_list + i * 4);
            level_planes.push_back(list[i]);
            float towards = 0;
            for (uint32_t k = 0; k < 3; ++k)
                towards += std::bit_cast<float>(c.rd32(self + planes + list[i] * 16 + k * 4)) * to_light[k];
            if (towards >= 0)
                c.wr32(self + plane_list + kept++ * 4, list[i]);
        }
        c.wr32(self + plane_count, kept);
    }
    occluders_collect(c);
    level_camera = self;
    drawn_nodes.clear();
    c.r[1] = self;
    const uint32_t result = call_guest(draw_level, {arg(c, 0)}, true);
    level_camera = 0;
    if (stretch)
    {
        for (uint32_t i = 0; i < count; ++i)
            c.wr32(self + plane_list + i * 4, list[i]);
        c.wr32(self + plane_count, count);
    }
    return ret_stdcall(c, result, 1);
}

// Bodies take their pose as the game draws them. Have it draw those that it passed over in rooms out of sight as well, as it
// does what a camera carries with it (0x42e820). Walls hide them in the picture. Each costs a tenth of a millisecond, so only
// those near enough to notice, whose shadow can fall into the view: it is short, as they stand on something.
void draw_passed_over(Cpu& c, uint32_t camera, uint32_t renderer)
{
    struct Pending
    {
        const Posed_occluder* object;
        float at[3];
    };
    static std::vector<Pending> pending;
    pending.clear();
    constexpr float reach = 6000, shadow_length = 1500;
    const Camera_view view = view_of(c, camera);
    for (const Posed_occluder& object : occluders_posed())
    {
        if (drawn_nodes.contains(object.node))
            continue;
        Pending one = {&object, {}};
        float centre[3] = {};
        for (int axis = 0; axis < 3; ++axis)
        {
            for (int i = 0; i < 3; ++i)
            {
                one.at[axis] += (object.position[i] - view.position[i]) * view.axes[axis][i];
                centre[axis] += (object.centre[i] - view.position[i]) * view.axes[axis][i];
            }
        }
        bool inside = object.anywhere || std::hypot(centre[0], centre[1], centre[2]) - object.radius < reach;
        for (size_t i = 0; i < level_planes.size() && inside && !object.anywhere; ++i)
        {
            const uint32_t plane = camera + planes + level_planes[i] * 16;
            float distance = c.rdf32(plane + 12), nearer = 0;
            for (uint32_t k = 0; k < 3; ++k)
            {
                distance += centre[k] * c.rdf32(plane + k * 4);
                nearer += level_light[k] * c.rdf32(plane + k * 4) * shadow_length;
            }
            inside = distance + std::max(nearer, 0.0f) >= -object.radius;
        }
        if (inside)
            pending.push_back(one);
    }
    const uint32_t stack = c.r[4], turn = stack - 48, position = stack - 12;
    c.r[4] = turn;
    for (const Pending& one : pending)
    {
        // The images of z, y and x, as in a node.
        for (uint32_t i = 0; i < 9; ++i)
        {
            const float* from = one.object->turn + (2 - i / 3) * 3;
            const float* axis = view.axes[i % 3];
            c.wrf32(turn + i * 4, from[0] * axis[0] + from[1] * axis[1] + from[2] * axis[2]);
        }
        for (uint32_t i = 0; i < 3; ++i)
            c.wrf32(position + i * 4, one.at[i]);
        c.r[1] = one.object->node;
        call_guest(draw_node, {renderer, camera, turn, position, 0}, true);
    }
    c.r[4] = stack;
}

uint32_t draw_model_watched(Cpu& c)
{
    if (level_camera)
        drawn_nodes.insert(arg(c, 0));
    return ret_stdcall(c, call_guest(draw_model, {arg(c, 0), arg(c, 1), arg(c, 2)}, true), 3);
}

uint32_t draw_pose_watched(Cpu& c)
{
    if (level_camera)
        drawn_nodes.insert(arg(c, 0));
    return ret_stdcall(c, call_guest(draw_pose, {arg(c, 0), arg(c, 1), arg(c, 2), arg(c, 3)}, true), 4);
}

uint32_t end_view_watched(Cpu& c)
{
    const uint32_t renderer = c.r[1];
    if (level_camera)
        draw_passed_over(c, std::exchange(level_camera, 0), renderer);
    c.r[1] = renderer;
    return ret_stdcall(c, call_guest(end_view, {}, true), 0);
}

float degrees_of(uint32_t radians)
{
    return std::bit_cast<float>(radians) * 57.2957795f;
}

struct Orbit
{
    uint32_t player = 0, root = 0;
    float offset = 0, facing = 0;
    bool moving = false;
    uint64_t last_input = 0;
};
Orbit orbit;

uint32_t player_root(Cpu& c, uint32_t player)
{
    const uint32_t model = player ? c.rd32(player + node) : 0;
    return model ? c.rd32(model + node_parent) : 0;
}

float yaw(Cpu& c, uint32_t root)
{
    return std::atan2(c.rdf32(root + 8), c.rdf32(root));
}

// The upright movement node uses a mirrored XZ basis. Its parent carries the level transform.
void face(Cpu& c, uint32_t root, float target)
{
    const float x = std::cos(target), z = std::sin(target);
    c.wrf32(root, x);
    c.wrf32(root + 8, z);
    c.wrf32(root + 24, z);
    c.wrf32(root + 32, -x);
}

// Bound the angular speed on a reversal, then ease out near the target.
// Integrate the constant and exponential parts across the join in one tick.
float turn_towards(float offset, float target, float seconds)
{
    constexpr float pi = 3.14159265f;
    constexpr float speed = 7.0f * pi, rate = 24.0f, threshold = speed / rate;
    float turn = std::remainder(target - offset, 2 * pi);
    // Both directions are equally short at 180 degrees. Ignore rounding noise.
    if (turn < -pi + 0.01f)
        turn += 2 * pi;
    const float distance = std::abs(turn);
    const float cruise = std::min(seconds, std::max(0.0f, (distance - threshold) / speed));
    const float left = (distance - speed * cruise) * std::exp(-rate * (seconds - cruise));
    return left < 0.005f ? target : std::remainder(target - std::copysign(left, turn), 2 * pi);
}

// The HUD tests IS_OpenSelection at 0x5355da and IS_CloseSelection at
// 0x536481. Only change those two actions. The original input method
// still handles Quick Inventory, cancel and mouse input in all menus.
constexpr uint32_t action_down = 0x409230;
uint32_t inventory_key(Cpu& c)
{
    const uint32_t caller = c.rd32(c.r[4]);
    bool down_event;
    if (game->options.modern_inventory && wheel_action(caller, down_event))
        return ret_stdcall(c, down_event, 2);
    if (caller != 0x5355dd && caller != 0x536484)
        return action_down;
    static bool held = false;
    const bool down = host_virtual_key_down(VK_TAB);
    const bool pressed = down && !held && !host_virtual_key_down(VK_MENU) && !host_virtual_key_down(VK_CONTROL) && !host_virtual_key_down(VK_SHIFT);
    held = down;
    if (pressed)
        return ret_stdcall(c, 1, 2);
    if (!game->options.hold_to_aim || caller == 0x536484)
        return action_down;
    return ret_stdcall(c, 0, 2);
}

// With Fire up, 0x51ada0 tracks the crosshair using 0x51b1e0 for 0x800
// game ticks after the last shot. Keep that aim pose alive while holding
// the button. Leave trigger edges, weapon state and ammo to the game.
struct Aim
{
    uint32_t player = 0, stamp = 0;
    float zoom = 0;
    uint64_t last_update = 0;
};
Aim aim;

bool firearm(Cpu& c, uint32_t player)
{
    if (!c.rd8(player + 0xc95))
        return false;
    const uint32_t controller = c.r[1];
    auto query = [&](uint32_t object, uint32_t slot)
    {
        c.r[1] = object;
        return call_guest(c.rd32(c.rd32(object) + slot), {}, true);
    };
    const uint32_t gun = query(player, 0x4dc);
    const uint32_t type = gun ? query(gun, 0x32c) : 0;
    const bool can_aim = type && (query(type, 0x308) & 0xff);
    c.r[1] = controller;
    return can_aim;
}

bool aim_input(Cpu& c, uint32_t player)
{
    const bool active = c.rd32(player + 0x11f0) == 3 && !c.rd8(player + 0x11ee) &&
                        host_mouse_button(1) && firearm(c, player);
    const uint32_t time = c.rd32(c.rd32(0x6a6c5c) + 0x38);
    if (active)
    {
        aim.player = player;
        aim.stamp = time;
        c.wr32(player + 0xd7a, time);
    }
    else if (aim.player)
    {
        if (aim.player == player && c.rd32(player + 0xd7a) == aim.stamp)
            c.wr32(player + 0xd7a, time - 0x801);
        aim.player = 0;
    }
    return active;
}

float aim_fov(float degrees)
{
    const uint64_t now = SDL_GetTicksNS();
    const float dt = std::min(0.05f, float(now - aim.last_update) * 1e-9f);
    aim.last_update = now;
    aim.zoom = std::clamp(aim.zoom + (aim.player ? 1 : -1) * dt / 0.16f, 0.0f, 1.0f);
    const float smooth = aim.zoom * aim.zoom * (3 - 2 * aim.zoom);
    return degrees * (1.0f - 0.16f * smooth);
}

// Movement runs before the weapon update, so the player's stored trigger
// still belongs to the last tick. Read the same mapped FireWeapon action
// as 0x51abd0, including its caller tag, before the first shot is aimed.
bool firing(Cpu& c, uint32_t player)
{
    if (!(c.rd32(player + 0x440) & 0x01000000))
        return false;
    const uint32_t controller = c.r[1], input = c.rd32(c.rd32(0x6a6c5c) + 0x1704);
    c.r[1] = input;
    const uint32_t down = call_guest(c.rd32(c.rd32(input) + 0x2c), {c.rd32(player + 0xccc), 0x51abfd}, true);
    c.r[1] = controller;
    return (down & 0xff) != 0;
}

// HM2's third-person input reads four directions from the controller, then
// applies run, sneak and other restrictions. Give it forward in the new basis.
constexpr uint32_t movement = 0x527060;
uint32_t player_input(Cpu& c)
{
    const uint32_t controller = c.r[1], player = c.rd32(controller + 4);
    const bool aiming = game->options.hold_to_aim && player && aim_input(c, player);
    if (!player || player != orbit.player || player_root(c, player) != orbit.root)
        return movement;
    const uint32_t keys = c.rd32(controller + 8);
    const int side = ((keys & 4) != 0) - ((keys & 8) != 0), forward = ((keys & 1) != 0) - ((keys & 2) != 0);
    const bool shooting = aiming || firing(c, player);
    const uint64_t now = SDL_GetTicksNS();
    const float elapsed = float(now - orbit.last_input) * 1e-9f;
    orbit.last_input = now;
    orbit.moving = shooting || side || forward;
    if (!orbit.moving)
        return movement;
    // A pause or camera change isn't time spent steering. Keep aiming immediate.
    const float dt = elapsed > 0.1f ? 1.0f / 60.0f : elapsed;
    // The stock controller still gates movement. Keep the stick's exact
    // heading in free orbit instead of snapping it to eight WASD directions.
    float x, y;
    const float heading = host_move_stick(x, y) ? std::atan2(-x, -y) : std::atan2((float)side, (float)forward);
    const float offset = shooting ? 0.0f : turn_towards(orbit.offset, heading, dt);
    if (offset != orbit.offset)
    {
        face(c, orbit.root, yaw(c, orbit.root) - orbit.offset + offset);
        orbit.offset = offset;
    }
    if (shooting || (keys & 15) == 1)
        return movement;
    c.wr32(controller + 8, (keys & ~15u) | 1);
    const uint32_t result = call_guest(movement, {}, true);
    c.wr32(controller + 8, keys);
    return ret_stdcall(c, result, 0);
}

// The stock camera measures distance, probes walls and sets pitch relative to the
// player. Present the orbit heading only while it runs, then restore the body.
void orbit_camera(Cpu& c, uint32_t self)
{
    const uint32_t player = c.rd32(self + 0x8e), root = player_root(c, player);
    if (!root || !c.rd8(self + 0x84) || c.rd8(player + 0x11ee) || c.rd32(player + 0x11f0) != 3 ||
        c.rdf32(root) * c.rdf32(root + 32) - c.rdf32(root + 8) * c.rdf32(root + 24) > -0.999f)
    {
        orbit = {};
        call_guest(follow_update, {}, true);
        return;
    }
    const float body = yaw(c, root);
    if (player != orbit.player || root != orbit.root)
        orbit = {player, root, 0, body};
    const float heading = body - orbit.offset;
    // While idle the game applies mouse yaw to the actor. Keep that change in
    // the camera alone. Moving or firing lets the actor turn too.
    if (orbit.moving)
        orbit.facing = body;
    else
        orbit.offset = std::remainder(orbit.facing - heading, 6.2831853f);
    if (orbit.offset != 0)
        face(c, root, heading);
    call_guest(follow_update, {}, true);
    if (orbit.offset != 0)
        face(c, root, orbit.facing);
}

struct Flight
{
    uint32_t player = 0, root = 0, tick = 0;
    float position[3] = {};
    bool wait_for_ctrl_release = false;
    uint32_t descending_since = 0;
};
Flight flight;

// Apply the translation to the same parent that 0x45da20 places after
// collision. Keep an independent position so the next floor test cannot
// pull 47 out of the air. Never change the scene's collision flags.
void fly(Cpu& c, uint32_t self)
{
    const uint32_t player = c.rd32(self + 0x8e), root = player_root(c, player);
    if (!root || !c.rd8(self + 0x84) || c.rd8(player + 0x11ee) ||
        c.rd32(player + 0x11f0) != 3 || c.rdf32(player + 0xd72) <= 0)
    {
        flight = {};
        return;
    }
    const uint32_t now = c.rd32(c.rd32(0x6a6c5c) + 0x38);
    if (!game->options.cheat_noclip)
    {
        // Restore normal movement immediately. Let the first landing
        // resolve before removing the protection from fall damage.
        const float y = c.rdf32(root + node_position + 4);
        if (now != flight.tick && y < flight.position[1])
            flight.descending_since = now;
        if (player != flight.player || root != flight.root || now - flight.tick > 4096 ||
            now - (flight.descending_since ? flight.descending_since : flight.tick) > 150)
            flight = {};
        else
            flight.position[1] = y;
        return;
    }
    if (player != flight.player || root != flight.root || now - flight.tick > 1024 || flight.descending_since)
    {
        flight = {player, root, now};
        flight.wait_for_ctrl_release = host_virtual_key_down(VK_CONTROL);
        for (uint32_t i = 0; i < 3; ++i)
            flight.position[i] = c.rdf32(root + node_position + i * 4);
    }
    const float dt = std::min(now - flight.tick, 100u) / 1024.0f;
    flight.tick = now;
    const bool ctrl = host_virtual_key_down(VK_CONTROL);
    if (!ctrl)
        flight.wait_for_ctrl_release = false;
    const uint32_t db = c.rd32(c.rd32(0x6a6c5c) + 0x98);
    if (!c.rd8(db + 0xb9c) && !wheel_open() && !host_virtual_key_down(VK_MENU))
    {
        const float forward = float(host_virtual_key_down('W') - host_virtual_key_down('S'));
        const float left = float(host_virtual_key_down('A') - host_virtual_key_down('D'));
        const float up = float(host_virtual_key_down(VK_SPACE) - (ctrl && !flight.wait_for_ctrl_release));
        const float length = std::sqrt(forward * forward + left * left + up * up);
        const float step = dt * (host_virtual_key_down(VK_SHIFT) ? 2000.0f : 600.0f) / std::max(1.0f, length);
        const float heading = yaw(c, root) - (orbit.root == root ? orbit.offset : 0);
        // The camera looks down the negative X axis of the movement node.
        const float x = -std::cos(heading), z = -std::sin(heading);
        flight.position[0] += step * (x * forward - z * left);
        flight.position[1] += step * up;
        flight.position[2] += step * (z * forward + x * left);
    }
    for (uint32_t i = 0; i < 3; ++i)
        c.wrf32(root + node_position + i * 4, flight.position[i]);
}

uint32_t update(Cpu& c)
{
    const uint32_t self = c.r[1], camera = c.rd32(self + moved_camera);
    if (camera && (game->options.cheat_noclip || flight.player))
        fly(c, self);
    const float scale = game->options.camera_distance / original_camera_distance;
    const uint32_t distance = c.rd32(self + wanted_distance), limit = c.rd32(farthest);
    const uint32_t scaled = std::bit_cast<uint32_t>(std::bit_cast<float>(distance) * scale);
    c.wr32(self + wanted_distance, scaled);
    c.wr32(farthest, std::bit_cast<uint32_t>(std::bit_cast<float>(limit) * scale));
    if (game->options.modern_controls && camera)
        orbit_camera(c, self);
    else
        call_guest(follow_update, {}, true);
    c.wr32(farthest, limit);
    // The game's own zoom keys may have chosen another distance meanwhile.
    if (c.rd32(self + wanted_distance) == scaled)
        c.wr32(self + wanted_distance, distance);

    if (camera)
    {
        const uint32_t now = c.rd32(camera + angle);
        if (now != angle_set)
            angle_original = now;
        const float wanted = game->options.field_of_view == original_field_of_view ? degrees_of(angle_original) : game->options.field_of_view;
        change_angle(c, camera, game->options.hold_to_aim ? aim_fov(wanted) : wanted);
    }
    return ret_stdcall(c, 0, 0);
}

// Hands the camera on with the angle the game gave it.
uint32_t leave(Cpu& c)
{
    flight = {};
    orbit = {};
    aim = {};
    const uint32_t self = c.r[1], camera = c.rd32(self + moved_camera);
    if (camera && angle_original && c.rd32(camera + angle) == angle_set)
        change_angle(c, camera, degrees_of(angle_original));
    angle_set = angle_original = 0;
    c.r[1] = self;
    call_guest(follow_leave, {}, true);
    return ret_stdcall(c, 0, 0);
}

// 0x527be0 chooses a gait and computes 47's translation before collision.
// The controller may ask several times in one tick. Smooth only the length
// of the stride so turning, stopping and the angular output stay immediate.
uint32_t sneak_stride(Cpu& c)
{
    const bool fast = game->options.cheat_double_speed;
    if (!fast && !game->options.modern_sneaking)
        return 0x527be0;
    const uint32_t player = c.rd32(c.r[1] + 4), out = arg(c, 2);
    const uint32_t flags = c.rd32(player + 0x440);
    const bool low = (flags & 0x400) || (c.rd8(player + 0xb61) & 0x20);
    const uint32_t now = c.rd32(c.rd32(0x6a6c5c) + 0x38);
    static uint32_t previous_player = 0, previous_tick = 0;
    static float pace = 0;
    static bool rising = false;
    const bool walking = game->options.modern_sneaking && (flags & 0x1d) && !(flags & 0x882);
    const bool boost = fast && (flags & 0x1f) && !(flags & 0x880);
    if (player != previous_player || now - previous_tick > 256 || !walking)
    {
        pace = 0;
        rising = false;
    }
    const float dt = std::min(0.05f, (now - previous_tick) / 1024.0f);
    previous_player = player;
    previous_tick = now;
    if (!walking && !boost)
        return 0x527be0;

    const uint32_t result = call_guest(0x527be0, {arg(c, 0), arg(c, 1), out, arg(c, 3)}, true);
    const float x = c.rdf32(out), z = c.rdf32(out + 8);
    const float stride = std::sqrt(x * x + z * z);
    if (walking && stride > 0 && (low || rising))
    {
        const float wanted = low ? stride * 1.8f : stride;
        if (pace == 0)
            pace = stride;
        pace += (wanted - pace) * (1.0f - std::exp(-18.0f * dt));
        rising = low || std::abs(pace - stride) > 0.001f;
        c.wrf32(out, x * (pace / stride));
        c.wrf32(out + 8, z * (pace / stride));
    }
    else
        pace = stride;
    if (boost)
    {
        c.wrf32(out, c.rdf32(out) * 2);
        c.wrf32(out + 8, c.rdf32(out + 8) * 2);
    }
    return ret_stdcall(c, result, 4);
}

// 47's footfall gate already silences crouch and normal sneak. Keep it
// closed through a concurrent run request, before sound and hearing events.
uint32_t sneak_footfall(Cpu& c)
{
    if (game->options.cheat_silent_steps || (game->options.modern_sneaking && (c.rd32(c.r[1] + 0x440) & 0x400)))
        return ret_stdcall(c, 0, 1);
    return 0x51fc70;
}

void replace_method(Cpu& c, uint32_t slot, uint32_t original, const char* name, Native_function function)
{
    if (c.rd32(slot) != original)
        fatal("%s is not where this build expects it", name);
    c.wr32(slot, thunk_create(name, function));
}
}

uint32_t page_00430000(Cpu& c, uint32_t pc);
uint32_t page_005bc000(Cpu& c, uint32_t pc);
uint32_t page_005c1000(Cpu& c, uint32_t pc);

// Matrix storage and the original dot products both use Z, Y, X ordering.
// Keep single-precision stores between successive transforms.
template<typename Real, bool transpose = false>
static bool transform_axis(Cpu& c, float* v, uint32_t matrix)
{
    const Real x = v[0], y = v[1], z = v[2];
    for (uint32_t i = 0; i < 3; ++i)
    {
        const uint32_t a = matrix + (transpose ? 24 - 12 * i : 24 + 4 * i);
        const uint32_t b = matrix + (transpose ? 28 - 12 * i : 12 + 4 * i);
        const uint32_t d = matrix + (transpose ? 32 - 12 * i : 4 * i);
        v[i] = (float)(z * c.rdf32(d) + (y * c.rdf32(b) + x * c.rdf32(a)));
    }
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

uint32_t page_1002d000(Cpu& c, uint32_t pc);

// RenderD3D.dll 0x1002d6e0 transforms the three axes in place from
// the last to the first. Keep the translation for overlapping matrices.
template<typename Real>
static uint32_t transform_render_basis(Cpu& c)
{
    const uint32_t basis = c.r[1], matrix = c.r[2], sp = c.r[4] - 12;
    float axes[3][3];
    if (basis - matrix < sizeof(axes) || matrix - basis < sizeof(axes) ||
        basis - sp < 12 || sp - basis < sizeof(axes) || matrix - sp < 12 || sp - matrix < sizeof(axes))
        return page_1002d000(c, 0x1002d6e0);
    std::memcpy(axes, c.host(basis), sizeof(axes));
    for (auto& axis : axes)
        if (!transform_axis<Real>(c, axis, matrix))
            return page_1002d000(c, 0x1002d6e0);
    // The final dot products remain in popped x87 slots. The translated
    // epilogue restores the stack and sets all six arithmetic flags.
    const Real x = c.rdf32(basis), y = c.rdf32(basis + 4), z = c.rdf32(basis + 8);
    for (int i = 0; i < 3; ++i)
    {
        const Real middle = y * c.rdf32(matrix + 12 + i * 4);
        const Real pair = middle + x * c.rdf32(matrix + 24 + i * 4);
        if (i == 2)
        {
            c.st(3) = middle;
            c.st(4) = pair;
        }
        c.st(5 + i) = pair + z * c.rdf32(matrix + i * 4);
    }
    std::memcpy(c.host(basis), axes, sizeof(axes));
    c.r[4] = sp;
    c.r[0] = basis + 12;
    c.wr32(sp, matrix);
    c.wr32(sp + 4, c.r[0]);
    c.wr32(sp + 8, basis);
    return page_1002d000(c, 0x1002d80f);
}

uint32_t render_basis_page(Cpu& c, uint32_t pc)
{
    if (pc != 0x1002d6e0)
        return page_1002d000(c, pc);
    return c.fcw & 0x300 ? transform_render_basis<double>(c) : transform_render_basis<float>(c);
}

// Walk a node and its parents. Position transforms add the translation
// after each rotation. Directions only require the rotation.
template<typename Real>
static uint32_t transform_node(Cpu& c, uint32_t pc)
{
    const bool point = pc == 0x5bc3e0;
    const uint32_t vector = c.rd32(c.r[4] + 4);
    float v[3];
    std::memcpy(v, c.host(vector), sizeof(v));
    uint32_t current_node = c.r[1];
    for (;;)
    {
        if (vector - current_node < 0x54 || current_node - vector < sizeof(v) || !transform_axis<Real>(c, v, current_node))
            return page_005bc000(c, pc);
        if (point)
            for (uint32_t i = 0; i < 3; ++i)
                v[i] += c.rdf32(current_node + 0x24 + 4 * i);
        const uint32_t next = c.rd32(current_node + 0x50);
        if (!next)
            break;
        current_node = next;
    }
    std::memcpy(c.host(vector), v, sizeof(v));
    c.r[0] = 0;
    c.r[2] = point ? current_node + 0x24 : current_node;
    c.push32(c.r[2]);
    return page_005bc000(c, 0x5bc46f);
}

// The inverse routines apply each parent after returning from the next
// recursive call. Only positions subtract the node translation before
// projecting onto the three basis vectors.
template<typename Real>
static uint32_t inverse_node(Cpu& c, uint32_t pc)
{
    const bool point = pc == 0x5bc2cf;
    const uint32_t sp = c.r[4];
    const uint32_t vector = c.rd32(sp + (point ? 16 : 8));
    const uint32_t current_node = c.rd32(sp + (point ? 8 : 0));
    float v[3];
    if (vector - current_node < 0x54 || current_node - vector < sizeof(v))
        return page_005bc000(c, pc);
    std::memcpy(v, c.host(vector), sizeof(v));
    if (point)
        for (uint32_t i = 0; i < 3; ++i)
            v[i] -= c.rdf32(current_node + 0x24 + 4 * i);
    if (!transform_axis<Real, true>(c, v, current_node))
        return page_005bc000(c, pc);
    if (point)
        c.wr32(sp + 4, c.r[6] + 0x24);
    std::memcpy(c.host(vector), v, sizeof(v));
    c.r[1] = vector;
    c.r[2] = current_node;
    return page_005bc000(c, point ? 0x5bc354 : 0x5bc3d2);
}

uint32_t camera_node_page(Cpu& c, uint32_t pc)
{
    if (pc == 0x5bc2cf || pc == 0x5bc376)
        return c.fcw & 0x300 ? inverse_node<double>(c, pc) : inverse_node<float>(c, pc);
    if (pc == 0x5bc3e0 || pc == 0x5bc480)
        return c.fcw & 0x300 ? transform_node<double>(c, pc) : transform_node<float>(c, pc);
    return page_005bc000(c, pc);
}

// 0x5c0fe0 crosses a page after its prologue. 0x5c1140 starts with
// the same arguments but uses the other matrix layout.
template<typename Real, bool transpose>
static uint32_t transform_basis(Cpu& c, uint32_t pc)
{
    const uint32_t sp = c.r[4] - (transpose ? 0 : 24);
    const uint32_t out = transpose ? c.rd32(sp + 0x14) : c.r[1];
    const uint32_t in = transpose ? c.rd32(sp + 0x10) : c.r[2];
    const uint32_t matrix = c.rd32(sp + 0x1c);
    float axes[3][3];
    if (out - matrix < sizeof(axes) || matrix - out < sizeof(axes) ||
        (in != out && (out - in < sizeof(axes) || in - out < sizeof(axes))))
        return page_005c1000(c, pc);
    std::memcpy(axes, c.host(in), sizeof(axes));
    for (auto& axis : axes)
        if (!transform_axis<Real, transpose>(c, axis, matrix))
            return page_005c1000(c, pc);

    if constexpr (!transpose)
    {
        c.r[4] -= 16;
        c.push32(c.r[3]);
        c.push32(c.r[6]);
        c.wr32(sp + 0x10, in);
        c.wr32(sp + 0x14, out);
    }
    c.wr32(sp + 0xc, in + 12);
    c.wr32(sp + 8, out + 12);
    std::memcpy(c.host(out), axes, sizeof(axes));
    c.r[0] = in + 12;
    c.r[1] = out;
    c.r[2] = in;
    return page_005c1000(c, 0x5c112d);
}

uint32_t camera_basis_page(Cpu& c, uint32_t pc)
{
    if (pc == 0x5c1140)
        return c.fcw & 0x300 ? transform_basis<double, false>(c, pc) : transform_basis<float, false>(c, pc);
    if (pc == 0x5c1003)
        return c.fcw & 0x300 ? transform_basis<double, true>(c, pc) : transform_basis<float, true>(c, pc);
    return page_005c1000(c, pc);
}

template<typename Real>
static uint32_t transform_box(Cpu& c)
{
    const uint32_t sp = c.r[4], box = c.r[6], matrix = c.rd32(sp + 0x4c);
    float centre[3];
    std::memcpy(centre, c.host(box + 0x30), sizeof(centre));
    if (!transform_axis<Real>(c, centre, matrix))
        return page_00430000(c, 0x430ce0);
    for (uint32_t i = 0; i < 3; ++i)
        centre[i] += c.rdf32(box + 0x24 + 4 * i);
    if (!transform_axis<Real>(c, centre, sp + 0x7c))
        return page_00430000(c, 0x430ce0);
    c.r[3] = matrix;
    std::memcpy(c.host(sp + 0x18), centre, sizeof(centre));
    return page_00430000(c, 0x430dfc);
}

// 0x430ea5 tests a box against four planes. Evaluate each dot product
// in the guest's order and retain the float stores between projections.
// Other entries and the alternate test at 0x430fd7 stay translated.
template<typename Real>
static uint32_t test_box(Cpu& c)
{
    const uint32_t sp = c.r[4], box = c.r[6];
    c.r[0] = 0;
    c.r[1] = c.r[7];
    c.r[2] = 0;
    for (;;)
    {
        const uint32_t plane = c.r[1];
        const Real x = c.rdf32(plane - 8), y = c.rdf32(plane - 4), z = c.rdf32(plane);
        const Real distance = x * c.rdf32(sp + 0x18) + (y * c.rdf32(sp + 0x1c) + z * c.rdf32(sp + 0x20)) + c.rdf32(plane + 4);
        const Real limit = c.rdf32(sp + 0xa8);
        if (distance > limit)
        {
            c.fpush(distance);
            return page_00430000(c, 0x430ecf);
        }

        auto project = [&](uint32_t axis)
        {
            return (float)(z * c.rdf32(axis + 8) + (x * c.rdf32(axis) + y * c.rdf32(axis + 4)));
        };
        const float a = project(sp + 0x70), b = project(sp + 0x64), d = project(sp + 0x58);
        const float ax = std::abs((float)(Real(a) * c.rdf32(box + 0x40)));
        const float by = std::abs((float)(Real(b) * c.rdf32(box + 0x44)));
        const float dz = std::abs((float)(Real(d) * c.rdf32(box + 0x48)));
        const Real radius = Real(dz) + by + ax;
        if (!std::isfinite(distance) || !std::isfinite(radius))
            return page_00430000(c, 0x430eb4);
        c.wrf32(sp + 0x24, a);
        c.wrf32(sp + 0x28, b);
        c.wrf32(sp + 0x2c, d);
        c.wrf32(sp + 0x30, ax);
        c.wrf32(sp + 0x14, by);
        c.wrf32(sp + 0x10, dz);
        c.r[0] = std::bit_cast<uint32_t>(dz);

        if (distance > radius || c.r[2] == 3)
        {
            c.fpush(radius);
            c.fpush(distance);
            return page_00430000(c, 0x430f8b);
        }
        ++c.r[2];
        c.r[1] += 16;
    }
}

uint32_t camera_box_page(Cpu& c, uint32_t pc)
{
    if (pc == 0x430ce0 && !(c.rd32(c.r[6] + 0x3c) & 0xc00))
        return c.fcw & 0x300 ? transform_box<double>(c) : transform_box<float>(c);
    if (pc == 0x430e99)
    {
        c.r[1] = c.rd32(c.r[4] + 0xf0);
        c.r[5] = 0;
        c.r[7] = c.r[1] + 8;
        pc = 0x430ea5;
    }
    if (pc != 0x430ea5 || c.rd32(c.r[7] + 0x44))
        return page_00430000(c, pc);
    return c.fcw & 0x300 ? test_box<double>(c) : test_box<float>(c);
}

Camera_view camera_view()
{
    return current_view;
}

float camera_orbit_offset(uint32_t player)
{
    return orbit.player == player ? orbit.offset : 0;
}

bool camera_flight_protected()
{
    return flight.player != 0;
}

void camera_watch_views(Cpu& c)
{
    for (const uint32_t slot : start_view_slots)
        replace_method(c, slot, start_view, "View: start", start_view_watched);
    for (const uint32_t slot : end_view_slots)
        replace_method(c, slot, end_view, "View: end", end_view_watched);
    for (const uint32_t slot : draw_model_slots)
        replace_method(c, slot, draw_model, "View: draw a model", draw_model_watched);
    for (const uint32_t slot : draw_pose_slots)
        replace_method(c, slot, draw_pose, "View: draw a body", draw_pose_watched);
}

void camera_install(Cpu& c)
{
    replace_method(c, 0x65769c, 0x527be0, "Controls: sneaking", sneak_stride);
    replace_method(c, 0x656ee8, 0x51fc70, "Controls: quiet footsteps", sneak_footfall);
    if (game->options.hold_to_aim || game->options.modern_inventory)
        replace_method(c, 0x639764, action_down, "Controls: inventory", inventory_key);
    if (game->options.modern_controls || game->options.hold_to_aim)
        replace_method(c, 0x6575f4, movement, "Camera: movement", player_input);
    replace_method(c, follow_update_slot, follow_update, "Follow camera: update", update);
    replace_method(c, follow_leave_slot, follow_leave, "Follow camera: leave", leave);
    for (const uint32_t slot : draw_level_slots)
        replace_method(c, slot, draw_level, "Camera: draw the level", draw_level_with_casters);
    for (const uint32_t slot : window_draw_slots)
        replace_method(c, slot, window_draw, "Window: draw", draw_window<window_draw>);
    replace_method(c, text_draw_slot, text_draw, "Text window: draw", draw_window<text_draw>);
    replace_method(c, outlined_draw_slot, outlined_draw, "Outlined window: draw", draw_window<outlined_draw>);
}
