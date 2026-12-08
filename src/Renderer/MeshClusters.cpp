#include "Renderer/MeshClusters.h"

#include "Renderer/Vertex.h"
#include "assets/ImportedMesh.h"

#include <meshoptimizer.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <string_view>

namespace
{
    constexpr std::size_t MaximumVertices = 64;
    constexpr std::size_t MaximumTriangles = 124;
    // How much clusters favour triangles that face the same way over compact ones.
    constexpr float ConeWeight = 0.25f;

    struct Sphere
    {
        std::array<float, 3> centre{};
        float radius = 0.0f;
    };

    Sphere EncloseVertices(std::span<const Vertex> vertices, std::span<const unsigned int> used,
        std::span<const MeshLevelMorph> morph)
    {
        std::vector<std::array<float, 3>> points;
        points.reserve(used.size() * 2);

        for(const unsigned int vertex : used)
        {
            const float* p = vertices[vertex].position;
            points.push_back({p[0], p[1], p[2]});

            if(!morph.empty())
            {
                const MeshLevelMorph& end = morph[vertex];
                points.push_back({end.centre[0] + (p[0] - end.centre[0]) * end.scale,
                    end.centre[1] + (p[1] - end.centre[1]) * end.scale, end.centre[2] + (p[2] - end.centre[2]) * end.scale});
            }
        }

        std::array<float, 3> low;
        std::array<float, 3> high;
        low.fill((std::numeric_limits<float>::max)());
        high.fill(std::numeric_limits<float>::lowest());

        for(const auto& point : points)
        {
            for(std::size_t axis = 0; axis < 3; ++axis)
            {
                low[axis] = (std::min)(low[axis], point[axis]);
                high[axis] = (std::max)(high[axis], point[axis]);
            }
        }

        Sphere sphere;

        for(std::size_t axis = 0; axis < 3; ++axis)
        {
            sphere.centre[axis] = 0.5f * (low[axis] + high[axis]);
        }

        for(const auto& point : points)
        {
            sphere.radius = (std::max)(sphere.radius, std::hypot(point[0] - sphere.centre[0], point[1] - sphere.centre[1],
                point[2] - sphere.centre[2]));
        }

        // Rounding.
        sphere.radius *= 1.0001f;
        return sphere;
    }

    bool ValidGeometry(std::span<const Vertex> vertices, std::span<const std::uint32_t> indices,
        std::span<const MeshSubmesh> submeshes)
    {
        return !vertices.empty() &&
            std::all_of(indices.begin(), indices.end(), [&](std::uint32_t index) { return index < vertices.size(); }) &&
            std::all_of(submeshes.begin(), submeshes.end(), [&](const MeshSubmesh& submesh)
            {
                return submesh.firstIndex <= indices.size() && submesh.indexCount <= indices.size() - submesh.firstIndex &&
                    submesh.indexCount % 3 == 0;
            });
    }

    struct Meshlets
    {
        std::vector<meshopt_Meshlet> list;
        std::vector<unsigned int> vertices;
        std::vector<unsigned char> corners;

        explicit Meshlets(std::size_t indexCount)
            : list(meshopt_buildMeshletsBound(indexCount, MaximumVertices, MaximumTriangles)), vertices(indexCount),
              corners(indexCount + 3)
        {
        }
    };
}

bool MeshClusters::Enabled()
{
    static const bool enabled = []
    {
        const char* value = std::getenv("ENGINE_MESH_SHADERS");
        return !value || std::string_view(value) != "0";
    }();
    return enabled;
}

