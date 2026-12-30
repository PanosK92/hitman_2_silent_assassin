// Tone maps the scene in linear light. Its display values may pass 1 without a limit; the result's which may pass 1 when the monitor can show more than white. The interface is
// drawn over the result with the game's own blending.
[[vk::combinedImageSampler]][[vk::binding(0, 2)]] Texture2D<float4> scene : register(t0, space2);
[[vk::combinedImageSampler]][[vk::binding(0, 2)]] SamplerState scene_sampler : register(s0, space2);
[[vk::combinedImageSampler]][[vk::binding(1, 2)]] Texture2D<float4> bloom : register(t1, space2);
[[vk::combinedImageSampler]][[vk::binding(1, 2)]] SamplerState bloom_sampler : register(s1, space2);

cbuffer Settings : register(b0, space3)
{
    float4 settings; // the brightest the monitor shows, in units of white; bloom strength
};

#include "tone_curve.hlsli"

float4 main(float2 uv : TEXCOORD0) : SV_Target0
{
    // Temporal upscalers return linear light. The original scene uses display values.
    const float3 input_colour = max(scene.SampleLevel(scene_sampler, uv, 0).rgb, 0);
    if (settings.w > 0)
        return float4(settings.z > 0 ? pow(input_colour, 1 / 2.2) : input_colour, 1);
    const float3 colour = (settings.z > 0 ? input_colour : pow(input_colour, 2.2)) + bloom.SampleLevel(bloom_sampler, uv, 0).rgb * settings.y;
    return float4(pow(tone_map(colour, settings.x), 1 / 2.2), 1);
}
