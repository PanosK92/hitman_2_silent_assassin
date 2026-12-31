#include "imports.h"
#include "aether.h"
#include <map>
#include <immintrin.h>
#include <SDL3/SDL_cpuinfo.h>
#include <algorithm>
#include <cmath>
#include <cstring>

uint32_t page_1000f000(Cpu& c, uint32_t pc);
uint32_t page_10010000(Cpu& c, uint32_t pc);

namespace
{
// Lights are in the same space as the source vertices. Keep only point lamps,
// excluding the projected suns and hemisphere fill. Match the finished buffer
// when the game draws it, before losing its object-to-view transform.
struct Lit_batch
{
    float position[3];
    uint32_t diffuse;
    bool world = false;
    std::vector<Lamp> lamps;
};
std::map<uint32_t, Lit_batch> batches;

// RenderD3D 0x10010337 and 0x100104ac each prepare up to 16 morph
// vertices. Interpolate the position, normal and UV, retaining the first
// frame's packed colour. The original call site supplies the lighting arguments.
template<class Real>
uint32_t blend_batch(Cpu& c, uint32_t a, uint32_t b)
{
    const uint32_t sp = c.r[4];
    c.wr32(sp + 0x14, a);
    c.wr32(sp + 0x38, b);
    c.wr32(sp + 0x50, b - a);
    const uint32_t count = std::min(c.r[7], 16u);
    c.r[6] = count;
    c.r[7] -= count;
    const Real weight = c.rdf32(sp + 0x18);
    Real value = 0;
    if constexpr (sizeof(Real) == 8)
    {
        const __m128d w = _mm_set1_pd(weight);
        __m128d pair = _mm_setzero_pd();
        for (uint32_t i = 0; i < count * 36; i += 36)
        {
            // The first six floats are position and normal. Skip packed
            // colour, then interpolate UV and retain the last unrounded V.
            auto interpolate = [&](uint32_t j)
            {
                const auto load = [&](uint32_t p)
                {
                    const auto* src = reinterpret_cast<const __m128i*>(c.host(p + j));
                    return _mm_cvtps_pd(_mm_castsi128_ps(_mm_loadl_epi64(src)));
                };
                const __m128d from = load(a);
                pair = _mm_add_pd(_mm_mul_pd(_mm_sub_pd(load(b), from), w), from);
                _mm_storel_epi64(reinterpret_cast<__m128i*>(c.host(0x1004c6b8 + j)), _mm_castps_si128(_mm_cvtpd_ps(pair)));
            };
            interpolate(i);
            interpolate(i + 8);
            interpolate(i + 16);
            c.wr32(0x1004c6b8 + i + 24, c.rd32(a + i + 24));
            interpolate(i + 28);
        }
        value = _mm_cvtsd_f64(_mm_unpackhi_pd(pair, pair));
    }
    else
    {
        for (uint32_t i = 0; i < count * 36; i += 36)
        {
            for (uint32_t j = i; j < i + 36; j += 4)
            {
                if (j == i + 24)
                {
                    c.wr32(0x1004c6b8 + j, c.rd32(a + j));
                    continue;
                }
                const Real from = c.rdf32(a + j), to = c.rdf32(b + j);
                value = (to - from) * weight + from;
                c.wrf32(0x1004c6b8 + j, (float)value);
            }
        }
    }
    c.st(7) = value;
    c.wr32(sp + 0x24, 0);
    c.cf = 0;
    c.zf = 1;
    return page_10010000(c, 0x10010483);
}

#ifdef __GNUC__
#pragma GCC push_options
#pragma GCC target("avx")
#endif
// RenderD3D.dll 0x1000f490
// Four vertices use the same light table. Keep x87 intermediates in double
// precision, with explicit single-precision spills where RenderD3D does them.
// A mask drops individual vertices from a light without changing the order
// of accumulation at the others.
struct Four
{
    __m256d v;

