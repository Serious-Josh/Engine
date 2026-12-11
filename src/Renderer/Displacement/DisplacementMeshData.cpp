#include "Renderer/Displacement/DisplacementMeshData.h"

#include "Math/Matrix4.h"
#include "Renderer/MeshDisplacementAdjacency.h"
#include "Renderer/Vertex.h"
#include "assets/MeshMetadata.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>

namespace
{
    constexpr std::uint32_t EdgeOpenBit = 1u;  // DisplacementEdgeOpenBit
    constexpr std::uint32_t EdgeSeamBit = 8u;  // DisplacementEdgeSeamBit
    constexpr std::uint32_t EdgeSharpBit = 64u;  // DisplacementEdgeSharpBit
    // Mesh.cpp's silhouette edge rule: two faces meeting at more than 30 degrees.
    constexpr float SharpEdgeCosine = 0.866f;

    std::uint32_t Bits(float value)
    {
        return std::bit_cast<std::uint32_t>(value);
    }

    float UVExtent(const float* uv0, const float* uv1, const float* uv2)
    {
        // As DisplacementUVExtent: float lengths, the largest of the three edges.
        const auto length = [](const float* a, const float* b)
        {
            const float u = b[0] - a[0];
            const float v = b[1] - a[1];
            return std::sqrt(u * u + v * v);
        };

        return (std::max)((std::max)(length(uv0, uv1), length(uv1, uv2)), length(uv2, uv0));
    }
}

bool DisplacementMeshData::QuantisedInstanceScale(const Matrix4& model, float scale[3])
{
    bool unit = true;

    for(int column = 0; column < 3; ++column)
    {
        const double length = std::sqrt(double(model.m[0][column]) * model.m[0][column] +
            double(model.m[1][column]) * model.m[1][column] + double(model.m[2][column]) * model.m[2][column]);

        if(!(length > 1.0e-12) || !std::isfinite(length))
        {
            scale[0] = scale[1] = scale[2] = 1.0f;
            return false;
        }

        const double steps = std::round(std::log2(length) * 256.0);
        scale[column] = static_cast<float>(std::exp2(steps / 256.0));
        unit = unit && steps == 0.0;
    }

    return !unit;
}

