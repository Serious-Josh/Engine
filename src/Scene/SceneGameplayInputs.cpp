// ECS phase 7: the gameplay systems' inputs read from the registry (components, document order, render slots) instead of the
// authored document.
#include "Scene/FileSceneRuntime.h"

#include "Ecs/Registry.h"
#include "Scene/SceneEcsComponents.h"
#include "Scene/SceneEcsShadow.h"
#include "Scene/SceneHierarchyTransforms.h"

#include <algorithm>
#include <tuple>
#include <utility>
#include <vector>

bool FileSceneRuntime::CapturePhysicsInputs(SceneDocument& inputs, std::string& error,
    const std::set<std::string_view>* only) const
{
    inputs = {};

    if(!m_ecsShadow || !m_ecsShadow->IsCurrent(CurrentEcsShadowStamp()))
    {
        error = "Physics inputs require a current registry.";
        return false;
    }

    // Read only (Each is non-const: it guards the registry against structural changes).
    Ecs::Registry& registry = m_ecsShadow->MutableRegistry();
    const auto& objects = m_scene.GetSlots();

    // Levels in membership order (the World first), then document order inside each level.
    std::vector<std::tuple<std::uint32_t, std::uint64_t, Ecs::Entity>> ordered;
    const auto consider = [&](Ecs::Entity entity)
    {
        const SceneEcs::LevelOwner* owner = registry.TryGet<SceneEcs::LevelOwner>(entity);
        const SceneEcs::DocumentOrder* order = registry.TryGet<SceneEcs::DocumentOrder>(entity);

        if(owner && order)
        {
            ordered.emplace_back(owner->levelIndex, order->key, entity);
        }
    };

    if(only)
    {
        for(const std::string_view id : *only)
        {
            const Ecs::Entity entity = m_ecsShadow->FindEntity(id);

            if(entity != Ecs::NullEntity && (registry.Has<Physics::PhysicsComponent>(entity) ||
                registry.Has<Physics::TriggerColliderComponent>(entity) || registry.Has<Physics::CharacterControllerComponent>(entity)))
            {
                consider(entity);
            }
        }
    }
    else
    {
        registry.Each<Physics::PhysicsComponent>([&](Ecs::Entity entity, const Physics::PhysicsComponent&) { consider(entity); });
        registry.Each<Physics::TriggerColliderComponent>([&](Ecs::Entity entity, const Physics::TriggerColliderComponent&)
        {
            if(!registry.Has<Physics::PhysicsComponent>(entity))
            {
                consider(entity);
            }
        });
        registry.Each<Physics::CharacterControllerComponent>([&](Ecs::Entity entity, const Physics::CharacterControllerComponent&)
        {
            if(!registry.Has<Physics::PhysicsComponent>(entity) && !registry.Has<Physics::TriggerColliderComponent>(entity))
            {
                consider(entity);
            }
        });
    }

    std::sort(ordered.begin(), ordered.end(), [](const auto& left, const auto& right)
    {
        return std::tie(std::get<0>(left), std::get<1>(left)) < std::tie(std::get<0>(right), std::get<1>(right));
    });
    inputs.objects.reserve(ordered.size());

    for(const auto& [level, key, entity] : ordered)
    {
        // The runtime slot from the object mapping (the transform system's RenderSlot may not have synced yet).
        const SceneEcs::Name* name = registry.TryGet<SceneEcs::Name>(entity);
        std::string id = m_ecsShadow->EntityRuntimeID(entity);
        const auto slot = m_objectMapping.idToRuntimeIndex.find(id);

        if(slot == m_objectMapping.idToRuntimeIndex.end() || slot->second >= objects.size() || !name)
        {
            error = "A physics entity has no runtime slot or name.";
            inputs = {};
            return false;
        }

        // Simulation components are root-only (a Local Level root's level-node parent counts as root); each registers at its
        // authored local transform, as the session reads it from a captured document.
        SceneObjectDocument object;
        object.id = std::move(id);
        object.name = name->value;
        object.transform = objects.GetLocalTransform(slot->second);

        // ECS phase 7 (7d, W-07 prerequisite): a Local Level root registers at its world: its LevelRoot placement (double
        // translation converted to float once, as the level node's render object holds it) composed with its local exactly as
        // rendering composes it, factorized back to position and rotation (the scale is the local's: placements do not scale).
        if(const auto* parent = registry.TryGet<SceneEcs::Parent>(entity); parent && parent->levelNode)
        {
            const auto* root = registry.TryGet<SceneEcs::LevelRoot>(parent->entity);

            if(!root)
            {
                error = "A Local Level root's level node has no placement.";
                inputs = {};
                return false;
            }

            Transform placement;
            placement.position = {static_cast<float>(root->translation[0]), static_cast<float>(root->translation[1]),
                static_cast<float>(root->translation[2])};
            placement.rotation = root->rotation;
            const Transform local = object.transform;
            Matrix4 world;
            Transform registered;

            if(SceneHierarchy::EvaluateChildWorld(placement.GetModelMatrix(), local, world) != nullptr ||
                !SceneHierarchy::TryDecomposeLocalTransform(world, registered, &error))
            {
                error = "Physics object " + object.id + " has no usable world in its Local Level" + (error.empty() ? "." : ": " + error);
                inputs = {};
                return false;
            }

            registered.scale = local.scale;
            object.transform = registered;
        }

        if(const auto* physics = registry.TryGet<Physics::PhysicsComponent>(entity))
        {
            object.physics = *physics;
        }

        if(const auto* trigger = registry.TryGet<Physics::TriggerColliderComponent>(entity))
        {
            object.triggerCollider = *trigger;
        }

        if(const auto* controller = registry.TryGet<Physics::CharacterControllerComponent>(entity))
        {
            object.characterController = *controller;
        }

        inputs.objects.push_back(std::move(object));
    }

    SceneEcsShadow::CountRegistryRead();
    return true;
}

bool FileSceneRuntime::SamePhysicsInputs(const SceneDocument& captured, const SceneDocument& inputs, std::string& detail)
{
    // The captured document's physics objects, in its order (a standalone scene: one level, document order).
    std::size_t next = 0;

    for(const SceneObjectDocument& object : captured.objects)
    {
        if(!object.physics && !object.triggerCollider && !object.characterController)
        {
            continue;
        }

        if(next >= inputs.objects.size())
        {
            detail = "the registry has fewer physics objects than the document";
            return false;
        }

        const SceneObjectDocument& input = inputs.objects[next++];
        const auto sameVector = [](const Vector3& left, const Vector3& right)
        {
            return left.x == right.x && left.y == right.y && left.z == right.z;
        };

        if(input.id != object.id || input.physics != object.physics || input.triggerCollider != object.triggerCollider ||
            input.characterController != object.characterController ||
            !sameVector(input.transform.position, object.transform.position) ||
            !sameVector(input.transform.rotation, object.transform.rotation) ||
            !sameVector(input.transform.scale, object.transform.scale))
        {
            detail = "physics object " + object.id + " differs (order, components or transform)";
            return false;
        }
    }

    if(next != inputs.objects.size())
    {
        detail = "the registry has more physics objects than the document";
        return false;
    }

    return true;
}
