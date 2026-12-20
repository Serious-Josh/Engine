#include "assets/ProjectLevelEditing.h"

#include "Core/JobPool.h"
#include "Math/Matrix4.h"
#include "Project/ProjectPaths.h"
#include "Scene/SceneEnvironmentResolution.h"
#include "Scene/SceneHierarchyTransforms.h"
#include "Scene/SceneSerializer.h"
#include "assets/AssetReconciliationTransaction.h"
#include "assets/AssetRegistrySerializer.h"
#include "assets/ProjectAssetRegistry.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace
{
    namespace fs = std::filesystem;
    using namespace ProjectLevelEditing;
    using ProjectSceneMembership::DocumentChange;

    const fs::path RegistryFile = "Assets.registry.json";

    void Require(bool condition, const std::string& message)
    {
        if(!condition)
        {
            throw std::runtime_error(message);
        }
    }

    DocumentChange Read(const ProjectPaths& paths, const ProjectAssetRegistry& registry, const AssetID& id)
    {
        DocumentChange document;
        std::string error;
        Require(ProjectSceneMembership::ReadDocument(paths, registry, id, document, error), error);
        return document;
    }

    template<typename Operation>
    bool Run(std::string& error, Operation&& operation)
    {
        error.clear();

        try
        {
            operation();
            return true;
        }
        catch(const std::exception& exception)
        {
            error = exception.what();
            return false;
        }
    }

    // ------------------------------------------------------------------------------------------------------- placements

    // A rotation and a position in double precision: level placements reach far from the origin.
    struct Rigid
    {
        std::array<std::array<double, 3>, 3> rotation{};
        std::array<double, 3> position{};

        std::array<double, 3> Apply(const std::array<double, 3>& point) const
        {
            std::array<double, 3> result = position;

            for(std::size_t row = 0; row < 3; ++row)
            {
                for(std::size_t column = 0; column < 3; ++column)
                {
                    result[row] += rotation[row][column] * point[column];
                }
            }

            return result;
        }
    };

    std::array<double, 3> ToArray(const Vector3& value)
    {
        return {value.x, value.y, value.z};
    }

    Vector3 ToVector(const std::array<double, 3>& value)
    {
        return {static_cast<float>(value[0]), static_cast<float>(value[1]), static_cast<float>(value[2])};
    }

    // Rz * Ry * Rx, as Transform.
    std::array<std::array<double, 3>, 3> RotationOf(const Vector3& euler)
    {
        const double cx = std::cos(euler.x), sx = std::sin(euler.x);
        const double cy = std::cos(euler.y), sy = std::sin(euler.y);
        const double cz = std::cos(euler.z), sz = std::sin(euler.z);
        return {{{cz * cy, cz * sy * sx - sz * cx, cz * sy * cx + sz * sx},
            {sz * cy, sz * sy * sx + cz * cx, sz * sy * cx - cz * sx},
            {-sy, cy * sx, cy * cx}}};
    }

    Vector3 EulerOf(const std::array<std::array<double, 3>, 3>& rotation)
    {
        const double y = std::asin(std::clamp(-rotation[2][0], -1.0, 1.0));

        if(std::abs(std::cos(y)) > 1.0e-7)
        {
            return ToVector({std::atan2(rotation[2][1], rotation[2][2]), y, std::atan2(rotation[1][0], rotation[0][0])});
        }

        return ToVector({std::atan2(-rotation[1][2], rotation[1][1]), y, 0.0});
    }

    bool SameRotation(const ScenePlacement& left, const ScenePlacement& right)
    {
        return left.rotation.x == right.rotation.x && left.rotation.y == right.rotation.y && left.rotation.z == right.rotation.z;
    }

    // Takes a point of a level at `from` to the same place in the World as seen from a level at `to`.
    Rigid Between(const ScenePlacement& from, const ScenePlacement& to)
    {
        const auto source = RotationOf(from.rotation);
        const auto target = RotationOf(to.rotation);
        const std::array<double, 3> offset{from.position.x - to.position.x, from.position.y - to.position.y,
            from.position.z - to.position.z};
        Rigid result;

        for(std::size_t row = 0; row < 3; ++row)
        {
            for(std::size_t column = 0; column < 3; ++column)
            {
                result.position[row] += target[column][row] * offset[column];

                for(std::size_t inner = 0; inner < 3; ++inner)
                {
                    result.rotation[row][column] += target[inner][row] * source[inner][column];
                }
            }
        }

        // Equal rotations cancel exactly, not to within rounding.
        if(SameRotation(from, to))
        {
            result.rotation = {{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}}};
        }

        return result;
    }

    void Place(Transform& root, const ScenePlacement& from, const ScenePlacement& to, const Rigid& between)
    {
        if(from == to)
        {
            return;
        }

        root.position = ToVector(between.Apply(ToArray(root.position)));

        if(!SameRotation(from, to))
        {
            const auto local = RotationOf(root.rotation);
            std::array<std::array<double, 3>, 3> rotation{};

            for(std::size_t row = 0; row < 3; ++row)
            {
                for(std::size_t column = 0; column < 3; ++column)
                {
                    for(std::size_t inner = 0; inner < 3; ++inner)
                    {
                        rotation[row][column] += between.rotation[row][inner] * local[inner][column];
                    }
                }
            }

            root.rotation = EulerOf(rotation);
        }
    }

    // ----------------------------------------------------------------------------------------------------------- bounds

    void Include(std::optional<LevelBounds>& bounds, const Vector3& point)
    {
        if(!bounds)
        {
            bounds = LevelBounds{point, point};
            return;
        }

        bounds->minimum = {(std::min)(bounds->minimum.x, point.x), (std::min)(bounds->minimum.y, point.y), (std::min)(bounds->minimum.z, point.z)};
        bounds->maximum = {(std::max)(bounds->maximum.x, point.x), (std::max)(bounds->maximum.y, point.y), (std::max)(bounds->maximum.z, point.z)};
    }

    void Include(std::optional<LevelBounds>& bounds, const LevelBounds& added)
    {
        Include(bounds, added.minimum);
        Include(bounds, added.maximum);
    }

    float DistanceSquared(const LevelBounds& bounds, const Vector3& point)
    {
        const float x = (std::max)({bounds.minimum.x - point.x, point.x - bounds.maximum.x, 0.0f});
        const float y = (std::max)({bounds.minimum.y - point.y, point.y - bounds.maximum.y, 0.0f});
        const float z = (std::max)({bounds.minimum.z - point.z, point.z - bounds.maximum.z, 0.0f});
        return x * x + y * y + z * z;
    }

    LevelBounds Transformed(const LevelBounds& bounds, const Rigid& between)
    {
        std::optional<LevelBounds> result;

        for(int corner = 0; corner < 8; ++corner)
        {
            Include(result, ToVector(between.Apply({(corner & 1) ? bounds.maximum.x : bounds.minimum.x,
                (corner & 2) ? bounds.maximum.y : bounds.minimum.y, (corner & 4) ? bounds.maximum.z : bounds.minimum.z})));
        }

        return *result;
    }

    // ---------------------------------------------------------------------------------------------------------- hierarchy

    // Per object, the index of its root ancestor.
    std::vector<std::size_t> RootsOf(const SceneDocument& document)
    {
        std::unordered_map<std::string_view, std::size_t> indices;

        for(std::size_t index = 0; index < document.objects.size(); ++index)
        {
            indices.emplace(document.objects[index].id, index);
        }

        std::vector<std::size_t> roots(document.objects.size());

        for(std::size_t index = 0; index < roots.size(); ++index)
        {
            std::size_t root = index;

            while(!document.objects[root].parentID.empty())
            {
                const auto parent = indices.find(document.objects[root].parentID);
                Require(parent != indices.end(), "Entity '" + document.objects[root].name + "' has a parent outside its level.");
                root = parent->second;
            }

            roots[index] = root;
        }

        return roots;
    }

    // Every entity's matrix in its level's own space.
    std::unordered_map<std::string, Matrix4> ModelsOf(const SceneDocument& document)
    {
        std::unordered_map<std::string_view, const SceneObjectDocument*> objects;

        for(const SceneObjectDocument& object : document.objects)
        {
            objects.emplace(object.id, &object);
        }

        std::unordered_map<std::string, Matrix4> models;

        for(const SceneObjectDocument& object : document.objects)
        {
            Matrix4 model = object.transform.GetModelMatrix();

            for(auto parent = objects.find(object.parentID); parent != objects.end(); parent = objects.find(parent->second->parentID))
            {
                model = parent->second->transform.GetModelMatrix() * model;
            }

            models.emplace(object.id, model);
        }

        return models;
    }

    Vector3 PivotOf(const Matrix4& model)
    {
        return {model.m[0][3], model.m[1][3], model.m[2][3]};
    }

    LevelBounds BoundsOf(const EntityBounds& bounds, const std::unordered_map<std::string, Matrix4>& models, const std::string& id)
    {
        const auto known = bounds.find(id);
        const Vector3 pivot = PivotOf(models.at(id));
        return known != bounds.end() ? known->second : LevelBounds{pivot, pivot};
    }

    SceneMembership* MemberOf(SceneDocument& world, const std::string& level)
    {
        const auto member = std::find_if(world.members.begin(), world.members.end(), [&level](const SceneMembership& candidate)
        {
            return candidate.level == level;
        });
        return member == world.members.end() ? nullptr : &*member;
    }

    // The Local Levels of `world`, but `skipped`, whose file holds `text`.
    std::vector<AssetID> LevelsHolding(const ProjectPaths& paths, const ProjectAssetRegistry& registry, const SceneDocument& world,
        const std::string& skipped, const std::string& text)
    {
        std::vector<AssetID> ids;

        for(const SceneMembership& member : world.members)
        {
            if(member.level != skipped)
            {
                ids.push_back(*AssetID::Parse(member.level));
            }
        }

        std::vector<char> holds(ids.size(), 0);
        std::vector<std::string> failures(ids.size());
        AssetReconciliationTransaction::Reader reader(paths);
        JobPool::Pool::Shared().ParallelFor(ids.size(), 4, [&](std::size_t begin, std::size_t end)
        {
            for(std::size_t index = begin; index < end; ++index)
            {
                const AssetRecord* record = registry.Find(ids[index]);
                std::string bytes;

                if(!record)
                {
                    failures[index] = "Local Level " + ids[index].ToString() + " is not a registered scene.";
                }
                else if(reader.Read(record->relativePath, bytes, failures[index]))
                {
                    holds[index] = bytes.find(text) != std::string::npos;
                }
                else if(failures[index].empty())
                {
                    failures[index] = "a file could not be read.";
                }
            }
        });
        std::vector<AssetID> found;

        for(std::size_t index = 0; index < ids.size(); ++index)
        {
            Require(failures[index].empty(), "Cannot look for references to the level: " + failures[index]);

            if(holds[index])
            {
                found.push_back(ids[index]);
            }
        }

        return found;
    }

    bool HasBakedData(const SceneDocument& document, const std::vector<const SceneObjectDocument*>& objects)
    {
        return (document.voxelBake && !document.voxelBake->manifestReference.empty()) ||
            std::any_of(objects.begin(), objects.end(), [](const SceneObjectDocument* object)
            {
                return object->probeVolume && (!object->probeVolume->probeBatch.empty() || !object->probeVolume->bakedReflections.empty() ||
                    !object->probeVolume->bakedPathing.empty());
            });
    }

    // Commits the changes and keeps what is needed to put the files back.
    void Commit(const ProjectPaths& paths, ProjectAssetRegistry& registry, std::vector<DocumentChange>& changes, std::string description,
        Result& result)
    {
        ProjectSceneMembership::Result committed;
        std::vector<std::string> written;
        std::string error;
        Require(ProjectSceneMembership::CommitDocuments(paths, registry, changes, written, committed, error), error);
        result.undo.description = std::move(description);

        for(std::size_t index = 0; index < changes.size(); ++index)
        {
            DocumentChange& change = changes[index];
            result.undo.files.push_back({change.relativePath, std::move(change.expectedOriginal), std::move(written[index]),
                change.create ? AssetID::Parse(change.document.id) : std::nullopt});
        }
    }

    std::string Plural(std::size_t count, const char* one, const char* many)
    {
        return std::to_string(count) + ' ' + (count == 1 ? one : many);
    }
}

