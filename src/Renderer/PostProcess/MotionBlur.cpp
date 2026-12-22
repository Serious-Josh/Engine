#include "Renderer/PostProcess/MotionBlur.h"

#include "Core/Log.h"
#include "Renderer/DepthBuffer.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/Shader/ShaderLibrary.h"
#include "Renderer/UploadBuffer.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace
{
    constexpr D3D12_RESOURCE_STATES ShaderRead =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    constexpr std::uint32_t None = 0xFFFFFFFFu;
    // The opt-out bitset's constant buffer (b1): 4096 x uint4.
    constexpr std::size_t MaximumExclusionWords = 4096 * 4;

    // PostMotionBlur.hlsl MotionBlurConstants.
    struct Constants
    {
        float renderFromClipRelative[16];
        float currentRelative[16];
        float previousRelative[16];
        std::uint32_t colorIndex;
        std::uint32_t depthIndex;
        std::uint32_t motionIndex;
        std::uint32_t identityIndex;
        std::uint32_t renderDepthIndex;
        std::uint32_t velocityIndex;
        std::uint32_t tileIndex;
        std::uint32_t neighborIndex;
        std::uint32_t outputIndex;
        std::uint32_t historyIndex;
        std::uint32_t exclusionWords;
        std::uint32_t trail;
        float outputSize[2];
        float renderSize[2];
        float shutter;
        float maximumLength;
        float nearPlane;
        float farPlane;
        std::uint32_t tileCount[2];
        std::uint32_t sampleCount;
        std::uint32_t frameIndex;
        std::uint32_t tileReach;
        float movingThreshold;
        float padding[2];
    };

    static_assert(sizeof(Constants) == 3 * 64 + 7 * 16);

    void Store(const Matrix4& matrix, float* out)
    {
        std::memcpy(out, &matrix, sizeof(float) * 16);
    }

    bool CreatePipeline(ID3D12Device* device, ShaderLibrary& library, const char* entryPoint, ComputePipeline& target)
    {
        ShaderDescription shaderDescription{};
        shaderDescription.path = "PostMotionBlur.hlsl";
        shaderDescription.entryPoint = entryPoint;
        shaderDescription.stage = ShaderStage::Compute;
        Shader* shader = library.Load(shaderDescription);

        if(!shader)
        {
            return false;
        }

        ComputePipelineDescription description{};
        description.computeShader = shader;
        description.rootParameters.push_back({RootParameterType::ConstantBuffer, 0, 0, D3D12_SHADER_VISIBILITY_ALL});
        description.rootParameters.push_back({RootParameterType::ConstantBuffer, 1, 0, D3D12_SHADER_VISIBILITY_ALL});
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.ShaderRegister = 0;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        description.staticSamplers.push_back(sampler);
        return target.Initialize(device, description);
    }
}

void MotionBlur::Initialize(ID3D12Device* device, ShaderLibrary& shaderLibrary, DescriptorHeap& rtvHeap, DescriptorHeap& resourceHeap)
{
    m_device = device;
    m_shaderLibrary = &shaderLibrary;
    m_rtvHeap = &rtvHeap;
    m_resourceHeap = &resourceHeap;
}

void MotionBlur::Release()
{
    m_velocity.Shutdown();
    m_tiles.Shutdown();
    m_neighbors.Shutdown();
    m_output.Shutdown();
    m_history.Shutdown();
    m_width = m_height = 0;
    m_format = DXGI_FORMAT_UNKNOWN;
    m_historyValid = false;
}

void MotionBlur::Shutdown()
{
    Release();
    m_velocityPipeline.Shutdown();
    m_neighborPipeline.Shutdown();
    m_gatherPipeline.Shutdown();
    m_pipelinesTried = false;
    m_pipelinesReady = false;
}

bool MotionBlur::EnsurePipelines()
{
    if(!m_pipelinesTried)
    {
        m_pipelinesTried = true;
        m_pipelinesReady = m_device && m_shaderLibrary && CreatePipeline(m_device, *m_shaderLibrary, "CSVelocity", m_velocityPipeline) &&
            CreatePipeline(m_device, *m_shaderLibrary, "CSNeighbor", m_neighborPipeline) &&
            CreatePipeline(m_device, *m_shaderLibrary, "CSGather", m_gatherPipeline);

        if(!m_pipelinesReady)
        {
            Log::Error("Post processing: the motion blur pipelines could not be created; motion blur is off for this session.");
        }
    }

    return m_pipelinesReady;
}

