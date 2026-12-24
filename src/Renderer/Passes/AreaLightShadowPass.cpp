#include "AreaLightShadowPass.h"

#include "Core/Log.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/Shader/ShaderLibrary.h"
#include "Renderer/UploadBuffer.h"

namespace
{
    // Must match AreaLightShadow.hlsl AreaShadowConstants.
    struct AreaShadowConstants
    {
        Matrix4 inverseViewProjection;
        Matrix4 previousViewProjection;
        std::uint32_t depthIndex;
        std::uint32_t geometricNormalIndex;
        std::uint32_t lightBufferIndex;
        std::uint32_t frameIndex;
        std::uint32_t historyIndex;
        std::uint32_t outputIndex;
        std::uint32_t previousDepthIndex;
        std::uint32_t outputDepthIndex;
        std::uint32_t filterInputIndex;
        std::uint32_t filterOutputIndex;
        std::uint32_t instanceDataIndex;
        std::uint32_t materialBufferIndex;
        std::uint32_t width;
        std::uint32_t height;
        std::uint32_t areaCount;
        std::uint32_t historyValid;
        std::uint32_t tileListIndex;
        std::uint32_t tilesX;
        std::uint32_t lightCount;
        std::uint32_t padding;
    };

    static_assert(sizeof(AreaShadowConstants) == 2 * 64 + 20 * 4);
}

bool AreaLightShadowPass::Initialize(ID3D12Device* device, ShaderLibrary& shaderLibrary)
{
    Shutdown();
    Shader* trace = shaderLibrary.Load({"AreaLightShadow.hlsl", "CSAreaShadowTrace", ShaderStage::Compute});
    Shader* filter = shaderLibrary.Load({"AreaLightShadow.hlsl", "CSAreaShadowFilter", ShaderStage::Compute});

    if(!trace || !filter)
    {
        return false;
    }

    ComputePipelineDescription description{};
    description.computeShader = trace;
    description.rootParameters.push_back({RootParameterType::ConstantBuffer, 0, 0, D3D12_SHADER_VISIBILITY_ALL});
    description.rootParameters.push_back({RootParameterType::ShaderResource, 0, 0, D3D12_SHADER_VISIBILITY_ALL});

    if(!m_tracePipeline.Initialize(device, description))
    {
        return false;
    }

    description.computeShader = filter;

    if(!m_filterPipeline.Initialize(device, description))
    {
        m_tracePipeline.Shutdown();
        return false;
    }

    return true;
}

void AreaLightShadowPass::Shutdown()
{
    Release();
    m_tracePipeline.Shutdown();
    m_filterPipeline.Shutdown();
}

void AreaLightShadowPass::Release()
{
    for(Texture& texture : m_blend)
    {
        texture.Shutdown();
    }

    for(Texture& texture : m_depth)
    {
        texture.Shutdown();
    }

    m_filtered.Shutdown();
    m_width = 0;
    m_height = 0;
    m_historyValid = false;
}

bool AreaLightShadowPass::EnsureTextures(ID3D12Device* device, DescriptorHeap& descriptorHeap, unsigned int width,
    unsigned int height)
{
    if(m_width == width && m_height == height && m_filtered.GetResource() != nullptr)
    {
        return true;
    }

    Release();
    constexpr D3D12_RESOURCE_FLAGS uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    constexpr D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    bool created = m_filtered.Initialize(device, width, height, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, uav, state) &&
        m_filtered.CreateSRV(device, descriptorHeap) && m_filtered.CreateUAV(device, descriptorHeap);

    for(unsigned int index = 0; created && index < 2; ++index)
    {
        created = m_blend[index].Initialize(device, width, height, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, uav, state) &&
            m_blend[index].CreateSRV(device, descriptorHeap) && m_blend[index].CreateUAV(device, descriptorHeap) &&
            m_depth[index].Initialize(device, width, height, 1, 1, DXGI_FORMAT_R32_FLOAT, uav, state) &&
            m_depth[index].CreateSRV(device, descriptorHeap) && m_depth[index].CreateUAV(device, descriptorHeap);
    }

    if(!created)
    {
        Log::Error("Failed to create the Area Light shadow textures; Area Lights are unshadowed.");
        Release();
        return false;
    }

    m_width = width;
    m_height = height;
    m_current = 0;
    m_historyValid = false;
    return true;
}

std::uint32_t AreaLightShadowPass::Record(ID3D12GraphicsCommandList* commandList, ID3D12Device* device,
    DescriptorHeap& descriptorHeap, UploadBuffer& upload, const Inputs& inputs)
{
    if(!IsInitialized() || inputs.areaCount == 0 || inputs.topLevel == 0 || inputs.width == 0 || inputs.height == 0 ||
        inputs.lightBufferIndex == UINT32_MAX || !EnsureTextures(device, descriptorHeap, inputs.width, inputs.height))
    {
        return UINT32_MAX;
    }

    const unsigned int previous = m_current;
    const unsigned int current = 1u - m_current;
    AreaShadowConstants constants{};
    constants.inverseViewProjection = inputs.inverseViewProjection;
    constants.previousViewProjection = inputs.previousViewProjection;
    constants.depthIndex = inputs.depthIndex;
    constants.geometricNormalIndex = inputs.geometricNormalIndex;
    constants.lightBufferIndex = inputs.lightBufferIndex;
    constants.frameIndex = inputs.frameIndex;
    constants.historyIndex = m_blend[previous].GetDescriptorIndex();
    constants.outputIndex = m_blend[current].GetUAVIndex();
    constants.previousDepthIndex = m_depth[previous].GetDescriptorIndex();
    constants.outputDepthIndex = m_depth[current].GetUAVIndex();
    constants.filterInputIndex = m_blend[current].GetDescriptorIndex();
    constants.filterOutputIndex = m_filtered.GetUAVIndex();
    constants.instanceDataIndex = inputs.instanceDataIndex;
    constants.materialBufferIndex = inputs.materialBufferIndex;
    constants.width = inputs.width;
    constants.height = inputs.height;
    constants.areaCount = inputs.areaCount;
    constants.historyValid = m_historyValid ? 1u : 0u;
    constants.tileListIndex = inputs.tileListIndex;
    constants.tilesX = inputs.tileListIndex != UINT32_MAX ? inputs.tilesX : 0u;
    constants.lightCount = inputs.lightCount;
    constants.padding = 0u;
    const D3D12_GPU_VIRTUAL_ADDRESS address = upload.Allocate(&constants, sizeof(constants),
        D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    if(address == 0)
    {
        return UINT32_MAX;
    }

    constexpr D3D12_RESOURCE_STATES read =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    const UINT groupsX = (inputs.width + 7u) / 8u;
    const UINT groupsY = (inputs.height + 7u) / 8u;

    m_blend[previous].Transition(commandList, read);
    m_depth[previous].Transition(commandList, read);
    m_blend[current].Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_depth[current].Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_tracePipeline.Bind(commandList);
    commandList->SetComputeRootConstantBufferView(0, address);
    commandList->SetComputeRootShaderResourceView(1, inputs.topLevel);
    commandList->Dispatch(groupsX, groupsY, 1);

    m_blend[current].Transition(commandList, read);
    m_filtered.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_filterPipeline.Bind(commandList);
    commandList->SetComputeRootConstantBufferView(0, address);
    commandList->SetComputeRootShaderResourceView(1, inputs.topLevel);
    commandList->Dispatch(groupsX, groupsY, 1);
    m_filtered.Transition(commandList, read);

    m_current = current;
    m_historyValid = true;
    return m_filtered.GetDescriptorIndex();
}