std::vector<std::uint32_t> DisplacementMeshData::BuildTriangleRecords(std::span<const Vertex> vertices,
    std::span<const std::uint32_t> indices, const MeshDisplacementAdjacency& adjacency, std::span<const MeshSubmesh> submeshes,
    const float* scale)
{
    const std::size_t triangleCount = indices.size() / 3;

    if(!adjacency.Matches(vertices.size(), indices.size()) || triangleCount == 0)
    {
        return {};
    }

    // Each vertex's sector direction and slot (BuildMeshDisplacementSectors; a scaled instance's in its scaled space).
    const MeshDisplacementSectors sectors = BuildMeshDisplacementSectors(vertices, adjacency, scale);

    if(sectors.slots.size() != vertices.size())
    {
        return {};
    }

    const float unit[3] = {1.0f, 1.0f, 1.0f};
    const float* const axes = scale ? scale : unit;

    // The submesh of every triangle (a triangle outside every submesh is its own island).
    std::vector<std::uint32_t> submeshOf(triangleCount, UINT32_MAX);

    for(std::size_t submesh = 0; submesh < submeshes.size(); ++submesh)
    {
        const std::size_t first = submeshes[submesh].firstIndex / 3;
        const std::size_t end = (std::min)(first + submeshes[submesh].indexCount / 3, triangleCount);

        for(std::size_t triangle = first; triangle < end; ++triangle)
        {
            submeshOf[triangle] = static_cast<std::uint32_t>(submesh);
        }
    }

    std::vector<float> extents(triangleCount);

    for(std::size_t triangle = 0; triangle < triangleCount; ++triangle)
    {
        extents[triangle] = UVExtent(vertices[indices[triangle * 3]].uv, vertices[indices[triangle * 3 + 1]].uv,
            vertices[indices[triangle * 3 + 2]].uv);
    }

    // Face normals (object space, or the instance's scaled space; the back-face rule's neighbour margin compares them).
    std::vector<std::array<float, 3>> normals(triangleCount);

    for(std::size_t triangle = 0; triangle < triangleCount; ++triangle)
    {
        const float* a = vertices[indices[triangle * 3]].position;
        const float* b = vertices[indices[triangle * 3 + 1]].position;
        const float* c = vertices[indices[triangle * 3 + 2]].position;
        const float e0[3] = {(b[0] - a[0]) * axes[0], (b[1] - a[1]) * axes[1], (b[2] - a[2]) * axes[2]};
        const float e1[3] = {(c[0] - a[0]) * axes[0], (c[1] - a[1]) * axes[1], (c[2] - a[2]) * axes[2]};
        float n[3] = {e0[1] * e1[2] - e0[2] * e1[1], e0[2] * e1[0] - e0[0] * e1[2], e0[0] * e1[1] - e0[1] * e1[0]};
        const float length = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        normals[triangle] = length > 0.0f ? std::array<float, 3>{n[0] / length, n[1] / length, n[2] / length} :
            std::array<float, 3>{0.0f, 0.0f, 0.0f};
    }

    // Edge lengths (object units, welded positions): each triangle's shortest and longest edge.
    std::vector<float> shortestEdge(triangleCount);
    std::vector<float> longestEdge(triangleCount);

    for(std::size_t triangle = 0; triangle < triangleCount; ++triangle)
    {
        float lengths[3];

        for(std::size_t edge = 0; edge < 3; ++edge)
        {
            const float* a = vertices[adjacency.weldedVertex[indices[triangle * 3 + edge]]].position;
            const float* b = vertices[adjacency.weldedVertex[indices[triangle * 3 + (edge + 1) % 3]]].position;
            const float d[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
            lengths[edge] = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        }

        shortestEdge[triangle] = (std::min)((std::min)(lengths[0], lengths[1]), lengths[2]);
        longestEdge[triangle] = (std::max)((std::max)(lengths[0], lengths[1]), lengths[2]);
    }

    std::vector<std::uint32_t> words(triangleCount * TriangleWords, 0u);

    for(std::size_t triangle = 0; triangle < triangleCount; ++triangle)
    {
        std::uint32_t* record = &words[triangle * TriangleWords];
        std::uint32_t corners[3];
        std::uint32_t flags = 0;

        for(std::uint32_t corner = 0; corner < 3; ++corner)
        {
            corners[corner] = indices[triangle * 3 + corner];
        }

        // Positions (welded), directions and welded indices.
        static constexpr std::size_t positionWord[3] = {0, 4, 8};
        static constexpr std::size_t weldedWord[3] = {11, 15, 19};
        static constexpr std::size_t directionWord[3] = {12, 16, 20};
        static constexpr std::size_t vertexWord[3] = {23, 30, 31};
        static constexpr std::size_t uvWord[3] = {24, 26, 28};
        float sectorReach = 0.0f;

        for(std::uint32_t corner = 0; corner < 3; ++corner)
        {
            const std::uint32_t vertex = corners[corner];
            const std::uint32_t welded = adjacency.weldedVertex[vertex];

            for(std::size_t axis = 0; axis < 3; ++axis)
            {
                record[positionWord[corner] + axis] = Bits(vertices[welded].position[axis]);
                record[directionWord[corner] + axis] = Bits(sectors.directions[vertex * 3 + axis]);
            }

            record[weldedWord[corner]] = welded;
            record[vertexWord[corner]] = vertex;
            record[uvWord[corner]] = Bits(vertices[vertex].uv[0]);
            record[uvWord[corner] + 1] = Bits(vertices[vertex].uv[1]);
            record[71] |= std::uint32_t(sectors.slots[vertex]) << (corner * 2);
            sectorReach = (std::max)(sectorReach, sectors.reach[vertex]);
        }

        record[3] = Bits(extents[triangle]);

        // The other side of each edge.
        for(std::uint32_t edge = 0; edge < 3; ++edge)
        {
            const std::uint32_t start = corners[edge];
            const std::uint32_t end = corners[(edge + 1) % 3];
            const std::uint32_t opposite = adjacency.oppositeHalfEdge[triangle * 3 + edge];
            const std::size_t otherTriangle = opposite == MeshDisplacementAdjacency::NoOpposite ? 0 : opposite / 3;
            const bool open = opposite == MeshDisplacementAdjacency::NoOpposite || otherTriangle >= triangleCount ||
                submeshOf[otherTriangle] != submeshOf[triangle];
            float otherStartUV[2] = {vertices[start].uv[0], vertices[start].uv[1]};
            float otherEndUV[2] = {vertices[end].uv[0], vertices[end].uv[1]};
            float otherExtent = extents[triangle];
            const std::uint32_t ownApex = corners[(edge + 2) % 3];
            // The other side's sector directions at the edge's start and end (this side's own on an open edge).
            std::uint32_t otherStartVertex = start;
            std::uint32_t otherEndVertex = end;
            float otherApex[2] = {vertices[ownApex].uv[0], vertices[ownApex].uv[1]};

            if(open)
            {
                flags |= EdgeOpenBit << edge;
            }
            else
            {
                // Matched through the welded corners.
                const std::uint32_t otherEdge = opposite % 3;
                const std::uint32_t otherFrom = indices[otherTriangle * 3 + otherEdge];
                const std::uint32_t otherTo = indices[otherTriangle * 3 + (otherEdge + 1) % 3];
                const bool sameOrder = adjacency.weldedVertex[otherFrom] == adjacency.weldedVertex[start];
                const std::uint32_t otherStart = sameOrder ? otherFrom : otherTo;
                const std::uint32_t otherEnd = sameOrder ? otherTo : otherFrom;
                otherStartVertex = otherStart;
                otherEndVertex = otherEnd;
                otherStartUV[0] = vertices[otherStart].uv[0];
                otherStartUV[1] = vertices[otherStart].uv[1];
                otherEndUV[0] = vertices[otherEnd].uv[0];
                otherEndUV[1] = vertices[otherEnd].uv[1];
                otherExtent = extents[otherTriangle];
                const std::uint32_t apex = indices[otherTriangle * 3 + (otherEdge + 2) % 3];
                otherApex[0] = vertices[apex].uv[0];
                otherApex[1] = vertices[apex].uv[1];

                const bool seam = otherStartUV[0] != vertices[start].uv[0] || otherStartUV[1] != vertices[start].uv[1] ||
                    otherEndUV[0] != vertices[end].uv[0] || otherEndUV[1] != vertices[end].uv[1];

                if(seam)
                {
                    flags |= EdgeSeamBit << edge;
                }

                const auto& own = normals[triangle];
                const auto& other = normals[otherTriangle];

                // (A degenerate triangle has no plane and marks nothing.)
                const bool planes = own[0] * own[0] + own[1] * own[1] + own[2] * own[2] > 0.5f &&
                    other[0] * other[0] + other[1] * other[1] + other[2] * other[2] > 0.5f;

                if(planes && own[0] * other[0] + own[1] * other[1] + own[2] * other[2] < SharpEdgeCosine)
                {
                    flags |= EdgeSharpBit << edge;
                }
            }

            record[32 + edge * 4] = Bits(otherStartUV[0]);
            record[33 + edge * 4] = Bits(otherStartUV[1]);
            record[34 + edge * 4] = Bits(otherEndUV[0]);
            record[35 + edge * 4] = Bits(otherEndUV[1]);
            record[44 + edge] = Bits(otherExtent);
            record[65 + edge * 2] = Bits(otherApex[0]);
            record[66 + edge * 2] = Bits(otherApex[1]);
            for(std::size_t axis = 0; axis < 3; ++axis)
            {
                record[54 + edge * 3 + axis] = Bits(sectors.directions[otherStartVertex * 3 + axis]);
                record[72 + edge * 3 + axis] = Bits(sectors.directions[otherEndVertex * 3 + axis]);
            }

            record[48 + edge] = Bits(shortestEdge[open ? triangle : otherTriangle]);
            record[51 + edge] = Bits(longestEdge[open ? triangle : otherTriangle]);
        }

        record[7] = flags;
        record[81] = Bits(sectorReach);
        record[63] = Bits(shortestEdge[triangle]);
        record[64] = Bits(longestEdge[triangle]);

        // Word 47: the sine of the largest angle to an edge neighbour (any submesh), 2 when the rule must not cull it.
        float smallestCosine = 1.0f;

        for(std::uint32_t edge = 0; edge < 3; ++edge)
        {
            const std::uint32_t opposite = adjacency.oppositeHalfEdge[triangle * 3 + edge];

            if(opposite == MeshDisplacementAdjacency::NoOpposite || opposite / 3 >= triangleCount)
            {
                smallestCosine = -1.0f;
                break;
            }

            const auto& own = normals[triangle];
            const auto& other = normals[opposite / 3];
            smallestCosine = (std::min)(smallestCosine, own[0] * other[0] + own[1] * other[1] + own[2] * other[2]);
        }

        record[47] = Bits(smallestCosine > 0.0f ? std::sqrt((std::max)(0.0f, 1.0f - smallestCosine * smallestCosine)) : 2.0f);
    }

    return words;
}
