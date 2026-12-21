// ECS phase 7 (7c): gameplay-only entities spawned and destroyed during Play (GameRuntime::SpawnEntities, DestroyEntities).
#include "Engine/GameRuntime.h"
#include "Debug/StreamingTelemetry.h"
#include "Scene/FileSceneAssetCatalog.h"

#include "Core/Log.h"
#include "Ecs/Registry.h"
#include "Physics/RuntimePoseSnapshot.h"
#include "Renderer/Renderer.h"
#include "Scene/SceneEcsComponents.h"
#include "Scene/SceneEcsShadow.h"
#include "assets/AssetID.h"

#include <algorithm>
#include <cmath>
#include <exception>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace
{
bool IsFiniteTransform(const Transform& transform)
{
    const Vector3* parts[] = {&transform.position, &transform.rotation, &transform.scale};

    for(const Vector3* part : parts)
    {
        if(!std::isfinite(part->x) || !std::isfinite(part->y) || !std::isfinite(part->z))
        {
            return false;
        }
    }

    return true;
}

Physics::Pose CharacterPose(const Physics::ScenePhysicsSession::CharacterMotion& character)
{
    return {character.position, {0.0f, std::sin(character.yaw * 0.5f), 0.0f, std::cos(character.yaw * 0.5f)}};
}
}

PhysicsSimulationController::Placement GameRuntime::RecordedPlacement(const std::string& id, const SaveGames::ObjectRecord& record)
{
    PhysicsSimulationController::Placement placement{id, std::nullopt, std::nullopt};

    if(record.body)
    {
        const SaveGames::BodyState& body = *record.body;
        placement.body = Physics::Body::Motion{{body.position, {body.orientation[0], body.orientation[1], body.orientation[2], body.orientationW}},
            body.linearVelocity, body.angularVelocity, body.awake};
    }

    if(record.character)
    {
        placement.character = {record.character->position, record.character->yaw, record.character->verticalVelocity};
    }

    return placement;
}

