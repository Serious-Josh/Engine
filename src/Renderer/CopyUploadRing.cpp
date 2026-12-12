#include "CopyUploadRing.h"
#include "Debug/MemoryRegistry.h"

bool CopyUploadRing::Initialize(ID3D12Device* device, std::uint64_t capacityBytes)
{
    Shutdown();

    if(!device || capacityBytes == 0)
    {
        return false;
    }

    D3D12_HEAP_PROPERTIES properties{};
    properties.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    description.Width = capacityBytes;
    description.Height = 1;
    description.DepthOrArraySize = 1;
    description.MipLevels = 1;
    description.SampleDesc.Count = 1;
    description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    if(FAILED(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &description,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(m_resource.ReleaseAndGetAddressOf()))))
    {
        m_resource.Reset();
        return false;
    }

    void* mapped = nullptr;
    const D3D12_RANGE none{0, 0};

    if(FAILED(m_resource->Map(0, &none, &mapped)))
    {
        m_resource.Reset();
        return false;
    }

    m_resource->SetName(L"Copy upload ring");
    MemoryRegistry::TrackResource(m_resource);
    m_cpu = static_cast<unsigned char*>(mapped);
    m_capacity = capacityBytes;
    return true;
}

void CopyUploadRing::Shutdown()
{
    m_resource.Reset();
    m_cpu = nullptr;
    m_capacity = 0;
    ReleaseAll();
}

std::optional<CopyUploadRing::Allocation> CopyUploadRing::Allocate(std::uint64_t bytes)
{
    if(!m_resource || bytes == 0 || bytes > m_capacity)
    {
        return std::nullopt;
    }

    const auto align = [](std::uint64_t value) { return (value + Alignment - 1) & ~(Alignment - 1); };
    std::uint64_t start = 0;

    if(!m_entries.empty())
    {
        const std::uint64_t tail = m_entries.front().start;
        start = align(m_head);

        if(m_head > tail)
        {
            // Free: [head, capacity) and [0, tail).
            if(start + bytes > m_capacity)
            {
                if(bytes > tail)
                {
                    return std::nullopt;
                }

                start = 0;
            }
        }
        else if(start + bytes > tail)
        {
            // Wrapped: free only [head, tail) (head == tail: full).
            return std::nullopt;
        }
    }

    m_entries.push_back({start, start + bytes, Pending});
    m_head = start + bytes;
    m_used += bytes;
    return Allocation{m_resource.Get(), start, m_cpu + start};
}

void CopyUploadRing::CommitPending(std::uint64_t copyFence)
{
    for(auto entry = m_entries.rbegin(); entry != m_entries.rend() && entry->fence == Pending; ++entry)
    {
        entry->fence = copyFence != 0 ? copyFence : Uncertain;
    }
}

void CopyUploadRing::DiscardPending()
{
    while(!m_entries.empty() && m_entries.back().fence == Pending)
    {
        m_used -= m_entries.back().end - m_entries.back().start;
        m_entries.pop_back();
    }

    m_head = m_entries.empty() ? 0 : m_entries.back().end;
}

void CopyUploadRing::Retire(std::uint64_t completedCopyFence)
{
    while(!m_entries.empty() && m_entries.front().fence != Pending && m_entries.front().fence != Uncertain &&
        m_entries.front().fence <= completedCopyFence)
    {
        m_used -= m_entries.front().end - m_entries.front().start;
        m_entries.pop_front();
    }

    if(m_entries.empty())
    {
        m_head = 0;
    }
}

void CopyUploadRing::ReleaseAll()
{
    m_entries.clear();
    m_head = 0;
    m_used = 0;
}
