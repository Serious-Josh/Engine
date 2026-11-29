#pragma once

#include <cstdint>

// ECS phase 1: process-wide storage accounting.
//
// Every registry adds the bytes its pools and entity tables hold (container capacities and sparse pages, not
// allocator overhead) to one atomic total, so the Editor's memory monitor can show a single "ECS pools" figure without
// knowing which registries exist. Per-type detail comes from Registry::MemoryReport. The total returns to zero once
// every registry is destroyed.
namespace Ecs::Memory
{
    // Safe from any thread.
    std::uint64_t AccountedBytes() noexcept;

    // Registries and pools only: apply the difference between a container's new and previous accounted size.
    void ApplyDelta(std::uint64_t previousBytes, std::uint64_t currentBytes) noexcept;
}
