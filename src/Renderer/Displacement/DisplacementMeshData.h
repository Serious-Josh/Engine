#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

struct Matrix4;
struct MeshDisplacementAdjacency;
struct MeshSubmesh;
struct Vertex;

// Close-range displacement (Close_Range_Displacement_Design.md §5): the per-triangle records the patch selection and the
// mesh shaders read (DisplacementCommon.hlsli, DisplacementLoadTriangle), 84 uints per triangle:
//   0-2 position0, 3 uvExtent, 4-6 position1, 7 flags, 8-10 position2, 11 welded0, 12-14 direction0, 15 welded1,
//   16-18 direction1, 19 welded2, 20-22 direction2, 23 vertex0, 24-25 uv0, 26-27 uv1, 28-29 uv2, 30 vertex1,
//   31 vertex2, 32-43 otherUV[6], 44-46 otherExtent[3], 47 neighbour sine, 48-50 otherShortest[3], 51-53 otherLongest[3],
//   54-62 otherDirection at each edge's start (edge e at 54 + 3e), 63 shortest, 64 longest, 65-70 otherApex[3] (the UVs
//   of the corner across each edge), 71 sector slots (2 bits per corner), 72-80 otherDirection at each edge's end
//   (72 + 3e), 81 sector reach (the largest of the corners' MeshDisplacementSectors::reach), 82-83 spare.
// Positions are the welded corners' (bitwise equal on every triangle that shares them), directions each corner's sector
// direction (BuildMeshDisplacementSectors: the weld group's miter, or on a hard edge its own normal's share of it), UVs
// and vertex indices each triangle's own. An edge is open (flag bit e) where it has no neighbour, a non-manifold one, or a
// neighbour in another submesh (another material may leave it flat); a UV seam (bit 3 + e) where the two sides' UVs
// differ.
namespace DisplacementMeshData
{
    constexpr std::size_t TriangleWords = 84;

    // An instance's scale per object axis (the lengths of the model matrix's first three columns), quantised to 1/256 of
    // an octave so that instances of nearly equal scale share records and ray tracing meshes (the relief then differs from
    // the exact world height by at most 0.14%). False when every axis quantises to 1: the authored records apply.
    bool QuantisedInstanceScale(const Matrix4& model, float scale[3]);

    // scale: null for the mesh as authored, else the instance's scale per object axis (all > 0). Positions stay in object
    // space; the directions are the scaled-space sector directions mapped back (BuildMeshDisplacementSectors), so the relief is
    // in world metres on that instance, and the back-face rule's neighbour angles are measured in scaled space.
    std::vector<std::uint32_t> BuildTriangleRecords(std::span<const Vertex> vertices, std::span<const std::uint32_t> indices,
        const MeshDisplacementAdjacency& adjacency, std::span<const MeshSubmesh> submeshes, const float* scale = nullptr);
}
