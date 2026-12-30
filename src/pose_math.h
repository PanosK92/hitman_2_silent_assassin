#pragma once
#include "imports.h"
#include <bit>
#include <DirectXMath.h>

namespace pose_math
{
using namespace DirectX;

inline XMVECTOR vector_at(Cpu& c, uint32_t p)
{
    return XMVectorSet(std::bit_cast<float>(c.rd32(p)), std::bit_cast<float>(c.rd32(p + 4)),
                       std::bit_cast<float>(c.rd32(p + 8)), 0);
}

inline void store_vector(Cpu& c, uint32_t p, XMVECTOR v)
{
    c.wr32(p, std::bit_cast<uint32_t>(XMVectorGetX(v)));
    c.wr32(p + 4, std::bit_cast<uint32_t>(XMVectorGetY(v)));
    c.wr32(p + 8, std::bit_cast<uint32_t>(XMVectorGetZ(v)));
}

inline XMVECTOR rotation(XMVECTOR from, XMVECTOR to)
{
    from = XMVector3Normalize(from);
    to = XMVector3Normalize(to);
    const float w = 1 + XMVectorGetX(XMVector3Dot(from, to));
    if (w < 0.0001f)
        return XMVector3Normalize(XMVector3Orthogonal(from));
    return XMQuaternionNormalize(XMVectorSetW(XMVector3Cross(from, to), w));
}
}
