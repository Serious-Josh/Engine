// ECS phase 7 (7f): gameplay audio from components (GameRuntime::CollectAudioObjects, PresentedWorldOf).
#include "Engine/GameRuntime.h"
#include "Renderer/RenderSlotView.h"

#include "Ecs/Registry.h"
#include "Scene/SceneEcsComponents.h"
#include "Scene/SceneEcsShadow.h"

#include <algorithm>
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

        if(owner && order)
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
            objects.push_back({id, name ? name->value : std::string(), listener, source});
        }

        if(const auto* boxed = registry.TryGet<SceneEcs::Acoustics>(entity); boxed && boxed->value)
        {
            const auto* renderer = registry.TryGet<SceneEcs::MeshRenderer>(entity);
            acoustics.push_back({id, name ? name->value : std::string(), renderer ? renderer->meshReference : std::string(),
                boxed->value.get()});
        }
    }

    SceneEcsShadow::CountRegistryRead();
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
                SceneEcsShadow::ReportFailure("GameRuntime::PresentedWorldOf", "an object's WorldTransform differs from its presented model");
            }
        }
    }
#endif

    return world->current;
}
