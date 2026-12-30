/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// gpu bc7 texture compression for opaque color maps, mode 6 only
// mode 6 stores one rgba line per 4x4 block with 7 bit endpoints plus a p-bit and 4 bit indices,
// so dark near-neutral colors keep their hue where bc1's 565 endpoints split them into tinted blocks

// Mode 6's 16 interpolation weights are rounded to multiples of 1/64.
float bc7_weight(uint index)
{
    return round(float(index) * (64.0f / 15.0f)) / 64.0f;
}

uint3 quantize_endpoint(float3 value, uint p_bit)
{
    return uint3(clamp(round((value - float(p_bit)) * 0.5f), 0.0f, 127.0f));
}

float3 expand_endpoint(uint3 value7, uint p_bit)
{
    return float3((value7 << 1) | p_bit);
}

// Project onto the endpoint line and compare the two neighboring decoded colors.
float assign_indices(float3 pixels[16], float3 e0, float3 e1, out uint indices[16])
{
    float3 delta      = e1 - e0;
    float3 projection = delta * (15.0f / max(dot(delta, delta), 1.0f));
    float error       = 0.0f;
    [unroll]
    for (uint i = 0; i < 16; i++)
    {
        float ideal  = clamp(dot(pixels[i] - e0, projection), 0.0f, 15.0f);
        uint lo      = min(uint(ideal), 14u);
        uint hi      = lo + 1;
        float3 d_lo  = pixels[i] - floor(e0 + 0.5f + delta * bc7_weight(lo));
        float3 d_hi  = pixels[i] - floor(e0 + 0.5f + delta * bc7_weight(hi));
        float err_lo = dot(d_lo, d_lo);
        float err_hi = dot(d_hi, d_hi);
        indices[i]   = err_lo <= err_hi ? lo : hi;
        error       += min(err_lo, err_hi);
    }

    return error;
}

void write_bits(inout uint words[4], inout uint position, uint value, uint count)
{
    uint word  = position >> 5;
    uint shift = position & 31;
    words[word] |= value << shift;
    if (shift + count > 32)
    {
        words[word + 1] |= value >> (32 - shift);
    }
    position += count;
}