    Four(double x) : v(_mm256_set1_pd(x)) {}
    Four(__m256d x) : v(x) {}
    Four operator+(Four b) const { return _mm256_add_pd(v, b.v); }
    Four operator-(Four b) const { return _mm256_sub_pd(v, b.v); }
    Four operator*(Four b) const { return _mm256_mul_pd(v, b.v); }
    Four operator/(Four b) const { return _mm256_div_pd(v, b.v); }
    Four operator-() const { return _mm256_xor_pd(v, _mm256_set1_pd(-0.0)); }
    Four absolute() const { return _mm256_andnot_pd(_mm256_set1_pd(-0.0), v); }
    Four rounded() const { return _mm256_cvtps_pd(floats()); }
    __m128 floats() const { return _mm256_cvtpd_ps(v); }
};

Four above(Four a, Four b, Four yes, Four no)
{
    return _mm256_blendv_pd(no.v, yes.v, _mm256_cmp_pd(a.v, b.v, _CMP_GT_OQ));
}

__declspec(noinline) void light_four(Cpu& c, uint32_t src, uint32_t slot, uint32_t lights, uint32_t light_count, uint32_t flags)
{
    // The normal is followed by the packed colour. Transpose all four
    // vertices in two groups to read each field once for every light.
    auto fields = [&](uint32_t offset, Four& x, Four& y, Four& z)
    {
        __m128 a, b, d, e;
        const uint8_t* data = c.host(src + offset);
        std::memcpy(&a, data, 16);
        std::memcpy(&b, data + 36, 16);
        std::memcpy(&d, data + 72, 16);
        std::memcpy(&e, data + 108, 16);
        _MM_TRANSPOSE4_PS(a, b, d, e);
        x = _mm256_cvtps_pd(a);
        y = _mm256_cvtps_pd(b);
        z = _mm256_cvtps_pd(d);
        return _mm_castps_si128(e);
    };
    Four px = 0, py = 0, pz = 0, nx = 0, ny = 0, nz = 0;
    fields(0, px, py, pz);
    const __m128i argb = fields(12, nx, ny, nz);
    const Four unit = c.rdf32(0x10042678);
    auto channel = [&](int shift)
    {
        const __m128i v = _mm_and_si128(_mm_srli_epi32(argb, shift), _mm_set1_epi32(255));
        return Four(_mm256_cvtepi32_pd(v)) * unit;
    };
    const bool additive = flags & 0x2000;
    const Four alpha = channel(24) * (additive ? 2 : 1);
    const Four tint[3] = {channel(16).rounded(), channel(8).rounded(), channel(0).rounded()};
    const Four black = additive ? (Four(2) - alpha).rounded() : Four(0);
    Four rgb[3] = {black, black, black};
    for (uint32_t j = 0; j < light_count; ++j)
    {
        const uint32_t light = lights + 132 * j;
        const uint32_t type = c.rd32(light);
        if (type > 3 || (type != 3 && additive && !(c.rd32(light + 4) & 16)))
            continue;
        auto value = [&](int k) -> Four { return c.rdf32(light + k * 4); };
        Four intensity = 1;
        __m256d visible = _mm256_cmp_pd(intensity.v, intensity.v, _CMP_EQ_OQ);
        auto reject = [&](__m256d mask)
        {
            visible = _mm256_andnot_pd(mask, visible);
            return !_mm256_movemask_pd(visible);
        };
        if (type == 3)
        {
            if (!additive && !(flags & 0x1000000))
                intensity = ((Four(1) - nz * value(7) - ny * value(6) - nx * value(5)) * 0.5).rounded();
        }
        else
        {
            const Four x = (px - value(2)).rounded(), y = (py - value(3)).rounded(), z = (pz - value(4)).rounded();
            const Four facing = (z * nz + x * nx + y * ny).rounded();
            if (reject(_mm256_cmp_pd(facing.v, _mm256_setzero_pd(), _CMP_GE_OQ)))
                continue;
            if (type == 2)
            {
                auto project = [&](int k) { return (x * value(k) + y * value(k + 1) + z * value(k + 2)).rounded(); };
                const Four u = project(11), v = project(8), w = project(5);
                if (reject(_mm256_cmp_pd(w.v, _mm256_setzero_pd(), _CMP_LE_OQ)))
                    continue;
                const Four distance = _mm256_sqrt_pd((w * w + v * v + u * u).rounded().v);
                if (reject(_mm256_cmp_pd(distance.v, value(22).v, _CMP_GT_OQ)))
                    continue;
                const Four falloff = above(distance, value(20), (value(22) - distance) * value(24), 1);
                const Four inverse = Four(1) / w;
                const Four a = (u * value(29) * inverse).rounded().absolute();
                const Four b = (v * value(30) * inverse).rounded().absolute();
                if (reject(_mm256_cmp_pd(a.v, Four(1).v, _CMP_GT_OQ)) || reject(_mm256_cmp_pd(b.v, Four(1).v, _CMP_GT_OQ)))
                    continue;
                auto edge = [&](Four t) { return above(t, value(31), Four(1) - ((t - value(31)) * value(32)).rounded(), 1); };
                const Four fade = (edge(a) * edge(b)).rounded();
                intensity = (Four(3) - Four(2) * fade) * fade * fade * ((-facing / distance) * falloff).rounded();
            }
            else
            {
                const Four squared = x * x + z * z + y * y;
                if (reject(type == 1 ? _mm256_cmp_pd(squared.v, value(23).v, _CMP_GT_OQ) : _mm256_cmp_pd(squared.v, value(23).v, _CMP_GE_OQ)))
                    continue;
                const Four distance = _mm256_sqrt_pd(squared.rounded().v);
                if (type == 1)
                {
                    const Four factor = (value(22) - distance) * value(24);
                    const Four falloff = _mm256_blendv_pd(Four(1).v, factor.v, _mm256_cmp_pd(squared.rounded().v, value(21).v, _CMP_GE_OQ));
                    intensity = -(facing / distance) * falloff;
                }
                else
                {
                    const Four falloff = above(distance, value(20), ((value(22) - distance) * value(24)).rounded(), 1);
                    const Four inverse = (Four(1) / distance).rounded();
                    const Four cone = (z * inverse).rounded() * value(7) + (y * inverse).rounded() * value(6) + (x * inverse).rounded() * value(5);
                    if (reject(_mm256_cmp_pd(cone.v, value(25).v, _CMP_LT_OQ)))
                        continue;
                    intensity = -(falloff * inverse * facing);
                    const Four t = (cone.rounded() - value(25)) * value(28);
                    intensity = above(value(26), cone, intensity * ((Four(3) - Four(2) * t) * t * t), intensity);
                }
            }
        }
        for (int k = 0; k < 3; ++k)
        {
            const Four colour = value(14 + k);
            Four add = tint[k] * colour * intensity;
            if (type == 3)
            {
                if (additive)
                    add = colour * 2;
                else if (!(flags & 0x1000000))
                    add = (value(17 + k) * intensity + colour).rounded() * tint[k];
            }
            else if (type == 1 && k == 2)
                add = intensity * colour * tint[k];
            rgb[k] = _mm256_blendv_pd(rgb[k].v, (add + rgb[k]).rounded().v, visible);
        }
    }
    __m128 r = rgb[0].floats(), g = rgb[1].floats(), b = rgb[2].floats(), a = alpha.floats();
    _MM_TRANSPOSE4_PS(r, g, b, a);
    uint8_t* out = c.host(0x1004c8f8 + slot * 16);
    std::memcpy(out, &r, 16);
    std::memcpy(out + 16, &g, 16);
    std::memcpy(out + 32, &b, 16);
    std::memcpy(out + 48, &a, 16);
    r = tint[0].floats();
    g = tint[1].floats();
    b = tint[2].floats();
    a = _mm_setzero_ps();
    _MM_TRANSPOSE4_PS(r, g, b, a);
    out = c.host(0x1004c9f8 + slot * 12);
    std::memcpy(out, &r, 12);
    std::memcpy(out + 12, &g, 12);
    std::memcpy(out + 24, &b, 12);
    std::memcpy(out + 36, &a, 12);
}

// Convert the four floating-point colour channels together. Keep __ftol's
// scalar 64-bit conversion for values outside the signed 32-bit range.
__declspec(noinline) uint32_t pack_vertices(Cpu& c, uint32_t dst, uint32_t src, uint32_t count)
{
    constexpr uint32_t lit = 0x1004c8f8;
    for (uint32_t i = 0; i < count; ++i)
    {
        __m128 rgba;
        std::memcpy(&rgba, c.host(lit + 16 * i), 16);
        const __m256d channels = _mm256_cvtps_pd(_mm_shuffle_ps(rgba, rgba, _MM_SHUFFLE(3, 0, 1, 2)));
        const __m128i integers = _mm256_cvttpd_epi32(_mm256_mul_pd(channels, _mm256_set1_pd(127.5)));
        if (_mm_movemask_epi8(_mm_cmpeq_epi32(integers, _mm_set1_epi32(INT32_MIN))))
            return i;
        const __m128i words = _mm_packs_epi32(integers, integers);
        if (_mm_extract_epi16(words, 3) > 255)
            return i;
        const uint32_t colour = _mm_cvtsi128_si32(_mm_packus_epi16(words, words));
        std::memcpy(c.host(dst + 36 * i), c.host(src + 36 * i), 24);
        c.wr32(dst + 36 * i + 24, colour);
        c.wr64(dst + 36 * i + 28, c.rd64(src + 36 * i + 28));
    }
    return count;
}

#ifdef __GNUC__
#pragma GCC pop_options
#endif

// RenderD3D.dll 0x1000f490. The game lights batches of at most 16 vertices
// before uploading them. Keep its two scratch arrays and the same x87 rounding
// points, in particular before converting each colour component with __ftol.
template<class Real>
void light_vertices(Cpu& c, uint32_t dst, uint32_t src, uint32_t count, uint32_t lights, uint32_t light_count, uint32_t flags)
{
    constexpr uint32_t lit = 0x1004c8f8, base = 0x1004c9f8;
    const bool additive = flags & 0x2000;
    const Real unit = c.rdf32(0x10042678);
    static const bool avx = SDL_HasAVX();
    uint32_t parallel = sizeof(Real) == 8 && avx ? count & ~3u : 0;
    for (uint32_t i = 0; i < parallel; i += 4)
        light_four(c, src + 36 * i, i, lights, light_count, flags);
    if (parallel != count)
    {
        // Retain scalar NaN payloads for invalid vertex or light data.
        for (uint32_t i = 0; i < parallel; ++i)
        {
            __m128 rgba;
            std::memcpy(&rgba, c.host(lit + 16 * i), 16);
            if (_mm_movemask_ps(_mm_cmpunord_ps(rgba, rgba)))
                parallel = 0;
        }
    }
    for (uint32_t i = parallel; i < count; ++i)
    {
        const uint32_t colour = c.rd32(src + 36 * i + 24);
        const Real alpha = (colour >> 24) * (additive ? unit * 2 : unit);
        for (int k = 0; k < 3; ++k)
        {
            c.wrf32(base + 12 * i + 4 * k, float(((colour >> (16 - 8 * k)) & 255) * unit));
            c.wrf32(lit + 16 * i + 4 * k, additive ? float(2 - alpha) : 0.f);
        }
        c.wrf32(lit + 16 * i + 12, float(alpha));
    }
    Lit_batch* batch = nullptr;
    for (uint32_t j = 0; j < light_count; ++j)
    {
        const uint32_t light = lights + 132 * j;
        const uint32_t type = c.rd32(light);
        if (type > 3 || (type != 3 && additive && !(c.rd32(light + 4) & 16)))
            continue;
        if (type == 1 && c.rdf32(light + 88) > 0)
        {
            if (!batch)
            {
                batch = &batches.try_emplace(batches.end(), dst)->second;
                batch->lamps.clear();
                batch->world = false;
                std::memcpy(batch->position, c.host(src), 12);
            }
            Lamp lamp;
            std::memcpy(lamp.centre, c.host(light + 8), 12);
            std::memcpy(lamp.colour, c.host(light + 56), 12);
            lamp.inner = c.rdf32(light + 80);
            lamp.radius = c.rdf32(light + 88);
            batch->lamps.push_back(lamp);
        }
        if (parallel == count)
            continue;
        auto value = [&](int field) -> Real { return c.rdf32(light + field * 4); };
        for (uint32_t i = parallel; i < count; ++i)
        {
            const uint32_t point = src + 36 * i;
            const Real nx = c.rdf32(point + 12), ny = c.rdf32(point + 16), nz = c.rdf32(point + 20);
            Real intensity = 1;
            if (type == 3)
            {
                // Hemisphere light interpolates two colours by the surface normal.
                if (!additive && !(flags & 0x1000000))
                    intensity = float(((1 - nz * value(7)) - ny * value(6) - nx * value(5)) * Real(0.5));
            }
            else
            {
                const Real x = float(c.rdf32(point) - value(2));
                const Real y = float(c.rdf32(point + 4) - value(3));
                const Real z = float(c.rdf32(point + 8) - value(4));
                const Real facing = float(z * nz + x * nx + y * ny);
                if (facing >= 0)
                    continue;
                if (type == 2)
                {
                    // Rectangular projected light in the light's own basis.
                    auto project = [&](int k) -> Real { return float(x * value(k) + y * value(k + 1) + z * value(k + 2)); };
                    const Real u = project(11), v = project(8), w = project(5);
                    if (w <= 0)
                        continue;
                    const Real distance = std::sqrt(Real(float(w * w + v * v + u * u)));
                    if (distance > value(22))
                        continue;
                    const Real falloff = distance > value(20) ? (value(22) - distance) * value(24) : 1;
                    const Real a = std::abs(float(u * value(29) * (1 / w)));
                    const Real b = std::abs(float(v * value(30) * (1 / w)));
                    if (a > 1 || b > 1)
                        continue;
                    auto edge = [&](Real t) -> Real { return t > value(31) ? Real(1) - float((t - value(31)) * value(32)) : 1; };
                    const Real fade = float(edge(a) * edge(b));
                    intensity = (3 - 2 * fade) * fade * fade * float((-facing / distance) * falloff);
                }
                else
                {
                    const Real squared = x * x + z * z + y * y;
                    if (squared > value(23) || (type == 0 && squared == value(23)))
                        continue;
                    const Real distance = std::sqrt(Real(float(squared)));
                    if (type == 1)
                    {
                        const Real falloff = float(squared) >= value(21) ? (value(22) - distance) * value(24) : 1;
                        intensity = -(facing / distance) * falloff;
                    }
                    else
                    {
                        const Real falloff = distance > value(20) ? float((value(22) - distance) * value(24)) : 1;
                        const Real inverse = float(1 / distance);
                        const Real cone = float(z * inverse) * value(7) + float(y * inverse) * value(6) + float(x * inverse) * value(5);
                        if (cone < value(25))
                            continue;
                        intensity = -(falloff * inverse * facing);
                        if (cone < value(26))
                        {
                            const Real t = (float(cone) - value(25)) * value(28);
                            intensity *= (3 - 2 * t) * t * t;
                        }
                    }
                }
            }
            for (int k = 0; k < 3; ++k)
            {
                const uint32_t out = lit + i * 16 + k * 4;
                const Real tint = c.rdf32(base + i * 12 + k * 4);
                const Real colour = value(14 + k);
                Real add = tint * colour * intensity;
                if (type == 3)
                {
                    if (additive)
                        add = colour * 2;
                    else if (!(flags & 0x1000000))
                        add = float(value(17 + k) * intensity + colour) * tint;
                }
                else if (type == 1 && k == 2)
                    add = intensity * colour * tint;
                c.wrf32(out, float(add + c.rdf32(out)));
            }
        }
    }
    const uint32_t packed = parallel ? pack_vertices(c, dst, src, count) : 0;
    for (uint32_t i = packed; i < count; ++i)
    {
        auto channel = [&](int k)
        {
            const Real scaled = Real(c.rdf32(lit + 16 * i + k * 4)) * Real(127.5);
            return int(int64_t(scaled));
        };
        uint32_t colour = uint32_t(channel(3));
        for (int k = 0; k < 3; ++k)
            colour = (colour << 8) | std::clamp(channel(k), 0, 255);
        std::memcpy(c.host(dst + 36 * i), c.host(src + 36 * i), 36);
        c.wr32(dst + 36 * i + 24, colour);
    }
    if (batch)
        batch->diffuse = c.rd32(dst + 24);
}
}

