#include "imports.h"
#include "camera.h"
#include <bit>
#include <algorithm>
#include <cmath>
#include "pose_math.h"

// Keep the game's Drag Body action, messages, ragdoll lifetime and release checks. Only change
// how 47 moves, holds the other actor and lets go on a deliberate drop.
namespace
{
constexpr uint32_t select_group = 0x528290, find_animation = 0x46fd90, update_actor = 0x508140, release_actor = 0x50a820;
constexpr uint32_t carrier_ref = 0x762, carrier_bone = 0x766, drag_particle = 0x76a;
constexpr uint32_t player_table = 0x656b08, find_object = 0x422b00, bone_index = 0x47b790;
constexpr uint32_t bone_position = 0x46ee20, to_world = 0x43b880, pin = 0x612570, unpin = 0x612580;

// The locomotion controller chooses between normal, stealth and drag. Let it do all its
// checks and substitute the walking group only for drag, without changing the action flags.
uint32_t movement(Cpu& c)
{
    const uint32_t controller = c.r[1];
    const uint32_t group = call_guest(select_group, {}, true);
    return ret_stdcall(c, group == controller + 0x108 ? controller + 0x20 : group, 0);
}

// The standing controller and the movement controller both bind Drag_Ambient via 47's
// animation lookup. Give both the normal standing clip, including after a costume change.
uint32_t animation(Cpu& c)
{
    if (arg(c, 0) == 0x683e44)
        c.wr32(c.r[4] + 4, 0x683e88); // Stand_Do_Nothing
    return find_animation;
}

struct Anchor
{
    uint32_t particle;
    float forward, up, right;
};

// Centimetres in the carrier's frame, relative to the left upper arm joint. Shoulders in
// front, hips behind. Leave the head, arms and legs free to hang and react to collisions.
constexpr Anchor torso[] = {{2, 26, 22, 11}, {3, 26, 22, -25}, {5, -20, 16, 6}, {6, -20, 16, -20}};

uint32_t body_particles(Cpu& c, uint32_t rig)
{
    const uint32_t solver = rig ? c.rd32(rig + 0x17f) : 0;
    return solver && c.rd32(solver + 0x28) == 16 ? c.rd32(solver + 0xf) : 0;
}

using namespace DirectX;

using namespace pose_math;

// Express the torso in its own rigid frame. The side and length axes come from
// both shoulder and hip pairs so the free limbs cannot pull the frame sideways.
XMMATRIX frame(const XMVECTOR (&p)[4])
{
    const XMVECTOR side = XMVector3Normalize(p[1] - p[0] + p[3] - p[2]);
    const XMVECTOR up = XMVector3Normalize(XMVector3Cross(side, p[2] + p[3] - p[0] - p[1]));
    return XMMATRIX(side, up, XMVector3Cross(side, up), XMVectorSet(0, 0, 0, 1));
}

void attach(Cpu& c, uint32_t skeleton, uint32_t player, XMVECTOR shoulder)
{
    const uint32_t rig = c.rd32(skeleton + 0x264), particles = body_particles(c, rig);
    if (!particles)
        return;
    const uint32_t point = c.r[4] -= 12;
    XMVECTOR current[4], target[4];
    for (uint32_t i = 0; i < 4; ++i)
    {
        const Anchor& a = torso[i];
        current[i] = vector_at(c, particles + 0x34 * a.particle + 0xc);
        store_vector(c, point, shoulder + XMVectorSet(-a.right, a.up, -a.forward, 0));
        c.r[1] = player;
        call_guest(to_world, {point}, true);
        target[i] = vector_at(c, point);
    }

    // Transport the solver's current and previous positions together. Rotate only
    // relative limb velocity. Translation and turning must never become impulses.
    const XMMATRIX delta = XMMatrixTranspose(frame(current)) * frame(target);
    const XMVECTOR from = (current[0] + current[1] + current[2] + current[3]) * 0.25f;
    const XMVECTOR to = (target[0] + target[1] + target[2] + target[3]) * 0.25f;
    if (XMVectorGetX(XMMatrixDeterminant(delta)) > 0.9f)
    {
        for (uint32_t i = 0; i < 16; ++i)
        {
            const uint32_t p = particles + 0x34 * i;
            for (uint32_t offset : {0u, 0xcu, 0x18u})
                store_vector(c, p + offset, to + XMVector3TransformNormal(vector_at(c, p + offset) - from, delta));
            store_vector(c, p + 0x24, XMVector3TransformNormal(vector_at(c, p + 0x24), delta));
        }
    }
    // Override the game's capped pull with the exact four contact points. The
    // other twelve particles remain free to settle under gravity and collide.
    for (uint32_t i = 0; i < 4; ++i)
    {
        const uint32_t index = torso[i].particle, p = particles + 0x34 * index;
        store_vector(c, p, target[i]);
        store_vector(c, p + 0xc, target[i]);
        store_vector(c, p + 0x18, target[i]);
        store_vector(c, p + 0x24, XMVectorZero());
        c.wr32(rig + 0x7f + 4 * index, 0);
        store_vector(c, point, target[i]);
        c.r[1] = skeleton;
        call_guest(pin, {index, point}, true);
    }
    c.r[4] += 12;
}

// The last skinning pass visits actors in list order. Process 47 before his
// passenger so the ragdoll skin sees the shoulder position of this exact frame.
constexpr uint32_t animate = 0x1001c920;
uint32_t carrier = 0, passenger = 0;

uint32_t animate_carrier_first(Cpu& c)
{
    if (!carrier)
        return animate;
    const uint32_t renderer = c.r[1], list = arg(c, 0), count = c.rd32(list + 0xc);
    uint32_t first = 0, second = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        const uint32_t slot = list + 0x10 + 4 * i, entry = c.rd32(slot), id = c.rd32(entry + 0x44);
        if (!id)
            continue;
        const uint32_t object = c.rd32(renderer + 0xb1) + 0x1ff8 + (id & 0x7fff) * 0x3c;
        const uint32_t node = c.rd32(object);
        if (!node)
            continue;
        const uint32_t actor = c.rd32(node + 0x54);
        if (actor == passenger)
            first = slot;
        if (actor == carrier)
        {
            second = slot;
            break;
        }
    }
    if (!first || !second)
        return animate;
    const uint32_t held = c.rd32(first), player = c.rd32(second);
    c.wr32(first, player);
    c.wr32(second, held);
    const uint32_t result = call_guest(animate, {list}, true);
    c.wr32(first, held);
    c.wr32(second, player);
    return ret_stdcall(c, result, 1);
}


