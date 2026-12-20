// ECS phase 7 (7f): gameplay audio from components (GameRuntime::CollectAudioObjects, PresentedWorldOf).
#include "Engine/GameRuntime.h"
#include "Core/Log.h"
#include "Renderer/RenderSlotView.h"

#include "Ecs/Registry.h"
#include "Scene/SceneEcsComponents.h"
#include "Scene/SceneEcsShadow.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <tuple>
#include <vector>

void GameRuntime::CollectDocumentAudioObjects(const SceneDocument& document, std::vector<AudioObject>& objects,
    std::vector<AcousticObject>& acoustics)
{
    for(const SceneObjectDocument& object : document.objects)
    {
        if(object.audioListener || object.audioSource)
        {
            objects.push_back({object.id, object.name, object.audioListener ? &*object.audioListener : nullptr,
                object.audioSource ? &*object.audioSource : nullptr});
        }

        if(object.acoustics)
        {
            acoustics.push_back({object.id, object.name, object.meshReference, &*object.acoustics});
        }
    }
}

void GameRuntime::CollectAudioObjects(FileSceneRuntime& runtime, std::vector<AudioObject>& objects,
    std::vector<AcousticObject>& acoustics) const
{
    objects.clear();
    acoustics.clear();
    SceneEcsShadow* shadow = runtime.GetEcsShadow();

    if(!shadow || !runtime.IsEcsRegistryCurrent())
    {
        runtime.CountDocumentFallback("gameplay audio objects");
        CollectDocumentAudioObjects(runtime.GetFileScene().GetDocument(), objects, acoustics);
        return;
    }

    // Authored entities in level then document order (spawned entities have no DocumentOrder and carry no audio components).
    Ecs::Registry& registry = shadow->MutableRegistry();
    std::vector<std::tuple<std::uint32_t, std::uint64_t, Ecs::Entity>> ordered;
    const auto consider = [&](Ecs::Entity entity)
    {
        const auto* owner = registry.TryGet<SceneEcs::LevelOwner>(entity);
        const auto* order = registry.TryGet<SceneEcs::DocumentOrder>(entity);

        if(owner && order && !runtime.IsObjectRemoved(entity))
        {
            ordered.emplace_back(owner->levelIndex, order->key, entity);
        }
    };
    registry.Each<AudioListenerComponent>([&](Ecs::Entity entity, const AudioListenerComponent&) { consider(entity); });
    registry.Each<AudioSourceComponent>([&](Ecs::Entity entity, const AudioSourceComponent&)
    {
        if(!registry.Has<AudioListenerComponent>(entity))
        {
            consider(entity);
        }
    });
    registry.Each<SceneEcs::Acoustics>([&](Ecs::Entity entity, const SceneEcs::Acoustics&)
    {
        if(!registry.Has<AudioListenerComponent>(entity) && !registry.Has<AudioSourceComponent>(entity))
        {
            consider(entity);
        }
    });
    std::sort(ordered.begin(), ordered.end(), [](const auto& left, const auto& right)
    {
        return std::tie(std::get<0>(left), std::get<1>(left)) < std::tie(std::get<0>(right), std::get<1>(right));
    });

    for(const auto& [level, key, entity] : ordered)
    {
        const auto* name = registry.TryGet<SceneEcs::Name>(entity);
        const std::string id = shadow->EntityRuntimeID(entity);
        const auto* listener = registry.TryGet<AudioListenerComponent>(entity);
        const auto* source = registry.TryGet<AudioSourceComponent>(entity);

        if(listener || source)
        {
            objects.push_back({id, name ? name->value : std::string(), listener, source, level});
        }

        if(const auto* boxed = registry.TryGet<SceneEcs::Acoustics>(entity); boxed && boxed->value)
        {
            const auto* renderer = registry.TryGet<SceneEcs::MeshRenderer>(entity);
            acoustics.push_back({id, name ? name->value : std::string(), renderer ? renderer->meshReference : std::string(),
                boxed->value.get(), level});
        }
    }

    SceneEcsShadow::CountRegistryRead();
}

GameAudioSession::SceneSource GameRuntime::DescribeSource(const FileSceneRuntime& runtime, std::uint32_t level, const std::string& id,
    const std::string& name, const AudioSourceComponent& source)
{
    return {id, name, source.eventGuid, source.enabled, source.autoplay, source.sourceCentricReflections, source.bakedReflections,
        source.pathing, runtime.GetLevelTable().IsActive(level)};
}

