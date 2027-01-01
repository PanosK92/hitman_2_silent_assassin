#include "rt_gi_common.hlsl"

float rt_trace_occluder(float3 origin, float3 direction, float near_t, float far_t)
{
    RayDesc ray = {origin, near_t, direction, far_t};
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> q;
    q.TraceRayInline(scene, 0, 255, ray);
    q.Proceed();
    return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? q.CommittedRayT() : -1;
}

// A local shadow ray can end on the diffuser or its thin frame.
// Only the closest hit counts, so objects in front still cast shadows.
float lamp_radius(float3 origin, float3 direction, float distance, Triangle lamp, float3 low, float3 high)
{
    RayDesc ray = {origin, 0.005f, direction, distance};
    RayQuery<RAY_FLAG_FORCE_OPAQUE> q;
    q.TraceRayInline(scene, 0, 255, ray);
    q.Proceed();
    if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
        return 0;
    float radius = distance - q.CommittedRayT();
    Triangle hit = triangles[q.CommittedPrimitiveIndex()];
    if (lamp.c.z == 0)
        return radius < 0.8f && hit.emission ? radius : -1;
    if (((hit.properties >> 8) & 65535u) != uint(lamp.c.z))
        return -1;
    // Matched lamps already include the diffuser radius in their falloff.
    // Allow 2 cm for wire rings just outside the fabric. The base beyond
    // the shade remains opaque even when it shares the same mesh.
    float3 offset = (origin - lamp.a) + q.CommittedRayT() * direction;
    return all(offset >= low - 0.02f) && all(offset <= high + 0.02f) ? 0 : -1;
}

// Retain Glacier's authored intensity and direction. For visibility, sample
// the projected disk of an ellipsoid fitted to the glowing glass or fabric.
float3 lamp_light(float3 position, float3 normal, float2 xi, bool bounce = false)
{
    float3 sum = 0;
    for (uint i = 0; i < lamp_count; ++i)
    {
        Triangle lamp = triangles[first_lamp + i];
        float3 delta = lamp.a - position;
        float distance = length(delta);
        float facing = dot(normal, delta);
        if (distance >= lamp.c.y || distance <= 0.02f || facing <= 0)
            continue;
        uint3 bounds = uint3(lamp.colour, lamp.properties, lamp.emission);
        float3 low = f16tof32(bounds & 65535u), high = f16tof32(bounds >> 16);
        float3 centre = delta + (low + high) * 0.5f;
        // A small bulb for lights with no recovered fixture.
        float3 extent = lamp.c.z > 0 ? clamp((high - low) * 0.5f, 0.01f, 0.8f) : 0.04f;
        float3 axis = centre / extent;
        float3 t, b;
        rt_gi_build_basis(dot(axis, axis) > 1e-6f ? normalize(axis) : delta / distance, t, b);
        float2 disk = rt_gi_concentric_disk(frac(xi + rt_gi_r2(i)) * 2 - 1);
        float3 target = centre + extent * (disk.x * t + disk.y * b);
        float3 bias = normal * 0.01f;
        float3 to_lamp = target - bias;
        float length_to_lamp = length(to_lamp);
        if (length_to_lamp < 0.01f || dot(normal, target) <= 0)
            continue;
        float radius = lamp_radius(position + bias, to_lamp / length_to_lamp, length_to_lamp, lamp, low, high);
        if (radius < 0)
            continue;
        // Measure the full-strength region from the emitting glass, keeping
        // the original outer cutoff. An exposed point has zero radius.
        float fade = saturate((lamp.c.y - distance) / max(lamp.c.y - lamp.c.x - radius, 1e-4f));
        float attenuation = pow(fade, 2.2f);
        if (bounce)
        {
            // Glacier caps the visible light at white inside the inner radius.
            // Restore near-field irradiance for transport. The integral of the
            // authored falloff gives the equivalent full-intensity range.
            float range = lamp.c.x + (lamp.c.y - lamp.c.x) / 3.2f;
            float gain = clamp(range / distance, 1.0f, 4.0f);
            attenuation *= gain * gain;
        }
        sum += lamp.b * (facing / distance) * attenuation;
    }
    return sum;
}
