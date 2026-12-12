#include "GIProbeVolume.h"

#include "Core/Log.h"
#include "Debug/MemoryRegistry.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/Shader/ShaderLibrary.h"
#include "Renderer/UploadBuffer.h"

#include <cmath>
#include <cstring>

namespace
{
    // Must match ProbeVolume.hlsl ProbeUpdateConstants.
    struct ProbeUpdateConstants
    {
        std::int32_t gridMin[3];
        float spacing;
        std::uint32_t counts[3];
        std::uint32_t frame;
        float rotation[3][4];
        float sunDirectionToLight[3];
        std::uint32_t shadowDataIndex;
        float sunRadiance[3];
        std::uint32_t lightBufferIndex;
        std::uint32_t lightCount;
        std::uint32_t instanceDataIndex;
        std::uint32_t materialBufferIndex;
        std::uint32_t environmentIndex;
        std::uint32_t probeDataIndex;
        std::uint32_t rayBufferIndex;
        std::uint32_t irradianceUavIndex;
        std::uint32_t depthUavIndex;
        std::uint32_t coordUavIndex;
        std::uint32_t updateStride;
        std::uint32_t updateOffset;
        float emissionScale;
        float hysteresis;
        float maxDistance;
        float environmentMip;
        std::uint32_t generation;
    };

    static_assert(sizeof(ProbeUpdateConstants) == 176);

    constexpr std::uint32_t IrradianceTexels = 8;
    constexpr std::uint32_t DepthTexels = 16;
    constexpr std::uint32_t DataBytes = 64;
    constexpr std::uint32_t SlotRecordBytes = 32;
    std::uint32_t g_generation = 0x9E3779B9u;

    std::uint32_t Hash(std::uint32_t value)
    {
        value ^= value >> 16u;
        value *= 0x7FEB352Du;
        value ^= value >> 15u;
        value *= 0x846CA68Bu;
        value ^= value >> 16u;
        return value;
    }

    float Uniform(std::uint32_t value)
    {
        return float(Hash(value) & 0xFFFFFFu) / float(0x1000000u);
    }

    // A random rotation for the frame's ray set (a uniformly random unit quaternion, Shoemake).
    void RandomRotation(std::uint32_t frame, float (&rows)[3][4])
    {
        const float u1 = Uniform(frame * 3u + 1u);
        const float u2 = Uniform(frame * 3u + 2u) * 6.28318530718f;
        const float u3 = Uniform(frame * 3u + 3u) * 6.28318530718f;
        const float a = std::sqrt(1.0f - u1);
        const float b = std::sqrt(u1);
        const float x = a * std::sin(u2);
        const float y = a * std::cos(u2);
        const float z = b * std::sin(u3);
        const float w = b * std::cos(u3);
        const float m[3][3] = {{1.0f - 2.0f * (y * y + z * z), 2.0f * (x * y - z * w), 2.0f * (x * z + y * w)},
            {2.0f * (x * y + z * w), 1.0f - 2.0f * (x * x + z * z), 2.0f * (y * z - x * w)},
            {2.0f * (x * z - y * w), 2.0f * (y * z + x * w), 1.0f - 2.0f * (x * x + y * y)}};

        for(int row = 0; row < 3; ++row)
        {
            for(int column = 0; column < 3; ++column)
            {
                rows[row][column] = m[row][column];
            }

            rows[row][3] = 0.0f;
        }
    }
}

bool GIProbeVolume::Initialize(ID3D12Device* device, ShaderLibrary& shaderLibrary)
{
    Shutdown();
    Shader* trace = shaderLibrary.Load({"ProbeVolume.hlsl", "CSProbeTrace", ShaderStage::Compute});
    Shader* blend = shaderLibrary.Load({"ProbeVolume.hlsl", "CSProbeBlend", ShaderStage::Compute});

    if(!trace || !blend)
    {
        return false;
    }

    ComputePipelineDescription description{};
    description.computeShader = trace;
    description.rootParameters.push_back({RootParameterType::ConstantBuffer, 0, 0, D3D12_SHADER_VISIBILITY_ALL});
    description.rootParameters.push_back({RootParameterType::ShaderResource, 0, 0, D3D12_SHADER_VISIBILITY_ALL});
    D3D12_STATIC_SAMPLER_DESC linearClamp{};
    linearClamp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    linearClamp.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    linearClamp.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    linearClamp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    linearClamp.MaxLOD = D3D12_FLOAT32_MAX;
    linearClamp.ShaderRegister = 0;
    linearClamp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    description.staticSamplers.push_back(linearClamp);
    description.staticSamplers.push_back(PathTraceMaterialSampler(1));

    if(!m_tracePipeline.Initialize(device, description))
    {
        return false;
    }

    description.computeShader = blend;

    if(!m_blendPipeline.Initialize(device, description))
    {
        m_tracePipeline.Shutdown();
        return false;
    }

    return true;
}