void OrderForMeshClusters(std::span<const Vertex> vertices, std::span<std::uint32_t> indices,
    std::span<const MeshSubmesh> submeshes)
{
    if(!ValidGeometry(vertices, indices, submeshes))
    {
        return;
    }

    for(const MeshSubmesh& submesh : submeshes)
    {
        const std::span<std::uint32_t> source = indices.subspan(submesh.firstIndex, submesh.indexCount);
        Meshlets meshlets(source.size());
        const std::size_t count = meshopt_buildMeshlets(meshlets.list.data(), meshlets.vertices.data(), meshlets.corners.data(),
            source.data(), source.size(), vertices.front().position, vertices.size(), sizeof(Vertex), MaximumVertices,
            MaximumTriangles, ConeWeight);
        std::vector<std::uint32_t> ordered;
        ordered.reserve(source.size());

        for(const meshopt_Meshlet& meshlet : std::span(meshlets.list).first(count))
        {
            unsigned int* const used = meshlets.vertices.data() + meshlet.vertex_offset;
            unsigned char* const corners = meshlets.corners.data() + meshlet.triangle_offset;
            meshopt_optimizeMeshlet(used, corners, meshlet.triangle_count, meshlet.vertex_count);

            for(std::size_t corner = 0; corner < std::size_t(meshlet.triangle_count) * 3; ++corner)
            {
                ordered.push_back(used[corners[corner]]);
            }
        }

        if(ordered.size() == source.size())
        {
            std::copy(ordered.begin(), ordered.end(), source.begin());
        }
    }
}

MeshClusters BuildMeshClusters(std::span<const Vertex> vertices, std::span<const std::uint32_t> indices,
    std::span<const MeshSubmesh> submeshes, std::span<const MeshLevelMorph> morph)
{
    MeshClusters result;

    if(!ValidGeometry(vertices, indices, submeshes) || (!morph.empty() && morph.size() != vertices.size()))
    {
        return result;
    }

    std::vector<std::uint32_t> records;
    std::vector<std::uint32_t> data;

    for(const MeshSubmesh& submesh : submeshes)
    {
        const std::span<const std::uint32_t> source = indices.subspan(submesh.firstIndex, submesh.indexCount);
        Meshlets meshlets(source.size());
        const std::size_t count = meshopt_buildMeshletsScan(meshlets.list.data(), meshlets.vertices.data(),
            meshlets.corners.data(), source.data(), source.size(), vertices.size(), MaximumVertices, MaximumTriangles);
        result.ranges.push_back({submesh.firstIndex, static_cast<std::uint32_t>(records.size() / MeshClusters::RecordWords),
            static_cast<std::uint32_t>(count)});
        std::uint32_t firstTriangle = 0;

        for(const meshopt_Meshlet& meshlet : std::span(meshlets.list).first(count))
        {
            const unsigned int* const used = meshlets.vertices.data() + meshlet.vertex_offset;
            const unsigned char* const corners = meshlets.corners.data() + meshlet.triangle_offset;
            const meshopt_Bounds bounds = meshopt_computeMeshletBounds(used, corners, meshlet.triangle_count,
                vertices.front().position, vertices.size(), sizeof(Vertex));
            const Sphere sphere = EncloseVertices(vertices, {used, meshlet.vertex_count}, morph);

            for(const float value : {sphere.centre[0], sphere.centre[1], sphere.centre[2], sphere.radius, bounds.cone_axis[0],
                bounds.cone_axis[1], bounds.cone_axis[2], bounds.cone_cutoff})
            {
                records.push_back(std::bit_cast<std::uint32_t>(value));
            }

            // Offsets into `data` for now.
            records.push_back(static_cast<std::uint32_t>(data.size()));
            data.insert(data.end(), used, used + meshlet.vertex_count);
            records.push_back(static_cast<std::uint32_t>(data.size()));
            records.push_back(meshlet.vertex_count | (meshlet.triangle_count << 8));
            records.push_back(firstTriangle);
            firstTriangle += meshlet.triangle_count;

            for(std::size_t triangle = 0; triangle < meshlet.triangle_count; ++triangle)
            {
                const unsigned char* corner = corners + triangle * 3;
                data.push_back(corner[0] | (static_cast<std::uint32_t>(corner[1]) << 8) |
                    (static_cast<std::uint32_t>(corner[2]) << 16));
            }
        }
    }

    for(std::size_t record = 0; record < records.size(); record += MeshClusters::RecordWords)
    {
        records[record + 8] += static_cast<std::uint32_t>(records.size());
        records[record + 9] += static_cast<std::uint32_t>(records.size());
    }

    result.words = std::move(records);
    result.words.insert(result.words.end(), data.begin(), data.end());
    return result;
}
