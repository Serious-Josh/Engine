#include "Engine/ProbeVolumes.h"
#include "Engine/GameRuntime.h"
#include "Engine/FrameOrder.h"
#include "Engine/BakedReverbRuntime.h"
#include "Engine/PathingBakes.h"
#include "Engine/ReflectionBakes.h"
#include "Engine/AcousticGeometry.h"

#include <map>
#include <utility>
#include "Renderer/Renderer.h"
#include "Core/Log.h"
#include "Core/Input.h"

#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <map>
#include <tuple>
#include "Ecs/Registry.h"
#include "Scene/SceneEcsComponents.h"
#include "Scene/SceneEcsShadow.h"

namespace
{
std::string DescribeDiagnostic(const Scripting::Diagnostic& diagnostic)
{
    std::string location = diagnostic.section.empty() ? std::string("script") : diagnostic.section;

    if(diagnostic.line > 0)
    {
        location += "(" + std::to_string(diagnostic.line) + "," + std::to_string(diagnostic.column) + ")";
    }

    return location + ": " + diagnostic.severity + ": " + diagnostic.text;
}

// Logs every diagnostic and returns "<context>: <first error>" for the host's status message.
// AngelScript precedes compile errors with informational "Compiling ..." lines; they are logged
// but never chosen as the summary while an error exists.
std::string ReportScriptResult(const Scripting::Result& result, const std::string& context)
{
    std::string first;
    std::string firstError;

    for(const auto& diagnostic : result.diagnostics)
    {
        const auto text = DescribeDiagnostic(diagnostic);
        Log::Error(context + ": " + text);

        if(first.empty() && diagnostic.severity != "Stack")
        {
            first = text;
        }

        if(firstError.empty() && diagnostic.severity == "Error")
        {
            firstError = text;
        }
    }

    const auto& summary = firstError.empty() ? first : firstError;
    return summary.empty() ? context + "." : context + ": " + summary;
}

bool Succeeded(const Scripting::Result& result)
{
    return result.status == Scripting::Status::Finished;
}
}

bool GameRuntime::ObjectTable::IsValid(std::uint32_t slot) const
{
    return Present(slot);
}

Ecs::Entity GameRuntime::ObjectTable::EntityOf(std::uint32_t slot) const
{
    SceneEcsShadow* shadow = runtime ? runtime->GetEcsShadow() : nullptr;

    if(!shadow || runtime->GetRuntimeIdentity() != runtimeIdentity || shadow->Generation() != registryGeneration)
    {
        return Ecs::NullEntity;
    }

    return shadow->Registry().EntityAt(slot);
}

bool GameRuntime::ObjectTable::Present(std::uint32_t slot) const
{
    return EntityOf(slot) != Ecs::NullEntity && slot < objectIDs.size() && !objectIDs[slot].empty();
}

std::string GameRuntime::ObjectTable::GetReference(std::uint32_t slot) const
{
    const Ecs::Entity entity = EntityOf(slot);

    if(entity == Ecs::NullEntity)
    {
        return {};
    }

    const SceneEcsShadow& shadow = *runtime->GetEcsShadow();
    const auto* owner = shadow.Registry().TryGet<SceneEcs::LevelOwner>(entity);
    const std::size_t level = owner ? owner->levelIndex : 0;
    const auto* authored = shadow.Registry().TryGet<SceneEcs::EntityGuid>(entity);
    const auto* spawned = shadow.Registry().TryGet<SceneEcs::RuntimeEntity>(entity);
    const std::string guid = authored ? authored->id : spawned ? spawned->guid : std::string();
    // "level id/object id in its level"; a standalone scene has no level id.
    return (level < shadow.Levels().size() ? shadow.Levels()[level] : std::string()) + "/" + guid;
}

bool GameRuntime::ObjectTable::ResolveReference(std::string_view reference, std::uint32_t& slot)
{
    const std::size_t separator = reference.find('/');

    if(!runtime || runtime->GetRuntimeIdentity() != runtimeIdentity || separator == std::string_view::npos)
    {
        return false;
    }

    const Ecs::Entity entity = runtime->ResolveEntityRef({std::string(reference.substr(0, separator)),
        std::string(reference.substr(separator + 1))}, 0);

    if(entity == Ecs::NullEntity || !Ensure(entity))
    {
        return false;
    }

    slot = entity.index;
    return true;
}

std::uint64_t GameRuntime::ObjectTable::Spawn(std::uint32_t original, const float (&position)[3], const std::string& levelID)
{
    // A script that spawns without end stops here, not at the machine's memory.
    constexpr std::size_t MaximumQueued = 1024;
    const Ecs::Entity entity = EntityOf(original);
    const std::optional<std::size_t> level = levelID.empty() ? std::optional<std::size_t>(0) : runtime->GetLevelTable().IndexOf(levelID);
    const Transform* placed = runtime->GetRegistryLocalTransform(GetObjectKey(original));

    if(entity == Ecs::NullEntity || !level || !runtime->GetLevelTable().IsLoaded(*level) || !placed || spawnQueue.size() >= MaximumQueued)
    {
        return 0;
    }

    const Ecs::Registry& registry = runtime->GetEcsShadow()->Registry();
    const auto copy = [&]<typename Component>(std::optional<Component>& target)
    {
        if(const Component* source = registry.TryGet<Component>(entity))
        {
            target = *source;
        }
    };
    SpawnRequest request;
    request.levelIndex = static_cast<std::uint32_t>(*level);
    request.name = NameOf(original);
    request.transform = *placed;
    request.transform.position = {position[0], position[1], position[2]};
    copy(request.physics);
    copy(request.triggerCollider);
    copy(request.characterController);
    copy(request.script);
    copy(request.light);
    copy(request.saveState);

    if(const auto* mesh = registry.TryGet<SceneEcs::MeshRenderer>(entity); mesh && !mesh->meshReference.empty())
    {
        request.holdsSlot = true;
        request.meshReference = mesh->meshReference;
        request.materialReference = mesh->materialReference;
        request.materialSlotBindings = {mesh->materialSlotBindings.begin(), mesh->materialSlotBindings.end()};
    }

    spawnQueue.emplace_back(nextSpawn, std::move(request));
    return nextSpawn++;
}

std::uint64_t GameRuntime::ObjectTable::SpawnDecal(const Scripting::DecalSpawnRequest& request, const std::string& levelID)
{
    const std::optional<std::size_t> level = levelID.empty() ? std::optional<std::size_t>(0) : runtime->GetLevelTable().IndexOf(levelID);
    const Vector3 position(request.position[0], request.position[1], request.position[2]);
    const Vector3 normal(request.normal[0], request.normal[1], request.normal[2]);
    FileSceneRuntime::RuntimeDecalSpawn spawn;

    if(!level || !FileSceneRuntime::RuntimeDecalWorld(position, normal, request.size, 0.0f, spawn.world))
    {
        return 0;
    }

    spawn.material = request.material;
    spawn.owner = static_cast<std::uint32_t>(*level);
    spawn.lifetime = (std::max)(request.lifetime, 0.0f);
    return runtime->SpawnRuntimeDecal(spawn);
}

namespace
{
    // Decal phase P4: a script channel's place in the accumulation amounts, and its scale (wetness spans 0-2).
    std::size_t AccumulationChannelIndex(Scripting::AccumulationChannel channel)
    {
        return (std::min)(static_cast<std::size_t>(channel), Accumulation::ChannelCount - 1);
    }

    float AccumulationChannelScale(Scripting::AccumulationChannel channel)
    {
        return channel == Scripting::AccumulationChannel::Wet ? 127.5f : 255.0f;
    }
}

float GameRuntime::ObjectTable::ReadAccumulation(const float (&centre)[3], float radius, Scripting::AccumulationChannel channel)
    const
{
    // The mean of the centre and six points half the radius out along each axis.
    const Accumulation::Store& store = runtime->GetAccumulation();
    const std::size_t index = AccumulationChannelIndex(channel);
    const float offset = std::isfinite(radius) ? (std::max)(radius, 0.0f) * 0.5f : 0.0f;
    const std::array<std::array<float, 3>, 7> offsets = {{{0.0f, 0.0f, 0.0f}, {offset, 0.0f, 0.0f}, {-offset, 0.0f, 0.0f},
        {0.0f, offset, 0.0f}, {0.0f, -offset, 0.0f}, {0.0f, 0.0f, offset}, {0.0f, 0.0f, -offset}}};
    float sum = 0.0f;

    for(const auto& point : offsets)
    {
        sum += store.Read({centre[0] + point[0], centre[1] + point[1], centre[2] + point[2]})[index];
    }

    return sum / static_cast<float>(offsets.size());
}