bool MotionBlur::EnsureTargets(const RenderTarget& color)
{
    if(m_width == color.GetWidth() && m_height == color.GetHeight() && m_format == color.GetFormat() && m_output.GetResource())
    {
        return true;
    }

    Release();
    const unsigned int width = color.GetWidth();
    const unsigned int height = color.GetHeight();
    const unsigned int tilesX = (width + Tile - 1) / Tile;
    const unsigned int tilesY = (height + Tile - 1) / Tile;
    constexpr D3D12_RESOURCE_FLAGS Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const float clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    const auto make = [&](RenderTarget& target, unsigned int w, unsigned int h, DXGI_FORMAT format, bool uav)
    {
        return target.Initialize(m_device, w, h, format, *m_rtvHeap, *m_resourceHeap, {clear[0], clear[1], clear[2], clear[3]},
            uav ? Flags : D3D12_RESOURCE_FLAG_NONE) && (!uav || target.CreateUAV(m_device));
    };

    if(!make(m_velocity, width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, true) ||
        !make(m_tiles, tilesX, tilesY, DXGI_FORMAT_R16G16_FLOAT, true) ||
        !make(m_neighbors, tilesX, tilesY, DXGI_FORMAT_R16G16_FLOAT, true) ||
        !make(m_output, width, height, color.GetFormat(), true) ||
        !make(m_history, width, height, color.GetFormat(), false))
    {
        Release();
        return false;
    }

    m_width = width;
    m_height = height;
    m_format = color.GetFormat();
    return true;
}