bool GameRuntime::SpawnEntities(FileSceneRuntime& runtime, std::span<const SpawnRequest> requests, std::vector<Ecs::Entity>& spawned,
    std::string& error, Renderer* renderer, FileSceneAssetCatalog* catalog)
{
    spawned.clear();
    SceneEcsShadow* shadow = runtime.GetEcsShadow();

    if(!IsActive() || runtime.GetRuntimeIdentity() != m_runtimeIdentity)
    {
        error = "Spawning requires an active Game Play session on its runtime scene.";
        return false;
    }

    // Spawning happens between frames, never from script code.
    if(m_dispatching)
    {
        error = "Entities cannot be spawned while scripts run.";
        return false;
    }

    if(!shadow || shadow->Generation() != m_objects.registryGeneration)
    {
        error = "Spawning requires the session's registry (ECS gameplay).";
        return false;
    }

    // ECS phase 8 (8c, 19.4): spawned entities are resident; the runtime's authored entities, the session's spawned ones and the
    // batch share the resident cap. Nothing is created when the batch does not fit.
    const std::size_t resident = shadow->AuthoredCount() + m_spawned.size();

    if(requests.size() > MaximumResidentEntities - (std::min)(resident, MaximumResidentEntities))
    {
        error = "Spawning " + std::to_string(requests.size()) + " entities would exceed the resident cap: the runtime holds " +
            std::to_string(resident) + " of at most " + std::to_string(MaximumResidentEntities) + " resident entities.";
        return false;
    }

    // 8j: the batch's runtime slots must all be free now (slots never grow during Play: that would be a structural change).
    const std::size_t slotRequests = static_cast<std::size_t>(std::count_if(requests.begin(), requests.end(),
        [](const SpawnRequest& request) { return request.holdsSlot; }));

    if(slotRequests != 0)
    {
        if(!renderer)
        {
            error = "Spawned entities that hold render slots need the renderer.";
            return false;
        }

        const std::size_t free = runtime.RuntimeSlotCapacity(*renderer);

        if(slotRequests > free)
        {
            error = "Spawning " + std::to_string(slotRequests) + " slot-holding entities needs as many free render slots; " +
                std::to_string(free) + " are free.";
            return false;
        }
    }

    // 1. Validation and preparation: ids, physics objects and script modules. Nothing changes yet (a compiled module stays
    // cached for the session, as at Start).
    struct Prepared
    {
        std::string guid;
        std::string id;
        bool physics = false;
        bool script = false;
        Scripting::ModuleID module = 0;
    };

    const std::size_t levelCount = (std::max)(shadow->Levels().size(), std::size_t{1});
    std::vector<Prepared> prepared(requests.size());
    SceneDocument physicsObjects;

    for(std::size_t index = 0; index < requests.size(); ++index)
    {
        const SpawnRequest& request = requests[index];
        Prepared& entry = prepared[index];
        const std::string label = "'" + request.name + "'";

        if(request.levelIndex >= levelCount)
        {
            error = "Spawned entity " + label + " names level " + std::to_string(request.levelIndex) + ", which the scene does not have.";
            return false;
        }

        if(!IsFiniteTransform(request.transform))
        {
            error = "Spawned entity " + label + " needs a finite transform.";
            return false;
        }

        // ECS phase 9 (9c-4): a mesh is drawn in a runtime slot, its materials resolved by the scene's catalog.
        if(!request.meshReference.empty() && (!request.holdsSlot || !catalog))
        {
            error = "Spawned entity " + label + " names a mesh: it needs a render slot (holdsSlot) and the scene's catalog.";
            return false;
        }

        if(request.meshReference.empty() && (!request.materialReference.empty() || !request.materialSlotBindings.empty()))
        {
            error = "Spawned entity " + label + " names materials without a mesh.";
            return false;
        }

        const auto guid = request.guid.empty() ? AssetID::Generate() : AssetID::Parse(request.guid);

        if(!guid)
        {
            error = "No GUID could be generated for spawned entity " + label + ".";
            return false;
        }

        entry.guid = guid->ToString();
        entry.id = shadow->LevelObjectID(request.levelIndex, entry.guid);

        if(m_spawned.contains(entry.id))
        {
            error = "Spawned entity " + label + " is already in the scene.";
            return false;
        }

        entry.physics = request.physics || request.triggerCollider || request.characterController;

        if(entry.physics)
        {
            SceneObjectDocument object;
            object.id = entry.id;
            object.name = request.name;
            object.transform = request.transform;
            object.physics = request.physics;
            object.triggerCollider = request.triggerCollider;
            object.characterController = request.characterController;
            physicsObjects.objects.push_back(std::move(object));
        }

        if(request.script && request.script->enabled)
        {
            entry.script = true;

            if(!ResolveScriptModule(*request.script, label, m_scriptSource, entry.module, error))
            {
                return false;
            }
        }
    }

    // 2. Physics (validate-then-commit inside the session; unpresented: spawned entities have no render slot).
    if(!physicsObjects.objects.empty() && !m_physics.AddObjects(m_physicsSession, physicsObjects, false, error))
    {
        return false;
    }

    // 7d: a spawned entity of a disabled level starts disabled (it has stepped never, so nothing ends).
    std::vector<std::string> disabledObjects;

    for(std::size_t index = 0; index < requests.size(); ++index)
    {
        if(prepared[index].physics && !runtime.GetLevelTable().IsActive(requests[index].levelIndex))
        {
            disabledObjects.push_back(prepared[index].id);
        }
    }

    if(!disabledObjects.empty() && !m_physics.SetObjectsEnabled(m_physicsSession, disabledObjects, false, error))
    {
        std::vector<std::string> ids;

        for(const SceneObjectDocument& object : physicsObjects.objects)
        {
            ids.push_back(object.id);
        }

        std::string ignored;
        m_physics.RemoveObjects(m_physicsSession, ids, ignored);
        return false;
    }

    // One that comes back is where it was, and moves as it did.
    std::vector<PhysicsSimulationController::Placement> placements;

    for(std::size_t index = 0; index < requests.size(); ++index)
    {
        if(requests[index].state && prepared[index].physics)
        {
            if(auto placement = RecordedPlacement(prepared[index].id, *requests[index].state); placement.body || placement.character)
            {
                placements.push_back(std::move(placement));
            }
        }
    }

    if(std::string placementError; !placements.empty() && !m_physics.SetPlacements(m_physicsSession, placements, placementError))
    {
        Log::Warning("Save state: " + placementError);
    }

    std::vector<Ecs::Entity> created;
    created.reserve(requests.size());
    std::vector<std::optional<RenderObjectID>> slots(requests.size());
    std::vector<std::optional<Physics::Pose>> poses(requests.size());
    const auto rollBack = [&]
    {
        for(const std::optional<RenderObjectID>& slot : slots)
        {
            if(slot)
            {
                // Never presented to the GPU: free again once any frame completes.
                runtime.ReleaseRuntimeSlot(*slot, 0, renderer);
            }
        }

        for(const Ecs::Entity entity : created)
        {
            if(entity.index < m_objects.objectIDs.size())
            {
                m_objects.objectIDs[entity.index].clear();
                m_objects.requests[entity.index] = {};
            }

            shadow->DestroyRuntimeEntity(entity);
            runtime.AcceptRuntimeLightChange();
        }

        std::vector<std::string> ids;

        for(const SceneObjectDocument& object : physicsObjects.objects)
        {
            ids.push_back(object.id);
        }

        std::string ignored;

        if(!ids.empty() && !m_physics.RemoveObjects(m_physicsSession, ids, ignored))
        {
            Log::Error("Spawn rollback could not remove its physics objects: " + ignored);
        }
    };

    // 3. Entities: the runtime entity, its world transform and components; its script slot is its entity index.
    try
    {
        m_spawned.reserve(m_spawned.size() + requests.size());
        m_scriptInstances.reserve(m_scriptInstances.size() + requests.size());
        Ecs::Registry& registry = shadow->MutableRegistry();

        for(std::size_t index = 0; index < requests.size(); ++index)
        {
            const SpawnRequest& request = requests[index];
            const Ecs::Entity entity = shadow->CreateRuntimeEntity(request.levelIndex, prepared[index].guid, request.name);
            created.push_back(entity);
            const PhysicsSimulationController::Placement placement = request.state ? RecordedPlacement(prepared[index].id, *request.state) :
                PhysicsSimulationController::Placement{};
            poses[index] = placement.body ? std::optional<Physics::Pose>(placement.body->pose) :
                placement.character ? std::optional<Physics::Pose>(CharacterPose(*placement.character)) : std::nullopt;
            const Matrix4 world = poses[index] ? Physics::ComposeRuntimeModelMatrix(*poses[index], request.transform.scale) :
                request.transform.GetModelMatrix();
            registry.Add(entity, SceneEcs::WorldTransform{world, world});

            if(request.physics)
            {
                registry.Add(entity, *request.physics);
            }

            if(request.triggerCollider)
            {
                registry.Add(entity, *request.triggerCollider);
            }

            if(request.characterController)
            {
                registry.Add(entity, *request.characterController);
            }

            if(request.script)
            {
                registry.Add(entity, *request.script);
            }

            if(request.saveState)
            {
                registry.Add(entity, *request.saveState);
            }

            if(request.light)
            {
                registry.Add(entity, *request.light);
                runtime.AcceptRuntimeLightChange();
            }

            if(request.holdsSlot)
            {
                slots[index] = runtime.TakeRuntimeSlot(entity, request.transform);

                if(!slots[index])
                {
                    throw std::runtime_error("no free render slot is left");
                }

                if(poses[index])
                {
                    runtime.PresentRuntimeSlot(*slots[index], poses[index]);
                }

                // ECS phase 9 (9c-4): a drawn spawn's slot is presented pending; the Engine's spawn residency draws it. 9c-5: a
                // registered material not admitted yet defers the binding (the spawn residency admits it first).
                if(!request.meshReference.empty())
                {
                    registry.Add(entity, SceneEcs::MeshRenderer{request.meshReference, request.materialReference,
                        {request.materialSlotBindings.begin(), request.materialSlotBindings.end()}});
                    std::vector<std::string> references{request.materialReference};

                    for(const auto& [slotID, reference] : request.materialSlotBindings)
                    {
                        references.push_back(reference);
                    }

                    bool admitted = true;

                    for(const std::string& reference : references)
                    {
                        std::string referenceError;

                        if(!catalog->ValidateMetadataMaterialReference(reference, &referenceError))
                        {
                            throw std::runtime_error("'" + request.name + "' names an unusable material: " + referenceError);
                        }

                        admitted = admitted && (reference.empty() || catalog->FindPublishedMaterial(reference, *renderer));
                    }

                    std::string pendingError;
                    const bool presented = admitted ? runtime.PresentRuntimeSlotPending(*slots[index], *catalog, pendingError) :
                        runtime.AwaitRuntimeSlotBinding(*slots[index], pendingError);

                    if(!presented)
                    {
                        throw std::runtime_error("'" + request.name + "' cannot be drawn: " + pendingError);
                    }
                }
            }

            // A reused entity index starts without the previous entity's cached id and requests.
            if(entity.index < m_objects.objectIDs.size())
            {
                m_objects.objectIDs[entity.index].clear();
                m_objects.requests[entity.index] = {};
            }

            // The table resolves against the runtime only while it is set (between dispatches it is not).
            m_objects.runtime = &runtime;
            const bool resolved = m_objects.Ensure(entity) && m_objects.objectIDs[entity.index] == prepared[index].id;
            m_objects.runtime = nullptr;

            if(!resolved)
            {
                throw std::runtime_error("the spawned entity's id does not resolve");
            }
        }
    }
    catch(const std::exception& exception)
    {
        m_objects.runtime = nullptr;
        rollBack();
        error = std::string("Spawning failed: ") + exception.what();
        return false;
    }

    // 4. Script instances (constructors run script code, as at Start).
    std::vector<ScriptInstance> instances;

    for(std::size_t index = 0; index < requests.size(); ++index)
    {
        if(!prepared[index].script)
        {
            continue;
        }

        if(instances.empty())
        {
            m_scripts->SetObjectResolver(&m_objects);
            m_scripts->SetAudioService(&m_audio);
            m_objects.runtime = &runtime;
        }

        const SpawnRequest& request = requests[index];
        const std::string label = "'" + request.name + "' (" + request.script->className + ")";
        Scripting::InstanceID instance = 0;
        const auto result = m_scripts->CreateInstance(prepared[index].module, request.script->className, created[index].index, instance);

        if(result.status != Scripting::Status::Finished)
        {
            for(const ScriptInstance& constructed : instances)
            {
                m_scripts->ReleaseInstance(constructed.instance);
            }

            m_objects.runtime = nullptr;
            rollBack();
            error = "Script " + label + " failed to construct" +
                (result.diagnostics.empty() ? std::string(".") : ": " + result.diagnostics.front().text);
            return false;
        }

        instances.push_back({instance, created[index].index, label, false, false});
        instances.back().level = request.levelIndex;
        instances.back().startDeferred = !runtime.GetLevelTable().IsActive(request.levelIndex);
    }

    m_objects.runtime = nullptr;

    // 5. Commit (reserved above: nothing below allocates beyond the reservations but the map nodes, which are reserved buckets
    // plus one node each; a failure there is reported after the fact, never half-applied to physics).
    const std::size_t firstInstance = m_scriptInstances.size();
    m_scriptInstances.insert(m_scriptInstances.end(), instances.begin(), instances.end());

    for(std::size_t index = 0; index < requests.size(); ++index)
    {
        m_spawned.emplace(prepared[index].id, SpawnedEntity{created[index], requests[index].transform.scale, prepared[index].physics,
            requests[index].light.has_value(), slots[index], requests[index].transform, poses[index]});
    }

    spawned = created;
    // 8d: the spawn is a structural change for watched EntityRefs (recorded, delivered when the next frame drains).
    runtime.RecordEntityAvailability();
    RunScriptCallbacks(runtime, Scripting::Lifecycle::Start, firstInstance, m_scriptInstances.size());
    error.clear();
    return true;
}

