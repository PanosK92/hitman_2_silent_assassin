// The finished picture to the window: HDR10 on an HDR monitor, display values otherwise. Both are dithered.
#include "tone_curve.hlsli"
[[vk::combinedImageSampler]][[vk::binding(0, 2)]] Texture2D<float4> source : register(t0, space2);
[[vk::combinedImageSampler]][[vk::binding(0, 2)]] SamplerState source_sampler : register(s0, space2);

cbuffer Settings : register(b0, space3)
{
    float4 settings; // display white in nits (0 for SDR), inverse gamma, HDR to SDR screenshot
};

// Rec. 709 light in nits to HDR10: Rec. 2020 primaries and the SMPTE ST 2084 curve.
float3 to_hdr10(float3 nits)
{
    const float3x3 to_2020 =
    {
        0.627404, 0.329283, 0.043313,
        0.069097, 0.919540, 0.011362,
        0.016391, 0.088013, 0.895595
    };
    const float3 power = pow(saturate(mul(to_2020, nits) / 10000), 0.1593017578125);
    return pow((0.8359375 + 18.8515625 * power) / (1 + 18.6875 * power), 78.84375);
}

float4 main(float2 uv : TEXCOORD0, float4 position : SV_Position) : SV_Target0
{
    const float3 colour = pow(max(source.SampleLevel(source_sampler, uv, 0).rgb, 0), settings.y);
    const float noise = frac(52.9829189 * frac(dot(position.xy, float2(0.06711056, 0.00583715)))) - 0.5;
    if (settings.z > 0)
    {
        // The composed picture is still in Rec. 709 primaries, before the HDR10 conversion.
        // Compress super-white highlights in linear light, then encode the PNG as sRGB.
        const float3 light = tone_map(pow(colour, 2.2), 1);
        const float3 srgb = lerp(12.92 * light, 1.055 * pow(light, 1.0 / 2.4) - 0.055, step(0.0031308, light));
        return float4(srgb + noise / 255, 1);
    }
    if (settings.x > 0)
        return float4(to_hdr10(pow(colour, 2.2) * settings.x) + noise / 1023, 1);
    return float4(saturate(colour) + noise / 255, 1);
}
