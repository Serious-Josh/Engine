#include "Scene/CompositeWorld.h"

#include "Scene/LightComponent.h"
#include "Scene/SceneDocumentAdapter.h"
#include "Scene/SceneHierarchy.h"

#include <algorithm>
#include <unordered_set>

namespace
{
    bool Fail(std::string& error, std::string message)
    {
        error = std::move(message);
        return false;
    }

    std::string Describe(const CompositeWorldSource& source)
    {
        return "'" + source.document.name + "' (" + source.relativePath.generic_string() + ")";
    }

    std::size_t CountLights(const SceneDocument& document)
    {
        std::size_t count = 0;

        for(const auto& object : document.objects)
        {
            if(object.light)
            {
                ++count;
            }
        }

        return count;
    }

    // Appends one level's entities with namespaced ids. Parents must resolve inside the same document: a parent id that is not one
    // of the level's own entities is an unsupported cross-level reference (architecture §4.2). Document validation already
    // requires parents in the same document; this keeps the composite safe, with a specific message, if that rule ever loosens.
    bool AppendLevelEntities(CompositeWorld& composite, const CompositeWorldSource& source, CompositeWorld::EntityKind kind,
        const std::string& rootID, std::string& error)
    {
        std::unordered_set<std::string> ownIDs;

        for(const auto& object : source.document.objects)
        {
            ownIDs.insert(object.id);
        }

        for(const auto& object : source.document.objects)
        {
            SceneObjectDocument entity = object;
            entity.id = CompositeWorld::RuntimeID(source.document.id, object.id);

            if(!object.parentID.empty())
            {
                if(!ownIDs.contains(object.parentID))
                {
                    return Fail(error, "Entity '" + object.name + "' (" + object.id + ") in " + Describe(source) + " has parent '" +
                        object.parentID + "', which is not an entity of the same level; cross-level parenting is not supported.");
                }

                entity.parentID = CompositeWorld::RuntimeID(source.document.id, object.parentID);
            }
            else
            {
                entity.parentID = rootID;
                // A Local Level root parented to its placement node is still a root of its Local Level (physics root rule).
                entity.parentIsLevelNode = !rootID.empty();
            }

            composite.document.objects.push_back(std::move(entity));
            composite.entities.push_back({kind, source.document.id, object.id});
        }

        return true;
    }

    // B1: the first enabled Directional Light in composite order is the sun; the other enabled ones are disabled in the copy.
    // Main Cameras: the first keeps the designation.
    void ApplyFrameWidePolicies(CompositeWorld& composite)
    {
        std::unordered_map<std::string_view, const CompositeWorldSource::Summary*> released;

        for(std::size_t index = 0; index < composite.levels.size(); ++index)
        {
            if(composite.localSources[index].released)
            {
                released.emplace(composite.levels[index].id, &*composite.localSources[index].released);
            }
        }

        for(std::size_t index = 0; index < composite.document.objects.size(); ++index)
        {
            auto& object = composite.document.objects[index];
            const auto& entity = composite.entities[index];
            const CompositeWorld::LightReference reference{entity.levelID, entity.originalID};
            const auto summary = entity.kind == CompositeWorld::EntityKind::LevelRoot ? released.find(entity.levelID) : released.end();

            if(summary != released.end())
            {
                for(const std::string& light : summary->second->directionalLights)
                {
                    if(!composite.sun)
                    {
                        composite.sun = CompositeWorld::LightReference{entity.levelID, light};
                    }
                    else
                    {
                        composite.suppressedDirectionalLights.push_back({entity.levelID, light});
                    }
                }

                for(const std::string& camera : summary->second->mainCameras)
                {
                    if(!composite.mainCamera)
                    {
                        composite.mainCamera = CompositeWorld::LightReference{entity.levelID, camera};
                    }
                    else
                    {
                        composite.suppressedMainCameras.push_back({entity.levelID, camera});
                    }
                }

                continue;
            }

            const bool enabledDirectional = object.light && object.light->enabled && object.light->type == LightType::Directional;

            if(enabledDirectional && !composite.sun)
            {
                composite.sun = reference;
            }
            else if(enabledDirectional)
            {
                object.light->enabled = false;
                composite.suppressedDirectionalLights.push_back(reference);
            }

            if(object.camera && object.camera->main)
            {
                if(composite.mainCamera)
                {
                    object.camera->main = false;
                    composite.suppressedMainCameras.push_back(reference);
                }
                else
                {
                    composite.mainCamera = reference;
                }
            }
        }
    }
}

