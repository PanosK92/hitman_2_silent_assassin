#include "common_radiance_cache.hlsl"
#include "rt_visibility.hlsl"
struct RaySurface
{
    bool hit, front_face;
    float hit_distance, triangle_area, metallic, roughness;
    float3 position, normal, geometric_normal, albedo, emission;
};

RaySurface ray_surface_trace(RayDesc ray, float2 cone)
{
    RaySurface h = (RaySurface)0;
    RayQuery<RAY_FLAG_FORCE_OPAQUE> q;
    q.TraceRayInline(scene, 0, 255, ray);
    q.Proceed();
    if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return h;
    Triangle tri = triangles[q.CommittedPrimitiveIndex()];
    float3 area = cross(tri.b.xyz - tri.a, tri.c.xyz - tri.a);
    h.hit = true;
    h.hit_distance = q.CommittedRayT();
    h.triangle_area = length(area) * 0.5f;
    h.position = ray.Origin + ray.Direction * h.hit_distance;
    h.geometric_normal = rotate(normalize(area), false);
    h.front_face = dot(h.geometric_normal, ray.Direction) < 0;
    h.normal = h.front_face ? h.geometric_normal : -h.geometric_normal;
    h.roughness = max(0.05f, (tri.properties & 255) / 255.0f);
    h.metallic = (tri.properties >> 24) / 255.0f;
    // The submitted material's mean colour also works outside the camera.
    h.albedo = pow(((tri.colour >> uint3(16,8,0)) & 255) / 255.0f, 2.2f);
    if (tri.emission)
        h.emission = pow(((tri.emission >> uint3(16,8,0)) & 255) / 255.0f, 2.2f) * h.albedo;
    float3 offset = h.position - eye.xyz;
    float z = dot(forward_axis.xyz,offset);
    float2 uv = (float2(dot(right_axis.xyz,offset),dot(up_axis.xyz,offset)) * projection.xy / max(z,1e-5f) + projection.zw) * float2(0.5f,-0.5f) + 0.5f;
    if (z > 0 && all(uv >= 0) && all(uv < 1))
    {
        uint w, height;
        geometry.GetDimensions(w,height);
        uint2 p = uint2(uv * float2(w,height));
        if (abs(geometry[p].x * 0.01f - z) < max(0.025f,z * 0.005f))
        {
            h.albedo = pow(saturate(albedo[p].rgb), 2.2f);
            // Vertex light can exceed white without being an emitter.
            if (tri.emission)
                h.emission = pow(lighting[p].rgb, 2.2f) * h.albedo;
            else if (lighting[p].a > 1)
                h.emission = max(lighting[p].rgb - 1.0f, 0) * h.albedo;
        }
    }
    return h;
}

float3 ray_direct_light_diffuse(float3 pos, float3 normal, float2 px, uint count, out float3 sunlight)
{
    sunlight = radiance_cache_sun_diffuse(normal);
    if (any(sunlight > 0) && rt_trace_occluder(pos + normal * 0.015f, -sun.xyz, 0.005f, 150) >= 0)
        sunlight = 0;
    return count > 1 ? sunlight + lamp_light(pos, normal, true) : sunlight;
}
float3 ray_direct_light_diffuse(float3 pos, float3 normal, float2 px, uint count)
{
    float3 sunlight;
    return ray_direct_light_diffuse(pos,normal,px,count,sunlight);
}
float ray_trace_sky_visibility(float3 pos, float3 normal, float3 dir)
{
    return rt_trace_occluder(pos + normal * 0.015f, dir, 0.005f, 40) < 0 ? 1 : 0;
}
float3 shade_secondary(RaySurface h, out float direct_luma)
{
    float confidence;
    float3 bounced = radiance_cache_lookup_bounced_smooth(h.position, h.normal, confidence);
    float3 diffuse = h.albedo * (1.0f - h.metallic);
    float3 direct = diffuse * ray_direct_light_diffuse(h.position, h.normal, 0, 1 + lamp_count);
    direct_luma = luminance(direct);
    // A cold cache cell in a closed room has no view of the sky.
    if (confidence < 1.0f)
    {
        float visible = ray_trace_sky_visibility(h.position, h.normal, h.normal);
        bounced = lerp(sky(h.normal) * visible, bounced, confidence);
    }
    return h.emission + direct + diffuse * bounced;
}
