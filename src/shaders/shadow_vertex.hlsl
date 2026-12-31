// The solid world as the light sees it.
cbuffer Vertex_uniforms : register(b0, space1)
{
    row_major float4x4 light_from_view;
};

struct Input
{
    [[vk::location(0)]] float4 position : TEXCOORD0;
    [[vk::location(4)]] float3 uv0 : TEXCOORD4;
    // The rows of its matrix into the view, one set for each instance.
    [[vk::location(8)]] float4 row0 : TEXCOORD8;
    [[vk::location(9)]] float4 row1 : TEXCOORD9;
    [[vk::location(10)]] float4 row2 : TEXCOORD10;
    [[vk::location(11)]] float4 row3 : TEXCOORD11;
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
    float4 view = mul(float4(input.position.xyz, 1), float4x4(input.row0, input.row1, input.row2, input.row3));

    output.position = mul(view, light_from_view);
    return output;
}
