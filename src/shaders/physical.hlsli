// Materials of the player's: albedo, normal, roughness and metallic (textures.h). Everything here is in linear light.
struct Material
{
    float3 albedo;
    float roughness, metallic;
};

// The normal from the map, whose green points up in the picture. The directions of the picture on the surface come from how
// its coordinates run across the screen, as the game's vertices hold none.
float3 mapped_normal(float2 map, float3 normal, float3 position, float2 uv)
{
    const float2 side = map * 255 / 127.5 - 256 / 255.0;
    const float3 bent = float3(side, sqrt(saturate(1 - dot(side, side))));
    const float3 across = ddx(position), down = ddy(position);
    const float2 uv_across = ddx(uv), uv_down = ddy(uv);
    const float3 a = cross(down, normal), b = cross(normal, across);
    const float3 right = a * uv_across.x + b * uv_down.x, below = a * uv_across.y + b * uv_down.y;
    const float longest = max(dot(right, right), dot(below, below));
    if (longest <= 0)
        return normal;
    // Both products change sign together with the triangle's side of the screen.
    const float turn = dot(cross(across, down), normal) < 0 ? -1 : 1;
    const float scale = turn / sqrt(longest);
    return normalize(right * scale * bent.x - below * scale * bent.y + normal * bent.z);
}

float3 linear_of(float3 display)
{
    return pow(max(display, 0), 2.2);
}

// Two octahedral numbers of 8 bits: the surface's own normal, beside the mapped one in the geometry.
float2 pack_flat(float3 normal)
{
    normal /= abs(normal.x) + abs(normal.y) + abs(normal.z);
    const float2 side = float2(normal.x >= 0 ? 1 : -1, normal.y >= 0 ? 1 : -1);
    return (normal.z >= 0 ? normal.xy : (1 - abs(normal.yx)) * side) * 0.5 + 0.5;
}

float3 unpack_flat(float2 packed)
{
    const float2 folded = packed * 2 - 1;
    float3 normal = float3(folded, 1 - abs(folded.x) - abs(folded.y));
    const float under = saturate(-normal.z);
    normal.xy += float2(normal.x >= 0 ? -under : under, normal.y >= 0 ? -under : under);
    return normalize(normal);
}

// Detail too small for a pixel makes the surface rougher instead (Tokuyoshi and Kaplanyan, "Improved Geometric Specular
// Antialiasing").
float widened(float roughness, float3 normal)
{
    const float3 across = ddx(normal), down = ddy(normal);
    const float a = roughness * roughness, spread = min(0.5 * (dot(across, across) + dot(down, down)), 0.18);
    return sqrt(sqrt(saturate(a * a + spread)));
}

// What of the light from all around is reflected towards the viewer (Karis' fit), and what is left to be scattered. Light
// thrown back and forth in a rough surface is given back to the reflection (Turquin).
struct Shares
{
    float3 straight; // reflectance facing it
    float3 reflected, scattered;
    float3 again;
};

Shares shares_of(Material material, float3 normal, float3 viewer)
{
    const float4 r = material.roughness * float4(-1, -0.0275, -0.572, 0.022) + float4(1, 0.0425, 1.04, -0.04);
    const float edge = min(r.x * r.x, exp2(-9.28 * saturate(dot(normal, viewer)))) * r.x + r.y;
    const float2 fit = float2(-1.04, 1.04) * edge + r.zw;
    Shares shares;
    shares.straight = lerp(0.04, material.albedo, material.metallic);
    shares.again = 1 + shares.straight * (1 / max(fit.x + fit.y, 0.05) - 1);
    shares.reflected = saturate((shares.straight * fit.x + fit.y) * shares.again);
    shares.scattered = material.albedo * (1 - material.metallic) * (1 - shares.reflected);
    return shares;
}

// One light: Lambert, and GGX with Smith's visibility and Schlick's Fresnel. `light` is what a white surface facing it sends back.
float3 lit_by(Material material, Shares shares, float3 normal, float3 viewer, float3 to_light, float3 light)
{
    const float facing = saturate(dot(normal, to_light));
    const float seen = saturate(dot(normal, viewer)) + 1e-4;
    const float3 middle = normalize(to_light + viewer);
    const float near = saturate(dot(normal, middle)), a = material.roughness * material.roughness, a2 = a * a;
    const float spread = near * near * (a2 - 1) + 1;
    const float visibility = 0.5 / max(facing * sqrt(seen * seen * (1 - a2) + a2) + seen * sqrt(facing * facing * (1 - a2) + a2), 1e-5);
    const float3 fresnel = shares.straight + (1 - shares.straight) * pow(1 - saturate(dot(viewer, middle)), 5);
    return light * facing * (shares.scattered + fresnel * shares.again * (a2 / max(spread * spread, 1e-7) * visibility));
}

// Light from all around, brighter from above than from the ground. `light` is what arrives at a surface facing `flat_normal`.
float from_side(float3 direction, float3 up)
{
    return lerp(0.35, 1, 0.5 + 0.5 * dot(direction, up));
}

float3 lit_around(Material material, Shares shares, float3 normal, float3 flat_normal, float3 viewer, float3 up, float3 light, float open)
{
    const float whole = from_side(flat_normal, up);
    // Lagarde and de Rousiers: how much of the reflection a corner hides.
    const float shown = saturate(pow(saturate(dot(normal, viewer)) + open, exp2(-16 * material.roughness - 1)) - 1 + open);
    return light * (shares.scattered * (from_side(normal, up) / whole * open) + shares.reflected * (from_side(reflect(-viewer, normal), up) / whole * shown));
}
