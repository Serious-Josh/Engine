#include "Renderer/Passes/ForwardTransparencyPass.h"

#include "../SceneDepth.h"
#include "Core/Log.h"
#include "Debug/MemoryRegistry.h"
#include "Renderer/DepthBuffer.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/RenderTarget.h"
#include "Renderer/Shader/ShaderLibrary.h"
#include "Renderer/Texture.h"
#include "Renderer/UploadBuffer.h"

#include <algorithm>
#include <bit>
#include <iterator>
#include <cstddef>

namespace
{
// s1: the fog volumes and the environment, read between texels.
D3D12_STATIC_SAMPLER_DESC LinearClampSampler()
{
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxAnisotropy = 1;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderRegister = 1;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    return sampler;
}

void UnorderedAccessBarrier(ID3D12GraphicsCommandList* commandList)
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    commandList->ResourceBarrier(1, &barrier);
}
}

bool ForwardTransparencyPass::Initialize(ID3D12Device* device, ShaderLibrary& shaderLibrary, DXGI_FORMAT colorFormat, bool sharc)
{
    const Shader* vertexShader = shaderLibrary.Load({"Triangle.hlsl", "VSMain", ShaderStage::Vertex});
    const Shader* pixelShaders[] = {
        shaderLibrary.Load({"ForwardTransparency.hlsl", "PSForward", ShaderStage::Pixel}),
        shaderLibrary.Load({"ForwardTransparency.hlsl", "PSForwardLayerOpacity", ShaderStage::Pixel}),
        shaderLibrary.Load({"ForwardTransparency.hlsl", "PSForwardMotion", ShaderStage::Pixel}),
        shaderLibrary.Load({"ForwardTransparency.hlsl", "PSForwardFrontDepth", ShaderStage::Pixel})};
    static_assert(std::size(pixelShaders) == static_cast<std::size_t>(ForwardDrawKind::Count));
    const Shader* tileShader = shaderLibrary.Load({"ForwardTransparency.hlsl", "CSForwardLightTiles", ShaderStage::Compute});
    const Shader* downsampleShader =
        shaderLibrary.Load({"ForwardTransparency.hlsl", "CSForwardColorDownsample", ShaderStage::Compute});
    const Shader* historyShader =
        shaderLibrary.Load({"ForwardTransparency.hlsl", "CSForwardRefractionHistory", ShaderStage::Compute});

    if(!vertexShader || !tileShader || !downsampleShader || !historyShader ||
        std::find(std::begin(pixelShaders), std::end(pixelShaders), nullptr) != std::end(pixelShaders))
    {
        return false;
    }

    // F3: the SHARC twin is optional; without it the cache is not read (the rays' hits take the environment's irradiance).
    const Shader* sharcShader = sharc ?
        shaderLibrary.Load({"ForwardTransparencySharc.hlsl", "PSForward", ShaderStage::Pixel}) : nullptr;

    if(sharc && !sharcShader)
    {
        Log::Error("The forward pass's SHARC variant is unavailable; transparent glass's rays do not read the radiance cache.");
    }

    const VertexLayout vertexLayout = CreatePackedVertexLayout();

    for(std::size_t kind = 0; kind <= std::size(pixelShaders); ++kind)
    {
        // The last round: Shade's SHARC twin.
        const bool sharcRound = kind == std::size(pixelShaders);

        if(sharcRound && !sharcShader)
        {
            break;
        }

        for(unsigned int backFaces = 0u; backFaces < 2u; ++backFaces)
        {
            const ForwardDrawKind drawKind = sharcRound ? ForwardDrawKind::Shade : static_cast<ForwardDrawKind>(kind);
            PipelineDescription description{};
            description.vertexShader = vertexShader;
            description.pixelShader = sharcRound ? sharcShader : pixelShaders[kind];
            description.vertexLayout = &vertexLayout;
            description.sampler = MaterialSamplerDescription();
            description.additionalSamplers.push_back(LinearClampSampler());
            // Shade: the light (dual-source blending); LayerOpacity: the opacity (opacity blending) and the motion; Motion: the motion.
            description.renderTargets.count = drawKind == ForwardDrawKind::LayerOpacity ? 3u : 1u;
            description.renderTargets.formats[0] = drawKind == ForwardDrawKind::Motion ? MotionFormat :
                drawKind == ForwardDrawKind::FrontDepth ? FrontDepthFormat : colorFormat;
            description.renderTargets.formats[1] = MotionFormat;
            description.renderTargets.formats[2] = colorFormat;
            // The G-buffer draw's root arguments (as the emission pass), then the pass's constants, the TLAS and the draw's constants.
            description.rootParameters.push_back({RootParameterType::Constants, 0, 11, D3D12_SHADER_VISIBILITY_ALL});
            description.rootParameters.push_back({RootParameterType::ConstantBuffer, 1, 0, D3D12_SHADER_VISIBILITY_ALL});
            description.rootParameters.push_back({RootParameterType::ConstantBuffer, 2, 0, D3D12_SHADER_VISIBILITY_ALL});
            description.rootParameters.push_back({RootParameterType::ConstantBuffer, 4, 0, D3D12_SHADER_VISIBILITY_PIXEL});
            description.rootParameters.push_back({RootParameterType::ShaderResource, 0, 0, D3D12_SHADER_VISIBILITY_PIXEL});
            description.rootParameters.push_back({RootParameterType::Constants, 5, 2, D3D12_SHADER_VISIBILITY_PIXEL});
            description.depthEnabled = true;
            description.depthFormat = DXGI_FORMAT_D32_FLOAT;
            description.depthComparison = SceneDepth::NearerOrEqual;
            description.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
            description.dualSourceBlend = drawKind == ForwardDrawKind::Shade;
            description.opacityBlend = drawKind == ForwardDrawKind::LayerOpacity;
            description.alphaBlend = drawKind == ForwardDrawKind::Motion;
            description.minBlend = drawKind == ForwardDrawKind::FrontDepth;
            description.mirroredWindingVariant = true;
            description.cullMode = backFaces != 0u ? D3D12_CULL_MODE_FRONT : D3D12_CULL_MODE_BACK;
            Pipeline& pipeline = sharcRound ? m_sharcShadePipelines[backFaces] : m_pipelines[kind][backFaces];

            if(!pipeline.Initialize(device, description))
            {
                if(sharcRound)
                {
                    Log::Error("Failed to create the forward pass's SHARC pipelines; glass rays do not read the radiance cache.");
                    m_sharcShadePipelines[0].Shutdown();
                    m_sharcShadePipelines[1].Shutdown();
                    break;
                }

                return false;
            }
        }
    }

    ComputePipelineDescription tiles{};
    tiles.computeShader = tileShader;
    tiles.rootParameters.push_back({RootParameterType::ConstantBuffer, 4, 0, D3D12_SHADER_VISIBILITY_ALL});

    // F3: root constants b6 (source SRV, destination UAV, destination size).
    ComputePipelineDescription downsample{};
    downsample.computeShader = downsampleShader;
    downsample.rootParameters.push_back({RootParameterType::Constants, 6, 6, D3D12_SHADER_VISIBILITY_ALL});

    // Glass noise (option a): the pass constants (b4) and ForwardRefractionHistoryConstants (b7).
    ComputePipelineDescription history{};
    history.computeShader = historyShader;
    history.rootParameters.push_back({RootParameterType::ConstantBuffer, 4, 0, D3D12_SHADER_VISIBILITY_ALL});
    history.rootParameters.push_back({RootParameterType::Constants, 7, RefractionHistoryConstantCount, D3D12_SHADER_VISIBILITY_ALL});
    return m_tilePipeline.Initialize(device, tiles) && m_downsamplePipeline.Initialize(device, downsample) &&
        m_refractionHistoryPipeline.Initialize(device, history);
}

