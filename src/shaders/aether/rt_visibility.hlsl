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
float3 lamp_light(float3 position, float3 normal)
{
    float3 sum = 0;
    for (uint i = 0; i < lamp_count; ++i)
    {
        Triangle lamp = triangles[first_lamp + i];
        float3 delta = rotate(lamp.a, false) - (position - eye.xyz);
        float distance = length(delta);
        float facing = dot(normal, delta);
        if (distance >= lamp.c.y || distance <= 0.02f || facing <= 0)
            continue;
        if (rt_trace_occluder(position + normal * 0.01f, delta / distance, 0.005f, distance - 0.01f) >= 0)
            continue;
        float fade = saturate((lamp.c.y - distance) / max(lamp.c.y - lamp.c.x, 1e-4f));
        sum += lamp.b * (facing / distance) * pow(fade, 2.2f);
    }
    return sum;
}
