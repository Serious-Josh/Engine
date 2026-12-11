#include "RayClusters.h"

#include "Renderer/Vertex.h"
#include "assets/MeshMetadata.h"

#include <meshoptimizer.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <string_view>

namespace
{
    // Larger clusters trace slower.
    constexpr std::size_t MaximumTriangles = 64;
    constexpr std::size_t MinimumTriangles = 8;
    constexpr std::size_t MaximumVertices = 256;
    constexpr float FillWeight = 0.5f;
    // A geometry index has 24 bits.
    constexpr std::size_t MaximumMeshTriangles = std::size_t{1} << 24;

    std::atomic<bool> g_requested{false};
    std::atomic<bool> g_available{false};
}

void RayClusters::Request(bool enabled)
{
    g_requested.store(enabled);
}

bool RayClusters::Requested()
{
    const char* const value = std::getenv("ENGINE_MEGA_GEOMETRY");
    return value ? std::string_view(value) == "1" : g_requested.load();
}

void RayClusters::SetAvailable()
{
    g_available.store(true);
}

bool RayClusters::Enabled()
{
    return g_available.load();
}

RayClusters RayClusters::Build(std::span<const Vertex> vertices, std::span<std::uint32_t> indices,
    std::span<const MeshSubmesh> submeshes)
{
    // The submeshes must be the whole index buffer, in order.
    std::size_t covered = 0;

    for(const MeshSubmesh& submesh : submeshes)
    {
        if(submesh.firstIndex != covered || submesh.indexCount % 3 != 0)
        {
            return {};
        }

        covered += submesh.indexCount;
    }

    if(vertices.empty() || indices.empty() || covered != indices.size() || indices.size() / 3 >= MaximumMeshTriangles ||
        std::any_of(indices.begin(), indices.end(), [&](std::uint32_t index) { return index >= vertices.size(); }))
    {
        return {};
    }

    RayClusters result;
    std::vector<std::uint32_t> ordered;
    ordered.reserve(indices.size());

    for(const MeshSubmesh& submesh : submeshes)
    {
        const std::span<const std::uint32_t> source = indices.subspan(submesh.firstIndex, submesh.indexCount);

        if(source.empty())
        {
            continue;
        }

        std::vector<meshopt_Meshlet> meshlets(meshopt_buildMeshletsBound(source.size(), MaximumVertices, MinimumTriangles));
        std::vector<unsigned int> used(source.size());
        std::vector<unsigned char> corners(source.size() + meshlets.size() * 4);
        meshlets.resize(meshopt_buildMeshletsSpatial(meshlets.data(), used.data(), corners.data(), source.data(), source.size(),
            vertices.front().position, vertices.size(), sizeof(Vertex), MaximumVertices, MinimumTriangles, MaximumTriangles,
            FillWeight));

        for(const meshopt_Meshlet& meshlet : meshlets)
        {
            result.clusters.push_back({static_cast<std::uint32_t>(ordered.size() / 3), meshlet.triangle_count,
                static_cast<std::uint32_t>(result.positions.size() / 3), meshlet.vertex_count});

            for(std::size_t vertex = 0; vertex < meshlet.vertex_count; ++vertex)
            {
                const float* const position = vertices[used[meshlet.vertex_offset + vertex]].position;
                result.positions.insert(result.positions.end(), position, position + 3);
                result.vertices.push_back(used[meshlet.vertex_offset + vertex]);
            }

            for(std::size_t corner = 0; corner < std::size_t(meshlet.triangle_count) * 3; ++corner)
            {
                const unsigned char local = corners[meshlet.triangle_offset + corner];
                result.corners.push_back(local);
                ordered.push_back(used[meshlet.vertex_offset + local]);
            }
        }
    }

    if(ordered.size() != indices.size())
    {
        return {};
    }

    std::copy(ordered.begin(), ordered.end(), indices.begin());
    return result;
}
