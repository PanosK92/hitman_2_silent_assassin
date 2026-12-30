#include "impacts.h"
#include "camera.h"
#include "injury.h"
#include "imports.h"
#include <DirectXMath.h>
#include <algorithm>
#include <array>
#include <random>
#include <string_view>
#include <unordered_map>

// A mesh is shared by all actors in one uniform, and its destination buffer
// is reused every frame. Only the actor and skeleton together own a wound.
namespace
{
using namespace DirectX;
struct Mark
{
    uint32_t index[3] = {};
    XMFLOAT3 weights = {};
};
enum Limb : unsigned { none, hand_left, hand_right, shin_left, shin_right };
uint32_t clock_ms();

// Local palette numbers change across outfits, fingers and LODs. Measure
// the whole weighted bind mesh once for an actor, before classifying any
// contacts. All human sections share the same upright, arms-out basis.
struct Rig
{
    float feet = 1e6f, head = -1e6f;
    float left = 0, right = 0;
    bool measured = false;

    void include(Cpu& cpu, uint32_t source, uint32_t count)
    {
        for (unsigned i = 0; i < count; ++i, source += 52)
        {
            if (!(cpu.rdf32(source + 12) > 0))
                continue;
            const float x = cpu.rdf32(source), y = cpu.rdf32(source + 4);
            feet = std::min(feet, y);
            head = std::max(head, y);
            left = std::max(left, x);
            right = std::max(right, -x);
        }
    }

    bool human() const
    {
        const float height = head - feet;
        return height > 100 && height < 270 && std::min(left, right) > 0.30f * height &&
               std::max(left, right) < 0.62f * height;
    }

    Limb part(float x, float y, bool hit) const
    {
        const float height = head - feet;
        const float rise = (y - feet) / height;
        const float reach = std::abs(x) / (x > 0 ? left : right);
        if (rise <= (hit ? 0.27f : 0.23f) && std::abs(x) < height * 0.19f)
            return x > 0 ? shin_left : shin_right;
        if (rise > 0.45f && rise < 0.86f && reach >= (hit ? 0.64f : 0.71f))
            return x > 0 ? hand_left : hand_right;
        return none;
    }
};

struct Piece
{
    std::vector<Gpu_vertex> vertices;
    std::vector<uint32_t> indices;
    XMFLOAT4X4 world;
    Limb limb;
};
struct Impact_rule
{
    unsigned chance = 0;
    bool pellets = false;
};

// Match the original template, not the shared inventory label (notably
// the live and fake-ammunition Dragunovs).
Impact_rule rule_for(std::string_view name)
{
    if (name == "RifleSniperBarrettM95")
        return {90};
    if (name == "GunSawnOffShotgun")
        return {80, true};
    if (name == "RifleShotgun" || name == "RifleFranchiSpas12")
        return {75, true};
    if (name == "RifleM60")
        return {30};
    if (name == "RifleSniperDragunov" || name == "RifleSniperWaltherWA2000" ||
        name == "RifleSniperWaltherCustom" || name == "RifleSniperR93")
        return {25};
    if (name == "GunDesertEagle")
        return {15};
    if (name == "GunColtPython")
        return {10};
    return {};
}

struct Hit : Mark
{
    XMFLOAT3 point;
    uint32_t mesh = 0;
    float distance = 18 * 18; // The collision hull can extend past the skin, in cm.
    unsigned frames = 0;
    Impact_rule rule;
    XMFLOAT2 bind = {};
    uint32_t time = 0;
};
struct Victim
{
    uint32_t skeleton = 0;
    unsigned separated = 0;
    Rig rig;
    unsigned tried = 0;
    uint32_t blast = 0;

    bool sever(Limb limb, uint32_t time, Impact_rule rule)
    {
        const unsigned bit = 1u << limb;
        if (!limb || !rule.chance || (separated & bit))
            return false;
        // Pellet impacts may straddle a frame. Each limb gets one roll
        // per blast. Single projectiles, including rapid M60 fire, roll
        // independently even when they arrive in the same frame.
        if (rule.pellets)
        {
            if (!tried || time - blast >= 120)
            {
                tried = 0;
                blast = time;
            }
            if (tried & bit)
                return false;
            tried |= bit;
        }
        // This cosmetic roll must never consume the game's random stream.
        static std::minstd_rand random(time ^ skeleton);
        if (std::uniform_int_distribution<unsigned>(1, 100)(random) > rule.chance)
            return false;
        separated |= bit;
        return true;
    }