std::string CompositeWorld::RuntimeID(std::string_view levelID, std::string_view originalID)
{
    std::string id;
    id.reserve(levelID.size() + 1 + originalID.size());
    id.append(levelID);
    id.push_back('/');
    id.append(originalID);
    return id;
}

std::optional<CompositeWorld::Entity> CompositeWorld::Find(std::string_view runtimeID) const
{
    const std::size_t separator = runtimeID.find('/');
    const std::string levelID(runtimeID.substr(0, separator));

    if(separator == std::string_view::npos)
    {
        return runtimeIndex.contains(levelID) ? std::optional(Entity{EntityKind::LevelRoot, levelID, {}}) : std::nullopt;
    }

    const std::string originalID(runtimeID.substr(separator + 1));

    if(levelID == worldID)
    {
        return Entity{EntityKind::World, levelID, originalID};
    }

    return runtimeIndex.contains(levelID) ? std::optional(Entity{EntityKind::Local, levelID, originalID}) : std::nullopt;
}

CompositeWorldSource::Summary CompositeWorldSource::Summarize() const
{
    if(released)
    {
        return *released;
    }

    Summary summary;
    summary.entityCount = document.objects.size();

    for(const SceneObjectDocument& object : document.objects)
    {
        summary.lightCount += object.light ? 1 : 0;

        if(object.light && object.light->enabled && object.light->type == LightType::Directional)
        {
            summary.directionalLights.push_back(object.id);
        }

        if(object.camera && object.camera->main)
        {
            summary.mainCameras.push_back(object.id);
        }

        if(object.streamingCrossing && object.streamingCrossing->enabled)
        {
            for(const auto* list : {&object.streamingCrossing->load, &object.streamingCrossing->unload})
            {
                summary.crossingLevels.insert(summary.crossingLevels.end(), list->begin(), list->end());
            }
        }
    }

    return summary;
}

std::vector<bool> LevelsStreamingByDistance(const CompositeWorld& composite, std::unordered_set<std::string> named)
{
    for(std::size_t index = 0; index < composite.localSources.size(); ++index)
    {
        if(!composite.loaded[index])
        {
            const CompositeWorldSource::Summary summary = composite.localSources[index].Summarize();
            named.insert(summary.crossingLevels.begin(), summary.crossingLevels.end());
        }
    }

    std::vector<bool> result;

    for(const CompositeWorld::Level& level : composite.levels)
    {
        result.push_back(composite.streaming.byDistance && !named.contains(level.id));
    }

    return result;
}

void CompositeWorldSource::Release()
{
    released = Summarize();
    std::vector<SceneObjectDocument>().swap(document.objects);
    std::string().swap(bytes);
}

void CompositeWorld::SetLevelSource(std::size_t levelIndex, CompositeWorldSource source)
{
    const std::string& levelID = levels.at(levelIndex).id;
    const CompositeWorldSource::Summary summary = source.Summarize();
    const auto list = [&](const std::vector<std::string>& ids, const std::optional<LightReference>& kept,
        std::vector<LightReference>& suppressed)
    {
        std::erase_if(suppressed, [&](const LightReference& reference) { return reference.levelID == levelID; });

        for(const std::string& id : ids)
        {
            if(!kept || kept->levelID != levelID || kept->originalID != id)
            {
                suppressed.push_back({levelID, id});
            }
        }
    };
    list(summary.directionalLights, sun, suppressedDirectionalLights);
    list(summary.mainCameras, mainCamera, suppressedMainCameras);
    levels[levelIndex].entityCount = summary.entityCount;
    levels[levelIndex].lightCount = summary.lightCount;
    localSources[levelIndex] = std::move(source);
}

