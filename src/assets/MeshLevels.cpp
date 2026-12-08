#include "assets/MeshLevels.h"

#include "assets/CookedMesh.h"
#include "assets/MeshLevelGeneration.h"

#include <meshoptimizer.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numeric>
#include <span>
#include <utility>
#include <vector>

namespace
{
    // A mesh this small is never worth another level.
    constexpr std::size_t MinimumSourceTriangles = 128;
    // The largest error a generated level may have, as a share of the mesh's bounding radius. Beyond it the level would only
    // ever be drawn when the whole mesh is a few pixels across.
    constexpr float MaximumRelativeError = 0.1f;
    // Generation stops at a level with a smaller share of the full-detail area: too much of the mesh has vanished.
    constexpr double MinimumKeptArea = 0.6;
    // Authored levels: the smallest error, as a share of the bounding radius, so a level that measures as exact still waits
    // until its triangles are small on screen.
    constexpr float MinimumRelativeError = 1.0e-4f;
    // Authored levels: how many points of each surface are measured, and which share of them must lie within the error (the
    // rest are outliers such as a removed leaf).
    constexpr std::size_t MaximumSamples = 16'384;
    constexpr double ErrorPercentile = 0.95;

    Vector3 Position(const Vertex& vertex)
    {
        return {vertex.position[0], vertex.position[1], vertex.position[2]};
    }

    Vector3 Subtract(const Vector3& a, const Vector3& b)
    {
        return {a.x - b.x, a.y - b.y, a.z - b.z};
    }

    float Dot(const Vector3& a, const Vector3& b)
    {
        return a.x * b.x + a.y * b.y + a.z * b.z;
    }

    Vector3 Along(const Vector3& origin, const Vector3& u, float s, const Vector3& v, float t)
    {
        return {origin.x + u.x * s + v.x * t, origin.y + u.y * s + v.y * t, origin.z + u.z * s + v.z * t};
    }

    // Squared distance from `p` to the triangle abc (Ericson, Real-Time Collision Detection, 5.1.5).
    float DistanceSquared(const Vector3& p, const Vector3& a, const Vector3& b, const Vector3& c)
    {
        const Vector3 ab = Subtract(b, a);
        const Vector3 ac = Subtract(c, a);
        const Vector3 ap = Subtract(p, a);
        const auto to = [&](float s, float t)
        {
            const Vector3 offset = Subtract(p, Along(a, ab, s, ac, t));
            return Dot(offset, offset);
        };

        const float d1 = Dot(ab, ap);
        const float d2 = Dot(ac, ap);

        if(d1 <= 0.0f && d2 <= 0.0f)
        {
            return to(0.0f, 0.0f);
        }

        const Vector3 bp = Subtract(p, b);
        const float d3 = Dot(ab, bp);
        const float d4 = Dot(ac, bp);

        if(d3 >= 0.0f && d4 <= d3)
        {
            return to(1.0f, 0.0f);
        }

        const float vc = d1 * d4 - d3 * d2;

        if(vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f)
        {
            return to(d1 / (d1 - d3), 0.0f);
        }

        const Vector3 cp = Subtract(p, c);
        const float d5 = Dot(ab, cp);
        const float d6 = Dot(ac, cp);

        if(d6 >= 0.0f && d5 <= d6)
        {
            return to(0.0f, 1.0f);
        }

        const float vb = d5 * d2 - d1 * d6;

        if(vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f)
        {
            return to(0.0f, d2 / (d2 - d6));
        }

        const float va = d3 * d6 - d5 * d4;

        if(va <= 0.0f && d4 - d3 >= 0.0f && d5 - d6 >= 0.0f)
        {
            const float t = (d4 - d3) / ((d4 - d3) + (d5 - d6));
            return to(1.0f - t, t);
        }

        const float inverse = 1.0f / (va + vb + vc);
        return to(vb * inverse, vc * inverse);
    }

    // A bounding volume hierarchy over a triangle list, for nearest-distance queries.
    class TriangleTree
    {
    public:
        TriangleTree(const std::vector<Vertex>& vertices, const std::vector<std::uint32_t>& indices)
            : m_vertices(vertices), m_indices(indices), m_order(indices.size() / 3)
        {
            std::iota(m_order.begin(), m_order.end(), 0u);
            m_nodes.reserve(m_order.size());
            Build(0, static_cast<std::uint32_t>(m_order.size()));
        }

