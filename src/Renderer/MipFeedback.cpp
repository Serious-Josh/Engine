#include "Renderer/MipFeedback.h"

#include "Renderer/DescriptorHeap.h"
#include "Renderer/Shader/ShaderLibrary.h"
#include "Debug/MemoryRegistry.h"
#include "Core/Log.h"

#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>

namespace
{
    constexpr UINT64 FeedbackBytes = MipFeedback::Capacity * sizeof(std::uint32_t);

    ID3D12Resource* CreateBuffer(ID3D12Device* device, D3D12_HEAP_TYPE type, D3D12_RESOURCE_FLAGS flags,
        D3D12_RESOURCE_STATES state, const wchar_t* name)
    {
        D3D12_HEAP_PROPERTIES properties{};
        properties.Type = type;
        D3D12_RESOURCE_DESC description{};
        description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        description.Width = FeedbackBytes;
        description.Height = description.DepthOrArraySize = description.MipLevels = 1;
        description.SampleDesc.Count = 1;
        description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        description.Flags = flags;
        ID3D12Resource* resource = nullptr;

        if(FAILED(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &description, state, nullptr,
            IID_PPV_ARGS(&resource))))
        {
            return nullptr;
        }

        resource->SetName(name);
        MemoryRegistry::TrackResource(resource);
        return resource;
    }

    void TransitionBuffer(ID3D12GraphicsCommandList* commands, ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
        D3D12_RESOURCE_STATES after)
    {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = resource;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = before;
        barrier.Transition.StateAfter = after;
        commands->ResourceBarrier(1, &barrier);
    }
}

bool MipFeedback::Enabled()
{
    static const bool enabled = []
    {
        const char* value = std::getenv("ENGINE_MIP_STREAMING");
        return !(value && std::string(value) == "0");
    }();
    return enabled;
}

bool MipFeedback::InitializeRaster(ID3D12Device* device, ShaderLibrary& shaders)
{
    ComputePipelineDescription description{};
    description.computeShader = shaders.Load({"MipFeedbackReduce.hlsl", "CSMain", ShaderStage::Compute});
    // b0: surface SRV, footprint SRV, width, height.
    description.rootParameters.push_back({RootParameterType::Constants, 0, 4, D3D12_SHADER_VISIBILITY_ALL});
    description.persistentCache = true;

    if(!device || !description.computeShader || !m_rasterReduce.Initialize(device, description))
    {
        Log::Error("Mip feedback: the G-buffer reduction pipeline could not be created; mip streaming is off.");
        m_rasterReduce.Shutdown();
        m_ready = false;
        return false;
    }

    return true;
}

void MipFeedback::RecordRaster(ID3D12GraphicsCommandList* commands, unsigned int surfaceIndex, unsigned int footprintIndex,
    unsigned int width, unsigned int height)
{
    if(!m_ready || !commands || !m_rasterReduce.GetRootSignature() || width == 0 || height == 0)
    {
        return;
    }

    const std::uint32_t constants[4] = {surfaceIndex, footprintIndex, width, height};
    m_rasterReduce.Bind(commands);
    commands->SetComputeRoot32BitConstants(0, 4, constants, 0);
    commands->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
}

bool MipFeedback::Initialize(ID3D12Device* device, DescriptorHeap& heap, unsigned int descriptorIndex)
{
    Shutdown();

    if(!device || !heap.Reserve(descriptorIndex))
    {
        Log::Error("Mip feedback: the reserved descriptor is unavailable.");
        return false;
    }

    m_feedback = CreateBuffer(device, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"Mip Feedback");
    m_reset = CreateBuffer(device, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ,
        L"Mip Feedback Reset");
    bool created = m_feedback && m_reset;

    for(Slot& slot : m_slots)
    {
        slot.readback = created ? CreateBuffer(device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE,
            D3D12_RESOURCE_STATE_COPY_DEST, L"Mip Feedback Readback") : nullptr;
        created = created && slot.readback;
    }

    void* mapped = nullptr;
    D3D12_RANGE none{0, 0};

    if(!created || FAILED(m_reset->Map(0, &none, &mapped)))
    {
        Log::Error("Mip feedback: cannot create its buffers.");
        Shutdown();
        return false;
    }

    std::memset(mapped, 0xFF, FeedbackBytes);
    m_reset->Unmap(0, nullptr);

    D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
    view.Format = DXGI_FORMAT_UNKNOWN;
    view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    view.Buffer.NumElements = Capacity;
    view.Buffer.StructureByteStride = sizeof(std::uint32_t);
    device->CreateUnorderedAccessView(m_feedback, nullptr, &view, heap.GetCPUHandle(descriptorIndex));

    m_latest.assign(Capacity, Unseen);
    m_ready = true;
    return true;
}

void MipFeedback::Shutdown()
{
    for(Slot& slot : m_slots)
    {
        if(slot.readback)
        {
            slot.readback->Release();
        }

        slot = {};
    }

    if(m_feedback)
    {
        m_feedback->Release();
        m_feedback = nullptr;
    }

    if(m_reset)
    {
        m_reset->Release();
        m_reset = nullptr;
    }

    m_rasterReduce.Shutdown();
    m_ready = false;
    m_begun = false;
    m_latestFence = 0;
}

void MipFeedback::BeginFrame(ID3D12GraphicsCommandList* commands)
{
    if(!m_ready || !commands)
    {
        return;
    }


    TransitionBuffer(commands, m_feedback, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
    commands->CopyBufferRegion(m_feedback, 0, m_reset, 0, FeedbackBytes);
    TransitionBuffer(commands, m_feedback, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_begun = true;
}

void MipFeedback::EndFrame(ID3D12GraphicsCommandList* commands, unsigned int frameIndex)
{
    if(!m_ready || !commands || !m_begun)
    {
        return;
    }

    m_begun = false;
    Slot& slot = m_slots[frameIndex % m_slots.size()];

    if(slot.fence != 0)
    {
        return; // Still waiting to be read: this frame's feedback is skipped.
    }

    TransitionBuffer(commands, m_feedback, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    commands->CopyBufferRegion(slot.readback, 0, m_feedback, 0, FeedbackBytes);
    TransitionBuffer(commands, m_feedback, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    slot.recorded = true;
}

void MipFeedback::MarkSubmitted(unsigned int frameIndex, std::uint64_t fence)
{
    Slot& slot = m_slots[frameIndex % m_slots.size()];

    if(slot.recorded)
    {
        slot.fence = fence;
        slot.recorded = false;
    }
}

void MipFeedback::Poll(std::uint64_t completedFence)
{
    if(!m_ready || completedFence == (std::numeric_limits<std::uint64_t>::max)())
    {
        return;
    }

    for(Slot& slot : m_slots)
    {
        if(slot.fence == 0 || slot.fence > completedFence)
        {
            continue;
        }

        if(slot.fence > m_latestFence)
        {
            void* data = nullptr;
            D3D12_RANGE range{0, static_cast<SIZE_T>(FeedbackBytes)};

            if(SUCCEEDED(slot.readback->Map(0, &range, &data)))
            {
                std::memcpy(m_latest.data(), data, FeedbackBytes);
                D3D12_RANGE written{0, 0};
                slot.readback->Unmap(0, &written);
                m_latestFence = slot.fence;
                ++m_latestSerial;
            }
        }

        slot.fence = 0;
    }
}
