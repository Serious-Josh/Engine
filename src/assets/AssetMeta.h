#pragma once

#include "assets/AssetRecord.h"

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

class ProjectAssetRegistry;

// Assets in any folder (decision D2): every user asset has a "<file>.meta" sidecar beside it holding its identity (GUID and
// type) and that asset's import settings, so the identity travels with the file when it is moved or copied outside the Editor.
// Assets.registry.json is a rebuildable cache/index of these files.
//
// Format (JSON object, read regardless of line endings, written with '\n'):
//   "format": "EngineAssetMeta", "formatVersion": 1, "guid": "<AssetID>", "type": "<registry type name>",
//   meshes:   "importUnits" (when not the default), "defaultMaterials" + "defaultMaterialsSource" (when present),
//             "defaultUVTransforms" (when present: [{"slot", "tiling"?, "offset"?}], UV tiling per mesh),
//   textures: the M-13 import settings ("schemaVersion", "compression", ... see TextureImportSettings.h), unchanged.
// Writes replace the file atomically (temporary file + rename) and keep every member they do not own, so the texture settings
// and the identity can be written independently. .meta files are ordinary (not hidden) files, so Explorer users see and move
// them with their assets; the Editor hides them in its listings.
//
// Engine-generated assets (probe batches and bakes, voxel data, FMOD banks) live in fixed folders and have no .meta.
namespace AssetMeta
{
    inline constexpr std::string_view Extension = ".meta";
    inline constexpr std::string_view FormatName = "EngineAssetMeta";
    inline constexpr int FormatVersion = 1;

    std::filesystem::path PathFor(const std::filesystem::path& asset);
    bool IsMetaFile(const std::filesystem::path& path);

    // True for the asset types that carry a .meta (user content).
    bool HasMeta(AssetType type);

    // The user asset type of a file by its extension (.material, .decalmaterial, .acousticmaterial, .scene, .as and the
    // supported import formats), or nothing. A mesh's coarser level file ("<stem>_LOD<n>") is reported as a mesh too; callers
    // that register files skip level files with IsMeshLevelFile.
    std::optional<AssetType> TypeForFile(const std::filesystem::path& path);

    // True when `path` is the coarser level of another mesh file in the same folder (ModelImporter::LevelFile naming:
    // "<stem>_LOD<n><ext>" with n >= 1 beside "<stem><ext>" or "<stem>_LOD0<ext>"). `exists` answers whether a sibling exists.
    bool IsMeshLevelFile(const std::filesystem::path& path, const std::function<bool(const std::filesystem::path&)>& exists);

    struct Identity
    {
        std::optional<AssetID> guid;
        std::optional<AssetType> type;
        bool hasImportUnits = false;
        MeshImportUnits importUnits;
        bool hasDefaultMaterials = false;
        std::vector<MeshDefaultMaterial> defaultMaterials;
        std::string defaultMaterialsSource;
        std::vector<MeshSlotUVTransform> defaultUVTransforms;
    };

    enum class ReadStatus
    {
        // The sidecar holds a GUID and type.
        Read,
        // No sidecar.
        Absent,
        // A sidecar without identity (an M-13 texture settings file written before D2): adopt it, keep its settings.
        NoIdentity,
        // Unreadable or malformed: treated as absent for identity, never overwritten blindly (its other members are lost
        // only when it is not JSON at all).
        Malformed
    };

    ReadStatus Read(const std::filesystem::path& asset, Identity& identity, std::string* error = nullptr);

    // Writes the record's identity (and, for meshes, its import units and default materials) into the asset's .meta, keeping
    // every other member. A texture sidecar without "schemaVersion" gets the M-13 default one, so TextureImport::Load accepts
    // it. Returns false (with a reason) when the file cannot be written.
    bool Write(const std::filesystem::path& asset, const AssetRecord& record, std::string* error = nullptr);

    // Deletes the asset's .meta (deletions). Best effort.
    void Remove(const std::filesystem::path& asset);

    // Called (any thread) with the path of every .meta about to be written or removed by the Engine, so the project file
    // watcher can suppress its own writes. Empty to clear.
    void SetWriteObserver(std::function<void(const std::filesystem::path&)> observer);

    // Registry hooks (AssetRegistrySerializer): LoadFromFile remembers what a registry file held; SaveToFile writes the .meta of
    // every record that is new or whose path, type or mesh settings changed since then (and whose file exists), so every
    // service that registers, moves or changes an asset writes its .meta with it. A registry file never loaded or saved in
    // this session writes no .meta (project open's discovery writes them).
    void NoteRegistryLoaded(const std::filesystem::path& registryPath, const ProjectAssetRegistry& registry);
    void SyncAfterRegistrySave(const std::filesystem::path& registryPath, const ProjectAssetRegistry& registry);
}
