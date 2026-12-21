#pragma once

#include "assets/AssetID.h"
#include "assets/MeshImportUnits.h"

#include <cstdint>
#include <filesystem>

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
    DecalMaterial
};

struct AssetRecord
{
    AssetID id;
    AssetType type;
    std::filesystem::path relativePath;
    MeshImportUnits meshImportUnits;
};

bool ValidateAssetRecord(const AssetRecord& record);
