// World streaming: what a running game remembers of its levels (GameRuntime's part of SaveGames).
#include "Engine/GameRuntime.h"

#include "Core/Log.h"
#include "Ecs/Registry.h"
#include "Scene/SceneEcsComponents.h"
#include "Scene/SceneEcsShadow.h"

#include <algorithm>
#include <functional>

namespace
{
bool Same(const Vector3& left, const Vector3& right)
{
    return left.x == right.x && left.y == right.y && left.z == right.z;
}

bool Same(const Physics::Body::Motion& left, const Physics::Body::Motion& right)
{
    const auto& a = left.pose.orientation;
    const auto& b = right.pose.orientation;
    return Same(left.pose.position, right.pose.position) && a.x == b.x && a.y == b.y && a.z == b.z && a.w == b.w &&
        Same(left.linearVelocity, right.linearVelocity) && Same(left.angularVelocity, right.angularVelocity);
}

bool Same(const Physics::ScenePhysicsSession::CharacterMotion& left, const Physics::ScenePhysicsSession::CharacterMotion& right)
{
    return Same(left.position, right.position) && left.yaw == right.yaw && left.verticalVelocity == right.verticalVelocity;
}

// Static bodies never move.
bool CanMove(const Ecs::Registry& registry, Ecs::Entity entity)
{
    const auto* body = registry.TryGet<Physics::PhysicsComponent>(entity);
    return (body && body->bodyType != Physics::BodyType::Static) || registry.Has<Physics::CharacterControllerComponent>(entity);
}

SaveStateComponent::Policy PolicyOf(const Ecs::Registry& registry, Ecs::Entity entity)
{
    const auto* state = registry.TryGet<SaveStateComponent>(entity);
    return state ? state->policy : SaveStateComponent::Policy::Save;
}
}

std::string GameRuntime::SaveLevelID(const FileSceneRuntime& runtime, std::uint32_t levelIndex)
{
    const SceneLevels::LevelRow* row = runtime.GetLevelTable().Find(levelIndex);
    return row && !row->id.empty() ? row->id : levelIndex == 0 ? runtime.GetFileScene().GetDocument().id : std::string();
}

const SaveGames::LevelRecord* GameRuntime::FindLevelRecord(const FileSceneRuntime& runtime, std::uint32_t levelIndex) const
{
    const auto found = m_saveData.levels.empty() ? m_saveData.levels.end() : m_saveData.levels.find(SaveLevelID(runtime, levelIndex));
    return found == m_saveData.levels.end() || found->second.Empty() ? nullptr : &found->second;
}

void GameRuntime::NoteAuthoredPlacements(FileSceneRuntime& runtime, std::span<const Ecs::Entity> entities)
{
    const SceneEcsShadow& shadow = *runtime.GetEcsShadow();

    for(const Ecs::Entity entity : entities)
    {
        if(CanMove(shadow.Registry(), entity))
        {
            std::string id = shadow.EntityRuntimeID(entity);
            PhysicsSimulationController::Placement placement = m_physics.GetPlacement(id);
            m_authoredPlacements.insert_or_assign(std::move(id), std::move(placement));
        }
    }
}