bool GameRuntime::ObjectTable::WriteAccumulation(const float (&centre)[3], float radius, Scripting::AccumulationChannel channel,
    float amount)
{
    if(!std::isfinite(amount) || amount == 0.0f || !(radius > 0.0f))
    {
        return false;
    }

    // A positive amount adds (saturating), a negative one removes.
    Accumulation::Splat splat;
    splat.position = {centre[0], centre[1], centre[2]};
    splat.radius = radius;
    splat.mode = amount > 0.0f ? Accumulation::SplatMode::Add : Accumulation::SplatMode::Erase;
    const float scaled = std::fabs(amount) * AccumulationChannelScale(channel);
    splat.amounts[AccumulationChannelIndex(channel)] = static_cast<std::uint8_t>(std::clamp(std::lround(scaled), 1l, 255l));
    const std::uint32_t before = runtime->GetAccumulation().GetStatistics().splatsApplied;
    runtime->SplatAccumulation(std::span(&splat, 1));
    return runtime->GetAccumulation().GetStatistics().splatsApplied != before;
}

bool GameRuntime::ObjectTable::FadeDecal(std::uint64_t decal, float seconds)
{
    return runtime->FadeRuntimeDecal(decal, seconds);
}

bool GameRuntime::ObjectTable::IsDecalAlive(std::uint64_t decal) const
{
    return runtime->IsRuntimeDecalAlive(decal);
}

bool GameRuntime::ObjectTable::GetSpawned(std::uint64_t request, std::uint32_t& slot)
{
    const auto found = spawnResults.find(request);

    if(found == spawnResults.end() || EntityOf(found->second.index) != found->second || !Ensure(found->second))
    {
        return false;
    }

    slot = found->second.index;
    return true;
}

bool GameRuntime::ObjectTable::Destroy(std::uint32_t slot)
{
    const Ecs::Entity entity = EntityOf(slot);

    if(entity == Ecs::NullEntity || runtime->IsObjectRemoved(entity) || std::ranges::find(destroyQueue, entity) != destroyQueue.end())
    {
        return false;
    }

    destroyQueue.push_back(entity);
    return true;
}

std::uint32_t GameRuntime::ObjectTable::GenerationOf(std::uint32_t slot) const
{
    return EntityOf(slot).generation;
}

bool GameRuntime::ObjectTable::IsValidGeneration(std::uint32_t slot, std::uint32_t generation) const
{
    const Ecs::Entity entity = EntityOf(slot);
    return entity != Ecs::NullEntity && entity.generation == generation && Present(slot);
}

bool GameRuntime::ObjectTable::Ensure(Ecs::Entity entity)
{
    SceneEcsShadow* shadow = runtime ? runtime->GetEcsShadow() : nullptr;

    if(!shadow || !shadow->Registry().IsAlive(entity) || runtime->IsObjectRemoved(entity))
    {
        return false;
    }

    if(objectIDs.size() <= entity.index)
    {
        objectIDs.resize(static_cast<std::size_t>(entity.index) + 1);
        requests.resize(static_cast<std::size_t>(entity.index) + 1);
    }

    if(objectIDs[entity.index].empty())
    {
        objectIDs[entity.index] = shadow->EntityRuntimeID(entity);
    }

    return !objectIDs[entity.index].empty();
}

std::string GameRuntime::ObjectTable::NameOf(std::uint32_t slot) const
{
    const Ecs::Entity entity = EntityOf(slot);
    const auto* name = entity != Ecs::NullEntity ? runtime->GetEcsShadow()->Registry().TryGet<SceneEcs::Name>(entity) : nullptr;
    return name ? name->value : std::string();
}

const Physics::PhysicsComponent* GameRuntime::ObjectTable::PhysicsOf(std::uint32_t slot) const
{
    const Ecs::Entity entity = EntityOf(slot);
    return entity != Ecs::NullEntity ? runtime->GetEcsShadow()->Registry().TryGet<Physics::PhysicsComponent>(entity) : nullptr;
}

bool GameRuntime::ObjectTable::HasControllerComponent(std::uint32_t slot) const
{
    const Ecs::Entity entity = EntityOf(slot);
    return entity != Ecs::NullEntity && runtime->GetEcsShadow()->Registry().Has<Physics::CharacterControllerComponent>(entity);
}

std::string GameRuntime::ObjectTable::GetObjectKey(std::uint32_t slot) const
{
    return Present(slot) ? objectIDs[slot] : std::string();
}

std::string GameRuntime::ObjectTable::GetName(std::uint32_t slot) const
{
    return NameOf(slot);
}

std::optional<Matrix4> GameRuntime::ObjectTable::PresentedWorld(std::uint32_t slot) const
{
    // The accepted presentation pose: the current physics pose during gameplay.
    if(const auto index = RuntimeIndex(slot))
    {
        return runtime->GetScene().GetSlots().GetPresentationTransform(*index).currentModel;
    }

    // 7c: a spawned entity has no render object; its published pose is its WorldTransform.
    if(!Present(slot))
    {
        return std::nullopt;
    }

    const Ecs::Registry& registry = runtime->GetEcsShadow()->Registry();
    const Ecs::Entity entity = EntityOf(slot);
    const auto* world = registry.Has<SceneEcs::RuntimeEntity>(entity) ? registry.TryGet<SceneEcs::WorldTransform>(entity) : nullptr;
    return world ? std::optional<Matrix4>(world->current) : std::nullopt;
}

bool GameRuntime::ObjectTable::GetPosition(std::uint32_t slot, float (&position)[3]) const
{
    const auto world = PresentedWorld(slot);

    if(!world)
    {
        return false;
    }

    position[0] = world->m[0][3];
    position[1] = world->m[1][3];
    position[2] = world->m[2][3];
    return true;
}

bool GameRuntime::ObjectTable::HasRigidBody(std::uint32_t slot) const
{
    // Bodies exist only in the live simulation the session started; Static bodies are not scriptable.
    const auto* physics = PhysicsOf(slot);
    return physics && physics->bodyType != Physics::BodyType::Static && owner && owner->IsActive();
}

bool GameRuntime::ObjectTable::GetRigidBodyVelocity(std::uint32_t slot, float (&velocity)[3]) const
{
    if(!HasRigidBody(slot))
    {
        return false;
    }

    const std::optional<Vector3> value = owner->m_physics.GetBodyLinearVelocity(owner->m_physicsSession, objectIDs[slot]);

    if(!value)
    {
        return false;
    }

    velocity[0] = value->x;
    velocity[1] = value->y;
    velocity[2] = value->z;
    return true;
}

bool GameRuntime::ObjectTable::SetRigidBodyVelocity(std::uint32_t slot, const float (&velocity)[3], std::string& error)
{
    if(!HasRigidBody(slot))
    {
        error = "RigidBody is not valid.";
        return false;
    }

    // One that waits for the level under it leaves with the new velocity.
    if(owner->IsWaiting(objectIDs[slot]))
    {
        PhysicsSimulationController::Placement placement = owner->m_physics.GetPlacement(objectIDs[slot]);

        if(placement.body)
        {
            placement.body->linearVelocity = {velocity[0], velocity[1], velocity[2]};
            return owner->m_physics.SetPlacements(owner->m_physicsSession, {&placement, 1}, error);
        }
    }

    return owner->m_physics.SetBodyLinearVelocity(owner->m_physicsSession, objectIDs[slot], {velocity[0], velocity[1], velocity[2]},
        error);
}

bool GameRuntime::ObjectTable::IsRigidBodyTouching(std::uint32_t slot, std::uint32_t other) const
{
    return HasRigidBody(slot) && Present(other) && owner->m_physics.AreObjectsTouching(owner->m_physicsSession,
        objectIDs[slot], objectIDs[other]);
}

bool GameRuntime::ObjectTable::HasCharacterController(std::uint32_t slot) const
{
    // Controllers exist only in the live simulation the session started.
    return HasControllerComponent(slot) && owner && owner->IsActive();
}

bool GameRuntime::ObjectTable::MoveCharacter(std::uint32_t slot, const float (&velocity)[3], std::string& error)
{
    if(!HasCharacterController(slot) || slot >= requests.size())
    {
        error = "CharacterController is not valid.";
        return false;
    }

    if(!std::isfinite(velocity[0]) || !std::isfinite(velocity[1]) || !std::isfinite(velocity[2]))
    {
        error = "CharacterController.Move velocity must be finite.";
        return false;
    }

    if(velocity[1] != 0.0f)
    {
        error = "CharacterController.Move takes a horizontal velocity: y must be 0.";
        return false;
    }

    // The latest request of the frame wins; the native controller enforces its speed limit.
    requests[slot].velocity = {velocity[0], 0.0f, velocity[2]};
    requests[slot].moving = true;
    return true;
}

bool GameRuntime::ObjectTable::JumpCharacter(std::uint32_t slot, std::string& error)
{
    if(!HasCharacterController(slot) || slot >= requests.size())
    {
        error = "CharacterController is not valid.";
        return false;
    }

    requests[slot].jump = true;
    return true;
}