        float Distance(const Vector3& point) const
        {
            float best = (std::numeric_limits<float>::max)();
            Search(0, point, best);
            return std::sqrt(best);
        }

    private:
        static constexpr std::uint32_t LeafTriangles = 8;

        struct Node
        {
            std::array<float, 3> low{};
            std::array<float, 3> high{};
            std::uint32_t first = 0;
            // 0 for an inner node.
            std::uint32_t count = 0;
            // The left child follows its parent.
            std::uint32_t right = 0;
        };

        const Vertex& Corner(std::uint32_t triangle, std::uint32_t corner) const
        {
            return m_vertices[m_indices[triangle * 3 + corner]];
        }

        float Centre(std::uint32_t triangle, std::size_t axis) const
        {
            return Corner(triangle, 0).position[axis] + Corner(triangle, 1).position[axis] + Corner(triangle, 2).position[axis];
        }

        std::uint32_t Build(std::uint32_t first, std::uint32_t count)
        {
            const auto index = static_cast<std::uint32_t>(m_nodes.size());
            Node node;
            node.low.fill((std::numeric_limits<float>::max)());
            node.high.fill(std::numeric_limits<float>::lowest());

            for(std::uint32_t i = first; i < first + count; ++i)
            {
                for(std::uint32_t corner = 0; corner < 3; ++corner)
                {
                    const Vertex& vertex = Corner(m_order[i], corner);

                    for(std::size_t axis = 0; axis < 3; ++axis)
                    {
                        node.low[axis] = (std::min)(node.low[axis], vertex.position[axis]);
                        node.high[axis] = (std::max)(node.high[axis], vertex.position[axis]);
                    }
                }
            }

            m_nodes.push_back(node);

            if(count <= LeafTriangles)
            {
                m_nodes[index].first = first;
                m_nodes[index].count = count;
                return index;
            }

            std::size_t axis = 0;

            for(std::size_t candidate = 1; candidate < 3; ++candidate)
            {
                if(node.high[candidate] - node.low[candidate] > node.high[axis] - node.low[axis])
                {
                    axis = candidate;
                }
            }

            const std::uint32_t half = count / 2;
            const auto begin = m_order.begin() + first;

            std::nth_element(begin, begin + half, begin + count, [&](std::uint32_t a, std::uint32_t b)
            {
                return std::pair(Centre(a, axis), a) < std::pair(Centre(b, axis), b);
            });

            Build(first, half);
            const std::uint32_t right = Build(first + half, count - half);
            m_nodes[index].right = right;
            return index;
        }

        float BoxDistanceSquared(const Node& node, const Vector3& point) const
        {
            const std::array<float, 3> p{point.x, point.y, point.z};
            float sum = 0.0f;

            for(std::size_t axis = 0; axis < 3; ++axis)
            {
                const float outside = (std::max)({node.low[axis] - p[axis], p[axis] - node.high[axis], 0.0f});
                sum += outside * outside;
            }

            return sum;
        }

        void Search(std::uint32_t index, const Vector3& point, float& best) const
        {
            const Node& node = m_nodes[index];

            if(BoxDistanceSquared(node, point) >= best)
            {
                return;
            }

            for(std::uint32_t i = node.first; i < node.first + node.count; ++i)
            {
                const std::uint32_t triangle = m_order[i];
                best = (std::min)(best, DistanceSquared(point, Position(Corner(triangle, 0)), Position(Corner(triangle, 1)),
                    Position(Corner(triangle, 2))));
            }

            if(node.count != 0)
            {
                return;
            }

            const std::uint32_t left = index + 1;
            const bool leftFirst = BoxDistanceSquared(m_nodes[left], point) <= BoxDistanceSquared(m_nodes[node.right], point);
            Search(leftFirst ? left : node.right, point, best);
            Search(leftFirst ? node.right : left, point, best);
        }

        const std::vector<Vertex>& m_vertices;
        const std::vector<std::uint32_t>& m_indices;
        std::vector<std::uint32_t> m_order;
        std::vector<Node> m_nodes;
    };