bool GameRuntime::DestroyEntities(FileSceneRuntime& runtime, std::span<const Ecs::Entity> entities, std::string& error,
    Renderer* renderer)
{
    SceneEcsShadow* shadow = runtime.GetEcsShadow();

    if(!IsActive() || runtime.GetRuntimeIdentity() != m_runtimeIdentity || !shadow ||
        shadow->Generation() != m_objects.registryGeneration)
    {
        error = "Destroying spawned entities requires their active Game Play session.";
        return false;
    }

    if(m_dispatching)
    {
        error = "Entities cannot be destroyed while scripts run.";
        return false;
    }

    // Validation: every entity is one of this session's spawned entities, once.
    std::vector<std::string> ids;
    std::vector<std::string> physicsIDs;
    std::set<std::uint32_t> slots;

    for(const Ecs::Entity entity : entities)
    {
        const std::string id = shadow->IsRuntimeEntity(entity) ? shadow->EntityRuntimeID(entity) : std::string();
        const auto found = m_spawned.find(id);

        if(id.empty() || found == m_spawned.end() || found->second.entity != entity)
        {
            error = "Only entities spawned in this Game Play session can be destroyed.";
            return false;
        }

        if(!slots.insert(entity.index).second)
        {
            error = "An entity is named twice in one destruction.";
            return false;
        }

        ids.push_back(id);

        if(found->second.physics)
        {
            physicsIDs.push_back(id);
        }

        if(found->second.slot && !renderer)
        {
            error = "Destroying entities that hold render slots needs the renderer.";
            return false;
        }
    }

    // 1. Scripts: OnStop for each started instance (as at Stop), then the instances.
    for(std::size_t index = 0; index < m_scriptInstances.size(); ++index)
    {
        if(slots.contains(m_scriptInstances[index].slot))
        {
            RunScriptCallbacks(runtime, Scripting::Lifecycle::Stop, index, index + 1);
            m_scripts->ReleaseInstance(m_scriptInstances[index].instance);
        }
    }

    std::erase_if(m_scriptInstances, [&](const ScriptInstance& instance) { return slots.contains(instance.slot); });

    // 2. Physics: their contacts and overlaps end (End and Exit events with the next step).
    if(!physicsIDs.empty() && !m_physics.RemoveObjects(m_physicsSession, physicsIDs, error))
    {
        error = "Spawned entities' physics could not be removed: " + error;
        return false;
    }

    // 3. Entities (their indices may be reused: the cached ids and requests go with them).
    for(std::size_t index = 0; index < entities.size(); ++index)
    {
        const Ecs::Entity entity = entities[index];

        if(entity.index < m_objects.objectIDs.size())
        {
            m_objects.objectIDs[entity.index].clear();
            m_objects.requests[entity.index] = {};
        }

        // 8j: the slot rests until the last frame that may have read it completes.
        if(const auto spawnedEntity = m_spawned.find(ids[index]); spawnedEntity != m_spawned.end() && spawnedEntity->second.slot)
        {
            runtime.ReleaseRuntimeSlot(*spawnedEntity->second.slot, FileSceneRuntime::LastSubmissionFence(*renderer), renderer);
        }

        if(shadow->Registry().Has<LightComponent>(entity))
        {
            runtime.AcceptRuntimeLightChange();
        }

        shadow->DestroyRuntimeEntity(entity);
        m_spawned.erase(ids[index]);
    }

    // 8d: recorded for watched EntityRefs (delivered when the next frame drains).
    runtime.RecordEntityAvailability();
    error.clear();
    return true;
}