void GameRuntime::DescribeState(FileSceneRuntime& runtime, Ecs::Entity entity, const std::string& id, SaveGames::ObjectRecord& state) const
{
    const Ecs::Registry& registry = runtime.GetEcsShadow()->Registry();

    if(CanMove(registry, entity))
    {
        const PhysicsSimulationController::Placement now = m_physics.GetPlacement(id);
        const auto authored = m_authoredPlacements.find(id);
        const bool known = authored != m_authoredPlacements.end();

        if(now.body && !(known && authored->second.body && Same(*now.body, *authored->second.body)))
        {
            const Physics::Quaternion& orientation = now.body->pose.orientation;
            state.body = SaveGames::BodyState{now.body->pose.position, {orientation.x, orientation.y, orientation.z}, orientation.w,
                now.body->linearVelocity, now.body->angularVelocity, now.body->awake};
        }

        if(now.character && !(known && authored->second.character && Same(*now.character, *authored->second.character)))
        {
            state.character = SaveGames::CharacterState{now.character->position, now.character->yaw, now.character->verticalVelocity};
        }
    }

    if(m_turnedObjects.contains(id))
    {
        const auto& mapping = runtime.GetObjectMapping().idToRuntimeIndex;

        if(const auto slot = mapping.find(id); slot != mapping.end())
        {
            if(const auto& local = runtime.GetScene().GetSlots().GetRuntimeLocalTransform(slot->second))
            {
                state.rotation = SaveGames::RotationState{local->rotation};
            }
        }
    }

    if(const auto* source = registry.TryGet<AudioSourceComponent>(entity); source && m_audio.HasAudioSource(id) &&
        m_audio.IsAudioSourceEnabled(id) != source->enabled)
    {
        state.audio = SaveGames::AudioSourceState{!source->enabled};
    }
}

void GameRuntime::RecordLevel(FileSceneRuntime& runtime, std::uint32_t levelIndex, bool leaving)
{
    const SceneEcsShadow* shadow = runtime.GetEcsShadow();

    if(!IsActive() || !shadow || shadow->Generation() != m_objects.registryGeneration)
    {
        return;
    }

    const Ecs::Registry& registry = shadow->Registry();
    SaveGames::LevelRecord& record = m_saveData.levels[SaveLevelID(runtime, levelIndex)];

    for(const auto& [guid, entity] : shadow->LevelEntities(levelIndex))
    {
        const auto previous = record.objects.find(guid);
        const SaveStateComponent::Policy policy = PolicyOf(registry, entity);
        SaveGames::ObjectRecord state;

        if(policy != SaveStateComponent::Policy::Reset)
        {
            state.destroyed = runtime.IsObjectRemoved(entity);
            state.sessionOnly = policy == SaveStateComponent::Policy::Session;

            if(!state.destroyed)
            {
                DescribeState(runtime, entity, shadow->EntityRuntimeID(entity), state);
            }

        }
        else
        {
            state.sessionOnly = true;
        }

        // What its script keeps with it is of use as long as it lives.
        if(previous != record.objects.end() && (policy != SaveStateComponent::Policy::Reset || !leaving))
        {
            state.variables = std::move(previous->second.variables);
        }

        if(state.HasState() || !state.variables.empty())
        {
            record.objects.insert_or_assign(guid, std::move(state));
        }
        else if(previous != record.objects.end())
        {
            record.objects.erase(previous);
        }
    }

    // Those that have not come back yet keep what the record has.
    for(const auto& [id, spawned] : m_spawned)
    {
        const auto* owner = registry.TryGet<SceneEcs::LevelOwner>(spawned.entity);
        const auto* guid = registry.TryGet<SceneEcs::RuntimeEntity>(spawned.entity);

        if(!owner || owner->levelIndex != levelIndex || !guid)
        {
            continue;
        }

        const SaveStateComponent::Policy policy = PolicyOf(registry, spawned.entity);

        if(policy == SaveStateComponent::Policy::Reset && leaving)
        {
            record.spawned.erase(guid->guid);
            continue;
        }

        SaveGames::SpawnRecord& kept = record.spawned[guid->guid];
        const auto* name = registry.TryGet<SceneEcs::Name>(spawned.entity);
        kept.spawn = {name ? name->value : std::string(), spawned.transform.position, spawned.transform.rotation, spawned.transform.scale};

        if(const auto* mesh = registry.TryGet<SceneEcs::MeshRenderer>(spawned.entity))
        {
            kept.spawn.meshReference = mesh->meshReference;
            kept.spawn.materialReference = mesh->materialReference;
            kept.spawn.materialSlotBindings = {mesh->materialSlotBindings.begin(), mesh->materialSlotBindings.end()};
        }

        const auto copy = [&]<typename Component>(std::optional<Component>& target)
        {
            const Component* source = registry.TryGet<Component>(spawned.entity);
            target = source ? std::optional<Component>(*source) : std::nullopt;
        };
        copy(kept.physics);
        copy(kept.triggerCollider);
        copy(kept.characterController);
        copy(kept.script);
        copy(kept.light);
        SaveGames::ObjectRecord state;
        state.sessionOnly = policy != SaveStateComponent::Policy::Save;
        state.variables = std::move(kept.state.variables);
        DescribeState(runtime, spawned.entity, id, state);
        kept.state = std::move(state);
    }

    // Decal phase P3: the runtime decals whose material keeps them (the rest leave with the level).
    std::vector<FileSceneRuntime::RuntimeDecalSpawn> decals;
    runtime.CollectSavedRuntimeDecals(levelIndex, decals);
    record.decals.clear();

    for(const FileSceneRuntime::RuntimeDecalSpawn& decal : decals)
    {
        SaveGames::DecalRecord& kept = record.decals.emplace_back();
        kept.material = decal.material;

        for(int row = 0; row < 4; ++row)
        {
            for(int column = 0; column < 4; ++column)
            {
                kept.world[row * 4 + column] = decal.world.m[row][column];
            }
        }

        kept.opacity = decal.opacity;
        kept.priority = decal.priority;
        kept.receiverMask = decal.receiverMask;
        kept.lifetime = decal.lifetime;
        kept.fadeSeconds = decal.fadeSeconds;
    }
}

