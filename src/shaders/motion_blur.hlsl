// World resolve at display resolution. Unlike a history blend, this samples
// only the current picture and never feeds the blur into a temporal upscaler.
[[vk::combinedImageSampler]][[vk::binding(0, 2)]] Texture2D<float4> scene : register(t0, space2);
[[vk::combinedImageSampler]][[vk::binding(0, 2)]] SamplerState scene_sampler : register(s0, space2);
[[vk::combinedImageSampler]][[vk::binding(1, 2)]] Texture2D<float4> bloom : register(t1, space2);
[[vk::combinedImageSampler]][[vk::binding(1, 2)]] SamplerState bloom_sampler : register(s1, space2);
[[vk::combinedImageSampler]][[vk::binding(2, 2)]] Texture2D<float2> geometry : register(t2, space2);
[[vk::combinedImageSampler]][[vk::binding(2, 2)]] SamplerState geometry_sampler : register(s2, space2);
[[vk::combinedImageSampler]][[vk::binding(3, 2)]] Texture2D<float4> motion : register(t3, space2);
[[vk::combinedImageSampler]][[vk::binding(3, 2)]] SamplerState motion_sampler : register(s3, space2);

cbuffer Settings : register(b0, space3)
{
    float4 tone;   // headroom, bloom strength, linear input, SDR output
    float4 target; // display size, shutter / frame interval, unused
    float4 render; // render size and current projection jitter in render pixels
    float4 projection;
    float4 previous_projection; // adjusted to use the current projection jitter
    row_major float4x4 previous_from_view;
};

#include "tone_curve.hlsli"

float3 radiance(float2 uv)
{
    float3 value = max(scene.SampleLevel(scene_sampler, uv, 0).rgb, 0);
    return tone.z > 0 ? value : pow(value, 2.2);
}

float view_depth(float2 uv)
{
    float z = geometry.SampleLevel(geometry_sampler, uv, 0).x;
    return z > 0 ? z : 1000000;
}

float2 displacement(float2 uv, float depth)
{
    float4 history = motion.SampleLevel(motion_sampler, uv, 0);
    if (history.w > 0)
        return history.xy;

    // Missing pose or newly exposed surface. As in upscale_prepare, use
    // the change in viewpoint, with the sky treated as a distant surface.
    float2 ndc = uv * float2(2, -2) + float2(-1, 1);
    float3 position = float3((ndc - projection.zw) / projection.xy * depth, depth);
    float3 previous = mul(float4(position, 1), previous_from_view).xyz;
    float2 projected = previous.xy * previous_projection.xy / max(previous.z, 1e-4) + previous_projection.zw;
    return previous.z > 0 ? (projected - ndc) * float2(0.5, -0.5) : 0;
}

float3 integrate_shutter(float2 uv)
{
    float2 source = uv + render.zw / render.xy;
    float depth = view_depth(source);
    float2 velocity = displacement(source, depth) * target.xy * target.z;
    float radius = length(velocity) * 0.5;
    float3 centre = radiance(uv);
    if (radius < 0.5)
        return centre;

    // Integrate symmetrically around the sample time. Clamp long streaks
    // and keep subpixel movements stable without a noisy dither pattern.
    float span = min(radius, 0.018 * target.y);
    int count = min(7, int(ceil(span)));
    float2 step_uv = velocity * (0.5 * span / (radius * count)) / target.xy;
    float3 sum = centre;
    float total = 1;
    [loop] for (int i = 1; i <= count; ++i)
    {
        [unroll] for (int side = -1; side <= 1; side += 2)
        {
            float2 delta = step_uv * (i * side);
            float2 at = source + delta;
            float sample_depth = view_depth(at);
            // Reject both foreground and background across a silhouette.
            float dz = abs(depth - sample_depth) / max(1, min(depth, sample_depth));
            float weight = (1 - smoothstep(0.025, 0.12, dz)) * (1 - 0.35 * i / count);
            sum += weight * radiance(uv + delta);
            total += weight;
        }
    }
    return lerp(centre, sum / total, smoothstep(0.5, 1.5, radius));
}

float4 main(float2 uv : TEXCOORD0) : SV_Target0
{
    float3 colour = integrate_shutter(uv);
    if (tone.w == 0)
        colour = tone_map(colour + bloom.SampleLevel(bloom_sampler, uv, 0).rgb * tone.y, tone.x);
    return float4(pow(max(colour, 0), 1 / 2.2), 1);
}