std::vector<std::string> GameRuntime::LevelPhysicsObjects(FileSceneRuntime& runtime, std::uint32_t levelIndex) const
{
    std::vector<std::string> objects;
    SceneEcsShadow* shadow = runtime.GetEcsShadow();

    if(!shadow)
    {
        return objects;
    }

    Ecs::Registry& registry = shadow->MutableRegistry();
    registry.Each<SceneEcs::LevelOwner>([&](Ecs::Entity entity, const SceneEcs::LevelOwner& owner)
    {
        if(owner.levelIndex == levelIndex && !runtime.IsObjectRemoved(entity) && (registry.Has<Physics::PhysicsComponent>(entity) ||
            registry.Has<Physics::TriggerColliderComponent>(entity) || registry.Has<Physics::CharacterControllerComponent>(entity)))
        {
            objects.push_back(shadow->EntityRuntimeID(entity));
        }
    });
    SceneEcsShadow::CountRegistryRead();
    return objects;
}

std::uint32_t GameRuntime::LevelOfSlot(FileSceneRuntime& runtime, std::uint32_t slot) const
{
    SceneEcsShadow* shadow = runtime.GetEcsShadow();

    if(!shadow)
    {
        return 0;
    }

    const Ecs::Entity entity = shadow->Registry().EntityAt(slot);
    const auto* owner = entity != Ecs::NullEntity ? shadow->Registry().TryGet<SceneEcs::LevelOwner>(entity) : nullptr;
    return owner ? owner->levelIndex : 0;
}

