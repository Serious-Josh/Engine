#pragma once

// ECS phase 4: one optional component of one scene object as a value, for generic edits and undo records.
//
// A ComponentValue holds one of the thirteen optional document components (present or absent); its alternative names the
// component (ComponentKey gives the descriptor key, the same as SceneEcs::DocumentComponentSlots). Reading, comparing and writing
// go through the document member of that alternative, so no code outside this file needs a per-component switch.

#include "Scene/SceneDocument.h"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

namespace SceneEcs
{
    // In DocumentComponentSlots order.
    using ComponentValue = std::variant<
        std::optional<Physics::PhysicsComponent>,
        std::optional<Physics::TriggerColliderComponent>,
        std::optional<Physics::CharacterControllerComponent>,
        std::optional<CameraComponent>,
        std::optional<LightComponent>,
        std::optional<ScriptComponent>,
        std::optional<AudioSourceComponent>,
        std::optional<AudioListenerComponent>,
        std::optional<AcousticSettings>,
        std::optional<ProbeVolumeComponent>,
        std::optional<VoxelSettings>,
        std::optional<AirMotorComponent>,
        std::optional<MistEmitterComponent>,
        std::optional<ThreadSetComponent>,
        std::optional<StreamingSourceComponent>,
        std::optional<StreamingCrossingComponent>,
        std::optional<SaveStateComponent>,
        std::optional<DecalComponent>,
        std::optional<PostVolumeComponent>,
        std::optional<RenderOptionsComponent>,
        std::optional<MatterVolumeComponent>,
        std::optional<MatterEmitterComponent>,
        std::optional<SurfaceUVComponent>,
        std::optional<MatterSurfaceComponent>>;

    // The document member that stores the component type `Optional` (one of ComponentValue's alternatives).
    template<typename Optional>
    constexpr auto DocumentMember() noexcept
    {
        if constexpr(std::is_same_v<Optional, std::optional<Physics::PhysicsComponent>>)
        {
            return &SceneObjectDocument::physics;
        }
        else if constexpr(std::is_same_v<Optional, std::optional<Physics::TriggerColliderComponent>>)
        {
            return &SceneObjectDocument::triggerCollider;
        }
        else if constexpr(std::is_same_v<Optional, std::optional<Physics::CharacterControllerComponent>>)
        {
            return &SceneObjectDocument::characterController;
        }
        else if constexpr(std::is_same_v<Optional, std::optional<CameraComponent>>)
        {
            return &SceneObjectDocument::camera;
        }
        else if constexpr(std::is_same_v<Optional, std::optional<LightComponent>>)
        {
            return &SceneObjectDocument::light;
        }
        else if constexpr(std::is_same_v<Optional, std::optional<ScriptComponent>>)
        {
            return &SceneObjectDocument::script;
        }
        else if constexpr(std::is_same_v<Optional, std::optional<AudioSourceComponent>>)
        {
            return &SceneObjectDocument::audioSource;
        }
        else if constexpr(std::is_same_v<Optional, std::optional<AudioListenerComponent>>)
        {
            return &SceneObjectDocument::audioListener;
        }
        else if constexpr(std::is_same_v<Optional, std::optional<AcousticSettings>>)
        {
            return &SceneObjectDocument::acoustics;
        }
        else if constexpr(std::is_same_v<Optional, std::optional<ProbeVolumeComponent>>)
        {
            return &SceneObjectDocument::probeVolume;
        }
        else if constexpr(std::is_same_v<Optional, std::optional<VoxelSettings>>)
        {
            return &SceneObjectDocument::voxel;
        }
        else if constexpr(std::is_same_v<Optional, std::optional<AirMotorComponent>>)
        {
            return &SceneObjectDocument::airMotor;
        }
        else if constexpr(std::is_same_v<Optional, std::optional<MistEmitterComponent>>)
        {
            return &SceneObjectDocument::mistEmitter;
        }
        else if constexpr(std::is_same_v<Optional, std::optional<ThreadSetComponent>>)
        {
            return &SceneObjectDocument::threadSet;
        }
        else if constexpr(std::is_same_v<Optional, std::optional<StreamingSourceComponent>>)
        {
            return &SceneObjectDocument::streamingSource;
        }
        else if constexpr(std::is_same_v<Optional, std::optional<StreamingCrossingComponent>>)
        {
            return &SceneObjectDocument::streamingCrossing;
        }
        else if constexpr(std::is_same_v<Optional, std::optional<SaveStateComponent>>)
        {
            return &SceneObjectDocument::saveState;
        }
        else if constexpr(std::is_same_v<Optional, std::optional<DecalComponent>>)
        {
            return &SceneObjectDocument::decal;
        }
        else if constexpr(std::is_same_v<Optional, std::optional<PostVolumeComponent>>)
        {
            return &SceneObjectDocument::postVolume;
        }
        else if constexpr(std::is_same_v<Optional, std::optional<RenderOptionsComponent>>)
        {
            return &SceneObjectDocument::renderOptions;
        }
        else if constexpr(std::is_same_v<Optional, std::optional<MatterVolumeComponent>>)
        {
            return &SceneObjectDocument::matterVolume;
        }
        else if constexpr(std::is_same_v<Optional, std::optional<MatterEmitterComponent>>)
        {
            return &SceneObjectDocument::matterEmitter;
        }
        else if constexpr(std::is_same_v<Optional, std::optional<SurfaceUVComponent>>)
        {
            return &SceneObjectDocument::surfaceUV;
        }
        else
        {
            static_assert(std::is_same_v<Optional, std::optional<MatterSurfaceComponent>>, "not a ComponentValue alternative");
            return &SceneObjectDocument::matterSurface;
        }
    }

    // The descriptor key of the value's component ("light", "audio_source", ...).
    std::string_view ComponentKey(const ComponentValue& value) noexcept;

    // Whether the value holds a component (false: the edit removes it, or the object has none).
    bool ComponentPresent(const ComponentValue& value) noexcept;

    // Whether `object`'s component of the value's kind equals the value (presence and the component's operator==).
    bool DocumentComponentEquals(const SceneObjectDocument& object, const ComponentValue& value);

    // A copy of `object`'s component of the same kind as `kind` (present or absent).
    ComponentValue ReadDocumentComponent(const SceneObjectDocument& object, const ComponentValue& kind);

    // Copies the value into `object`'s component of its kind (may allocate).
    void WriteDocumentComponent(SceneObjectDocument& object, const ComponentValue& value);

    // Before a commit: whether `object`'s slot of the value's kind must be engaged first (the value is present, the slot empty,
    // and the component's move construction may allocate); ReserveDocumentComponent engages it with a default component so the
    // commit only move-assigns, and ReleaseDocumentComponent empties it again if the commit does not happen.
    bool NeedsDocumentReservation(const SceneObjectDocument& object, const ComponentValue& value) noexcept;
    void ReserveDocumentComponent(SceneObjectDocument& object, const ComponentValue& value);
    void ReleaseDocumentComponent(SceneObjectDocument& object, const ComponentValue& kind) noexcept;

    // Moves the value into `object`'s component of its kind; cannot fail (after ReserveDocumentComponent).
    void MoveDocumentComponent(SceneObjectDocument& object, ComponentValue&& value) noexcept;

    // Bytes the value holds for history payload accounting: its storage plus the heap text and lists it owns.
    std::size_t ComponentPayloadBytes(const ComponentValue& value) noexcept;
}
