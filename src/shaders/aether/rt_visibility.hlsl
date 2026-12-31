float rt_trace_occluder(float3 origin, float3 direction, float near_t, float far_t)
{
    RayDesc ray = {origin, near_t, direction, far_t};
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> q;
    q.TraceRayInline(scene, 0, 255, ray);
    q.Proceed();
    return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? q.CommittedRayT() : -1;
}

// Point lights recovered from RenderD3D. Follow their inner and outer radii
// in metres, trace to the light itself and apply the receiving cosine once.
float3 lamp_light(float3 position, float3 normal, bool bounce = false)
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
        float3 bias = normal * 0.01f;
        float3 to_lamp = delta - bias;
        float length_to_lamp = length(to_lamp);
        if (rt_trace_occluder(position + bias, to_lamp / length_to_lamp, 0.005f, length_to_lamp) >= 0)
            continue;
        float fade = saturate((lamp.c.y - distance) / max(lamp.c.y - lamp.c.x, 1e-4f));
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