SceneDocument CompositeWorld::LoadedDocument() const
{
    if(std::ranges::find(loaded, false) == loaded.end())
    {
        return document;
    }

    std::unordered_set<std::string_view> absent;

    for(std::size_t index = 0; index < levels.size(); ++index)
    {
        if(!loaded[index])
        {
            absent.insert(levels[index].id);
        }
    }

    SceneDocument result = document;
    result.objects.clear();

    for(std::size_t index = 0; index < document.objects.size(); ++index)
    {
        if(!absent.contains(entities[index].levelID))
        {
            result.objects.push_back(document.objects[index]);
        }
    }

    return result;
}

bool FitsResidentCapacity(const CompositeWorld& composite, std::string& error)
{
    std::size_t total = composite.worldSource.document.objects.size();

    for(std::size_t index = 0; index < composite.levels.size(); ++index)
    {
        total += composite.loaded[index] ? composite.levels[index].entityCount + 1 : 0;
    }

    const std::size_t capacity = SceneHierarchy::Policy{}.maxObjects;

    if(total > capacity)
    {
        return Fail(error, "World '" + composite.worldName + "' would hold " + std::to_string(total) + " resident objects; one runtime "
            "holds at most " + std::to_string(capacity) + ". Load fewer of its Local Levels.");
    }

    return true;
}

