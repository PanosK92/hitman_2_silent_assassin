#include "imports.h"
#include "models.h"
#include <algorithm>
#include <DirectXMath.h>

namespace
{
using namespace DirectX;
constexpr uint32_t player_table = 0x656b08;
uint32_t previous_pose, selected;
PageFunction release_page;

// Forward and up axes of the bind meshes in tools/weapons/export.py.
struct Gun
{
    const char* type;
    const char* mesh;
    int forward, up;
};
constexpr Gun guns[] = {
    {"RifleM4A1", "m4", -2, 3}, {"RifleAKSU", "aksu", 1, 2},
    {"RifleM60", "m60", -3, 2}, {"RifleShotgun", "shotgun", -3, 2},
    {"RifleFranchiSpas12", "spas12", 1, 3}, {"RifleSniperCrossbow", "crossbow", -1, 2},
    {"RifleSniperBarrettM95", "barrett", -3, 2}, {"RifleSniperR93", "r93", -3, 2},
    {"RifleSniperDragunov", "dragunov", -1, -3}, {"RifleSniperWaltherCustom", "custom", 1, 2},
    {"RifleSniperWaltherWA2000", "wa2000", -1, 3}, {"SmgMP5", "mp5", 2, 3},
    {"SmgMP5SD6", "mp5sd", 3, 2}
};

uint32_t method(Cpu& c, uint32_t object, uint32_t slot, std::initializer_list<uint32_t> args = {})
{
    c.r[1] = object;
    return call_guest(c.rd32(c.rd32(object) + slot), args, true);
}

const Gun* long_gun(Cpu& c, uint32_t item)
{
    if (!item)
        return nullptr;
    const uint32_t type = method(c, item, 0x2c4);
    const uint32_t name = type ? c.rd32(type + 4) : 0;
    if (name)
        for (auto& gun : guns)
            if (std::strcmp((const char*)c.host(name), gun.type) == 0 && method(c, type, 0x2ec))
                return &gun;
    return nullptr;
}

// Use the same inventory cursor as 518aa0. The game owns and serializes
// every weapon, including its clip. Ignore both hands and the gun coming
// out of the sling during a swap.
const Gun* stowed(Cpu& c, uint32_t player, uint32_t right, uint32_t incoming, uint32_t* object = nullptr)
{
    const uint32_t left = method(c, player, 0x4d0);
    c.r[4] -= 16;
    const uint32_t cursor = c.r[4];
    c.wr32(cursor, 0);
    method(c, player, 0x118, {c.rd16(player + 0xfaa), cursor, 0});
    const uint32_t list = c.rd32(cursor);
    const Gun* gun = nullptr;
    if (list)
    {
        method(c, list, 0x48, {cursor});
        while (!gun)
        {
            const uint32_t ref = method(c, list, 0x50, {cursor});
            if (!c.rd32(cursor))
                break;
            if (!ref || ref == incoming)
                continue;
            c.r[1] = c.rd32(c.rd32(0x6a6c5c) + 0x98);
            const uint32_t item = call_guest(0x422b00, {ref}, true);
            if (item != right && item != left)
            {
                gun = long_gun(c, item);
                if (gun && object)
                    *object = item;
            }
        }
    }
    c.r[4] += 16;
    return gun;
}

uint32_t equip(Cpu& c)
{
    const uint32_t previous = selected;
    selected = arg(c, 0);
    const uint32_t result = call_guest(0x5169a0, {selected}, true);
    selected = previous;
    return ret_stdcall(c, result, 1);
}

// A ground pickup can arrive in the frame that an inventory draw was
// queued, before the right hand reports the item. Follow the original
// action list (46ef40) and account for any release already behind it.
uint32_t pending_draw(Cpu& c, uint32_t player)
{
    const uint32_t queue = c.rd32(player + 0x1f1);
    if (!queue)
        return 0;
    c.r[4] -= 16;
    const uint32_t cursor = c.r[4];
    method(c, queue, 0x48, {cursor});
    uint32_t item = 0;
    for (;;)
    {
        const uint32_t action = method(c, queue, 0x50, {cursor});
        if (!c.rd32(cursor) || !action)
            break;
        const uint32_t code = c.rd32(action + 4);
        if (code == 8)
            item = c.rd32(action + 8);
        else if (code == 4 || code == 6 || code == 10 || code == 11)
            item = 0;
    }
    c.r[4] += 16;
    return item;
}

// Pickup asks each hand whether its weapon has to be dropped. Let the
// original release routine check and queue the correct holster (6 or 5)
// before it considers a drop or hand transfer. DropItem has its own path.
uint32_t release_hand(Cpu& c, uint32_t pc)
{
    const bool all = game->options.cheat_all_weapons;
    if (!game->options.weapon_sling && !all)
        return release_page(c, pc);
    const uint32_t player = c.r[6];
    if (pc == 0x515df0 && !c.r[0] && c.rd32(c.r[4] + 8) == 0x51644b)
    {
        const uint32_t pending = pending_draw(c, player);
        if (long_gun(c, pending) && (all || !stowed(c, player, pending, 0)))
            return release_page(c, 0x515e40);
        c.r[0] = 0;
    }
    if ((pc == 0x515e3c || pc == 0x515f48) && c.r[0])
    {
        const uint32_t held = c.r[7], drop = c.r[0];
        const uint32_t right = pc == 0x515e3c ? held : method(c, player, 0x4d4);
        const bool other = right != held && long_gun(c, right);
        const bool holster = long_gun(c, held) && (all || (!other && !stowed(c, player, right, selected)));
        c.r[0] = holster ? 0 : drop;
    }
    return release_page(c, pc);
}

uint32_t action(Cpu& c)
{
    const bool all = game->options.cheat_all_weapons;
    if (!all && !game->options.weapon_sling)
        return 0x515530;
    // Inventory selection inlines its own right-hand release.
    const uint32_t caller = c.rd32(c.r[4]);
    if (caller == 0x51717a || caller == 0x517154 || caller == 0x5171a0)
    {
        const uint32_t player = c.r[1], right = method(c, player, 0x4d4);
        if (long_gun(c, right) && (all || !stowed(c, player, right, selected)))
            c.wr32(c.r[4] + 4, 6); // queue the original holster action
        c.r[1] = player;
    }
    return 0x515530;
}

struct Attachment
{
    uint32_t player, start;
    const Gun* gun;
    XMMATRIX frame;
    uint32_t item;
};
Attachment back;

void attach(Cpu& c, uint32_t player, uint32_t palette)
{
    back.gun = nullptr;
    if (!palette || c.rd32(player + 0x11f0) != 3 || c.rd8(player + 0x11ee))
        return;
    uint32_t item = 0;
    const Gun* gun = stowed(c, player, method(c, player, 0x4d4), 0, &item);
    if (!gun)
        return;
    auto bone = [&](uint32_t id)
    {
        c.r[1] = player;
        return call_guest(0x47b790, {id}, true);
    };
    const uint32_t hips = bone(2), left = bone(15), right = bone(19);
    const uint32_t count = c.rd32(player + 0x20);
    if (std::max({hips, left, right}) >= count)
        return;
    auto position = [&](uint32_t index)
    {
        return XMLoadFloat3((const XMFLOAT3*)c.host(palette + index * 48 + 36));
    };
    const XMVECTOR l = position(left), r = position(right), h = position(hips);
    const XMVECTOR x = XMVector3Normalize(l - r);
    const XMVECTOR z = XMVector3Normalize(XMVector3Cross(x, (l + r) * 0.5f - h));
    const XMVECTOR y = XMVector3Cross(z, x);
    if (!(XMVectorGetX(XMVector3LengthSq(y)) > 0.9f))
        return;
    back = {player, 0, gun, XMMATRIX(x, y, z, XMVectorSetW((l + r) * 0.25f + h * 0.5f, 1)), item};
}

uint32_t pose(Cpu& c)
{
    if (c.rd32(c.r[4]) == 0x1001e9cd)
    {
        const uint32_t player = c.r[1];
        attach(c, player, arg(c, 2));
        c.r[1] = player;
    }
    return previous_pose;
}
}

