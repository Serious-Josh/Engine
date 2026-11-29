#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <new>
#include <thread>

// ECS phase 9 (9e-0): staging for the membership tables' uploads. A span names the upload buffer, the offset its bytes start
// at, and (from the ring) the lease that keeps the range: the range returns to the ring when the last copy of the lease goes,
// so a span is kept exactly as long as the upload buffer it replaces was (until the GPU work that reads it completed).
struct StagingSpan
{
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    std::uint64_t offset = 0;
    std::shared_ptr<void> lease;

    ID3D12Resource* Get() const noexcept
    {
        return resource.Get();
    }

    D3D12_GPU_VIRTUAL_ADDRESS GetGPUAddress() const noexcept
    {
        return resource ? resource->GetGPUVirtualAddress() + offset : 0;
    }

    explicit operator bool() const noexcept
    {
        return resource != nullptr;
    }

    void Reset() noexcept
    {
        lease.reset();
        resource.Reset();
        offset = 0;
    }
};

// One persistently mapped upload buffer handed out in FIFO ranges (256-byte aligned, so a range may hold constants). Ranges
// are released in any order; the ring reuses space from its oldest range once that and every earlier one were released.
// Owner (main) thread only. An allocation it cannot hold now (too large, or the ring full of live ranges) fails: the caller
// creates its own buffer instead.
class StagingRing
{
public:
    static constexpr std::uint64_t Alignment = 256;

    bool Initialize(ID3D12Device* device, std::uint64_t capacity)
    {
        if(m_state)
        {
            return true;
        }

        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC description{};
        description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        description.Width = capacity;
        description.Height = 1;
        description.DepthOrArraySize = 1;
        description.MipLevels = 1;
        description.SampleDesc.Count = 1;
        description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        void* mapped = nullptr;
        const D3D12_RANGE none{0, 0};

        if(!device || FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &description,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&resource))) || FAILED(resource->Map(0, &none, &mapped)))
        {
            return false;
        }

        try
        {
            auto state = std::make_shared<State>();
            state->resource = std::move(resource);
            state->mapped = static_cast<std::uint8_t*>(mapped);
            state->capacity = capacity;
            state->owner = std::this_thread::get_id();
            m_state = std::move(state);
        }
        catch(const std::bad_alloc&)
        {
            return false;
        }

        return true;
    }

    bool IsInitialized() const noexcept
    {
        return m_state != nullptr;
    }

    // A range of `bytes`: the span and its mapped bytes, or false (nothing changed).
    bool Allocate(std::uint64_t bytes, StagingSpan& span, void** mapped)
    {
        if(!m_state || bytes == 0 || bytes > m_state->capacity || std::this_thread::get_id() != m_state->owner)
        {
            return false;
        }

        State& state = *m_state;
        const auto align = [](std::uint64_t value) { return (value + Alignment - 1) / Alignment * Alignment; };
        std::uint64_t begin = 0;

        if(!state.blocks.empty())
        {
            const Block& front = state.blocks.front();
            const Block& back = state.blocks.back();
            const std::uint64_t next = align(back.end);

            if(back.begin >= front.begin)
            {
                // Live from the front's start to the back's end: free space after it, then before the front.
                if(next + bytes <= state.capacity)
                {
                    begin = next;
                }
                else if(bytes <= front.begin)
                {
                    begin = 0;
                }
                else
                {
                    return false;
                }
            }
            else if(next + bytes <= front.begin)
            {
                // Wrapped: the free space lies between the back's end and the front's start.
                begin = next;
            }
            else
            {
                return false;
            }
        }

        try
        {
            const std::uint64_t id = state.nextBlock++;
            state.blocks.push_back({id, begin, begin + bytes, false});
            const std::shared_ptr<State> owner = m_state;
            // (Should the lease's own allocation fail, its deleter runs and releases the range.)
            span.lease = std::shared_ptr<void>(nullptr, [owner, id](void*) noexcept { Release(*owner, id); });
        }
        catch(const std::bad_alloc&)
        {
            return false;
        }

        span.resource = state.resource;
        span.offset = begin;
        *mapped = state.mapped + begin;
        return true;
    }

    ID3D12Resource* GetResource() const noexcept
    {
        return m_state ? m_state->resource.Get() : nullptr;
    }

    // Live ranges (harnesses).
    std::size_t GetLiveRanges() const noexcept
    {
        return m_state ? m_state->blocks.size() : 0;
    }

private:
    struct Block
    {
        std::uint64_t id = 0;
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
        bool released = false;
    };

    struct State
    {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        std::uint8_t* mapped = nullptr;
        std::uint64_t capacity = 0;
        std::uint64_t nextBlock = 0;
        std::deque<Block> blocks;
        std::thread::id owner;
    };

    static void Release(State& state, std::uint64_t id) noexcept
    {
        for(Block& block : state.blocks)
        {
            if(block.id == id)
            {
                block.released = true;
                break;
            }
        }

        while(!state.blocks.empty() && state.blocks.front().released)
        {
            state.blocks.pop_front();
        }
    }

    std::shared_ptr<State> m_state;
};
