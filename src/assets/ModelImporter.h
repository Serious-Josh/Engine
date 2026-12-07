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
    static constexpr std::uint32_t kImportRevision = 6;

    // Which parser reads .fbx sources. Default is ufbx unless ENGINE_FBX_IMPORTER=assimp; every other format always uses
    // Assimp. Assimp stays selectable for .fbx as the reference of the ufbx parity check.
    enum class FBXParser { Default, UFBX, Assimp };

    // Default preserves source UVs and existing caller behavior. FlipV applies
    // v = 1 - v before tangent generation, including every node mesh occurrence.
    static std::vector<ImportedMesh> Load(const std::filesystem::path& path,
        MeshUVOrientation uvOrientation = MeshUVOrientation::PreserveSource,
        MeshImportUnits units = {}, FBXParser parser = FBXParser::Default);

    // FBX UnitScaleFactor is centimetres per source unit; the FBX default (one centimetre)
    // applies when the property is omitted. Other formats have no FileUnits contract.
    static double InspectFBXUnitScale(const std::filesystem::path& path, FBXParser parser = FBXParser::Default);

    // Same static import contract as Load(), with all node occurrences concatenated.
    // Throws std::runtime_error with file/node/mesh context on invalid geometry.
    // Optional service budget bounds Engine-owned conversion/flattening output.
    // The parsers' own allocations are external and remain an admission estimate.
    static ImportedMesh LoadFlattened(const std::filesystem::path& path,
        MeshUVOrientation uvOrientation = MeshUVOrientation::PreserveSource,
        size_t geometryByteLimit = (std::numeric_limits<size_t>::max)(), MeshImportUnits units = {},
        FBXParser parser = FBXParser::Default);
};