void GameRuntime::SetLevelAudio(FileSceneRuntime& runtime, std::uint32_t levelIndex, bool active)
{
    std::vector<AudioObject> sounds;
    std::vector<AcousticObject> surfaces;
    CollectAudioObjects(runtime, sounds, surfaces);
    std::vector<std::string> sources;
    std::vector<std::string> acoustics;

    for(const AudioObject& sound : sounds)
    {
        if(sound.level == levelIndex && sound.source)
        {
            sources.push_back(sound.id);
        }
    }

    std::erase_if(m_acousticJoins, [&](const AcousticJoin& join) { return join.level == levelIndex; });

    for(const AcousticObject& surface : surfaces)
    {
        if(surface.level != levelIndex || !surface.settings->enabled)
        {
            continue;
        }

        if(active)
        {
            m_acousticJoins.push_back({levelIndex, surface.id, surface.name, surface.meshReference, *surface.settings});
        }
        else
        {
            acoustics.push_back(surface.id);
        }
    }

    m_audio.SetSceneSourcesActive(sources, active);
    m_audio.RemoveAcousticObjects(acoustics);
    // What only this map still holds belonged to levels that left; a returning one builds it again on a worker.
    std::erase_if(m_acousticMeshes, [](const auto& entry) { return !entry.second || entry.second.use_count() == 1; });

    if(active)
    {
        m_audio.StartAutoplaySources();
    }
}

void GameRuntime::ReportAcousticBuild(const std::string& name, bool built, const AcousticGeometry::BuildReport& report)
{
    for(const std::string& warning : report.warnings)
    {
        Log::Warning("Acoustics: '" + name + "': " + warning + ".");
    }

    if(!built)
    {
        Log::Warning("Acoustics: '" + name + "' contributes no acoustic surface: " + report.error + ".");
    }
}

void GameRuntime::ClearAcoustics()
{
    for(auto& [key, build] : m_acousticBuilds)
    {
        build.job.Cancel();
    }

    m_acousticBuilds.clear();
    m_acousticJoins.clear();
    m_acousticMeshes.clear();
    m_acousticMaterials.clear();
}

bool GameRuntime::PrepareAcousticMesh(const AcousticJoin& join)
{
    const AcousticMeshKey key{join.meshReference, join.settings.submeshMaterials};

    if(m_acousticMeshes.contains(key))
    {
        return true;
    }

    const auto [build, isNew] = m_acousticBuilds.try_emplace(key);

    if(isNew)
    {
        const MeshCollisionLibrary::Source source = m_physics.FindMeshSource(join.meshReference);

        if(!source || !m_acousticAssets.material)
        {
            // BuildAcousticObject says what is missing.
            m_acousticBuilds.erase(build);
            return true;
        }

        // Project materials are files of the Editor's project: resolved here, once each.
        std::map<std::string, std::pair<std::optional<AcousticMaterialData>, std::string>> materials;

        for(const auto& [submesh, reference] : join.settings.submeshMaterials)
        {
            const auto [material, unresolved] = m_acousticMaterials.try_emplace(reference);

            if(unresolved)
            {
                material->second.first = m_acousticAssets.material(reference, &material->second.second);
            }

            materials.insert(*material);
        }

        build->second.result = std::make_shared<AcousticBuild::Result>();
        const std::uint64_t peakBytes = source.mesh ? source.mesh->vertices.size() * 12ull + source.mesh->indices.size() * 6ull :
            64ull * 1024 * 1024;
        build->second.job = JobPool::Pool::Shared().Submit(JobPool::Priority::Load, peakBytes,
            [source, settings = join.settings, materials = std::move(materials), result = build->second.result](const JobPool::Context&)
        {
            const auto mesh = source.mesh ? source.mesh : source.read();

            if(!mesh)
            {
                result->report.error = "the mesh could not be read";
                return;
            }

            result->mesh = AcousticGeometry::Build(*mesh, settings, [&materials](const std::string& reference, std::string* error)
            {
                const auto& [material, message] = materials.at(reference);

                if(!material && error)
                {
                    *error = message;
                }

                return material;
            }, result->report);
        });
    }

    if(!build->second.job.Finished())
    {
        return false;
    }

    AcousticBuild finished = std::move(build->second);
    m_acousticBuilds.erase(build);

    if(finished.job.GetState() != JobPool::State::Succeeded)
    {
        finished.result->mesh.reset();
        finished.result->report.error = finished.job.Error();
    }

    ReportAcousticBuild(join.name, finished.result->mesh != nullptr, finished.result->report);
    m_acousticMeshes.emplace(key, std::move(finished.result->mesh));
    return true;
}