    // The distance within which ErrorPercentile of the vertices lie from the tree's surface.
    float SurfaceDistance(const std::vector<Vertex>& vertices, const TriangleTree& surface)
    {
        const std::size_t step = (std::max)(std::size_t(1), vertices.size() / MaximumSamples);
        std::vector<float> distances;
        distances.reserve(vertices.size() / step + 1);

        for(std::size_t i = 0; i < vertices.size(); i += step)
        {
            distances.push_back(surface.Distance(Position(vertices[i])));
        }

        const auto percentile = static_cast<std::size_t>(ErrorPercentile * static_cast<double>(distances.size() - 1));
        std::nth_element(distances.begin(), distances.begin() + percentile, distances.end());
        return distances[percentile];
    }

    template<typename Geometry>
    std::size_t StreamBytes(const Geometry& geometry)
    {
        return geometry.vertices.size() * sizeof(Vertex) + geometry.indices.size() * sizeof(std::uint32_t) +
            geometry.vertexColors.size() * sizeof(std::uint32_t) + geometry.levelMorph.size() * sizeof(MeshLevelMorph);
    }

    // What a difference of 1 in each of a Vertex's normal and UV components costs, in the simplifier's units (shares of the
    // triangles' extent). A normal counts as the typical triangle size, a UV as the distance it spans on the surface, so the
    // same triangles simplify the same way in a small mesh and as part of a large one.
    std::array<float, 5> AttributeWeights(const ImportedMesh& mesh, std::span<const std::uint32_t> indices)
    {
        std::array<float, 3> low{};
        std::array<float, 3> high{};
        low.fill((std::numeric_limits<float>::max)());
        high.fill(std::numeric_limits<float>::lowest());
        double area = 0.0;
        double uvArea = 0.0;

        for(std::size_t i = 0; i < indices.size(); i += 3)
        {
            const Vertex* const corners[3] = {&mesh.vertices[indices[i]], &mesh.vertices[indices[i + 1]],
                &mesh.vertices[indices[i + 2]]};

            for(const Vertex* const corner : corners)
            {
                for(std::size_t axis = 0; axis < 3; ++axis)
                {
                    low[axis] = (std::min)(low[axis], corner->position[axis]);
                    high[axis] = (std::max)(high[axis], corner->position[axis]);
                }
            }

            area += MeshLevels::Generation::TriangleArea(*corners[0], *corners[1], *corners[2]);
            const auto& a = corners[0]->uv;
            const auto& b = corners[1]->uv;
            const auto& c = corners[2]->uv;
            uvArea += 0.5 * std::abs((b[0] - a[0]) * (c[1] - a[1]) - (c[0] - a[0]) * (b[1] - a[1]));
        }

        const double extent = (std::max)({high[0] - low[0], high[1] - low[1], high[2] - low[2],
            (std::numeric_limits<float>::min)()});
        const double normal = std::sqrt(area / (double(indices.size()) / 3.0)) / extent;
        const double uv = uvArea > 0.0 ? std::sqrt(area / uvArea) / extent : 0.0;
        // Never stricter than an attribute that counts as much as the whole extent.
        const auto weight = [](double value) { return static_cast<float>((std::min)(value, 1.0)); };
        return {weight(normal), weight(normal), weight(normal), weight(uv), weight(uv)};
    }

    double Area(const ImportedMeshLevel& level)
    {
        double area = 0.0;

        for(std::size_t i = 0; i < level.indices.size(); i += 3)
        {
            area += MeshLevels::Generation::TriangleArea(level.vertices[level.indices[i]], level.vertices[level.indices[i + 1]],
                level.vertices[level.indices[i + 2]]);
        }

        return area;
    }

    void RemoveDegenerateTriangles(const std::vector<Vertex>& vertices, std::vector<std::uint32_t>& indices)
    {
        std::size_t kept = 0;

        for(std::size_t i = 0; i < indices.size(); i += 3)
        {
            const auto& p = vertices[indices[i]].position;
            const auto& q = vertices[indices[i + 1]].position;
            const auto& r = vertices[indices[i + 2]].position;
            const double u[3] = {double(q[0]) - p[0], double(q[1]) - p[1], double(q[2]) - p[2]};
            const double v[3] = {double(r[0]) - p[0], double(r[1]) - p[1], double(r[2]) - p[2]};
            const double area = std::hypot(u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]);

            if(area > 0.0)
            {
                std::copy_n(indices.begin() + i, 3, indices.begin() + kept);
                kept += 3;
            }
        }