    // A hand can span several material sections. They share a world-space
    // pivot, release time and floor so that they fall together.
    struct Motion
    {
        XMFLOAT3 pivot;
        float floor;
        uint32_t start;
        bool ready = false;
    };
    std::array<Motion, 5> motion = {};
    std::unordered_map<uint32_t, std::vector<Piece>> pieces;
    std::vector<Hit> pending;
    std::unordered_map<uint32_t, std::vector<Mark>> sections;
};
std::unordered_map<uint32_t, Victim> victims;
struct Skin
{
    uint32_t start, count, mesh;
    Victim* victim;
};
Skin current = {};
const std::vector<Piece>* detached = nullptr;

Impact_rule projectile_rule(Cpu& c)
{
    // 48507d queries the firing weapon's template. 485097 puts its ref
    // at message +0x10, resolved into EDI at 5099df. This survives a
    // weapon swap during flight. Contact +0x1c identifies the shooter.
    const uint32_t type = c.r[7];
    const uint32_t name = type ? c.rd32(type + 4) : 0;
    if (!name)
        return {};
    const Impact_rule rule = rule_for(guest_string(name, 80));
    if (!rule.chance)
        return {};
    const Cpu saved = c;
    const uint32_t ref = c.rd32(arg(c, 0) + 0x1c);
    c.r[1] = c.rd32(c.rd32(0x6a6c5c) + 0x98);
    const uint32_t shooter = call_guest(0x422b00, {ref}, true);
    c = saved;
    return shooter && c.rd32(shooter) == 0x656b08 ? rule : Impact_rule{};
}

uint32_t projectile(Cpu& c)
{
    // 0x509980 supplies a world-space contact. Scripted damage shares
    // this slot but arrives from a different call in the executable.
    if (c.rd32(c.r[4]) == 0x509c07 && (game->options.advanced_renderer || game->options.dismemberment))
    {
        const uint32_t actor = c.r[1], contact = arg(c, 0);
        const uint32_t skeleton = c.rd32(actor + 0x6c);
        const Impact_rule rule = game->options.dismemberment && injury_guard(c, actor) ? projectile_rule(c) : Impact_rule{};
        if (skeleton && (rule.chance || (game->options.persistent_hit_decals && game->options.advanced_renderer)))
        {
            Victim& victim = victims[actor];
            if (victim.skeleton != skeleton)
            {
                victim = {};
                victim.skeleton = skeleton;
            }
            // The gameplay node stores forward, up, right. The camera and renderer use right, up, forward.
            Hit& hit = victim.pending.emplace_back();
            hit.rule = rule;
            if (rule.chance)
                hit.time = clock_ms();
            hit.point = {c.rdf32(contact + 8), c.rdf32(contact + 4), c.rdf32(contact)};
        }
    }
    return 0x50a4c0;
}

// Closest point on the deformed triangle, stored as three weights so
// the mark follows the same piece of cloth on the next pose.
void consider(Hit& hit, FXMVECTOR point, Gpu_geometry geometry, const uint32_t* triangle)
{
    XMVECTOR v[3];
    for (int i = 0; i < 3; ++i)
        v[i] = XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(geometry.vertices[triangle[i]].position));
    auto dot = [](XMVECTOR a, XMVECTOR b) { return XMVectorGetX(XMVector3Dot(a, b)); };
    const XMVECTOR ab = v[1] - v[0], ac = v[2] - v[0], ap = point - v[0];
    const float aa = dot(ab, ab), bb = dot(ac, ac), cross = dot(ab, ac);
    const float denom = aa * bb - cross * cross;
    if (denom <= 1e-6f)
        return;
    auto keep = [&](XMVECTOR delta, float a, float b, float c)
    {
        const float d = dot(delta, delta);
        if (d < hit.distance)
        {
            hit.distance = d;
            hit.weights = {a, b, c};
            hit.mesh = current.mesh;
            std::copy_n(triangle, 3, hit.index);
        }
    };
    const float u = (bb * dot(ap, ab) - cross * dot(ap, ac)) / denom;
    const float w = (aa * dot(ap, ac) - cross * dot(ap, ab)) / denom;
    if (u >= 0 && w >= 0 && u + w <= 1)
        keep(ap - u * ab - w * ac, 1 - u - w, u, w);
    else
        for (int i = 0; i < 3; ++i)
        {
            const int j = (i + 1) % 3;
            const XMVECTOR edge = v[j] - v[i], p = point - v[i];
            const float t = std::clamp(dot(p, edge) / dot(edge, edge), 0.f, 1.f);
            float weights[3] = {};
            weights[i] = 1 - t;
            weights[j] = t;
            keep(p - t * edge, weights[0], weights[1], weights[2]);
        }
}
XMMATRIX camera_frame(const Camera_view& camera)
{
    auto vector = [](const float* v) { return XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(v)); };
    return XMMATRIX(vector(camera.axes[0]), vector(camera.axes[1]), vector(camera.axes[2]),
                    XMVectorSetW(vector(camera.position), 1));
}