bool GameRuntime::ObjectTable::IsCharacterGrounded(std::uint32_t slot) const
{
    if(!HasCharacterController(slot))
    {
        return false;
    }

    // Published diagnostics describe the presented poses, never a newer unpublished step.
    const auto* diagnostics = owner->m_physics.GetPublishedCharacterDiagnostics();
    const auto* controller = diagnostics && diagnostics->sessionGeneration == owner->m_physicsSession ?
        diagnostics->Find(objectIDs[slot]) : nullptr;
    return controller && controller->ground.grounded;
}

namespace
{
int VirtualKey(Scripting::Key key)
{
    switch(key)
    {
    case Scripting::Key::W:
        return 'W';
    case Scripting::Key::A:
        return 'A';
    case Scripting::Key::S:
        return 'S';
    case Scripting::Key::D:
        return 'D';
    case Scripting::Key::Space:
        return VK_SPACE;
    }

    return 0;
}
}

std::optional<RenderObjectID> GameRuntime::ObjectTable::RuntimeIndex(std::uint32_t slot) const
{
    if(!Present(slot))
    {
        return std::nullopt;
    }

    // The object mapping joins the entity's id to its runtime slot (the transform system's RenderSlot may not have synced yet).
    const auto& mapping = runtime->GetObjectMapping().idToRuntimeIndex;
    const auto found = mapping.find(objectIDs[slot]);

    if(found == mapping.end() || found->second >= runtime->GetScene().GetSlots().Count())
    {
        return std::nullopt;
    }

    return found->second;
}

bool GameRuntime::ObjectTable::GetCharacterYaw(std::uint32_t slot, float& yaw) const
{
    if(!HasCharacterController(slot))
    {
        return false;
    }

    const auto current = owner->m_physics.GetCharacterYaw(objectIDs[slot]);
    yaw = current.value_or(0.0f);
    return current.has_value();
}

bool GameRuntime::ObjectTable::SetCharacterYaw(std::uint32_t slot, float yaw, std::string& error)
{
    if(!HasCharacterController(slot))
    {
        error = "CharacterController is not valid.";
        return false;
    }

    // One that waits for the level under it can still look around.
    if(owner->IsWaiting(objectIDs[slot]))
    {
        PhysicsSimulationController::Placement placement = owner->m_physics.GetPlacement(objectIDs[slot]);

        if(placement.character)
        {
            placement.character->yaw = yaw;
            return owner->m_physics.SetPlacements(owner->m_physicsSession, {&placement, 1}, error);
        }
    }

    // Immediate: the next publication presents it in this frame, with or without a fixed step.
    return owner->m_physics.SetCharacterYaw(owner->m_physicsSession, objectIDs[slot], yaw, error);
}

bool GameRuntime::ObjectTable::FindChild(std::uint32_t slot, std::string_view name, std::uint32_t& child)
{
    // The first direct child with that exact name in document order: the matching child with the smallest DocumentOrder key.
    const Ecs::Entity parent = EntityOf(slot);

    if(parent == Ecs::NullEntity)
    {
        return false;
    }

    const Ecs::Registry& registry = runtime->GetEcsShadow()->Registry();
    const auto* links = registry.TryGet<SceneEcs::Children>(parent);
    Ecs::Entity best = Ecs::NullEntity;
    std::uint64_t bestKey = 0;

    for(Ecs::Entity entity = links ? links->firstChild : Ecs::NullEntity; entity != Ecs::NullEntity;
        entity = registry.Get<SceneEcs::Children>(entity).nextSibling)
    {
        const auto* childName = registry.TryGet<SceneEcs::Name>(entity);
        const auto* order = registry.TryGet<SceneEcs::DocumentOrder>(entity);

        if(childName && order && childName->value == name && !runtime->IsObjectRemoved(entity) &&
            (best == Ecs::NullEntity || order->key < bestKey))
        {
            best = entity;
            bestKey = order->key;
        }
    }

    const bool found = best != Ecs::NullEntity && Ensure(best);
    child = found ? best.index : 0;

    return found;
}

bool GameRuntime::ObjectTable::FindObject(std::string_view name, std::uint32_t& slot)
{
    if(!runtime || runtime->GetRuntimeIdentity() != runtimeIdentity)
    {
        return false;
    }

    // The first object with that exact name in document order (levels first, as the registry orders them).
    SceneEcsShadow* shadow = runtime->GetEcsShadow();

    if(!shadow || shadow->Generation() != registryGeneration)
    {
        return false;
    }

    Ecs::Registry& registry = shadow->MutableRegistry();
    Ecs::Entity best = Ecs::NullEntity;
    std::pair<std::uint32_t, std::uint64_t> bestKey{};
    registry.Each<SceneEcs::Name>([&](Ecs::Entity entity, const SceneEcs::Name& objectName)
    {
        // 7c: scripts never find a spawned (undrawn) entity.
        if(objectName.value != name || registry.Has<SceneEcs::RuntimeEntity>(entity) || runtime->IsObjectRemoved(entity))
        {
            return;
        }

        const auto* owner = registry.TryGet<SceneEcs::LevelOwner>(entity);
        const auto* order = registry.TryGet<SceneEcs::DocumentOrder>(entity);
        const std::pair<std::uint32_t, std::uint64_t> key{owner ? owner->levelIndex : 0u, order ? order->key : 0u};

        if(best == Ecs::NullEntity || key < bestKey)
        {
            best = entity;
            bestKey = key;
        }
    });
    const bool found = best != Ecs::NullEntity && Ensure(best);
    slot = found ? best.index : 0;

    return found;
}

bool GameRuntime::ObjectTable::GetLocalRotation(std::uint32_t slot, float (&rotation)[3]) const
{
    const auto index = RuntimeIndex(slot);

    if(!index)
    {
        return false;
    }

    const auto& scene = runtime->GetScene();
    const auto& runtimeLocal = scene.GetSlots().GetRuntimeLocalTransform(*index);
    const Vector3 value = runtimeLocal ? runtimeLocal->rotation : scene.GetSlots().GetLocalTransform(*index).rotation;
    rotation[0] = value.x;
    rotation[1] = value.y;
    rotation[2] = value.z;
    return true;
}

bool GameRuntime::ObjectTable::SetLocalRotation(std::uint32_t slot, const float (&rotation)[3], std::string& error)
{
    const auto index = RuntimeIndex(slot);

    if(!Present(slot) || !index)
    {
        error = "SceneObject is not valid.";
        return false;
    }

    if(PhysicsOf(slot) || HasControllerComponent(slot))
    {
        error = "A physics-driven object cannot be rotated with SetLocalRotation; use CharacterController.SetYaw.";
        return false;
    }

    if(!std::isfinite(rotation[0]) || !std::isfinite(rotation[1]) || !std::isfinite(rotation[2]))
    {
        error = "SetLocalRotation requires finite Euler angles.";
        return false;
    }

    // Runtime-only local transform: position and scale stay as authored (or as last set).
    const auto& scene = runtime->GetScene();
    Transform local = scene.GetSlots().GetRuntimeLocalTransform(*index).value_or(scene.GetSlots().GetLocalTransform(*index));
    local.rotation = {rotation[0], rotation[1], rotation[2]};

    if(owner)
    {
        owner->m_turnedObjects.insert(objectIDs[slot]);
    }

    return runtime->SetRuntimeLocalTransform(*index, local, &error);
}

bool GameRuntime::ObjectTable::GetForward(std::uint32_t slot, float (&forward)[3]) const
{
    const auto presented = PresentedWorld(slot);

    if(!presented)
    {
        return false;
    }

    // Local +Z of the presented world transform (the camera view direction convention).
    const Matrix4& world = *presented;
    const Vector3 axis{world.m[0][2], world.m[1][2], world.m[2][2]};
    const float length = std::sqrt(axis.x * axis.x + axis.y * axis.y + axis.z * axis.z);

    if(!(length > 0.0f) || !std::isfinite(length))
    {
        return false;
    }

    forward[0] = axis.x / length;
    forward[1] = axis.y / length;
    forward[2] = axis.z / length;
    return true;
}

void GameRuntime::GameplayInput::GetMouseDelta(float (&delta)[2]) const
{
    // Raw pixels, never scaled by frame time; only while the host granted the cursor lock.
    const bool available = input && cursorCaptured;
    delta[0] = available ? static_cast<float>(input->GetRawMouseDeltaX()) : 0.0f;
    delta[1] = available ? static_cast<float>(input->GetRawMouseDeltaY()) : 0.0f;
}

void GameRuntime::GameplayInput::SetCursorLocked(bool locked)
{
    if(cursorLockRequest)
    {
        *cursorLockRequest = locked;
    }
}

bool GameRuntime::GameplayInput::IsKeyDown(Scripting::Key key) const
{
    return input && input->IsKeyDown(VirtualKey(key));
}

bool GameRuntime::GameplayInput::WasKeyPressed(Scripting::Key key) const
{
    return input && input->WasKeyPressed(VirtualKey(key));
}

