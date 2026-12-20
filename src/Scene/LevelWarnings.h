#pragma once

#include "Scene/CompositeWorld.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

// What is likely to go wrong when a World streams, for the World map.

// What a document of the World holds: index 0 the World's own objects, then its Local Levels. Levels that are not loaded have none.
struct LevelContents
{
    std::size_t meshObjects = 0;
    std::uint64_t triangles = 0;
    struct Crossing
    {
        std::string name;
        std::vector<std::string> load;
        std::vector<std::string> unload;
    };
    std::vector<std::string> streamingSources;
    std::vector<Crossing> crossings;
    bool drivesCrossings = false;
};

struct LevelWarning
{
    // The Local Level it is about; none: the World.
    std::optional<std::size_t> level;
    std::string text;

    bool operator==(const LevelWarning&) const = default;
};

// Above these a warning is given. They are guides, not limits.
struct LevelWarningLimits
{
    // World-owned geometry never unloads.
    std::size_t residentMeshObjects = 2'000;
    std::uint64_t residentTriangles = 5'000'000;
    std::size_t levelObjects = 20'000;
    std::uint64_t levelTriangles = 20'000'000;
    // The part of the smaller level's bounds that lies inside another's.
    float overlap = 0.25f;
};

std::vector<LevelWarning> FindLevelWarnings(const CompositeWorld& world, std::span<const LevelContents> contents,
    const LevelWarningLimits& limits = {});

// How much of `part` lies inside `whole` (0-1), each a level's bounds at its placement.
float BoundsOverlap(const LevelBounds& part, const ScenePlacement& partPlacement, const LevelBounds& whole,
    const ScenePlacement& wholePlacement);
