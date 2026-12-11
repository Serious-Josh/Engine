#pragma once

#include "assets/ImportedMesh.h"

#include <bit>

// Development-only comparison shared by offline cooking and CPU verification.
namespace MeshCookValidation
{
    inline bool Same(float a, float b)
    {
        return std::bit_cast<std::uint32_t>(a) == std::bit_cast<std::uint32_t>(b);
    }

    inline bool Same(const Vector3& a, const Vector3& b)
    {
        return Same(a.x, b.x) && Same(a.y, b.y) && Same(a.z, b.z);
    }

    inline bool SameVertices(const std::vector<Vertex>& a, const std::vector<Vertex>& b)
    {
        if(a.size() != b.size())
        {
            return false;
        }

        for(size_t i = 0; i < a.size(); ++i)
        {
            const auto& x = a[i];
            const auto& y = b[i];

            for(size_t j = 0; j < 3; ++j)
            {
                if(!Same(x.position[j], y.position[j]) || !Same(x.normal[j], y.normal[j]))
                {
                    return false;
                }
            }

            for(size_t j = 0; j < 2; ++j)
            {
                if(!Same(x.uv[j], y.uv[j]))
                {
                    return false;
                }
            }

            for(size_t j = 0; j < 4; ++j)
            {
                if(!Same(x.tangent[j], y.tangent[j]))
                {
                    return false;
                }
            }
        }

        return true;
    }

    inline bool ExactlyEqual(const ImportedMesh& a, const ImportedMesh& b)
    {
        if(a.vertices.size() != b.vertices.size() || a.indices != b.indices || a.metadata != b.metadata ||
            a.vertexColors != b.vertexColors || a.levelMorph != b.levelMorph ||
            !Same(a.boundsMin, b.boundsMin) || !Same(a.boundsMax, b.boundsMax))
        {
            return false;
        }

        // Bitwise: the directions carry flag bits in every fourth float.
        const auto& adjacencyA = a.displacementAdjacency;
        const auto& adjacencyB = b.displacementAdjacency;

        if(adjacencyA.weldedVertex != adjacencyB.weldedVertex || adjacencyA.oppositeHalfEdge != adjacencyB.oppositeHalfEdge ||
            adjacencyA.directions.size() != adjacencyB.directions.size())
        {
            return false;
        }

        for(size_t i = 0; i < adjacencyA.directions.size(); ++i)
        {
            if(std::bit_cast<std::uint32_t>(adjacencyA.directions[i]) != std::bit_cast<std::uint32_t>(adjacencyB.directions[i]))
            {
                return false;
            }
        }

        if(!SameVertices(a.vertices, b.vertices) || a.coarserLevels.size() != b.coarserLevels.size())
        {
            return false;
        }

        for(size_t i = 0; i < a.coarserLevels.size(); ++i)
        {
            const auto& x = a.coarserLevels[i];
            const auto& y = b.coarserLevels[i];

            if(!SameVertices(x.vertices, y.vertices) || x.indices != y.indices || x.vertexColors != y.vertexColors ||
                x.levelMorph != y.levelMorph ||
                x.submeshes != y.submeshes || !Same(x.error, y.error) || !Same(x.boundsMin, y.boundsMin) ||
                !Same(x.boundsMax, y.boundsMax))
            {
                return false;
            }
        }

        return true;
    }
}
