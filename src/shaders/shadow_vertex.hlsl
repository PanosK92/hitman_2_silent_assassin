// The solid world as the light sees it.
cbuffer Vertex_uniforms : register(b0, space1)
{
    row_major float4x4 world_view;
    row_major float4x4 light_from_view;
};

struct Input
{
    float4 position : TEXCOORD0;
    float3 uv0 : TEXCOORD4;
};

struct Output
{
    float2 uv : TEXCOORD0;

    float4 position : SV_Position;
};

Output main(Input input)
{
    Output output;
    output.uv = input.uv0.xy;
    float4 view = mul(float4(input.position.xyz, 1), world_view);

    output.position = mul(view, light_from_view);
    return output;
}
