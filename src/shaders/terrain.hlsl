// SDL_GPU has no patch topology. Expand Phong triangles and grass into
// the game's indexed vertex layout before rasterising the shadow and colour passes.
[[vk::binding(0, 0)]] StructuredBuffer<uint> patches : register(t0, space0);
[[vk::binding(0, 1)]] RWStructuredBuffer<uint> vertices : register(u0, space1);
[[vk::binding(1, 1)]] RWStructuredBuffer<uint> indices : register(u1, space1);
[[vk::binding(0, 2)]] cbuffer Layout : register(b0, space2)
{
    uint base_vertex, base_index;
    float wind_time, previous_wind_time;
};

float3 read3(uint p)
{
    return asfloat(uint3(patches[p], patches[p+1], patches[p+2]));
}

float3 normal_of(uint p)
{
    float3 n = read3(p + 4);
    return n * rsqrt(max(dot(n, n), 0.00001));
}

float4 colour(uint value)
{
    return (value >> uint4(0, 8, 16, 24)) & 255;
}

uint pack_colour(float4 value)
{
    uint4 c = round(clamp(value, 0, 255));
    return c.x | (c.y << 8) | (c.z << 16) | (c.w << 24);
}

void emit_vertex(uint at, uint p, float3 weights, float3 position, float3 normal, float light)
{
    uint out_at = (at + base_vertex) * 21;
    [unroll] for (uint i = 0; i < 3; ++i)
    {
        vertices[out_at+i] = asuint(position[i]);
        vertices[out_at+i+4] = asuint(normal[i]);
    }
    vertices[out_at+3] = asuint(1.0);
    [unroll] for (uint j = 7; j < 9; ++j)
    {
        float4 value = weights.x * colour(patches[p+j]) + weights.y * colour(patches[p+j+21]) + weights.z * colour(patches[p+j+42]);
        value.rgb *= light;
        vertices[out_at+j] = pack_colour(value);
    }
    [unroll] for (uint k = 9; k < 21; ++k)
        vertices[out_at+k] = asuint(dot(weights, asfloat(uint3(patches[p+k], patches[p+k+21], patches[p+k+42]))));
}

void emit_triangle(uint at, uint a, uint b, uint c)
{
    indices[at + base_index] = a;
    indices[at + base_index + 1] = b;
    indices[at + base_index + 2] = c;
}

float3 curve(float3 d, float3 n, float3 m)
{
    // Keep architectural creases, and bound bulges on long skinny faces.
    float3 delta = dot(d, m) * m - dot(d, n) * n;
    return delta * smoothstep(0.15, 0.65, dot(n, m)) * min(1, 900 * rsqrt(max(dot(delta, delta), 1)));
}

float random(inout uint seed)
{
    seed = seed * 747796405u + 2891336453u;
    uint bits = ((seed >> ((seed >> 28) + 4)) ^ seed) * 277803737u;
    return ((bits >> 22) ^ bits) / 4294967296.0;
}

// A broad gust crosses several tufts. Fine movement varies by blade, and
// the same function yields last frame's position for motion reconstruction.
float3 breeze(float2 root, float phase, float time)
{
    float wave = dot(root, float2(0.011, 0.004)) - time * 1.8;
    float gust = 0.12 + 0.09 * sin(wave) + 0.04 * sin(wave * 2.21 + phase);
    return float3(gust, 0, 0.48 * gust + 0.05 * sin(phase + time * 2.85));
}

void leaf_vertex(uint v, float3 pos, float3 previous, float3 n, uint light, float3 pigment, float2 uv)
{
    uint start = (base_vertex + v) * 21;
    [unroll] for (uint j = 0; j < 3; ++j)
    {
        vertices[start+j] = asuint(pos[j]);
        vertices[start+4+j] = asuint(n[j]);
        vertices[start+18+j] = asuint(previous[j]); // UV3, previous local position
    }
    vertices[start+3] = asuint(1.0);
    vertices[start+7] = light;
    vertices[start+8] = pack_colour(float4(pigment.bgr, 1) * 255);
    vertices[start+9] = asuint(uv.x);
    vertices[start+10] = asuint(uv.y);
    [unroll] for (uint k = 11; k < 18; ++k)
        vertices[start+k] = 0;
}

