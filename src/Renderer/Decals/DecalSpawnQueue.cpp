#include "Renderer/Decals/DecalSpawnQueue.h"

#include "Core/Log.h"
#include "Debug/MemoryRegistry.h"
#include "Renderer/DescriptorHeap.h"

#include <algorithm>
#include <cstring>

namespace
{
    Microsoft::WRL::ComPtr<ID3D12Resource> CreatePlainBuffer(ID3D12Device* device, D3D12_HEAP_TYPE type, UINT64 bytes,
        D3D12_RESOURCE_STATES state, const wchar_t* name)
    {
        D3D12_HEAP_PROPERTIES properties{};
        properties.Type = type;
        D3D12_RESOURCE_DESC description{};
        description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        description.Width = bytes;
        description.Height = description.DepthOrArraySize = description.MipLevels = 1;
        description.SampleDesc.Count = 1;
        description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;

        if(FAILED(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &description, state, nullptr,
            IID_PPV_ARGS(&resource))))
        {
            return nullptr;
        }

        resource->SetName(name);
        MemoryRegistry::TrackResource(resource.Get());
        return resource;
    }
}

bool DecalSpawnQueue::Activate(ID3D12Device* device, DescriptorHeap& resourceHeap)
{
    if(m_ready)
    {
        return true;
    }

    // Stage 1: the queue, a zeroed header to reset it from, and the readback slots.
    bool created = device && m_queue.InitializeGPUWritable(device, QueueBytes) && m_queue.CreateRawUAV(device, resourceHeap);
    m_zero = created ? CreatePlainBuffer(device, D3D12_HEAP_TYPE_UPLOAD, HeaderBytes, D3D12_RESOURCE_STATE_GENERIC_READ,
        L"Decal spawn queue reset") : nullptr;
    created = created && m_zero;

    for(Slot& slot : m_slots)
    {
        slot = {};
        slot.readback = created ? CreatePlainBuffer(device, D3D12_HEAP_TYPE_READBACK, QueueBytes, D3D12_RESOURCE_STATE_COPY_DEST,
            L"Decal spawn queue readback") : nullptr;
        created = created && slot.readback;
    }

    void* mapped = nullptr;
    const D3D12_RANGE none{0, 0};

    if(!created || FAILED(m_zero->Map(0, &none, &mapped)))
    {
        Log::Error("Decal spawn queue: cannot create its buffers; GPU decal spawns are off.");
        Shutdown();
        return false;
    }

    std::memset(mapped, 0, HeaderBytes);
    m_zero->Unmap(0, nullptr);
    m_queue.GetResource()->SetName(L"Decal spawn queue");
    m_ready = true;
    return true;
}

void DecalSpawnQueue::Shutdown()
{
    m_queue.Shutdown();
    m_zero.Reset();

    for(Slot& slot : m_slots)
    {
        slot = {};
    }

    m_ready = false;
    m_begun = false;
    m_needsReset = true;
    m_requests.clear();
    m_overflowed = 0;
}

void DecalSpawnQueue::Reset(ID3D12GraphicsCommandList* commandList)
{
    m_queue.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
    commandList->CopyBufferRegion(m_queue.GetResource(), 0, m_zero.Get(), 0, HeaderBytes);
    m_queue.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
}

void DecalSpawnQueue::BeginFrame(ID3D12GraphicsCommandList* commandList)
{
    if(!m_ready || !commandList)
    {
        return;
    }

    // Only the first frame empties it: after that each EndFrame does, so appends recorded between frames (another queue's
    // work, a pass outside the frame) count towards the next frame.
    if(m_needsReset)
    {
        Reset(commandList);
        m_needsReset = false;
    }

    m_begun = true;
}

void DecalSpawnQueue::EndFrame(ID3D12GraphicsCommandList* commandList, unsigned int frameIndex)
{
    if(!m_ready || !commandList || !m_begun)
    {
        return;
    }

    m_begun = false;
    Slot& slot = m_slots[frameIndex % m_slots.size()];

    // A slot still waiting to be read keeps its requests; this frame's are dropped (counted as one).
    if(slot.fence != 0 || slot.recorded)
    {
        ++m_overflowed;
        Reset(commandList);
        return;
    }

    m_queue.Transition(commandList, D3D12_RESOURCE_STATE_COPY_SOURCE);
    commandList->CopyBufferRegion(slot.readback.Get(), 0, m_queue.GetResource(), 0, QueueBytes);
    Reset(commandList);
    slot.recorded = true;
}

void DecalSpawnQueue::MarkSubmitted(unsigned int frameIndex, std::uint64_t fence)
{
    Slot& slot = m_slots[frameIndex % m_slots.size()];

    if(slot.recorded)
    {
        slot.fence = fence;
        slot.recorded = false;
    }
}

void DecalSpawnQueue::Poll(std::uint64_t completedFence)
{
    if(!m_ready)
    {
        return;
    }

    // Oldest finished frame first, so spawns keep their order.
    std::array<Slot*, 3> finished{};
    std::size_t count = 0;

    for(Slot& slot : m_slots)
    {
        if(slot.fence != 0 && slot.fence <= completedFence)
        {
            finished[count++] = &slot;
        }
    }

    std::sort(finished.begin(), finished.begin() + count, [](const Slot* a, const Slot* b) { return a->fence < b->fence; });

    for(std::size_t index = 0; index < count; ++index)
    {
        Slot& slot = *finished[index];
        void* data = nullptr;
        const D3D12_RANGE range{0, QueueBytes};

        if(SUCCEEDED(slot.readback->Map(0, &range, &data)))
        {
            std::uint32_t appended = 0;
            std::memcpy(&appended, data, sizeof(appended));
            const std::uint32_t kept = (std::min)(appended, Capacity);
            m_overflowed += appended - kept;
            const auto* requests = reinterpret_cast<const GPUDecalSpawnRequest*>(static_cast<const std::byte*>(data) + HeaderBytes);
            m_requests.insert(m_requests.end(), requests, requests + kept);
            const D3D12_RANGE written{0, 0};
            slot.readback->Unmap(0, &written);
        }

        slot.fence = 0;
    }
}

void DecalSpawnQueue::Take(std::vector<GPUDecalSpawnRequest>& requests, std::uint32_t& overflowed)
{
    requests.clear();
    requests.swap(m_requests);
    overflowed = m_overflowed;
    m_overflowed = 0;
}
