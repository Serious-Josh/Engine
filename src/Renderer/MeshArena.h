#pragma once

#include <d3d12.h>

#include <cstddef>
#include <cstdint>
#include <memory>

#include "RayTracing/BLASMemoryPool.h"

// Shared GPU buffers for mesh data: every level's vertices, indices, clusters and per-vertex extras are 256-byte-aligned
// ranges of large blocks instead of a resource each. A range is freed when its last reference drops and reused once the
// frame queue has completed all work submitted by then (BLASMemoryPool.h). BLAS builds take their scratch the same way.
namespace MeshArena
{
    // ENGINE_MESH_ARENA=1. Off by default: no frame time gain was measured, and partly filled blocks cost 25-170 MiB.
    bool Enabled();

    // Blocks are never transitioned for one mesh's sake: all their data is read in this one state.
    inline constexpr D3D12_RESOURCE_STATES ReadState = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER |
        D3D12_RESOURCE_STATE_INDEX_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

    // Null when disabled or out of memory. Any thread. Scratch is pooled without the arena too (ENGINE_BLAS_SCRATCH_POOL=0: not).
    std::shared_ptr<const BLASMemoryAllocation> AllocateMeshData(ID3D12Device* device, std::size_t bytes);
    std::shared_ptr<const BLASMemoryAllocation> AllocateScratch(ID3D12Device* device, std::uint64_t bytes);

    // Keeps it until the GPU has finished the recording that is open now.
    void ReleaseAfterRecording(std::shared_ptr<const void> resource);

    // As BLASMemoryPool's, at the same points.
    void Collect(std::uint64_t submissionLifetime, std::uint64_t lastSubmittedFence, std::uint64_t completedFence);
    void Shutdown();
}
