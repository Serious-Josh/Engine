#include "Scene/LevelWarnings.h"

#include "Math/Matrix4.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <unordered_map>
#include <unordered_set>

namespace
{
    // A level's bounds as an upright box in the World, relative to nothing: positions are metres from the World's origin.
    struct Extent
    {
        std::size_t level = 0;
        double minimum[3]{};
        double maximum[3]{};
    };

    std::optional<Extent> ExtentOf(const CompositeWorld::Level& level, std::size_t index)
    {
        if(level.streaming.bounds.empty())
        {
            return std::nullopt;
        }

        const Matrix4 rotation = Matrix4::Rotation(level.placement.rotation);
        const double origin[3]{level.placement.position.x, level.placement.position.y, level.placement.position.z};
        Extent extent{index};
        std::fill(std::begin(extent.minimum), std::end(extent.minimum), std::numeric_limits<double>::infinity());
        std::fill(std::begin(extent.maximum), std::end(extent.maximum), -std::numeric_limits<double>::infinity());

        for(const LevelBounds& box : level.streaming.bounds)
        {
            for(int corner = 0; corner < 8; ++corner)
            {
                const float point[3]{(corner & 1) ? box.maximum.x : box.minimum.x, (corner & 2) ? box.maximum.y : box.minimum.y,
                    (corner & 4) ? box.maximum.z : box.minimum.z};

                for(int axis = 0; axis < 3; ++axis)
                {
                    const double value = origin[axis] + rotation.m[axis][0] * point[0] + rotation.m[axis][1] * point[1] +
                        rotation.m[axis][2] * point[2];
                    extent.minimum[axis] = (std::min)(extent.minimum[axis], value);
                    extent.maximum[axis] = (std::max)(extent.maximum[axis], value);
                }
            }
        }

        return extent;
    }

    bool SameSky(const EffectiveSceneEnvironment& left, const EffectiveSceneEnvironment& right)
    {
        return left.skyType == right.skyType && left.physicalSky == right.physicalSky &&
            left.environmentReference == right.environmentReference && left.weather == right.weather &&
            left.lightingSettings.environmentLuminanceScale == right.lightingSettings.environmentLuminanceScale &&
            left.lightingSettings.environmentRotationDegrees == right.lightingSettings.environmentRotationDegrees;
    }
}

float BoundsOverlap(const LevelBounds& part, const ScenePlacement& partPlacement, const LevelBounds& whole,
    const ScenePlacement& wholePlacement)
{
    // The share of a regular grid of points in one box that lies in the other: the boxes may be turned against each other.
    constexpr int Steps = 8;
    const Matrix4 toWorld = Matrix4::Rotation(partPlacement.rotation);
    const Matrix4 toWhole = Matrix4::Rotation(wholePlacement.rotation).Transpose();
    const Vector3 offset(static_cast<float>(partPlacement.position.x - wholePlacement.position.x),
        static_cast<float>(partPlacement.position.y - wholePlacement.position.y),
        static_cast<float>(partPlacement.position.z - wholePlacement.position.z));
    const auto turn = [](const Matrix4& matrix, const Vector3& point)
    {
        return Vector3(matrix.m[0][0] * point.x + matrix.m[0][1] * point.y + matrix.m[0][2] * point.z,
            matrix.m[1][0] * point.x + matrix.m[1][1] * point.y + matrix.m[1][2] * point.z,
            matrix.m[2][0] * point.x + matrix.m[2][1] * point.y + matrix.m[2][2] * point.z);
    };
    int inside = 0;

    for(int index = 0; index < Steps * Steps * Steps; ++index)
    {
        const auto along = [](float low, float high, int step)
        {
            return low + (high - low) * (static_cast<float>(step) + 0.5f) / Steps;
        };
        const Vector3 point(along(part.minimum.x, part.maximum.x, index % Steps), along(part.minimum.y, part.maximum.y, index / Steps % Steps),
            along(part.minimum.z, part.maximum.z, index / (Steps * Steps)));
        const Vector3 seen = turn(toWhole, turn(toWorld, point) + offset);
        inside += seen.x >= whole.minimum.x && seen.x <= whole.maximum.x && seen.y >= whole.minimum.y && seen.y <= whole.maximum.y &&
            seen.z >= whole.minimum.z && seen.z <= whole.maximum.z;
    }

    return static_cast<float>(inside) / (Steps * Steps * Steps);
}