bool GameRuntime::Start(FileSceneRuntime& runtime, Renderer& renderer, bool requireMainCamera,
    std::uint32_t viewWidth, std::uint32_t viewHeight, std::string& error, const ScriptModuleSource& scripts)
{
    if(IsActive())
    {
        error = "Game Play is already running.";
        return false;
    }

    // A session whose simulation was ended outside Stop is stale; Engine teardown paths call Stop
    // first, so only direct controller use reaches here. Its scripts are released without OnStop.
    ForgetSpawnedEntities(runtime.GetRuntimeIdentity() == m_runtimeIdentity ? &runtime : nullptr,
        FileSceneRuntime::LastSubmissionFence(renderer), &renderer);
    ReleaseScripts();
    m_audio.End();
    m_running = false;

    m_physicsSession = 0;
    m_frozenBodies.clear();
    m_warnedLevels.clear();
    m_authoredPlacements.clear();
    m_turnedObjects.clear();
    m_failedRestores.clear();
    runtime.RestoreRemovedObjects();
    m_saveData = m_nextSave ? std::move(*m_nextSave) : SaveGames::Data{};
    m_nextSave.reset();
    m_scriptFault.clear();
    m_cursorLockRequested = false;
    RenderView view;

    // The camera is checked first so a missing Main Camera never starts a simulation.
    if(requireMainCamera && !ResolveMainCameraView(runtime, viewWidth, viewHeight, view, &error))
    {
        error = "No usable Main Camera: " + error;
        return false;
    }

    // Scripts compile and validate before anything starts; an invalid script never starts physics.
    std::vector<PendingScript> pending;

    if(!PrepareScripts(runtime, scripts, pending, error))
    {
        ReleaseScripts();
        return false;
    }

    const auto started = m_physics.Start(runtime, renderer);

    if(started.status != PhysicsSimulationController::Status::Started)
    {
        ReleaseScripts();
        error = started.message;
        return false;
    }

    // 7d: levels that begin disabled are disabled before the first step (no contact or overlap exists yet, so no event). 8a: the
    // activity flag is the level table's.
    const std::set<std::uint32_t> initiallyDisabled = std::exchange(m_initiallyDisabledLevels, {});

    for(const std::uint32_t level : initiallyDisabled)
    {
        SceneEcsShadow* shadow = runtime.GetEcsShadow();
        const std::size_t levelCount = shadow ? (std::max)(shadow->Levels().size(), std::size_t{1}) : 1;
        const std::vector<std::string> objects = level != 0 && level < levelCount ? LevelPhysicsObjects(runtime, level) :
            std::vector<std::string>{};

        if(level == 0 || level >= levelCount ||
            (!objects.empty() && !m_physics.SetObjectsEnabled(m_physics.GetSessionGeneration(), objects, false, error)))
        {
            error = error.empty() ? "Level " + std::to_string(level) + " cannot begin disabled." : error;

            for(std::size_t row = 0; row < runtime.GetLevelTable().Size(); ++row)
            {
                runtime.SetLevelActive(row, true);
            }

            ReleaseScripts();
            m_physics.Stop(runtime, renderer);
            return false;
        }

        runtime.SetLevelActive(level, false);
    }

    // What the game remembers of the loaded levels (a saved game being loaded), before any script code.
    SceneEcsShadow& shadow = *runtime.GetEcsShadow();
    m_physicsSession = m_physics.GetSessionGeneration();
    std::vector<std::vector<Ecs::Entity>> loaded(runtime.GetLevelTable().Size());
    bool placed = false;

    for(std::uint32_t level = 0; level < loaded.size(); ++level)
    {
        if(runtime.GetLevelTable().IsLoaded(level))
        {
            for(const auto& [guid, entity] : shadow.LevelEntities(level))
            {
                loaded[level].push_back(entity);
            }

            NoteAuthoredPlacements(runtime, loaded[level]);
            placed = ApplyRecord(runtime, level, loaded[level]) || placed;
        }
    }

    std::erase_if(pending, [&](const PendingScript& script)
    {
        return runtime.IsObjectRemoved(shadow.Registry().EntityAt(script.slot));
    });

    // The first look at the scene (the camera, the levels around the player) is already at the saved place.
    if(placed)
    {
        const auto published = m_physics.PublishAtBoundary(runtime, renderer);

        if(published.status == PhysicsSimulationController::Status::Failed)
        {
            ReleaseScripts();
            error = published.message;
            return false;
        }
    }

    // Scripts read positions from the registry; a game that starts again has also just put its objects back.
    runtime.SyncTransformRegistry();

    // Gameplay audio is available from the first script code (constructors) on. The session ends with the scripts
    // on every failure below, so a failed Start leaves no sound behind.
    // The camera fallback of the listener is known before the session places it.
    m_mainCamera = requireMainCamera;
    m_audio.Begin();
    BeginSceneAudio(runtime);

    for(std::uint32_t level = 0; level < loaded.size(); ++level)
    {
        ApplyRecordedAudio(runtime, level, loaded[level]);
    }

    if(m_scripts)
    {
        m_scripts->SetAudioService(&m_audio);
    }

    // Constructors run script code; a failure discards every instance and the simulation.
    m_objects.runtime = &runtime;

    if(!CreateScriptInstances(pending, error))
    {
        m_objects.runtime = nullptr;
        m_mainCamera = false;
        ReleaseScripts();
        m_audio.End();
        m_physics.Stop(runtime, renderer);
        return false;
    }

    m_physicsSession = m_physics.GetSessionGeneration();
    m_runtimeIdentity = runtime.GetRuntimeIdentity();
    m_scriptSource = scripts;
    m_running = true;
    // Decal phase P4: what the session deposits (scripts, particles, weather) goes when it ends.
    runtime.BeginAccumulationSession();
    RunScriptCallbacks(runtime, Scripting::Lifecycle::Start);
    // Autoplay after OnStart (Architecture D5): scripts set up their state before scene sounds begin.
    StartSceneAudio(runtime);
    error.clear();
    return true;
}

namespace
{
    // An object's presented world pose this frame (the same transform the renderer and camera use). ENGINE_ECS_GAMEPLAY=0 path;
    // ECS phase 7 (7f) reads GameRuntime::PresentedWorldOf.
    [[maybe_unused]] std::optional<GameAudioSession::ObjectPose> ResolveAudioPose(const FileSceneRuntime& runtime,
        std::string_view objectID)
    {
        const auto& mapping = runtime.GetObjectMapping().idToRuntimeIndex;
        const auto found = mapping.find(std::string(objectID));
        const auto& objects = runtime.GetScene().GetSlots();

        if(found == mapping.end() || found->second >= objects.size())
        {
            return std::nullopt;
        }

        return GameAudioSession::PoseFromWorld(objects[found->second].GetPresentationTransform().currentModel);
    }
}

namespace
{
    Audio::AcousticTransform ToAcousticTransform(const Matrix4& world)
    {
        Audio::AcousticTransform transform{};

        for(std::size_t row = 0; row < 4; ++row)
        {
            for(std::size_t column = 0; column < 4; ++column)
            {
                transform[row][column] = world.m[row][column];
            }
        }

        return transform;
    }
}

// M4: geometry is immutable once built, and objects with the same mesh and materials share it. The work happens only at Play;
// afterwards only changed transforms travel.
std::optional<GameAudioSession::AcousticObject> GameRuntime::BuildAcousticObject(FileSceneRuntime& runtime, const std::string& id,
    const std::string& name, const std::string& meshReference, const AcousticSettings& settings)
{
    const auto [shared, isNew] = m_acousticMeshes.try_emplace({meshReference, settings.submeshMaterials});

    if(isNew)
    {
        const auto& mapping = runtime.GetObjectMapping().idToRuntimeIndex;
        const auto& renderObjects = runtime.GetScene().GetSlots();
        const auto found = mapping.find(id);
        Mesh* const residentMesh = found != mapping.end() && found->second < renderObjects.size() ?
            renderObjects.GetMesh(found->second) : nullptr;
        const ImportedMesh* geometry = nullptr;

        if(m_acousticAssets.meshGeometryByReference)
        {
            geometry = m_acousticAssets.meshGeometryByReference(meshReference);
        }
        else if(residentMesh && m_acousticAssets.meshGeometry)
        {
            geometry = m_acousticAssets.meshGeometry(*residentMesh);
        }

        if(!geometry || !m_acousticAssets.material)
        {
            Log::Warning("Acoustics: '" + name + "' has no available mesh geometry; it contributes no acoustic surface.");
            m_acousticMeshes.erase(shared);
            return std::nullopt;
        }

        AcousticGeometry::BuildReport report;
        shared->second = AcousticGeometry::Build(*geometry, settings, m_acousticAssets.material, report);

        ReportAcousticBuild(name, shared->second != nullptr, report);
    }

    const std::optional<Matrix4> world = shared->second ? PresentedWorldOf(runtime, id) : std::nullopt;

    if(!world)
    {
        return std::nullopt;
    }

    return GameAudioSession::AcousticObject{id, shared->second, ToAcousticTransform(*world)};
}