bool GameRuntime::SetLevelEnabled(FileSceneRuntime& runtime, std::uint32_t levelIndex, bool enabled, std::string& error)
{
    SceneEcsShadow* shadow = runtime.GetEcsShadow();

    if(!IsActive() || runtime.GetRuntimeIdentity() != m_runtimeIdentity || !shadow)
    {
        error = "Level enable and disable require an active Game Play session.";
        return false;
    }

    if(m_dispatching)
    {
        error = "Levels cannot be enabled or disabled while scripts run.";
        return false;
    }

    if(levelIndex == 0 || levelIndex >= (std::max)(shadow->Levels().size(), std::size_t{1}))
    {
        error = "Level " + std::to_string(levelIndex) + " is not a Local Level of this World.";
        return false;
    }

    if(enabled == IsLevelEnabled(runtime, levelIndex))
    {
        error.clear();
        return true;
    }

    // D4: the level's bodies, triggers and controllers.
    const std::vector<std::string> objects = LevelPhysicsObjects(runtime, levelIndex);

    if(!objects.empty() && !m_physics.SetObjectsEnabled(m_physicsSession, objects, enabled, error))
    {
        return false;
    }

    // D12: its scripts pause (RunScriptUpdates skips the level) or resume; an instance that never started starts now.
    runtime.SetLevelActive(levelIndex, enabled);

    if(!enabled)
    {
        SetLevelAudio(runtime, levelIndex, false);
        error.clear();
        return true;
    }

    for(std::size_t index = 0; index < m_scriptInstances.size(); ++index)
    {
        ScriptInstance& script = m_scriptInstances[index];

        if(script.level == levelIndex && script.startDeferred)
        {
            script.startDeferred = false;
            RunScriptCallbacks(runtime, Scripting::Lifecycle::Start, index, index + 1);
        }
    }

    SetLevelAudio(runtime, levelIndex, true);
    error.clear();
    return true;
}

void GameRuntime::WarnBodiesOutsideLevels(FileSceneRuntime& runtime,
    const std::function<bool(std::uint32_t level, const Vector3&)>& outside)
{
    SceneEcsShadow* shadow = runtime.GetEcsShadow();

    if(!IsActive() || !shadow || m_dispatching)
    {
        return;
    }

    Ecs::Registry& registry = shadow->MutableRegistry();
    registry.Each<Physics::PhysicsComponent>([&](Ecs::Entity entity, const Physics::PhysicsComponent& body)
    {
        const auto* owner = body.bodyType == Physics::BodyType::Dynamic ? registry.TryGet<SceneEcs::LevelOwner>(entity) : nullptr;

        if(!owner || owner->levelIndex == 0 || m_warnedLevels.contains(owner->levelIndex) || !IsLevelEnabled(runtime, owner->levelIndex))
        {
            return;
        }

        const std::string id = shadow->EntityRuntimeID(entity);
        const std::optional<Matrix4> world = PresentedWorldOf(runtime, id);

        if(world && outside(owner->levelIndex, {world->m[0][3], world->m[1][3], world->m[2][3]}))
        {
            m_warnedLevels.insert(owner->levelIndex);
            const auto* name = registry.TryGet<SceneEcs::Name>(entity);
            Log::Warning("'" + (name ? name->value : id) + "' is well outside the bounds of its Local Level. It unloads with that level; "
                "enlarge the level's bounds if that could be seen.");
        }
    });
}

