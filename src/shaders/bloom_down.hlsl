// Halves the picture for bloom. The first step turns the scene's display values into linear light and keeps only what is
// brighter than white.
[[vk::combinedImageSampler]][[vk::binding(0, 2)]] Texture2D<float4> source : register(t0, space2);
[[vk::combinedImageSampler]][[vk::binding(0, 2)]] SamplerState source_sampler : register(s0, space2);

cbuffer Settings : register(b0, space3)
{
    float4 settings; // the source's pixel size, first step
};

float3 at(float2 uv, float x, float y)
{
    float3 colour = source.SampleLevel(source_sampler, uv + float2(x, y) * settings.xy, 0).rgb;
    if (settings.z)
        colour = min(pow(max(colour, 0), 2.2), 16);
    const float peak = max(colour.r, max(colour.g, colour.b));
    return settings.z ? colour * smoothstep(0.9, 1.8, peak) : colour;
}

float4 main(float2 uv : TEXCOORD0) : SV_Target0
{
    const float3 middle = at(uv, -1, -1) + at(uv, 1, -1) + at(uv, -1, 1) + at(uv, 1, 1);
    const float3 corners = at(uv, -2, -2) + at(uv, 2, -2) + at(uv, -2, 2) + at(uv, 2, 2);
    const float3 sides = at(uv, -2, 0) + at(uv, 2, 0) + at(uv, 0, -2) + at(uv, 0, 2);
    return float4(middle * 0.125 + corners * 0.03125 + sides * 0.0625 + at(uv, 0, 0) * 0.125, 1);
}
