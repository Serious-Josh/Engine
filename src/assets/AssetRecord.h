#pragma once

#include "assets/AssetID.h"
#include "assets/MeshImportUnits.h"
#include "assets/SurfaceUV.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

enum class AssetType : std::uint8_t
{
    Material,
    Mesh,
    Texture,
    Script,
    // Audio.1B: an FMOD Studio bank built by FMOD Studio into Content/Audio/Banks (never imported or converted).
    AudioBank,
    // M4: a reusable acoustic material, in AcousticMaterials/.
    AcousticMaterial,
    // M7: generated probes of one Probe Volume, in Content/Audio/Probes/.
    ProbeBatch,
    // M8.2: baked reflection layers of one Probe Volume, in Content/Audio/Probes/.
    BakedReflections,
    // M9.4: the baked pathing layer of one Probe Volume, in Content/Audio/Probes/.
    BakedPathing,
    // VX.4B: one baked voxel region and one scene voxel manifest, in Content/Voxels/.
    VoxelRegion,
    VoxelManifest,
    // W1.2: a World or Local Level .scene document, anywhere in the project; its AssetID is the document's id.
    Scene,
    // Decal phase P0: a decal material (.decalmaterial, DecalMaterialAsset.h), anywhere in the project.
    DecalMaterial,
    // Matter MP0: a substance (.substance, SubstanceAsset.h), anywhere in the project.
    Substance
};

// Asset editor tabs AE6: a mesh's default material for one of its slots (the slot's id, a material asset reference). New
// placements of the mesh copy these into the scene object's slot bindings; objects already placed keep theirs.
struct MeshDefaultMaterial
{
    std::string slot;
    std::string material;

    bool operator==(const MeshDefaultMaterial&) const = default;
};

struct AssetRecord
{
    AssetID id;
    AssetType type;
    std::filesystem::path relativePath;
    MeshImportUnits meshImportUnits;
    // Meshes only; empty for every other asset (and for meshes without defaults).
    std::vector<MeshDefaultMaterial> defaultMaterials;
    // The mesh source (its level files' sizes and write times) the slots above were read from. A placement whose mesh is
    // not loaded yet uses the defaults only while the source still matches (the slots cannot have changed).
    std::string defaultMaterialsSource;
    // Meshes only (UV tiling per mesh and object, U2): the default texture coordinate transform per material slot, which every
    // object of the mesh uses unless it overrides that slot (SurfaceUVComponent). Live, not copied at placement: changing it
    // changes every object that has no override. Empty for every other asset.
    std::vector<MeshSlotUVTransform> defaultUVTransforms;
    // Assets in any folder (D4): the asset's file is gone. The record (and every reference to it) is kept, at its last known
    // path, and reconnects when a file with this GUID's .meta (or, D7, its exact content) appears again.
    bool missing = false;
    // The SHA-256 (hex) of the file's content when it was last seen, when known; D7 relinks a Missing asset to a new file with
    // exactly this digest. Registry cache only.
    std::string digest;
};

bool ValidateAssetRecord(const AssetRecord& record);

// Assets in any folder (stage A): user content (materials, meshes, textures, decal and acoustic materials, scenes, scripts)
// may live in any project folder except the folders the Engine generates or owns: Cache/, .engine/, Content/Audio/Probes/ and
// Content/Voxels/. True when the project-relative path is one of those folders or lies inside one (case-insensitive, '/' or
// '\' separators). Creating, importing or moving user content into such a folder is refused.
bool IsReservedAssetFolder(const std::filesystem::path& relativePath);
