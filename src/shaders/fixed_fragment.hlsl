// Direct3D 8's texture stage cascade, alpha test and fog. For the HDR scene it lights each pixel and cuts
// nothing at 1; for everything else it clamps where the original did. Both write the game's display values, so that every
// blend gives what it gave in the original.
// The solid world is not drawn into the picture but into surfaces: texture, light, specular and geometry apart, which
// light_world.hlsl puts together.
#include "lighting.hlsli"
#include "geometry.hlsli"
#include "shadow.hlsli"
#include "physical.hlsli"

#define STAGE(n) \
    [[vk::combinedImageSampler]][[vk::binding(n, 2)]] Texture2D<float4> texture##n : register(t##n, space2); \
    [[vk::combinedImageSampler]][[vk::binding(n, 2)]] SamplerState sampler##n : register(s##n, space2);
STAGE(0)
STAGE(1)
STAGE(2)
STAGE(3)
[[vk::combinedImageSampler]][[vk::binding(4, 2)]] Texture2D<float> shadow_map : register(t4, space2);
[[vk::combinedImageSampler]][[vk::binding(4, 2)]] SamplerState shadow_map_sampler : register(s4, space2);
[[vk::combinedImageSampler]][[vk::binding(5, 2)]] Texture2D<float4> material : register(t5, space2); // normal, roughness, metallic
[[vk::combinedImageSampler]][[vk::binding(5, 2)]] SamplerState material_sampler : register(s5, space2);
[[vk::combinedImageSampler]][[vk::binding(6, 2)]] Texture2D<float4> properties : register(t6, space2);
[[vk::combinedImageSampler]][[vk::binding(6, 2)]] SamplerState properties_sampler : register(s6, space2);
[[vk::combinedImageSampler]][[vk::binding(7, 2)]] Texture2D<float2> previous_geometry : register(t7, space2);
[[vk::combinedImageSampler]][[vk::binding(7, 2)]] SamplerState previous_sampler : register(s7, space2);

cbuffer Draw_lighting : register(b2, space3)
{
    Lighting lighting;
};

cbuffer Fragment_uniforms : register(b0, space3)
{
    float4 texture_factor;
    float4 fog_colour;
    float4 fog;          // start, end, density, mode (0 off, 1 exp, 2 exp2, 3 linear, 4 from specular alpha)
    uint4 test;          // alpha function (0 off), reference 0-255, stage count, add specular
    uint4 colour[4];     // operation, argument 1, argument 2, argument 0
    uint4 alpha[4];
    uint4 result[4];     // written register (1 current, 5 temporary), texture bound, scale and offset of a bump texture's brightness
    float4 bump[4];      // what a bump texture's two values add to the next stage's coordinates
    uint4 scene;         // 1 for the HDR scene, 2 for a draw that multiplies it, material flags (1 physical, 2 height, 4 separate properties, 16 inventory, 8/32/64/128 tile mode, 256 world anchor, 65536 lit model), Surface_kind, index of the surface
    float4 impacts[16]; // matches marks_per_section
};

// As in light_world.hlsl, once that has run.
cbuffer Shadow_uniforms : register(b1, space3)
{
    row_major float4x4 shadow_maps[shadow_cascades];
    float4 shadow_light;
    float4 shadow_texels;
};

struct Input
{
    float4 diffuse : TEXCOORD0;
    float4 specular : TEXCOORD1;
    float4 uv0 : TEXCOORD2;
    float4 uv1 : TEXCOORD3;
    float4 uv2 : TEXCOORD4;
    float4 uv3 : TEXCOORD5;
    float depth : TEXCOORD6;
    float3 normal : TEXCOORD7;
    float3 view_position : TEXCOORD8;
    float3 history : TEXCOORD9;
    nointerpolation float4 motion : TEXCOORD10;
    float4 screen : SV_Position;
};

struct Registers
{
    float4 diffuse, current, sampled, specular, temporary;
};

float4 argument(uint which, Registers r)
{
    float4 value = r.diffuse;
    switch (which & 0xf)
    {
    case 1: value = r.current; break;
    case 2: value = r.sampled; break;
    case 3: value = texture_factor; break;
    case 4: value = r.specular; break;
    case 5: value = r.temporary; break;
    }
    if (which & 0x20)
        value = value.aaaa;
    if (which & 0x10)
        value = 1 - saturate(value);
    return value;
}