void GameRuntime::PublishAcousticScene(FileSceneRuntime& runtime)
{
    std::vector<GameAudioSession::AcousticObject> published;
    std::vector<AudioObject> audioObjects;
    std::vector<AcousticObject> acousticObjects;
    std::size_t enabled = 0;
    std::uint64_t triangles = 0;
    ClearAcoustics();
    CollectAudioObjects(runtime, audioObjects, acousticObjects);

    for(const AcousticObject& object : acousticObjects)
    {
        // A level's surfaces join with it.
        if(!object.settings->enabled || !runtime.GetLevelTable().IsActive(object.level))
        {
            continue;
        }

        ++enabled;

        if(auto built = BuildAcousticObject(runtime, object.id, object.name, object.meshReference, *object.settings))
        {
            triangles += built->mesh->triangles.size();
            published.push_back(std::move(*built));
        }
    }

    if(enabled > 0)
    {
        Log::Info("Acoustics: " + std::to_string(published.size()) + " of " + std::to_string(enabled) + " enabled objects, " +
            std::to_string(m_acousticMeshes.size()) + " distinct geometries, " + std::to_string(triangles) + " triangles.");
    }

    m_audio.PublishAcousticScene(std::move(published));
}

// M7: stale probes are refused rather than loaded, so what M8 consumes always describes the scene that is playing.
void GameRuntime::LoadProbeVolumes(FileSceneRuntime& runtime, bool listenerBaked)
{
    // ECS phase 8 (8i-1): at Play start, from the live document (registry).
    const auto liveDocument = runtime.GetLiveDocument();
    const SceneDocument& document = *liveDocument;
    const auto& mapping = runtime.GetObjectMapping().idToRuntimeIndex;
    const auto& renderObjects = runtime.GetScene().GetSlots();

    ProbeVolumes::SceneAccess access;
    // Validity reads authored worlds: physics has already started, and a body presented through its pose differs from its authored
    // transform in the last bits, which would make current probes and bakes look stale. The live simulation keeps the presented worlds
    // (PublishAcousticScene).
    std::vector<Matrix4> authoredWorlds;
    std::string authoredError;

    if(!runtime.GetScene().ComputeAuthoredWorlds(authoredWorlds, &authoredError))
    {
        Log::Warning("Probe Volumes: the authored scene could not be evaluated (" + authoredError + "); no probes or baked reflections are loaded.");
        authoredWorlds.clear();
    }

    access.world = [&](const SceneObjectDocument& object) -> std::optional<Audio::AcousticTransform>
    {
        const auto found = mapping.find(object.id);

        if(found == mapping.end() || found->second >= authoredWorlds.size())
        {
            return std::nullopt;
        }

        return ToAcousticTransform(authoredWorlds[found->second]);
    };
    access.mesh = [&](const SceneObjectDocument& object) -> const ImportedMesh*
    {
        if(m_acousticAssets.meshGeometryByReference)
        {
            return m_acousticAssets.meshGeometryByReference(object.meshReference);
        }

        const auto found = mapping.find(object.id);
        const bool hasMesh = found != mapping.end() && found->second < renderObjects.size() && renderObjects[found->second].GetMesh();
        return hasMesh && m_acousticAssets.meshGeometry ? m_acousticAssets.meshGeometry(*renderObjects[found->second].GetMesh()) : nullptr;
    };

    for(const SceneObjectDocument& object : document.objects)
    {
        if(!object.probeVolume || !object.probeVolume->enabled)
        {
            continue;
        }

        if(object.probeVolume->probeBatch.empty() || !m_acousticAssets.probeBatch)
        {
            Log::Warning("Probe Volume '" + object.name + "' has no generated probes.");
            continue;
        }

        std::string error;
        const auto stored = m_acousticAssets.probeBatch(object.probeVolume->probeBatch, &error);

        if(!stored)
        {
            Log::Warning("Probe Volume '" + object.name + "': " + error + ".");
            continue;
        }

        if(stored->fingerprint != ProbeVolumes::Fingerprint(document, object, access))
        {
            Log::Warning("Probe Volume '" + object.name + "' is stale: regenerate it. Its probes were not loaded.");
            continue;
        }

        m_audio.LoadProbeBatch(object.name, stored->batch, stored->probes.size());
    }

    // M9.5: what opted-in Audio Sources may path through. Decided once, here, from the scene as it starts, independently of baked reflections.
    const bool pathingWanted = std::any_of(document.objects.begin(), document.objects.end(), [](const SceneObjectDocument& object)
    {
        return object.audioSource && object.audioSource->enabled && object.audioSource->pathing;
    });

    if(pathingWanted)
    {
        PathingBakes::Loaders pathingLoaders;
        pathingLoaders.probes = m_acousticAssets.probeBatch;
        pathingLoaders.pathing = m_acousticAssets.bakedPathing;
        const PathingBakes::Selection pathing = PathingBakes::Select(document, access, m_acousticAssets.material, pathingLoaders);

        for(const PathingBakes::VolumeReport& report : pathing.reports)
        {
            if(report.eligible)
            {
                Log::Info("Probe Volume '" + report.name + "': baked pathing is current.");
            }
            else
            {
                Log::Warning("Probe Volume '" + report.name + "': its baked pathing is not used (" + report.reason + ").");
            }
        }

        m_audio.SetPathingVolumes(pathing.volumes);
    }

    // M8.4 and M8.5: what the listener-centric reverb and static sources may use. Decided once, here, from the scene as it starts.
    const bool sourcesBaked = std::any_of(document.objects.begin(), document.objects.end(), [](const SceneObjectDocument& object)
    {
        return object.audioSource && object.audioSource->enabled && object.audioSource->sourceCentricReflections && object.audioSource->bakedReflections;
    });

    if(!listenerBaked && !sourcesBaked)
    {
        m_audio.SetListenerBakedReflections(false);
        return;
    }

    BakedReverbRuntime::Loaders loaders;
    loaders.probes = m_acousticAssets.probeBatch;
    loaders.baked = m_acousticAssets.bakedReflections;
    const BakedReverbRuntime::Selection selection = BakedReverbRuntime::Select(document, access, m_acousticAssets.material, loaders);

    for(const BakedReverbRuntime::VolumeReport& report : selection.reports)
    {
        if(report.eligible)
        {
            Log::Info("Probe Volume '" + report.name + "': baked reverb is current.");
        }
        else
        {
            Log::Warning("Probe Volume '" + report.name + "': its baked reverb is not used (" + report.reason + ").");
        }
    }

    std::vector<GameAudioSession::BakedSource> sources;

    for(const BakedReverbRuntime::SourceReport& report : selection.sourceReports)
    {
        if(!report.eligible)
        {
            Log::Warning("Audio Source '" + report.objectId + "': its baked reflections are not used (" + report.reason + ").");
        }
    }

    for(const BakedReverbRuntime::BakedSource& source : selection.sources)
    {
        sources.push_back({source.objectId, source.identifier, source.position, ReflectionBakes::StaticSourceTolerance});
    }

    m_audio.SetBakedReflections(listenerBaked, selection.volumes, std::move(sources));
}

void GameRuntime::BeginSceneAudio(FileSceneRuntime& runtime)
{
    std::vector<GameAudioSession::SceneSource> sources;
    std::size_t listeners = 0;
    std::string listenerName;
    bool listenerBaked = false;
    m_listenerObjectID.clear();
    std::vector<AudioObject> audioObjects;
    std::vector<AcousticObject> acousticObjects;
    CollectAudioObjects(runtime, audioObjects, acousticObjects);

    for(const AudioObject& object : audioObjects)
    {
        // Deterministic: the first enabled listener in scene order is the active one.
        if(object.listener && object.listener->enabled && listeners++ == 0)
        {
            m_listenerObjectID = object.id;
            listenerName = object.name;
            listenerBaked = object.listener->bakedReflections;
        }

        if(object.source)
        {
            const auto& source = *object.source;
            sources.push_back(DescribeSource(runtime, object.level, object.id, object.name, source));
        }
    }

    if(listeners > 1)
    {
        Log::Warning("Gameplay audio: " + std::to_string(listeners) + " enabled Audio Listeners; '" + listenerName +
            "' (first in scene order) is the active one.");
    }

    // The runtime outlives the session: Stop and every failed Start end the session before the scene goes.
    m_audio.SetPoseResolver([this, &runtime](std::string_view objectID) -> std::optional<GameAudioSession::ObjectPose>
    {
        const std::optional<Matrix4> world = PresentedWorldOf(runtime, objectID);
        return world ? GameAudioSession::PoseFromWorld(*world) : std::nullopt;
    });
    m_audio.RegisterSceneSources(std::move(sources));
    PublishAcousticScene(runtime);
    LoadProbeVolumes(runtime, listenerBaked);
    // The listener is placed before any script code, so events scripts start in OnStart are heard from it.
    UpdateSceneAudio(runtime, 0.0);
}