const SaveGames::Data& GameRuntime::CaptureSave(FileSceneRuntime& runtime)
{
    const SceneLevels::LevelTable& table = runtime.GetLevelTable();

    for(std::uint32_t level = 0; level < table.Size(); ++level)
    {
        const SceneLevels::LevelState state = table.Find(level)->state;

        // One on its way in has only its last record; one on its way out has made its record.
        if(level == 0 || state == SceneLevels::LevelState::Resident || state == SceneLevels::LevelState::Revealed ||
            state == SceneLevels::LevelState::Active)
        {
            RecordLevel(runtime, level, false);
        }
    }

    m_saveData.scene = SaveLevelID(runtime, 0);
    return m_saveData;
}

bool GameRuntime::ApplyRecord(FileSceneRuntime& runtime, std::uint32_t levelIndex, std::span<const Ecs::Entity> entities)
{
    const SaveGames::LevelRecord* record = FindLevelRecord(runtime, levelIndex);

    if(!record || record->objects.empty())
    {
        return false;
    }

    const SceneEcsShadow& shadow = *runtime.GetEcsShadow();
    const Ecs::Registry& registry = shadow.Registry();
    const auto& mapping = runtime.GetObjectMapping().idToRuntimeIndex;
    std::vector<Ecs::Entity> removed;
    std::vector<std::string> removedBodies;
    std::vector<PhysicsSimulationController::Placement> placements;

    for(const Ecs::Entity entity : entities)
    {
        const auto* guid = registry.TryGet<SceneEcs::EntityGuid>(entity);
        const auto found = guid ? record->objects.find(guid->id) : record->objects.end();

        // An object that asks for it since the save was made is as authored.
        if(found == record->objects.end() || PolicyOf(registry, entity) == SaveStateComponent::Policy::Reset)
        {
            continue;
        }

        const std::string id = shadow.EntityRuntimeID(entity);

        if(found->second.destroyed)
        {
            removed.push_back(entity);

            if(registry.Has<Physics::PhysicsComponent>(entity) || registry.Has<Physics::TriggerColliderComponent>(entity) ||
                registry.Has<Physics::CharacterControllerComponent>(entity))
            {
                removedBodies.push_back(id);
            }

            continue;
        }

        if(CanMove(registry, entity))
        {
            PhysicsSimulationController::Placement placement = RecordedPlacement(id, found->second);
            const PhysicsSimulationController::Placement now = m_physics.GetPlacement(id);

            // What it was saved with may have been edited away.
            if(!now.body)
            {
                placement.body.reset();
            }

            if(!now.character)
            {
                placement.character.reset();
            }

            if(placement.body || placement.character)
            {
                placements.push_back(std::move(placement));
            }
        }

        const auto slot = found->second.rotation ? mapping.find(id) : mapping.end();

        if(slot != mapping.end())
        {
            Transform local = runtime.GetScene().GetSlots().GetLocalTransform(slot->second);
            local.rotation = found->second.rotation->rotation;

            if(std::string error; runtime.SetRuntimeLocalTransform(slot->second, local, &error))
            {
                m_turnedObjects.insert(id);
            }
            else
            {
                Log::Warning("Save state: " + error);
            }
        }
    }

    std::string error;

    if(!removedBodies.empty() && !m_physics.SetObjectsEnabled(m_physicsSession, removedBodies, false, error))
    {
        Log::Warning("Save state: destroyed objects keep their collision: " + error);
    }

    runtime.RemoveObjects(removed);

    if(!placements.empty() && !m_physics.SetPlacements(m_physicsSession, placements, error))
    {
        Log::Warning("Save state: " + error);
    }

    return !placements.empty();
}