float4 combine(uint operation, float4 a, float4 b, float4 c, Registers r)
{
    switch (operation)
    {
    case 2: return a;
    case 3: return b;
    case 4: return a * b;
    case 5: return a * b * 2;
    case 6: return a * b * 4;
    case 7: return a + b;
    case 8: return a + b - 0.5;
    case 9: return (a + b - 0.5) * 2;
    case 10: return a - b;
    case 11: return a + b - saturate(a) * saturate(b);
    case 12: return lerp(b, a, r.diffuse.a);
    case 13: return lerp(b, a, r.sampled.a);
    case 14: return lerp(b, a, texture_factor.a);
    case 15: return a + b * (1 - r.sampled.a);
    case 16: return lerp(b, a, r.current.a);
    case 18: return a + a.a * b;
    case 19: return a * b + a.a;
    case 20: return a + (1 - a.a) * b;
    case 21: return (1 - a) * b + a.a;
    case 24: return dot(a.rgb - 0.5, b.rgb - 0.5) * 4;
    case 25: return c + a * b;
    case 26: return lerp(b, a, c);
    }
    return r.current;
}

// Stage operations 22 and 23: the texture pushes the coordinates of the next stage, 23 also sets that stage's brightness.
float2 pushed(uint stage, float4 texel)
{
    const bool bumped = (colour[stage].x == 22 || colour[stage].x == 23) && result[stage].y;
    const float2 by = (texel.bg * 255 - 128) / 127;
    return bumped ? by.x * bump[stage].xy + by.y * bump[stage].zw : 0;
}

float brightness(uint stage, float4 texel)
{
    return colour[stage].x == 23 && result[stage].y ? saturate(texel.r * asfloat(result[stage].z) + asfloat(result[stage].w)) : 1;
}

// The colour cut to what the target can take.
float3 limit(float3 colour)
{
    return scene.x == 1 ? max(colour, 0) : saturate(colour);
}

struct Output
{
    float4 colour : SV_Target0; // or the texture
    float4 light : SV_Target1;
    float4 specular : SV_Target2; // or roughness and metallic; alpha: index of the surface
    float4 velocity : SV_Target4;
    float2 geometry : SV_Target3; // geometry.hlsli
};

static const uint surface_finished = 1, surface_split = 2, surface_lit = 3, surface_shadow = 4, surface_over = 5, surface_grass = 6;

// Match Tile_mode in gpu.h. Bit 16 belongs to the inventory preview.
static const uint tile_natural = 8, tile_blocks = 32, tile_courses = 64, tile_roof = 128;
static const uint tile_structured = tile_blocks | tile_courses | tile_roof;
static const uint tile_modes = tile_natural | tile_structured;

// A triangular lattice in continuous texture space. Adjacent triangles
// share both seeds on their common edge. Warp the lattice, not the sample
// coordinates, so the material keeps its original scale and tangent frame.
struct Tile
{
    float2 shift1, shift2;
    float3 weights;
};

float2 tile_offset(int2 cell)
{
    uint hash = asuint(cell.x) * 0x8da6b343u + asuint(cell.y) * 0xd8163841u;
    hash ^= hash >> 16;
    hash *= 0x7feb352du;
    hash ^= hash >> 15;
    hash *= 0x846ca68bu;
    hash ^= hash >> 16;
    float2 offset = float2(hash & 65535, hash >> 16) / 65536.0;
    if (scene.y & tile_courses)
        offset.y = 0;
    if (scene.y & tile_blocks)
        offset = float2(floor(offset.x * 4) / 4, 0);
    if (scene.y & tile_roof)
        offset = float2(floor(offset.x * 5) / 5, 0);
    return offset;
}

