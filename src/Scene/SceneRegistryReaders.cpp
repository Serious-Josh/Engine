// ECS phase 7 (7g): per-entity readers for the Editor and Engine (cameras, meshes, the shadow owner) from the registry.
#include "Scene/FileSceneRuntime.h"

#include "Debug/StreamingTelemetry.h"
#include "Ecs/Registry.h"
#include "Scene/SceneEcsComponents.h"
#include "Scene/SceneEcsShadow.h"
#include "Scene/SceneLighting.h"

#include <algorithm>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <vector>

namespace
{
// The entities of the registry that have the component, in levels then document order; false when the registry cannot answer.
template<typename Component>
bool OrderedEntities(const FileSceneRuntime& runtime, std::vector<Ecs::Entity>& entities, std::string_view reader)
{
    entities.clear();
    SceneEcsShadow* shadow = runtime.GetEcsShadow();

    if(!shadow || !runtime.IsEcsRegistryCurrent())
    {
        runtime.CountDocumentFallback(reader);
        return false;
    }

    Ecs::Registry& registry = shadow->MutableRegistry();
    std::vector<std::tuple<std::uint32_t, std::uint64_t, Ecs::Entity>> ordered;
    registry.Each<Component>([&](Ecs::Entity entity, const Component&)
    {
        const auto* owner = registry.TryGet<SceneEcs::LevelOwner>(entity);
        const auto* order = registry.TryGet<SceneEcs::DocumentOrder>(entity);

        if(owner && order)
        {
            ordered.emplace_back(owner->levelIndex, order->key, entity);
        }
    });
    std::sort(ordered.begin(), ordered.end(), [](const auto& left, const auto& right)
    {
        return std::tie(std::get<0>(left), std::get<1>(left)) < std::tie(std::get<0>(right), std::get<1>(right));
    });
    entities.reserve(ordered.size());

    for(const auto& [level, key, entity] : ordered)
    {
        entities.push_back(entity);
    }

    SceneEcsShadow::CountRegistryRead();
    return true;
}

std::string NameOf(const Ecs::Registry& registry, Ecs::Entity entity)
{
    const auto* name = registry.TryGet<SceneEcs::Name>(entity);
    return name ? name->value : std::string();
}
}

void FileSceneRuntime::CollectCameraObjects(std::vector<CameraObject>& cameras) const
{
    cameras.clear();
    const auto& mapping = m_objectMapping.idToRuntimeIndex;
    const auto documentCameras = [&](std::vector<CameraObject>& result)
    {
        for(const SceneObjectDocument& object : m_fileScene.GetDocument().objects)
        {
            if(object.camera)
            {
                const auto found = mapping.find(object.id);
                result.push_back({object.id, object.name, &*object.camera,
                    found != mapping.end() ? std::optional<RenderObjectID>(found->second) : std::nullopt});
            }
        }
    };
    std::vector<Ecs::Entity> entities;

    if(!OrderedEntities<CameraComponent>(*this, entities, "camera objects"))
    {
        documentCameras(cameras);
        return;
    }

    const Ecs::Registry& registry = m_ecsShadow->Registry();

    for(const Ecs::Entity entity : entities)
    {
        const std::string id = m_ecsShadow->EntityRuntimeID(entity);
        const auto found = mapping.find(id);
        cameras.push_back({id, NameOf(registry, entity), &registry.Get<CameraComponent>(entity),
            found != mapping.end() ? std::optional<RenderObjectID>(found->second) : std::nullopt});
    }
}