void GameRuntime::ApplyRecordedAudio(FileSceneRuntime& runtime, std::uint32_t levelIndex, std::span<const Ecs::Entity> entities)
{
    const SaveGames::LevelRecord* record = FindLevelRecord(runtime, levelIndex);

    if(!record || record->objects.empty())
    {
        return;
    }

    const SceneEcsShadow& shadow = *runtime.GetEcsShadow();

    for(const Ecs::Entity entity : entities)
    {
        const auto* guid = shadow.Registry().TryGet<SceneEcs::EntityGuid>(entity);
        const auto found = guid ? record->objects.find(guid->id) : record->objects.end();

        if(found == record->objects.end() || !found->second.audio || PolicyOf(shadow.Registry(), entity) == SaveStateComponent::Policy::Reset)
        {
            continue;
        }

        if(const std::string id = shadow.EntityRuntimeID(entity); m_audio.HasAudioSource(id))
        {
            m_audio.SetAudioSourceEnabled(id, found->second.audio->enabled);
        }
    }
}

bool GameRuntime::RestoreLevelSpawns(FileSceneRuntime& runtime, Renderer& renderer, FileSceneAssetCatalog* catalog,
    std::uint32_t levelIndex, std::chrono::microseconds budget)
{
    const SaveGames::LevelRecord* record = IsActive() ? FindLevelRecord(runtime, levelIndex) : nullptr;

    // Decal phase P3: the level's saved runtime decals return at once (they live in the scene again until it leaves or is saved).
    // A level that only left the simulation (it stayed loaded) still has them.
    if(record && !record->decals.empty())
    {
        SaveGames::LevelRecord& restored = m_saveData.levels[SaveLevelID(runtime, levelIndex)];

        for(const SaveGames::DecalRecord& decal : runtime.HasRuntimeDecals(levelIndex) ? std::vector<SaveGames::DecalRecord>() :
            restored.decals)
        {
            FileSceneRuntime::RuntimeDecalSpawn spawn;
            spawn.material = decal.material;
            spawn.owner = levelIndex;

            for(int row = 0; row < 4; ++row)
            {
                for(int column = 0; column < 4; ++column)
                {
                    spawn.world.m[row][column] = decal.world[row * 4 + column];
                }
            }

            spawn.opacity = decal.opacity;
            spawn.priority = decal.priority;
            spawn.receiverMask = decal.receiverMask;
            spawn.lifetime = decal.lifetime;
            spawn.fadeSeconds = decal.fadeSeconds;
            runtime.SpawnRuntimeDecal(spawn);
        }

        restored.decals.clear();
    }

    if(!record || record->spawned.empty())
    {
        return false;
    }

    const auto start = std::chrono::steady_clock::now();
    std::vector<std::string> missing;

    for(const auto& [guid, spawned] : record->spawned)
    {
        const std::string id = runtime.GetEcsShadow()->LevelObjectID(levelIndex, guid);

        if(!m_spawned.contains(id) && !m_failedRestores.contains(id))
        {
            missing.push_back(guid);
        }
    }

    for(std::size_t index = 0; index < missing.size(); ++index)
    {
        if(index != 0 && std::chrono::steady_clock::now() - start >= budget)
        {
            return true;
        }

        // A constructor may have changed the record.
        record = FindLevelRecord(runtime, levelIndex);
        const auto found = record ? record->spawned.find(missing[index]) : decltype(record->spawned.find(missing[index])){};

        if(!record || found == record->spawned.end())
        {
            continue;
        }

        const SaveGames::SpawnRecord& kept = found->second;
        SpawnRequest request;
        request.levelIndex = levelIndex;
        request.name = kept.spawn.name;
        request.transform.position = kept.spawn.position;
        request.transform.rotation = kept.spawn.rotation;
        request.transform.scale = kept.spawn.scale;
        request.physics = kept.physics;
        request.triggerCollider = kept.triggerCollider;
        request.characterController = kept.characterController;
        request.script = kept.script;
        request.light = kept.light;
        request.holdsSlot = !kept.spawn.meshReference.empty();
        request.meshReference = kept.spawn.meshReference;
        request.materialReference = kept.spawn.materialReference;
        request.materialSlotBindings = kept.spawn.materialSlotBindings;
        request.guid = missing[index];
        request.state = kept.state;

        if(kept.state.sessionOnly)
        {
            request.saveState = SaveStateComponent{SaveStateComponent::Policy::Session};
        }

        std::vector<Ecs::Entity> created;

        if(std::string error; !SpawnEntities(runtime, {&request, 1}, created, error, &renderer, catalog))
        {
            m_failedRestores.insert(runtime.GetEcsShadow()->LevelObjectID(levelIndex, missing[index]));
            Log::Warning("Save state: '" + request.name + "' did not come back: " + error);
        }
    }

    return false;
}

