// Hitman's deferred geometry and camera in Aether's metres and reverse depth.
#include "../geometry.hlsli"
#include "common_hash.hlsl"
#define THREAD_GROUP_COUNT_X 8
#define THREAD_GROUP_COUNT_Y 8
#define GET_SAMPLER(x) sampler_bilinear_clamp
#define render_uv_to_screen_uv(x) (x)
#define is_split_rc_enabled() false
#define is_ssao_enabled() false
#define get_camera_position() eye.xyz
#define get_effective_exposure() 1.0f
static const float PI = 3.14159265f, PI2 = 2 * PI, INV_PI = 1 / PI, FLT_MAX_16U = 65504, FLT_MIN = 1.17549435e-38f;
static const float LUMINOUS_EFFICACY_MAX = 1.0f;
static const uint gbuffer_terrain = 2;
cbuffer Camera : register(b0)
{
    float4 eye, right_axis, up_axis, forward_axis, projection;
    float4 previous_eye, old_right, old_up, old_forward, previous_projection;
    float4 sun; // direction of travel, diffuse strength
    uint2 grid;
    uint adaptive;
    uint frame_number;
    uint pass_phase;
    uint has_motion;
    uint first_lamp, lamp_count;
}
static const bool history = frame_number != 0;
struct RtGiProbe
{
    float3 position;
    float depth;
    float3 normal;
    uint screen_packed;
};
struct Triangle
{
    float3 a;
    uint colour;
    float3 b;
    uint properties;
    float3 c;
    uint emission; // packed mean RGB of the painted diffuser, independent of camera visibility
};
RaytracingAccelerationStructure scene : register(t0);
StructuredBuffer<Triangle> triangles : register(t1);
Texture2D<float2> geometry : register(t2);
Texture2D<float2> old_geometry : register(t3);
Texture2D<float4> albedo : register(t4);
Texture2D<float4> lighting : register(t5);
Texture2D<float4> motion : register(t6);
Texture2D<float4> tex : register(t7);
Texture2D<float4> tex2 : register(t8);
Texture2D<float4> tex3 : register(t9);
Texture2D<float4> tex4 : register(t10);
RWTexture2D<float4> tex_uav : register(u0);
RWTexture2D<float4> tex_uav2 : register(u1);
RWStructuredBuffer<RtGiProbe> rt_gi_probes : register(u2);
RWStructuredBuffer<RtGiProbe> rt_gi_probes_prev : register(u3);
RWStructuredBuffer<uint> rt_gi_adaptive_grid : register(u4);
RWStructuredBuffer<uint> radiance_cache : register(u5);
SamplerState sampler_bilinear_clamp : register(s0);

float pow5(float x) { return x*x*x*x*x; }
float luminance(float3 c) { return dot(c, float3(0.2126f, 0.7152f, 0.0722f)); }
float2 uv_to_ndc(float2 uv) { return uv * float2(2,-2) + float2(-1,1); }
float linearize_depth(float depth) { return 0.01f / max(depth, 1e-9f); }
float read_depth(float2 g) { return g.x > 0 ? rcp(g.x) : 0; }
float4 validate_output(float4 v) { return all(isfinite(v)) ? clamp(v, -FLT_MAX_16U, FLT_MAX_16U) : 0; }
float3 rotate(float3 v, bool old)
{
    return old ? old_right.xyz * v.x + old_up.xyz * v.y + old_forward.xyz * v.z :
        right_axis.xyz * v.x + up_axis.xyz * v.y + forward_axis.xyz * v.z;
}
float3 gbuffer_unpack_normal(uint2 p) { return rotate(unpack_normal(p.x), p.y != 0); }
float3 get_position(float depth, float2 uv)
{
    return eye.xyz + rotate(float3((uv_to_ndc(uv) - projection.zw) / projection.xy, 1) * linearize_depth(depth), false);
}
float3 rt_gi_camera_previous(float2 uv, float depth)
{
    float3 p = get_position(depth, uv) - previous_eye.xyz;
    float z = dot(p, old_forward.xyz);
    if (z <= 0.0001f) return float3(-1,-1,0);
    float2 xy = float2(dot(p, old_right.xyz), dot(p, old_up.xyz));
    return float3((xy / z * previous_projection.xy + previous_projection.zw) * float2(0.5f,-0.5f) + 0.5f, 0.01f / z);
}
float4 motion_at(uint2 p)
{
    if (has_motion)
    {
        float4 m = motion[p];
        if (m.w > 0) return float4(m.xy * float2(-2,2), 0, m.z * 0.01f);
    }
    uint w, h;
    geometry.GetDimensions(w,h);
    float2 uv = (p + 0.5f) / float2(w,h);
    float3 before = rt_gi_camera_previous(uv, read_depth(geometry[p]));
    return float4((before.xy - uv) * float2(-2,2), 0, linearize_depth(before.z));
}
float2 noise_blue2(float2 px, bool animate)
{
    uint seed = uint(px.y) * 65536u + uint(px.x) + (animate ? frame_number : 0);
    return float2(hash_unit(pcg_hash(seed)), hash_unit(pcg_hash(seed ^ 0x719a3fu)));
}
// No sky cubemap in Glacier. Use the level's measured ambient light and vertical gradient.
float3 sky(float3 dir) { return right_axis.w * lerp(0.35f, 1.25f, saturate(0.5f + dir.y * 0.5f)); }

