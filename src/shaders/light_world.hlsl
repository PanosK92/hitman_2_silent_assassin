// The solid world's light: each pixel's texture, light, specular and geometry become its colour, with the characters'
// lights, ambient occlusion and fog. A physical material takes a path of its own (physical.hlsli). In the game's display values, like fixed_fragment.hlsl.
#include "lighting.hlsli"
#include "geometry.hlsli"
#include "shadow.hlsli"
#include "physical.hlsli"
#define WORLD_UNIFORM_SPACE space3
#include "world_settings.hlsli"

#define SOURCE(number, type, name) \
    [[vk::combinedImageSampler]][[vk::binding(number, 2)]] type name : register(t##number, space2); \
    [[vk::combinedImageSampler]][[vk::binding(number, 2)]] SamplerState name##_sampler : register(s##number, space2);
SOURCE(0, Texture2D<float4>, albedo)
SOURCE(1, Texture2D<float4>, light)
SOURCE(2, Texture2D<float4>, specular)
SOURCE(3, Texture2D<float2>, geometry)
SOURCE(4, Texture2D<float>, occlusion)
SOURCE(5, Texture2D<float>, shadow_map)
SOURCE(6, Texture2D<float>, screen_shadow)
SOURCE(7, Texture2D<float4>, indirect)
SOURCE(8, Texture2D<float4>, air)

// Matches Gpu_surface.
struct Surface
{
    float4 fog_colour;
    float4 fog; // as in fixed_fragment.hlsl
    uint4 use;  // lit here, physical material, lit model, surface type (see surface_index)
    Lighting lighting;
};
[[vk::binding(9, 2)]] StructuredBuffer<Surface> surfaces : register(t9, space2);

// Reconstruct the scattered light in linear space. Weight by view depth to
// keep sunlight behind a roof or a character from crossing its silhouette.
float3 shafts(int2 pixel, float depth)
{
    const int2 last = (int2(size) - 1) / 2;
    const float z = min(depth, air_range);
    float4 sum = 0;
    [unroll] for (int y = -1; y <= 1; ++y)
    {
        [unroll] for (int x = -1; x <= 1; ++x)
        {
            int2 p = clamp(pixel / 2 + int2(x, y), 0, last);
            float4 tap = air.Load(int3(p, 0));
            float2 delta = float2(p * 2 + 1 - pixel) * 0.5;
            float weight = (tap.a < 0) == (z < 0) ? exp2(-1.25 * dot(delta, delta) - abs(z - tap.a) / max(2, z * 0.025)) : 0;
            sum += float4(tap.rgb, 1) * weight;
        }
    }
    return sum.rgb / max(sum.w, 1e-4);
}

// The lamps the engine picked for a model, up to three. With Aether they are all its direct lamp light: the lamps Aether traces
// belong to the rooms' vertex lighting, and the engine often keeps them from a character that stands within their reach. The
// level's fill light is left out, as the probes hold what it stood for.
uint lamps_of(Surface surface, float3 painted, float3 position, float3 normal, out float3 to_light[8], out float3 colour[8])
{
    const Lighting lighting = surface.lighting;
    const uint count = surface.use.z ? min(lighting.use.y, 8) : 0;
    float strength[8];
    float3 whole = lighting.scene_ambient.rgb, taken = 0, given = 0;
    uint i;
    for (i = 0; i < 8; ++i)
    {
        to_light[i] = float3(0, 1, 0);
        colour[i] = 0;
        strength[i] = 0;
    }
    for (i = 0; i < count; ++i)
    {
        strength[i] = light_strength(lighting.lights[i], position, to_light[i]);
        whole += strength[i] * (lighting.lights[i].ambient.rgb + lighting.lights[i].diffuse.rgb * saturate(dot(normal, to_light[i])));
    }
    // Without HDR the vertex stage has already put the light into the colour. Take it back out.
    const float3 tint = surface.use.x ? painted : clamp(painted / max(whole, 0.02), 0, 2);
    for (i = 0; i < count; ++i)
    {
        if (lighting.lights[i].cone.z)
            continue;
        const float facing = saturate(dot(normal, to_light[i]));
        const float3 display = tint * lighting.lights[i].diffuse.rgb * strength[i];
        // A light with negative colours takes from the others.
        taken -= min(display, 0) * facing;
        colour[i] = max(display, 0);
        given += colour[i] * facing;
    }
    const float3 left = linear_of(saturate(1 - taken / max(given, 1e-3)));
    for (i = 0; i < count; ++i)
        colour[i] = linear_of(colour[i]) * left;
    return count;
}

// Beyond the last lamp both painted light and probe irradiance can fall
// to zero. Keep up to a quarter of the local ambient light there. Compare
// against what this material would scatter so dark paint stays dark.
float3 room_fill(float3 energy, float3 diffuse, float3 normal, float ao)
{
    const float3 weights = float3(0.2126, 0.7152, 0.0722);
    const float ambient = min(sun.y, 0.25) * from_side(normal, up.xyz) * ao;
    const float expected = dot(diffuse, weights) * ambient;
    const float missing = 1 - smoothstep(0, max(expected, 1e-5), dot(energy, weights));
    return diffuse * (0.25 * ambient * missing);
}

// A physical material under the game's light. The game gives light in display values; here each light is linear, and they add up
// as light does.
float3 light_material(Material material, Surface surface, float3 painted, float3 position, float3 normal, float3 own, float open, float shadow, float3 bounce)
{
    const float3 viewer = normalize(-position);
    Shares shares = shares_of(material, normal, viewer);
    // The stock crown represents a dense clump of needles. Very little
    // of its broad dielectric reflection escapes the canopy.
    if (surface.use.w == 3)
    {
        shares.reflected *= 0.15;
        shares.straight *= 0.15;
        shares.scattered *= 0.68;
    }
    // Scale the entire direct GGX lobe and its indirect counterpart. Reducing
    // F0 alone leaves the grazing term of Schlick's Fresnel at full strength.
    if (surface.use.z)
    {
        float cloth = smoothstep(0.73, 0.81, material.roughness) * (1 - material.metallic) *
                      (1 - smoothstep(0.004, 0.022, max(material.albedo.r, max(material.albedo.g, material.albedo.b))));
        float reflection = 1 - 0.97 * cloth;
        shares.again *= reflection;
        shares.reflected *= reflection;
    }
    const float3 to_sun = -shadow_light.xyz;
    if (path_traced)
    {
        // The same sun as secondary hits, with receiver visibility from the
        // cascades. The probes replace the baked fill and the model's fake
        // directional lights. Albedo and diffuse reflectance enter once.
        float3 energy = lit_by(material, shares, normal, viewer, to_sun, sun.xxx) * shadow;
        float3 to_lamp[8], lamp[8];
        const uint lamps = lamps_of(surface, painted, position, normal, to_lamp, lamp);
        for (uint k = 0; k < lamps; ++k)
            energy += lit_by(material, shares, normal, viewer, to_lamp[k], lamp[k]);
        // Metal shows what it mirrors, which the soft bounce at its place cannot tell. The game's own light on a model says
        // how bright its surroundings are; sky and ground come from the mirrored direction.
        if (surface.use.z && material.metallic > 0)
        {
            float3 around = painted;
            if (surface.use.x)
            {
                around *= surface.lighting.scene_ambient.rgb;
                for (uint i = 0; i < min(surface.lighting.use.y, 8); ++i)
                {
                    float3 to_light;
                    const float strength = light_strength(surface.lighting.lights[i], position, to_light);
                    around += painted * strength * (surface.lighting.lights[i].ambient.rgb + 0.5 * max(surface.lighting.lights[i].diffuse.rgb, 0));
                }
            }
            const float soft = 0.15 + material.roughness;
            const float sky = smoothstep(-soft, soft, dot(reflect(-viewer, normal), up.xyz));
            // The game stacks up to eight lights on a model and clips the sum. Roll it off instead.
            around = linear_of(around);
            around /= 1 + 2 * max(around.r, max(around.g, around.b));
            energy += shares.reflected * max(around * lerp(0.25, 1.15, sky) - bounce, 0) * material.metallic * open;
        }
        return energy + (shares.scattered + shares.reflected) * bounce * open;
    }
    if (!surface.use.x)
    {
        // The world's light is painted on, the sun's with it. How much of it is the sun's follows from the level's lights and
        // the way the surface faces; where it is painted dark, the sun does not reach.
        const float3 whole = linear_of(painted);
        const float turned = any(shadow_light.xyz) ? saturate(dot(own, to_sun)) : 0;
        const float reached = shadow_light.w ? 1 : smoothstep(0.1, 0.5, max(painted.r, max(painted.g, painted.b)));
        // Reserve a diffuse component of the painted light even on upward
        // facing surfaces. Only the direct component sees the distant sun.
        const float share = reached * min(shadow_light.w ? 0.56 : 1.0, sun.x * turned / max(sun.x * turned + sun.y, 1e-4));
        const float3 direct = whole * share / max(turned, 0.15);
        return lit_by(material, shares, normal, viewer, to_sun, direct) * shadow + lit_around(material, shares, normal, own, viewer, up.xyz, whole - direct * turned, open);
    }
    const Lighting lighting = surface.lighting;
    float3 to_light[8], colour[8];
    float3 ambient = painted * lighting.scene_ambient.rgb, given = 0;
    const uint count = min(lighting.use.y, 8);
    uint i;
    for (i = 0; i < count; ++i)
    {
        const Light light = lighting.lights[i];
        const float strength = light_strength(light, position, to_light[i]), facing = saturate(dot(normal, to_light[i]));
        colour[i] = painted * light.diffuse.rgb * strength;
        // A light with negative colours takes from the light around: the game's way to shade the side it falls on.
        ambient += painted * light.ambient.rgb * strength + min(colour[i], 0) * facing;
        colour[i] = max(colour[i], 0);
        given += colour[i] * facing;
    }
    // What it takes beyond that comes off the other lights.
    const float3 left = linear_of(saturate(1 - max(-ambient, 0) / max(given, 1e-3)));
    float3 sum = lit_around(material, shares, normal, own, viewer, up.xyz, linear_of(ambient), open);
    for (i = 0; i < count; ++i)
    {
        // The game stands in for the sun with lights near a person that come from about the same side.
        const float of_sun = any(shadow_light.xyz) ? smoothstep(0.8, 0.95, dot(to_light[i], to_sun)) : 0;
        sum += lit_by(material, shares, normal, viewer, to_light[i], linear_of(colour[i]) * left) * lerp(1, shadow, of_sun);
    }
    return sum;
}
float4 main(float2 uv : TEXCOORD0, float4 position : SV_Position) : SV_Target0
{
    const int3 pixel = int3(position.xy, 0);
    const float2 place = geometry.Load(pixel);
    if (place.x <= 0)
    {
        if (!volumetric)
            discard;
        // Premultiplied source-over retains the rendered sky. The negative
        // depth tag prevents foreground foliage from bleeding into the rays.
        float3 shaft = shafts(pixel.xy, -1);
        float loss = saturate(shaft.x);
        float3 beam = shaft.y * float3(1, sqrt(shaft.z), shaft.z);
        return float4(beam, 1 - pow(1 - loss, 1 / 2.2));
    }
    const float depth = place.x;
    const float3 normal = unpack_normal(place.y);
    const float2 ndc = position.xy / size * float2(2, -2) + float2(-1, 1);
    const float3 view_position = float3((ndc - projection.zw) / projection.xy * depth, depth);

    const float4 texel = albedo.Load(pixel), shine = specular.Load(pixel);
    if (view == 11)
        return float4(saturate(0.5 + shine.xy * size * 0.05), 1 - shine.w, 1);
    const Surface surface = surfaces[(uint)round(shine.a * 255)];
    float4 lit = float4(light.Load(pixel).rgb, 1), reflected = float4(shine.rgb, 1);
    if (surface.use.y)
        reflected = 0;
    if (surface.use.x)
        light_surface(surface.lighting, view_position, normal, lit, reflected);
    float3 colour = texel.rgb * lit.rgb;
    if (!wide)
        colour = saturate(colour);
    colour += reflected.rgb;
    if (!wide)
        colour = saturate(colour);

    // Occlusion is a share of light, the picture holds display values.
    const float visibility = occluded ? pow(saturate(occlusion.Load(pixel)), 1 / 2.2) : 1;
    colour *= visibility;

    // Project onto the surface itself. Fine normal-map detail is not a change
    // in receiver depth and should not bend a contact shadow across the floor.
    const float3 receiver = surface.use.y ? unpack_flat(float2(texel.a, shine.b)) : normal;
    // The double-sided cards face the eye. Bias the shadow lookup towards
    // the illuminated side even when looking through a leaf from behind.
    const float through = surface.use.w == 4 ? saturate(dot(receiver, shadow_light.xyz)) : 0;
    const float3 sun_side = through > 0 ? -receiver : receiver;
    const float direct = shadow_of(shadow_map, shadow_maps, shadow_light, shadow_texels, view_position, sun_side, surface.use.y ? 0.1 : 0.4);
    const float room = shadow_of(shadow_map, shadow_maps, shadow_light, shadow_texels, view_position, receiver, 0.4, true);
    float screen_visibility = 1;
    if (screen_shadows)
        screen_visibility = screen_shadow.Load(pixel);
    const float contact = lerp(1, screen_visibility, smoothstep(0, 0.15, dot(sun_side, -shadow_light.xyz)));
    const float shadow = min(direct, contact);
    // Contact shadows fill gaps in the direct maps only. The local cascades
    // already account for the blockers of indirect light.
    const float nearby = room;
    const float ambient = pow(lerp(0.60, 1, nearby), 2.2);
    colour *= shadow_visibility(shadow, nearby);

    const float3 bounce = path_traced ? indirect.Load(pixel).rgb : 0;
    const float ao = occluded ? saturate(occlusion.Load(pixel)) : 1;
    if (surface.use.w == 5)
    {
        // The diffuser's painted gradient is its own outgoing light. Neither
        // ambient occlusion nor the lamp's housing can shadow that emission.
        colour = texel.rgb * lit.rgb;
    }
    else if (surface.use.y)
    {
        Material material;
        material.albedo = linear_of(texel.rgb);
        material.roughness = clamp(shine.r, 0.05, 1);
        material.metallic = shine.g;
        float3 energy = light_material(material, surface, light.Load(pixel).rgb, view_position, normal, receiver, (path_traced ? 1 : ambient) * ao, shadow, bounce);
        if (surface.use.w == 0)
            energy += room_fill(energy, material.albedo * (1 - material.metallic), normal, ao);
        if (through > 0)
        {
            // Thin shoots scatter sunlight forward. Gate on green tissue so
            // dry twigs, cones and distant trunk pixels stay opaque.
            float green = smoothstep(0, 0.035, texel.g - texel.r);
            float toward = saturate(dot(normalize(view_position), -shadow_light.xyz));
            float reached = path_traced ? 1 : smoothstep(0.05, 0.5, lit.g);
            energy += material.albedo * float3(0.9, 1, 0.55) * (sun.x * reached * green * through *
                      min(shadow, screen_visibility) * (0.14 + 0.76 * pow(toward, 4)));
        }
        colour = pow(energy, 1 / 2.2);
        if (!wide)
            colour = saturate(colour);
        reflected = float4(shine.rgb, 1);
    }
    else if (path_traced && (surface.use.w == 0 || surface.use.w >= 3))
    {
        // The single-texture world has a separate prelit vertex channel.
        // Its texture is the albedo. Keep unsplittable stages intact.
        float3 direct_sun = sun.x * shadow * saturate(dot(normal, -shadow_light.xyz));
        float3 to_lamp[8], lamp[8], lamp_light = 0;
        const uint lamps = lamps_of(surface, light.Load(pixel).rgb, view_position, normal, to_lamp, lamp);
        for (uint k = 0; k < lamps; ++k)
            lamp_light += lamp[k] * saturate(dot(normal, to_lamp[k]));
        float3 irradiance = direct_sun + lamp_light + bounce * ao;
        if (surface.use.w == 0)
            irradiance += room_fill(irradiance, 1, normal, ao);
        colour = texel.rgb * pow(irradiance, 1 / 2.2);
    }
    else if (surface.use.w == 0)
    {
        const float3 energy = linear_of(colour);
        colour = pow(energy + room_fill(energy, linear_of(texel.rgb), normal, ao), 1 / 2.2);
    }
    if (surface.use.w == 1)
    {
        // Light passes through a thin blade from either side. Fold the existing
        // baked light towards skylight, keeping some fill between adjacent blades.
        const float3 viewer = normalize(-view_position);
        const float3 to_sun = -shadow_light.xyz;
        const float scattering = pow(saturate(dot(viewer, -to_sun)), 4);
        const float facing = abs(dot(normal, to_sun));
        const float sunlight = (0.42 + 0.58 * facing + 0.48 * scattering) * min(shadow, screen_visibility);
        const float3 ambient = max(0.09, lit.rgb) * lerp(0.58, 0.80, visibility);
        const float3 energy = path_traced ? bounce * ao + sunlight * sun.x : linear_of(ambient) + linear_of(lit.rgb) * sunlight * 0.76;
        colour = texel.rgb * pow(energy, 1 / 2.2);
    }
    float clear = 1;
    if (surface.fog.w == 1)
        clear = exp(-depth * surface.fog.z);
    else if (surface.fog.w == 2)
        clear = exp(-depth * depth * surface.fog.z * surface.fog.z);
    else if (surface.fog.w == 3)
        clear = (surface.fog.y - depth) / (surface.fog.y - surface.fog.x);
    clear = saturate(clear);
    if (volumetric)
    {
        // Beer-Lambert extinction and in-scattering share one optical depth.
        // Existing authored fog covers part or all of the same path. Only
        // add the missing opacity so distant silhouettes never fog twice.
        float transmission = exp(-min(length(view_position), air_range) / extinction_length);
        float additional = max(clear - transmission, 0) / max(clear, 1e-5);
        float3 radiance = lerp(linear_of(colour), shafts(pixel.xy, depth), additional);
        colour = pow(max(radiance, 0), 1 / 2.2);
    }
    colour = lerp(surface.fog_colour.rgb, colour, clear);

    if (view == 1)
        colour = texel.rgb;
    else if (view == 2)
        colour = lit.rgb;
    else if (view == 3)
        colour = reflected.rgb;
    else if (view == 4)
        colour = normal * float3(0.5, 0.5, -0.5) + 0.5;
    else if (view == 5)
        colour = saturate(depth / 1000);
    else if (view == 6)
        colour = visibility;
    else if (view == 7)
        colour = shadow_visibility(shadow, nearby);
    else if (view == 12)
        colour = direct;
    else if (view == 8)
        colour = room;
    else if (view == 9)
        colour = screen_visibility;
    else if (view == 10)
        colour = pow(max(bounce, 0), 1 / 2.2);
    else if (view >= 13)
    {
        // What a physical material makes of each kind of light.
        Material material;
        material.albedo = linear_of(texel.rgb);
        material.roughness = clamp(shine.r, 0.05, 1);
        material.metallic = shine.g;
        const float3 viewer = normalize(-view_position);
        const Shares shares = shares_of(material, normal, viewer);
        if (!surface.use.y)
            colour = float3(0, 0, 0.3);
        else if (view == 13)
            colour = float3(material.roughness, material.metallic, 0);
        else if (view == 14)
            colour = pow(lit_by(material, shares, normal, viewer, -shadow_light.xyz, sun.xxx) * shadow, 1 / 2.2);
        else if (view == 15)
            colour = pow(shares.scattered * bounce * ao, 1 / 2.2);
        else
            colour = pow(shares.reflected * bounce * ao, 1 / 2.2);
    }
    return float4(colour, 1);
}

