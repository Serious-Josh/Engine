#pragma once

#include "assets/ImportedMesh.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

// Shared by the generators of MeshLevels (MeshLevels.cpp, MeshFoliageLevels.cpp); nothing else includes it.
namespace MeshLevels::Generation
{
    // A generated level is kept only with at most this share of the triangles of the one before it.
    inline constexpr double MaximumKeptShare = 0.75;

    // Half the diagonal of the mesh's bounds.
    float BoundingRadius(const ImportedMesh& mesh);

    std::size_t GeometryBytes(const ImportedMesh& mesh);
    std::size_t GeometryBytes(const ImportedMeshLevel& level);

    // Sets a level's bounds to its vertices'.
    void CalculateBounds(ImportedMeshLevel& level);

    // `indices` (triangles of one material, into the mesh's vertices) reduced towards `targetIndices`, deviating at most
    // `maximumError` mesh units. `options` are meshoptimizer's; `error` receives the deviation. The result holds no
    // degenerate triangles and is in vertex cache order.
    std::vector<std::uint32_t> Simplify(const ImportedMesh& mesh, std::span<const std::uint32_t> indices,
        std::size_t targetIndices, float maximumError, unsigned int options, float& error);

    double TriangleArea(const Vertex& a, const Vertex& b, const Vertex& c);

    // The mesh's separate pieces (triangles that share positions), over all its submeshes.
    struct Pieces
    {
        std::vector<std::uint32_t> pieceOfVertex;
        std::vector<double> areas;
    };

    Pieces FindPieces(const ImportedMesh& mesh);

    // Simplification makes thin round parts (twigs, cables) thinner. Moves a level's vertices out along their normals, by at
    // most the level's error, until each piece has its full-detail area again. `sources` are the mesh's vertices that the
    // level's come from.
    void RestoreArea(ImportedMeshLevel& level, const std::vector<std::uint32_t>& sources, const Pieces& pieces);

    // Removes the triangles that moving a level's vertices left without area.
    void RemoveDegenerateTriangles(ImportedMeshLevel& level);

    // Foliage (MeshFoliageLevels.cpp): adds levels that thin out the leaves, if the mesh has leaves. With `detect`, only if
    // they look like leaves rather than windows, tiles or other small parts. Returns whether the mesh was handled as foliage.
    bool GenerateFoliage(ImportedMesh& mesh, const Pieces& pieces, bool detect, std::size_t geometryByteLimit);
}
