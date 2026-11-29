#pragma once

#include "Ecs/ComponentDescriptor.h"
#include "Ecs/Registry.h"

#include <algorithm>
#include <span>
#include <string>
#include <string_view>

// ECS phase 8 (8f): descriptor-driven access to an entity's components, so readers that turn a registry back into data (save
// extraction) handle every registered component without a hand-written field list.
namespace Ecs
{
    // The value of `descriptor`'s component that `entity` holds, as the described type (unboxed for a boxed one), or null.
    inline const void* FindDescribedValue(const Registry& registry, const ComponentDescriptor& descriptor, Entity entity) noexcept
    {
        const bool boxed = descriptor.storedTypeId != InvalidComponentTypeId;
        const void* stored = registry.TryGetErased(boxed ? descriptor.storedTypeId : descriptor.typeId, entity);

        if(stored == nullptr || !boxed)
        {
            return stored;
        }

        return descriptor.unbox != nullptr ? descriptor.unbox(stored) : nullptr;
    }

    // Copies every Authored component `entity` holds, in registration order, except the descriptors in `skipKeys` (the ones the
    // caller extracts itself), to the place `emplace(descriptor)` returns (it creates the target's value). A component the target
    // has no place for (`emplace` returns null) fails the copy and is named in `error`: a new component reaches every target that
    // has a place for it, and is never dropped silently from one that has none.
    template<typename Emplace>
    bool CopyPersistentComponents(const Registry& registry, const DescriptorRegistry& descriptors, Entity entity,
        std::span<const std::string_view> skipKeys, Emplace&& emplace, std::string& error)
    {
        for(const ComponentDescriptor& descriptor : descriptors.All())
        {
            if(descriptor.persistence != ComponentPersistence::Authored || std::ranges::find(skipKeys, descriptor.key) != skipKeys.end())
            {
                continue;
            }

            const void* value = FindDescribedValue(registry, descriptor, entity);

            if(value == nullptr)
            {
                continue;
            }

            void* target = emplace(descriptor);

            if(target == nullptr || descriptor.copyValue == nullptr)
            {
                error = "component '" + std::string(descriptor.key) + "' has no place in the extracted value";
                return false;
            }

            descriptor.copyValue(target, value);
        }

        return true;
    }
}
