// Spreads a smaller bloom picture; the blend adds it to the next larger one.
[[vk::combinedImageSampler]][[vk::binding(0, 2)]] Texture2D<float4> source : register(t0, space2);
[[vk::combinedImageSampler]][[vk::binding(0, 2)]] SamplerState source_sampler : register(s0, space2);

cbuffer Settings : register(b0, space3)
{
    float4 settings; // the source's pixel size
};

float3 at(float2 uv, float x, float y)
{
    return source.SampleLevel(source_sampler, uv + float2(x, y) * settings.xy, 0).rgb;
}

float4 main(float2 uv : TEXCOORD0) : SV_Target0
{
    const float3 corners = at(uv, -1, -1) + at(uv, 1, -1) + at(uv, -1, 1) + at(uv, 1, 1);
    const float3 sides = at(uv, -1, 0) + at(uv, 1, 0) + at(uv, 0, -1) + at(uv, 0, 1);
    return float4(corners * 0.0625 + sides * 0.125 + at(uv, 0, 0) * 0.25, 1);
}
