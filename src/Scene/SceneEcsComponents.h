#pragma once

#include "Ecs/ComponentDescriptor.h"
#include "Ecs/Entity.h"
#include "Physics/CharacterControllerComponent.h"
#include "Physics/PhysicsComponent.h"
#include "Physics/TriggerColliderComponent.h"
#include "Physics/PhysicsWorld.h"
#include "Scene/AirMotorComponent.h"
#include "Scene/AudioComponents.h"
#include "Scene/CameraComponent.h"
#include "Scene/LightComponent.h"
#include "Scene/MistEmitterComponent.h"
#include "Scene/ScriptComponent.h"
#include "Scene/StreamingComponents.h"
#include "Scene/Transform.h"
#include "Scene/VoxelComponents.h"
#include "Scene/SceneDocument.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

// ECS phase 2: the Engine's scene components, one per field group of SceneObjectDocument.
//
// The values are the authored document's own types, so a component compares exactly with the field it mirrors. The optional
// document fields (physics, light, ...) are stored as those component types directly and are present exactly when the
// std::optional holds a value. Two document types cannot be stored directly because the ECS requires components that move
// without throwing (Ecs::ComponentPool), and MSVC's std::map move may allocate:
//   - MeshRenderer keeps materialSlotBindings as the map's (slot, reference) pairs in map order;
//   - Acoustics boxes AcousticSettings in an immutable shared value.
//
// Phase 2 registers a descriptor for every component (key, version 1, Authored) with empty field lists; phase 3 fills them.
namespace SceneEcs
{
    // The entity's id inside its own level document: the document id of a standalone scene's object, the original (not
    // namespaced) id of a composite World's entity, and empty for a composite level root (whose runtime id is its level's id).
    struct EntityGuid
    {
        std::string id;

        bool operator==(const EntityGuid&) const = default;
    };

    struct Name
    {
        std::string value;

        bool operator==(const Name&) const = default;
    };

    // The owning level: 0 for a standalone scene and for a composite World's own entities; i + 1 for CompositeWorld::levels[i].
    // ECS phase 8 (8a): a level table index (SceneLevels::LevelIndex is 16-bit; the table holds at most 65,535 levels). Stored in
    // 32 bits, the descriptor's UInt32 field.
    struct LevelOwner
    {
        std::uint32_t levelIndex = 0;

        bool operator==(const LevelOwner&) const = default;
    };

    // Present exactly when the object has a parent. `levelNode` mirrors SceneObjectDocument::parentIsLevelNode (a composite
    // Local Level root parented to its level root).
    struct Parent
    {
        Ecs::Entity entity;
        bool levelNode = false;

        bool operator==(const Parent&) const = default;
    };

    // The authored (local) transform.
    struct LocalTransform
    {
        Transform value;
    };

    // ECS phase 5 transform components. Only LocalTransform is authored (saved); the others are runtime state of the transform
    // system (SceneTransformSystem.h), never written to a document.

    // Hierarchy links: the first child of this entity, and this entity's next sibling under its parent (NullEntity at the end),
    // so walking a subtree and reparenting allocate nothing. Present on every entity of a hierarchy.
    struct Children
    {
        Ecs::Entity firstChild;
        Ecs::Entity nextSibling;

        bool operator==(const Children&) const = default;
    };

    // AS.6B gameplay override of the local transform (an object without a simulation pose); removed on Stop.
    struct RuntimeLocalTransform
    {
        Transform value;
    };

    // The accepted physics pose of a simulated root (root-only).
    struct SimulationPose
    {
        Physics::Pose value;
    };

    // The presented world: `current` as rendered now, `previous` as rendered at the last successful render (motion vectors).
    struct WorldTransform
    {
        Matrix4 current;
        Matrix4 previous;
    };

    // ECS phase 7 (7c): a gameplay-only entity spawned during Play, with its generated GUID (its physics and script id is the
    // shadow's RuntimeID(LevelOwner, guid)). It mirrors no document object, has no render slot, is never saved and is destroyed
    // at Stop.
    struct RuntimeEntity
    {
        std::string guid;
    };

    // A composite World's Local Level node (W4's synthetic placement node as a real entity); the level's roots are its children.
    // The translation is kept in double (D2); this phase still composes the float LocalTransform for rendering.
    struct LevelRoot
    {
        double translation[3] = {0.0, 0.0, 0.0};
        Vector3 rotation;
    };

    // The runtime slot (Scene render object) that presents this entity.
    struct RenderSlot
    {
        std::size_t slot = 0;
    };

    // ECS phase 6 (6c): the entity's place in its scene's document order (display, evaluation and saved order). Keys are sparse:
    // ascending in document order with gaps, so a deletion changes no other key and a creation at the end takes a key past
    // every other; only a reorder renumbers. Runtime state, never saved.
    struct DocumentOrder
    {
        std::uint64_t key = 0;
    };

    // Present when the object has a mesh reference, a material reference or a slot binding.
    struct MeshRenderer
    {
        std::string meshReference;
        std::string materialReference;
        // SceneObjectDocument::materialSlotBindings in map order.
        std::vector<std::pair<std::string, std::string>> materialSlotBindings;

        bool operator==(const MeshRenderer&) const = default;
    };

    struct Acoustics
    {
        std::shared_ptr<const AcousticSettings> value;
    };

    // ECS phase 8 (8f): a level's scene-level settings: its document without objects (camera, lighting, sky, haze, AIR, mist,
    // voxel bake, environment overrides, a World's members). Held per level by the shadow (the level table's row has no entity),
    // immutable and shared so a copy is cheap. Set at each mirror; 8g makes it editable through a transaction with undo.
    struct LevelSettings
    {
        std::shared_ptr<const SceneDocument> header;
    };

    // Every scene component's descriptor, registered on first use. A registration failure is a programming error: it is
    // logged and the registry holds the descriptors registered before it.
    const Ecs::DescriptorRegistry& Descriptors();

    // The registered descriptor for a key; a missing one is a programming error (std::logic_error).
    const Ecs::ComponentDescriptor& DescriptorFor(std::string_view key);

    // Post processing: the descriptor of PostLook (a level's Look, scene JSON "postLook"; a Post Volume's look).
    const Ecs::StructDescriptor& PostLookDescriptor();

    // ECS phase 3: one optional SceneObjectDocument component field, reached by its descriptor key.
    struct DocumentComponentSlot
    {
        std::string_view key;
        // The value, or nullptr when the object has none.
        const void* (*get)(const SceneObjectDocument& object) = nullptr;
        void* (*getMutable)(SceneObjectDocument& object) = nullptr;
        // Creates a default value (replacing any) and returns it.
        void* (*emplace)(SceneObjectDocument& object) = nullptr;
    };

    // In SceneObjectDocument member order.
    std::span<const DocumentComponentSlot> DocumentComponentSlots();
    const DocumentComponentSlot* FindDocumentComponentSlot(std::string_view key);

    // Generic equality over every optional component (presence and every described field).
    bool DocumentComponentsEqual(const SceneObjectDocument& left, const SceneObjectDocument& right);

    // A copy that will become a duplicate: every FieldDuplication::Reset field of every component takes its default (the
    // Main Camera designation, a Probe Volume's generated probes and baked references).
    void PrepareComponentsForDuplicate(SceneObjectDocument& object);
}
