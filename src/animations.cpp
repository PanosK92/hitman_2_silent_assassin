#include "animations.h"
#include "camera.h"
#include "gpu.h"
#include "pose_math.h"
#include <algorithm>
#include <cmath>

namespace
{
using namespace pose_math;
uint32_t previous;

float length(XMVECTOR v)
{
    return XMVectorGetX(XMVector3Length(v));
}

XMVECTOR horizontal(XMVECTOR v)
{
    return XMVectorSetY(v, 0);
}

float smooth(float t)
{
    t = std::clamp(t, 0.f, 1.f);
    return t * t * (3 - 2 * t);
}

// DirectXMath vectors require 16-byte alignment, including in arrays.
#pragma warning(push)
#pragma warning(disable : 4324)

// In renderer coordinates, centimetres. Retain copies, never pointers to streamed pages.
struct Face
{
    XMVECTOR origin, edge, side, normal;
    float determinant;
};

struct Patch
{
    XMVECTOR center;
    unsigned count;
    Face faces[192];

    bool ground(XMVECTOR p, float& height, XMVECTOR& normal) const
    {
        float best = 31;
        for (unsigned i = 0; i < count; ++i)
        {
            const Face& f = faces[i];
            const XMVECTOR d = p - f.origin;
            const float u = XMVectorGetY(XMVector3Cross(d, f.side)) / f.determinant;
            const float v = XMVectorGetY(XMVector3Cross(f.edge, d)) / f.determinant;
            if (u < -0.0001f || v < -0.0001f || u + v > 1.0001f)
                continue;
            const float y = XMVectorGetY(f.edge * u + f.side * v - d);
            if (std::abs(y) < best)
            {
                height = y;
                normal = f.normal;
                best = std::abs(y);
            }
        }
        return best < 31;
    }
};
Patch patches[2];
Patch* active = patches;
Patch* pending = patches + 1;
bool collect, refresh;

struct Foot
{
    XMVECTOR anchor, shift, tilt;
    bool planted;
};

struct State
{
    uint32_t model, time, sampled;
    XMVECTOR root;
    Foot feet[2];
    float pelvis;
};
State state;
const XMVECTOR up = XMVectorSet(0, 1, 0, 0);

struct Leg
{
    uint32_t bone[4];
    XMVECTOR hip, knee, ankle, toe;
    float upper, lower;
    XMVECTOR target, normal;
    float weight;
};

#pragma warning(pop)

void plant(Foot& foot, Leg& leg, const XMMATRIX& world, float dt)
{
    // Standing ankles sit 10 cm above the ground, toes just graze it. Preserve
    // the original lift and toe-off phase, including when crouching or running.
    const XMVECTOR here = XMVector3TransformCoord(leg.ankle, world);
    const XMVECTOR plane = XMVectorSetY(here, XMVectorGetY(world.r[3]));
    const float lift = std::max(XMVectorGetY(leg.ankle) - 10.3f, XMVectorGetY(leg.toe));
    const float contact = 1 - smooth((lift - 2) / 11);
    float height = 0;
    XMVECTOR normal = up;
    const float distance = length(horizontal(here - foot.anchor));
    if (contact < 0.4f || distance > 9)
        foot.planted = false;
    if (!foot.planted && contact > 0.9f)
    {
        foot.anchor = here;
        foot.planted = true;
    }
    // Release before stride changes or turns could pull a shoe across the body.
    XMVECTOR lock = foot.planted ? horizontal(foot.anchor - here) * (1 - smooth((distance - 4) / 5)) : XMVectorZero();
    const bool hit = active->ground(plane + lock, height, normal);
    const float weight = hit ? contact * (1 - smooth((std::abs(height) - 22) / 9)) : 0;
    if (!hit)
        foot.planted = false;

    // The sole lies a fixed distance along the slope normal from the ankle.
    // Raising the ankle by the same vertical amount would sink it into a slope.
    height += 10.3f * (1 / std::max(0.84f, XMVectorGetY(normal)) - 1);
    const float blend = 1 - std::exp(-27 * dt);
    foot.shift = XMVectorLerp(foot.shift, (lock + up * height) * weight, blend);
    const XMVECTOR slope = horizontal(normal) / std::max(0.5f, XMVectorGetY(normal));
    foot.tilt = XMVectorLerp(foot.tilt, XMVector3ClampLength(slope, 0, 0.65f) * weight, blend);
    const XMMATRIX local = XMMatrixTranspose(XMMATRIX(world.r[0], world.r[1], world.r[2], XMVectorZero()));
    leg.target = leg.ankle + XMVector3TransformNormal(foot.shift, local);
    leg.normal = XMVector3TransformNormal(up + foot.tilt, local);
    leg.weight = weight;
}

void solve(Cpu& c, uint32_t palette, const Leg& leg, float drop)
{
    const XMVECTOR hip = leg.hip + up * drop;
    // A swinging foot follows the hips. A planted one stays in the world.
    const XMVECTOR target = leg.target + up * (drop * (1 - leg.weight));
    const XMVECTOR axis = XMVector3Normalize(target - hip);
    const float distance = std::clamp(length(target - hip), std::abs(leg.upper - leg.lower) + 0.01f,
                                      leg.upper + leg.lower - 0.01f);
    const float along = (leg.upper * leg.upper - leg.lower * leg.lower + distance * distance) / (2 * distance);
    // Transfer the animated bend plane to the new hip-to-ankle axis instead
    // of letting a steep step flip the knee backwards.
    const XMVECTOR old = XMVector3Normalize(leg.ankle - leg.hip);
    XMVECTOR pole = leg.knee - leg.hip;
    pole -= old * XMVector3Dot(old, pole);
    if (length(pole) < 0.1f)
    {
        pole = XMVectorSet(0, 0, -1, 0);
        pole -= old * XMVector3Dot(old, pole);
    }
    const XMVECTOR bend = XMVector3Rotate(XMVector3Normalize(pole), rotation(old, axis));
    const XMVECTOR knee = hip + axis * along + bend * std::sqrt(std::max(0.f, leg.upper * leg.upper - along * along));
    const XMVECTOR ankle = hip + axis * distance;
    auto turn = [&](unsigned index, XMVECTOR q, XMVECTOR point)
    {
        const uint32_t at = palette + leg.bone[index] * 48;
        for (unsigned j = 0; j < 36; j += 12)
            store_vector(c, at + j, XMVector3Rotate(vector_at(c, at + j), q));
        store_vector(c, at + 36, point);
    };
    turn(0, rotation(leg.knee - leg.hip, knee - hip), hip);
    turn(1, rotation(leg.ankle - leg.knee, ankle - knee), knee);
    const XMVECTOR tilt = rotation(up, leg.normal);
    turn(2, tilt, ankle);
    turn(3, tilt, ankle + XMVector3Rotate(leg.toe - leg.ankle, tilt));
}

void align_feet(Cpu& c, uint32_t player, uint32_t palette)
{
    const uint32_t model = c.rd32(player + 8), count = c.rd32(player + 0x20);
    if (!palette || !model || !count || count > 96 || c.rd8(player + 0x11ee) || c.rd32(player + 0x11f0) != 3 ||
        !(c.rdf32(player + 0xd72) > 0) || camera_flight_protected())
    {
        state = State();
        return;
    }

    // Scene nodes use forward, up, right. The bone palette and renderer use
    // right, up, forward. Fold in any moving parents as in the camera path.
    XMMATRIX world = XMMatrixIdentity();
    for (uint32_t node = model; node; node = c.rd32(node + 0x50))
    {
        const XMMATRIX frame(vector_at(c, node), vector_at(c, node + 12), vector_at(c, node + 24),
                             XMVectorSetW(vector_at(c, node + 36), 1));
        world *= frame;
    }
    if (XMVectorGetY(world.r[1]) < 0.99f)
        return;

    const uint32_t now = c.rd32(c.rd32(0x6a6c5c) + 0x38);
    if (state.model != model || now - state.time > 250 || length(world.r[3] - state.root) > 90)
    {
        state = State();
        state.time = now;
        state.model = model;
        active->count = 0;
        collect = false;
        refresh = true;
    }
    const float dt = std::min(0.08f, (now - state.time) / 1024.f);
    state.time = now;
    state.root = world.r[3];
    if (!collect && (length(state.root - active->center) > 65 || now - state.sampled > (active->count ? 900u : 100u)))
        refresh = true;
    if (refresh)
        state.sampled = now;

    Leg legs[2] = {};
    const uint32_t hierarchy = call_guest(0x47cae0, {}, true);
    if (!hierarchy)
        return;
    for (unsigned i = 0; i < 2; ++i)
    {
        Leg& leg = legs[i];
        for (unsigned j = 0; j < 4; ++j)
        {
            c.r[1] = player;
            leg.bone[j] = call_guest(0x47b790, {3 + 4 * i + j}, true);
            if (leg.bone[j] >= count || (j && c.rd32(hierarchy + 48 * leg.bone[j] + 12) != leg.bone[j - 1]))
                return;
        }
        auto point = [&](unsigned j) { return vector_at(c, palette + 48 * leg.bone[j] + 36); };
        leg.hip = point(0);
        leg.knee = point(1);
        leg.ankle = point(2);
        leg.toe = point(3);
        leg.upper = length(leg.knee - leg.hip);
        leg.lower = length(leg.ankle - leg.knee);
        if (!(leg.upper > 20 && leg.upper < 65 && leg.lower > 20 && leg.lower < 65))
            return;
    }

    float drop = 0;
    for (unsigned i = 0; i < 2; ++i)
    {
        Leg& leg = legs[i];
        plant(state.feet[i], leg, world, dt);
        const XMVECTOR delta = leg.target - leg.hip;
        const float reach = leg.upper + leg.lower - 0.4f;
        const float across = length(horizontal(delta));
        const float available = std::sqrt(std::max(0.f, reach * reach - across * across));
        drop = std::min(drop, (available + XMVectorGetY(delta)) * leg.weight);
    }
    state.pelvis += (std::max(-13.f, drop) - state.pelvis) * (1 - std::exp(-23 * dt));
    if (c.rd32(player + 0x440) & 0x800)
        state.pelvis = 0; // the carrier's shoulder also drives a physics constraint
    if (!legs[0].weight && !legs[1].weight && std::abs(state.pelvis) < 0.001f &&
        length(state.feet[0].shift) + length(state.feet[1].shift) + length(state.feet[0].tilt) + length(state.feet[1].tilt) < 0.001f)
        return;
    if (std::abs(state.pelvis) > 0.001f)
        for (unsigned i = 1; i < count; ++i)
        {
            const uint32_t at = palette + i * 48 + 36;
            store_vector(c, at, vector_at(c, at) + up * state.pelvis);
        }
    for (const Leg& leg : legs)
        solve(c, palette, leg, state.pelvis);
}

uint32_t pose(Cpu& c)
{
    const uint32_t player = c.r[1];
    if (c.rd32(c.r[4]) == 0x1001e9cd)
        align_feet(c, player, arg(c, 2));
    c.r[1] = player;
    return previous;
}
}