void GIProbeVolume::Shutdown()
{
    ReleaseResources();
    m_tracePipeline.Shutdown();
    m_blendPipeline.Shutdown();
}

void GIProbeVolume::ReleaseResources()
{
    m_irradiance.Shutdown();
    m_depth.Shutdown();
    m_rays.Shutdown();
    m_coords.Shutdown();
    m_data.Shutdown();
    m_resources = false;
    m_resourcesFailed = false;
}

std::uint64_t GIProbeVolume::GetBytes() const noexcept
{
    if(!m_resources)
    {
        return 0;
    }

    const std::uint64_t irradiance = std::uint64_t{CountX * CountY * IrradianceTexels} * CountZ * IrradianceTexels * 8u;
    const std::uint64_t depth = std::uint64_t{CountX * CountY * DepthTexels} * CountZ * DepthTexels * 4u;
    return irradiance + depth + std::uint64_t{ProbeCount / UpdateStride} * RaysPerProbe * 16u + ProbeCount * SlotRecordBytes + DataBytes;
}

bool GIProbeVolume::EnsureResources(ID3D12Device* device, DescriptorHeap& descriptorHeap)
{
    if(m_resources)
    {
        return true;
    }

    if(m_resourcesFailed)
    {
        return false;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::LegacyRayTracing);
    const bool created =
        m_irradiance.Initialize(device, CountX * CountY * IrradianceTexels, CountZ * IrradianceTexels, 1, 1,
            DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) &&
        m_irradiance.CreateSRV(device, descriptorHeap) && m_irradiance.CreateUAV(device, descriptorHeap) &&
        m_depth.Initialize(device, CountX * CountY * DepthTexels, CountZ * DepthTexels, 1, 1, DXGI_FORMAT_R16G16_FLOAT,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) &&
        m_depth.CreateSRV(device, descriptorHeap) && m_depth.CreateUAV(device, descriptorHeap) &&
        m_rays.InitializeGPUWritable(device, std::size_t{ProbeCount / UpdateStride} * RaysPerProbe * 16u) &&
        m_rays.CreateRawUAV(device, descriptorHeap) &&
        m_coords.InitializeGPUWritable(device, std::size_t{ProbeCount} * SlotRecordBytes) &&
        m_coords.CreateRawUAV(device, descriptorHeap) && m_coords.CreateRawSRV(device, descriptorHeap) &&
        m_data.InitializeGPUWritable(device, DataBytes) && m_data.CreateRawSRV(device, descriptorHeap);

    if(!created)
    {
        Log::Error("Failed to create the Ray Tracing probe volume; GI hits keep their environment rays.");
        ReleaseResources();
        m_resourcesFailed = true;
        return false;
    }

    // A new generation: the new buffer's records (whatever they hold) read as empty until written.
    g_generation = g_generation * 1664525u + 1013904223u;
    m_generation = g_generation == 0u ? 1u : g_generation;
    m_resources = true;
    return true;
}

