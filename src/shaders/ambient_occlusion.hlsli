// CORTAO, circular occluder ray traced ambient occlusion (cortao/, unchanged, see cortao/LICENSE), run as in Spartan
// Engine's ssao.hlsl: prepass, main pass, temporal accumulation with variance, and three denoising steps. What differs:
// depth and normal come from geometry.hlsli, the game has no motion vectors, so history follows the camera alone, and the
// bent normal is left out because nothing here lights with it.
// The game's view space looks down +z, CORTAO's down -z, so z flips where the two meet.
#include "geometry.hlsli"

#define CORTAO_HLSL                    1
#define CORTAO_PERSPECTIVE_PROJECTION  1
#define CORTAO_PACKED_NORMAL_BITS      10

#define SOURCE(number, type, name) \
    [[vk::combinedImageSampler]][[vk::binding(number, 0)]] type name : register(t##number, space0); \
    [[vk::combinedImageSampler]][[vk::binding(number, 0)]] SamplerState name##_sampler : register(s##number, space0);
#define TARGET(number, type, layout, name) \
    [[vk::image_format(layout)]][[vk::binding(number, 1)]] RWTexture2D<type> name : register(u##number, space1);

[[vk::binding(0, 2)]] cbuffer Settings : register(b0, space2)
{
    row_major float4x4 previous_from_view; // this picture's view space to the last one's
    float4 projection;                     // x scale, y scale, x offset, y offset
    float4 previous_projection;
    uint2 size;
    uint frame;
    uint reset;                            // there is no history
    uint step_size;                        // of the denoiser: 1, 2, 4
    uint final_pass;
    float radius;                          // in the game's units
    float padding;
};

static const float screen_radius_ratio = 2;     // the largest sampling radius as a fraction of the picture's height
static const float mip_bias = -4;
static const float max_slope_compensation = 4;
static const float backface_threshold = 0.5;
static const float backface_boost = 0;
static const float power = 1.4;                 // makes up for gaps between the discs and for a single layer of depth
// Spartan keeps 32. Without motion vectors a shorter history keeps what characters leave behind short.
static const float history_max_frames = 16;
static const float max_depth = 64000;           // the history's depth is 16-bit floating point
static const float sky_threshold = 64512;
static const float sky_depth = 65504;

uint pcg_hash(uint state)
{
    state = state * 747796405u + 2891336453u;
    const uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

float stored_depth(float depth)
{
    return depth > 0 ? min(depth, max_depth) : sky_depth;
}

float4 unproject_terms(float4 p)
{
    return float4(2 / p.x, -2 / p.y, (-1 - p.z) / p.x, (1 - p.w) / p.y);
}

float3 view_position(float2 uv, float depth)
{
    const float4 terms = unproject_terms(projection);
    return float3((uv * terms.xy + terms.zw) * depth, depth);
}

#if defined(OCCLUSION_PREPASS)

SOURCE(0, Texture2D<float2>, geometry)
TARGET(0, float, "r32f", mip_0)
TARGET(1, float, "r32f", mip_1)
TARGET(2, float, "r32f", mip_2)
TARGET(3, float, "r32f", mip_3)
TARGET(4, float, "r32f", mip_4)
TARGET(5, float, "r32f", mip_5)
TARGET(6, float, "r32f", mip_6)
TARGET(7, float, "r32f", mip_7)

#include "cortao/CORTAOPrepass.h"

// One over the distance, so nothing is 0 as in a reversed depth buffer.
cortao_float cortao_loadDepth(cortao_int2 pixel)
{
    const float depth = geometry.Load(int3(pixel, 0)).x;
    return depth > 0 ? 1 / depth : 0;
}

cortao_float3 cortao_loadNormal(cortao_int2 pixel)
{
    return unpack_normal(geometry.Load(int3(pixel, 0)).y) * float3(1, 1, -1);
}

void cortao_writePackedData(cortao_int2 pixel, cortao_int level, cortao_uint data)
{
    switch (level)
    {
    case 0: mip_0[pixel] = asfloat(data); break;
    case 1: mip_1[pixel] = asfloat(data); break;
    case 2: mip_2[pixel] = asfloat(data); break;
    case 3: mip_3[pixel] = asfloat(data); break;
    case 4: mip_4[pixel] = asfloat(data); break;
    case 5: mip_5[pixel] = asfloat(data); break;
    case 6: mip_6[pixel] = asfloat(data); break;
    case 7: mip_7[pixel] = asfloat(data); break;
    }
}

[numthreads(8, 8, 1)]
void main(uint3 thread : SV_DispatchThreadID)
{
    CORTAOPrepassParameters parameters = (CORTAOPrepassParameters)0;
    parameters.packedResolution = size.x | (size.y << 16u);
    parameters.depthScale = 1;
    parameters.depthOffset = 0;
    parameters.randomSeed = pcg_hash(frame);
    parameters.mipCount = 8;
    cortao_prepass(thread.xy, parameters);
}

#elif defined(OCCLUSION_MAIN)

SOURCE(0, Texture2D<float2>, geometry)
SOURCE(1, Texture2D<float>, packed)
SOURCE(2, Texture2D<float2>, blue_noise)
SOURCE(3, Texture3D<float>, occluders)
TARGET(0, float, "r32f", result)

#define CORTAO_SAMPLE_COUNT          16
#define CORTAO_RAY_COUNT             16
#define CORTAO_OCCLUDER_LOOKUP_TABLE 1
#define CORTAO_CUSTOM_NOISE          1
#include "cortao/CORTAOMainPass.h"

cortao_float4 cortao_customNoise(cortao_int2 pixel)
{
    const float2 first = blue_noise.Load(int3(uint2(pixel) & 127u, 0));
    const float2 second = blue_noise.Load(int3(uint2(pixel + int2(43, 11)) & 127u, 0));
    return frac(float4(first, second) + float(frame & 1023u) * float4(0.75487766625, 0.56984029100, 0.61803398875, 0.43015970900));
}

cortao_uint cortao_samplePackedData(cortao_float2 uv, cortao_float level, cortao_uint2 resolution)
{
    const bool inside = all(uv >= 0) && all(uv < 1);
    const uint last = min(5u, uint(firstbithigh(min(resolution.x, resolution.y))));
    const uint mip = uint(clamp(floor(level + 0.5), 0, float(last)));
    const uint2 pixel = min(uint2(saturate(uv) * resolution) >> mip, (resolution >> mip) - 1u);
    const uint data = asuint(packed.Load(int3(pixel, mip)));
    return inside ? data : 0u;
}

cortao_half3 cortao_loadNormal(cortao_int2 pixel)
{
    return unpack_normal(geometry.Load(int3(pixel, 0)).y) * float3(1, 1, -1);
}

// The table's 16-bit masks come through a 16-bit normalised format unchanged.
cortao_uint cortao_sampleOccluderLookupTable(cortao_float3 place)
{
    const int3 cell = clamp(int3(floor(place * float3(24, 24, 16))), 0, int3(23, 23, 15));
    return uint(occluders.Load(int4(cell, 0)) * 65535 + 0.5);
}

void cortao_writeResult(cortao_int2 pixel, cortao_half visibility, cortao_half3 bent_normal, cortao_half3x3 tangent_space, cortao_uint rays)
{
    result[pixel] = saturate(visibility);
}

[numthreads(8, 8, 1)]
void main(uint3 thread : SV_DispatchThreadID)
{
    if (any(thread.xy >= size))
        return;
    const float depth = packed.Load(int3(thread.xy, 0));
    if (depth == 0)
    {
        result[thread.xy] = 1;
        return;
    }
    const float inverse_x = 1 / projection.x, inverse_y = 1 / projection.y;
    const float apparent_max = inverse_y * screen_radius_ratio * 2;
    CORTAOMainPassParameters parameters = (CORTAOMainPassParameters)0;
    parameters.packedResolution = size.x | (size.y << 16u);
    parameters.randomSeed = pcg_hash(frame);
    parameters.normalBias = inverse_x / size.x * sqrt(2.0);
    parameters.radius = radius;
    parameters.unprojectParams = unproject_terms(projection);
    parameters.projectionParams = float4(0.5 * projection.x, -0.5 * projection.y, -0.5 - 0.5 * projection.z, -0.5 + 0.5 * projection.w);
    parameters.maxApparentCircleRadiusCoefficient = apparent_max / sqrt(apparent_max * apparent_max + 1);
    parameters.mipBias = log2(projection.y * size.y * 0.5) + mip_bias;
    parameters.inverseMaxSlopeCompensation = 1 / max_slope_compensation;
    parameters.backfaceThreshold = backface_threshold;
    parameters.backfaceBoost = backface_boost;
    cortao_mainPass(thread.xy, parameters, depth);
}

#elif defined(OCCLUSION_TEMPORAL)

SOURCE(0, Texture2D<float2>, geometry)
SOURCE(1, Texture2D<float2>, previous_geometry)
SOURCE(2, Texture2D<float>, raw)
SOURCE(3, Texture2D<float>, history)
SOURCE(4, Texture2D<float4>, history_meta) // distance, age, second moment, variance
TARGET(0, float, "r32f", result)
TARGET(1, float4, "rgba16f", result_meta)

struct History
{
    float visibility, second_moment, age, accept;
};

// Each corner's depth is predicted on the surface's own plane, so slopes keep their history and edges lose it.
History fetch_history(float2 uv, float expected_depth, float2 slope, float3 normal, float gate_low, float gate_high)
{
    History found = (History)0;
    if (any(uv < 0) || any(uv > 1))
        return found;
    const float2 at = clamp(uv * size - 0.5, 0, float2(size) - 1);
    const int2 base = int2(floor(at));
    const float2 part = at - base;
    float total = 0;
    for (uint i = 0; i < 4; ++i)
    {
        const int2 corner = int2(i & 1u, i >> 1u);
        const int2 pixel = clamp(base + corner, 0, int2(size) - 1);
        const float4 meta = history_meta.Load(int3(pixel, 0));
        if (meta.x >= sky_threshold)
            continue;
        const float2 away = float2(corner) - part;
        const float expected = expected_depth + dot(slope, away);
        const float2 side = lerp(1 - part, part, float2(corner));
        float weight = side.x * side.y * (1 - smoothstep(gate_low, gate_high, abs(meta.x - expected) / max(expected_depth, 1e-3)));
        weight *= smoothstep(0.60, 0.88, dot(unpack_normal(previous_geometry.Load(int3(pixel, 0)).y), normal));
        found.visibility += history.Load(int3(pixel, 0)) * weight;
        found.second_moment += meta.z * weight;
        found.age += meta.y * history_max_frames * weight;
        total += weight;
    }
    found.accept = smoothstep(0.15, 0.65, total);
    if (total > 0)
    {
        found.visibility /= total;
        found.second_moment /= total;
        found.age /= total;
    }
    return found;
}

[numthreads(8, 8, 1)]
void main(uint3 thread : SV_DispatchThreadID)
{
    if (any(thread.xy >= size))
        return;
    const int2 pixel = int2(thread.xy), last = int2(size) - 1;
    const float2 centre = geometry.Load(int3(pixel, 0));
    if (centre.x == 0)
    {
        result[pixel] = 1;
        result_meta[pixel] = float4(sky_depth, 1, 1, 0);
        return;
    }
    const float depth = stored_depth(centre.x), depth_scale = 1 / max(depth, 1e-3);
    const float3 normal = unpack_normal(centre.y);
    const float raw_visibility = raw.Load(int3(pixel, 0));

    float near_depth[9], near_visibility[9];
    float3 near_normal[9];
    int i = 0;
    for (i = 0; i < 9; ++i)
    {
        const int3 near = int3(clamp(pixel + int2(i % 3, i / 3) - 1, 0, last), 0);
        const float2 value = geometry.Load(near);
        near_depth[i] = stored_depth(value.x);
        near_normal[i] = unpack_normal(value.y);
        near_visibility[i] = raw.Load(near);
    }
    const float2 ahead = float2(near_depth[5], near_depth[7]) - depth, behind = depth - float2(near_depth[3], near_depth[1]);
    const float2 slope = float2(abs(ahead.x) < abs(behind.x) ? ahead.x : behind.x, abs(ahead.y) < abs(behind.y) ? ahead.y : behind.y);

    // The surface's own mean and variance around the pixel bound the history and start where there is none.
    float sum = 0, sum_squares = 0, total = 0, lowest = raw_visibility, highest = raw_visibility;
    for (i = 0; i < 9; ++i)
    {
        const int2 away = int2(i % 3, i / 3) - 1;
        const float off_plane = abs(near_depth[i] - depth - dot(slope, float2(away))) * depth_scale;
        const float surface = (1 - smoothstep(0.015, 0.08, off_plane)) * exp2(-14 * (1 - saturate(dot(normal, near_normal[i]))));
        const float weight = surface * (2 - abs(away.x)) * (2 - abs(away.y));
        const float value = near_visibility[i];
        if (surface > 0.1)
        {
            lowest = min(lowest, value);
            highest = max(highest, value);
        }
        sum += value * weight;
        sum_squares += value * value * weight;
        total += weight;
    }
    const float mean = sum / total, mean_squares = sum_squares / total;
    const float variance = max(mean_squares - mean * mean, 0), deviation = sqrt(variance);

    const float2 uv = (float2(pixel) + 0.5) / size;
    const float3 position = view_position(uv, centre.x);
    const float3 previous = mul(float4(position, 1), previous_from_view).xyz;
    const float3 previous_normal = normalize(mul(normal, (float3x3)previous_from_view));
    const float2 previous_ndc = previous.xy * previous_projection.xy / max(previous.z, 1e-4) + previous_projection.zw;
    const float2 previous_uv = previous_ndc * float2(0.5, -0.5) + 0.5;
    const float moved = length((previous_uv - uv) * size);

    float blend = 1, history_visibility = mean, history_squares = mean_squares, age = 1;
    if (!reset && previous.z > 0 && moved <= 96)
    {
        const float grazing = (1 - saturate(abs(dot(normal, normalize(position))))) * 0.012;
        const float slack = saturate(moved / 32) * 0.015;
        const History found = fetch_history(previous_uv, min(previous.z, max_depth), slope, previous_normal, 0.008 + grazing + slack, 0.032 + grazing * 3 + slack * 4);
        if (found.accept > 0)
        {
            const float release = smoothstep(2, 8, moved), fast = smoothstep(10, 44, moved);
            const float settled = saturate(found.age / 8) * (1 - fast);
            const float strictness = smoothstep(6, 28, moved) * (1 - settled);
            // Wide at rest, so the history settles without flicker, and tight in motion.
            const float half_width = max(deviation * 2, (highest - lowest) * 0.5);
            const float low = min(lowest, mean - half_width), high = max(highest, mean + half_width);
            const float margin = 0.03 + (1 - strictness) * (half_width + 0.06);
            const float bounded = clamp(found.visibility, low - margin * (1 - release), high + margin);
            const float cut_low = lerp(0.06, 0.22, saturate(half_width * 2));
            const float trust = 1 - smoothstep(cut_low, cut_low + 0.16, abs(found.visibility - bounded));
            const float max_age = lerp(history_max_frames, 6, fast);
            const float uncovered = release * max(smoothstep(0.03, 0.10, mean - found.visibility - half_width), smoothstep(0.01, 0.04, lowest - found.visibility));
            const float accept = found.accept * lerp(1, trust, strictness) * (1 - uncovered);
            age = 1 + min(found.age, max_age - 1) * accept;
            history_visibility = bounded;
            history_squares = found.second_moment;
            blend = 1 / age;
        }
    }

    const float fresh = saturate(1 - (age - 1) / 3);
    const float visibility = saturate(lerp(history_visibility, lerp(raw_visibility, mean, fresh), blend));
    const float squares = saturate(lerp(history_squares, lerp(raw_visibility * raw_visibility, mean_squares, fresh), blend));
    const float temporal_variance = max(squares - visibility * visibility, 0);
    result[pixel] = visibility;
    result_meta[pixel] = float4(depth, saturate(age / history_max_frames), squares, lerp(max(variance, temporal_variance), temporal_variance, saturate((age - 1) / 4)));
}

#elif defined(OCCLUSION_DENOISE)

SOURCE(0, Texture2D<float2>, geometry)
SOURCE(1, Texture2D<float>, source)
SOURCE(2, Texture2D<float4>, meta)
TARGET(0, float, "r32f", result)

// A variance-guided a-trous filter that stops at edges: 3x3, then a cross two pixels wide, then a diagonal one of three.
[numthreads(8, 8, 1)]
void main(uint3 thread : SV_DispatchThreadID)
{
    if (any(thread.xy >= size))
        return;
    const int2 pixel = int2(thread.xy), last = int2(size) - 1;
    const float4 own = meta.Load(int3(pixel, 0));
    if (own.x >= sky_threshold)
    {
        result[pixel] = 1;
        return;
    }
    static const int2 around[16] =
    {
        int2(-1, -1), int2(0, -1), int2(1, -1), int2(-1, 0), int2(1, 0), int2(-1, 1), int2(0, 1), int2(1, 1),
        int2(-2, 0), int2(2, 0), int2(0, -2), int2(0, 2), int2(-3, -3), int2(3, -3), int2(-3, 3), int2(3, 3)
    };
    const float depth = own.x, centre = source.Load(int3(pixel, 0));
    const float3 normal = unpack_normal(geometry.Load(int3(pixel, 0)).y);
    const float3 position = view_position((float2(pixel) + 0.5) / size, depth);
    const float noisy = saturate(1 - own.y), deviation = sqrt(max(own.w, 1e-6));
    const float pixel_size = depth * 2 / (projection.y * size.y);
    const float reach = step_size == 4 ? 3.5 : float(step_size);
    const float plane = 1 / max(max(pixel_size * reach * 2.5, 0.012 * depth), 1e-4);
    const float decay = step_size == 1 ? 1 : step_size == 2 ? 0.8 : 0.6;
    const float likeness = 1 / max(lerp(2.6, 5, noisy) * decay * deviation + lerp(0.045, 0.14, noisy) * decay, 1e-4);
    const float doubt = saturate(noisy + deviation * 2);
    float total = step_size == 1 ? lerp(3.5, 1.5, doubt) : lerp(2.5, 1.2, doubt);
    float sum = centre * total;
    const uint first = step_size == 1 ? 0 : step_size == 2 ? 8 : 12, count = step_size == 1 ? 8 : 4;
    for (uint i = first; i < first + count; ++i)
    {
        const int2 at = clamp(pixel + around[i], 0, last);
        const float other_depth = meta.Load(int3(at, 0)).x;
        if (other_depth >= sky_threshold)
            continue;
        const float value = source.Load(int3(at, 0));
        const float3 other = view_position((float2(at) + 0.5) / size, other_depth);
        const float height = abs(dot(other - position, normal)) * plane;
        const float turn = lerp(16, 9, noisy) * (1 - saturate(dot(unpack_normal(geometry.Load(int3(at, 0)).y), normal)));
        const float kernel = step_size == 1 ? (around[i].x == 0 || around[i].y == 0 ? 2 : 1) : step_size == 2 ? 2 : 1.5;
        const float weight = kernel * exp2(-(height * height * 1.442695 + turn + abs(value - centre) * likeness));
        sum += value * weight;
        total += weight;
    }
    const float visibility = sum / total;
    result[pixel] = final_pass ? pow(saturate(visibility), power) : visibility;
}

#endif