bool GameRuntime::DestroyAuthored(FileSceneRuntime& runtime, Ecs::Entity root, std::string& error)
{
    SceneEcsShadow& shadow = *runtime.GetEcsShadow();
    const Ecs::Registry& registry = shadow.Registry();
    std::vector<Ecs::Entity> entities{root};

    for(std::size_t index = 0; index < entities.size(); ++index)
    {
        const auto* links = registry.TryGet<SceneEcs::Children>(entities[index]);

        for(Ecs::Entity child = links ? links->firstChild : Ecs::NullEntity; child != Ecs::NullEntity;
            child = registry.Get<SceneEcs::Children>(child).nextSibling)
        {
            entities.push_back(child);
        }
    }

    std::erase_if(entities, [&](Ecs::Entity entity) { return runtime.IsObjectRemoved(entity); });
    std::vector<std::string> ids;
    std::vector<std::string> bodies;
    std::set<std::uint32_t> slots;

    for(const Ecs::Entity entity : entities)
    {
        ids.push_back(shadow.EntityRuntimeID(entity));
        slots.insert(entity.index);

        if(registry.Has<Physics::PhysicsComponent>(entity) || registry.Has<Physics::TriggerColliderComponent>(entity) ||
            registry.Has<Physics::CharacterControllerComponent>(entity))
        {
            bodies.push_back(ids.back());
        }
    }

    // The game would have nothing to show.
    RenderView view;

    if(m_mainCamera && ResolveMainCameraView(runtime, 1, 1, view, nullptr) && std::ranges::find(ids, view.identity.objectID) != ids.end())
    {
        const auto* name = registry.TryGet<SceneEcs::Name>(root);
        error = "'" + (name ? name->value : ids.front()) + "' holds the Main Camera and stays.";
        return false;
    }

    for(std::size_t index = 0; index < m_scriptInstances.size(); ++index)
    {
        if(slots.contains(m_scriptInstances[index].slot))
        {
            RunScriptCallbacks(runtime, Scripting::Lifecycle::Stop, index, index + 1);
            m_scripts->ReleaseInstance(m_scriptInstances[index].instance);
        }
    }

    std::erase_if(m_scriptInstances, [&](const ScriptInstance& instance) { return slots.contains(instance.slot); });

    for(const std::uint32_t slot : slots)
    {
        if(slot < m_objects.objectIDs.size())
        {
            m_objects.objectIDs[slot].clear();
            m_objects.requests[slot] = {};
        }
    }

    if(!bodies.empty() && !m_physics.SetObjectsEnabled(m_physicsSession, bodies, false, error))
    {
        return false;
    }

    for(const std::string& body : bodies)
    {
        m_frozenBodies.erase(body);
    }

    m_audio.RemoveSceneSources(ids);
    m_audio.RemoveAcousticObjects(ids);
    std::erase_if(m_acousticJoins, [&](const AcousticJoin& join) { return std::ranges::find(ids, join.id) != ids.end(); });
    runtime.RemoveObjects(entities);
    return true;
}

