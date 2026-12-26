#include "Scene/SceneComponentEdit.h"

#include "Scene/SceneEcsComponents.h"

#include <type_traits>

namespace SceneEcs
{
    namespace
    {
        // The commit moves values into the document. A component whose move construction may allocate (MSVC's std::map, in
        // AcousticSettings) is only move-assigned there: ReserveDocumentComponent engages its slot first.
        template<typename Optional>
        constexpr bool NothrowConstructible = std::is_nothrow_move_constructible_v<typename Optional::value_type>;

        static_assert(std::variant_size_v<ComponentValue> == 24, "ComponentValue must list every optional document component");

        template<std::size_t... Index>
        constexpr bool AllNothrowAssignable(std::index_sequence<Index...>)
        {
            return (std::is_nothrow_move_assignable_v<typename std::variant_alternative_t<Index, ComponentValue>::value_type> && ...);
        }

        static_assert(AllNothrowAssignable(std::make_index_sequence<std::variant_size_v<ComponentValue>>()),
            "every component must move-assign without throwing");

        std::size_t TextBytes(const std::string& text) noexcept
        {
            return text.capacity();
        }

        template<typename Component>
        std::size_t HeapBytes(const Component& component) noexcept
        {
            if constexpr(std::is_same_v<Component, ScriptComponent>)
            {
                return TextBytes(component.scriptReference) + TextBytes(component.className);
            }
            else if constexpr(std::is_same_v<Component, AudioSourceComponent>)
            {
                return TextBytes(component.eventGuid) + TextBytes(component.eventPath);
            }
            else if constexpr(std::is_same_v<Component, AcousticSettings>)
            {
                std::size_t bytes = 0;

                // One map node per entry, as the Inspector's acoustic history counted them.
                for(const auto& [key, reference] : component.submeshMaterials)
                {
                    bytes += key.capacity() + reference.capacity() + 64;
                }

                return bytes;
            }
            else if constexpr(std::is_same_v<Component, DecalComponent>)
            {
                return TextBytes(component.material) + TextBytes(component.parent.level) + TextBytes(component.parent.id);
            }
            else if constexpr(std::is_same_v<Component, StreamingCrossingComponent>)
            {
                std::size_t bytes = (component.load.capacity() + component.unload.capacity()) * sizeof(std::string);

                for(const std::vector<std::string>* levels : {&component.load, &component.unload})
                {
                    for(const std::string& level : *levels)
                    {
                        bytes += TextBytes(level);
                    }
                }

                return bytes;
            }
            else if constexpr(std::is_same_v<Component, ProbeVolumeComponent>)
            {
                return component.manualProbes.capacity() * sizeof(component.manualProbes[0]) + TextBytes(component.probeBatch) +
                    TextBytes(component.bakedReflections) + TextBytes(component.bakedPathing);
            }
            else if constexpr(std::is_same_v<Component, ThreadSetComponent>)
            {
                // Threads: an estimate from the lists' capacities (strings counted by capacity where they matter).
                const Threads::ThreadSetData& data = component.data;
                std::size_t bytes = data.styles.capacity() * sizeof(Threads::ThreadStyle) + data.paths.capacity() * sizeof(Threads::ThreadPath) +
                    data.fills.capacity() * sizeof(Threads::ThreadFill) + data.ties.capacity() * sizeof(Threads::Tie) +
                    TextBytes(data.strandsFile) + data.settleIgnore.capacity() * sizeof(std::string);

                for(const std::string& id : data.settleIgnore)
                {
                    bytes += TextBytes(id);
                }

                for(const Threads::ThreadPath& path : data.paths)
                {
                    bytes += path.anchors.capacity() * sizeof(Threads::Anchor) + path.spans.capacity() * sizeof(Threads::Span) +
                        TextBytes(path.material);
                }

                for(const Threads::ThreadFill& fill : data.fills)
                {
                    bytes += fill.radiusMix.capacity() * sizeof(Threads::WeightedRadius) +
                        fill.materialMix.capacity() * sizeof(Threads::WeightedMaterial) +
                        fill.supportMix.capacity() * sizeof(Threads::WeightedSupport) +
                        fill.supportEdits.capacity() * sizeof(Threads::SupportEdit) +
                        fill.threadOverrides.capacity() * sizeof(Threads::FillThreadOverride);
                }

                for(const Threads::Tie& tie : data.ties)
                {
                    bytes += tie.members.capacity() * sizeof(Threads::ThreadRef);
                }

                return bytes;
            }
            else if constexpr(std::is_same_v<Component, MatterEmitterComponent>)
            {
                std::size_t bytes = TextBytes(component.substance) + component.modules.capacity() * sizeof(MatterEmitterModule);

                for(const MatterEmitterModule& module : component.modules)
                {
                    bytes += TextBytes(module.reference);
                }

                return bytes;
            }
            else if constexpr(std::is_same_v<Component, SurfaceUVComponent>)
            {
                std::size_t bytes = 0;

                for(const auto& [slot, transform] : component.slots)
                {
                    // A map node: the key text, the value and the tree links.
                    bytes += TextBytes(slot) + sizeof(transform) + 4 * sizeof(void*);
                }

                return bytes;
            }
            else
            {
                // Every other component is stored inline.
                return 0;
            }
        }
    }

