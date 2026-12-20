#pragma once

#include "Engine/LevelFiles.h"
#include "Scene/SceneDocument.h"
#include "Voxel/VoxelWorldBake.h"

#include <atomic>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

// One voxel bake for a whole World: regions lie on the World's grid, and each is baked from every level that reaches it. The levels are
// read from their saved files, so it does not matter which are loaded. The World is baked in parts that fit in memory, with the same
// result as all of it at once. Any thread.
namespace WorldVoxelBake
{
    struct Level
    {
        std::string name;
        std::filesystem::path relativePath;
        ScenePlacement placement;
    };

    struct World
    {
        LevelFiles::Project project;
        // The World's own objects, and its name for messages.
        std::shared_ptr<const SceneDocument> document;
        std::vector<Level> levels;
        // A part with more is halved, down to a single region: this is about half a GiB of geometry in memory.
        std::size_t partTriangles = 3'000'000;
    };

    // Bakes or reuses every region and stages the result, to be published with Voxel::PublishWorldBake. options.regionsTotal grows as the
    // World is worked through.
    std::expected<Voxel::PreparedWorldBake, Voxel::WorldBakeError> Prepare(const World& world, Voxel::AssetStore& store,
        const Voxel::WorldBakeOptions& options);

    // What such a bake would hold, without baking: compared with the published one, it tells which regions changed.
    std::expected<Voxel::WorldPlan, std::string> Plan(const World& world, const Voxel::BakeSettings& settings, std::size_t maximumRegions,
        const std::atomic<bool>* cancel);
}