// Aim above the back, using the simulated shoulder and hip positions in 47's frame.
XMVECTOR back(Cpu& c, uint32_t player, uint32_t skeleton)
{
    XMVECTOR center = XMVectorZero();
    const uint32_t point = c.r[4] -= 12;
    for (const Anchor& a : torso)
    {
        c.r[1] = skeleton;
        call_guest(0x6125a0, {point, a.particle}, true);
        c.r[1] = player;
        call_guest(0x43b890, {point}, true);
        center += vector_at(c, point);
    }
    c.r[4] += 12;
    return center * 0.25f;
}

void grip(Cpu& c, uint32_t player, uint32_t palette)
{
    const uint32_t count = c.rd32(player + 0x20);
    if (!palette || count > 96)
        return;
    c.r[1] = c.rd32(c.rd32(0x6a6c5c) + 0x98);
    const uint32_t actor = call_guest(find_object, {c.rd32(player + 0x43c)}, true);
    const uint32_t skeleton = actor ? c.rd32(actor + 0x6c) : 0;
    if (!skeleton || !c.rd32(skeleton + 0x264))
        return;
    auto index = [&](uint32_t id)
    {
        c.r[1] = player;
        return call_guest(bone_index, {id}, true);
    };
    const uint32_t arm = index(15), forearm = index(16), hand = index(17);
    if (arm >= count || forearm >= count || hand >= count)
        return;
    c.r[1] = player;
    const uint32_t hierarchy = call_guest(0x47cae0, {}, true);
    if (!hierarchy)
        return;

    auto position = [&](uint32_t i) { return vector_at(c, palette + i * 48 + 36); };
    const XMVECTOR shoulder = position(arm), elbow = position(forearm), wrist = position(hand);
    attach(c, skeleton, player, shoulder);
    const float upper = XMVectorGetX(XMVector3Length(elbow - shoulder));
    const float lower = XMVectorGetX(XMVector3Length(wrist - elbow));
    if (!(upper > 1 && lower > 1))
        return;

    // Limit excursions on pickup and quick turns. The elbow points out and back,
    // keeping it clear of 47's ribs. Preserve both animated segment lengths.
    const XMVECTOR reach = XMVectorClamp(back(c, player, skeleton) - shoulder + XMVectorSet(16, 23, 8, 0),
                                        XMVectorSet(18, 21, 6, 0), XMVectorSet(27, 36, 18, 0));
    const XMVECTOR axis = XMVector3Normalize(reach);
    const float distance = std::clamp(XMVectorGetX(XMVector3Length(reach)), std::abs(upper - lower) + 0.5f, upper + lower - 0.5f);
    const float along = (upper * upper - lower * lower + distance * distance) / (2 * distance);
    const XMVECTOR pole = XMVectorSet(1, -0.7f, 0.3f, 0);
    const XMVECTOR bend = XMVector3Normalize(pole - axis * XMVector3Dot(axis, pole));
    const XMVECTOR joint = shoulder + axis * along + bend * std::sqrt(std::max(0.f, upper * upper - along * along));
    const XMVECTOR contact = shoulder + axis * distance;

    auto turn = [&](uint32_t bone, XMVECTOR q, XMVECTOR origin)
    {
        const uint32_t matrix = palette + bone * 48;
        for (uint32_t j = 0; j < 36; j += 12)
            store_vector(c, matrix + j, XMVector3Rotate(vector_at(c, matrix + j), q));
        store_vector(c, matrix + 36, origin);
    };
    turn(arm, rotation(elbow - shoulder, joint - shoulder), shoulder);
    turn(forearm, rotation(wrist - elbow, contact - joint), joint);

    // Rotate the palm and all its descendants as a unit, preserving the finger pose.
    const uint32_t middle = index(49), thumb = index(43);
    const XMVECTOR across = XMVector3Normalize(XMVectorSet(-1, -0.1f, -0.22f, 0));
    XMVECTOR q = rotation(middle < count ? position(middle) - wrist : wrist - elbow, across);
    if (thumb < count)
    {
        const XMVECTOR side = XMVector3Rotate(position(thumb) - wrist, q);
        const XMVECTOR outward = side - across * XMVector3Dot(side, across);
        const XMVECTOR target = XMVector3Cross(XMVectorSet(0, 1, 0, 0), across);
        q = XMQuaternionMultiply(q, rotation(outward, target));
    }
    bool fingers[96] = {};
    fingers[hand] = true;
    turn(hand, q, contact);
    for (uint32_t i = hand + 1; i < count; ++i)
    {
        const uint32_t parent = c.rd32(hierarchy + i * 48 + 12);
        if (parent < i && fingers[parent])
        {
            fingers[i] = true;
            turn(i, q, contact + XMVector3Rotate(position(i) - wrist, q));
        }
    }
}

