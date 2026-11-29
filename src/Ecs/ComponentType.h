#pragma once

#include <cstdint>
#include <type_traits>

// ECS phase 1: component type identity.
//
// A component type id is a small dense integer assigned on the type's first use and fixed for the rest of the process.
// It keys the registry's pool table and the descriptor registry. It is NOT persistent: two runs may number types
// differently, so anything written to disk or compared across processes uses the descriptor key instead.
namespace Ecs
{
    using ComponentTypeId = std::uint32_t;

    inline constexpr ComponentTypeId InvalidComponentTypeId = UINT32_MAX;

    namespace Detail
    {
        // Thread-safe; ids are handed out in first-use order starting at 0.
        ComponentTypeId AllocateComponentTypeId() noexcept;
    }

    template<typename Component>
    ComponentTypeId ComponentTypeIdOf() noexcept
    {
        using Plain = std::remove_cvref_t<Component>;

        if constexpr(std::is_same_v<Plain, Component>)
        {
            // A function-local static initialises exactly once, even with concurrent first calls.
            static const ComponentTypeId id = Detail::AllocateComponentTypeId();
            return id;
        }
        else
        {
            return ComponentTypeIdOf<Plain>();
        }
    }
}