RenderTarget* MotionBlur::Record(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer, RenderTarget& color,
    DepthBuffer& depth, const Inputs& inputs)
{
    if(!EnsurePipelines() || !EnsureTargets(color) || inputs.renderWidth == 0 || inputs.renderHeight == 0)
    {
        return nullptr;
    }

    const bool historyUsable = m_historyValid && m_historyFrame + 1 == inputs.frameNumber && m_historyCut == inputs.cameraCutCount;
    const unsigned int tilesX = (m_width + Tile - 1) / Tile;
    const unsigned int tilesY = (m_height + Tile - 1) / Tile;
    const float maximumLength = MaximumLengthAt1440 * float(m_height) / 1440.0f;

    Constants constants{};
    const Matrix4 toCamera = Matrix4::Translation(inputs.cameraPosition);
    Store((inputs.jitteredViewProjection * toCamera).Inverse(), constants.renderFromClipRelative);
    Store(inputs.viewProjection * toCamera, constants.currentRelative);
    Store(inputs.previousViewProjection * toCamera, constants.previousRelative);
    constants.colorIndex = color.GetSRVIndex();
    constants.depthIndex = depth.GetSRVIndex();
    constants.motionIndex = inputs.motionIndex;
    constants.identityIndex = inputs.identityIndex;
    constants.renderDepthIndex = inputs.renderDepthIndex;
    constants.velocityIndex = m_velocity.GetUAVIndex();
    constants.tileIndex = m_tiles.GetUAVIndex();
    constants.neighborIndex = m_neighbors.GetUAVIndex();
    constants.outputIndex = m_output.GetUAVIndex();
    constants.historyIndex = historyUsable ? m_history.GetSRVIndex() : None;
    constants.outputSize[0] = float(m_width);
    constants.outputSize[1] = float(m_height);
    constants.renderSize[0] = float(inputs.renderWidth);
    constants.renderSize[1] = float(inputs.renderHeight);
    constants.shutter = std::clamp(inputs.shutterAngle, 1.0f, 360.0f) / 360.0f;
    constants.maximumLength = maximumLength;
    constants.nearPlane = inputs.nearPlane;
    constants.farPlane = inputs.farPlane;
    constants.tileCount[0] = tilesX;
    constants.tileCount[1] = tilesY;
    constants.sampleCount = (std::max)(inputs.sampleCount, 4u);
    constants.frameIndex = static_cast<std::uint32_t>(inputs.frameNumber);
    constants.tileReach = static_cast<std::uint32_t>(std::ceil(maximumLength / float(Tile)));
    constants.movingThreshold = 0.25f;
    constants.trail = inputs.trail ? 1u : 0u;

    // The opt-out bitset, up to the highest excluded slot.
    m_exclusionWords.clear();

    if(inputs.exclusions && !inputs.exclusions->empty())
    {
        for(const std::uint32_t slot : *inputs.exclusions)
        {
            const std::size_t word = slot >> 5;

            if(word >= MaximumExclusionWords)
            {
                continue;
            }

            if(m_exclusionWords.size() <= word)
            {
                m_exclusionWords.resize(word + 1, 0u);
            }

            m_exclusionWords[word] |= 1u << (slot & 31u);
        }

        // Whole uint4 rows.
        m_exclusionWords.resize((m_exclusionWords.size() + 3) / 4 * 4, 0u);
    }

    constants.exclusionWords = static_cast<std::uint32_t>(m_exclusionWords.size());
    // Separate views of one constant layout: the velocity pass writes through the UAV indices, the gather reads the same targets
    // as textures through their SRV indices.
    Constants readConstants = constants;
    readConstants.velocityIndex = m_velocity.GetSRVIndex();
    readConstants.tileIndex = m_tiles.GetSRVIndex();
    readConstants.neighborIndex = m_neighbors.GetSRVIndex();
    Constants neighborConstants = constants;
    neighborConstants.tileIndex = m_tiles.GetSRVIndex();
    const D3D12_GPU_VIRTUAL_ADDRESS writeAddress =
        uploadBuffer.Allocate(&constants, sizeof(constants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
    const D3D12_GPU_VIRTUAL_ADDRESS neighborAddress =
        uploadBuffer.Allocate(&neighborConstants, sizeof(neighborConstants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
    const D3D12_GPU_VIRTUAL_ADDRESS readAddress =
        uploadBuffer.Allocate(&readConstants, sizeof(readConstants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
    const D3D12_GPU_VIRTUAL_ADDRESS exclusionAddress = m_exclusionWords.empty() ? writeAddress :
        uploadBuffer.Allocate(m_exclusionWords.data(), m_exclusionWords.size() * sizeof(std::uint32_t),
            D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    if(writeAddress == 0 || neighborAddress == 0 || readAddress == 0 || exclusionAddress == 0)
    {
        return nullptr;
    }

    const auto bind = [&](const ComputePipeline& pipeline, D3D12_GPU_VIRTUAL_ADDRESS address)
    {
        pipeline.Bind(commandList);
        commandList->SetComputeRootConstantBufferView(0, address);
        commandList->SetComputeRootConstantBufferView(1, exclusionAddress);
    };

    // Velocity and tiles.
    m_velocity.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_tiles.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    bind(m_velocityPipeline, writeAddress);
    commandList->Dispatch(tilesX, tilesY, 1);

    // The neighbourhood.
    m_tiles.Transition(commandList, ShaderRead);
    m_neighbors.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    bind(m_neighborPipeline, neighborAddress);
    commandList->Dispatch((tilesX + 7) / 8, (tilesY + 7) / 8, 1);

    // The gather.
    m_velocity.Transition(commandList, ShaderRead);
    m_neighbors.Transition(commandList, ShaderRead);
    color.Transition(commandList, ShaderRead);
    depth.Transition(commandList, ShaderRead);
    m_history.Transition(commandList, ShaderRead);
    m_output.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    bind(m_gatherPipeline, readAddress);
    commandList->Dispatch(tilesX, tilesY, 1);

    // This frame's pre-blur image becomes the next frame's history.
    color.Transition(commandList, D3D12_RESOURCE_STATE_COPY_SOURCE);
    m_history.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
    commandList->CopyResource(m_history.GetResource(), color.GetResource());
    color.Transition(commandList, ShaderRead);
    m_history.Transition(commandList, ShaderRead);
    m_output.Transition(commandList, ShaderRead);
    m_historyValid = true;
    m_historyFrame = inputs.frameNumber;
    m_historyCut = inputs.cameraCutCount;
    return &m_output;
}
