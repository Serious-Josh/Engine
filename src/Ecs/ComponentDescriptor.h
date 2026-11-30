#pragma once

#include "Ecs/ComponentType.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// ECS phase 1: component descriptors.
//
// A descriptor is declared once per component type and says what generic code (serialization, the Inspector, the Add
// menu, transactions) needs to know about it: a stable key, a version, how it persists, its fields, a validator, its
// rules and its Editor presentation. Phase 1 provides the types and the registry only; no Engine component is declared
// yet and no serializer or Inspector reads descriptors yet.
//
// Lifetime: descriptors hold string_views and spans. Everything they reference must have static storage (declare the
// field tables and rule lists as namespace-scope constexpr data next to the component).
namespace Ecs
{
    enum class ComponentPersistence : std::uint8_t
    {
        // Saved in authored scene files and edited in the Editor.
        Authored,
        // Never saved; rebuilt from authored data or simulation each session.
        Runtime,
        // Saved only in game save states, not in authored scenes.
        SaveState
    };

    enum class FieldType : std::uint8_t
    {
        Bool,
        Int32,
        UInt32,
        Int64,
        UInt64,
        Float,
        Float2,
        Float3,
        Float4,
        Quaternion,
        ColorRgb,
        ColorRgba,
        // An integer-backed enumeration of FieldDescriptor::enumBytes bytes, named by FieldDescriptor::enumNames.
        Enum,
        String,
        AssetReference,
        EntityReference,
        // Phase 3: a nested struct described by FieldDescriptor::nested.
        Struct,
        // std::array<float, 3> (Float3 is a Vector3-like struct of three floats).
        FloatArray3,
        // std::vector<std::array<float, 3>>.
        Float3List,
        // std::map<std::string, std::string>.
        StringMap,
        // ECS phase 8 (8d, 19.7): Ecs::EntityRef, a persistent reference (level asset id, GUID). EntityReference above is a
        // runtime handle and is never saved.
        EntityRef,
        // Threads: a value whose own code compares, copies and persists it (FieldDescriptor::custom), for nested, variable-size data
        // such as a Thread Set's paths, spans and fills. Persisted as JSON text in scenes and as bytes in the side column of
        // cooked data. Appended last: FieldType values are persisted.
        Custom
    };

    // Bytes a field of the type occupies, or 0 when its size is the C++ type's own (String, AssetReference).
    std::size_t FixedFieldSize(FieldType type) noexcept;

    struct FieldRange
    {
        double minimum = 0.0;
        double maximum = 0.0;
    };

    // One named value of an Enum field. A name added in a later data version is refused by data older than it.
    struct EnumName
    {
        std::string_view name;
        std::uint32_t value = 0;
        std::uint32_t sinceVersion = 0;
    };

    enum class FieldWrite : std::uint8_t
    {
        Always,
        // Omitted while the value equals the component's default (so older data stays byte-identical).
        WhenNotDefault
    };

    enum class FieldRead : std::uint8_t
    {
        Required,
        // Absent keeps the default.
        Optional
    };

    // How a field is persisted. Format-neutral: a codec (the scene JSON codec today) interprets it. Data versions are the
    // persisted format's own (the scene schema version), not ComponentDescriptor::version.
    struct FieldPersistence
    {
        // The persisted name; empty uses FieldDescriptor::name.
        std::string_view key;
        // Data older than this neither stores nor accepts the field; it keeps its default.
        std::uint32_t sinceVersion = 0;
        FieldWrite write = FieldWrite::Always;
        FieldRead read = FieldRead::Required;
        // Names the field in read failures ("Light intensity" -> "Light intensity must be a number."); empty uses the
        // codec's own type errors.
        std::string_view errorLabel;
        // A value of the wrong kind is refused with this message ("{id}" expands to the owning object's id).
        std::string_view typeMessage;
        // An Enum name the field does not know is refused with this message ("{name}" expands to the name read).
        std::string_view invalidMessage;
    };

    enum class FieldDuplication : std::uint8_t
    {
        Copy,
        // A duplicate starts with the default value (generated references, the Main Camera designation).
        Reset
    };

    struct StructDescriptor;

