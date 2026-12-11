#pragma once

#include "assets/ImportedMesh.h"
#include "assets/MeshPreparationPolicy.h"
#include "assets/MeshImportUnits.h"
#include <optional>

#include <filesystem>
#include <vector>
#include <limits>

class ModelImporter
{
    public:
    // 4: .fbx read with ufbx; identical vertices welded before tangent generation (mesh loading P2b).
    // 5: vertex colours.
    // 6: triangles and vertices reordered for the vertex cache (meshoptimizer).
    // 7: authored levels of detail become ImportedMesh::coarserLevels instead of stacking on level 0.
    // 11: triangles ordered by cluster (OrderForMeshClusters).
    // 12: foliage wind stream (MeshWind).
    // 13: foliage wind kinds and strengths; Auto wind picks detected foliage (MeshWind::Resolve).
    static constexpr std::uint32_t kImportRevision = 13;

    // Which parser reads .fbx sources. Default is ufbx unless ENGINE_FBX_IMPORTER=assimp; every other format always uses
    // Assimp. Assimp stays selectable for .fbx as the reference of the ufbx parity check.
    enum class FBXParser { Default, UFBX, Assimp };

    // The files that hold a source's coarser levels: "name_LOD1.fbx" and up beside "name.fbx" or "name_LOD0.fbx", without
    // gaps. Entry i is level i + 1.
    static std::vector<std::filesystem::path> LevelFiles(const std::filesystem::path& path);
    static std::filesystem::path LevelFile(const std::filesystem::path& path, unsigned int level);

    // Identifies the content of LevelFiles, for cache keys. 0 without any.
    static std::uint64_t LevelFilesDigest(const std::filesystem::path& path);

    // Level 0's parts. Default preserves source UVs and existing caller behavior. FlipV applies
    // v = 1 - v before tangent generation, including every node mesh occurrence.
    static std::vector<ImportedMesh> Load(const std::filesystem::path& path,
        MeshUVOrientation uvOrientation = MeshUVOrientation::PreserveSource,
        MeshImportUnits units = {}, FBXParser parser = FBXParser::Default);

    // FBX UnitScaleFactor is centimetres per source unit; the FBX default (one centimetre)
    // applies when the property is omitted. Other formats have no FileUnits contract.
    static double InspectFBXUnitScale(const std::filesystem::path& path, FBXParser parser = FBXParser::Default);

    // Same static import contract as Load(), with all node occurrences concatenated, and with the authored levels of detail:
    // the children of an FBX LOD group, nodes whose names end in _LOD0, _LOD1, ..., and LevelFiles. Geometry outside any
    // of these belongs to every level.
    // Throws std::runtime_error with file/node/mesh context on invalid geometry.
    // Optional service budget bounds Engine-owned conversion/flattening output.
    // The parsers' own allocations are external and remain an admission estimate.
    static ImportedMesh LoadFlattened(const std::filesystem::path& path,
        MeshUVOrientation uvOrientation = MeshUVOrientation::PreserveSource,
        size_t geometryByteLimit = (std::numeric_limits<size_t>::max)(), MeshImportUnits units = {},
        FBXParser parser = FBXParser::Default);
};
