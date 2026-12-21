#pragma once

#include "Renderer/Buffer.h"
#include "Renderer/ComputePipeline.h"
#include "Scene/Accumulation/AccumulationBricks.h"
#include "Voxel/VoxelResidency.h"

#include <cstdint>
#include <deque>
#include <unordered_map>
#include <vector>

class DescriptorHeap;
class ShaderLibrary;
class UploadBuffer;
struct ID3D12Device;
struct ID3D12GraphicsCommandList;

// Decal phase P4 (build/decals/Decal_System_Design.md §7.2, §8): the accumulation volume's GPU copy. A 64 MB pool of 2 KB pages
// (each brick's dry page and, with snow or ice, its snow page), a brick hash that maps a brick's key to its page slots
// (AccumulationShared.hlsli), and the apply pass that replays a frame's splats on the bricks they touch.
//
// The CPU store (Accumulation::Store) is authoritative. Each frame Apply takes its changes: removed bricks give their slots back
// (reused once the GPU is past the frame that last read them), new and loaded bricks are copied whole, and bricks that only
// changed get an apply job. Whole-brick copies are limited per frame; a brick waiting for its copy is not in the hash yet, and
// a later change to it refreshes the waiting copy from the store instead of making a job. Cost follows the changes.
class AccumulationVolume
{
public:
    // Hash entries (twice the pool's pages, so the hash stays under half full).
    static constexpr std::uint32_t HashSlotCount = 1u << 16u;
    // Whole pages copied per frame (2 MB) and apply jobs per frame; past them, the rest waits or becomes a copy.
    static constexpr std::uint32_t PageCopiesPerFrame = 1024u;
    static constexpr std::uint32_t JobsPerFrame = 32768u;
    static constexpr std::uint32_t JobSplatsPerFrame = 262144u;

    struct Statistics
    {
        std::uint32_t bricks = 0;
        std::uint32_t pages = 0;
        std::uint32_t waitingCopies = 0;
        std::uint32_t maximumProbe = 0;
        // This frame.
        std::uint32_t jobs = 0;
        std::uint32_t pagesCopied = 0;
    };

    bool Initialize(ID3D12Device* device, ShaderLibrary& shaderLibrary, DescriptorHeap& resourceHeap);
    bool IsInitialized() const
    {
        return m_apply.GetRootSignature() != nullptr;
    }

    void Shutdown();

    // Takes the store's changes of this frame (Accumulation::Store::TakeFrame); `store` provides the pages to copy.
    void Apply(const Accumulation::FrameInput& frame, const Accumulation::Store& store);

    // Records this frame's copies and apply jobs; afterwards the pool and the hash are readable by every stage. False when the
    // tables cannot be created or the upload space ran out (the rest is recorded next frame).
    bool Record(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer, std::uint64_t lastSubmissionFence,
        std::uint64_t completedFence);

    // Bricks are resident on the GPU (the shaders sample the volume).
    bool HasBricks() const
    {
        return m_resident != 0u;
    }

    // Bricks are resident or changes wait for Record.
    bool HasWork() const
    {
        return m_resident != 0u || !m_waiting.empty() || !m_jobWords.empty() || !m_dirtyHashSlots.empty() ||
            !m_retiring.empty();
    }

    // GPUDecalFrame's accumulation fields: the pool's raw SRV, the hash's SRV and its longest probe.
    std::uint32_t PoolIndex() const
    {
        return m_pool.GetDescriptorIndex();
    }

    std::uint32_t HashIndex() const
    {
        return m_hash.GetDescriptorIndex();
    }

    std::uint32_t MaximumProbe() const
    {
        return m_maximumProbe;
    }

    Statistics GetStatistics() const;

    // Verification: a resident brick's page slots (snow: UINT32_MAX without a snow page), and the pool buffer.
    bool SlotsOf(std::uint64_t key, std::uint32_t& drySlot, std::uint32_t& snowSlot) const
    {
        const auto found = m_entries.find(key);

        if(found == m_entries.end())
        {
            return false;
        }

        drySlot = found->second.drySlot;
        snowSlot = found->second.snowSlot;
        return true;
    }

    ID3D12Resource* PoolResource() const
    {
        return m_pool.GetResource();
    }

private:
    struct Entry
    {
        std::uint32_t hashSlot = 0;
        std::uint32_t drySlot = 0xFFFFFFFFu;
        std::uint32_t snowSlot = 0xFFFFFFFFu;
    };

    // A whole-brick copy waiting for upload space: the pages as the store had them when queued (refreshed on later changes).
    struct WaitingCopy
    {
        Accumulation::Page dry = {};
        std::unique_ptr<Accumulation::Page> snow;
    };

    bool EnsureTables();
    void RemoveBrick(std::uint64_t key);
    void RemoveSnowPage(std::uint64_t key);
    void QueueCopy(std::uint64_t key, const Accumulation::Store& store);
    // The hash: a key's slot (inserting it when absent), backward-shift removal, and the slots to upload.
    std::uint32_t HashInsert(std::uint64_t key);
    void HashErase(std::uint64_t key);
    void HashWrite(std::uint32_t slot);
    std::uint32_t AllocatePage();
    void RetirePage(std::uint32_t slot);

    ID3D12Device* m_device = nullptr;
    DescriptorHeap* m_resourceHeap = nullptr;
    ComputePipeline m_apply;
    Buffer m_pool;
    Buffer m_hash;
    std::uint64_t m_tablesSubmission = UINT64_MAX;
    bool m_hashNeedsFullUpload = true;

    Voxel::Residency::SlotAllocator m_pages{Accumulation::PoolPages};
    // Pages retired this frame (handed to m_pages at Record with the frame's fence).
    std::vector<std::uint32_t> m_retiring;

    // CPU mirror of the GPU hash.
    std::vector<std::uint64_t> m_hashKeys;
    std::vector<std::uint32_t> m_hashEntries;
    std::vector<std::uint32_t> m_dirtyHashSlots;
    std::uint32_t m_maximumProbe = 0;

    // Resident bricks (in the hash, pages uploaded) and bricks waiting for their copy.
    std::unordered_map<std::uint64_t, Entry> m_entries;
    std::unordered_map<std::uint64_t, WaitingCopy> m_waiting;
    std::deque<std::uint64_t> m_waitingOrder;
    std::uint32_t m_resident = 0;

    // This frame's jobs (GPUAccumulationJob), splats and per-job splat lists, recorded by Record.
    std::vector<std::uint32_t> m_jobWords;
    std::vector<Accumulation::QuantizedSplat> m_splats;
    std::vector<std::uint32_t> m_jobSplats;
    // This frame's job per brick (a copy queued later cancels it).
    std::unordered_map<std::uint64_t, std::uint32_t> m_jobOfKey;
    std::uint32_t m_pageCount = 0;
    std::uint32_t m_lastJobs = 0;
    std::uint32_t m_lastCopies = 0;
};