void GameRuntime::FreezeWorldBodies(FileSceneRuntime& runtime, const std::function<bool(const Vector3&)>& held)
{
    SceneEcsShadow* shadow = runtime.GetEcsShadow();

    if(!IsActive() || !shadow || m_dispatching)
    {
        return;
    }

    std::vector<std::string> freeze;
    std::vector<std::string> release;
    Ecs::Registry& registry = shadow->MutableRegistry();
    const auto check = [&](Ecs::Entity entity)
    {
        const auto* owner = registry.TryGet<SceneEcs::LevelOwner>(entity);

        if(!owner || owner->levelIndex != 0 || runtime.IsObjectRemoved(entity))
        {
            return;
        }

        std::string id = shadow->EntityRuntimeID(entity);
        const std::optional<Matrix4> world = PresentedWorldOf(runtime, id);

        if(!world)
        {
            return;
        }

        const bool frozen = m_frozenBodies.contains(id);

        if(held({world->m[0][3], world->m[1][3], world->m[2][3]}) != frozen)
        {
            (frozen ? release : freeze).push_back(std::move(id));
        }
    };
    registry.Each<Physics::PhysicsComponent>([&](Ecs::Entity entity, const Physics::PhysicsComponent& body)
    {
        if(body.bodyType == Physics::BodyType::Dynamic)
        {
            check(entity);
        }
    });
    registry.Each<Physics::CharacterControllerComponent>([&](Ecs::Entity entity, const Physics::CharacterControllerComponent&)
    {
        check(entity);
    });
    std::string error;

    if(!freeze.empty() && m_physics.SetObjectsEnabled(m_physicsSession, freeze, false, error))
    {
        m_frozenBodies.insert(freeze.begin(), freeze.end());
    }

    if(!release.empty() && m_physics.SetObjectsEnabled(m_physicsSession, release, true, error))
    {
        for(const std::string& id : release)
        {
            m_frozenBodies.erase(id);
        }
    }

    if(!error.empty())
    {
        Log::Warning("World-owned bodies over an inactive Local Level: " + error);
    }
}

bool GameRuntime::OnLevelObjectsInserted(FileSceneRuntime& runtime, Renderer& renderer, std::uint32_t levelIndex,
    std::span<const SceneStructureDelta::PlacedObject> placed, std::string& error)
{
    SceneEcsShadow* shadow = runtime.GetEcsShadow();

    if(!IsActive() || runtime.GetRuntimeIdentity() != m_runtimeIdentity || !shadow || m_dispatching)
    {
        error = "A Play-time level commit requires its active Game Play session, outside script dispatch.";
        return false;
    }

    // 1. Physics: presented, disabled until the level is active.
    if(!m_physics.InsertPresentedObjects(m_physicsSession, runtime, renderer, placed, !runtime.GetLevelTable().IsActive(levelIndex), error))
    {
        return false;
    }

    StreamingTelemetry::PhaseClock parts;
    // What the game remembers of them, before their scripts exist.
    std::vector<Ecs::Entity> entities;

    for(const SceneStructureDelta::PlacedObject& entry : placed)
    {
        if(const Ecs::Entity entity = shadow->FindEntity(entry.object.id); entity != Ecs::NullEntity)
        {
            entities.push_back(entity);
        }
    }

    NoteAuthoredPlacements(runtime, entities);
    ApplyRecord(runtime, levelIndex, entities);

    // 2. Scripts: constructed now (as at Start), OnStart deferred to the level's activation; a paused level does not update.
    // The script host exists only once a script has been resolved: a game whose start had none creates it here, for the
    // level's first scripted object (ResolveScriptModule), so the services are set after that.
    std::vector<ScriptInstance> instances;

    for(const SceneStructureDelta::PlacedObject& entry : placed)
    {
        const SceneObjectDocument& object = entry.object;

        if(!object.script || !object.script->enabled)
        {
            continue;
        }

        const Ecs::Entity entity = shadow->FindEntity(object.id);

        if(runtime.IsObjectRemoved(entity))
        {
            continue;
        }

        const std::string label = "'" + object.name + "' (" + object.script->className + ")";
        Scripting::ModuleID module{};
        m_objects.runtime = &runtime;
        const bool resolved = entity != Ecs::NullEntity && m_objects.Ensure(entity);

        if(!resolved || !ResolveScriptModule(*object.script, label, m_scriptSource, module, error))
        {
            m_objects.runtime = nullptr;

            for(const ScriptInstance& constructed : instances)
            {
                m_scripts->ReleaseInstance(constructed.instance);
            }

            if(error.empty())
            {
                error = "A committed object's entity does not resolve: " + object.id;
            }

            return false;
        }

        m_scripts->SetObjectResolver(&m_objects);
        m_scripts->SetAudioService(&m_audio);
        Scripting::InstanceID instance = 0;
        const auto result = m_scripts->CreateInstance(module, object.script->className, entity.index, instance);
        m_objects.runtime = nullptr;

        if(result.status != Scripting::Status::Finished)
        {
            for(const ScriptInstance& constructed : instances)
            {
                m_scripts->ReleaseInstance(constructed.instance);
            }

            error = "Script " + label + " failed to construct" +
                (result.diagnostics.empty() ? std::string(".") : ": " + result.diagnostics.front().text);
            return false;
        }

        instances.push_back({instance, entity.index, label, false, false});
        instances.back().level = levelIndex;
        instances.back().startDeferred = !runtime.GetLevelTable().IsActive(levelIndex);
    }

    const std::size_t firstInstance = m_scriptInstances.size();
    m_scriptInstances.insert(m_scriptInstances.end(), instances.begin(), instances.end());
    std::vector<GameAudioSession::SceneSource> sources;

    for(const SceneStructureDelta::PlacedObject& entry : placed)
    {
        if(entry.object.audioSource && !runtime.IsObjectRemoved(shadow->FindEntity(entry.object.id)))
        {
            sources.push_back(DescribeSource(runtime, levelIndex, entry.object.id, entry.object.name, *entry.object.audioSource));
        }
    }

    m_audio.AddSceneSources(std::move(sources));
    ApplyRecordedAudio(runtime, levelIndex, entities);
    runtime.RecordEntityAvailability();
    parts.Mark(StreamingTelemetry::Sample::SessionScripts);

    // A level already active (not the batched path) starts its scripts now.
    if(runtime.GetLevelTable().IsActive(levelIndex))
    {
        RunScriptCallbacks(runtime, Scripting::Lifecycle::Start, firstInstance, m_scriptInstances.size());
    }

    error.clear();
    return true;
}