        indices.resize(kept);
    }

    // Gives `level` the vertices of level 0 that its indices use, in the order the GPU wants them.
    // Returns which of level 0's each one is.
    std::vector<std::uint32_t> CompactVertices(const ImportedMesh& mesh, ImportedMeshLevel& level)
    {
        std::vector<unsigned int> remap(mesh.vertices.size());
        const std::size_t count = meshopt_optimizeVertexFetchRemap(remap.data(), level.indices.data(), level.indices.size(),
            mesh.vertices.size());
        meshopt_remapIndexBuffer(level.indices.data(), level.indices.data(), level.indices.size(), remap.data());
        std::vector<std::uint32_t> sources(count);
        level.vertices.resize(count);
        level.vertexColors.resize(mesh.vertexColors.empty() ? 0 : count);

        for(std::size_t i = 0; i < remap.size(); ++i)
        {
            if(remap[i] == ~0u)
            {
                continue;
            }

            level.vertices[remap[i]] = mesh.vertices[i];
            sources[remap[i]] = static_cast<std::uint32_t>(i);

            if(!mesh.vertexColors.empty())
            {
                level.vertexColors[remap[i]] = mesh.vertexColors[i];
            }
        }

        return sources;
    }

    // Level 0 reduced to about `share` of its triangles: each submesh on its own, so materials never mix. The vertices are
    // still to be added (CompactVertices).
    ImportedMeshLevel SimplifyMesh(const ImportedMesh& mesh, double share, float maximumError)
    {
        constexpr unsigned int options = meshopt_SimplifyLockBorder | meshopt_SimplifySparse | meshopt_SimplifyErrorAbsolute;
        ImportedMeshLevel level;

        for(const MeshSubmesh& submesh : mesh.metadata.submeshes)
        {
            const std::size_t triangles = submesh.indexCount / 3;
            const std::size_t target = (std::max)(std::size_t(1), static_cast<std::size_t>(double(triangles) * share)) * 3;
            float error = 0.0f;
            const std::vector<std::uint32_t> indices = MeshLevels::Generation::Simplify(mesh,
                std::span(mesh.indices).subspan(submesh.firstIndex, submesh.indexCount), target, maximumError, options, error);

            if(indices.empty())
            {
                continue;
            }

            level.submeshes.push_back({static_cast<std::uint32_t>(level.indices.size()),
                static_cast<std::uint32_t>(indices.size()), submesh.materialSlot,
                mesh.metadata.materialSlots[submesh.materialSlot].name});
            level.indices.insert(level.indices.end(), indices.begin(), indices.end());
            level.error = (std::max)(level.error, error);
        }

        return level;
    }
}

namespace MeshLevels::Generation
{
    float BoundingRadius(const ImportedMesh& mesh)
    {
        const Vector3 size = Subtract(mesh.boundsMax, mesh.boundsMin);
        return 0.5f * std::sqrt(Dot(size, size));
    }

    std::size_t GeometryBytes(const ImportedMesh& mesh)
    {
        return StreamBytes(mesh);
    }

    std::size_t GeometryBytes(const ImportedMeshLevel& level)
    {
        return StreamBytes(level);
    }

    double TriangleArea(const Vertex& a, const Vertex& b, const Vertex& c)
    {
        const Vector3 u = Subtract(Position(b), Position(a));
        const Vector3 v = Subtract(Position(c), Position(a));
        return 0.5 * std::hypot(u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x);
    }