// RenderD3D has just finished composing the model-space pose at this call. Change
// only its transient palette, so the next ordinary frame restores the arm on drop.
uint32_t pose(Cpu& c)
{
    const uint32_t player = c.r[1];
    if (c.rd32(c.r[4]) == 0x1001e9cd && (c.rd32(player + 0x440) & 0x800))
        grip(c, player, arg(c, 2)); // first argument of 0x1001e990, below saved ESI and its return
    c.r[1] = player;
    return 0x51cc90;
}


uint32_t update(Cpu& c)
{
    const uint32_t actor = c.r[1], ref = c.rd32(actor + carrier_ref);
    if (!ref || (c.rd8(actor + 0x7a4) & 1))
        return update_actor;

    c.r[1] = c.rd32(c.rd32(0x6a6c5c) + 0x98);
    const uint32_t player = call_guest(find_object, {ref}, true);
    if (!player || c.rd32(player) != player_table)
    {
        c.r[1] = actor;
        return update_actor;
    }
    c.r[1] = player;
    const uint32_t shoulder = call_guest(bone_index, {15}, true);
    c.r[1] = actor;
    if (shoulder == UINT32_MAX)
        return update_actor;

    // Use a torso point for the game's own first constraint and its break-distance check.
    // Restore the ordinary hand index and particle for saves, including a stock mid-drag save.
    const uint32_t hand = c.rd32(actor + carrier_bone), limb = c.rd32(actor + drag_particle);
    if (limb == 10 || limb == 11 || limb == 14 || limb == 15)
    {
        c.r[1] = c.rd32(actor + 0x6c);
        call_guest(unpin, {limb}, true);
    }
    c.wr32(actor + carrier_bone, shoulder);
    c.wr32(actor + drag_particle, torso[0].particle);
    c.r[1] = actor;
    const uint32_t result = call_guest(update_actor, {}, true);
    if (c.rd32(actor + carrier_ref) == ref)
    {
        c.wr32(actor + carrier_bone, hand);
        c.wr32(actor + drag_particle, limb);
        const uint32_t skeleton = c.rd32(actor + 0x6c);
        if (skeleton && c.rd32(skeleton + 0x264))
        {
            carrier = player;
            passenger = actor;
            const uint32_t point = c.r[4] -= 12;
            c.r[1] = player;
            call_guest(bone_position, {shoulder, point}, true);
            const XMVECTOR joint = vector_at(c, point);
            c.r[4] += 12;
            attach(c, skeleton, player, joint);
        }
    }
    return ret_stdcall(c, result, 0);
}

uint32_t release(Cpu& c)
{
    const uint32_t actor = c.r[1];
    if (actor == passenger)
        carrier = passenger = 0;
    for (const Anchor& a : torso)
    {
        c.r[1] = c.rd32(actor + 0x6c);
        call_guest(unpin, {a.particle}, true);
    }
    c.r[1] = actor;
    return release_actor;
}

