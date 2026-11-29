#pragma once

#include "Ecs/ComponentDescriptor.h"

#include <cstdint>

// ECS phase 3: generic operations on component values, driven by their field descriptors. The values are the scene
// document's own component types (SceneEcsComponents.h); every function receives a pointer to one.
namespace DescriptorComponentOps
{
    // Whether one field holds the same value in both instances. Floats compare with ==, as the components' own operator==
    // does (so -0 equals +0 and NaN never equals itself); Struct fields compare field by field.
    bool FieldEqual(const Ecs::FieldDescriptor& field, const void* left, const void* right);

    // Whether every field matches.
    bool StructEqual(const Ecs::StructDescriptor& descriptor, const void* left, const void* right);

    // Copies one field's value from `source` to `target` (both instances of the field's owner).
    void CopyField(const Ecs::FieldDescriptor& field, const void* source, void* target);

    // Prepares a copied value for a duplicate: every FieldDuplication::Reset field (also inside nested structs) takes the
    // descriptor's default.
    void ApplyDuplication(const Ecs::StructDescriptor& descriptor, void* value);

    // Enum storage of 1, 2 or 4 bytes as an unsigned value.
    std::uint32_t ReadEnum(const Ecs::FieldDescriptor& field, const void* owner) noexcept;
    void WriteEnum(const Ecs::FieldDescriptor& field, void* owner, std::uint32_t value) noexcept;

    // The address of a field inside its owner.
    inline const void* FieldAddress(const Ecs::FieldDescriptor& field, const void* owner) noexcept
    {
        return static_cast<const unsigned char*>(owner) + field.offset;
    }

    inline void* FieldAddress(const Ecs::FieldDescriptor& field, void* owner) noexcept
    {
        return static_cast<unsigned char*>(owner) + field.offset;
    }
}