    std::string_view ComponentKey(const ComponentValue& value) noexcept
    {
        return DocumentComponentSlots()[value.index()].key;
    }

    bool ComponentPresent(const ComponentValue& value) noexcept
    {
        return std::visit([](const auto& component) { return component.has_value(); }, value);
    }

    bool DocumentComponentEquals(const SceneObjectDocument& object, const ComponentValue& value)
    {
        return std::visit(
            [&](const auto& component)
            {
                using Optional = std::remove_cvref_t<decltype(component)>;
                return object.*DocumentMember<Optional>() == component;
            },
            value);
    }

    ComponentValue ReadDocumentComponent(const SceneObjectDocument& object, const ComponentValue& kind)
    {
        return std::visit(
            [&](const auto& component) -> ComponentValue
            {
                using Optional = std::remove_cvref_t<decltype(component)>;
                return ComponentValue(std::in_place_type<Optional>, object.*DocumentMember<Optional>());
            },
            kind);
    }

    void WriteDocumentComponent(SceneObjectDocument& object, const ComponentValue& value)
    {
        std::visit(
            [&](const auto& component)
            {
                using Optional = std::remove_cvref_t<decltype(component)>;
                object.*DocumentMember<Optional>() = component;
            },
            value);
    }

    bool NeedsDocumentReservation(const SceneObjectDocument& object, const ComponentValue& value) noexcept
    {
        return std::visit(
            [&](const auto& component) noexcept
            {
                using Optional = std::remove_cvref_t<decltype(component)>;
                return !NothrowConstructible<Optional> && component.has_value() && !(object.*DocumentMember<Optional>()).has_value();
            },
            value);
    }

    void ReserveDocumentComponent(SceneObjectDocument& object, const ComponentValue& value)
    {
        std::visit(
            [&](const auto& component)
            {
                using Optional = std::remove_cvref_t<decltype(component)>;
                auto& slot = object.*DocumentMember<Optional>();

                if(component && !slot)
                {
                    slot.emplace();
                }
            },
            value);
    }

    void ReleaseDocumentComponent(SceneObjectDocument& object, const ComponentValue& kind) noexcept
    {
        std::visit(
            [&](const auto& component) noexcept
            {
                using Optional = std::remove_cvref_t<decltype(component)>;
                (object.*DocumentMember<Optional>()).reset();
            },
            kind);
    }

    void MoveDocumentComponent(SceneObjectDocument& object, ComponentValue&& value) noexcept
    {
        std::visit(
            [&](auto& component) noexcept
            {
                using Optional = std::remove_cvref_t<decltype(component)>;
                auto& slot = object.*DocumentMember<Optional>();

                if(!component)
                {
                    slot.reset();
                    return;
                }

                if constexpr(NothrowConstructible<Optional>)
                {
                    slot = std::move(component);
                }
                else
                {
                    // Engaged by ReserveDocumentComponent: assignment only.
                    *slot = std::move(*component);
                }
            },
            value);
    }

    std::size_t ComponentPayloadBytes(const ComponentValue& value) noexcept
    {
        return sizeof(ComponentValue) + std::visit(
            [](const auto& component) -> std::size_t
            {
                return component ? HeapBytes(*component) : 0;
            },
            value);
    }
}