const std::vector<Lamp>* vertex_lamps(uint32_t address, const Gpu_vertex& first, const float* view, const Camera_view& camera)
{
    auto it = batches.find(address);
    if (it == batches.end() || !camera.known || it->second.diffuse != first.diffuse || std::memcmp(it->second.position, first.position, 12))
        return nullptr;
    auto& batch = it->second;
    // A door can keep the same lit vertices as it swings. Reapplying its
    // new transform each frame would swing a copy of the room light too.
    if (!batch.world)
    {
        for (auto& lamp : batch.lamps)
        {
            float p[3];
            const auto& v = lamp.centre;
            for (int i = 0; i < 3; ++i)
                p[i] = v[0] * view[i] + v[1] * view[i+4] + v[2] * view[i+8] + view[i+12];
            for (int i = 0; i < 3; ++i)
                lamp.centre[i] = camera.position[i] + p[0] * camera.axes[0][i] + p[1] * camera.axes[1][i] + p[2] * camera.axes[2][i];
        }
        batch.world = true;
    }
    return &batch.lamps;
}

// A lock can leave a room's earlier vertices intact. Match them above until
// their buffer is destroyed or a new scene starts.
void forget_lamps(uint32_t address, uint32_t bytes)
{
    if (!address)
        batches.clear();
    else if (!batches.empty() && address <= batches.rbegin()->first)
    {
        auto first = batches.lower_bound(address);
        while (first != batches.end() && first->first < address + bytes)
            first = batches.erase(first);
    }
}

