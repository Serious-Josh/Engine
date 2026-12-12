#include "LightTilesPass.h"

#include "Core/Log.h"
#include "Debug/MemoryRegistry.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/Shader/ShaderLibrary.h"
#include "Renderer/UploadBuffer.h"

#include <climits>

namespace
{
    // Must match LightTiles.hlsl LightTileConstants.
    struct LightTileConstants
    {
        Matrix4 inverseViewProjection;
        float cameraPosition[3];
        std::uint32_t depthIndex;
        std::uint32_t listIndex;
        std::uint32_t lightBufferIndex;
        std::uint32_t lightCount;
        std::uint32_t tilesX;
        std::uint32_t renderSize[2];
        std::uint32_t padding[2];
    };

    static_assert(sizeof(LightTileConstants) == 112);
}

bool LightTilesPass::Initialize(ID3D12Device* device, ShaderLibrary& shaderLibrary)
{
    Shutdown();
    Shader* shader = shaderLibrary.Load({"LightTiles.hlsl", "CSLightTiles", ShaderStage::Compute});

    if(!shader)
    {
        return false;
    }

    ComputePipelineDescription description{};
    description.computeShader = shader;
    description.rootParameters.push_back({RootParameterType::ConstantBuffer, 0, 0, D3D12_SHADER_VISIBILITY_ALL});
    return m_pipeline.Initialize(device, description);
}

void LightTilesPass::Shutdown()
{
    ReleaseLists();
    m_pipeline.Shutdown();
}

void LightTilesPass::ReleaseLists()
{
    m_lists.Shutdown();
    m_listBytes = 0;
    m_listsFailed = false;
}

std::uint32_t LightTilesPass::Execute(ID3D12GraphicsCommandList* commandList, ID3D12Device* device,
    DescriptorHeap& descriptorHeap, UploadBuffer& upload, const Matrix4& inverseViewProjection,
    const float (&cameraPosition)[3], std::uint32_t depthIndex, std::uint32_t lightBufferIndex, std::uint32_t lightCount,
    std::uint32_t width, std::uint32_t height, std::uint32_t& tilesX)
{
    tilesX = 0;

    if(!IsInitialized() || lightCount < MinimumLights || width == 0 || height == 0 || lightBufferIndex == UINT32_MAX)
    {
        return UINT32_MAX;
    }

    const std::uint32_t columns = (width + TileSize - 1) / TileSize;
    const std::uint32_t rows = (height + TileSize - 1) / TileSize;
    const std::uint64_t bytes = std::uint64_t{columns} * rows * TileBytes;

    if(bytes > m_listBytes)
    {
        // Lists too small for this extent are released only at a resize, while the GPU is idle (ReleaseLists).
        if(m_listsFailed || m_listBytes != 0)
        {
            return UINT32_MAX;
        }

        const MemoryCategoryScope memoryScope(MemoryCategory::LegacyRayTracing);

        if(!m_lists.InitializeGPUWritable(device, static_cast<std::size_t>(bytes)) ||
            !m_lists.CreateRawUAV(device, descriptorHeap) || !m_lists.CreateRawSRV(device, descriptorHeap))
        {
            Log::Error("Failed to create the Ray Tracing light grid; the composite walks the whole Light table.");
            m_lists.Shutdown();
            m_listsFailed = true;
            return UINT32_MAX;
        }

        m_listBytes = bytes;
    }

    LightTileConstants constants{};
    constants.inverseViewProjection = inverseViewProjection;
    constants.cameraPosition[0] = cameraPosition[0];
    constants.cameraPosition[1] = cameraPosition[1];
    constants.cameraPosition[2] = cameraPosition[2];
    constants.depthIndex = depthIndex;
    constants.listIndex = m_lists.GetUAVDescriptorIndex();
    constants.lightBufferIndex = lightBufferIndex;
    constants.lightCount = lightCount;
    constants.tilesX = columns;
    constants.renderSize[0] = width;
    constants.renderSize[1] = height;
    const D3D12_GPU_VIRTUAL_ADDRESS constantsAddress = upload.Allocate(&constants, sizeof(constants),
        D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    if(constantsAddress == 0)
    {
        return UINT32_MAX;
    }

    m_lists.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_pipeline.Bind(commandList);
    commandList->SetComputeRootConstantBufferView(0, constantsAddress);
    commandList->Dispatch(columns, rows, 1);
    m_lists.Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tilesX = columns;
    return m_lists.GetDescriptorIndex();
}
