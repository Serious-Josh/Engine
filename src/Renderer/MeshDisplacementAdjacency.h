#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

struct Vertex;

// Close-range displacement (Close_Range_Displacement_Design.md §5.3, decision D7): what a displaced mesh needs beyond its
// vertices and indices so that displacement opens no crack on hard edges, UV seams or open boundaries. Level 0 only.
//
// - Welding: vertices with bitwise equal positions form one group, represented by its first vertex. Every surface point
//   is evaluated from the representatives' positions and directions, so two triangles that share an edge compute
//   bitwise equal points on it.
// - Miter directions: one displacement direction per group, chosen so that its dot product with every distinct authored
//   normal of the group is 1 (least squares when over-determined, the plain normal on smooth vertices). Interpolated
//   linearly and unnormalised across a triangle, it pushes exactly one unit along each face's normal, so relief keeps its
//   depth across hard edges. Its length is clamped to MaximumDirectionLength (very sharp edges lose some relief).
// - Opposite half-edges: half-edge 3t + e runs from corner e to corner (e + 1) % 3 of triangle t. Its opposite is the
//   other triangle's half-edge over the same welded edge, or NoOpposite for an open (or non-manifold) edge. The GPU
//   compares the two sides' UVs to find seams.
struct MeshDisplacementAdjacency
{
    static constexpr std::uint32_t NoOpposite = 0xFFFFFFFFu;
    static constexpr float MaximumDirectionLength = 3.0f;

    // Per-vertex flags (shared by the whole weld group).
    static constexpr std::uint32_t VertexOnOpenEdge = 1u;
    static constexpr std::uint32_t VertexOnSeamEdge = 2u;

    // One per vertex: the representative of its weld group (itself for the first vertex of a group).
    std::vector<std::uint32_t> weldedVertex;
    // Four per vertex: the group's miter direction (object space) and the group's flags (as uint bits).
    std::vector<float> directions;
    // One per half-edge (three per triangle).
    std::vector<std::uint32_t> oppositeHalfEdge;

    bool operator==(const MeshDisplacementAdjacency&) const = default;

    bool Empty() const
    {
        return weldedVertex.empty();
    }

    std::size_t Bytes() const
    {
        return weldedVertex.size() * sizeof(std::uint32_t) + directions.size() * sizeof(float) +
            oppositeHalfEdge.size() * sizeof(std::uint32_t);
    }

    // Matches the mesh it was built for (counts only).
    bool Matches(std::size_t vertexCount, std::size_t indexCount) const
    {
        return weldedVertex.size() == vertexCount && directions.size() == vertexCount * 4 &&
            oppositeHalfEdge.size() == indexCount;
    }
};

// CPU only, deterministic, safe from any thread. `indices` is a triangle list over `vertices`.
MeshDisplacementAdjacency BuildMeshDisplacementAdjacency(std::span<const Vertex> vertices,
    std::span<const std::uint32_t> indices);

// The miter directions of `adjacency` for an instance scaled by `scale` (per object axis, all > 0). Relief is measured in
// world metres along the world surface (as parallax mapping measures it), so the miter is solved in scaled space, from
// the authored normals transformed as normals (n / scale, normalised), and mapped back to object space (m / scale):
// transformed by the instance, it pushes exactly one world unit along each face's world normal. Four floats per vertex,
// as MeshDisplacementAdjacency::directions (flags copied). Empty when the adjacency does not match the vertices.
std::vector<float> ScaledMeshDisplacementDirections(std::span<const Vertex> vertices,
    const MeshDisplacementAdjacency& adjacency, const float scale[3]);

// Sector directions (patch 17, 2026-12-10): a weld group's distinct authored normals form sectors, linked where they lie
// within SectorCosine of each other (30 degrees; faceted curves and bevels stay one sector). Where a group has 2 to
// MaximumSectors sectors (a crease or a box corner), each vertex displaces along its own sector's share of the sectors'
// miter instead of the miter itself, so each face's relief moves along that face (n_j . w_i = [i == j] for independent
// sector planes). A drawn corner adds every sector's height times its share: the corner of the faces' displaced planes,
// where a single height along the miter raised a spike wherever the faces' heights differ. Groups of one sector, or of
// more than MaximumSectors, keep the miter (slot 0).
struct MeshDisplacementSectors
{
    static constexpr std::size_t MaximumSectors = 4;
    static constexpr double SectorCosine = 0.866;

    // Three per vertex: its sector's direction (object space; scaled space mapped back for an instance's scale).
    std::vector<float> directions;
    // One per vertex: its sector among its weld group's (0 to MaximumSectors - 1).
    std::vector<std::uint8_t> slots;
    // One per vertex: the summed lengths of its weld group's other sectors' directions (object space; 0 for one sector),
    // how much farther than its own direction a corner or hard edge there can move per unit of height.
    std::vector<float> reach;
};

// scale: null for the mesh as authored, else as ScaledMeshDisplacementDirections. Empty when the adjacency does not match.
MeshDisplacementSectors BuildMeshDisplacementSectors(std::span<const Vertex> vertices,
    const MeshDisplacementAdjacency& adjacency, const float* scale = nullptr);