    Pieces FindPieces(const ImportedMesh& mesh)
    {
        // Each vertex starts as the first one at its position.
        std::vector<unsigned int> parents(mesh.vertices.size());
        meshopt_generatePositionRemap(parents.data(), mesh.vertices[0].position, mesh.vertices.size(), sizeof(Vertex));

        const auto root = [&](std::uint32_t vertex)
        {
            while(parents[vertex] != vertex)
            {
                parents[vertex] = parents[parents[vertex]];
                vertex = parents[vertex];
            }

            return vertex;
        };

        for(std::size_t i = 0; i < mesh.indices.size(); i += 3)
        {
            parents[root(mesh.indices[i + 1])] = root(mesh.indices[i]);
            parents[root(mesh.indices[i + 2])] = root(mesh.indices[i]);
        }

        constexpr std::uint32_t None = (std::numeric_limits<std::uint32_t>::max)();
        std::vector<std::uint32_t> pieceOfRoot(mesh.vertices.size(), None);
        Pieces pieces;
        pieces.pieceOfVertex.resize(mesh.vertices.size());

        for(std::uint32_t vertex = 0; vertex < mesh.vertices.size(); ++vertex)
        {
            std::uint32_t& piece = pieceOfRoot[root(vertex)];

            if(piece == None)
            {
                piece = static_cast<std::uint32_t>(pieces.areas.size());
                pieces.areas.push_back(0.0);
            }

            pieces.pieceOfVertex[vertex] = piece;
        }

        for(std::size_t i = 0; i < mesh.indices.size(); i += 3)
        {
            pieces.areas[pieces.pieceOfVertex[mesh.indices[i]]] += TriangleArea(mesh.vertices[mesh.indices[i]],
                mesh.vertices[mesh.indices[i + 1]], mesh.vertices[mesh.indices[i + 2]]);
        }

        return pieces;
    }

    void RestoreArea(ImportedMeshLevel& level, const std::vector<std::uint32_t>& sources, const Pieces& pieces)
    {
        const auto moved = [](Vertex vertex, float distance)
        {
            for(std::size_t axis = 0; axis < 3; ++axis)
            {
                vertex.position[axis] += vertex.normal[axis] * distance;
            }

            return vertex;
        };

        // Each piece's area in this level, and with every vertex moved out by the level's error.
        std::vector<double> areas(pieces.areas.size(), 0.0);
        std::vector<double> movedAreas(pieces.areas.size(), 0.0);

        for(std::size_t i = 0; i < level.indices.size(); i += 3)
        {
            const Vertex& a = level.vertices[level.indices[i]];
            const Vertex& b = level.vertices[level.indices[i + 1]];
            const Vertex& c = level.vertices[level.indices[i + 2]];
            const std::uint32_t piece = pieces.pieceOfVertex[sources[level.indices[i]]];
            areas[piece] += TriangleArea(a, b, c);
            movedAreas[piece] += TriangleArea(moved(a, level.error), moved(b, level.error), moved(c, level.error));
        }

        for(std::size_t vertex = 0; vertex < level.vertices.size(); ++vertex)
        {
            const std::uint32_t piece = pieces.pieceOfVertex[sources[vertex]];
            const double missing = pieces.areas[piece] - areas[piece];
            const double gain = movedAreas[piece] - areas[piece];

            // A small gain: the piece is flat, and moving it would only displace it.
            if(missing > 0.01 * pieces.areas[piece] && gain > 0.1 * areas[piece])
            {
                level.vertices[vertex] = moved(level.vertices[vertex],
                    level.error * static_cast<float>((std::min)(missing / gain, 1.0)));
            }
        }
    }

    void RemoveDegenerateTriangles(ImportedMeshLevel& level)
    {
        std::vector<std::uint32_t> indices;
        indices.reserve(level.indices.size());

        for(MeshSubmesh& submesh : level.submeshes)
        {
            const auto first = level.indices.begin() + submesh.firstIndex;
            std::vector<std::uint32_t> kept(first, first + submesh.indexCount);
            ::RemoveDegenerateTriangles(level.vertices, kept);
            submesh.firstIndex = static_cast<std::uint32_t>(indices.size());
            submesh.indexCount = static_cast<std::uint32_t>(kept.size());
            indices.insert(indices.end(), kept.begin(), kept.end());
        }

        std::erase_if(level.submeshes, [](const MeshSubmesh& submesh) { return submesh.indexCount == 0; });
        level.indices = std::move(indices);
    }

    void CalculateBounds(ImportedMeshLevel& level)
    {
        level.boundsMin = Position(level.vertices.front());
        level.boundsMax = level.boundsMin;

        for(const Vertex& vertex : level.vertices)
        {
            const Vector3 p = Position(vertex);
            level.boundsMin = {(std::min)(level.boundsMin.x, p.x), (std::min)(level.boundsMin.y, p.y),
                (std::min)(level.boundsMin.z, p.z)};
            level.boundsMax = {(std::max)(level.boundsMax.x, p.x), (std::max)(level.boundsMax.y, p.y),
                (std::max)(level.boundsMax.z, p.z)};
        }
    }

