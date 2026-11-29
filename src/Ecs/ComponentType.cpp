#include "Ecs/ComponentType.h"

#include <atomic>

namespace Ecs::Detail
{
    namespace
    {
        std::atomic<ComponentTypeId> g_nextComponentTypeId{0};
    }

    ComponentTypeId AllocateComponentTypeId() noexcept
    {
        return g_nextComponentTypeId.fetch_add(1, std::memory_order_relaxed);
    }
}