void GameRuntime::AdvanceAcousticJoins(FileSceneRuntime& runtime)
{
    const auto start = std::chrono::steady_clock::now();

    // Each join once at most, as many as fit in a small part of the frame.
    for(std::size_t remaining = m_acousticJoins.size(); remaining > 0; --remaining)
    {
        AcousticJoin join = std::move(m_acousticJoins.front());
        m_acousticJoins.pop_front();

        if(!PrepareAcousticMesh(join))
        {
            m_acousticJoins.push_back(std::move(join));

            if(std::chrono::steady_clock::now() - start > std::chrono::microseconds(250))
            {
                break;
            }

            continue;
        }

        if(auto object = BuildAcousticObject(runtime, join.id, join.name, join.meshReference, join.settings))
        {
            m_audio.AddAcousticObject(std::move(*object));
        }

        if(std::chrono::steady_clock::now() - start > std::chrono::microseconds(250))
        {
            break;
        }
    }
}

std::optional<Matrix4> GameRuntime::PresentedWorldOf(const FileSceneRuntime& runtime, std::string_view objectID) const
{
    const auto& mapping = runtime.GetObjectMapping().idToRuntimeIndex;
    const RenderSlotView renderObjects(runtime.GetScene());
    SceneEcsShadow* shadow = runtime.GetEcsShadow();

    if(!shadow || !runtime.IsEcsRegistryCurrent())
    {
        runtime.CountDocumentFallback("gameplay audio poses");
        const auto found = mapping.find(std::string(objectID));
        return found != mapping.end() && found->second < renderObjects.Count() ?
            std::optional<Matrix4>(renderObjects.GetPresentationTransform(found->second).currentModel) : std::nullopt;
    }

    Ecs::Entity entity = shadow->FindEntity(objectID);

    // A spawned entity (object-bound events on a spawned script's owner).
    if(entity == Ecs::NullEntity)
    {
        const auto spawned = m_spawned.find(std::string(objectID));
        entity = spawned != m_spawned.end() ? spawned->second.entity : Ecs::NullEntity;
    }

    const auto* world = entity != Ecs::NullEntity ? shadow->Registry().TryGet<SceneEcs::WorldTransform>(entity) : nullptr;

    if(!world)
    {
        return std::nullopt;
    }

#ifndef NDEBUG
    // ECS phase 7 Debug compare: the registry's world is the render object's presented model, bit for bit.
    if(SceneEcsShadow::CheckEnabled())
    {
        const auto* slot = shadow->Registry().TryGet<SceneEcs::RenderSlot>(entity);

        if(slot && slot->slot < renderObjects.Count())
        {
            const Matrix4 presented = renderObjects.GetPresentationTransform(slot->slot).currentModel;

            if(std::memcmp(&presented, &world->current, sizeof(Matrix4)) != 0)
            {
                SceneEcsShadow::ReportFailure("GameRuntime::PresentedWorldOf", "the WorldTransform of " + std::string(objectID) + " (" +
                    std::to_string(world->current.m[0][3]) + " " + std::to_string(world->current.m[1][3]) + " " + std::to_string(world->current.m[2][3]) + " | " + std::to_string(world->current.m[3][0]) + " " + std::to_string(world->current.m[3][1]) + " " +
                    std::to_string(world->current.m[3][2]) + ") differs from its presented model (" + std::to_string(presented.m[0][3]) + " " + std::to_string(presented.m[1][3]) + " " + std::to_string(presented.m[2][3]) + " | " +
                    std::to_string(presented.m[3][0]) + " " + std::to_string(presented.m[3][1]) + " " + std::to_string(presented.m[3][2]) + ")");
            }
        }
    }
#endif

    return world->current;
}
