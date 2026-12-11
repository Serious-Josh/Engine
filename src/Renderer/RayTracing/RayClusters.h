#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

struct MeshSubmesh;
struct Vertex;

// RTX Mega Geometry: a mesh's BLAS built from clusters of up to 64 triangles instead of from its triangles. Off by default:
// on the RTX 4080 it builds faster but traces slower (build/lodms/review/stage2/README.md).
//
// A cluster's triangles are consecutive in the mesh's index buffer, and its geometry index is its first triangle. So a hit's
// triangle is PrimitiveIndex() + GeometryIndex() (RayTracingInstanceData.hlsli), with clusters or without.
struct RayClusters
{
    struct Cluster
    {
        std::uint32_t firstTriangle = 0;
        std::uint32_t triangleCount = 0;
        std::uint32_t firstVertex = 0;
        std::uint32_t vertexCount = 0;
    };

    std::vector<Cluster> clusters;
    // Three floats per vertex, and three corners per triangle in index buffer order.
    std::vector<float> positions;
    std::vector<std::uint8_t> corners;
    // Foliage wind: each cluster vertex's vertex in the mesh, so a wind pose gathers its moved positions (WindPass).
    std::vector<std::uint32_t> vertices;

    std::size_t Bytes() const
    {
        return clusters.size() * sizeof(Cluster) + positions.size() * sizeof(float) + corners.size() +
            vertices.size() * sizeof(std::uint32_t);
    }

    // The project's setting, before the renderer starts. ENGINE_MEGA_GEOMETRY=1 or 0 overrides it.
    static void Request(bool enabled);
    static bool Requested();
    // Requested, and the graphics device supports it. Fixed once the device exists.
    static void SetAvailable();
    static bool Enabled();

    // Reorders each submesh's triangles by cluster. Empty, with the order unchanged, for a mesh it cannot cluster. CPU only,
    // safe from any thread.
    static RayClusters Build(std::span<const Vertex> vertices, std::span<std::uint32_t> indices,
        std::span<const MeshSubmesh> submeshes);
};
