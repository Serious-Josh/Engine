#pragma once

#include "assets/ProjectAssetRegistry.h"

#include "Project/ProjectPaths.h"

#include <filesystem>
#include <vector>

enum class AssetAvailability
{
    Available,
    Missing,
    InvalidPath,
    Unreadable,
    NotRegistered
};

struct AssetResolution
{
    AssetAvailability status = AssetAvailability::NotRegistered;
    std::filesystem::path resolvedPath;
};

class ProjectAssetResolver
{
    public:
        static AssetResolution Resolve(
            const ProjectPaths& projectPaths,
            const ProjectAssetRegistry& registry,
            const AssetID& id);
        // Any thread: looks these files up on disk, so that a Resolve of their assets soon after does not wait for it. Reads
        // only file attributes and directory links.
        static void Warm(const std::filesystem::path& projectRoot, const std::vector<std::filesystem::path>& relativePaths);
        // C9 (W-20b): any thread: the path Resolve gives a file of the project (directory links resolved), for work done on
        // it ahead of a Resolve; empty when it cannot be resolved.
        static std::filesystem::path ResolveForWarm(const std::filesystem::path& projectRoot, const std::filesystem::path& relativePath);
};