Tile variation(inout float2 uv, float3 position)
{
    Tile tile = (Tile)0;
    tile.weights.x = 1;
    [branch] if (scene.y & tile_modes)
    {
        float2 anchor = uv;
        if (scene.y & 256)
            anchor = float2(dot(bump[2], float4(position, 1)), dot(bump[3], float4(position, 1)));
        float2 p = anchor * 1.73 + 0.14 * sin(anchor.yx * 4.1 + anchor * 1.7);
        float2 grid = float2(p.x - p.y * 0.57735027, p.y * 1.15470054);
        float2 f = frac(grid);
        bool upper = f.x + f.y > 1;
        int2 base = int2(floor(grid)) + (upper ? 1 : 0);
        int step = upper ? -1 : 1;
        f = upper ? 1 - f : f;
        float3 w = float3(1 - f.x - f.y, f);
        // Concentrate blending at patch boundaries. The dominant tap is
        // always first so the common single-tap path has no extra fetches.
        float peak = max(w.x, max(w.y, w.z));
        w = max(0, w - peak * ((scene.y & tile_structured) ? 0.66 : 0.46));
        w *= w;
        w /= w.x + w.y + w.z;
        float2 a = tile_offset(base);
        float2 b = tile_offset(base + int2(step, 0));
        float2 c = tile_offset(base + int2(0, step));
        if (w.y > w.x) { float2 t = a; a = b; b = t; w.xy = w.yx; }
        if (w.z > w.x) { float2 t = a; a = c; c = t; w.xz = w.zx; }
        if (w.z > w.y) { float2 t = b; b = c; c = t; w.yz = w.zy; }
        uv += a;
        tile.shift1 = b - a;
        tile.shift2 = c - a;
        tile.weights = w;
    }
    return tile;
}

float height_at(float2 uv, float2 dx, float2 dy, Tile tile)
{
    float h = tile.weights.x * shadow_map.SampleGrad(shadow_map_sampler, uv, dx, dy);
    [branch] if (tile.weights.y > 0)
        h += tile.weights.y * shadow_map.SampleGrad(shadow_map_sampler, uv + tile.shift1, dx, dy);
    [branch] if (tile.weights.z > 0)
        h += tile.weights.z * shadow_map.SampleGrad(shadow_map_sampler, uv + tile.shift2, dx, dy);
    return h;
}

// The photographer's studio around the inventory's rotating item: a warm softbox over the viewer's shoulder, a cool strip to
// each side and a dim floor. Rough surfaces see its edges blurred.
float3 studio(float3 direction, float roughness)
{
    const float soft = 0.06 + 0.7 * roughness;
    const float above = smoothstep(-0.25 - soft, 0.6 + soft, direction.y);
    const float box = smoothstep(0.72 - soft, 0.72 + soft, dot(direction, normalize(float3(-0.3, 0.75, -0.6))));
    const float strip = smoothstep(0.78 - soft, 0.78 + soft, abs(direction.x)) * smoothstep(-0.3 - soft, -0.3 + soft, direction.y);
    return lerp(float3(0.03, 0.03, 0.032), float3(0.2, 0.21, 0.23), above) + box * float3(1.25, 1.2, 1.12) + strip * float3(0.42, 0.47, 0.55);
}

float4 material_at(float2 uv, float2 dx, float2 dy)
{
    float4 map = material.SampleGrad(material_sampler, uv, dx, dy);
    if (scene.y & 4)
        map.zw = properties.SampleGrad(properties_sampler, uv, dx, dy).xy;
    return map;
}

