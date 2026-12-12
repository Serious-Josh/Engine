#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <deque>
#include <optional>

// Memory expansion phase C: the copy queue's upload ring (CommandContext::BeginCopyUploads). One persistently mapped UPLOAD
// buffer; allocations are made in FIFO order during a frame recording and stay pending until that frame's copy submission is
// known: CommitPending tags them with its copy fence (they are reused once the copy queue completes it), DiscardPending returns
// them at once (the recording submitted no copies), and an uncertain submission (fence 0) keeps them until ReleaseAll, which
// requires a GPU drain. Render thread only.
class CopyUploadRing
{
public:
    // D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT: texture copy footprints start on 512-byte offsets.
    static constexpr std::uint64_t Alignment = 512;

    struct Allocation
    {
        ID3D12Resource* resource = nullptr;
        std::uint64_t offset = 0;
        unsigned char* cpu = nullptr;
    };

    bool Initialize(ID3D12Device* device, std::uint64_t capacityBytes);
    void Shutdown();
    bool IsInitialized() const noexcept
    {
        return m_resource != nullptr;
    }

    // nullopt: not enough contiguous free space until earlier copies complete (or `bytes` exceeds the capacity).
    std::optional<Allocation> Allocate(std::uint64_t bytes);
    void CommitPending(std::uint64_t copyFence);
    void DiscardPending();
    void Retire(std::uint64_t completedCopyFence);
    // After a GPU drain that covered the copy queue.
    void ReleaseAll();

    std::uint64_t GetCapacity() const noexcept
    {
        return m_capacity;
    }
    std::uint64_t GetUsedBytes() const noexcept
    {
        return m_used;
    }

private:
    static constexpr std::uint64_t Pending = 0;
    static constexpr std::uint64_t Uncertain = UINT64_MAX;

    struct Entry
    {
        std::uint64_t start = 0;
        std::uint64_t end = 0;
        std::uint64_t fence = Pending;
    };

    Microsoft::WRL::ComPtr<ID3D12Resource> m_resource;
    unsigned char* m_cpu = nullptr;
    std::uint64_t m_capacity = 0;
    std::uint64_t m_head = 0;
    std::uint64_t m_used = 0;
    std::deque<Entry> m_entries;
};