    // The operations a Custom field supplies. Format-neutral: the scene codec hands JSON text, the cooked codec bytes, so the ECS
    // core never depends on a file format. Every function receives the field's address.
    struct CustomFieldCodec
    {
        bool (*equal)(const void* left, const void* right) = nullptr;
        void (*copy)(void* target, const void* source) = nullptr;
        // Compact JSON text of the value.
        std::string (*toJson)(const void* value) = nullptr;
        // Replaces the value from JSON text; false and `error` set on bad data (the value may then be partly written).
        bool (*fromJson)(void* value, std::string_view json, std::string& error) = nullptr;
        // Deterministic bytes of the value (the same value gives the same bytes).
        std::vector<std::byte> (*toBytes)(const void* value) = nullptr;
        bool (*fromBytes)(void* value, std::span<const std::byte> bytes, std::string& error) = nullptr;
    };

    struct FieldDescriptor
    {
        std::string_view name;
        FieldType type = FieldType::Float;
        // offsetof(Component, member).
        std::size_t offset = 0;
        // Display units ("m", "lm", "deg"); empty when unitless.
        std::string_view units;
        std::optional<FieldRange> range;
        // Enum fields.
        std::span<const EnumName> enumNames;
        std::uint8_t enumBytes = 4;
        // Struct fields.
        const StructDescriptor* nested = nullptr;
        // Custom fields.
        const CustomFieldCodec* custom = nullptr;
        FieldPersistence persistence;
        FieldDuplication duplication = FieldDuplication::Copy;
        // The Inspector's label ("Capsule Radius"); empty uses `name`. The generic drawer adds the axis and the unit.
        std::string_view editorLabel;
    };

    // Returns false and describes the problem in `error` when the value is invalid. Receives a Component*.
    using ComponentValidator = bool (*)(const void* component, std::string& error);

    // Kinds of persisted values a ValueCheck can require.
    enum class ValueKind : std::uint8_t
    {
        Bool,
        String,
        Number,
        Array,
        Object
    };

    // One persisted value that must have `kind` (and, when `oneOf` is not empty, be one of those strings).
    struct ValueCheck
    {
        std::string_view key;
        ValueKind kind = ValueKind::Bool;
        // Absent passes.
        bool optional = false;
        std::span<const std::string_view> oneOf;
    };

    // Checks a codec runs, in order, before reading any field; the first failing group's message is the error ("{id}"
    // expands to the owning object's id).
    struct ValueCheckGroup
    {
        std::span<const ValueCheck> checks;
        std::string_view message;
    };

    // A struct nested in a component (Physics box dimensions, Camera exposure), or a component's own fields.
    struct StructDescriptor
    {
        std::size_t size = 0;
        // A default-constructed instance (WhenNotDefault writes and Reset duplication compare or copy from it).
        const void* defaults = nullptr;
        // In persisted read order (which decides which of several faults a reader reports first).
        std::span<const FieldDescriptor> fields;
        std::span<const ValueCheckGroup> checks;
        ComponentValidator validate = nullptr;
        // "{error}" is the validator's message, "{id}" the owning object's id.
        std::string_view validateMessage = "{error}";
    };

    // One default-constructed instance per type, for the lifetime of the process.
    template<typename Type>
    const Type& DefaultInstance()
    {
        static const Type instance{};
        return instance;
    }

    // A struct's StructDescriptor with its size and defaults filled in.
    template<typename Struct>
    StructDescriptor DescribeStruct(std::span<const FieldDescriptor> fields)
    {
        StructDescriptor descriptor;
        descriptor.size = sizeof(Struct);
        descriptor.defaults = &DefaultInstance<Struct>();
        descriptor.fields = fields;
        return descriptor;
    }

    struct ComponentRules
    {
        // Keys of components an entity with this one must not have.
        std::span<const std::string_view> exclusiveWith;
        // Keys of components an entity with this one must also have.
        std::span<const std::string_view> required;
        // Only on hierarchy roots. Phase 1 has no hierarchy: transactions refuse a root-only component (fail closed)
        // until the hierarchy phase supplies the check.
        bool rootOnly = false;
    };