uint4 compress_block_bc7_mode6(float3 pixels[16])
{
    // principal axis of the block via power iteration on the covariance
    float3 mean = 0.0f;
    [unroll]
    for (uint i = 0; i < 16; i++)
    {
        mean += pixels[i];
    }
    mean /= 16.0f;

    float3 cov_diag = 0.0f;
    float3 cov_off  = 0.0f; // rg, rb, gb
    [unroll]
    for (uint i = 0; i < 16; i++)
    {
        float3 d  = pixels[i] - mean;
        cov_diag += d * d;
        cov_off  += float3(d.x * d.y, d.x * d.z, d.y * d.z);
    }

    // Seed from the channel with the most variance. A min/max diagonal can be
    // perpendicular to all the variation in a block, e.g. a red/green edge.
    float3 row_r = float3(cov_diag.x, cov_off.x, cov_off.y);
    float3 row_g = float3(cov_off.x, cov_diag.y, cov_off.z);
    float3 row_b = float3(cov_off.y, cov_off.z, cov_diag.z);
    float3 axis  = cov_diag.x >= cov_diag.y ? row_r : row_g;
    axis = cov_diag.z > max(cov_diag.x, cov_diag.y) ? row_b : axis;
    [unroll]
    for (uint iteration = 0; iteration < 4; iteration++)
    {
        float3 next = float3(dot(row_r, axis), dot(row_g, axis), dot(row_b, axis));
        axis = next * rsqrt(max(dot(next, next), 1e-12f));
    }

    float t_min = 1e30f;
    float t_max = -1e30f;
    [unroll]
    for (uint i = 0; i < 16; i++)
    {
        float t = dot(pixels[i] - mean, axis);
        t_min   = min(t_min, t);
        t_max   = max(t_max, t);
    }
    float3 e0 = clamp(mean + axis * t_min, 0.0f, 255.0f);
    float3 e1 = clamp(mean + axis * t_max, 0.0f, 255.0f);

    // alternate between picking indices and a least squares endpoint fit
    float best_error = 1e30f;
    uint3 best_q0    = 0;
    uint3 best_q1    = 0;
    uint  best_p0    = 0;
    uint  best_p1    = 0;
    uint  best_indices[16];
    [unroll]
    for (uint i = 0; i < 16; i++)
    {
        best_indices[i] = 0;
    }

    [loop]
    for (uint pass = 0; pass < 2; pass++)
    {
        // Both p-bits must be set to preserve exact opaque alpha.
        {
            uint  p0 = 1;
            uint  p1 = 1;
            uint3 q0 = quantize_endpoint(e0, p0);
            uint3 q1 = quantize_endpoint(e1, p1);
            uint  indices[16];
            float error = assign_indices(pixels, expand_endpoint(q0, p0), expand_endpoint(q1, p1), indices);
            if (error < best_error)
            {
                best_error   = error;
                best_q0      = q0;
                best_q1      = q1;
                best_p0      = p0;
                best_p1      = p1;
                best_indices = indices;
            }
        }

        if (pass == 1 || best_error <= 0.0f)
        {
            break;
        }

        float  a = 0.0f;
        float  b = 0.0f;
        float  c = 0.0f;
        float3 x = 0.0f;
        float3 y = 0.0f;
        [unroll]
        for (uint i = 0; i < 16; i++)
        {
            float w  = bc7_weight(best_indices[i]);
            float iw = 1.0f - w;
            a += iw * iw;
            b += iw * w;
            c += w * w;
            x += iw * pixels[i];
            y += w * pixels[i];
        }
        float det = a * c - b * b;
        if (abs(det) < 1e-6f)
        {
            break;
        }
        e0 = clamp((c * x - b * y) / det, 0.0f, 255.0f);
        e1 = clamp((a * y - b * x) / det, 0.0f, 255.0f);
    }

    // the anchor (pixel 0) index is stored with 3 bits, so its msb must be zero
    if (best_indices[0] >= 8)
    {
        uint3 q = best_q0;
        best_q0 = best_q1;
        best_q1 = q;
        uint p  = best_p0;
        best_p0 = best_p1;
        best_p1 = p;
        [unroll]
        for (uint i = 0; i < 16; i++)
        {
            best_indices[i] = 15 - best_indices[i];
        }
    }

    uint words[4] = { 0, 0, 0, 0 };
    uint position = 0;
    write_bits(words, position, 1u << 6, 7); // mode 6
    write_bits(words, position, best_q0.x, 7);
    write_bits(words, position, best_q1.x, 7);
    write_bits(words, position, best_q0.y, 7);
    write_bits(words, position, best_q1.y, 7);
    write_bits(words, position, best_q0.z, 7);
    write_bits(words, position, best_q1.z, 7);
    write_bits(words, position, 127, 7); // opaque alpha
    write_bits(words, position, 127, 7);
    write_bits(words, position, best_p0, 1);
    write_bits(words, position, best_p1, 1);
    write_bits(words, position, best_indices[0], 3);
    [unroll]
    for (uint i = 1; i < 16; i++)
    {
        write_bits(words, position, best_indices[i], 4);
    }

    return uint4(words[0], words[1], words[2], words[3]);
}