void GameRuntime::ForgetSavedSpawn(FileSceneRuntime& runtime, Ecs::Entity entity)
{
    const Ecs::Registry& registry = runtime.GetEcsShadow()->Registry();
    const auto* owner = registry.TryGet<SceneEcs::LevelOwner>(entity);
    const auto* guid = registry.TryGet<SceneEcs::RuntimeEntity>(entity);
    const auto level = owner ? m_saveData.levels.find(SaveLevelID(runtime, owner->levelIndex)) : m_saveData.levels.end();

    if(guid && level != m_saveData.levels.end())
    {
        level->second.spawned.erase(guid->guid);
    }
}

SaveGames::Variables* GameRuntime::LevelVariables(const FileSceneRuntime& runtime, const std::string& name, bool create)
{
    const std::string levelID = name.empty() ? SaveLevelID(runtime, 0) : name;

    if(const auto found = m_saveData.levels.find(levelID); found != m_saveData.levels.end())
    {
        return &found->second.variables;
    }

    return create ? &m_saveData.levels[levelID].variables : nullptr;
}

SaveGames::Variables* GameRuntime::ObjectVariables(FileSceneRuntime& runtime, std::string_view reference, bool create)
{
    const std::size_t separator = reference.find('/');

    if(separator == std::string_view::npos)
    {
        return nullptr;
    }

    const std::string levelID = separator == 0 ? SaveLevelID(runtime, 0) : std::string(reference.substr(0, separator));
    const std::string guid(reference.substr(separator + 1));
    const auto level = m_saveData.levels.find(levelID);
    const bool recorded = level != m_saveData.levels.end();

    if(recorded)
    {
        if(const auto spawned = level->second.spawned.find(guid); spawned != level->second.spawned.end())
        {
            return &spawned->second.state.variables;
        }

        if(const auto object = level->second.objects.find(guid); object != level->second.objects.end())
        {
            return &object->second.variables;
        }
    }

    if(!create || levelID.empty())
    {
        return nullptr;
    }

    const std::optional<std::size_t> index = separator == 0 ? std::optional<std::size_t>(0) : runtime.GetLevelTable().IndexOf(levelID);
    const bool spawned = index && m_spawned.contains(runtime.GetEcsShadow()->LevelObjectID(static_cast<std::uint32_t>(*index), guid));
    SaveGames::LevelRecord& record = m_saveData.levels[levelID];
    return spawned ? &record.spawned[guid].state.variables : &record.objects[guid].variables;
}
