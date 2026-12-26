#pragma once

#include "assets/AssetID.h"

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

class ProjectPaths;
class ProjectAssetRegistry;

// Assets in any folder (decisions D2, D3, D4, D7): builds the registry from the project's files and their .meta sidecars
// (assets/AssetMeta.h). Run at project open (reusing ProjectSceneAssets::ScanProject's walk) and, in the Editor, on a background
// thread after file changes (ProjectAssetWatcher).
//
// For every user asset file (not in the Engine's reserved folders; a mesh's level files are part of their mesh):
// - its .meta names a GUID: the record with that GUID follows the file (moved, or reconnected when it was Missing); a GUID the
//   registry does not know is registered from the .meta. Two files claiming one GUID (a file copied with its .meta): the one at
//   the record's path (else the first by path) keeps it, every other copy gets a fresh GUID and .meta.
// - no .meta: a record already at that path keeps its GUID and gets its .meta written (first open with this Engine: the
//   migration, additive only); else, D7, a Missing record of the same type whose last-known digest matches this file and no
//   other new file relinks to it; else it is registered as a new asset with a new GUID and .meta.
// Records whose file is gone stay registered, flagged Missing (D4), with their last-known digest. Scenes are registered by
// scene discovery (ProjectSceneAssets, in-file id); discovery only writes or repairs their .meta to match that id. Generated
// assets (probes, bakes, voxels) and FMOD banks are left alone.
namespace ProjectAssetDiscovery
{
    // Project-relative: copies of pre-existing sidecars a migration rewrote (inside the reserved Cache/ folder).
    inline constexpr const char* BeforeMetaDirectory = "Cache/AssetMeta/before-meta";

    struct Report
    {
        std::size_t scannedFiles = 0;
        std::size_t assetFiles = 0;
        std::size_t metaRead = 0;
        std::size_t metaWritten = 0;
        std::size_t metaRepaired = 0;
        std::size_t registered = 0;
        std::size_t moved = 0;
        std::size_t reconnected = 0;
        std::size_t relinked = 0;
        std::size_t newlyMissing = 0;
        std::size_t missing = 0;
        std::size_t duplicates = 0;
        // One line per relink, duplicate, replaced record or problem, for the open report.
        std::vector<std::string> lines;
        // Every .meta written (project-relative), so a migration can be listed and undone.
        std::vector<std::filesystem::path> writtenMeta;
        // Existing .meta files without a GUID (texture import sidecars) rewritten for the first time: each was copied first to
        // Cache/AssetMeta/before-meta/<same path> (project-relative paths of the originals).
        std::vector<std::filesystem::path> backedUpMeta;
        // Files registered under a new GUID in this run (not duplicate copies).
        std::vector<AssetID> registeredIDs;
        bool changed = false;
    };

    // Every regular file below the project root outside the reserved folders and the transaction folders, links not followed,
    // project-relative.
    std::vector<std::filesystem::path> WalkProject(const std::filesystem::path& root);

    // Applies discovery to `registry` (a candidate the caller owns) from `files` (project-relative, as WalkProject gives them).
    // Writes .meta files unless `dryRun`; never writes the registry. Fails only on an internal error.
    bool Compute(const ProjectPaths& paths, const std::vector<std::filesystem::path>& files, ProjectAssetRegistry& registry,
        Report& report, std::string& error, bool dryRun = false);

    // Compute, then saves the registry when it changed. `registry` is replaced only after a successful save.
    bool Run(const ProjectPaths& paths, const std::vector<std::filesystem::path>& files, ProjectAssetRegistry& registry,
        Report& report, std::string& error);
}
