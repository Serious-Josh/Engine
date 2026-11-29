#include "Ecs/EcsMemory.h"

#include <atomic>

namespace Ecs::Memory
{
    namespace
    {
        std::atomic<std::uint64_t> g_accountedBytes{0};
    }

    std::uint64_t AccountedBytes() noexcept
    {
        return g_accountedBytes.load(std::memory_order_relaxed);
    }

    void ApplyDelta(std::uint64_t previousBytes, std::uint64_t currentBytes) noexcept
    {
        if(currentBytes > previousBytes)
        {
            g_accountedBytes.fetch_add(currentBytes - previousBytes, std::memory_order_relaxed);
        }
        else if(currentBytes < previousBytes)
        {
            g_accountedBytes.fetch_sub(previousBytes - currentBytes, std::memory_order_relaxed);
        }
    }
}
