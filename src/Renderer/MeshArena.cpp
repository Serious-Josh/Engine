#include "MeshArena.h"

#include "TextureMemoryAllocator.h"
#include "Core/Log.h"

#include <cstdlib>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
    BLASMemoryPool& MeshPool()
    {
        static BLASMemoryPool pool({"Mesh arena", 32ull << 20, 2, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_NONE,
            MemoryCategory::MeshesTextures});
        return pool;
    }

    BLASMemoryPool& ScratchPool()
    {
        static BLASMemoryPool pool({"BLAS scratch pool", 16ull << 20, 2, D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, MemoryCategory::AccelerationStructures});
        return pool;
    }

    struct PendingRelease
    {
        std::shared_ptr<const void> resource;
        bool stamped = false;
        std::uint64_t submissionLifetime = 0;
        std::uint64_t fence = 0;
    };

    std::mutex g_releaseMutex;
    std::vector<PendingRelease> g_releases;

    std::shared_ptr<const BLASMemoryAllocation> Allocate(BLASMemoryPool& pool, ID3D12Device* device, std::uint64_t bytes)
    {
        // The upload or build that first writes a block activates it.
        const TextureMemoryAllocator::ActivatedBufferScope placement;
        std::string error;
        auto allocation = BLASMemoryPool::Allocate(&pool, device, bytes, error);

        if(!allocation)
        {
            Log::Warning(error);
        }

        return allocation;
    }
}

namespace
{
    // Temporary build memory comes from shared blocks even without the mesh arena: while levels stream in, every new structure
    // otherwise created a buffer of its own. ENGINE_BLAS_SCRATCH_POOL=0: one buffer per build, as before.
    bool ScratchPooled()
    {
        static const bool enabled = []()
        {
            const char* value = std::getenv("ENGINE_BLAS_SCRATCH_POOL");
            return !value || std::string_view(value) != "0";
        }();

        return enabled || MeshArena::Enabled();
    }
}

bool MeshArena::Enabled()
{
    static const bool enabled = []()
    {
        const char* value = std::getenv("ENGINE_MESH_ARENA");
        return value && std::string_view(value) == "1";
    }();

    return enabled;
}

std::shared_ptr<const BLASMemoryAllocation> MeshArena::AllocateMeshData(ID3D12Device* device, std::size_t bytes)
{
    return Enabled() ? Allocate(MeshPool(), device, bytes) : nullptr;
}

std::shared_ptr<const BLASMemoryAllocation> MeshArena::AllocateScratch(ID3D12Device* device, std::uint64_t bytes)
{
    return ScratchPooled() ? Allocate(ScratchPool(), device, bytes) : nullptr;
}

void MeshArena::ReleaseAfterRecording(std::shared_ptr<const void> resource)
{
    const std::lock_guard lock(g_releaseMutex);
    g_releases.push_back({std::move(resource)});
}

void MeshArena::Collect(std::uint64_t submissionLifetime, std::uint64_t lastSubmittedFence, std::uint64_t completedFence)
{
    std::vector<std::shared_ptr<const void>> released;

    {
        const std::lock_guard lock(g_releaseMutex);
        std::erase_if(g_releases, [&](PendingRelease& pending)
        {
            if(!pending.stamped)
            {
                pending.stamped = true;
                pending.submissionLifetime = submissionLifetime;
                pending.fence = lastSubmittedFence;
            }

            if(pending.submissionLifetime == submissionLifetime &&
                (completedFence == UINT64_MAX || completedFence < pending.fence))
            {
                return false;
            }

            released.push_back(std::move(pending.resource));
            return true;
        });
    }

    MeshPool().Collect(submissionLifetime, lastSubmittedFence, completedFence);
    ScratchPool().Collect(submissionLifetime, lastSubmittedFence, completedFence);
}

void MeshArena::Shutdown()
{
    {
        const std::lock_guard lock(g_releaseMutex);
        g_releases.clear();
    }

    MeshPool().Shutdown();
    ScratchPool().Shutdown();
}
