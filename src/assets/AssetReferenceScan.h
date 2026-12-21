#pragma once

#include "assets/AssetID.h"
#include "assets/AssetRecord.h"

#include <set>
#include <string>
#include <string_view>

class ProjectAssetRegistry;

// Decal follow-up (cook rule): which assets of one type a cooked asset's source names, found generically from its text, so a
// packaged game carries every asset its cooked content can reach without the cook knowing the referring asset's format.
namespace AssetReferenceScan
{
    // Sources larger than this are not scanned (binary payloads and bakes never are; see ScansSource).
    inline constexpr std::size_t SourceLimit = 64ull * 1024 * 1024;

    // Whether a type's source is text that can name other assets (materials, scripts, scenes, decal materials and any later
    // text asset type). Binary payloads (textures, meshes, banks, bakes, voxels) are not.
    bool ScansSource(AssetType type);

    // The registered assets of `wanted` type that `source` names, either by asset reference ("asset:<id>") or by their
    // project-relative path (forward slashes, as scripts write it: 'Decals/Grime.decalmaterial'). Sorted by AssetID text.
    std::set<std::string> FindReferences(std::string_view source, const ProjectAssetRegistry& registry, AssetType wanted);
}
