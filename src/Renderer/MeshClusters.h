#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

struct MeshLevelMorph;
struct MeshSubmesh;
struct Vertex;

// A mesh's triangles in clusters of up to 64 vertices and 124 triangles, which TriangleMesh.hlsl culls and draws one by one.
struct MeshClusters
{
    struct Range
    {
        std::uint32_t firstIndex = 0;
        std::uint32_t firstCluster = 0;
        std::uint32_t clusterCount = 0;
    };

    static constexpr std::size_t RecordWords = 12;

    // The GPU buffer: one record per cluster (bounding sphere, normal cone, where its vertices and corners are, its counts and
    // its first triangle), then the clusters' vertex indices and their triangles' three corners.
    std::vector<std::uint32_t> words;
    // One per submesh.
    std::vector<Range> ranges;

    // ENGINE_MESH_SHADERS=0: no clusters, and the vertex shader draws everything.
    static bool Enabled();
};

// The import's last step: orders each submesh's triangles so that BuildMeshClusters finds compact clusters.
void OrderForMeshClusters(std::span<const Vertex> vertices, std::span<std::uint32_t> indices,
    std::span<const MeshSubmesh> submeshes);

// Clusters of consecutive triangles. CPU only, safe from any thread. `morph` is empty or has one entry per vertex: the bounds
// enclose a cluster throughout its morph.
MeshClusters BuildMeshClusters(std::span<const Vertex> vertices, std::span<const std::uint32_t> indices,
    std::span<const MeshSubmesh> submeshes, std::span<const MeshLevelMorph> morph);