    std::vector<std::uint32_t> Simplify(const ImportedMesh& mesh, std::span<const std::uint32_t> indices,
        std::size_t targetIndices, float maximumError, unsigned int options, float& error)
    {
        // The weights are for the normal and the UV, which follow each other in a Vertex.
        static_assert(offsetof(Vertex, uv) == offsetof(Vertex, normal) + 3 * sizeof(float));
        const std::array<float, 5> weights = AttributeWeights(mesh, indices);
        std::vector<std::uint32_t> result(indices.size());
        const std::size_t count = meshopt_simplifyWithAttributes(result.data(), indices.data(), indices.size(),
            mesh.vertices[0].position, mesh.vertices.size(), sizeof(Vertex), mesh.vertices[0].normal, sizeof(Vertex),
            weights.data(), weights.size(), nullptr, targetIndices, maximumError, options, &error);
        result.resize(count);
        ::RemoveDegenerateTriangles(mesh.vertices, result);

        if(!result.empty())
        {
            meshopt_optimizeVertexCache(result.data(), result.data(), result.size(), mesh.vertices.size());
        }

        return result;
    }
}

namespace MeshLevels
{
    using namespace Generation;

    void MeasureErrors(ImportedMesh& mesh)
    {
        if(mesh.coarserLevels.empty())
        {
            return;
        }

        const TriangleTree full(mesh.vertices, mesh.indices);
        float finer = BoundingRadius(mesh) * MinimumRelativeError;

        for(ImportedMeshLevel& level : mesh.coarserLevels)
        {
            // Both ways: what the level lost and what it added.
            const TriangleTree reduced(level.vertices, level.indices);
            const float measured = (std::max)(SurfaceDistance(mesh.vertices, reduced), SurfaceDistance(level.vertices, full));
            level.error = (std::max)(finer, measured);
            finer = level.error;
        }
    }

    void Generate(ImportedMesh& mesh, MeshLevelMode mode, std::size_t geometryByteLimit)
    {
        if(mesh.indices.size() / 3 < MinimumSourceTriangles)
        {
            return;
        }

        const Pieces pieces = FindPieces(mesh);

        if(mode != MeshLevelMode::Standard && mesh.coarserLevels.empty() && GenerateFoliage(mesh, pieces, mode == MeshLevelMode::Auto,
            geometryByteLimit))
        {
            return;
        }

        const std::size_t sourceIndices = mesh.indices.size();
        const double sourceArea = std::accumulate(pieces.areas.begin(), pieces.areas.end(), 0.0);
        const float maximumError = BoundingRadius(mesh) * MaximumRelativeError;

        std::size_t bytes = GeometryBytes(mesh);
        std::size_t previousIndices = sourceIndices;
        float previousError = 0.0f;

        for(const ImportedMeshLevel& level : mesh.coarserLevels)
        {
            bytes += GeometryBytes(level);
            previousIndices = level.indices.size();
            previousError = level.error;
        }

        while(mesh.coarserLevels.size() < CookedMesh::V1::MaximumCoarserLevels && previousIndices / 3 >= MinimumSourceTriangles)
        {
            // Always from level 0, so errors do not add up from level to level.
            const double share = 0.5 * double(previousIndices) / double(sourceIndices);
            ImportedMeshLevel level = SimplifyMesh(mesh, share, maximumError);

            if(level.indices.empty() || double(level.indices.size()) > MaximumKeptShare * double(previousIndices))
            {
                return;
            }

            level.error = (std::max)(level.error, previousError);
            const std::vector<std::uint32_t> sources = CompactVertices(mesh, level);
            RestoreArea(level, sources, pieces);
            RemoveDegenerateTriangles(level);
            CalculateBounds(level);

            if(Area(level) < MinimumKeptArea * sourceArea)
            {
                return;
            }

            bytes += GeometryBytes(level);

            if(bytes > geometryByteLimit)
            {
                return;
            }

            previousIndices = level.indices.size();
            previousError = level.error;
            mesh.coarserLevels.push_back(std::move(level));
        }
    }
}
