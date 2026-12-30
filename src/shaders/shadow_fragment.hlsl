// Leaves depth alone; cuts holes where the game's alpha test does, as in leaves and fences.
[[vk::combinedImageSampler]][[vk::binding(0, 2)]] Texture2D<float4> albedo : register(t0, space2);
[[vk::combinedImageSampler]][[vk::binding(0, 2)]] SamplerState albedo_sampler : register(s0, space2);

cbuffer Fragment_uniforms : register(b0, space3)
{
    float4 cut;
};

void main(float2 uv : TEXCOORD0)
{
    if (cut.x >= 0 && albedo.Sample(albedo_sampler, uv).a < cut.x)
        discard;
}