void sling_install(Cpu& c, std::vector<PageFunction>& pages)
{
    if (c.rd32(player_table + 0x43c) != 0x515530 || c.rd32(player_table + 0x458) != 0x5169a0)
        fatal("Weapon sling: unexpected action table");
    release_page = pages[0x515];
    pages[0x515] = release_hand;
    c.wr32(player_table + 0x43c, thunk_create("Weapon sling: release", action));
    if (!game->options.weapon_sling)
        return;
    // Anathema's 0x4f8db0 only sends HelpRifleFirstPickup. Use the
    // standard notification from missions without the one-rifle hint.
    constexpr uint32_t anathema_pickup = 0x6531c8 + 0x84;
    if (c.rd32(anathema_pickup) != 0x4f8db0)
        fatal("Weapon sling: unexpected Anathema pickup handler");
    c.wr32(anathema_pickup, 0x5b6000);
    previous_pose = c.rd32(player_table + 0x474);
    c.wr32(player_table + 0x474, thunk_create("Weapon sling: torso", pose));
    c.wr32(player_table + 0x458, thunk_create("Weapon sling: equip", equip));
}

void sling_skin(Cpu& c, uint32_t destination)
{
    if (!back.gun)
        return;
    back.start = 0;
    const uint32_t entry = c.rd32(c.rd32(c.r[4] + 0x28) + 4);
    const uint32_t id = c.rd32(entry + 0x44);
    if (!id)
        return;
    const uint32_t node = c.rd32(c.rd32(c.r[5] + 0xb1) + 0x1ff8 + 0x3c * (id & 0x7fff));
    if (node && c.rd32(node + 0x54) == back.player)
        back.start = destination;
}

