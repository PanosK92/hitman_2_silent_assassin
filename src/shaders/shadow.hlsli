// A directional light has an angular radius. Convert the distance from the
// receiver to nearby blockers into a penumbra in centimetres, then texels.
// Both layers share the cascade transforms. Local tiles are half the size.
static const int shadow_size = 3072, shadow_cascades = 4; // match gpu.cpp

struct Shadow_tile
{
    int2 origin;
    int side;
    float2 at;
    float2 slope;
    float depth, range;
    float near; // blockers closer than this are the surface itself
};

// Fixed disk in shadow space. Moving the camera does not rotate the kernel.
static const float2 disk[16] = {
    float2(0.177, 0), float2(-0.226, 0.207), float2(0.035, -0.394), float2(0.285, 0.371),
    float2(-0.522, -0.092), float2(0.495, -0.315), float2(-0.165, 0.615), float2(-0.316, -0.608),
    float2(0.685, 0.250), float2(-0.712, 0.294), float2(0.343, -0.734), float2(0.254, 0.809),
    float2(-0.765, -0.443), float2(0.897, -0.197), float2(-0.548, 0.780), float2(-0.126, -0.976)
};

float blocker_distance(Texture2D<float> map, Shadow_tile tile, int2 p)
{
    p = clamp(p, 0, tile.side - 1);
    float stored = map.Load(int3(tile.origin + p, 0));
    // Compare against the receiver's plane at each tap, not its centre depth.
    return (tile.depth - stored) * tile.range + dot(tile.slope, p - tile.at) - tile.near;
}

float covered(float gap, bool local)
{
    return gap <= 0 ? 0 : local ? 1 - smoothstep(275, 560, gap) : 1;
}

float coverage_at(Texture2D<float> map, Shadow_tile tile, float2 p, bool local)
{
    int2 ij = int2(floor(p));
    float2 f = frac(p);
    float a = covered(blocker_distance(map, tile, ij), local);
    float b = covered(blocker_distance(map, tile, ij + int2(1, 0)), local);
    float c = covered(blocker_distance(map, tile, ij + int2(0, 1)), local);
    float d = covered(blocker_distance(map, tile, ij + 1), local);
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

float penumbra(Texture2D<float> map, Shadow_tile tile, float texel, bool local)
{
    float search = clamp((local ? 12 : 30) / texel, 1, 14);
    float total = 0, count = 0;
    [unroll]
    for (int i = 0; i < 9; ++i)
    {
        float2 offset = i == 0 ? 0 : disk[max(0, 2 * i - 1)] * search;
        float gap = blocker_distance(map, tile, int2(round(tile.at + offset)));
        float weight = covered(gap, local);
        count += weight;
        total += weight * max(gap, 0);
    }
    float core = coverage_at(map, tile, tile.at, local);
    if (count == 0)
        return core;
    float radius = min(14, total / count * (local ? 0.06 : 0.035) / texel);
    if (radius <= 0.5)
        return core;
    float filtered = 0;
    [loop]
    for (int i = 0; i < 16; ++i)
        filtered += coverage_at(map, tile, tile.at + disk[i] * radius, local);
    return lerp(core, filtered / 16, smoothstep(0.5, 1.5, radius));
}

float shadow_in(Texture2D<float> map, float4x4 into, int cascade, float texel, float3 position, float3 normal, float near, bool local, out float edge)
{
    Shadow_tile tile;
    tile.near = near;
    tile.side = local ? shadow_size / 2 : shadow_size;
    tile.origin = local ? int2(shadow_size * shadow_cascades + (cascade % 2) * tile.side, (cascade / 2) * tile.side)
                        : int2(cascade * shadow_size, 0);
    texel *= local ? 2 : 1;
    float3 from = position + normal * max(texel * 0.85, 0.45);
    float3 seen = mul(float4(from, 1), into).xyz;
    edge = max(abs(seen.x), abs(seen.y));
    if (seen.z <= 0 || seen.z >= 1)
        edge = 1;
    if (edge >= 0.99)
        return 1;
    tile.at = (seen.xy * float2(0.5, -0.5) + 0.5) * tile.side - 0.5;
    tile.depth = seen.z;
    float3x3 basis = transpose((float3x3)into);
    tile.range = rcp(length(basis[2]));
    float facing = max(0.25, -dot(normal, basis[2]) * tile.range);
    tile.slope = float2(dot(normal, normalize(basis[0])), -dot(normal, normalize(basis[1]))) * texel / facing;
    return 1 - penumbra(map, tile, texel, local);
}

// Split the baked light between the distant sun and light from nearby
// surfaces. A roof can occlude the sun without occluding that second part.
// Combining them additively avoids applying the same contact shadow twice.
float shadow_visibility(float direct, float local)
{
    const float sun = 0.48;
    return sun * direct + (1 - sun) * lerp(0.60, 1, local);
}

// The local map is independent of the sun's visibility. A hidden roof can cover the
// whole room in the first layer, without removing the furniture in the second one.
float shadow_of(Texture2D<float> map, float4x4 maps[shadow_cascades], float4 light, float4 texels, float3 position, float3 normal, float grazing = 0.4, bool local = false)
{
    float facing = dot(normal, -light.xyz);
    if (light.w == 0 || (local && facing <= 0))
        return 1;
    // A surface that turns away from the sun meets its own shadow at grazing angles. Let it pass what is as near as its own
    // body, but never a roof: that fade would draw a line of sunlight around everyone indoors.
    const float sure = smoothstep(0, grazing, facing), near = local ? 0 : 40 * (1 - sure);
    for (int cascade = 0; cascade < shadow_cascades; ++cascade)
    {
        float edge, next_edge;
        float lit = shadow_in(map, maps[cascade], cascade, texels[cascade], position, normal, near, local, edge);
        if (edge >= 0.99)
            continue;
        if (edge > 0.85 && cascade + 1 < shadow_cascades)
        {
            float next = shadow_in(map, maps[cascade + 1], cascade + 1, texels[cascade + 1], position, normal, near, local, next_edge);
            if (next_edge < 0.99)
                lit = lerp(lit, next, smoothstep(0.85, 0.98, edge));
        }
        return local ? lerp(1, lit, sure) : lit;
    }
    return 1;
}