bool ForwardTransparencyPass::AdoptPipelines(ForwardTransparencyPass& prepared)
{
    if(!prepared.IsInitialized())
    {
        return false;
    }

    Shutdown();

    for(std::size_t kind = 0; kind < std::size(m_pipelines); ++kind)
    {
        m_pipelines[kind][0].Swap(prepared.m_pipelines[kind][0]);
        m_pipelines[kind][1].Swap(prepared.m_pipelines[kind][1]);
    }

    m_sharcShadePipelines[0].Swap(prepared.m_sharcShadePipelines[0]);
    m_sharcShadePipelines[1].Swap(prepared.m_sharcShadePipelines[1]);
    m_tilePipeline.CopyFrom(prepared.m_tilePipeline);
    m_downsamplePipeline.CopyFrom(prepared.m_downsamplePipeline);
    m_refractionHistoryPipeline.CopyFrom(prepared.m_refractionHistoryPipeline);
    prepared.Shutdown();
    return true;
}

void ForwardTransparencyPass::Shutdown()
{
    ReleaseResources();
    for(auto& pair : m_pipelines)
    {
        pair[0].Shutdown();
        pair[1].Shutdown();
    }

    m_sharcShadePipelines[0].Shutdown();
    m_sharcShadePipelines[1].Shutdown();
    m_tilePipeline.Shutdown();
    m_downsamplePipeline.Shutdown();
    m_refractionHistoryPipeline.Shutdown();
}