bool BuildCompositeWorld(const CompositeWorldSource& world, const std::vector<CompositeWorldSource>& locals, CompositeWorld& composite,
    std::string& error, bool everyLevelResident)
{
    // 1. The World and each member, validated on their own and against each other.
    std::string documentError;

    if(world.document.kind != SceneKind::World)
    {
        return Fail(error, Describe(world) + " is not a World.");
    }

    if(!ValidateSceneDocument(world.document, &documentError))
    {
        return Fail(error, "World " + Describe(world) + " is invalid: " + documentError);
    }

    std::unordered_map<std::string, const CompositeWorldSource*> byID;

    for(const auto& local : locals)
    {
        if(!byID.emplace(local.document.id, &local).second)
        {
            return Fail(error, "Local Level " + local.document.id + " was supplied twice.");
        }
    }

    std::unordered_set<std::string> listed;

    for(const auto& member : world.document.members)
    {
        if(!listed.insert(member.level).second)
        {
            return Fail(error, "World " + Describe(world) + " lists Local Level " + member.level + " more than once.");
        }

        const auto found = byID.find(member.level);

        if(found == byID.end())
        {
            return Fail(error, "World " + Describe(world) + " lists Local Level " + member.level + ", which could not be loaded.");
        }

        const auto& local = *found->second;

        if(local.document.kind != SceneKind::Local)
        {
            return Fail(error, Describe(local) + " is listed by World " + Describe(world) + " but is not a Local Level.");
        }

        if(local.document.owningWorld != world.document.id)
        {
            return Fail(error, "Local Level " + Describe(local) + " is listed by World " + Describe(world) + " but names " +
                (local.document.owningWorld.empty() ? std::string("no World") : "World " + local.document.owningWorld) + " as its owner.");
        }

        // A released source was validated when it was read.
        if(!local.released && !ValidateSceneDocument(local.document, &documentError))
        {
            return Fail(error, "Local Level " + Describe(local) + " is invalid: " + documentError);
        }
    }

    if(locals.size() != listed.size())
    {
        return Fail(error, "A Local Level that World " + Describe(world) + " does not list was supplied.");
    }

    // 2. Lights: the composite is one renderer scene, so every level's Light components are counted together (informational;
    // many-light M3 removed the light-count limit, and Lights are bounded only as objects, below).
    std::size_t totalLights = CountLights(world.document);

    for(const auto& member : world.document.members)
    {
        totalLights += byID.at(member.level)->Summarize().lightCount;
    }

    // 2b. Object capacity (8c, 19.4): each level's document is held to the per-level document cap by its own validation above; the
    // World's levels together have no document cap. What the composite holds is resident: every level's entities plus one node
    // per Local Level share the resident cap (SceneHierarchy::Policy::maxObjects, MaximumResidentEntities), so a World whose
    // levels are all resident can exceed it even when each Local Level alone does not (streaming, W7, makes only some resident).
    std::size_t totalObjects = world.document.objects.size() + world.document.members.size();
    std::string perLevelObjects = "World " + Describe(world) + ": " + std::to_string(world.document.objects.size());

    for(const auto& member : world.document.members)
    {
        const auto& local = *byID.at(member.level);
        const std::size_t entityCount = local.released ? local.released->entityCount : local.document.objects.size();
        totalObjects += entityCount;

        if(everyLevelResident)
        {
            perLevelObjects += "; " + Describe(local) + ": " + std::to_string(entityCount);
        }
    }

    const std::size_t objectCapacity = SceneHierarchy::Policy{}.maxObjects;

    if(everyLevelResident && totalObjects > objectCapacity)
    {
        return Fail(error, "World " + Describe(world) + " would hold " + std::to_string(totalObjects) + " resident objects (its " +
            "entities, its Local Levels' entities and one node per Local Level); one runtime holds at most " +
            std::to_string(objectCapacity) + " resident objects. Per level: " + perLevelObjects + ". Split the World or reduce its "
            "content.");
    }

    // 3. The composite document: World values for every frame-wide setting (A1), World entities, then each member.
    CompositeWorld candidate;
    candidate.worldID = world.document.id;
    candidate.worldName = world.document.name;
    candidate.worldRelativePath = world.relativePath;
    candidate.worldSource = world;
    candidate.worldEnvironment = ResolveSceneEnvironment(world.document, nullptr);
    candidate.lightCount = totalLights;
    candidate.streaming = world.document.levelStreaming;

    SceneDocument& document = candidate.document;
    document = world.document;
    document.kind = SceneKind::Local;
    document.members.clear();
    document.levelStreaming = {};
    document.owningWorld.clear();
    document.environmentOverrides = SceneEnvironmentOverrides{};
    document.objects.clear();

    if(!AppendLevelEntities(candidate, world, CompositeWorld::EntityKind::World, {}, error))
    {
        return false;
    }

    for(const auto& member : world.document.members)
    {
        const auto& local = *byID.at(member.level);
        SceneObjectDocument root;
        root.id = local.document.id;
        root.name = local.document.name + " (Local Level)";
        // 8b: the double placement converts to float once for the root object (rendering, physics and AIR read it).
        root.transform.position = member.placement.position.ToFloat();
        root.transform.rotation = member.placement.rotation;
        document.objects.push_back(std::move(root));
        candidate.entities.push_back({CompositeWorld::EntityKind::LevelRoot, local.document.id, {}});

        if(!AppendLevelEntities(candidate, local, CompositeWorld::EntityKind::Local, local.document.id, error))
        {
            return false;
        }

        CompositeWorld::Level level;
        level.id = local.document.id;
        level.name = local.document.name;
        level.relativePath = local.relativePath;
        level.placement = member.placement;
        level.streaming = member.streaming;
        level.environment = ResolveSceneEnvironment(local.document, &world.document);
        level.exposure = local.document.camera.exposure;
        level.differencesFromWorld = DescribeEnvironmentDifferences(candidate.worldEnvironment, level.environment);
        const CompositeWorldSource::Summary summary = local.Summarize();
        level.entityCount = summary.entityCount;
        level.lightCount = summary.lightCount;
        candidate.levels.push_back(std::move(level));
        candidate.localSources.push_back(local);
        candidate.loaded.push_back(!local.released);
    }

    ApplyFrameWidePolicies(candidate);

    for(std::size_t index = 0; index < document.objects.size(); ++index)
    {
        candidate.runtimeIndex.emplace(document.objects[index].id, index);
    }

    // 4. The composite must satisfy every rule of an ordinary scene (ids, hierarchy transform rules, components).
    // 8c: the composite is a resident set, held to the resident cap (each level's document was held to the document cap above).
    if(!ValidateSceneDocument(document, &documentError, (std::max)(totalObjects, std::size_t{MaximumResidentEntities})))
    {
        return Fail(error, "World " + Describe(world) + " cannot be composed: " + documentError);
    }

    composite = std::move(candidate);
    return true;
}

