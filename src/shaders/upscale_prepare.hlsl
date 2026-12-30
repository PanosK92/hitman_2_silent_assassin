// The G-buffer stores view-space depth in centimetres. Providers consume
// standard projected depth, linear radiance and unjittered motion in pixels.
Texture2D<float4> colour : register(t0, space0);
Texture2D<float2> geometry : register(t1, space0);
Texture2D<float4> motion : register(t2, space0);
RWTexture2D<float4> radiance : register(u0, space1);
RWTexture2D<float> depth : register(u1, space1);
RWTexture2D<float2> velocity : register(u2, space1);
cbuffer Settings : register(b0, space2)
{
    row_major float4x4 previous_from_view;
    float4 projection;
    float4 previous_projection;
    float2 size;
    float2 jitter_delta;
};

[numthreads(8, 8, 1)]
void main(uint2 pixel : SV_DispatchThreadID)
{
    if (any(pixel >= size))
        return;
    radiance[pixel] = float4(pow(clamp(colour[pixel].rgb, 0, 150), 2.2), 1);
    const float distance = geometry[pixel].x;
    const float z = distance > 0 ? distance : 1000000;
    depth[pixel] = saturate((1 - 10 / z) / (1 - 0.00001));
    const float4 history = motion[pixel];
    if (history.z > 0)
    {
        velocity[pixel] = history.xy * size;
        return;
    }
    // Newly seen geometry and sky have no matching object from the last frame.
    const float2 ndc = (pixel + 0.5) / size * float2(2, -2) + float2(-1, 1);
    const float3 position = float3((ndc - projection.zw) / projection.xy * z, z);
    const float3 previous = mul(float4(position, 1), previous_from_view).xyz;
    const float2 before = previous.xy * previous_projection.xy / max(previous.z, 1e-4) + previous_projection.zw;
    velocity[pixel] = previous.z > 0 ? clamp((before - ndc) * float2(0.5, -0.5) * size + jitter_delta, -size, size) : 0;
}
