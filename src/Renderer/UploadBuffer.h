#pragma once

#include <d3d12.h>
#include <cstddef>
#include <cstdint>
#include <vector>

class DescriptorHeap;

// Where an upload allocation lives, for copies out of it (CopyBufferRegion source): the ring resource or an overflow page.
struct UploadLocation
{
    ID3D12Resource* resource = nullptr;
    std::uint64_t offset = 0;
};

class UploadBuffer
{
    public:
    UploadBuffer() = default;

    UploadBuffer(const UploadBuffer&) = delete;
    UploadBuffer& operator=(const UploadBuffer&) = delete;

    bool Initialize(
        ID3D12Device* device,
        std::size_t capacityPerFrame,
        unsigned int frameCount);

    void Shutdown();
    void Swap(UploadBuffer& other) noexcept;

    void Reset(unsigned int frameIndex);

    // Bytes allocated in the current frame (its ring region plus any overflow pages), and the ring region's capacity.
    std::size_t GetFrameBytesUsed() const noexcept
    {
        return m_offset - m_frameOffset + m_overflowBytesUsed;
    }

    // Overflow pages currently held across all frame slots, including outgrown ones about to be released.
    std::size_t GetOverflowBytesRetained() const noexcept;

    std::size_t GetCapacityPerFrame() const noexcept
    {
        return m_capacityPerFrame;
    }

    // The overflow each frame slot keeps at least once it has grown one (0: only what its last frame needed). For a caller that
    // uploads a known large block now and then (the Weather Field's states): its uploads stop growing and dropping pages.
    void SetOverflowFloor(std::size_t bytes) noexcept
    {
        m_overflowFloor = bytes;
    }

    D3D12_GPU_VIRTUAL_ADDRESS Allocate(
        const void* data,
        std::size_t size,
        std::size_t alignment);

    // The same allocation, also reporting its resource and offset; `location` is untouched on failure (0).
    D3D12_GPU_VIRTUAL_ADDRESS Allocate(
        const void* data,
        std::size_t size,
        std::size_t alignment,
        UploadLocation& location);

    ID3D12Resource* GetResource() const
    {
        return m_resource;
    };

    bool CreateRawSRV(
        ID3D12Device* device,
        DescriptorHeap& descriptorHeap,
        D3D12_GPU_VIRTUAL_ADDRESS gpuAddress,
        std::size_t size,
        unsigned int& descriptorIndex) const;

    private:
    // An upload page a frame slot uses once its ring region is full. Owned by that slot: reused from the slot's next Reset,
    // which runs only after the slot's previous submission completed, so no page is rewritten while the GPU reads it.
    struct OverflowPage
    {
        ID3D12Resource* resource = nullptr;
        unsigned char* mappedData = nullptr;
        std::size_t capacity = 0;
    };

    // One frame slot's overflow. Reset keeps it at what the slot's last frame needed: several pages become one, and a page
    // that stays far too large is replaced.
    struct OverflowSlot
    {
        std::vector<OverflowPage> pages;
        // Outgrown, released at the slot's next Reset.
        std::vector<OverflowPage> retired;
        // What the slot's last frame allocated, with worst-case alignment.
        std::size_t bytesNeeded = 0;
        // Consecutive Resets that found the page far too large.
        unsigned int oversizedFrames = 0;

        std::size_t GetCapacity() const noexcept;
    };

    // Bounds overflow per frame slot, so a runaway caller fails its allocation instead of growing without limit.
    // The densest scene so far (48,000 objects) needs 42 MiB.
    static constexpr std::size_t MaxOverflowBytesPerFrame = 128u * 1024u * 1024u;

    D3D12_GPU_VIRTUAL_ADDRESS AllocateOverflow(const void* data, std::size_t size, std::size_t alignment,
        UploadLocation& location);

    bool CreateOverflowPage(std::size_t capacity, OverflowPage& page) const;
    void FitOverflowSlot(OverflowSlot& slot);

    static void ReleasePages(std::vector<OverflowPage>& pages);

    ID3D12Device* m_device = nullptr;
    ID3D12Resource* m_resource = nullptr;

    unsigned char* m_mappedData = nullptr;

    std::size_t m_capacityPerFrame = 0;
    std::size_t m_frameOffset = 0;
    std::size_t m_offset = 0;

    unsigned int m_frameCount = 0;

    std::vector<OverflowSlot> m_overflowSlots; // Per frame slot.
    unsigned int m_frameIndex = 0;
    std::size_t m_overflowPage = 0;
    std::size_t m_overflowOffset = 0;
    std::size_t m_overflowBytesUsed = 0;
    std::size_t m_overflowFloor = 0;
};
