#pragma once

#include "Scene/LevelStreamingSettings.h"
#include "assets/AssetID.h"
#include "assets/ProjectSceneMembership.h"

#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

class ProjectPaths;
class ProjectAssetRegistry;

// E2: changes that move authored entities between the documents of one World. Like ProjectSceneMembership they work on the saved files
// and commit every changed file in one transaction, or nothing.
//
// References. An entity names its parent by GUID; a subtree always moves whole, so that never crosses a level. The only reference to
// another level a scene file holds is a Streaming Crossing's Local Level (and the World's member list). Every file of the World, loaded
// or not, is searched for them when a level is split, so there is no index that could be out of date.
namespace ProjectLevelEditing
{
    // Where the meshes of entities reach, by entity GUID, in their level's own space. An entity that is missing counts as its pivot.
    using EntityBounds = std::map<std::string, LevelBounds, std::less<>>;

    // The files an operation replaced, to put them back.
    struct Undo
    {
        struct File
        {
            std::filesystem::path relativePath;
            // Empty: the operation created the file.
            std::optional<std::string> before;
            std::string after;
            // The created file's scene.
            std::optional<AssetID> created;
        };

        std::string description;
        std::vector<File> files;

        explicit operator bool() const noexcept
        {
            return !files.empty();
        }
    };

    struct Result
    {
        std::vector<AssetID> levels;
        std::size_t movedEntities = 0;
        std::size_t rewrittenReferences = 0;
        // What the author should look at (a crossing that now loads one part of what it loaded before, baked data to bake again).
        std::vector<std::string> notes;
        Undo undo;
    };

    // Moves entities with everything below them from one document of `world` to another (each a Local Level of it or the World itself),
    // as roots of the target. They stay where they are in the World. An entity whose ancestor moves too moves with it.
    // `bounds`: the source level's.
    bool MoveEntities(const ProjectPaths& paths, ProjectAssetRegistry& registry, const AssetID& world, const AssetID& source,
        const std::vector<std::string>& entities, const AssetID& target, const EntityBounds& bounds, Result& result, std::string& error);

    struct GridCell
    {
        int x = 0;
        int z = 0;

        auto operator<=>(const GridCell&) const = default;
    };

    // The cell, on the level's own X and Z axes, each root entity's pivot falls in, and how many entities each cell gets.
    GridCell CellOf(const Vector3& pivot, float cellSize) noexcept;
    std::map<GridCell, std::size_t> PreviewGrid(const SceneDocument& level, float cellSize);

    // Replaces one Local Level of `world` by one new Local Level for every occupied cell of a grid, each beside the original's file with
    // the original's placement, streaming settings and scene settings, and bounds around what it holds. The original leaves the World
    // and stays in the project as an unassigned Local Level.
    inline constexpr float MinimumCellSize = 1.0f;
    inline constexpr std::size_t MaximumCells = 1024;
    bool SplitIntoGrid(const ProjectPaths& paths, ProjectAssetRegistry& registry, const AssetID& world, const AssetID& level,
        float cellSize, const EntityBounds& bounds, Result& result, std::string& error);

    // Puts every file back as it was before the operation. Refused when one of them changed since. A file the operation created leaves
    // the project and is moved to `Cache/UndoneLevels`.
    bool Revert(const ProjectPaths& paths, ProjectAssetRegistry& registry, const Undo& undo, std::string& error);
}