void GameRuntime::StartSceneAudio(FileSceneRuntime& runtime)
{
    // OnStart may have rotated objects; a zero delta re-places everything without a velocity.
    UpdateSceneAudio(runtime, 0.0);
    m_audio.StartAutoplaySources();
}

void GameRuntime::UpdateSceneAudio(const FileSceneRuntime& runtime, double deltaSeconds)
{
    std::optional<GameAudioSession::ObjectPose> listener;
    std::string listenerKey;

    if(!m_listenerObjectID.empty())
    {
        const std::optional<Matrix4> world = PresentedWorldOf(runtime, m_listenerObjectID);
        listener = world ? GameAudioSession::PoseFromWorld(*world) : std::nullopt;
        listenerKey = m_listenerObjectID;
    }

    // Without an Audio Listener (or once its object is gone) the gameplay Main Camera hears.
    if(!listener && m_mainCamera)
    {
        RenderView view;

        if(ResolveMainCameraView(runtime, 1, 1, view, nullptr))
        {
            listener = GameAudioSession::ObjectPose{{view.position.x, view.position.y, view.position.z},
                {view.forward.x, view.forward.y, view.forward.z}, {view.up.x, view.up.y, view.up.z}};
            listenerKey = "<main camera>";
        }
    }

    m_audio.UpdateSpatial(deltaSeconds, listenerKey, listener, [this, &runtime](std::string_view objectID)
        -> std::optional<GameAudioSession::ObjectPose>
    {
        const std::optional<Matrix4> world = PresentedWorldOf(runtime, objectID);
        return world ? GameAudioSession::PoseFromWorld(*world) : std::nullopt;
    });

    m_audio.UpdateAcousticTransforms([this, &runtime](std::string_view objectID) -> std::optional<Audio::AcousticTransform>
    {
        const std::optional<Matrix4> world = PresentedWorldOf(runtime, objectID);
        return world ? std::optional<Audio::AcousticTransform>(ToAcousticTransform(*world)) : std::nullopt;
    });
}

bool GameRuntime::PrepareScripts(FileSceneRuntime& runtime, const ScriptModuleSource& scripts,
    std::vector<PendingScript>& pending, std::string& error)
{
    m_objects = {};
    m_objects.owner = this;
    m_objects.runtimeIdentity = runtime.GetRuntimeIdentity();
    // Each Script asset compiles once per session, shared by every object that uses it (ResolveScriptModule).
    m_scriptModules.clear();

    // ECS phase 7 (7b): the scripted objects are the entities with an enabled Script component, levels in membership order then
    // document order; each one's slot is its entity index.
    struct Scripted
    {
        std::string name;
        ScriptComponent script;
        Ecs::Entity entity;
        std::string id;
    };
    std::vector<Scripted> scripted;
    SceneEcsShadow* shadow = runtime.PrepareEcsRegistryForGameplay() ? runtime.GetEcsShadow() : nullptr;

    if(!shadow || !runtime.IsEcsRegistryCurrent())
    {
        error = "Play requires the scene's registry to be current.";
        return false;
    }

    m_objects.runtime = &runtime;
    m_objects.registryGeneration = shadow->Generation();
    Ecs::Registry& registry = shadow->MutableRegistry();
    std::vector<std::tuple<std::uint32_t, std::uint64_t, Ecs::Entity>> ordered;
    registry.Each<ScriptComponent>([&](Ecs::Entity entity, const ScriptComponent& component)
    {
        const auto* owner = registry.TryGet<SceneEcs::LevelOwner>(entity);
        const auto* order = registry.TryGet<SceneEcs::DocumentOrder>(entity);

        if(component.enabled && owner && order)
        {
            ordered.emplace_back(owner->levelIndex, order->key, entity);
        }
    });
    std::sort(ordered.begin(), ordered.end(), [](const auto& left, const auto& right)
    {
        return std::tie(std::get<0>(left), std::get<1>(left)) < std::tie(std::get<0>(right), std::get<1>(right));
    });

    for(const auto& [level, key, entity] : ordered)
    {
        const auto* name = registry.TryGet<SceneEcs::Name>(entity);
        scripted.push_back({name ? name->value : std::string(), registry.Get<ScriptComponent>(entity), entity,
            shadow->EntityRuntimeID(entity)});
    }

    for(const auto& object : scripted)
    {
        const auto& script = object.script;
        const std::string label = "'" + object.name + "'";
        Scripting::ModuleID module = 0;

        if(!ResolveScriptModule(script, label, scripts, module, error))
        {
            return false;
        }

        if(!m_objects.Ensure(object.entity))
        {
            error = "Object " + label + " has no registry entity.";
            return false;
        }

        const std::uint32_t slot = object.entity.index;

        pending.push_back({slot, module, script.className, label + " (" + script.className + ")"});
    }

    return true;
}

bool GameRuntime::ResolveScriptModule(const ScriptComponent& script, const std::string& label, const ScriptModuleSource& scripts,
    Scripting::ModuleID& moduleID, std::string& error)
{
    const auto assetID = AssetID::ParseReference(script.scriptReference);

    if(!assetID)
    {
        error = "Object " + label + " has a Script component without a script asset.";
        return false;
    }

    if(script.className.empty())
    {
        error = "Object " + label + " has a Script component without a selected class.";
        return false;
    }

    if(!scripts)
    {
        error = "Scripts are unavailable in this runtime.";
        return false;
    }

    if(!m_scripts)
    {
        m_scripts = std::make_unique<Scripting::ScriptHost>();
        m_scripts->SetWeatherService(m_weatherService);
        m_scripts->SetLevelService(m_levelService);
        m_scripts->SetSaveService(m_saveService);
        m_scripts->SetMatterService(m_matterService);
        const auto initialized = m_scripts->Initialize();

        if(initialized.status != Scripting::Status::Ready)
        {
            error = ReportScriptResult(initialized, "Script engine initialization failed");
            return false;
        }
    }

    auto module = m_scriptModules.find(script.scriptReference);

    if(module == m_scriptModules.end())
    {
        Scripting::ModuleID built = 0;
        const auto result = scripts(*m_scripts, *assetID, built);

        if(result.status != Scripting::Status::Compiled)
        {
            const std::string asset = result.snapshot ? result.snapshot->rootSection : script.scriptReference;
            error = ReportScriptResult(result, "Script " + asset + " failed to compile");
            return false;
        }

        module = m_scriptModules.emplace(script.scriptReference, std::make_pair(built, result.classes)).first;
    }

    const auto& classes = module->second.second;

    if(std::find(classes.begin(), classes.end(), script.className) == classes.end())
    {
        std::string available;

        for(const auto& name : classes)
        {
            available += (available.empty() ? "" : ", ") + name;
        }

        error = "Object " + label + ": '" + script.className + "' is not an EAScript class of its script" +
            (available.empty() ? " (it defines none)." : " (available: " + available + ").");
        return false;
    }

    moduleID = module->second.first;
    return true;
}

bool GameRuntime::CreateScriptInstances(const std::vector<PendingScript>& pending, std::string& error)
{
    if(pending.empty())
    {
        return true;
    }

    m_scripts->SetObjectResolver(&m_objects);

    for(const auto& script : pending)
    {
        Scripting::InstanceID instance = 0;
        const auto result = m_scripts->CreateInstance(script.module, script.className, script.slot, instance);

        if(!Succeeded(result))
        {
            error = ReportScriptResult(result, "Script " + script.label + " failed to construct");
            return false;
        }

        m_scriptInstances.push_back({instance, script.slot, script.label, false, false});
        m_scriptInstances.back().level = LevelOfSlot(*m_objects.runtime, script.slot);
        m_scriptInstances.back().startDeferred = !m_objects.runtime->GetLevelTable().IsActive(m_scriptInstances.back().level);
    }

    return true;
}

void GameRuntime::RunScriptCallbacks(FileSceneRuntime& runtime, Scripting::Lifecycle callback)
{
    RunScriptCallbacks(runtime, callback, 0, m_scriptInstances.size());
}

void GameRuntime::RunScriptCallbacks(FileSceneRuntime& runtime, Scripting::Lifecycle callback, std::size_t first, std::size_t end)
{
    if(!m_scripts || first >= end || end > m_scriptInstances.size())
    {
        return;
    }

    // Owner handles resolve only during a dispatch, against the runtime passed for it. Lifecycle
    // callbacks see no frame input but may request the cursor lock.
    m_objects.runtime = &runtime;
    m_input.input = nullptr;
    m_input.cursorCaptured = false;
    m_input.cursorLockRequest = &m_cursorLockRequested;
    m_scripts->SetInputSource(&m_input);
    const bool starting = callback == Scripting::Lifecycle::Start;
    m_dispatching = true;

    for(std::size_t index = first; index < end; ++index)
    {
        auto& script = m_scriptInstances[index];

        // OnStop runs once for, and only for, each instance whose OnStart completed.
        if(!starting && !script.started)
        {
            continue;
        }

        // 7d: an instance of a level that has not been active yet starts at the level's first enable.
        if(starting && script.startDeferred)
        {
            continue;
        }

        const auto result = m_scripts->Invoke(script.instance, callback);
        const bool succeeded = Succeeded(result);

        if(starting)
        {
            script.started = succeeded;
            script.updating = succeeded;
        }

        if(!succeeded)
        {
            // A faulted instance is disabled; the rest of the game keeps running.
            m_objects.requests[script.slot] = {};
            ReportScriptFault(ReportScriptResult(result, "Script " + script.label +
                (starting ? " OnStart failed" : " OnStop failed")));
        }
    }

    m_dispatching = false;
    m_scripts->SetInputSource(nullptr);
    m_objects.runtime = nullptr;
}