// Mode 5 gives transparent foliage separate colour and alpha selectors.
uint4 translucent(float3 rgb[16], float alpha[16])
{
    float3 low = 255, high = 0;
    float a = 255, b = 0;
    [unroll]
    for (uint i = 0; i < 16; ++i)
    {
        low = min(low, rgb[i]);
        high = max(high, rgb[i]);
        a = min(a, alpha[i]);
        b = max(b, alpha[i]);
    }
    float3 span = high - low;
    float3 axis = span * (3 / max(dot(span, span), 1));
    uint color[16], opacity[16];
    [unroll]
    for (uint i = 0; i < 16; ++i)
    {
        color[i] = uint(round(dot(rgb[i] - low, axis)));
        opacity[i] = uint(round(3 * (alpha[i] - a) / max(b - a, 1)));
    }
    bool reverse = color[0] >= 2, flip = opacity[0] >= 2;
    uint words[4] = {32, 0, 0, 0};
    uint pos = 8;
    [unroll]
    for (uint c = 0; c < 3; ++c)
    {
        write_bits(words, pos, uint(reverse ? high[c] : low[c]) >> 1, 7);
        write_bits(words, pos, uint(reverse ? low[c] : high[c]) >> 1, 7);
    }
    write_bits(words, pos, uint(flip ? b : a), 8);
    write_bits(words, pos, uint(flip ? a : b), 8);
    [unroll]
    for (uint i = 0; i < 16; ++i)
        write_bits(words, pos, reverse ? 3 - color[i] : color[i], i ? 2 : 1);
    [unroll]
    for (uint i = 0; i < 16; ++i)
        write_bits(words, pos, flip ? 3 - opacity[i] : opacity[i], i ? 2 : 1);
    return uint4(words[0], words[1], words[2], words[3]);
}

[[vk::binding(0, 0)]] StructuredBuffer<uint> pixels_in : register(t0, space0);
[[vk::binding(0, 1)]] RWStructuredBuffer<uint> blocks_out : register(u0, space1);
[[vk::binding(0, 2)]] cbuffer Layout : register(b0, space2)
{
    uint width, height, source, target;
    uint kind, properties;
};

void bc4(uint offset, uint pixels[16], uint channel)
{
    uint values[16], low = 255, high = 0;
    [unroll]
    for (uint i = 0; i < 16; ++i)
    {
        values[i] = (pixels[i] >> channel) & 255;
        low = min(low, values[i]);
        high = max(high, values[i]);
    }
    uint words[4] = {high | (low << 8), 0, 0, 0};
    uint pos = 16;
    [unroll]
    for (uint i = 0; i < 16; ++i)
    {
        uint q = uint(round(7.0 * (high - values[i]) / max(high - low, 1u)));
        write_bits(words, pos, q == 0 ? 0 : q == 7 ? 1 : q + 1, 3);
    }
    blocks_out[offset] = words[0];
    blocks_out[offset + 1] = words[1];
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x * 4 >= width || id.y * 4 >= height)
        return;
    uint block = id.y * ((width + 3) / 4) + id.x;
    uint pixels[16];
    [unroll]
    for (uint i = 0; i < 16; ++i)
    {
        uint2 xy = min(id.xy * 4 + uint2(i % 4, i / 4), uint2(width - 1, height - 1));
        uint p = xy.y * width + xy.x;
        uint value = pixels_in[source + (kind == 2 ? p / 4 : p)];
        pixels[i] = kind == 2 ? (value >> (8 * (p % 4))) & 255 : value;
    }
    uint at = target + block * 4;
    if (kind == 2)
        bc4(target + block * 2, pixels, 0);
    else if (kind == 1)
    {
        bc4(at, pixels, 16);
        bc4(at + 2, pixels, 8);
        bc4(properties + block * 4, pixels, 0);
        bc4(properties + block * 4 + 2, pixels, 24);
    }
    else
    {
        float3 rgb[16];
        float alpha[16];
        bool opaque = true;
        [unroll]
        for (uint i = 0; i < 16; ++i)
        {
            rgb[i] = float3((pixels[i] >> 16) & 255, (pixels[i] >> 8) & 255, pixels[i] & 255);
            alpha[i] = pixels[i] >> 24;
            opaque = opaque && alpha[i] == 255;
        }
        uint4 words;
        [branch]
        if (opaque)
            words = compress_block_bc7_mode6(rgb);
        else
            words = translucent(rgb, alpha);
        [unroll]
        for (uint i = 0; i < 4; ++i)
            blocks_out[at + i] = words[i];
    }
}
