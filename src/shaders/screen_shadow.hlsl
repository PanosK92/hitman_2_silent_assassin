// Copyright 2023 Sony Interactive Entertainment.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// Bend Studio screen-space shadows, adapted from Spartan Engine's bend_sss_gpu.hlsl.
// A single directional light, reverse depth derived from Hitman's view-space Z, bounded
// 2D loads and writes. The full group shares its samples even on 32-lane hardware.
[[vk::combinedImageSampler]][[vk::binding(0, 0)]] Texture2D<float2> geometry : register(t0, space0);
[[vk::combinedImageSampler]][[vk::binding(0, 0)]] SamplerState geometry_sampler : register(s0, space0);
[[vk::image_format("r32f")]][[vk::binding(0, 1)]] RWTexture2D<float> visibility : register(u0, space1);

[[vk::binding(0, 2)]] cbuffer Settings : register(b0, space2)
{
    float4 light; // pixel position, projected depth at infinity (0), direction sign
    int2 wave_offset;
    int2 size;
};

static const int wave_size = 64;
static const int sample_count = 60;
static const int hard_samples = 2;
static const int fade_samples = 12;
static const float thickness = 0.005;
static const float bilinear_threshold = 0.04;
static const float contrast = 4;
groupshared float depths[2 * wave_size];

float reverse_depth(int2 pixel)
{
    if (any(pixel < 0) || any(pixel >= size))
        return 0;
    float z = geometry.Load(int3(pixel, 0)).x;
    return z > 0 ? 10.0 / z : 0; // infinite projection with a 10 cm near plane
}

[numthreads(wave_size, 1, 1)]
void main(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    // Bend's radial wave layout. Follow the major axis by exactly one pixel per lane.
    int2 xy = int2(group.yz) * wave_size + wave_offset;
    int2 s = sign(xy);
    bool horizontal = abs(xy.x + s.y) < abs(xy.y - s.x);
    xy += int(group.x) * (horizontal ? int2(s.y, 0) : int2(0, -s.x));
    float2 centre = floor(light.xy) + 0.5;
    float2 start = xy + centre;
    bool major_x = abs(xy.x) > abs(xy.y);
    float distance = abs(major_x ? start.x - light.x : start.y - light.y);
    float2 along = (start - light.xy) / max(distance, 1e-5);
    int step = light.w > 0 ? int(lane) : wave_size - 1 - int(lane);
    float2 pixel = start - along * step;
    int2 output_pixel = int2(floor(pixel));
    float direction = -light.w;
    distance -= step;

    // Each group loads 128 samples for 64 overlapping rays. A linear slope in
    // reciprocal depth belongs to one plane. Only a bend in that slope is an edge.
    float depth_floor = 0.5 / min(size.x, size.y);
    float start_depth = 0;
    [unroll]
    for (int i = 0; i < 2; ++i)
    {
        int2 base = int2(floor(pixel));
        float fraction = frac(major_x ? pixel.y : pixel.x) - 0.5;
        int side = fraction > 0 ? 1 : -1;
        int2 offset = major_x ? int2(0, side) : int2(side, 0);
        float a = reverse_depth(base);
        float b = reverse_depth(base + offset);
        float opposite = reverse_depth(base - offset);
        float threshold = max(a, depth_floor) * bilinear_threshold;
        bool edge = abs(a - b) > threshold && abs(b - 2 * a + opposite) > threshold;
        float depth = edge ? a : lerp(a, b, abs(fraction));
        float to_light = distance + wave_size * i * direction;
        depths[i * wave_size + lane] = to_light > 0 && depth > 0 ? depth / max(to_light, 1e-5) : 1e10;
        if (i == 0)
            start_depth = depth;
        pixel += along * (wave_size * direction);
    }
    GroupMemoryBarrierWithGroupSync();

    if (any(output_pixel < 0) || any(output_pixel >= size))
        return;
    if (start_depth <= 0 || distance + direction <= 0)
    {
        visibility[output_pixel] = 1;
        return;
    }
    // In projected space every sample of a ray toward the light has the same slope.
    // Test a finite thickness window, fading out over the last twelve samples.
    float scale = min(distance + direction, 1.0 / thickness) * distance / max(start_depth, depth_floor);
    float reference = start_depth / distance * scale + 1;
    float4 soft = 1;
    float hard = 1;
    [unroll]
    for (int i = 0; i < sample_count; ++i)
    {
        float delta = abs(reference - depths[lane + 1 + i] * scale);
        if (i < hard_samples)
            hard = min(hard, delta);
        if (i >= sample_count - fade_samples)
            delta += 0.75 * (i + 1 - (sample_count - fade_samples)) / (fade_samples + 1);
        soft[i & 3] = min(soft[i & 3], delta);
    }
    float average = dot(saturate(soft * contrast + (1 - contrast)), 0.25);
    hard = saturate(hard * contrast + (1 - contrast));
    visibility[output_pixel] = lerp(average, min(hard, average), smoothstep(depth_floor, 4 * depth_floor, start_depth));
}