uint32_t clock_ms()
{
    Cpu& cpu = current_cpu();
    return cpu.rd32(cpu.rd32(0x6a6c5c) + 0x38);
}

// Joining the cut ring to its centre makes a closed fan. Triangles
// wholly on the removed side become degenerate, including in shadow draws.
// No shared source mesh, skinning palette or collision state is edited.
void separate(Victim& victim, Gpu_draw& draw, Gpu_geometry geometry, FXMMATRIX matrix, const Camera_view& camera)
{
    Cpu& cpu = current_cpu();
    const XMMATRIX world = matrix * camera_frame(camera);
    // Single-stage FVF 0x152 uses set 0 for clothing. Set 3 is overwritten
    // by track_motion with previous XYZ after submission. Feed the fourth
    // fragment varying from set 2 on both the actor and the detached piece.
    constexpr unsigned cut_set = 2;
    std::vector<Limb> parts(current.count);
    unsigned present = 0;
    for (unsigned i = 0; i < current.count; ++i)
    {
        uint32_t source = current.mesh + 52 * i;
        parts[i] = victim.rig.part(cpu.rdf32(source), cpu.rdf32(source + 4), false);
        present |= 1u << parts[i];
        geometry.vertices[i].uv[cut_set][0] = 0;
    }
    if (!(present & victim.separated))
        return;
    auto& pieces = victim.pieces[current.mesh];
    detached = &pieces;
    draw.fragment.scene[1] |= 1u << 15;
    draw.vertex.coordinates[3][0] = cut_set;
    draw.vertex.coordinates[3][1] = draw.vertex.coordinates[3][2] = draw.vertex.coordinates[3][3] = 0;
    auto position = [&](uint32_t i)
    {
        return XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(geometry.vertices[i].position));
    };
    for (unsigned id = hand_left; id <= shin_right; ++id)
    {
        if (!(present & victim.separated & (1u << id)))
            continue;
        XMVECTOR sum = XMVectorZero();
        int edges = 0;
        const bool first = std::none_of(pieces.begin(), pieces.end(), [id](const Piece& p) { return p.limb == id; });
        Piece* piece = first ? &pieces.emplace_back() : nullptr;
        for (size_t j = 0; j + 2 < geometry.indices.size(); j += 3)
        {
            const auto* face = geometry.indices.data() + j;
            bool keep = false;
            for (int k = 0; k < 3; ++k)
            {
                const auto a = face[k], b = face[(k + 1) % 3];
                if (parts[a] == id)
                {
                    keep = true;
                    if (parts[b] != id)
                    {
                        sum += (position(a) + position(b)) * 0.5f;
                        ++edges;
                    }
                }
            }
            if (piece && keep)
                piece->indices.insert(piece->indices.end(), face, face + 3);
        }
        XMVECTOR centre = edges ? sum / float(edges) : position(0);
        auto close = [&](Gpu_vertex& vertex)
        {
            XMStoreFloat3(reinterpret_cast<XMFLOAT3*>(vertex.position), centre);
            vertex.uv[cut_set][0] = 1;
        };
        if (piece)
        {
            piece->limb = Limb(id);
            XMStoreFloat4x4(&piece->world, world);
            piece->vertices.assign(geometry.vertices.begin(), geometry.vertices.end());
            XMVECTOR mid = XMVectorZero();
            int n = 0;
            for (unsigned i = 0; i < current.count; ++i)
            {
                if (parts[i] != id)
                    close(piece->vertices[i]);
                else
                {
                    mid += position(i);
                    ++n;
                }
            }
            auto& motion = victim.motion[id];
            if (!motion.ready)
            {
                XMStoreFloat3(&motion.pivot, XMVector3TransformCoord(mid / float(n), world));
                motion.start = clock_ms();
                motion.floor = XMVectorGetY(world.r[3]);
                motion.ready = true;
            }
        }
        for (unsigned i = 0; i < current.count; ++i)
            if (parts[i] == id)
                close(geometry.vertices[i]);
    }
}
}