namespace
{
    // The level root as built, compared with `object` with the transform ignored (the transform is the editable placement).
    bool IsPristineLevelRoot(const CompositeWorld& composite, const SceneObjectDocument& object)
    {
        const auto built = composite.runtimeIndex.find(object.id);

        if(built == composite.runtimeIndex.end())
        {
            return false;
        }

        SceneDocument expected;
        expected.objects = {composite.document.objects[built->second]};
        SceneDocument actual;
        actual.objects = {object};
        actual.objects[0].transform = expected.objects[0].transform;
        return SceneDocumentsEqual(expected, actual);
    }

    // The source value of a field the composite policy changed, applied to the projected entity (the entity may have been deleted).
    void RestorePolicyFields(SceneDocument& projected, const SceneDocument& source, const std::string& levelID,
        const std::vector<CompositeWorld::LightReference>& suppressedLights, const std::vector<CompositeWorld::LightReference>& suppressedCameras)
    {
        const auto find = [](SceneDocument& document, const std::string& id) -> SceneObjectDocument*
        {
            const auto found = std::ranges::find(document.objects, id, &SceneObjectDocument::id);
            return found == document.objects.end() ? nullptr : &*found;
        };
        const auto findSource = [&source](const std::string& id) -> const SceneObjectDocument*
        {
            const auto found = std::ranges::find(source.objects, id, &SceneObjectDocument::id);
            return found == source.objects.end() ? nullptr : &*found;
        };

        for(const auto& light : suppressedLights)
        {
            auto* object = light.levelID == levelID ? find(projected, light.originalID) : nullptr;
            const auto* original = object ? findSource(light.originalID) : nullptr;

            if(object && original && object->light && original->light)
            {
                object->light->enabled = original->light->enabled;
            }
        }

        for(const auto& camera : suppressedCameras)
        {
            auto* object = camera.levelID == levelID ? find(projected, camera.originalID) : nullptr;
            const auto* original = object ? findSource(camera.originalID) : nullptr;

            if(object && original && object->camera && original->camera)
            {
                object->camera->main = original->camera->main;
            }
        }
    }
}

