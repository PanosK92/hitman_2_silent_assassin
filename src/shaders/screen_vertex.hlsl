// One triangle over the whole target, for the passes that work on finished pictures.
struct Output
{
    float2 uv : TEXCOORD0;
    float4 position : SV_Position;
};

Output main(uint number : SV_VertexID)
{
    Output output;
    output.uv = float2((number << 1) & 2, number & 2);
    output.position = float4(output.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return output;
}
