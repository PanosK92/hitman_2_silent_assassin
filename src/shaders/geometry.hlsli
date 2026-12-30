// What the world leaves behind for ambient occlusion, in one R32G32_FLOAT target: distance along the view, 0 for nothing,
// and the view space normal as two octahedral numbers of 12 bits, kept as a whole number a float holds exactly.
float pack_normal(float3 normal)
{
    normal /= abs(normal.x) + abs(normal.y) + abs(normal.z);
    const float2 side = float2(normal.x >= 0 ? 1 : -1, normal.y >= 0 ? 1 : -1);
    const float2 folded = normal.z >= 0 ? normal.xy : (1 - abs(normal.yx)) * side;
    const float2 steps = round(saturate(folded * 0.5 + 0.5) * 4095);
    return steps.x + steps.y * 4096;
}

float3 unpack_normal(float value)
{
    const float high = floor(value / 4096);
    const float2 folded = float2(value - high * 4096, high) / 4095 * 2 - 1;
    float3 normal = float3(folded, 1 - abs(folded.x) - abs(folded.y));
    const float under = saturate(-normal.z);
    normal.xy += float2(normal.x >= 0 ? -under : under, normal.y >= 0 ? -under : under);
    return normalize(normal);
}