// RenderD3D has just converted the animation time into its integer
// frame number. Blend toward the next key, clamped to the last frame.
uint32_t render_first_morph(Cpu& c, uint32_t pc)
{
    if (pc != 0x10010337 || !c.r[7])
        return page_10010000(c, pc);
    const uint32_t sp = c.r[4], frame = c.r[0], stride = c.r[7] * 36;
    const uint32_t next = std::min(frame + 1, c.rd32(sp + 0x24) - 1);
    const uint32_t a = c.r[5] + stride * frame, b = c.r[5] + stride * next;
    // Preserve scalar x87 NaN payloads in malformed assets. The seventh
    // word is packed colour, so skip it when checking the vertex floats.
    const uint32_t bytes = std::min(c.r[7], 16u) * 36;
    for (uint32_t i = 0; i < bytes; i += 36)
        for (uint32_t j = i; j < i + 36; j += 4)
            if (j != i + 24 && (!std::isfinite(c.rdf32(a + j)) || !std::isfinite(c.rdf32(b + j))))
                return page_10010000(c, pc);
    const double weight = c.fround(c.st(0) - int32_t(frame));
    c.fpop();
    c.st(6) = weight;
    c.wrf32(sp + 0x18, float(weight));
    c.wr32(sp + 0x3c, c.r[6] + c.rd32(sp + 0x1c) + 0x28);

    return c.fcw & 0x300 ? blend_batch<double>(c, a, b) : blend_batch<float>(c, a, b);
}