    struct ComponentEditorInfo
    {
        std::string_view displayName;
        // Path in the Inspector's Add Component menu ("Rendering/Light"); empty keeps it out of the menu.
        std::string_view addMenuPath;
        // A custom Inspector drawer's id; empty uses the generic field drawer.
        std::string_view customDrawerId;
    };

    struct ComponentDescriptor
    {
        // Persistent identity ("light"), used in files and across processes, unlike the type id.
        std::string_view key;
        // Data version, starting at 1; raised when the persisted layout changes.
        std::uint32_t version = 1;
        ComponentPersistence persistence = ComponentPersistence::Authored;
        ComponentTypeId typeId = InvalidComponentTypeId;
        std::size_t size = 0;
        // In persisted read order (see StructDescriptor::fields).
        std::span<const FieldDescriptor> fields;
        ComponentValidator validate = nullptr;
        ComponentRules rules;
        ComponentEditorInfo editor;
        // Phase 3: a default-constructed instance (set by DescribeComponent).
        const void* defaults = nullptr;
        // The component's persisted name ("triggerCollider"); empty uses `key`.
        std::string_view persistedKey;
        std::span<const ValueCheckGroup> checks;
        // See StructDescriptor::validateMessage.
        std::string_view validateMessage = "{error}";
        // ECS phase 8 (8f): copy-assigns a whole value of the described type (set by DescribeComponent), so descriptor-driven
        // extraction copies members no field describes too.
        void (*copyValue)(void* target, const void* source) = nullptr;
        // 8f: the type a registry stores the value as, when it is not `typeId` (a boxed value), and the described value inside
        // a stored one. InvalidComponentTypeId: stored as `typeId` itself.
        ComponentTypeId storedTypeId = InvalidComponentTypeId;
        const void* (*unbox)(const void* stored) = nullptr;

        // The component's own fields as a StructDescriptor, for code that treats components and nested structs alike.
        StructDescriptor AsStruct() const noexcept
        {
            return StructDescriptor{size, defaults, fields, checks, validate, validateMessage};
        }

        std::string_view PersistedKey() const noexcept
        {
            return persistedKey.empty() ? key : persistedKey;
        }
    };

    // A descriptor with the type-derived members filled in.
    template<typename Component>
    ComponentDescriptor DescribeComponent(std::string_view key, std::uint32_t version, ComponentPersistence persistence)
    {
        ComponentDescriptor descriptor;
        descriptor.key = key;
        descriptor.version = version;
        descriptor.persistence = persistence;
        descriptor.typeId = ComponentTypeIdOf<Component>();
        descriptor.size = sizeof(Component);
        descriptor.defaults = &DefaultInstance<Component>();
        descriptor.copyValue = [](void* target, const void* source)
        {
            *static_cast<Component*>(target) = *static_cast<const Component*>(source);
        };
        return descriptor;
    }

    // Adapts bool Validate(const Component&, std::string&) to ComponentValidator.
    template<typename Component, bool (*Validate)(const Component&, std::string&)>
    ComponentValidator TypedValidator() noexcept
    {
        return [](const void* component, std::string& error)
        {
            return Validate(*static_cast<const Component*>(component), error);
        };
    }

    // Single-threaded, like the registries that consult it. Registration happens at startup.
    class DescriptorRegistry
    {
        public:
        // Refuses (false, `error` set, nothing registered) an empty or whitespace key, a duplicate key or type, a
        // version of 0, an invalid type id or size, fields with empty or duplicate names, fields outside the
        // component, inverted ranges, and rules that name the component itself or an empty key.
        bool Register(const ComponentDescriptor& descriptor, std::string& error);

        const ComponentDescriptor* Find(std::string_view key) const noexcept;
        const ComponentDescriptor* FindByType(ComponentTypeId typeId) const noexcept;

        std::size_t Count() const noexcept
        {
            return m_descriptors.size();
        }

        // In registration order.
        std::span<const ComponentDescriptor> All() const noexcept
        {
            return m_descriptors;
        }

        private:
        // Pointers returned by Find and FindByType stay valid until the next Register.
        std::vector<ComponentDescriptor> m_descriptors;
        std::unordered_map<std::string_view, std::size_t> m_byKey;
        // Indexed by type id; SIZE_MAX where none is registered.
        std::vector<std::size_t> m_byType;
    };
}
