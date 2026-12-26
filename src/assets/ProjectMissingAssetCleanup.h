#pragma once

#include "assets/AssetRecord.h"

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

class ProjectPaths;
class ProjectAssetRegistry;

// Assets in any folder follow-up F2: "Clean up missing assets". Only ever run on the user's confirmation (the Asset Browser's
// dialog); nothing calls it automatically.
//
// Candidates are (a) Missing records (their file is gone; D4 keeps them and every reference to them) and (b) stray .meta files
// whose asset file is gone (left behind by a rename or delete outside the Editor). Scenes are not offered: World membership
// refers to Local Levels by id, and scene discovery owns scene records.
//
// Run unregisters the chosen records and clears references to them the way project-load reconciliation did before D4: texture
// slots in .material files become empty, and in .scene files mesh and material references become empty and a removed
// material's (or removed mesh's) slot bindings are dropped. Every edited document is validated by its own parser and rewritten
// in its canonical form; a document that would not validate is left unchanged and reported (its references then point at an
// unregistered asset and resolve as unavailable, as a Missing one did). Files in `skipDocuments` (the open scene and the open
// World's Local Levels: they are held in memory) are not edited and are reported. Then it deletes the chosen stray .meta files.
//
// Before anything changes, every file it rewrites or deletes is copied to <project>/Cache/AssetMeta/cleanup-<time>/<same
// project-relative path>, with cleanup.log beside them. Undo: close the project, then copy that folder's files (not the log)
// back over the project.
namespace ProjectMissingAssetCleanup
{
    struct Candidates
    {
        // Missing records, by path.
        std::vector<AssetRecord> missing;
        // Project-relative .meta files whose asset file does not exist, by path.
        std::vector<std::filesystem::path> strayMeta;
    };

    // Walks the project (outside the folders the Engine generates). Reads no file contents.
    Candidates Find(const ProjectPaths& paths, const ProjectAssetRegistry& registry);

    struct Request
    {
        std::vector<AssetID> records;
        std::vector<std::filesystem::path> strayMeta;
    };

    struct Report
    {
        std::size_t registrationsRemoved = 0;
        std::size_t materialReferencesCleared = 0;
        std::size_t sceneReferencesCleared = 0;
        std::size_t metaDeleted = 0;
        // Project-relative paths of the documents and registry rewritten.
        std::vector<std::string> filesModified;
        // Everything left as it was, with the reason.
        std::vector<std::string> skipped;
        std::filesystem::path backupDirectory;
    };

    // Checks the request again against the disk (a record whose file came back, or a .meta whose asset reappeared, is skipped),
    // backs up, then commits the documents and the registry in one project transaction and deletes the .meta files. `registry`
    // is replaced only after the commit. False (with a reason) when nothing could be changed.
    bool Run(const ProjectPaths& paths, ProjectAssetRegistry& registry, const Request& request,
        const std::vector<std::filesystem::path>& skipDocuments, Report& report, std::string& error);
}
