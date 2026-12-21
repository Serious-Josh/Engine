#include "Core/Log.h"
#include "DemoContent/FileBackedDemoScene.h"
#include "Engine/Engine.h"
#include "Engine/PackagedCollision.h"
#include "Engine/PhysicsSimulationController.h"
#include "Scene/SceneEcsComponents.h"
#include "Scene/SceneEcsShadow.h"
#include "assets/ArchiveCookedMeshProvider.h"
#include "assets/CookedMesh.h"

#include <algorithm>
#include <cstdlib>
#include <string_view>
#include <utility>

namespace
{
    // A mesh that is not loaded by then will not be: its object stays without collision instead of holding its level back.
    constexpr std::chrono::seconds MeshWait{20};
    // Main-thread time per frame for attaching ready collision data: in play, and while nothing moves before the first step.
    constexpr double PlayBudgetMilliseconds = 0.25;
    constexpr double StartBudgetMilliseconds = 8.0;
}

void PhysicsSimulationController::SetCollisionMeshes(std::function<MeshCollisionLibrary::Source(const std::string&)> meshes,
    std::filesystem::path cacheDirectory)
{
    m_collisionMeshes = std::move(meshes);
    m_collisionLibrary.SetCacheDirectory(std::move(cacheDirectory));
}

void PhysicsSimulationController::RefreshWaitingCollisions(const FileSceneRuntime& runtime)
{
    if(!std::exchange(m_waitingStale, false))
    {
        return;
    }

    std::map<std::string, std::chrono::steady_clock::time_point, std::less<>> since;

    for(WaitingCollision& waiting : m_waitingCollisions)
    {
        since.emplace(std::move(waiting.objectID), waiting.since);
    }

    m_waitingCollisions.clear();
    m_waitingByLevel.clear();
    m_waitingCursor = 0;

    if(m_session->GetAwaitedCollisionCount() == 0)
    {
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    const SceneEcsShadow* shadow = runtime.GetEcsShadow();

    for(const Physics::ScenePhysicsSession::AwaitedCollision& awaited : m_session->GetAwaitedCollisions())
    {
        WaitingCollision waiting;
        waiting.objectID = awaited.objectID;
        waiting.type = awaited.type;
        waiting.collisionLevel = awaited.level;
        const auto known = since.find(awaited.objectID);
        waiting.since = known != since.end() ? known->second : now;

        if(const Ecs::Entity entity = shadow ? shadow->FindEntityOrSpawned(awaited.objectID) : Ecs::NullEntity; entity != Ecs::NullEntity)
        {
            const auto* renderer = shadow->Registry().TryGet<SceneEcs::MeshRenderer>(entity);
            const auto* owner = shadow->Registry().TryGet<SceneEcs::LevelOwner>(entity);
            waiting.meshReference = renderer ? renderer->meshReference : std::string();
            waiting.sceneLevel = owner ? owner->levelIndex : 0;
        }

        ++m_waitingByLevel[waiting.sceneLevel];
        m_waitingCollisions.push_back(std::move(waiting));
    }
}

bool PhysicsSimulationController::ResolveCollision(const WaitingCollision& waiting,
    std::map<std::string, MeshCollisionLibrary::Source>& sources)
{
    std::string error;

    if(waiting.meshReference.empty() || !m_collisionMeshes)
    {
        error = "it has no mesh";
    }
    else
    {
        const auto [source, isNew] = sources.try_emplace(waiting.meshReference);

        if(isNew)
        {
            source->second = m_collisionMeshes(waiting.meshReference);
        }

        if(!source->second)
        {
            if(std::chrono::steady_clock::now() - waiting.since < MeshWait)
            {
                return false;
            }

            error = "its mesh is not loaded";
        }
        else
        {
            const MeshCollisionLibrary::Result result =
                m_collisionLibrary.Request(waiting.meshReference, waiting.type, waiting.collisionLevel, source->second);

            if(result.state == MeshCollisionLibrary::State::Preparing)
            {
                return false;
            }

            if(result.state == MeshCollisionLibrary::State::Failed)
            {
                error = result.error;
            }
            else if(m_session->AttachCollision(waiting.objectID, result.geometry, &error))
            {
                return true;
            }
        }
    }

    Log::Warning("Physics: object " + waiting.objectID + " has no collision: " + error);
    m_session->AbandonCollision(waiting.objectID);
    return true;
}

void PhysicsSimulationController::AdvanceCollisions(const FileSceneRuntime& runtime, double budgetMilliseconds)
{
    if(!IsOwningThread() || m_state != State::Active)
    {
        return;
    }

    RefreshWaitingCollisions(runtime);

    if(!m_waitingCollisions.empty())
    {
        const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double, std::milli>(budgetMilliseconds);
        std::map<std::string, MeshCollisionLibrary::Source> sources;

        // One round at most: each waiting object is asked for once per frame.
        for(std::size_t remaining = m_waitingCollisions.size(); remaining > 0 && std::chrono::steady_clock::now() < end; --remaining)
        {
            if(m_waitingCursor >= m_waitingCollisions.size())
            {
                m_waitingCursor = 0;
            }

            WaitingCollision& waiting = m_waitingCollisions[m_waitingCursor];

            if(!ResolveCollision(waiting, sources))
            {
                ++m_waitingCursor;
                continue;
            }

            if(const auto level = m_waitingByLevel.find(waiting.sceneLevel); --level->second == 0)
            {
                m_waitingByLevel.erase(level);
            }

            std::swap(waiting, m_waitingCollisions.back());
            m_waitingCollisions.pop_back();

            if(m_waitingCollisions.empty())
            {
                break;
            }
        }
    }

    m_preparingStart = m_preparingStart && std::ranges::any_of(m_waitingByLevel, [&](const auto& level)
    {
        return level.first == 0 || runtime.GetLevelTable().IsActive(level.first);
    });
}

bool PhysicsSimulationController::IsLevelAwaitingCollisions(const FileSceneRuntime& runtime, std::uint32_t level)
{
    if(m_state != State::Active)
    {
        return false;
    }

    RefreshWaitingCollisions(runtime);
    return m_waitingByLevel.contains(level);
}

MeshCollisionLibrary::Result PhysicsSimulationController::FindCollisionData(const std::string& meshReference,
    Physics::ColliderType type, std::int32_t level)
{
    const MeshCollisionLibrary::Source source = FindMeshSource(meshReference);
    return source ? m_collisionLibrary.Request(meshReference, type, level, source) : MeshCollisionLibrary::Result{};
}

MeshCollisionLibrary::Result Engine::FindCollisionData(const std::string& meshReference, Physics::ColliderType type, std::int32_t level)
{
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

    if(!owner || !owner->m_runtime)
    {
        return {};
    }

    // A running simulation is connected already.
    if(m_physicsSimulation.GetState() == PhysicsSimulationController::State::Inactive)
    {
        ConnectCollisionMeshes(*owner->m_runtime);
    }

    return m_physicsSimulation.FindCollisionData(meshReference, type, level);
}

void Engine::ConnectCollisionMeshes(const FileSceneRuntime& runtime)
{
    if(runtime.IsArchiveActivation())
    {
        // The archive's entries never change; a job reads the one it needs.
        const auto& archive = runtime.GetArchiveScene();
        const auto provider = archive ? archive->provider : nullptr;
        m_physicsSimulation.SetCollisionMeshes([provider](const std::string& reference)
        {
            MeshCollisionLibrary::Source source;

            if(const auto id = AssetID::ParseReference(reference); id && provider && provider->ArchiveEntry(*id))
            {
                source.read = [provider, id = *id]
                {
                    const EngineAssetPak::Entry& entry = *provider->ArchiveEntry(id);
                    const CookedMesh::Policy policy;
                    return std::shared_ptr<const ImportedMesh>(
                        CookedMesh::Decode(provider->ReadEntry(id, entry.type, entry.payloadVersion, policy.maxDecodedBytes), policy).geometry);
                };
                source.stored = [provider, id = *id](Physics::ColliderType type, std::int32_t level)
                    -> std::shared_ptr<const Physics::CollisionGeometry>
                {
                    const AssetID stored = PackagedCollision::ID(id, type, level);

                    // ENGINE_PACKAGED_COLLISION=0: cook from the mesh at game start, as before.
                    if(const char* value = std::getenv("ENGINE_PACKAGED_COLLISION");
                        (value && std::string_view(value) == "0") || !provider->ArchiveEntry(stored))
                    {
                        return nullptr;
                    }

                    std::string error;
                    return Physics::CollisionGeometry::Load(provider->ReadEntry(stored, EngineAssetPak::Type::Resource,
                        PackagedCollision::PayloadVersion, PackagedCollision::MaximumPayloadBytes), error);
                };
            }

            return source;
        }, {});
        return;
    }

    // Without an open project (an Engine that runs a scene on its own) there is no cache folder: geometry is cooked each time.
    const std::filesystem::path cache = HasActiveProject() ? GetActiveProject().GetRoot() / "Cache" / "Collision" : std::filesystem::path{};
    m_physicsSimulation.SetCollisionMeshes([this](const std::string& reference)
    {
        const auto* owner = dynamic_cast<const FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
        return MeshCollisionLibrary::Source{owner ? owner->m_assets.ShareMeshGeometry(reference) : nullptr, nullptr};
    }, cache);
}

bool Engine::PrepareCollisions(const FileSceneRuntime& runtime)
{
    m_physicsSimulation.AdvanceCollisions(runtime,
        m_physicsSimulation.IsPreparingStart() ? StartBudgetMilliseconds : PlayBudgetMilliseconds);
    return m_physicsSimulation.IsPreparingStart();
}