bool GameRuntime::OnLevelObjectsRemoving(FileSceneRuntime& runtime, std::span<const std::string> objectIDs, std::string& error)
{
    SceneEcsShadow* shadow = runtime.GetEcsShadow();

    if(!IsActive() || runtime.GetRuntimeIdentity() != m_runtimeIdentity || !shadow || m_dispatching)
    {
        error = "A Play-time level unload requires its active Game Play session, outside script dispatch.";
        return false;
    }

    std::set<std::uint32_t> slots;

    for(const std::string& id : objectIDs)
    {
        m_authoredPlacements.erase(id);
        m_turnedObjects.erase(id);
        const Ecs::Entity entity = shadow->FindEntity(id);
        runtime.ForgetRemovedObjects({&entity, 1});

        if(entity != Ecs::NullEntity)
        {
            slots.insert(entity.index);
        }
    }

    // Scripts: OnStop for each started instance (as at Stop), then the instances.
    for(std::size_t index = 0; index < m_scriptInstances.size(); ++index)
    {
        if(slots.contains(m_scriptInstances[index].slot))
        {
            RunScriptCallbacks(runtime, Scripting::Lifecycle::Stop, index, index + 1);
            m_scripts->ReleaseInstance(m_scriptInstances[index].instance);
        }
    }

    std::erase_if(m_scriptInstances, [&](const ScriptInstance& instance) { return slots.contains(instance.slot); });

    // The cached ids and requests of the entities (their indices may be reused).
    for(const std::uint32_t slot : slots)
    {
        if(slot < m_objects.objectIDs.size())
        {
            m_objects.objectIDs[slot].clear();
            m_objects.requests[slot] = {};
        }
    }

    m_audio.RemoveSceneSources(objectIDs);
    m_audio.RemoveAcousticObjects(objectIDs);
    // Physics: their contacts and overlaps end (End and Exit with the next step).
    return m_physics.RemovePresentedBodies(m_physicsSession, objectIDs, error);
}

bool GameRuntime::OnLevelObjectsRemoved(FileSceneRuntime& runtime, Renderer& renderer, std::span<const std::string> objectIDs,
    std::string& error)
{
    if(!m_physics.ForgetPresentedObjects(m_physicsSession, runtime, renderer, objectIDs, error))
    {
        return false;
    }

    runtime.RecordEntityAvailability();
    error.clear();
    return true;
}