void toss(Cpu& c, uint32_t player, uint32_t actor)
{
    const uint32_t skeleton = c.rd32(actor + 0x6c);
    const uint32_t particles = skeleton ? body_particles(c, c.rd32(skeleton + 0x264)) : 0;
    if (!particles)
        return;

    // Aim a step ahead of 47. The torso starts off to the side on his left shoulder.
    const float angle = camera_orbit_offset(player);
    const uint32_t point = c.r[4] -= 12;
    store_vector(c, point, XMVectorSet(-std::sin(angle), 0, -std::cos(angle), 0) * 95.0f);
    c.r[1] = player;
    call_guest(to_world, {point}, true);
    const XMVECTOR target = vector_at(c, point);
    c.r[4] += 12;
    XMVECTOR centre = XMVectorZero();
    for (const Anchor& a : torso)
        centre += vector_at(c, particles + 0x34 * a.particle + 0xc) * 0.25f;

    // Move (0x4e1bc0) stores velocity in cm per 20 ms. Keep the limbs'
    // relative motion and let the solver handle the landing and any obstacles.
    const XMVECTOR direction = XMVector3Normalize(XMVectorSetY(target - centre, 0));
    const XMVECTOR kick = XMVectorSetY(direction * 6.8f, 1.2f);
    for (uint32_t i = 0; i < 16; ++i)
    {
        const uint32_t velocity = particles + 0x34 * i + 0x24;
        store_vector(c, velocity, vector_at(c, velocity) + kick);
    }
}

uint32_t drag(Cpu& c)
{
    constexpr uint32_t original = 0x5189a0;
    const uint32_t player = c.r[1], caller = c.rd32(c.r[4]);
    if (arg(c, 0) || !(c.rd32(player + 0x440) & 0x800))
        return original;
    if (caller == 0x51e9b9) // Run normally forces a drop.
        return ret_stdcall(c, 0, 1);

    // Only Drop Body targets a landing. Death, cleanup and broken pins keep
    // their normal release. Let MSG_DRAGEND unpin and wake the solver first.
    if (caller != 0x513f69 || player != carrier || !passenger)
        return original;
    const uint32_t actor = passenger;
    const uint32_t result = call_guest(original, {0}, true);
    if (!passenger && !c.rd32(actor + carrier_ref))
        toss(c, player, actor);
    return ret_stdcall(c, result, 1);
}
}

void carry_watch_poses(Cpu& c)
{
    for (uint32_t slot : {0x1004253cu, 0x10042e74u, 0x1004327cu})
    {
        if (c.rd32(slot) != animate)
            fatal("Shoulder carry: animation is not where this build expects it");
        c.wr32(slot, thunk_create("Shoulder carry: animation", animate_carrier_first));
    }
}

// The NPC's hit handler sends HM2_ProjectileHit and starts physics before asking
// the skeleton to apply the impulse. The firearm and scripted damage paths share
// that handler, so check both return addresses. Preserve HitmanAli's explicit boost.
void bullet_knockback_install(Cpu& c)
{
    constexpr uint32_t slot = 0x655be8;
    if (c.rd32(slot) != 0x46ee90)
        fatal("Bullet knockback: actor impulse is not where this build expects it");
    c.wr32(slot, thunk_create("Bullet knockback", [](Cpu& c) -> uint32_t
    {
        const uint32_t sp = c.r[4];
        if (c.rd32(sp) == 0x50a5a5 && c.rd32(sp + 28) == 0x509c07 && !c.rd8(0x6adb65))
        {
            // BlowDirBomb adds 500 times this strength across 16 particles.
            // Keep the weapon ratios and contact point, but soften repeated shots too.
            const float strength = std::bit_cast<float>(arg(c, 2));
            c.wr32(sp + 12, std::bit_cast<uint32_t>(strength * 0.06f));
        }
        return 0x46ee90;
    }));
}

void carry_install(Cpu& c)
{
    auto replace = [&](uint32_t slot, uint32_t original, const char* name, Native_function function)
    {
        if (c.rd32(slot) != original)
            fatal("%s is not where this build expects it", name);
        c.wr32(slot, thunk_create(name, function));
    };
    replace(player_table + 0x474, 0x51cc90, "Shoulder carry: arm", pose);
    replace(player_table + 0x560, 0x5189a0, "Shoulder carry: drag", drag);
    replace(0x6576c0, select_group, "Shoulder carry: movement", movement);
    replace(player_table + 0x338, find_animation, "Shoulder carry: idle", animation);
    replace(0x657860, select_group, "Shoulder carry: movement", movement);
    replace(0x655a0c, update_actor, "Shoulder carry: update", update);
    replace(0x655f14, release_actor, "Shoulder carry: release", release);
}