// Binding 4 carries R8 or BC4 height on solid parallax draws. Forward transparent draws use it for shadows.
// Intersect in texture space, keeping the original gradients for every fetch, including the final material.
float2 parallax_uv(float2 uv, float2 dx, float2 dy, float3 position, float3 normal, Tile tile, out float visibility)
{
    visibility = 1;
    const float3 ex = ddx(position), ey = ddy(position);
    const float3 a = cross(ey, normal), b = cross(normal, ex);
    const float3 u = a * dx.x + b * dy.x, v = a * dx.y + b * dy.y;
    const float extent = max(dot(u, u), dot(v, v));
    const float determinant = dot(ex, a);
    const float3 view = normalize(-position + 1e-20);
    const float facing = dot(view, normal);
    const float footprint = max(length(dx), length(dy));
    const float fade = smoothstep(0.06, 0.24, facing) * (1 - smoothstep(0.004, 0.019, footprint));
    if (fade <= 0 || extent < 1e-22 || abs(determinant) < 1e-16 || abs(dx.x * dy.y - dx.y * dy.x) < 1e-16)
        return uv;

    // These are signed UV gradients in view space. Scaling both by the same length preserves
    // rectangular and mirrored mappings. Limit travel at grazing angles and on distant geometry.
    const float depth = 0.034 * fade * sign(determinant) * rsqrt(extent);
    const float2 travel = -float2(dot(view, u), dot(view, v)) * (depth / max(facing, 0.22));
    const int steps = (int)lerp(12.0, 56.0, saturate(length(travel) / max(footprint * 48, 1e-6)));
    float lo = 0, hi = 0;
    [loop]
    for (int i = 1; i <= steps; ++i)
    {
        hi = float(i) / steps;
        float h = height_at(uv + travel * hi, dx, dy, tile);
        if (hi >= 1 - h)
            break;
        lo = hi;
    }
    [unroll]
    for (int j = 0; j < 5; ++j)
    {
        float t = (lo + hi) * 0.5;
        if (t >= 1 - height_at(uv + travel * t, dx, dy, tile))
            hi = t;
        else
            lo = t;
    }
    const float hit = (lo + hi) * 0.5;
    const float2 displaced = uv + travel * hit;

    // Short soft horizon test towards the level light. Skip back-facing or unlit surfaces.
    const float3 sun = -shadow_light.xyz;
    const float elevation = dot(normal, sun);
    if (shadow_light.w > 0 && elevation > 0.05)
    {
        const float2 ray = float2(dot(sun, u), dot(sun, v)) * (depth / max(elevation, 0.25));
        float blocker = 0;
        [unroll]
        for (int k = 1; k <= 8; ++k)
        {
            float rise = hit * k / 8;
            float h = height_at(displaced + ray * rise, dx, dy, tile);
            blocker = max(blocker, (h - (1 - hit + rise) - 0.035) / (0.12 + rise));
        }
        visibility -= 0.34 * fade * smoothstep(0.05, 0.2, elevation) * saturate(blocker);
    }
    return displaced;
}