void impacts_install(Cpu& c)
{
    constexpr uint32_t slot = 0x655ef4;
    if (c.rd32(slot) != 0x50a4c0)
        fatal("Hit decals: NPC projectile handler moved");
    c.wr32(slot, thunk_create("NPC projectile contact", projectile));
}

void impacts_reset()
{
    current = {};
    detached = nullptr;
    victims.clear();
    injury_reset();
}

void impacts_present()
{
    current = {};
    for (auto& [actor, victim] : victims)
    {
        for (Hit& hit : victim.pending)
        {
            ++hit.frames;
            if (!hit.mesh)
                continue;
            if (hit.rule.chance && victim.rig.human())
            {
                victim.rig.measured = true;
                const Limb limb = victim.rig.part(hit.bind.x, hit.bind.y, true);
                if (victim.sever(limb, hit.time, hit.rule))
                    injury_hit(current_cpu(), actor, limb >= shin_left, limb == shin_left || limb == hand_left);
            }
            if (!game->options.persistent_hit_decals)
                continue;
            auto& marks = victim.sections[hit.mesh];
            if (marks.size() == marks_per_section)
                marks.erase(marks.begin());
            marks.push_back(hit);
        }
        std::erase_if(victim.pending, [](const Hit& hit) { return hit.mesh || hit.frames >= 4; });
    }
}

void impacts_skin(Cpu& c, uint32_t destination, uint32_t count, uint32_t source)
{
    current = {};
    if (victims.empty())
        return;
    // At 0x1000b165 the current section points to its render entry.
    // Resolve the node exactly as the animation pass at 0x1001c960.
    const uint32_t section = c.rd32(c.r[4] + 0x28), entry = c.rd32(section + 4);
    const uint32_t id = c.rd32(entry + 0x44);
    if (!id)
        return;
    const uint32_t table = c.rd32(c.r[5] + 0xb1);
    const uint32_t node = c.rd32(table + 0x1ff8 + 0x3c * (id & 0x7fff));
    if (!node)
        return;
    const uint32_t actor = c.rd32(node + 0x54);
    const auto found = victims.find(actor);
    if (found != victims.end() && found->second.skeleton == c.rd32(actor + 0x6c))
    {
        Victim& victim = found->second;
        current = {destination, count, source, &victim};
        if (!victim.rig.measured && game->options.dismemberment && !victim.pending.empty())
            victim.rig.include(c, source, count);
    }
}

bool impacts_section(uint32_t start)
{
    return current.victim && start == current.start;
}

