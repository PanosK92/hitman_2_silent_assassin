// Direct3D 8's fixed-function vertex stage: transform, lighting, texture coordinate generation and transform.
// Matrices follow Direct3D's row-vector convention.
#include "lighting.hlsli"

cbuffer Draw_lighting : register(b1, space1)
{
    Lighting lighting;
};

cbuffer Vertex_uniforms : register(b0, space1)
{
    row_major float4x4 world_view;
    row_major float4x4 projection;
    row_major float4x4 texture_transform[4];
    float4 viewport;       // x, y, width, height
    uint4 mode;            // transformed, normalise normals, light in the fragment stage
    uint4 coordinates[4];  // vertex set, generation (0 none, 1 normal, 2 position, 3 reflection), transform count, projected
    row_major float4x4 previous_world_view;
    float4 previous_projection;
    float4 motion; // jitter delta in UV, inverse dimensions
};

struct Input
{
    float4 position : TEXCOORD0;
    float3 normal : TEXCOORD1;
    float4 diffuse : TEXCOORD2;  // D3DCOLOR: blue, green, red, alpha
    float4 specular : TEXCOORD3;
    float3 uv0 : TEXCOORD4;
    float3 uv1 : TEXCOORD5;
    float3 uv2 : TEXCOORD6;
    float3 uv3 : TEXCOORD7;
};

struct Output
{
    float4 diffuse : TEXCOORD0;
    float4 specular : TEXCOORD1;
    float4 uv0 : TEXCOORD2;
    float4 uv1 : TEXCOORD3;
    float4 uv2 : TEXCOORD4;
    float4 uv3 : TEXCOORD5;
    float depth : TEXCOORD6; // distance from the viewer, for fog
    float3 normal : TEXCOORD7;
    float3 view_position : TEXCOORD8;
    float3 history : TEXCOORD9;
    nointerpolation float4 motion : TEXCOORD10;
    float4 position : SV_Position;
};

Output transform_vertex(Input input)
{
    Output output;
    const float4 vertex_diffuse = input.diffuse.zyxw, vertex_specular = input.specular.zyxw;
    float3 view_position = 0, normal = 0;
    if (mode.x)
    {
        const float w = input.position.w != 0 ? 1 / input.position.w : 1;
        const float2 ndc = (input.position.xy - viewport.xy) / viewport.zw * float2(2, -2) + float2(-1, 1);
        output.position = float4(ndc, input.position.z, 1) * w;
        output.depth = w;
    }
    else
    {
        view_position = mul(float4(input.position.xyz, 1), world_view).xyz;
        normal = mul(input.normal, (float3x3)world_view);
        if (mode.y)
            normal = normalize(normal + 1e-20);
        output.position = mul(float4(view_position, 1), projection);
        output.depth = view_position.z;
    }
    // Direct3D 8 samples at whole pixel coordinates, today's APIs at pixel centres.
    output.position.xy += float2(1, -1) / viewport.zw * output.position.w;

    output.diffuse = vertex_diffuse;
    output.specular = vertex_specular;
    output.normal = normal;
    output.view_position = view_position;
    output.history = 0;
    output.motion = motion;
    if (mode.w)
    {
        // Keep homogeneous coordinates through rasterisation, including on deforming meshes.
        const float3 local = mode.w == 2 ? input.uv3 : input.position.xyz;
        float3 before = mul(float4(local, 1), previous_world_view).xyz;
        before.xy = before.xy * previous_projection.xy + previous_projection.zw * before.z;
        output.history = float3(before.xy * float2(0.5, -0.5) + 0.5 * before.z, before.z);
    }
    if (lighting.use.x && !mode.z)
    {
        light_surface(lighting, view_position, normal, output.diffuse, output.specular);
        output.diffuse = saturate(output.diffuse);
        output.specular = saturate(output.specular);
    }

    const float3 sets[4] = {input.uv0, input.uv1, input.uv2, input.uv3};
    float4 uv[4];
    for (uint stage = 0; stage < 4; ++stage)
    {
        float4 value = float4(sets[coordinates[stage].x & 3], 0);
        const uint generation = coordinates[stage].y;
        if (generation == 1)
            value = float4(normal, 1);
        else if (generation == 2)
            value = float4(view_position, 1);
        else if (generation == 3)
            value = float4(reflect(normalize(view_position), normal), 1);
        const uint count = coordinates[stage].z;
        if (count)
        {
            // Two-dimensional coordinates enter the transform as (u, v, 1, 0).
            if (generation == 0)
                value = float4(value.xy, 1, 0);
            value = mul(value, texture_transform[stage]);
        }
        if (coordinates[stage].w)
            value.w = count == 3 ? value.z : value.w;
        else
            value.w = 1;
        uv[stage] = value;
    }
    output.uv0 = uv[0];
    output.uv1 = uv[1];
    output.uv2 = uv[2];
    output.uv3 = uv[3];
    return output;
}

#ifdef PARTICLE_VERTEX
cbuffer Particle_uniforms : register(b2, space1)
{
    float4 corners[4]; // xyz = camera-facing offset, w = use the guest's double precision
    float4 tint;
};

Output main(float4 origin : TEXCOORD0, float2 uv : TEXCOORD1, uint corner : SV_VertexID)
{
    // Match the separate multiply and add in RenderD3D's billboard loop.
    // In the default precision mode rounding to float happens only at the end.
    Input input = (Input)0;
    const float3 offset = corners[corner].xyz;
    if (corners[0].w != 0)
    {
        precise double3 position = double3(offset) * double(origin.w) + double3(origin.xyz);
        input.position = float4(float3(position), 1);
    }
    else
    {
        precise float3 position = offset * origin.w + origin.xyz;
        input.position = float4(position, 1);
    }
    input.normal.z = 1;
    input.diffuse = tint;
    input.uv0.xy = float2(corner == 0 || corner == 3 ? uv.x : uv.y, corner >= 2 ? 1 : 0);
    return transform_vertex(input);
}
#else
Output main(Input input)
{
    return transform_vertex(input);
}
#endif