void Model_pack::draw_sling(const Gpu_draw& source, uint32_t start) const
{
    using namespace DirectX;
    if (!back.gun || back.start != start || source.pipeline.blend || !source.pipeline.depth_write)
        return;
    const Gun& gun = *back.gun;
    back.gun = nullptr;
    const auto it = std::find_if(meshes.begin(), meshes.end(), [&](const auto& mesh) { return mesh->name == gun.mesh; });
    if (it == meshes.end())
        return;
    const Mesh& mesh = **it;
    const auto axis = [](int id) { return XMVectorSetByIndex(XMVectorZero(), id > 0 ? 1.f : -1.f, std::abs(id) - 1); };
    const XMVECTOR f = axis(gun.forward), u = axis(gun.up);
    XMMATRIX bind(f, u, XMVector3Cross(f, u), g_XMIdentityR3);
    if (mesh.name == "mp5sd")
        bind *= XMMatrixRotationX(XMConvertToRadians(-20.f)); // export.py's tilted receiver
    const XMMATRIX target = XMMatrixTranslation(mesh.name == "shotgun" ? -28.f : 0.f, 0, 0) *
        XMMATRIX(XMVectorSet(-0.6f, 0.8f, 0, 0), XMVectorSet(0.8f, 0.6f, 0, 0),
                 XMVectorSet(0, 0, -1, 0), XMVectorSet(-5, 17, 15, 1));
    const XMMATRIX view = back.frame * XMLoadFloat4x4((const XMFLOAT4X4*)source.vertex.world_view);
    Gpu_draw draw = source;
    draw.pipeline.topology = 4;
    draw.tessellation = -1;
    draw.grass = false;
    const XMMATRIX receiver = XMMatrixTranslation(-mesh.center[0], -mesh.center[1], -mesh.center[2]) *
                              XMMatrixTranspose(bind) * target * view;
    XMStoreFloat4x4((XMFLOAT4X4*)draw.vertex.world_view, receiver);
    auto render = [&](const Mesh& part)
    {
        if (enabled(part))
        {
            Gpu_draw weapon = draw;
            part.bind(weapon, true);
            gpu_draw(weapon, part.level(weapon));
            return true;
        }
        draw.samplers[0].address_u = draw.samplers[0].address_v = 3;
        draw.samplers[0].mip = 2;
        const auto found = stock.find(&part);
        bool drawn = false;
        if (found != stock.end())
            for (const auto& [key, section] : found->second)
                if (!section.lifetime.expired())
                {
                    draw.textures[0] = section.texture;
                    gpu_draw(draw, section.vertices, section.indices);
                    drawn = true;
                }
        return drawn;
    };
    if (!render(mesh))
        return;

    // The magazine, pump or barrels are siblings of the receiver. Use
    // their actual placement in this weapon, even if it was loaded stowed.
    const Cpu& c = game->c;
    uint32_t body = 0, attachment = 0;
    const Mesh* part = nullptr;
    for (uint32_t node = c.rd32(back.item + 0x50); node; node = c.rd32(node + 0x60))
    {
        if (c.rd32(node + 0x3c) & 0x2000) // not a model
            continue;
        const Mesh* model = group(c, c.rd32(node + 0x68));
        if (model == &mesh)
            body = node;
        else if (model)
        {
            attachment = node;
            part = model;
        }
    }
    if (body && part)
    {
        // Scene nodes store forward, up, right. RenderD3D uses right, up, forward.
        const auto pose = [&](uint32_t node)
        {
            const auto* v = reinterpret_cast<const XMFLOAT3*>(c.host(node));
            return XMMATRIX(XMLoadFloat3(v + 2), XMLoadFloat3(v + 1), XMLoadFloat3(v), XMVectorSetW(XMLoadFloat3(v + 3), 1));
        };
        XMStoreFloat4x4((XMFLOAT4X4*)draw.vertex.world_view, pose(attachment) * XMMatrixInverse(nullptr, pose(body)) * receiver);
        render(*part);
    }

    // A leather loop runs from the fore-end, over the shoulder and
    // around the opposite side of the torso to the stock (centimetres).
    static const std::vector<Gpu_vertex> strap = []
    {
        std::vector<Gpu_vertex> vertices;
        for (auto point : {XMFLOAT3{-11, 25, 15}, {-8, 29, 17}, {-8, 33, 8}, {-9, 34, 0}, {-11, 31, -7},
                           {-10, 23, -14}, {3, 9, -16}, {15, -6, -12}, {18, -11, 0},
                           {17, -12, 11}, {14, -12, 16}, {10, -7, 15}})
            for (float side : {-1.f, 1.f})
            {
                auto& v = vertices.emplace_back();
                v.position[0] = point.x + side * 1.6f;
                v.position[1] = point.y + side;
                v.position[2] = point.z;
                v.normal[2] = point.z < 0 ? -1.f : 1.f;
                v.diffuse = 0xff523e2c;
            }
        return vertices;
    }();
    static const std::vector<uint32_t> triangles = []
    {
        std::vector<uint32_t> indices;
        for (uint32_t i = 0; i + 3 < strap.size(); i += 2)
            indices.insert(indices.end(), {i, i + 1, i + 2, i + 2, i + 1, i + 3});
        return indices;
    }();
    XMStoreFloat4x4((XMFLOAT4X4*)draw.vertex.world_view, view);
    draw.pipeline.cull = 1;
    draw.vertex.lighting.use[0] = 0;
    draw.fragment.colour[0][0] = draw.fragment.alpha[0][0] = 2; // select diffuse
    draw.fragment.colour[0][1] = draw.fragment.alpha[0][1] = 0;
    draw.fragment.colour[1][0] = 1;
    draw.textures[0] = nullptr;
    gpu_draw(draw, strap, triangles);
}