GameRuntime::ScriptReloadOutcome GameRuntime::ReloadScripts(FileSceneRuntime& runtime,
    const std::vector<std::string>& changedSections)
{
    ScriptReloadOutcome outcome;

    if(!m_running || !m_scripts || m_dispatching || !m_scriptSource || m_scriptModules.empty())
    {
        return outcome;
    }

    std::set<Scripting::InstanceID> moved;
    // Constructors of the new code run during the rebuild: owner handles resolve against this runtime, and spawning and
    // destruction wait as during any dispatch.
    m_objects.runtime = &runtime;
    m_dispatching = true;

    for(auto& [reference, entry] : m_scriptModules)
    {
        const auto snapshot = m_scripts->GetModuleSnapshot(entry.first);
        const auto assetID = AssetID::ParseReference(reference);

        if(!snapshot || !assetID)
        {
            continue;
        }

        bool affected = changedSections.empty();

        for(const auto& section : snapshot->sections)
        {
            for(const auto& changed : changedSections)
            {
                affected = affected || Scripting::ScriptNamesEqual(section.name, changed);
            }
        }

        if(!affected)
        {
            continue;
        }

        Scripting::ReloadReport report;
        const auto result = m_scripts->ReloadModule(entry.first,
            [&](Scripting::ScriptHost& host, Scripting::ModuleID& built) { return m_scriptSource(host, *assetID, built); }, report);
        const std::string& name = snapshot->rootSection;

        if(result.status != Scripting::Status::Compiled)
        {
            outcome.failures.push_back(ReportScriptResult(result, "Script " + name + " not reloaded (old code keeps running)"));
            continue;
        }

        if(report.unchanged)
        {
            continue;
        }

        entry.second = result.classes;
        ++outcome.reloaded;
        outcome.instances += report.instances.size();
        moved.insert(report.instances.begin(), report.instances.end());
        char milliseconds[32] = {};
        std::snprintf(milliseconds, sizeof(milliseconds), "%.1f", report.milliseconds);
        outcome.messages.push_back("Reloaded " + name + " (" + std::to_string(report.instances.size()) +
            (report.instances.size() == 1 ? " object, " : " objects, ") + milliseconds + " ms).");
        Log::Info(outcome.messages.back());

        for(const auto& note : report.notes)
        {
            outcome.messages.push_back(name + ": " + note);
            Log::Warning("Script reload: " + outcome.messages.back());
        }
    }

    m_dispatching = false;

    if(moved.empty())
    {
        m_objects.runtime = nullptr;
        return outcome;
    }

    // H5: an instance that faulted in OnUpdate runs the new code; then OnReload for every moved, started instance.
    m_input.input = nullptr;
    m_input.cursorCaptured = false;
    m_input.cursorLockRequest = &m_cursorLockRequested;
    m_scripts->SetInputSource(&m_input);
    m_dispatching = true;

    for(auto& script : m_scriptInstances)
    {
        if(!script.started || !moved.contains(script.instance))
        {
            continue;
        }

        script.updating = true;
        const auto result = m_scripts->Invoke(script.instance, Scripting::Lifecycle::Reload);

        if(!Succeeded(result))
        {
            script.updating = false;
            m_objects.requests[script.slot] = {};
            outcome.failures.push_back(ReportScriptResult(result, "Script " + script.label + " OnReload failed"));
            ReportScriptFault(outcome.failures.back());
        }
    }

    m_dispatching = false;
    m_scripts->SetInputSource(nullptr);
    m_objects.runtime = nullptr;

    // The session's first fault no longer describes it once every started instance runs again.
    if(std::all_of(m_scriptInstances.begin(), m_scriptInstances.end(),
        [](const ScriptInstance& script) { return !script.started || script.updating; }))
    {
        m_scriptFault.clear();
    }

    return outcome;
}

void GameRuntime::ReportScriptFault(const std::string& message)
{
    if(m_scriptFault.empty())
    {
        m_scriptFault = message;
    }
}

void GameRuntime::RunScriptUpdates(FileSceneRuntime& runtime, const Frame& frame)
{
    // Without gameplay focus, requests left from focused frames are dropped (no delayed jump);
    // scripts still run and may request movement that does not depend on input.
    if(!frame.input)
    {
        for(auto& request : m_objects.requests)
        {
            request = {};
        }
    }

    if(!m_scripts || m_scriptInstances.empty())
    {
        return;
    }

    m_objects.runtime = &runtime;
    m_input.input = frame.input;
    m_input.cursorCaptured = frame.input && frame.cursorCaptured;
    m_input.cursorLockRequest = &m_cursorLockRequested;
    m_scripts->SetInputSource(&m_input);
    const float deltaTime = static_cast<float>(frame.deltaSeconds);
    m_dispatching = true;

    for(auto& script : m_scriptInstances)
    {
        if(!script.updating)
        {
            continue;
        }

        // 7d (D12): a disabled level's scripts are paused; their requests do not reach physics.
        if(!runtime.GetLevelTable().IsActive(script.level))
        {
            m_objects.requests[script.slot] = {};
            continue;
        }

        const auto result = m_scripts->Update(script.instance, deltaTime);

        if(!Succeeded(result))
        {
            // Exception isolation: this instance stops updating and its requests are discarded.
            script.updating = false;
            m_objects.requests[script.slot] = {};
            ReportScriptFault(ReportScriptResult(result, "Script " + script.label + " OnUpdate failed"));
        }
    }

    m_dispatching = false;
    m_scripts->SetInputSource(nullptr);
    m_input.input = nullptr;
    m_objects.runtime = nullptr;
}

void GameRuntime::DeliverTouchEvents(FileSceneRuntime& runtime)
{
    const auto& contacts = m_physics.GetLastUpdateContactNotifications();
    const auto& triggers = m_physics.GetLastUpdateTriggerEvents();
    SceneEcsShadow* shadow = runtime.GetEcsShadow();

    if(!m_scripts || !shadow || (contacts.empty() && triggers.empty()))
    {
        return;
    }

    std::unordered_multimap<std::string_view, std::size_t> receivers;

    for(std::size_t index = 0; index < m_scriptInstances.size(); ++index)
    {
        const ScriptInstance& script = m_scriptInstances[index];

        if(script.updating && runtime.GetLevelTable().IsActive(script.level) && script.slot < m_objects.objectIDs.size())
        {
            receivers.emplace(m_objects.objectIDs[script.slot], index);
        }
    }

    if(receivers.empty())
    {
        return;
    }

    m_objects.runtime = &runtime;
    m_dispatching = true;
    const auto deliver = [&](const std::string& receiver, const std::string& other, Scripting::TouchEventName event)
    {
        const auto [first, last] = receivers.equal_range(receiver);

        for(auto found = first; found != last; ++found)
        {
            ScriptInstance& script = m_scriptInstances[found->second];

            if(!script.updating)
            {
                continue;
            }

            const Ecs::Entity entity = shadow->FindEntityOrSpawned(other);
            const bool present = entity != Ecs::NullEntity && m_objects.Ensure(entity);
            const auto result = m_scripts->DeliverTouch(script.instance, event,
                present ? std::optional<std::uint32_t>(entity.index) : std::nullopt);

            if(!Succeeded(result))
            {
                script.updating = false;
                m_objects.requests[script.slot] = {};
                ReportScriptFault(ReportScriptResult(result, "Script " + script.label + " touch callback failed"));
            }
        }
    };
    using Scripting::TouchEventName;
    std::size_t trigger = 0;
    const auto deliverTriggers = [&](std::uint64_t before)
    {
        for(; trigger < triggers.size() && triggers[trigger].fixedStep < before; ++trigger)
        {
            const Physics::TriggerEvent& event = triggers[trigger];
            const auto name = event.type == Physics::TriggerEventType::Enter ? TouchEventName::TriggerEnter : TouchEventName::TriggerExit;
            deliver(event.triggerObjectID, event.otherObjectID, name);
            deliver(event.otherObjectID, event.triggerObjectID, name);
        }
    };

    for(const Physics::ContactNotification& notification : contacts)
    {
        const Physics::ContactEvent& contact = notification.contact;
        deliverTriggers(contact.fixedStep);
        const auto name = contact.type == Physics::ContactEventType::Begin ? TouchEventName::ContactBegin : TouchEventName::ContactEnd;

        if(notification.notifyObjectA)
        {
            deliver(contact.objectA, contact.objectB, name);
        }

        if(notification.notifyObjectB)
        {
            deliver(contact.objectB, contact.objectA, name);
        }
    }

    deliverTriggers((std::numeric_limits<std::uint64_t>::max)());
    m_dispatching = false;
    m_objects.runtime = nullptr;
}

