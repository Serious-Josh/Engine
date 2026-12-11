#pragma once

#include "Renderer/MeshClusters.h"
#include "Renderer/MeshDisplacementAdjacency.h"
#include "Renderer/RayTracing/RayClusters.h"
#include "Renderer/Vertex.h"
#include "Math/Vector3.h"
#include "assets/MeshMetadata.h"
#include "assets/MeshWind.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

// How a vertex moves while its level turns into the next coarser one: towards `centre` (scale 0: a leaf that the next level
// lacks) or away from it (above 1: a leaf that grows in its place).
struct MeshLevelMorph
{
    float centre[3]{};
    float scale = 1.0f;

    bool operator==(const MeshLevelMorph&) const = default;
};

// A coarser level of detail of an ImportedMesh. Its submeshes index the mesh's own material slots; a submesh that has no
// triangles left at this level is absent.
struct ImportedMeshLevel
{
    std::vector<Vertex> vertices;
    std::vector<std::uint32_t> indices;

    // Like ImportedMesh::vertexColors.
    std::vector<std::uint32_t> vertexColors;
    // Like ImportedMesh::levelMorph.
    std::vector<MeshLevelMorph> levelMorph;
    // Like ImportedMesh::windStream.
    std::vector<std::uint32_t> windStream;
    std::vector<MeshSubmesh> submeshes;

    Vector3 boundsMin{};
    Vector3 boundsMax{};

    // The largest distance, in mesh units, between this level's surface and level 0's.
    float error = 0.0f;

    // Like ImportedMesh::silhouetteEdges and clusters.
    std::optional<std::vector<std::uint32_t>> silhouetteEdges;
    std::optional<MeshClusters> clusters;

    // Mega Geometry, only while it is on.
    std::shared_ptr<const RayClusters> rayClusters;
};

struct ImportedMesh
{
    // Level 0, the full-detail geometry. Everything but rendering (physics, AIR, audio, picking) uses only this level.
    std::vector<Vertex> vertices;

    std::vector<uint32_t> indices;

    // Vertex colours: one RGBA8 value per vertex (R in the low byte), as authored in sRGB-like display values, or empty for a
    // mesh without colours (every vertex reads as white).
    std::vector<std::uint32_t> vertexColors;

    // Foliage: one per vertex, or empty for a level that turns into the next one at once.
    std::vector<MeshLevelMorph> levelMorph;

    // Foliage wind: the mesh's wind (its import options), and one RGBA8 value per vertex describing how it bends (MeshWind.h),
    // or empty for a mesh that does not deform in the wind.
    MeshWindParameters wind;
    std::vector<std::uint32_t> windStream;
    // A Thread profile mesh: its spans' GPU records (Threads::PackWindSpan, 16 floats each), which the stream indexes.
    std::vector<float> threadWindSpans;

    MeshMetadata metadata;

    Vector3 boundsMin{};
    Vector3 boundsMax{};

    // Levels 1 and up, from finer to coarser, for rendering only.
    std::vector<ImportedMeshLevel> coarserLevels;

    // Mesh::CalculateSilhouetteEdges of this geometry, computed by the preparation job so the main-thread upload skips it
    // (mesh loading P2). Unset: the upload computes it.
    std::optional<std::vector<std::uint32_t>> silhouetteEdges;

    // BuildMeshClusters of this geometry, computed like silhouetteEdges. Unset: the upload computes it.
    std::optional<MeshClusters> clusters;

    // Mega Geometry, only while it is on.
    std::shared_ptr<const RayClusters> rayClusters;

    // Close-range displacement: level 0's welding, miter directions and opposite half-edges. Built on import and cooked;
    // empty (or not Matches) after anything that reorders the triangles, then the preparation job builds it again.
    MeshDisplacementAdjacency displacementAdjacency;
};
