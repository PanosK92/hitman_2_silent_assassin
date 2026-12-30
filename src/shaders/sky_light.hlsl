// One workgroup integrates the visible sky in linear light. Ignore solid
// geometry, black clear pixels and bright outliers such as the solar disc.
cbuffer Sky : register(b0, space2)
{
    uint2 size;
    uint history;
    uint visible;
    float2 centre;
    float2 scale;
};
[[vk::combinedImageSampler]][[vk::binding(0, 0)]] Texture2D<float4> colour : register(t0, space0);
[[vk::combinedImageSampler]][[vk::binding(0, 0)]] SamplerState colour_sampler : register(s0, space0);
[[vk::combinedImageSampler]][[vk::binding(1, 0)]] Texture2D<float2> geometry : register(t1, space0);
[[vk::combinedImageSampler]][[vk::binding(1, 0)]] SamplerState geometry_sampler : register(s1, space0);
[[vk::combinedImageSampler]][[vk::binding(2, 0)]] Texture2D<float4> previous : register(t2, space0);
[[vk::combinedImageSampler]][[vk::binding(2, 0)]] SamplerState previous_sampler : register(s2, space0);
[[vk::image_format("rgba16f")]][[vk::binding(0, 1)]] RWTexture2D<float4> sky : register(u0, space1);

groupshared float4 samples[64], halo[64];

[numthreads(8, 8, 1)]
void main(uint2 id : SV_GroupThreadID, uint index : SV_GroupIndex)
{
    float4 total = 0, sunlight = 0;
    [unroll] for (uint y = 0; y < 3; ++y)
    {
        [unroll] for (uint x = 0; x < 4; ++x)
        {
            int3 p = int3(((id + uint2(x, y) * 8) * 2 + 1) * size / 64, 0);
            float3 c = colour.Load(p).rgb;
            float peak = max(c.r, max(c.g, c.b));
            if (geometry.Load(p).x <= 0 && peak > 0 && peak < 1.5)
            {
                float4 light = float4(pow(max(c, 0), 2.2), 1);
                total += light;
                float2 ndc = (float2(p.xy) + 0.5) / size * float2(2, -2) + float2(-1, 1);
                float2 delta = (ndc - centre) * scale;
                sunlight += light * exp2(-dot(delta, delta) * 80);
            }
        }
    }
    samples[index] = total;
    halo[index] = sunlight;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint stride = 32; stride > 0; stride >>= 1)
    {
        if (index < stride)
        {
            samples[index] += samples[index + stride];
            halo[index] += halo[index + stride];
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (!index)
    {
        // Keep the estimate when looking down or passing through a doorway.
        float4 old = history ? previous.Load(int3(0, 0, 0)) : 0;
        float count = samples[0].a;
        float3 average = samples[0].rgb / max(count, 1);
        float weight = old.a > 0 ? 0.035 * saturate(count / 160) : 1;
        // Keep the last measured solar radiance while foliage occludes
        // the disc. Its direction always comes from the cascades.
        float4 prior = history ? previous.Load(int3(1, 0, 0)) : 0;
        float4 disc = halo[0] / max(halo[0].a, 1e-5);
        sky[uint2(1, 0)] = visible && halo[0].a > 1 ? lerp(prior, disc, prior.a > 0 ? 0.08 : 1) : prior;
        sky[uint2(0, 0)] = count >= 12 ? float4(lerp(old.rgb, average, weight), 1) : old;
    }
}
