#include "Renderer/Vertex.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace
{
    // A direction of length 0 (VertexPacking.hlsli); no other direction has this X.
    constexpr std::uint32_t NoDirection = 0x8000u;

    struct Octahedral
    {
        float x = 0.0f;
        float y = 0.0f;
        bool valid = false;
    };

    Octahedral EncodeDirection(const float* direction)
    {
        const float length = std::abs(direction[0]) + std::abs(direction[1]) + std::abs(direction[2]);

        if(!(length > 0.0f) || !std::isfinite(length))
        {
            return {};
        }

        const float x = direction[0] / length;
        const float y = direction[1] / length;

        if(direction[2] >= 0.0f)
        {
            return {x, y, true};
        }

        return {std::copysign(1.0f - std::abs(y), x), std::copysign(1.0f - std::abs(x), y), true};
    }

    std::uint32_t ToSigned(float value, float maximum)
    {
        return static_cast<std::uint32_t>(static_cast<std::int32_t>(std::lround(std::clamp(value, -1.0f, 1.0f) * maximum)));
    }

    std::uint32_t PackNormal(const float* normal)
    {
        const Octahedral direction = EncodeDirection(normal);

        if(!direction.valid)
        {
            return NoDirection;
        }

        return (ToSigned(direction.x, 32767.0f) & 0xFFFFu) | (ToSigned(direction.y, 32767.0f) << 16);
    }

    // The top bit is the sign of the bitangent.
    std::uint32_t PackTangent(const float* tangent)
    {
        const Octahedral direction = EncodeDirection(tangent);
        const std::uint32_t sign = tangent[3] < 0.0f ? 0x80000000u : 0u;

        if(!direction.valid)
        {
            return NoDirection | sign;
        }

        return (ToSigned(direction.x, 32767.0f) & 0xFFFFu) | ((ToSigned(direction.y, 16383.0f) & 0x7FFFu) << 16) | sign;
    }
}

std::vector<PackedVertex> PackVertices(std::span<const Vertex> vertices)
{
    std::vector<PackedVertex> packed(vertices.size());

    for(std::size_t i = 0; i < vertices.size(); ++i)
    {
        std::memcpy(packed[i].position, vertices[i].position, sizeof(packed[i].position));
        std::memcpy(packed[i].uv, vertices[i].uv, sizeof(packed[i].uv));
        packed[i].normal = PackNormal(vertices[i].normal);
        packed[i].tangent = PackTangent(vertices[i].tangent);
    }

    return packed;
}
