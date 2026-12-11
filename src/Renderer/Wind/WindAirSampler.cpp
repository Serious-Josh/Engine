#include "Renderer/Wind/WindAirSampler.h"

#include "Core/Log.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/Shader/ShaderLibrary.h"
#include "Renderer/UploadBuffer.h"

#include <algorithm>
#include <cstring>

namespace
{
    // Must match WindAirSample.hlsl's WindAirSampleConstants.
    struct WindAirSampleConstants
    {
        AirFieldBinding field;
        std::uint32_t pointCount = 0;
        std::uint32_t resultIndex = UINT32_MAX;
        std::uint32_t padding[2] = {0, 0};
    };

    static_assert(sizeof(WindAirSampleConstants) == 80);

    constexpr std::uint64_t ResultBytes = WindAirSampler::MaximumPoints * 16ull;
}

bool WindAirSampler::Initialize(ID3D12Device* device, DescriptorHeap& descriptorHeap, ShaderLibrary& shaderLibrary)
{
    if(m_initialized || m_failed)
    {
        return m_initialized;
    }

    m_failed = true;
    const Shader* shader = shaderLibrary.Load({"WindAirSample.hlsl", "CSMain", ShaderStage::Compute});

    if(!shader)
    {
        Log::Warning("Foliage wind: WindAirSample.hlsl did not compile; plants read the ambient wind only.");
        return false;
    }

    ComputePipelineDescription description;
    description.computeShader = shader;
    description.rootParameters.push_back({RootParameterType::ConstantBuffer, 0, 0, D3D12_SHADER_VISIBILITY_ALL});
    description.rootParameters.push_back({RootParameterType::ShaderResource, 0, 0, D3D12_SHADER_VISIBILITY_ALL});
    description.persistentCache = true;

    if(!m_pipeline.Initialize(device, description))
    {
        return false;
    }

    D3D12_HEAP_PROPERTIES readbackHeap{};
    readbackHeap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC resource{};
    resource.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    resource.Width = ResultBytes;
    resource.Height = 1;
    resource.DepthOrArraySize = 1;
    resource.MipLevels = 1;
    resource.SampleDesc.Count = 1;
    resource.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    for(Slot& slot : m_slots)
    {
        if(!slot.results.InitializeGPUWritable(device, ResultBytes) || !slot.results.CreateRawUAV(device, descriptorHeap) ||
            FAILED(device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &resource,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&slot.readback))))
        {
            Shutdown();
            m_failed = true;
            return false;
        }
    }

    m_failed = false;
    m_initialized = true;
    return true;
}

void WindAirSampler::Shutdown()
{
    for(Slot& slot : m_slots)
    {
        slot.results.Shutdown();
        slot.readback.Reset();
        slot.pending = false;
        slot.count = 0;
    }

    m_pipeline.Shutdown();
    m_initialized = false;
    m_failed = false;
}

void WindAirSampler::Collect(std::uint32_t frameIndex, std::uint64_t& groupRevision, std::vector<WindSway::AirSample>& samples)
{
    samples.clear();
    groupRevision = 0;

    if(!m_initialized || frameIndex >= m_slots.size() || !m_slots[frameIndex].pending)
    {
        return;
    }

    Slot& slot = m_slots[frameIndex];
    slot.pending = false;
    const D3D12_RANGE range{0, static_cast<SIZE_T>(slot.count) * 16};
    void* mapped = nullptr;

    if(slot.count == 0 || FAILED(slot.readback->Map(0, &range, &mapped)))
    {
        return;
    }

    samples.resize(slot.count);
    const auto* values = static_cast<const float*>(mapped);

    for(std::uint32_t index = 0; index < slot.count; ++index)
    {
        samples[index].velocity = {values[index * 4], values[index * 4 + 1], values[index * 4 + 2]};
        samples[index].weight = values[index * 4 + 3];
    }

    const D3D12_RANGE written{0, 0};
    slot.readback->Unmap(0, &written);
    groupRevision = slot.groupRevision;
}

void WindAirSampler::Record(ID3D12GraphicsCommandList* list, DescriptorHeap& descriptorHeap, UploadBuffer& uploadBuffer,
    std::uint32_t frameIndex, const AirFieldBinding& field, const std::vector<Vector3>& crowns, std::uint64_t groupRevision)
{
    if(!m_initialized || !list || frameIndex >= m_slots.size() || crowns.empty() || field.valid == 0)
    {
        return;
    }

    Slot& slot = m_slots[frameIndex];
    const std::uint32_t count = static_cast<std::uint32_t>((std::min)(crowns.size(), std::size_t(MaximumPoints)));
    std::vector<float> points(std::size_t(count) * 3);

    for(std::uint32_t index = 0; index < count; ++index)
    {
        points[index * 3] = crowns[index].x;
        points[index * 3 + 1] = crowns[index].y;
        points[index * 3 + 2] = crowns[index].z;
    }

    WindAirSampleConstants constants;
    constants.field = field;
    constants.pointCount = count;
    constants.resultIndex = slot.results.GetUAVDescriptorIndex();
    const D3D12_GPU_VIRTUAL_ADDRESS constantAddress = uploadBuffer.Allocate(&constants, sizeof(constants),
        D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
    const D3D12_GPU_VIRTUAL_ADDRESS pointAddress = uploadBuffer.Allocate(points.data(), points.size() * sizeof(float), 16);

    if(constantAddress == 0 || pointAddress == 0)
    {
        return;
    }

    // Outside an open recording a buffer is in COMMON (decayed at the end of the last submission), on either queue.
    slot.results.AssumeDecayedToCommon();
    slot.results.Transition(list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* heaps[] = {descriptorHeap.GetHeap()};
    list->SetDescriptorHeaps(1, heaps);
    m_pipeline.Bind(list);
    list->SetComputeRootConstantBufferView(0, constantAddress);
    list->SetComputeRootShaderResourceView(1, pointAddress);
    list->Dispatch((count + 63) / 64, 1, 1);
    slot.results.Transition(list, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(slot.readback.Get(), 0, slot.results.GetResource(), 0, std::uint64_t(count) * 16);
    slot.count = count;
    slot.groupRevision = groupRevision;
    slot.pending = true;
}