bool ProjectCompositeDocuments(const CompositeWorld& composite, const SceneDocument& edited, CompositeWorldProjection& projection,
    std::string& error)
{
    // 1. Scene-level fields: the World keeps its identity and membership list (placements are filled from the roots below) and
    // takes the composite's frame-wide settings; each Local Level keeps every scene-level field of its baseline.
    CompositeWorldProjection candidate;
    candidate.world = edited;
    candidate.world.kind = SceneKind::World;
    candidate.world.id = composite.worldSource.document.id;
    candidate.world.name = composite.worldSource.document.name;
    candidate.world.schemaVersion = composite.worldSource.document.schemaVersion;
    candidate.world.members = composite.worldSource.document.members;
    candidate.world.levelStreaming = composite.streaming;

    for(std::size_t index = 0; index < composite.levels.size() && index < candidate.world.members.size(); ++index)
    {
        candidate.world.members[index].streaming = composite.levels[index].streaming;

        if(!composite.loaded[index])
        {
            candidate.world.members[index].placement = composite.levels[index].placement;
        }
    }

    candidate.world.owningWorld.clear();
    candidate.world.environmentOverrides = composite.worldSource.document.environmentOverrides;
    candidate.world.objects.clear();

    std::unordered_map<std::string, SceneDocument*> documents{{composite.worldID, &candidate.world}};
    candidate.locals.reserve(composite.localSources.size());

    for(const auto& source : composite.localSources)
    {
        candidate.locals.push_back(source.document);
        candidate.locals.back().objects.clear();
    }

    for(std::size_t index = 0; index < composite.levels.size(); ++index)
    {
        documents.emplace(composite.levels[index].id, &candidate.locals[index]);
    }

    // 2. Objects, in composite order (which keeps each level's document order): roots become placements, entities return home.
    for(const auto& object : edited.objects)
    {
        if(documents.contains(object.id) && object.id != composite.worldID)
        {
            // A level root is a placement only: anything else attached to it would have no document to be saved in.
            const auto built = composite.runtimeIndex.find(object.id);

            if(built != composite.runtimeIndex.end() && composite.document.objects[built->second].name != object.name)
            {
                error = "Local Level node '" + composite.document.objects[built->second].name + "' cannot be renamed; a Local Level "
                    "node holds only its placement.";
                return false;
            }

            if(!IsPristineLevelRoot(composite, object))
            {
                error = "Local Level node '" + object.name + "' carries entity data (a component, mesh, parent or new name); a Local "
                    "Level node holds only its placement.";
                return false;
            }

            const auto& scale = object.transform.scale;

            if(scale.x != 1.0f || scale.y != 1.0f || scale.z != 1.0f)
            {
                error = "Local Level '" + object.name + "' has a scaled placement; Local Level placement has no scale.";
                return false;
            }

            auto member = std::ranges::find(candidate.world.members, object.id, &SceneMembership::level);

            if(member == candidate.world.members.end())
            {
                error = "Composite object " + object.id + " is a level root the World does not list.";
                return false;
            }

            // 8b: an unchanged root keeps its double placement; a moved one takes the edited float value.
            if(!member->placement.position.Presents(object.transform.position))
            {
                member->placement.position = PlacementTranslation::FromFloat(object.transform.position);
            }

            member->placement.rotation = object.transform.rotation;
            continue;
        }

        const auto separator = object.id.find('/');
        const auto owner = separator == std::string::npos ? documents.end() : documents.find(object.id.substr(0, separator));

        if(owner == documents.end() || separator + 1 >= object.id.size())
        {
            error = "Composite object " + object.id + " belongs to no level of this World and cannot be saved.";
            return false;
        }

        const std::string levelID = owner->first;
        SceneObjectDocument entity = object;
        entity.id = object.id.substr(separator + 1);
        entity.parentIsLevelNode = false;

        if(object.parentID == levelID || object.parentID.empty())
        {
            entity.parentID.clear();
        }
        else if(object.parentID.starts_with(levelID + "/"))
        {
            entity.parentID = object.parentID.substr(levelID.size() + 1);
        }
        else
        {
            error = "Entity '" + object.name + "' has a parent in another level; cross-level parenting is not supported.";
            return false;
        }

        owner->second->objects.push_back(std::move(entity));
    }

    // ECS phase 9 (9d-3): a level whose entities are not loaded in the session saves as its baseline (its root is absent, so its
    // member placement stays the World's).
    for(std::size_t index = 0; index < composite.levels.size() && index < composite.loaded.size(); ++index)
    {
        if(!composite.loaded[index])
        {
            if(!candidate.locals[index].objects.empty())
            {
                error = "Local Level '" + composite.levels[index].name + "' is not loaded but the edited document holds its entities.";
                return false;
            }

            candidate.locals[index].objects = composite.localSources[index].document.objects;
        }
    }

    // 3. Fields the composite policy changed revert to their source values.
    RestorePolicyFields(candidate.world, composite.worldSource.document, composite.worldID, composite.suppressedDirectionalLights,
        composite.suppressedMainCameras);

    for(std::size_t index = 0; index < composite.levels.size(); ++index)
    {
        RestorePolicyFields(candidate.locals[index], composite.localSources[index].document, composite.levels[index].id,
            composite.suppressedDirectionalLights, composite.suppressedMainCameras);
    }

    projection = std::move(candidate);
    return true;
}

std::vector<bool> DirtyCompositeDocuments(const CompositeWorld& composite, const CompositeWorldProjection& projection)
{
    std::vector<bool> dirty;
    dirty.reserve(1 + projection.locals.size());

    // Automatic bounds follow the levels' content and are written with the next save; on their own they are not an edit.
    SceneDocument world = projection.world;

    for(std::size_t index = 0; index < world.members.size() && index < composite.worldSource.document.members.size(); ++index)
    {
        LevelStreamingSettings& streaming = world.members[index].streaming;
        const LevelStreamingSettings& saved = composite.worldSource.document.members[index].streaming;

        if(!streaming.authoredBounds && !saved.authoredBounds)
        {
            streaming.bounds = saved.bounds;
        }
    }

    dirty.push_back(!SceneDocumentsEqual(world, composite.worldSource.document));

    for(std::size_t index = 0; index < projection.locals.size(); ++index)
    {
        dirty.push_back(!SceneDocumentsEqual(projection.locals[index], composite.localSources[index].document));
    }

    return dirty;
}

