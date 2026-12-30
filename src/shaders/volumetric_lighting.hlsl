// Single scattering in the same view-space centimetres as the G-buffer and
// shadow atlas. Integrate direct shafts and the current sky along open sections.
#include "shadow.hlsli"
#define WORLD_UNIFORM_SPACE space2
#include "world_settings.hlsli"

[[vk::combinedImageSampler]][[vk::binding(0, 0)]] Texture2D<float2> geometry : register(t0, space0);
[[vk::combinedImageSampler]][[vk::binding(0, 0)]] SamplerState geometry_sampler : register(s0, space0);
[[vk::combinedImageSampler]][[vk::binding(1, 0)]] Texture2D<float> atlas : register(t1, space0);
[[vk::combinedImageSampler]][[vk::binding(1, 0)]] SamplerState atlas_sampler : register(s1, space0);
[[vk::combinedImageSampler]][[vk::binding(2, 0)]] Texture2D<float4> sky : register(t2, space0);
[[vk::combinedImageSampler]][[vk::binding(2, 0)]] SamplerState sky_sampler : register(s2, space0);
[[vk::image_format("rgba16f")]][[vk::binding(0, 1)]] RWTexture2D<float4> scattered : register(u0, space1);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy * 2 >= uint2(size)))
        return;
    const uint2 pixel = min(id.xy * 2 + 1, uint2(size) - 1);
    const float z = geometry.Load(int3(pixel, 0)).x;

    const float2 ndc = (float2(pixel) + 0.5) / size * float2(2, -2) + float2(-1, 1);
    const float3 ray = float3((ndc - projection.zw) / projection.xy, 1);
    const float3 direction = normalize(ray);
    const float angle = clamp(dot(direction, -shadow_light.xyz), -1, 1);
    const bool background = z <= 0;
    // Only march sky rays in the forward lobe of the actual cascade sun.
    if (background && angle < 0.72)
    {
        scattered[id.xy] = float4(0, 0, 0, -1);
        return;
    }
    const float end = background ? air_range : min(air_range, z * length(ray));
    // Stratify in optical depth. Inverting the exponential puts samples close
    // to the camera even on long rays while giving each sample equal weight.
    const float falloff = extinction_length;
    const float mass = 1 - exp(-end / falloff);
    const float offset = frac(52.9829189 * frac(dot(float2(id.xy), float2(0.06711056, 0.00583715))));
    const int steps = 40;
    uint cascade = 0;
    float3 start = shadow_maps[0][3].xyz;
    float3 slope = mul(direction, (float3x3)shadow_maps[0]);
    float lit = 0, blocked = 0;
    [loop] for (int i = 0; i < steps; ++i)
    {
        float t = -falloff * log(1 - (i + offset) * mass / steps);
        float3 point_in_map = start + t * slope;
        // A straight ray cannot re-enter a cascade after it leaves the tile.
        [loop] while (any(abs(point_in_map.xy) >= 0.99) || point_in_map.z <= 0 || point_in_map.z >= 1)
        {
            if (++cascade == shadow_cascades)
                break;
            start = shadow_maps[cascade][3].xyz;
            slope = mul(direction, (float3x3)shadow_maps[cascade]);
            point_in_map = start + t * slope;
        }
        if (cascade == shadow_cascades)
            break;
        int2 texel = int2((point_in_map.xy * float2(0.5, -0.5) + 0.5) * shadow_size);
        texel.x += cascade * shadow_size;
        float visible = point_in_map.z <= atlas.Load(int3(texel, 0)) ? 1 : 0;
        lit += visible;
        blocked += (1 - visible) * exp2(-t / 1200);
    }

    // The renderer's sun.x is the radiance of a unit white Lambertian
    // facing the sun, so incident irradiance is pi * sun.x. Combined with
    // Henyey-Greenstein's 1/(4*pi), the remaining factor is one quarter.
    const float g = 0.76;
    const float d = 1 + g * g - 2 * g * angle;
    const float phase = (1 - g * g) * rsqrt(d * d * d);
    const float4 environment = sky.Load(int3(0, 0, 0));
    const float luminance = dot(environment.rgb, float3(0.2126, 0.7152, 0.0722));
    // The fallback sun in this engine is white, even in a night scene.
    // Let a dark sky limit it. Near the horizon use the sky's actual hue.
    const float elevation = saturate(dot(-shadow_light.xyz, up.xyz));
    const float exposure = environment.a > 0 ? saturate(luminance / max(sun.y, 1e-4)) : 0;
    const float3 tint = lerp(1, environment.rgb / max(luminance, 1e-4), pow(1 - elevation, 2));
    // Relative to diffuse sky irradiance, the measured halo supplies
    // the colour and contrast of the narrow forward lobe alone.
    float3 disc = sky.Load(int3(1, 0, 0)).rgb;
    float3 direct = max(exposure * tint, disc / max(sun.y, 1e-4));
    float3 incident = lerp(exposure * tint, direct, pow(saturate(angle), 16));
    const float3 solar = sun.x * incident * (0.25 * phase);
    if (background)
    {
        // The painted sky already contains the solar halo. Recover fine
        // gaps missed by the coarse march by integrating the silhouettes
        // along the projected light, fading before the sun leaves frame.
        float2 centre = (projection.xy * shadow_light.xy / min(-1e-4, shadow_light.z) + projection.zw) * float2(0.5, -0.5) + 0.5;
        float edge = smoothstep(0, 0.10, min(min(centre.x, centre.y), min(1 - centre.x, 1 - centre.y)));
        float cover = 0;
        if (edge > 0 && shadow_light.z < 0)
        {
            [loop] for (int i = 0; i < 24; ++i)
            {
                float2 uv = lerp((pixel + 0.5) / size, centre, (i + offset) / 24);
                cover += geometry.Load(int3(uv * size, 0)).x > 0 ? 1 : 0;
            }
        }
        float power = dot(incident, float3(0.2126, 0.7152, 0.0722)) * sun.x * phase * mass;
        float weight = smoothstep(0.72, 0.94, angle);
        float shade = 0.36 * (1 - exp(-power * (blocked * 0.078 + edge * cover * 0.17)));
        float beam = 0.17 * edge * exp(-cover * 0.45) * (1 - exp(-power * 0.9)) * (1 - smoothstep(0.978, 0.998, angle));
        scattered[id.xy] = float4(weight * float2(shade, beam), incident.b / max(incident.r, 1e-4), -1);
        return;
    }
    // Only the upper hemisphere supplies sky radiance. The first moment
    // of the phase function favours the sky on upward views.
    const float hemisphere = saturate(0.5 + 0.5 * g * dot(direction, up.xyz));
    const float3 source = solar + environment.rgb * hemisphere;
    // Store the source term. Composite with the full-resolution optical
    // depth once, after the bilateral reconstruction, in light_world.
    scattered[id.xy] = float4(source * (0.8 * lit / steps), min(z, air_range));
}



