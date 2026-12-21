#pragma once

#include <d3d12.h>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

class DescriptorHeap
{
    public:
    // Low-overhead accounting; reading it never logs or allocates.
    struct Statistics
    {
        unsigned int capacity = 0;
        size_t allocated = 0;
        size_t available = 0;
        // Released, waiting for the frames that could still read them (EnableDeferredFrees).
        size_t pending = 0;
        size_t peakAllocated = 0;
        std::uint64_t failedAllocations = 0;
    };

    DescriptorHeap() = default;

    DescriptorHeap(const DescriptorHeap&) = delete;
    DescriptorHeap& operator=(const DescriptorHeap&) = delete;

    DescriptorHeap(DescriptorHeap&& other) noexcept;
    DescriptorHeap& operator=(DescriptorHeap&& other) noexcept;

    bool Initialize(
        ID3D12Device* device,
        D3D12_DESCRIPTOR_HEAP_TYPE type,
        unsigned int capacity,
        bool shaderVisible);

    void Shutdown();

    unsigned int Allocate();
    // Memory expansion phase E: takes a specific free index out of the free list for good (a descriptor shaders address by a
    // constant, such as the mip feedback buffer's). False when the index is out of range or already allocated.
    bool Reserve(unsigned int index);
    // With deferred frees enabled (EnableDeferredFrees), the index becomes allocatable again only after every frame that was
    // recorded before the free has completed on the GPU (Collect); otherwise at once.
    void Free(unsigned int index);
    size_t GetAvailableCount() const noexcept;

    // Memory expansion phase C: frees of a shader-visible heap read bindlessly (descriptor indices in tables, constants and
    // records of frames still in flight) wait for the frame queue, as TextureMemoryAllocator's ranges do. A streamed texture
    // or mesh released while an earlier frame still reads its SRV can then never hand that index to a new resource whose
    // descriptor the GPU would read instead. Debug: ENGINE_DESCRIPTOR_DEFERRED_FREE=0 frees at once (A/B).
    void EnableDeferredFrees();
    // Once per frame and after GPU drains, by the owner of the frame queue (as TextureMemoryAllocator::Collect): a pending
    // index is stamped with the last submitted fence the first time Collect sees it and returns to the free list once that
    // fence has completed or the submission lifetime changed.
    void Collect(std::uint64_t submissionLifetime, std::uint64_t lastSubmittedFence, std::uint64_t completedFence);
    size_t GetPendingCount() const;
    // Diagnostics: per index, 1 when a frame recorded now must not read it (free, or released before this frame began).
    void CollectReleased(std::vector<std::uint8_t>& released) const;
    unsigned int GetCapacity() const noexcept { return m_capacity; }

    // True when `count` descriptors can be allocated now. Lets transactions check capacity
    // before allocating anything, so exhaustion is detected without a partial allocation.
    bool CanAllocate(size_t count) const noexcept { return GetAvailableCount() >= count; }

    Statistics GetStatistics() const noexcept;

    D3D12_CPU_DESCRIPTOR_HANDLE GetCPUHandle(unsigned int index) const;
    D3D12_GPU_DESCRIPTOR_HANDLE GetGPUHandle(unsigned int index) const;

    ID3D12DescriptorHeap* GetHeap() const;

    unsigned int GetIndex(D3D12_CPU_DESCRIPTOR_HANDLE handle) const;

    private:
    ID3D12DescriptorHeap* m_heap = nullptr;

    D3D12_DESCRIPTOR_HEAP_TYPE m_type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;

    unsigned int m_descriptorSize = 0;
    unsigned int m_capacity = 0;
    std::vector<unsigned int> m_freeIndices;

    bool m_shaderVisible = false;

    size_t m_peakAllocated = 0;
    std::uint64_t m_failedAllocations = 0;

    // Exhaustion is logged once per episode; a Free ends the episode.
    bool m_exhaustionReported = false;

    struct PendingFree
    {
        unsigned int index = 0;
        bool stamped = false;
        std::uint64_t submissionLifetime = 0;
        std::uint64_t reusableAfterFence = 0;
    };

    bool m_deferredFrees = false;
    // Guards the free and pending indices: streamed meshes are created on job workers, and a texture lease may be released on any
    // thread; Collect runs on the renderer's thread.
    std::unique_ptr<std::mutex> m_mutex = std::make_unique<std::mutex>();
    std::vector<PendingFree> m_pendingFrees;
};