bool ValidateCompositeEntityEdit(const CompositeWorld& composite, const SceneObjectDocument& candidate, std::string& error)
{
    const bool levelRoot = std::ranges::any_of(composite.levels,
        [&](const CompositeWorld::Level& level) { return level.id == candidate.id; });
    const auto built = composite.runtimeIndex.find(candidate.id);

    if(levelRoot && built != composite.runtimeIndex.end() && composite.document.objects[built->second].name != candidate.name)
    {
        error = "Local Level node '" + composite.document.objects[built->second].name + "' cannot be renamed; a Local "
            "Level node holds only its placement.";
        return false;
    }

    if(levelRoot && !IsPristineLevelRoot(composite, candidate))
    {
        error = "Local Level node '" + candidate.name + "' carries entity data (a component, mesh, parent or new name); a Local "
            "Level node holds only its placement.";
        return false;
    }

    const auto names = [&](const CompositeWorld::LightReference& reference)
    {
        return CompositeWorld::RuntimeID(reference.levelID, reference.originalID) == candidate.id;
    };

    if(candidate.light && candidate.light->enabled && std::ranges::any_of(composite.suppressedDirectionalLights, names))
    {
        error = "Directional Light '" + candidate.name + "' cannot be enabled in the World preview: the World has one sun. Edit it in its "
            "Local Level.";
        return false;
    }

    if(candidate.camera && candidate.camera->main && std::ranges::any_of(composite.suppressedMainCameras, names))
    {
        error = "Camera '" + candidate.name + "' cannot be the Main Camera in the World preview (one per scene). Edit it in its Local Level.";
        return false;
    }

    return true;
}

bool ValidateCompositeEdit(const CompositeWorld& composite, const SceneDocument& candidate, std::string& error)
{
    // Ownership: the candidate must still split into the World and its Local Levels.
    CompositeWorldProjection projection;

    if(!ProjectCompositeDocuments(composite, candidate, projection, error))
    {
        return false;
    }

    std::unordered_set<std::string> present;
    std::unordered_set<std::string_view> nodes;

    for(const CompositeWorld::Level& level : composite.levels)
    {
        nodes.insert(level.id);
    }

    for(const auto& object : candidate.objects)
    {
        present.insert(object.id);

        // A Local Level's entity always hangs below its level node (directly or through its own parents): without it the entity
        // would lose its placement in the World.
        const bool localEntity = object.id.find('/') != std::string::npos && !object.id.starts_with(composite.worldID + "/");

        // The level-node marker (physics root rule) is exactly "my parent is a Local Level node"; a reparented entity loses it.
        const bool parentIsNode = nodes.contains(object.parentID);

        if(object.parentIsLevelNode != parentIsNode)
        {
            error = "Entity '" + object.name + "' has an inconsistent Local Level root marker.";
            return false;
        }

        if(localEntity && object.parentID.empty())
        {
            error = "Entity '" + object.name + "' belongs to a Local Level and must stay inside it; move it within its Local Level.";
            return false;
        }
    }

    for(std::size_t index = 0; index < composite.levels.size(); ++index)
    {
        const CompositeWorld::Level& level = composite.levels[index];

        if(composite.loaded[index] && !present.contains(level.id))
        {
            error = "Local Level node '" + level.name + "' cannot be deleted; remove the Local Level from the World instead.";
            return false;
        }
    }

    // Composite-policy fields stay as the policy set them (they are restored from their documents on save).
    const auto find = [&](const CompositeWorld::LightReference& reference) -> const SceneObjectDocument*
    {
        const auto found = std::ranges::find(candidate.objects, CompositeWorld::RuntimeID(reference.levelID, reference.originalID),
            &SceneObjectDocument::id);
        return found == candidate.objects.end() ? nullptr : &*found;
    };

    for(const auto& light : composite.suppressedDirectionalLights)
    {
        const auto* object = find(light);

        if(object && object->light && object->light->enabled)
        {
            error = "Directional Light '" + object->name + "' cannot be enabled in the World preview: the World has one sun. Edit it in its "
                "Local Level.";
            return false;
        }
    }

    for(const auto& camera : composite.suppressedMainCameras)
    {
        const auto* object = find(camera);

        if(object && object->camera && object->camera->main)
        {
            error = "Camera '" + object->name + "' cannot be the Main Camera in the World preview (one per scene). Edit it in its Local Level.";
            return false;
        }
    }

    return true;
}