void grow_blade(uint p, uint lane, uint v, uint i, float3 a, float3 b, float3 c)
{
    uint id = patches[p+67] + lane;
    uint seed = (id / 2) ^ asuint(a.x) ^ asuint(b.z) ^ asuint(c.x);
    float s = sqrt(random(seed)), t = random(seed);
    float3 w = float3(1 - s, s * (1 - t), s * t);
    float3 centre = w.x * a + w.y * b + w.z * c;
    float patch_height = 0.72 + random(seed) * 0.64;
    float dry = random(seed);
    seed += (id & 1) * 7919;
    float angle = random(seed) * 6.2831853;
    float3 outwards = float3(cos(angle), 0, sin(angle));
    float3 ground = normalize(w.x * normal_of(p) + w.y * normal_of(p+21) + w.z * normal_of(p+42));
    float3 root = centre + (outwards - dot(outwards, ground) * ground) * (random(seed) * 6) - ground;
    float2 uv = w.x * read3(p+9).xy + w.y * read3(p+30).xy + w.z * read3(p+51).xy;
    float fade = 1;
    float4 painted = (w.x * colour(patches[p+7]) + w.y * colour(patches[p+28]) + w.z * colour(patches[p+49])) / 255;
    if (patches[p+65])
    {
        // Scatter tufts across the painted verge. Keep the meadow dense and
        // vary both height and coverage as the ground fades into dirt.
        float clump = sin(dot(centre.xz, float2(0.037, 0.08))) * sin(dot(centre.xz, float2(0.063, -0.028)));
        float coverage = smoothstep(0, 112, painted.w * 255 + 24 * clump);
        fade = smoothstep(0, 0.28, coverage - 0.7 * dry);
    }
    float height = (17 + random(seed) * 14) * patch_height * fade;
    float width = (1.18 + random(seed) * 1.34) * fade;
    float3 side = float3(-outwards.z, 0, outwards.x) * width;
    float phase = random(seed) * 6.2831853;
    float3 lean = outwards * (0.16 + random(seed) * 0.62);
    float3 bend = lean + breeze(root.xz, phase, wind_time);
    float3 prior = lean + breeze(root.xz, phase, previous_wind_time);
    float3 pigment = lerp(float3(0.46, 0.56, 0.40), float3(0.57, 0.53, 0.43), dry * dry);
    pigment *= 0.85 + 0.28 * random(seed);
    float3 baked = painted.rgb;
    uint light = pack_colour(float4(baked, 1) * 255);
    v += lane * 5;
    i += lane * 9;
    [unroll] for (uint row = 0; row <= 2; ++row)
    {
        float h = row * 0.5;
        float3 stem = root + float3(0, height * h * (1 - h * h * dot(lean, lean) * 0.29), 0);
        float3 position = stem + height * h * h * bend;
        float3 previous = stem + height * h * h * prior;
        float3 n = normalize(ground - outwards * (0.66 * h));
        float3 tint = pigment * lerp(float3(0.55, 0.60, 0.53), float3(1.36, 1.22, 1.12), h);
        float3 offset = side * (1 - h * h);
        uint at = v + row * 2;
        leaf_vertex(at, position - offset, previous - offset, n, light, tint, uv);
        if (row < 2)
        {
            leaf_vertex(at+1, position + offset, previous + offset, n, light, tint * 0.91, uv);
            emit_triangle(i + row * 6, at, at+1, at+2);
            if (row < 1)
                emit_triangle(i + row * 6 + 3, at+2, at+1, at+3);
        }
    }
}

[numthreads(64, 1, 1)]
void main(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    uint p = group.x * 68;
    uint v = patches[p+63], i = patches[p+64], edges = patches[p+65], blades = patches[p+66];
    float3 a = read3(p), b = read3(p+21), c = read3(p+42);
    float3 na = normal_of(p), nb = normal_of(p+21), nc = normal_of(p+42);
    if (blades)
    {
        for (uint id = lane; id < blades; id += 64)
            grow_blade(p, id, v, i, a, b, c);
        return;
    }

    if (lane >= 45)
        return;
    uint row = (lane >= 1) + (lane >= 3) + (lane >= 6) + (lane >= 10) + (lane >= 15) + (lane >= 21) + (lane >= 28) + (lane >= 36);
    uint col = lane - row * (row+1) / 2;
    float3 w = float3(8-row, row-col, col) * 0.125;
    float3 pos = a * w.x + b * w.y + c * w.z;
    if (edges & 1) pos += w.x * w.y * curve(b-a, na, nb);
    if (edges & 2) pos += w.y * w.z * curve(c-b, nb, nc);
    if (edges & 4) pos += w.z * w.x * curve(a-c, nc, na);
    emit_vertex(v + lane, p, w, pos, w.x * na + w.y * nb + w.z * nc, 1);
    if (row < 8)
    {
        uint at = i + 3 * (row * row + col * 2);
        uint top = v + lane, bottom = top + row + 1;
        emit_triangle(at, top, bottom, bottom+1);
        if (col < row)
            emit_triangle(at+3, top, bottom+1, top+1);
    }
}
