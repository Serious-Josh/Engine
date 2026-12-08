#pragma once

#include "Core/Log.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>

// What the GPU did in one pass (a D3D12 pipeline statistics query), read back when its frame slot comes round again. Created on
// the first use, for the Debug panel's "Triangle density" only.
template<unsigned int FrameSlots>
class GeometryPipelineCounters
{
public:
    // The slot's previous frame has finished on the GPU. Returns its counters: all zero when there are none.
    D3D12_QUERY_DATA_PIPELINE_STATISTICS Begin(ID3D12Device* device, ID3D12GraphicsCommandList* commandList, unsigned int slot)
    {
        D3D12_QUERY_DATA_PIPELINE_STATISTICS previous{};

        if(!EnsureCreated(device))
        {
            return previous;
        }

        if(m_written[slot])
        {
            const SIZE_T offset = slot * sizeof(previous);
            const D3D12_RANGE read{offset, offset + sizeof(previous)};
            void* mapped = nullptr;

            if(SUCCEEDED(m_readback->Map(0, &read, &mapped)))
            {
                previous = static_cast<const D3D12_QUERY_DATA_PIPELINE_STATISTICS*>(mapped)[slot];
                const D3D12_RANGE none{0, 0};
                m_readback->Unmap(0, &none);
            }
        }

        commandList->BeginQuery(m_queries.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, slot);
        return previous;
    }

    // Same command list as Begin.
    void End(ID3D12GraphicsCommandList* commandList, unsigned int slot)
    {
        if(!m_readback)
        {
            return;
        }

        commandList->EndQuery(m_queries.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, slot);
        commandList->ResolveQueryData(m_queries.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, slot, 1, m_readback.Get(),
            slot * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS));
        m_written[slot] = true;
    }

    // The frame in this slot did not count.
    void Skip(unsigned int slot) noexcept
    {
        m_written[slot] = false;
    }

    // Only while the GPU is idle.
    void Shutdown()
    {
        m_queries.Reset();
        m_readback.Reset();
        m_written = {};
        m_failed = false;
    }

private:
    bool EnsureCreated(ID3D12Device* device)
    {
        if(m_readback || m_failed)
        {
            return m_readback != nullptr;
        }

        D3D12_QUERY_HEAP_DESC queryDescription{};
        queryDescription.Type = D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS;
        queryDescription.Count = FrameSlots;

        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;

        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = FrameSlots * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
        buffer.Height = 1;
        buffer.DepthOrArraySize = 1;
        buffer.MipLevels = 1;
        buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        if(FAILED(device->CreateQueryHeap(&queryDescription, IID_PPV_ARGS(&m_queries))) ||
            FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            IID_PPV_ARGS(&m_readback))))
        {
            Log::Warning("The geometry counters could not be created.");
            Shutdown();
            m_failed = true;
            return false;
        }

        return true;
    }

    Microsoft::WRL::ComPtr<ID3D12QueryHeap> m_queries;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_readback;
    std::array<bool, FrameSlots> m_written{};
    bool m_failed = false;
};