void ForwardTransparencyPass::ReleaseResources()
{
    m_tileLists.Shutdown();
    m_tileListBytes = 0;
}

bool ForwardTransparencyPass::Begin(ID3D12GraphicsCommandList* commandList, ID3D12Device* device, DescriptorHeap& descriptorHeap,
    UploadBuffer& upload, RenderTarget& color, DepthBuffer& depth, ForwardTransparencyConstants constants,
    D3D12_GPU_VIRTUAL_ADDRESS cameraConstants, D3D12_GPU_VIRTUAL_ADDRESS topLevel, const std::uint32_t (&tileCapacity)[2])
{
    if(!IsInitialized() || constants.renderSize[0] == 0 || constants.renderSize[1] == 0)
    {
        return false;
    }

    constexpr D3D12_RESOURCE_STATES shaderReadState =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const std::uint32_t tilesX = (constants.renderSize[0] + TileSize - 1) / TileSize;
    const std::uint32_t tilesY = (constants.renderSize[1] + TileSize - 1) / TileSize;
    bool tileLists = false;

    // Without the lists every fragment walks the whole table (the shader's fallback), so a failure only costs time.
    if(constants.sceneLightCount > 0 && constants.sceneLightBufferIndex != UINT32_MAX)
    {
        const std::uint64_t bytes = std::uint64_t{tilesX} * tilesY * TileBytes;
        const std::uint64_t capacityBytes = (std::max)(bytes, std::uint64_t{(tileCapacity[0] + TileSize - 1) / TileSize} *
            ((tileCapacity[1] + TileSize - 1) / TileSize) * TileBytes);

        // A resize releases the lists while the GPU is idle (ReleaseResources), so a larger size only follows one.
        if(m_tileLists.GetResource() == nullptr)
        {
            const MemoryCategoryScope memoryScope(MemoryCategory::CoreRenderer);

            if(m_tileLists.InitializeGPUWritable(device, static_cast<std::size_t>(capacityBytes)) &&
                m_tileLists.CreateRawUAV(device, descriptorHeap))
            {
                m_tileListBytes = capacityBytes;
            }
            else
            {
                Log::Error("Failed to create the forward transparency Light lists; every transparent fragment walks the whole table.");
                m_tileLists.Shutdown();
                m_tileListBytes = 0;
            }
        }

        tileLists = m_tileLists.GetResource() != nullptr && bytes <= m_tileListBytes;
    }

    if(tileLists)
    {
        constants.flags |= ForwardTransparencyFlags::TileLists;
        constants.tileListIndex = m_tileLists.GetUAVDescriptorIndex();
        constants.tilesX = tilesX;
    }
    else
    {
        constants.flags &= ~ForwardTransparencyFlags::TileLists;
    }

    // F3: the rays need the TLAS; the cache needs the SHARC twin.
    if(topLevel == 0)
    {
        constants.flags &= ~(ForwardTransparencyFlags::SunShadow | ForwardTransparencyFlags::Mirror |
            ForwardTransparencyFlags::DiffuseRay);
    }

    if(!m_sharcShadePipelines[0].IsInitialized() || !m_sharcShadePipelines[1].IsInitialized())
    {
        constants.flags &= ~ForwardTransparencyFlags::Sharc;
    }

    m_sharcRecording = (constants.flags & ForwardTransparencyFlags::Sharc) != 0u;

    constants.topLevelValid = topLevel != 0 ? 1u : 0u;
    m_passConstants = upload.Allocate(&constants, sizeof(constants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    if(m_passConstants == 0)
    {
        return false;
    }

    m_cameraConstants = cameraConstants;
    m_topLevel = topLevel;
    depth.Transition(commandList, D3D12_RESOURCE_STATE_DEPTH_READ | shaderReadState);

    if(tileLists)
    {
        m_tileLists.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        // F2: a second Begin in the frame (After upscaling) rewrites the lists the earlier draws read.
        UnorderedAccessBarrier(commandList);
        m_tilePipeline.Bind(commandList);
        commandList->SetComputeRootConstantBufferView(0, m_passConstants);
        commandList->Dispatch(tilesX, tilesY, 1);
        UnorderedAccessBarrier(commandList);
    }

    color.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const D3D12_CPU_DESCRIPTOR_HANDLE renderTarget = color.GetRTV();
    const D3D12_CPU_DESCRIPTOR_HANDLE depthView = depth.GetReadOnlyDSV();
    commandList->OMSetRenderTargets(1, &renderTarget, FALSE, &depthView);
    return true;
}

void ForwardTransparencyPass::RecordColorLevels(ID3D12GraphicsCommandList* commandList, Texture* levels, unsigned int count,
    const std::uint32_t region[4]) const
{
    constexpr D3D12_RESOURCE_STATES shaderReadState =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    if(count > 1u)
    {
        m_downsamplePipeline.Bind(commandList);
    }

    for(unsigned int level = 1; level < count; ++level)
    {
        Texture& source = levels[level - 1];
        Texture& destination = levels[level];
        source.Transition(commandList, shaderReadState);
        destination.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const D3D12_RESOURCE_DESC description = destination.GetResource()->GetDesc();
        const std::uint32_t width = static_cast<std::uint32_t>(description.Width);
        const std::uint32_t height = description.Height;
        // The region at this level (its corners are multiples of 2^level), clamped to the level.
        const std::uint32_t x0 = (std::min)(region[0] >> level, width);
        const std::uint32_t y0 = (std::min)(region[1] >> level, height);
        const std::uint32_t x1 = (std::min)((region[2] + (1u << level) - 1u) >> level, width);
        const std::uint32_t y1 = (std::min)((region[3] + (1u << level) - 1u) >> level, height);

        if(x1 <= x0 || y1 <= y0)
        {
            continue;
        }

        const std::uint32_t constants[6] = {source.GetDescriptorIndex(), destination.GetUAVIndex(), x1, y1, x0, y0};
        commandList->SetComputeRoot32BitConstants(0, 6, constants, 0);
        commandList->Dispatch((x1 - x0 + 7u) / 8u, (y1 - y0 + 7u) / 8u, 1);
    }

    for(unsigned int level = 0; level < count; ++level)
    {
        levels[level].Transition(commandList, shaderReadState);
    }
}

void ForwardTransparencyPass::RecordRefractionHistory(ID3D12GraphicsCommandList* commandList,
    const std::uint32_t (&constants)[RefractionHistoryConstantCount], std::uint32_t width, std::uint32_t height) const
{
    m_refractionHistoryPipeline.Bind(commandList);
    commandList->SetComputeRootConstantBufferView(0, m_passConstants);
    commandList->SetComputeRoot32BitConstants(1, RefractionHistoryConstantCount, constants, 0);
    commandList->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1);
    UnorderedAccessBarrier(commandList);
}

void ForwardTransparencyPass::BindTargets(ID3D12GraphicsCommandList* commandList, RenderTarget* const* targets, unsigned int count,
    DepthBuffer& depth) const
{
    const D3D12_CPU_DESCRIPTOR_HANDLE depthView = depth.GetReadOnlyDSV();
    D3D12_CPU_DESCRIPTOR_HANDLE renderTargets[3]{};

    for(unsigned int index = 0; index < count && index < 3u; ++index)
    {
        targets[index]->Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
        renderTargets[index] = targets[index]->GetRTV();
    }

    commandList->OMSetRenderTargets((std::min)(count, 3u), renderTargets, FALSE, &depthView);
}

void ForwardTransparencyPass::BindDraw(ID3D12GraphicsCommandList* commandList, ForwardDrawKind kind, bool backFaces, bool mirrored,
    float thickness) const
{
    const Pipeline& pipeline = kind == ForwardDrawKind::Shade && m_sharcRecording ? m_sharcShadePipelines[backFaces ? 1 : 0] :
        m_pipelines[static_cast<std::size_t>(kind)][backFaces ? 1 : 0];
    pipeline.Bind(commandList, mirrored);
    commandList->SetGraphicsRootConstantBufferView(1, m_cameraConstants);
    commandList->SetGraphicsRootConstantBufferView(3, m_passConstants);
    // Without a TLAS the shader never traces (topLevelValid 0); the root SRV still needs an address, so the constants stand in.
    commandList->SetGraphicsRootShaderResourceView(4, m_topLevel != 0 ? m_topLevel : m_passConstants);
    const std::uint32_t drawConstants[2] = {std::bit_cast<std::uint32_t>(thickness), 0u};
    commandList->SetGraphicsRoot32BitConstants(5, 2, drawConstants, 0);
}