void GameRuntime::ProcessScriptSpawns(FileSceneRuntime& runtime, Renderer& renderer, FileSceneAssetCatalog* catalog)
{
    const auto start = std::chrono::steady_clock::now();

    if(!m_objects.destroyQueue.empty())
    {
        std::vector<Ecs::Entity> entities = std::exchange(m_objects.destroyQueue, {});
        std::erase_if(entities, [&](Ecs::Entity entity) { return !runtime.GetEcsShadow()->Registry().IsAlive(entity); });
        std::string error;
        const auto authored = std::stable_partition(entities.begin(), entities.end(),
            [&](Ecs::Entity entity) { return runtime.GetEcsShadow()->IsRuntimeEntity(entity); });

        for(auto root = authored; root != entities.end(); ++root)
        {
            if(!DestroyAuthored(runtime, *root, error))
            {
                Log::Warning("World::Destroy: " + error);
            }
        }

        entities.erase(authored, entities.end());

        for(const Ecs::Entity entity : entities)
        {
            ForgetSavedSpawn(runtime, entity);
        }

        if(!entities.empty() && !DestroyEntities(runtime, entities, error, &renderer))
        {
            Log::Warning("World::Destroy: " + error);
        }

        std::erase_if(m_objects.spawnResults, [&](const auto& result)
        {
            return !runtime.GetEcsShadow()->Registry().IsAlive(result.second);
        });
    }

    std::size_t done = 0;

    // In order, one at least, the rest over later frames when they do not fit in a small part of this one.
    while(done < m_objects.spawnQueue.size() &&
        (done == 0 || std::chrono::steady_clock::now() - start < std::chrono::microseconds(500)))
    {
        const auto [handle, request] = std::move(m_objects.spawnQueue[done++]);
        std::vector<Ecs::Entity> created;
        std::string error;

        // Its level may have left since it was asked for.
        if(!runtime.GetLevelTable().IsLoaded(request.levelIndex))
        {
            continue;
        }

        if(SpawnEntities(runtime, {&request, 1}, created, error, &renderer, catalog) && !created.empty())
        {
            m_objects.spawnResults.emplace(handle, created.front());
        }
        else
        {
            Log::Warning("World::Spawn: '" + request.name + "' was not spawned: " + error);
        }
    }

    m_objects.spawnQueue.erase(m_objects.spawnQueue.begin(), m_objects.spawnQueue.begin() + static_cast<std::ptrdiff_t>(done));
}

bool GameRuntime::DestroyLevelSpawns(FileSceneRuntime& runtime, std::uint32_t levelIndex, Renderer& renderer, std::string& error)
{
    std::vector<Ecs::Entity> entities;

    for(const auto& [id, spawned] : m_spawned)
    {
        const auto* owner = runtime.GetEcsShadow()->Registry().TryGet<SceneEcs::LevelOwner>(spawned.entity);

        if(owner && owner->levelIndex == levelIndex)
        {
            entities.push_back(spawned.entity);
        }
    }

    return entities.empty() || DestroyEntities(runtime, entities, error, &renderer);
}

std::string GameRuntime::GetSpawnedEntityID(Ecs::Entity entity) const
{
    for(const auto& [id, spawned] : m_spawned)
    {
        if(spawned.entity == entity)
        {
            return id;
        }
    }

    return {};
}

void GameRuntime::PublishSpawnedPoses(FileSceneRuntime& runtime)
{
    SceneEcsShadow* shadow = runtime.GetEcsShadow();

    if(m_spawned.empty() || !shadow || shadow->Generation() != m_objects.registryGeneration)
    {
        return;
    }

    // The poses published with this frame's presentation; the previous world is the last frame's.
    const Physics::RuntimePoseSnapshot* poses = m_physics.GetPublishedUnpresentedPoses();
    Ecs::Registry& registry = shadow->MutableRegistry();

    for(auto& [id, spawned] : m_spawned)
    {
        const SceneEcs::WorldTransform* world = registry.TryGet<SceneEcs::WorldTransform>(spawned.entity);

        if(!world)
        {
            continue;
        }

        Matrix4 current = world->current;
        const Physics::Pose* pose = spawned.physics && poses ? poses->FindPose(id) : nullptr;

        if(pose)
        {
            spawned.pose = *pose;

            try
            {
                current = Physics::ComposeRuntimeModelMatrix(*pose, spawned.scale);
            }
            catch(const std::exception& exception)
            {
                Log::Warning("Spawned entity " + id + " keeps its last world: " + exception.what());
            }
        }

        registry.Replace(spawned.entity, SceneEcs::WorldTransform{current, world->current});

        // 8j: the runtime slot presents the published pose (a spawned root's world is its pose with its own scale).
        if(spawned.slot)
        {
            runtime.PresentRuntimeSlot(*spawned.slot, spawned.pose);
        }
    }
}

void GameRuntime::ForgetSpawnedEntities(FileSceneRuntime* runtime, std::uint64_t fence, Renderer* renderer) noexcept
{
    SceneEcsShadow* shadow = runtime ? runtime->GetEcsShadow() : nullptr;

    if(shadow)
    {
        for(const auto& [id, spawned] : m_spawned)
        {
            if(spawned.slot)
            {
                runtime->ReleaseRuntimeSlot(*spawned.slot, fence, renderer);
            }

            shadow->DestroyRuntimeEntity(spawned.entity);

            if(spawned.light)
            {
                runtime->AcceptRuntimeLightChange();
            }
        }
    }

    m_spawned.clear();
}