uint32_t render_vertex_lighting(Cpu& c, uint32_t pc)
{
    if (pc != 0x1000f490)
        return page_1000f000(c, pc);
    const uint32_t dst = arg(c, 0), src = arg(c, 1), count = arg(c, 2), flags = arg(c, 5);
    if (!count || count > 16 || (dst < src + 36 * count && src < dst + 36 * count))
        return page_1000f000(c, pc);
    // Relit vertices lose their old lamps. A muzzle flash would otherwise stay on
    // where the first vertex faces away and keeps its colour.
    forget_lamps(dst, 36 * count);
    if (!(flags & 0x80))
    {
        std::memcpy(c.host(dst), c.host(src), 36 * count);
        for (uint32_t i = 0; i < count; ++i)
            c.wr32(dst + 36 * i + 24, (c.rd32(src + 36 * i + 24) >> 1) & 0x7f7f7f7f);
        c.r[0] = dst + 36 * count + 4;
        c.r[1] = src + 36 * count + 12;
        c.r[2] = src - dst;
    }
    else
    {
        if (c.fcw & 0x300)
            light_vertices<double>(c, dst, src, count, arg(c, 3), arg(c, 4), flags);
        else
            light_vertices<float>(c, dst, src, count, arg(c, 3), arg(c, 4), flags);
        c.r[0] = 0;
        c.r[1] = c.rd32(src + 36 * count - 4);
        c.r[2] = c.rd32(src + 36 * count - 16);
    }
    const uint32_t next = c.pop32();
    c.r[4] += 24;
    if (next == 0x100104ac && c.r[7])
    {
        const uint32_t sp = c.r[4], advance = c.r[6] * 36;
        const uint32_t a = c.r[3] + advance, b = c.rd32(sp + 0x38) + advance;
        c.wr32(sp + 0x2c, c.r[5] + advance);
        return c.fcw & 0x300 ? blend_batch<double>(c, a, b) : blend_batch<float>(c, a, b);
    }
    return next;
}