Output main(Input input)
{
    // The game gives nearly everything smooth normals, lit or not. The rest gets the triangle's own. Both face the viewer, as
    // leaves and cloth are seen from either side.
    const float3 across = cross(ddx(input.view_position), ddy(input.view_position));
    const float3 flat_normal = dot(across, input.view_position) > 0 ? -across : across;
    // A blade inherits its ground lighting on both sides, independent of its bend.
    const float3 smooth_normal = scene.z != surface_grass && dot(input.normal, flat_normal) < 0 ? -input.normal : input.normal;
    const float3 normal = normalize((dot(input.normal, input.normal) > 0 ? smooth_normal : flat_normal) + 1e-20);
    const uint kind = scene.z;
    const bool surface = kind != 0 && kind != surface_shadow && kind != surface_over;
    const float4 uv[4] = {input.uv0, input.uv1, input.uv2, input.uv3};
    float4 texels[4];
    const float2 original = uv[0].xy / uv[0].w;
    const float2 dx = ddx(original), dy = ddy(original);
    float visibility = 1;
    float2 coord = original;
    Tile tile = variation(coord, input.view_position);
    [branch]
    if (scene.y & 2)
        coord = parallax_uv(coord, dx, dy, input.view_position, normal, tile, visibility);
    texels[0] = texture0.SampleGrad(sampler0, coord, dx, dy);
    // Transparent roadside layers retain the original transition mask.
    [branch] if (!surface && (scene.y & tile_modes))
        texels[0].a = texture0.SampleGrad(sampler0, original, dx, dy).a;
    texels[0].rgb *= tile.weights.x;
    [branch] if (tile.weights.y > 0)
        texels[0].rgb += tile.weights.y * texture0.SampleGrad(sampler0, coord + tile.shift1, dx, dy).rgb;
    [branch] if (tile.weights.z > 0)
        texels[0].rgb += tile.weights.z * texture0.SampleGrad(sampler0, coord + tile.shift2, dx, dy).rgb;
    // Choose the closest mark, then shade it once. Cloth-space variation
    // keeps the edge fixed to the weave as the actor moves.
    [branch] if (surface && ((scene.y >> 10) & 31u))
    {
        float distance_squared = 49;
        [loop] for (uint i = 0; i < min(16u, (scene.y >> 10) & 31u); ++i)
        {
            float3 offset = input.view_position - impacts[i].xyz;
            distance_squared = min(distance_squared, dot(offset, offset));
        }
        float radius = sqrt(distance_squared);
        float aa = clamp(fwidth(radius), 0.1, 1.35);
        float2 weave = original * float2(817, 563);
        float fibres = sin(weave.x + 0.55 * weave.y) * sin(weave.y - 0.37 * weave.x);
        float edge = radius * (1 + 0.22 * fibres * saturate(1 - aa));
        float stain = 1 - smoothstep(1.15, 5.3, edge);
        float centre = 1 - smoothstep(0.88 - aa, 0.88 + aa, radius);
        float3 soaked = texels[0].rgb * float3(0.38, 0.05, 0.04) + float3(0.29, 0.016, 0.012);
        texels[0].rgb = lerp(lerp(texels[0].rgb, soaked, 0.96 * stain), float3(0.045, 0.003, 0.002), centre);
    }
    // A skinned cut closes at the collapsed ring in UV set three.
    if (scene.y & 32768)
        texels[0].rgb = lerp(texels[0].rgb, float3(0.32, 0.022, 0.016), smoothstep(0, 0.28, input.uv3.x));
    texels[1] = texture1.Sample(sampler1, uv[1].xy / uv[1].w + pushed(0, texels[0]));
    texels[1].rgb *= brightness(0, texels[0]);
    texels[2] = texture2.Sample(sampler2, uv[2].xy / uv[2].w + pushed(1, texels[1]));
    texels[2].rgb *= brightness(1, texels[1]);
    texels[3] = texture3.Sample(sampler3, uv[3].xy / uv[3].w + pushed(2, texels[2]));
    texels[3].rgb *= brightness(2, texels[2]);

    Registers r;
    r.diffuse = input.diffuse;
    r.specular = input.specular;
    if (scene.x && lighting.use.x && kind != surface_lit)
        light_surface(lighting, input.view_position, normalize(input.normal + 1e-20), r.diffuse, r.specular);
    r.current = r.diffuse;
    r.temporary = 0;
    for (uint i = 0; i < test.z; ++i)
    {
        r.sampled = result[i].y ? texels[i] : 1;
        float4 value = combine(colour[i].x, argument(colour[i].y, r), argument(colour[i].z, r), argument(colour[i].w, r), r);
        value = float4(limit(value.rgb), saturate(value.a));
        // A dot product writes all four channels; otherwise alpha has its own operation.
        if (colour[i].x != 24)
            value.a = alpha[i].x == 1 ? r.current.a : saturate(combine(alpha[i].x, argument(alpha[i].y, r), argument(alpha[i].z, r), argument(alpha[i].w, r), r)).a;
        if (result[i].x == 5)
            r.temporary = value;
        else
            r.current = value;
    }
    float4 output = r.current;
    // The original cypress sprays double the vertex light. Roll off bright
    // needles before blending them over the physically lit crown.
    if (scene.y & 512)
    {
        float3 gain = 2 * max(r.diffuse.rgb, 0);
        output.rgb = texels[0].rgb * gain * rsqrt(1 + gain * gain);
    }

    if (test.x)
    {
        const uint value = (uint)round(output.a * 255), reference = test.y;
        const bool passes[9] = {true, false, value < reference, value == reference, value <= reference, value > reference, value != reference, value >= reference, true};
        if (!passes[min(test.x, 8)])
            discard;
    }
    if (test.w)
        output.rgb = limit(output.rgb + r.specular.rgb);

    if (kind == surface_over)
    {
        const float direct = shadow_of(shadow_map, shadow_maps, shadow_light, shadow_texels, input.view_position, normal);
        const float room = shadow_of(shadow_map, shadow_maps, shadow_light, shadow_texels, input.view_position, normal, 0.4, true);
        output.rgb *= shadow_visibility(direct, room);
    }

    // The rotating inventory prop is displayed in a separate camera after
    // world lighting. Use the same GGX, tangent normal and surface maps there.
    [branch] if ((scene.y & 16) && !surface)
    {
        float4 map = material_at(coord, dx, dy);
        float3 n = mapped_normal(map.xy, normal, input.view_position, coord);
        float3 v = normalize(-input.view_position);
        Material finish;
        finish.albedo = linear_of(texels[0].rgb);
        finish.roughness = widened(max(map.z, 0.18), n);
        finish.metallic = map.w;
        Shares shares = shares_of(finish, n, v);
        float3 light = shares.scattered * studio(n, 1) + shares.reflected * studio(reflect(-v, n), finish.roughness);
        light += lit_by(finish, shares, n, v, normalize(float3(-0.45, 0.68, -1)), float3(0.9, 0.86, 0.8));
        light += lit_by(finish, shares, n, v, normalize(float3(0.6, 0.5, 0.62)), float3(0.42, 0.5, 0.62));
        // Narkowicz' fit of the ACES curve: highlights on steel roll off instead of clipping.
        light = light * (2.51 * light + 0.03) / (light * (2.43 * light + 0.59) + 0.14);
        output.rgb = pow(saturate(light), 1.0 / 2.2);
    }

    float visible = 1;
    if (surface)
        visible = 1; // fog comes with the lighting
    else if (fog.w == 1)
        visible = exp(-input.depth * fog.z);
    else if (fog.w == 2)
        visible = exp(-input.depth * input.depth * fog.z * fog.z);
    else if (fog.w == 3)
        visible = (fog.y - input.depth) / (fog.y - fog.x);
    else if (fog.w == 4)
        visible = input.specular.a;
    output.rgb = lerp(fog_colour.rgb, output.rgb, saturate(visible));
    Output written;
    written.colour = output;
    written.velocity = 0;
    if (input.history.z > 0.001)
    {
        const float2 uv = input.history.xy / input.history.z;
        const float2 delta = uv - input.screen.xy * input.motion.zw + input.motion.xy;
        const float depth = previous_geometry.SampleLevel(previous_sampler, saturate(uv), 0).x;
        const bool visible = all(uv >= 0) && all(uv < 1) && abs(depth - input.history.z) < max(3, input.history.z * 0.02);
        written.velocity = float4(clamp(delta, -1, 1), min(input.history.z, 65504), visible ? 1 : 0);
    }
    written.light = output; // a shadow's, for its blend
    written.specular = float4(0, 0, 0, scene.w / 255.0);
    written.geometry = float2(input.view_position.z, pack_normal(normal));
    if (kind == surface_grass)
    {
        // Take the local soil palette at the blade root from the original or
        // replacement albedo. Filter over a small footprint to soften tiny flecks.
        const float3 soil = texture0.SampleLevel(sampler0, original, 2).rgb;
        written.colour = float4(soil * (2 * input.specular.rgb), 1);
        written.light = float4(input.diffuse.rgb * exp2(clamp((float)colour[0].x - 4, 0, 2)), 1);
    }
    else if (kind == surface_finished)
    {
        const float brightest = max(1, max(output.r, max(output.g, output.b)));
        written.colour.rgb = output.rgb / brightest;
        written.light = brightest;
    }
    else if (surface)
    {
        // One texture times the vertex colour, times one, two or four.
        written.colour.rgb = texels[0].rgb;
        written.light = float4(r.diffuse.rgb * exp2((float)colour[0].x - 4), 1);
        if (scene.y & 131072)
            written.light.rgb = texture_factor.rgb;
        if (test.w)
            written.specular.rgb = saturate(r.specular.rgb);
        if (scene.y & 1)
        {
            written.light.rgb *= visibility;
            float4 map = tile.weights.x * material_at(coord, dx, dy);
            [branch] if (tile.weights.y > 0)
                map += tile.weights.y * material_at(coord + tile.shift1, dx, dy);
            [branch] if (tile.weights.z > 0)
                map += tile.weights.z * material_at(coord + tile.shift2, dx, dy);
            const float3 shaped = mapped_normal(map.xy, normal, input.view_position, uv[0].xy / uv[0].w);
            written.geometry.y = pack_normal(shaped);
            const float2 own = pack_flat(normal);
            written.colour.a = own.x;
            written.specular.rgb = float3(widened(map.z, shaped), map.w, own.y);
        }
    }
    if (scene.y & 65536)
        written.geometry.y = mark_model(written.geometry.y);
    return written;
}