bool FileSceneRuntime::CollectAuthoredMaterialReferences(std::set<std::string>& references) const
{
    if(!m_ecsShadow || !IsEcsRegistryCurrent())
    {
        return false;
    }

    // The authored entities are those with an identity (ExtractObjects' objects); MeshRenderer holds the document's material
    // fields (ExtractObject copies them verbatim).
    // Each is a non-const member (as for OrderedEntities); nothing is written.
    Ecs::Registry& registry = m_ecsShadow->MutableRegistry();
    // Thousands of entities name a few materials: hashed first (views into the components), ordered once at the end.
    std::unordered_set<std::string_view> unique;
    registry.Each<SceneEcs::EntityGuid>([&](Ecs::Entity entity, const SceneEcs::EntityGuid&)
    {
        const auto* renderer = registry.TryGet<SceneEcs::MeshRenderer>(entity);

        if(!renderer)
        {
            unique.emplace();
            return;
        }

        unique.insert(renderer->materialReference);

        for(const auto& [slot, reference] : renderer->materialSlotBindings)
        {
            unique.insert(reference);
        }
    });
    references.insert(unique.begin(), unique.end());
    return true;
}

void FileSceneRuntime::CollectMeshObjects(std::vector<MeshObject>& meshes) const
{
    const StreamingTelemetry::SampleScope walkSample(StreamingTelemetry::Sample::MeshObjectWalk);
    StreamingTelemetry::AddSample(StreamingTelemetry::Sample::MeshObjectWalkCount, m_objectMapping.idToRuntimeIndex.size());
    meshes.clear();
    const auto& mapping = m_objectMapping.idToRuntimeIndex;
    const auto documentMeshes = [&](std::vector<MeshObject>& result)
    {
        for(const SceneObjectDocument& object : m_fileScene.GetDocument().objects)
        {
            if(!object.meshReference.empty())
            {
                const auto found = mapping.find(object.id);
                result.push_back({object.id, object.name, object.meshReference, object.acoustics ? &*object.acoustics : nullptr,
                    found != mapping.end() ? std::optional<RenderObjectID>(found->second) : std::nullopt});
            }
        }
    };
    std::vector<Ecs::Entity> entities;

    if(!OrderedEntities<SceneEcs::MeshRenderer>(*this, entities, "mesh objects"))
    {
        documentMeshes(meshes);
        return;
    }

    const Ecs::Registry& registry = m_ecsShadow->Registry();
    meshes.reserve(entities.size());

    for(const Ecs::Entity entity : entities)
    {
        const auto& renderer = registry.Get<SceneEcs::MeshRenderer>(entity);

        if(renderer.meshReference.empty())
        {
            continue;
        }

        const auto* acoustics = registry.TryGet<SceneEcs::Acoustics>(entity);
        const std::string id = m_ecsShadow->EntityRuntimeID(entity);
        const auto found = mapping.find(id);
        meshes.push_back({id, NameOf(registry, entity), renderer.meshReference,
            acoustics && acoustics->value ? acoustics->value.get() : nullptr,
            found != mapping.end() ? std::optional<RenderObjectID>(found->second) : std::nullopt});
    }
}

std::optional<FileSceneRuntime::ShadowOwner> FileSceneRuntime::FindShadowOwner() const
{
    const auto documentOwner = [&]() -> std::optional<ShadowOwner>
    {
        const SceneObjectDocument* owner = FindDirectionalShadowOwner(m_fileScene.GetDocument());
        return owner ? std::optional<ShadowOwner>(ShadowOwner{owner->id, owner->name, !owner->parentID.empty(), &*owner->light}) :
            std::nullopt;
    };
    std::vector<Ecs::Entity> entities;

    if(!OrderedEntities<LightComponent>(*this, entities, "shadow owner"))
    {
        return documentOwner();
    }

    const Ecs::Registry& registry = m_ecsShadow->Registry();
    std::optional<ShadowOwner> found;

    for(const Ecs::Entity entity : entities)
    {
        const LightComponent& light = registry.Get<LightComponent>(entity);

        if(light.enabled && light.type == LightType::Directional)
        {
            found = ShadowOwner{m_ecsShadow->EntityRuntimeID(entity), NameOf(registry, entity), registry.Has<SceneEcs::Parent>(entity),
                &light};
            break;
        }
    }

    return found;
}