namespace ProjectLevelEditing
{
bool MoveEntities(const ProjectPaths& paths, ProjectAssetRegistry& registry, const AssetID& worldID, const AssetID& sourceID,
    const std::vector<std::string>& entities, const AssetID& targetID, const EntityBounds& bounds, Result& result, std::string& error)
{
    result = {};
    return Run(error, [&]
    {
        Require(!entities.empty(), "No objects are selected.");
        Require(!(sourceID == targetID), "The objects are already in that level.");
        DocumentChange world = Read(paths, registry, worldID);
        Require(world.document.kind == SceneKind::World, "'" + world.document.name + "' is not a World.");
        const bool fromWorld = sourceID == worldID;
        const bool toWorld = targetID == worldID;
        DocumentChange sourceLevel;
        DocumentChange targetLevel;

        if(!fromWorld)
        {
            sourceLevel = Read(paths, registry, sourceID);
        }

        if(!toWorld)
        {
            targetLevel = Read(paths, registry, targetID);
        }

        SceneDocument& source = fromWorld ? world.document : sourceLevel.document;
        SceneDocument& target = toWorld ? world.document : targetLevel.document;
        SceneMembership* sourceMember = fromWorld ? nullptr : MemberOf(world.document, source.id);
        SceneMembership* targetMember = toWorld ? nullptr : MemberOf(world.document, target.id);
        Require(fromWorld || (sourceMember && source.owningWorld == world.document.id), "'" + source.name + "' is not a level of this World.");
        Require(toWorld || (targetMember && target.owningWorld == world.document.id), "'" + target.name + "' is not a level of this World.");

        // What moves: the chosen entities and everything below them. The topmost ones become roots.
        const std::unordered_set<std::string_view> chosen(entities.begin(), entities.end());
        std::unordered_map<std::string_view, std::size_t> indices;

        for(std::size_t index = 0; index < source.objects.size(); ++index)
        {
            indices.emplace(source.objects[index].id, index);
        }

        for(const std::string& entity : entities)
        {
            Require(indices.contains(entity), "A selected object is not in '" + source.name + "' any more. Save the World and try again.");
        }

        RootsOf(source); // Every parent exists.
        std::vector<char> moves(source.objects.size(), 0);
        std::vector<char> topmost(source.objects.size(), 0);

        for(std::size_t index = 0; index < source.objects.size(); ++index)
        {
            bool first = true;

            for(std::size_t ancestor = index;; first = false)
            {
                if(chosen.contains(source.objects[ancestor].id))
                {
                    moves[index] = 1;
                    topmost[index] = first;

                    if(!first)
                    {
                        break;
                    }
                }

                if(source.objects[ancestor].parentID.empty())
                {
                    break;
                }

                ancestor = indices.at(source.objects[ancestor].parentID);
            }
        }

        const auto models = ModelsOf(source);
        const ScenePlacement from = sourceMember ? sourceMember->placement : ScenePlacement{};
        const ScenePlacement to = targetMember ? targetMember->placement : ScenePlacement{};
        const Rigid between = Between(from, to);
        std::unordered_set<std::string> taken;

        for(const SceneObjectDocument& object : target.objects)
        {
            taken.insert(object.id);
        }

        const bool targetWasEmpty = target.objects.empty();
        std::unordered_map<std::string, std::string> renamed;
        std::optional<LevelBounds> movedBounds;
        std::optional<LevelBounds> keptBounds;
        bool keptBoundsKnown = true;
        std::vector<SceneObjectDocument> moved;
        std::vector<SceneObjectDocument> kept;

        for(std::size_t index = 0; index < source.objects.size(); ++index)
        {
            SceneObjectDocument& object = source.objects[index];

            if(!moves[index])
            {
                Include(keptBounds, BoundsOf(bounds, models, object.id));
                keptBoundsKnown = keptBoundsKnown && (object.meshReference.empty() || bounds.contains(object.id));
                kept.push_back(std::move(object));
                continue;
            }

            Include(movedBounds, Transformed(BoundsOf(bounds, models, object.id), between));

            if(topmost[index])
            {
                if(!object.parentID.empty())
                {
                    std::string reason;
                    Require(SceneHierarchy::TryDecomposeLocalTransform(models.at(object.id), object.transform, &reason),
                        "'" + object.name + "' cannot leave its parent without changing shape: " + reason);
                    object.parentID.clear();
                }

                Place(object.transform, from, to, between);
            }

            // An id is unique only inside its level.
            if(taken.contains(object.id))
            {
                const auto id = AssetID::Generate();
                Require(id.has_value(), "Cannot generate an object identity.");
                renamed.emplace(object.id, id->ToString());
                object.id = id->ToString();
            }

            moved.push_back(std::move(object));
        }

        for(SceneObjectDocument& object : moved)
        {
            if(const auto parent = renamed.find(object.parentID); parent != renamed.end())
            {
                object.parentID = parent->second;
                ++result.rewrittenReferences;
            }

            if(object.streamingCrossing && std::ranges::find(object.streamingCrossing->load, target.id) != object.streamingCrossing->load.end())
            {
                result.notes.push_back("'" + object.name + "' is a Streaming Crossing for '" + target.name +
                    "' and is now inside it, so it can no longer load it.");
            }
        }

        std::vector<const SceneObjectDocument*> movedPointers;

        for(const SceneObjectDocument& object : moved)
        {
            movedPointers.push_back(&object);
        }

        if(HasBakedData(source, movedPointers))
        {
            result.notes.push_back("Baked sound or voxel data of '" + source.name + "' no longer matches; bake it again.");
        }

        result.movedEntities = moved.size();
        source.objects = std::move(kept);
        target.objects.insert(target.objects.end(), std::make_move_iterator(moved.begin()), std::make_move_iterator(moved.end()));

        if(sourceMember && !sourceMember->streaming.authoredBounds && keptBoundsKnown && keptBounds)
        {
            sourceMember->streaming.bounds = {*keptBounds};
        }

        // A level whose extent was never computed gets it when it is next loaded.
        if(targetMember && !targetMember->streaming.authoredBounds && (targetWasEmpty || !targetMember->streaming.bounds.empty()))
        {
            for(const LevelBounds& existing : targetMember->streaming.bounds)
            {
                if(!targetWasEmpty)
                {
                    Include(movedBounds, existing);
                }
            }

            targetMember->streaming.bounds = {*movedBounds};
        }
        else if(targetMember && targetMember->streaming.authoredBounds)
        {
            const bool inside = std::any_of(targetMember->streaming.bounds.begin(), targetMember->streaming.bounds.end(),
                [&movedBounds](const LevelBounds& box)
                {
                    return DistanceSquared(box, movedBounds->minimum) == 0.0f && DistanceSquared(box, movedBounds->maximum) == 0.0f;
                });

            if(!inside)
            {
                result.notes.push_back("The moved objects reach outside the bounds set by hand for '" + target.name + "'.");
            }
        }

        result.levels = {targetID};
        const std::string description = "Move " + Plural(result.movedEntities, "object", "objects") + " from '" + source.name + "' to '" +
            target.name + "'";
        std::vector<DocumentChange> changes;
        changes.push_back(std::move(world));

        if(!fromWorld)
        {
            changes.push_back(std::move(sourceLevel));
        }

        if(!toWorld)
        {
            changes.push_back(std::move(targetLevel));
        }

        Commit(paths, registry, changes, description, result);
    });
}

GridCell CellOf(const Vector3& pivot, float cellSize) noexcept
{
    constexpr float Limit = 1.0e9f;
    return {static_cast<int>(std::clamp(std::floor(pivot.x / cellSize), -Limit, Limit)),
        static_cast<int>(std::clamp(std::floor(pivot.z / cellSize), -Limit, Limit))};
}

std::map<GridCell, std::size_t> PreviewGrid(const SceneDocument& level, float cellSize)
{
    std::map<GridCell, std::size_t> cells;

    if(!(cellSize >= MinimumCellSize) || !std::isfinite(cellSize))
    {
        return cells;
    }

    const std::vector<std::size_t> roots = RootsOf(level);

    for(const std::size_t root : roots)
    {
        ++cells[CellOf(level.objects[root].transform.position, cellSize)];
    }

    return cells;
}

bool SplitIntoGrid(const ProjectPaths& paths, ProjectAssetRegistry& registry, const AssetID& worldID, const AssetID& levelID,
    float cellSize, const EntityBounds& bounds, Result& result, std::string& error)
{
    result = {};
    return Run(error, [&]
    {
        Require(std::isfinite(cellSize) && cellSize >= MinimumCellSize, "The cell size must be at least 1 m.");
        DocumentChange world = Read(paths, registry, worldID);
        DocumentChange level = Read(paths, registry, levelID);
        Require(world.document.kind == SceneKind::World, "'" + world.document.name + "' is not a World.");
        const SceneMembership* member = MemberOf(world.document, level.document.id);
        Require(member && level.document.owningWorld == world.document.id, "'" + level.document.name + "' is not a level of this World.");
        const SceneMembership original = *member;
        const std::map<GridCell, std::size_t> cells = PreviewGrid(level.document, cellSize);
        Require(cells.size() > 1, "'" + level.document.name + "' fits in one cell of this size; choose a smaller one.");
        Require(cells.size() <= MaximumCells, "This would create " + std::to_string(cells.size()) + " levels; choose a larger cell size.");

        struct Part
        {
            DocumentChange change;
            SceneMembership member;
            std::optional<LevelBounds> bounds;
        };

        const std::vector<std::size_t> roots = RootsOf(level.document);
        const auto models = ModelsOf(level.document);
        std::map<GridCell, Part> parts;
        std::vector<const SceneObjectDocument*> all;
        const fs::path folder = level.relativePath.parent_path();
        const std::u8string stem = level.relativePath.stem().u8string();

        for(const auto& [cell, count] : cells)
        {
            Part part;
            const auto id = AssetID::Generate();
            Require(id.has_value(), "Cannot generate a level identity.");
            const std::string coordinates = std::to_string(cell.x) + "_" + std::to_string(cell.z);
            // The scene's own settings without its objects.
            part.change.document = level.document;
            part.change.document.objects.clear();
            part.change.document.objects.reserve(count);
            part.change.document.id = id->ToString();
            part.change.document.name = level.document.name + " " + std::to_string(cell.x) + "," + std::to_string(cell.z);

            if(part.change.document.voxelBake)
            {
                part.change.document.voxelBake->manifestReference.clear();
            }

            part.change.relativePath = folder / fs::path(stem + u8"_" + std::u8string(coordinates.begin(), coordinates.end()) + u8".scene");
            part.change.create = true;
            part.member = original;
            part.member.level = part.change.document.id;
            part.member.streaming.authoredBounds = false;
            part.member.streaming.proxy = {};
            result.levels.push_back(*id);
            parts.emplace(cell, std::move(part));
        }

        for(std::size_t index = 0; index < level.document.objects.size(); ++index)
        {
            const SceneObjectDocument& object = level.document.objects[index];
            Part& part = parts.at(CellOf(level.document.objects[roots[index]].transform.position, cellSize));
            Include(part.bounds, BoundsOf(bounds, models, object.id));
            part.change.document.objects.push_back(object);
            all.push_back(&object);
        }

        if(HasBakedData(level.document, all))
        {
            result.notes.push_back("Baked sound or voxel data of '" + level.document.name + "' no longer matches; bake the new levels.");
        }

        // Whatever named the level names all its parts instead.
        std::vector<DocumentChange> referencing;
        const auto replace = [&](std::vector<std::string>& levels)
        {
            const auto found = std::ranges::find(levels, level.document.id);

            if(found == levels.end())
            {
                return false;
            }

            std::vector<std::string> ids;

            for(const auto& [cell, part] : parts)
            {
                ids.push_back(part.change.document.id);
            }

            levels.insert(levels.erase(found), ids.begin(), ids.end());
            return true;
        };
        const auto retarget = [&](SceneDocument& document)
        {
            std::size_t changed = 0;

            for(SceneObjectDocument& object : document.objects)
            {
                if(object.streamingCrossing && (replace(object.streamingCrossing->load) || replace(object.streamingCrossing->unload)))
                {
                    result.notes.push_back("The Streaming Crossing '" + object.name + "' in '" + document.name + "' now names all " +
                        Plural(parts.size(), "part", "parts") + ".");
                    ++changed;
                }
            }

            result.rewrittenReferences += changed;
            return changed > 0;
        };

        retarget(world.document);
        replace(world.document.levelStreaming.startLevels);

        for(const AssetID& holder : LevelsHolding(paths, registry, world.document, level.document.id, level.document.id))
        {
            DocumentChange document = Read(paths, registry, holder);

            if(retarget(document.document))
            {
                referencing.push_back(std::move(document));
            }
        }

        for(auto& [cell, part] : parts)
        {
            retarget(part.change.document);
        }

        result.movedEntities = level.document.objects.size();

        // The original keeps the look it had in the World, as when it is taken out by hand.
        const EffectiveSceneEnvironment effective = ResolveSceneEnvironment(level.document, &world.document);
        level.document.owningWorld.clear();
        StoreEnvironment(level.document, effective);
        level.document.environmentOverrides = SceneEnvironmentOverrides{};

        // The parts take the original's place in the member list.
        std::vector<SceneMembership> members;

        for(SceneMembership& existing : world.document.members)
        {
            if(existing.level != level.document.id)
            {
                members.push_back(std::move(existing));
                continue;
            }

            for(auto& [cell, part] : parts)
            {
                part.member.streaming.bounds = {*part.bounds};
                members.push_back(part.member);
            }
        }

        world.document.members = std::move(members);
        const std::string description = "Split '" + level.document.name + "' into " + Plural(parts.size(), "level", "levels");
        std::vector<DocumentChange> changes;
        changes.push_back(std::move(world));
        changes.push_back(std::move(level));
        std::move(referencing.begin(), referencing.end(), std::back_inserter(changes));

        for(auto& [cell, part] : parts)
        {
            changes.push_back(std::move(part.change));
        }

        Commit(paths, registry, changes, description, result);
    });
}

bool Revert(const ProjectPaths& paths, ProjectAssetRegistry& registry, const Undo& undo, std::string& error)
{
    return Run(error, [&]
    {
        Require(static_cast<bool>(undo), "There is nothing to undo.");
        ProjectAssetRegistry candidate = registry;
        std::vector<AssetReconciliationTransaction::Replacement> replacements;
        std::vector<std::pair<fs::path, std::string>> created;

        for(const Undo::File& file : undo.files)
        {
            if(file.before)
            {
                replacements.push_back({file.relativePath, *file.before, file.after});
                continue;
            }

            // Until the file is out of the project it is a level without a World, so a stop in between leaves nothing inconsistent.
            SceneDocument document;
            std::string bytes;
            std::string reason;
            Require(ParseSceneDocument(file.after, document, &reason), reason);
            document.owningWorld.clear();
            Require(SerializeSceneDocument(document, bytes, &reason), reason);
            replacements.push_back({file.relativePath, std::move(bytes), file.after});
            created.emplace_back(file.relativePath, document.id);
            Require(file.created && candidate.Unregister(*file.created), "A level the operation created is no longer in the project.");
        }

        if(!created.empty())
        {
            std::string registryBytes;
            std::string reason;
            Require(AssetReconciliationTransaction::ReadExisting(paths, RegistryFile, registryBytes, reason),
                "Cannot read the asset registry: " + reason);
            replacements.push_back({RegistryFile, AssetRegistrySerializer::ToBytes(candidate), registryBytes});
        }

        std::string reason;
        Require(AssetReconciliationTransaction::Commit(paths, replacements, reason),
            "The files changed since, so this cannot be undone: " + reason);
        registry = std::move(candidate);

        const fs::path aside = paths.GetRoot() / "Cache" / "UndoneLevels";
        std::error_code status;
        fs::create_directories(aside, status);

        for(const auto& [relativePath, id] : created)
        {
            fs::rename(paths.GetRoot() / relativePath, aside / fs::path(relativePath.stem().u8string() + u8"-" +
                std::u8string(id.begin(), id.end()) + u8".scene.undone"), status);
            Require(!status, "Undone, but " + relativePath.generic_string() + " could not be moved out of the project; it is now a level "
                "without a World.");
        }
    });
}
}