void impacts_draw(uint32_t start, Gpu_draw& draw, Gpu_geometry geometry)
{
    detached = nullptr;
    if (!current.victim || start != current.start || current.count != geometry.vertices.size() ||
        (!game->options.advanced_renderer && !game->options.dismemberment) || draw.pipeline.blend || !draw.pipeline.depth_write ||
        draw.pipeline.topology != 4 || draw.fragment.test[2] != 1 || draw.tiling != Tile_mode::authored)
        return;
    const Camera_view camera = camera_view();
    if (!camera.known)
        return;
    const XMMATRIX matrix = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(draw.vertex.world_view));
    Victim& victim = *current.victim;
    if (!victim.pending.empty())
    {
        const XMMATRIX inverse = XMMatrixInverse(nullptr, matrix);
        for (Hit& hit : victim.pending)
        {
            // Compare all sections this frame. The next frame uses only
            // the winning triangle and never searches the mesh again.
            const XMVECTOR delta = XMLoadFloat3(&hit.point) - XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(camera.position));
            XMVECTOR view = XMVectorZero();
            for (int i = 0; i < 3; ++i)
                view = XMVectorSetByIndex(view, XMVectorGetX(XMVector3Dot(delta, XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(camera.axes[i])))), i);
            const XMVECTOR point = XMVector3TransformCoord(view, inverse);
            const float prior = hit.distance;
            for (size_t i = 0; i + 2 < geometry.indices.size(); i += 3)
                consider(hit, point, geometry, geometry.indices.data() + i);
            if (hit.rule.chance && hit.distance < prior)
            {
                // Transfer the closest skinned point to the rest mesh so a
                // hand across the chest still belongs to the correct arm.
                Cpu& cpu = current_cpu();
                auto coordinate = [&](int axis)
                {
                    auto value = [&](int i) { return cpu.rdf32(current.mesh + 52 * hit.index[i] + axis); };
                    return value(0) * hit.weights.x + value(1) * hit.weights.y + value(2) * hit.weights.z;
                };
                hit.bind = {coordinate(0), coordinate(4)};
            }
        }
    }
    if (victim.separated)
        separate(victim, draw, geometry, matrix, camera);
    if (!game->options.advanced_renderer)
        return;
    const auto section = victim.sections.find(current.mesh);
    if (section == victim.sections.end())
        return;
    unsigned count = 0;
    for (const Mark& mark : section->second)
    {
        if (*std::max_element(mark.index, mark.index + 3) >= current.count)
            continue;
        auto vertex = [&](int i) { return XMLoadFloat3(reinterpret_cast<const XMFLOAT3*>(geometry.vertices[mark.index[i]].position)); };
        const XMVECTOR centre = vertex(0) * mark.weights.x + vertex(1) * mark.weights.y + vertex(2) * mark.weights.z;
        XMStoreFloat4(reinterpret_cast<XMFLOAT4*>(draw.fragment.impacts[count++]), XMVector3TransformCoord(centre, matrix));
    }
    draw.fragment.scene[1] |= count << 10;
}

// The source draw has now been queued, so the GPU frame arrays may grow.
// Borrow only the material of the matching visible section. World-space
// debris settles on the local plane under the actor at the time of impact.
void impacts_pieces(const Gpu_draw& draw)
{
    if (!detached)
        return;
    const XMMATRIX view = XMMatrixInverse(nullptr, camera_frame(camera_view()));
    for (const Piece& piece : *detached)
    {
        const auto& motion = current.victim->motion[piece.limb];
        const float t = std::min(1.0f, (clock_ms() - motion.start) * 0.001f);
        const XMMATRIX world = XMLoadFloat4x4(&piece.world);
        const XMVECTOR mid = XMLoadFloat3(&motion.pivot);
        const float height = XMVectorGetY(mid) - motion.floor;
        const float side = piece.limb == hand_left || piece.limb == shin_left ? 1.f : -1.f;
        const float floor = piece.limb >= shin_left ? 8.f : 4.f;
        const float fall = std::max(floor - height, 45 * t - 490 * t * t);
        const float drift = side * 40 * (1 - std::exp(-6 * t));
        const XMVECTOR move = XMVectorSet(drift, fall, -18 * t, 0);
        const float angle = side * std::min(1.f, t * 3) * XM_PIDIV2;
        Gpu_draw pass = draw;
        pass.fragment.scene[1] = 1u << 15;
        XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(pass.vertex.world_view),
                        world * XMMatrixTranslationFromVector(-mid) * XMMatrixRotationZ(angle) *
                        XMMatrixTranslationFromVector(mid + move) * view);
        gpu_draw(pass, piece.vertices, piece.indices);
    }
    detached = nullptr;
}