bool ComposeLevelSlice(const CompositeWorld& composite, std::size_t levelIndex, const CompositeWorldSource* source,
    std::vector<SceneObjectDocument>& slice, std::string& error)
{
    slice.clear();

    if(levelIndex >= composite.levels.size() || levelIndex >= composite.localSources.size())
    {
        error = "The World has no Local Level " + std::to_string(levelIndex) + ".";
        return false;
    }

    // The whole World as an all-at-once build composes it from the current sources (so the level's policy fields are those of
    // the whole World), then the level's range: its root and the entities after it until the next level's root.
    std::vector<CompositeWorldSource> locals = composite.localSources;
    CompositeWorldSource world = composite.worldSource;
    world.document.members[levelIndex].placement = composite.levels[levelIndex].placement;

    if(source)
    {
        locals[levelIndex] = *source;
    }

    CompositeWorld built;

    if(!BuildCompositeWorld(world, locals, built, error, false))
    {
        return false;
    }

    const std::string& levelID = built.levels[levelIndex].id;

    for(std::size_t index = 0; index < built.document.objects.size(); ++index)
    {
        if(built.entities[index].levelID == levelID)
        {
            slice.push_back(std::move(built.document.objects[index]));
        }
    }

    if(slice.empty() || slice.front().id != levelID)
    {
        error = "Local Level " + levelID + " composes without its root.";
        slice.clear();
        return false;
    }

    return true;
}

bool ComposeMemberSlice(const std::string& worldID, const ScenePlacement& placement, const CompositeWorldSource& local,
    const CompositeWorldPolicies& policies, std::vector<SceneObjectDocument>& slice, std::string& error)
{
    slice.clear();
    std::string documentError;

    if(local.document.kind != SceneKind::Local || local.document.owningWorld != worldID)
    {
        return Fail(error, Describe(local) + " is not a Local Level of World " + worldID + ".");
    }

    if(!ValidateSceneDocument(local.document, &documentError))
    {
        return Fail(error, "Local Level " + Describe(local) + " is invalid: " + documentError);
    }

    // The node and the entities as BuildCompositeWorld appends them.
    CompositeWorld member;
    SceneObjectDocument root;
    root.id = local.document.id;
    root.name = local.document.name + " (Local Level)";
    root.transform.position = placement.position.ToFloat();
    root.transform.rotation = placement.rotation;
    member.document.objects.push_back(std::move(root));
    member.entities.push_back({CompositeWorld::EntityKind::LevelRoot, local.document.id, {}});

    if(!AppendLevelEntities(member, local, CompositeWorld::EntityKind::Local, local.document.id, error))
    {
        return false;
    }

    // The World-wide policies decided when the World opened.
    const auto is = [](const std::optional<CompositeWorld::LightReference>& owner, const CompositeWorld::Entity& entity)
    {
        return owner && owner->levelID == entity.levelID && owner->originalID == entity.originalID;
    };

    for(std::size_t index = 0; index < member.document.objects.size(); ++index)
    {
        auto& object = member.document.objects[index];
        const auto& entity = member.entities[index];

        if(object.light && object.light->enabled && object.light->type == LightType::Directional && !is(policies.sun, entity))
        {
            object.light->enabled = false;
        }

        if(object.camera && object.camera->main && !is(policies.mainCamera, entity))
        {
            object.camera->main = false;
        }
    }

    slice = std::move(member.document.objects);
    return true;
}