std::vector<LevelWarning> FindLevelWarnings(const CompositeWorld& world, std::span<const LevelContents> contents,
    const LevelWarningLimits& limits)
{
    std::vector<LevelWarning> warnings;
    std::unordered_map<std::string_view, std::size_t> indices;
    const auto name = [&world](std::size_t index) -> const std::string& { return world.levels[index].name; };

    for(std::size_t index = 0; index < world.levels.size(); ++index)
    {
        indices.emplace(world.levels[index].id, index);
    }

    // Objects that must not unload with a level.
    if(world.mainCamera && world.mainCamera->levelID != world.worldID)
    {
        if(const auto owner = indices.find(world.mainCamera->levelID); owner != indices.end())
        {
            warnings.push_back({owner->second, "The Main Camera belongs to this level and goes when it unloads. Move it to the World."});
        }
    }

    std::unordered_set<std::string> named;

    for(const LevelContents& held : contents)
    {
        for(const LevelContents::Crossing& crossing : held.crossings)
        {
            named.insert(crossing.load.begin(), crossing.load.end());
            named.insert(crossing.unload.begin(), crossing.unload.end());
        }
    }

    const std::vector<bool> byDistance = LevelsStreamingByDistance(world, std::move(named));
    bool crossings = false;
    bool drives = false;

    for(std::size_t document = 0; document < contents.size(); ++document)
    {
        const LevelContents& held = contents[document];
        const std::optional<std::size_t> level = document == 0 ? std::nullopt : std::optional(document - 1);
        drives = drives || held.drivesCrossings;
        crossings = crossings || !held.crossings.empty();

        for(const std::string& source : held.streamingSources)
        {
            if(level)
            {
                warnings.push_back({level, std::format("The Streaming Source '{}' belongs to this level and goes when it unloads. Move it to the World.", source)});
            }
        }

        for(const LevelContents::Crossing& crossing : held.crossings)
        {
            const auto missing = [&indices](const std::string& id) { return !indices.contains(id); };

            if(crossing.load.empty() && crossing.unload.empty())
            {
                warnings.push_back({level, std::format("The Streaming Crossing '{}' names no Local Level.", crossing.name)});
            }

            if(std::ranges::any_of(crossing.load, missing) || std::ranges::any_of(crossing.unload, missing))
            {
                warnings.push_back({level, std::format("The Streaming Crossing '{}' names a level that is not in this World.", crossing.name)});
            }

            if(level && std::ranges::find(crossing.load, world.levels[*level].id) != crossing.load.end())
            {
                warnings.push_back({level, std::format("The Streaming Crossing '{}' is inside the level it loads.", crossing.name)});
            }
        }
    }

    if(crossings && !drives)
    {
        warnings.push_back({std::nullopt, "No enabled Streaming Source drives crossings, so the World's Streaming Crossings only react to the "
            "camera."});
    }

    if(!contents.empty() && (contents[0].meshObjects > limits.residentMeshObjects || contents[0].triangles > limits.residentTriangles))
    {
        warnings.push_back({std::nullopt, std::format("The World itself holds {} mesh objects with {:.1f} M triangles, which never unload. "
            "Move scenery to Local Levels.", contents[0].meshObjects, static_cast<double>(contents[0].triangles) / 1.0e6)});
    }

    // Crossings of levels that are not loaded are known by the levels they name, not by what they do with them.
    std::unordered_set<std::string_view> loadedBy;

    for(std::size_t document = 0; document < contents.size(); ++document)
    {
        for(const LevelContents::Crossing& crossing : contents[document].crossings)
        {
            loadedBy.insert(crossing.load.begin(), crossing.load.end());
        }
    }

    for(std::size_t index = 0; index < world.localSources.size(); ++index)
    {
        if(world.localSources[index].released && !world.loaded[index])
        {
            loadedBy.insert(world.localSources[index].released->crossingLevels.begin(), world.localSources[index].released->crossingLevels.end());
        }
    }

    for(std::size_t index = 0; index < world.levels.size(); ++index)
    {
        const CompositeWorld::Level& level = world.levels[index];
        const std::uint64_t triangles = index + 1 < contents.size() ? contents[index + 1].triangles : 0;

        if(level.entityCount > limits.levelObjects || triangles > limits.levelTriangles)
        {
            warnings.push_back({index, std::format("Large level: {} objects{}. Split it so that less loads at a time.", level.entityCount,
                triangles > 0 ? std::format(", {:.1f} M triangles", static_cast<double>(triangles) / 1.0e6) : std::string())});
        }

        if(level.streaming.bounds.empty() && level.entityCount > 0 && !level.streaming.alwaysLoaded)
        {
            warnings.push_back({index, "Its extent is not known yet, so it stays loaded. Load it once and save the World."});
        }

        const bool starts = !world.streaming.byDistance &&
            std::ranges::find(world.streaming.startLevels, level.id) != world.streaming.startLevels.end();

        if(!byDistance[index] && !starts && !level.streaming.alwaysLoaded && !level.streaming.alwaysActive && !loadedBy.contains(level.id))
        {
            warnings.push_back({index, "It does not load by distance and no Streaming Crossing found so far loads it: only a script can load it."});
        }
    }

    // Neighbours, found by a sweep along X: the number of levels may be large, the number at one place is not.
    std::vector<Extent> extents;

    for(std::size_t index = 0; index < world.levels.size(); ++index)
    {
        if(const std::optional<Extent> extent = ExtentOf(world.levels[index], index))
        {
            extents.push_back(*extent);
        }
    }

    std::ranges::sort(extents, {}, [](const Extent& extent) { return extent.minimum[0]; });
    constexpr double Touching = 1.0;

    for(std::size_t first = 0; first < extents.size(); ++first)
    {
        for(std::size_t second = first + 1; second < extents.size() && extents[second].minimum[0] <= extents[first].maximum[0] + Touching; ++second)
        {
            const bool near = extents[second].minimum[1] <= extents[first].maximum[1] + Touching &&
                extents[first].minimum[1] <= extents[second].maximum[1] + Touching &&
                extents[second].minimum[2] <= extents[first].maximum[2] + Touching &&
                extents[first].minimum[2] <= extents[second].maximum[2] + Touching;

            if(!near)
            {
                continue;
            }

            const std::size_t low = (std::min)(extents[first].level, extents[second].level);
            const std::size_t high = (std::max)(extents[first].level, extents[second].level);
            const CompositeWorld::Level& left = world.levels[low];
            const CompositeWorld::Level& right = world.levels[high];

            if(left.streaming.ownSky && right.streaming.ownSky && !SameSky(left.environment, right.environment))
            {
                warnings.push_back({low, std::format("It and '{}' touch and each show a sky of their own, so the sky changes at the border.", name(high))});
            }

            // An interior stands inside another level on purpose, and an always loaded level costs nothing more.
            const auto streams = [&](std::size_t index)
            {
                return byDistance[index] && !world.levels[index].streaming.alwaysLoaded && !world.levels[index].streaming.alwaysActive;
            };

            if(!streams(low) || !streams(high))
            {
                continue;
            }

            float overlap = 0.0f;

            for(const LevelBounds& a : left.streaming.bounds)
            {
                for(const LevelBounds& b : right.streaming.bounds)
                {
                    overlap = (std::max)({overlap, BoundsOverlap(a, left.placement, b, right.placement),
                        BoundsOverlap(b, right.placement, a, left.placement)});
                }
            }

            if(overlap > limits.overlap)
            {
                warnings.push_back({low, std::format("Its bounds and those of '{}' overlap by {:.0f}%, so the two load together.", name(high), overlap * 100.0f)});
            }
        }
    }

    return warnings;
}