std::uint32_t GIProbeVolume::Record(ID3D12GraphicsCommandList* commandList, ID3D12Device* device,
    DescriptorHeap& descriptorHeap, UploadBuffer& upload, const FrameInputs& inputs)
{
    if(!IsInitialized() || inputs.topLevel == 0 || !EnsureResources(device, descriptorHeap))
    {
        return UINT32_MAX;
    }

    const std::int32_t counts[3] = {std::int32_t(CountX), std::int32_t(CountY), std::int32_t(CountZ)};
    const float camera[3] = {inputs.cameraPosition.x, inputs.cameraPosition.y, inputs.cameraPosition.z};
    std::int32_t gridMin[3];

    for(int axis = 0; axis < 3; ++axis)
    {
        gridMin[axis] = std::int32_t(std::floor(camera[axis] / Spacing)) - counts[axis] / 2;
    }

    // The readers' header.
    std::uint32_t header[16] = {};
    header[0] = std::uint32_t(gridMin[0]);
    header[1] = std::uint32_t(gridMin[1]);
    header[2] = std::uint32_t(gridMin[2]);
    std::memcpy(&header[3], &Spacing, sizeof(float));
    header[4] = CountX;
    header[5] = CountY;
    header[6] = CountZ;
    header[7] = m_irradiance.GetDescriptorIndex();
    header[8] = m_depth.GetDescriptorIndex();
    header[9] = m_coords.GetDescriptorIndex();
    header[10] = 1u;
    header[11] = m_generation;
    UploadLocation headerSource;

    if(upload.Allocate(header, sizeof(header), 16, headerSource) == 0)
    {
        return UINT32_MAX;
    }

    m_data.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
    commandList->CopyBufferRegion(m_data.GetResource(), 0, headerSource.resource, headerSource.offset, sizeof(header));
    m_data.Transition(commandList, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);

    ProbeUpdateConstants constants{};
    constants.gridMin[0] = gridMin[0];
    constants.gridMin[1] = gridMin[1];
    constants.gridMin[2] = gridMin[2];
    constants.spacing = Spacing;
    constants.counts[0] = CountX;
    constants.counts[1] = CountY;
    constants.counts[2] = CountZ;
    constants.frame = inputs.frameIndex;
    RandomRotation(inputs.frameIndex, constants.rotation);
    constants.sunDirectionToLight[0] = inputs.sunDirectionToLight.x;
    constants.sunDirectionToLight[1] = inputs.sunDirectionToLight.y;
    constants.sunDirectionToLight[2] = inputs.sunDirectionToLight.z;
    constants.shadowDataIndex = inputs.shadowDataIndex;
    constants.sunRadiance[0] = inputs.sunRadiance.x;
    constants.sunRadiance[1] = inputs.sunRadiance.y;
    constants.sunRadiance[2] = inputs.sunRadiance.z;
    constants.lightBufferIndex = inputs.lightBufferIndex;
    constants.lightCount = inputs.lightCount;
    constants.instanceDataIndex = inputs.instanceDataIndex;
    constants.materialBufferIndex = inputs.materialBufferIndex;
    constants.environmentIndex = inputs.environmentIndex;
    constants.probeDataIndex = m_data.GetDescriptorIndex();
    constants.rayBufferIndex = m_rays.GetUAVDescriptorIndex();
    constants.irradianceUavIndex = m_irradiance.GetUAVIndex();
    constants.depthUavIndex = m_depth.GetUAVIndex();
    constants.coordUavIndex = m_coords.GetUAVDescriptorIndex();
    constants.updateStride = UpdateStride;
    constants.updateOffset = m_updateOffset;
    constants.emissionScale = inputs.emissionScale;
    constants.hysteresis = Hysteresis;
    constants.maxDistance = 1.5f * Spacing * 1.7320508f;
    constants.environmentMip = 2.0f;
    constants.generation = m_generation;
    m_updateOffset = (m_updateOffset + 1u) % UpdateStride;

    const D3D12_GPU_VIRTUAL_ADDRESS constantsAddress = upload.Allocate(&constants, sizeof(constants),
        D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    if(constantsAddress == 0)
    {
        return UINT32_MAX;
    }

    constexpr D3D12_RESOURCE_STATES read =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    const UINT groups = ProbeCount / UpdateStride;

    // Trace: the previous probes are read, the rays written.
    m_irradiance.Transition(commandList, read);
    m_depth.Transition(commandList, read);
    m_coords.Transition(commandList, read);
    m_rays.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_tracePipeline.Bind(commandList);
    commandList->SetComputeRootConstantBufferView(0, constantsAddress);
    commandList->SetComputeRootShaderResourceView(1, inputs.topLevel);
    commandList->Dispatch(groups, 1, 1);

    // Blend: the rays read, the probes written.
    D3D12_RESOURCE_BARRIER rayBarrier{};
    rayBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    rayBarrier.UAV.pResource = m_rays.GetResource();
    commandList->ResourceBarrier(1, &rayBarrier);
    m_irradiance.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_depth.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_coords.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_blendPipeline.Bind(commandList);
    commandList->SetComputeRootConstantBufferView(0, constantsAddress);
    commandList->SetComputeRootShaderResourceView(1, inputs.topLevel);
    commandList->Dispatch(groups, 1, 1);

    // For this frame's readers.
    m_irradiance.Transition(commandList, read);
    m_depth.Transition(commandList, read);
    m_coords.Transition(commandList, read);
    return m_data.GetDescriptorIndex();
}