void GameRuntime::DeliverLevelEvent(FileSceneRuntime& runtime, Scripting::LevelEventName event, const std::string& level)
{
    if(!m_scripts || m_dispatching)
    {
        return;
    }

    m_objects.runtime = &runtime;
    m_dispatching = true;

    for(auto& script : m_scriptInstances)
    {
        if(!script.started || !script.updating || !runtime.GetLevelTable().IsActive(script.level))
        {
            continue;
        }

        const auto result = m_scripts->DeliverLevelEvent(script.instance, event, level);

        if(!Succeeded(result))
        {
            script.updating = false;
            m_objects.requests[script.slot] = {};
            ReportScriptFault(ReportScriptResult(result, "Script " + script.label + " OnLevelEvent failed"));
        }
    }

    m_dispatching = false;
    m_objects.runtime = nullptr;
}

void GameRuntime::DeliverMatterImpact(FileSceneRuntime& runtime, const float (&position)[3], float energy, const std::string& kind)
{
    if(!m_scripts || m_dispatching)
    {
        return;
    }

    m_objects.runtime = &runtime;
    m_dispatching = true;

    for(auto& script : m_scriptInstances)
    {
        if(!script.started || !script.updating || !runtime.GetLevelTable().IsActive(script.level))
        {
            continue;
        }

        const auto result = m_scripts->DeliverMatterImpact(script.instance, position, energy, kind);

        if(!Succeeded(result))
        {
            script.updating = false;
            m_objects.requests[script.slot] = {};
            ReportScriptFault(ReportScriptResult(result, "Script " + script.label + " OnMatterImpact failed"));
        }
    }

    m_dispatching = false;
    m_objects.runtime = nullptr;
}

void GameRuntime::SubmitCharacterRequests(double elapsedSeconds)
{
    // Exactly the steps the following Update will run (same due-tick arithmetic and step cap).
    const std::size_t dueSteps = m_physics.PredictStepsForUpdate(elapsedSeconds);
    const std::uint64_t firstStep = m_physics.GetNextFixedStep();

    for(std::size_t slot = 0; slot < m_objects.requests.size(); ++slot)
    {
        auto& request = m_objects.requests[slot];
        const auto& objectID = m_objects.objectIDs[slot];
        std::string error;

        if(objectID.empty())
        {
            continue;
        }

        if(IsWaiting(objectID))
        {
            request = {};
            continue;
        }

        if(dueSteps != 0 && request.moving && (request.velocity.x != 0.0f || request.velocity.z != 0.0f))
        {
            // Held velocity applies to every due step, catch-up steps included.
            for(std::size_t offset = 0; offset < dueSteps; ++offset)
            {
                if(!m_physics.SubmitCharacterMovement(m_physicsSession, objectID, firstStep + offset,
                    request.velocity, error))
                {
                    Log::Warning("Character movement request for " + objectID + " rejected: " + error);
                    break;
                }
            }
        }

        // A jump waits for the first frame that runs a step, then is consumed by that step.
        if(dueSteps != 0 && request.jump)
        {
            if(!m_physics.SubmitCharacterJump(m_physicsSession, objectID, firstStep, error))
            {
                Log::Warning("Character jump request for " + objectID + " rejected: " + error);
            }

            request.jump = false;
        }

        // Movement is per frame: a held key re-requests it from the next OnUpdate.
        request.moving = false;
        request.velocity = {};
    }
}

void GameRuntime::ReleaseScripts() noexcept
{
    // Instances, modules and the engine die together; nothing survives into the next session.
    m_scriptInstances.clear();
    m_scriptModules.clear();
    m_scriptSource = {};
    m_scripts.reset();
    m_objects = {};
}

bool GameRuntime::Update(FileSceneRuntime& runtime, Renderer& renderer, const Frame& frame, std::string& error)
{
    if(!IsActive() || runtime.GetRuntimeIdentity() != m_runtimeIdentity || renderer.IsCommandRecordingActive())
    {
        error = "Game Play lost its runtime scene or idle renderer boundary.";
        return false;
    }

    // 8d: the frame's EntityRef availability events, drained once at its start (structural changes only record them).
    m_availabilityEvents = runtime.DrainEntityAvailability();
    ProcessScriptSpawns(runtime, renderer, frame.catalog);
    // Decal phase P3: runtime decal lifetimes and fades follow game time.
    runtime.AdvanceRuntimeDecals(frame.deltaSeconds);

    // Scripts run first, so their requests address the steps this frame is about to simulate (frame order: FrameOrder.h).
    FrameOrder::Enter(FrameOrder::Phase::ScriptUpdate);
    RunScriptUpdates(runtime, frame);
    m_audio.Update();
    SubmitCharacterRequests(frame.deltaSeconds);

    // The shared controller owns the only clock and command consumption order.
    // A deferred publication never causes the elapsed interval to be submitted twice.
    FrameOrder::Enter(FrameOrder::Phase::PhysicsSteps);
    const auto updated = m_physics.Update(runtime, renderer, frame.deltaSeconds);

    if(updated.status != PhysicsSimulationController::Status::Updated)
    {
        error = updated.message;
        return false;
    }

    DeliverTouchEvents(runtime);
    FrameOrder::Enter(FrameOrder::Phase::Presentation);
    const auto published = m_physics.PublishAtBoundary(runtime, renderer);

    if(published.status != PhysicsSimulationController::Status::Published &&
        published.status != PhysicsSimulationController::Status::Pending)
    {
        error = published.message;
        return false;
    }

    if(published.status == PhysicsSimulationController::Status::Published)
    {
        PublishSpawnedPoses(runtime);
        m_pendingPublications = 0;
    }
    else if(++m_pendingPublications == 120)
    {
        // ECS phase 8 (8j): a presentation that stays pending (nothing moves on screen) says why, once.
        Log::Warning("Game Play physics presentation pending for 120 frames: " + published.message);
    }

    AdvanceAcousticJoins(runtime);
    // Audio follows the poses this frame presents (after scripts and physics).
    UpdateSceneAudio(runtime, frame.deltaSeconds);
    error.clear();
    return true;
}

bool GameRuntime::ResolveView(const FileSceneRuntime& runtime, std::uint32_t width, std::uint32_t height,
    std::optional<RenderView>& view, std::string& error) const
{
    view.reset();

    if(!m_mainCamera)
    {
        return true;
    }

    RenderView resolved;

    if(!ResolveMainCameraView(runtime, width, height, resolved, &error))
    {
        return false;
    }

    view = std::move(resolved);
    return true;
}

bool GameRuntime::Stop(FileSceneRuntime& runtime, Renderer& renderer)
{
    // Never stops a physics session it did not start (the Editor's Physics Simulation tool).
    const bool owned = IsActive();


    if(m_running && runtime.GetRuntimeIdentity() == m_runtimeIdentity)
    {
        RunScriptCallbacks(runtime, Scripting::Lifecycle::Stop);
        // Runtime-only child rotations end with the session; the authored transforms return.
        runtime.ClearRuntimeLocalTransforms();
        runtime.RestoreRemovedObjects();
        // Decal phase P3: runtime decals end with the session. Phase P4: so does its accumulation.
        runtime.ClearRuntimeDecals();
        runtime.EndAccumulationSession();
    }

    // After OnStop (scripts may stop or release their own sounds there), before the scripts are destroyed: every
    // remaining gameplay sound stops now and the mixer returns to its pre-Play state, even if physics cleanup must
    // be retried below.
    m_audio.End();
    ClearAcoustics();
    ReleaseScripts();
    ForgetSpawnedEntities(runtime.GetRuntimeIdentity() == m_runtimeIdentity ? &runtime : nullptr,
        FileSceneRuntime::LastSubmissionFence(renderer), &renderer);

    // Every level is active again after a session (activity is session state).
    for(std::size_t row = 0; row < runtime.GetLevelTable().Size(); ++row)
    {
        runtime.SetLevelActive(row, true);
    }

    m_frozenBodies.clear();
    m_warnedLevels.clear();
    m_authoredPlacements.clear();
    m_turnedObjects.clear();
    m_failedRestores.clear();
    m_saveData = {};
    m_cursorLockRequested = false;
    m_running = false;
    m_physicsSession = 0;
    m_mainCamera = false;

    if(!owned)
    {
        return true;
    }

    m_physics.Stop(runtime, renderer);
    return m_physics.GetState() == PhysicsSimulationController::State::Inactive;
}