void animations_install(Cpu& c)
{
    previous = c.rd32(0x656b08 + 0x474);
    c.wr32(0x656b08 + 0x474, thunk_create("Modern animations: feet", pose));
}

void animations_reset()
{
    state = State();
    active->count = pending->count = 0;
    collect = refresh = false;
}

bool animations_collecting()
{
    return collect;
}

void animations_present()
{
    if (collect)
        std::swap(active, pending);
    collect = refresh;
    refresh = false;
    if (collect)
    {
        pending->center = state.root;
        pending->count = 0;
    }
}

void animations_surface(const Gpu_geometry& mesh, bool cached, const float* world_view)
{
    const Camera_view view = camera_view();
    if (!view.known || mesh.vertices.empty() || pending->count >= std::size(pending->faces))
        return;
    auto vector = [](const float* v) { return XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(v)); };
    const XMMATRIX camera(vector(view.axes[0]), vector(view.axes[1]), vector(view.axes[2]), XMVectorSetW(vector(view.position), 1));
    const XMMATRIX world = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(world_view)) * camera;
    float low[3], high[3];
    gpu_bounds(mesh, cached, low, high);
    const XMVECTOR center = (vector(high) + vector(low)) * 0.5f;
    const XMVECTOR extent = (vector(high) - vector(low)) * 0.5f;
    const XMVECTOR radius = XMVectorSet(165, 100, 165, 0);
    const XMVECTOR box = XMVectorAbs(world.r[0]) * XMVectorSplatX(extent) + XMVectorAbs(world.r[1]) * XMVectorSplatY(extent)
                       + XMVectorAbs(world.r[2]) * XMVectorSplatZ(extent);
    const XMVECTOR origin = pending->center;
    if (!XMVector3InBounds(XMVector3TransformCoord(center, world) - origin, box + radius))
        return;
    auto point = [&](size_t i) { return XMVector3TransformCoord(vector(mesh.vertices[mesh.indices[i]].position), world); };
    for (size_t i = 2; i < mesh.indices.size() && pending->count < std::size(pending->faces); i += 3)
    {
        const XMVECTOR a = point(i - 2), b = point(i - 1), d = point(i);
        const XMVECTOR minimum = XMVectorMin(a, XMVectorMin(b, d)), maximum = XMVectorMax(a, XMVectorMax(b, d));
        if (!XMVector3LessOrEqual(minimum, origin + radius) || !XMVector3LessOrEqual(origin - radius, maximum))
            continue;
        const XMVECTOR cross = XMVector3Cross(b - a, d - a);
        const float det = XMVectorGetY(cross);
        if (std::abs(det) > 0.01f && std::abs(det) > length(cross) * 0.6f)
            pending->faces[pending->count++] = {a, b - a, d - a, XMVector3Normalize(det < 0 ? -cross : cross), det};
    }
}
