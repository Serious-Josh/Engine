#include "Renderer/PostProcess/DepthOfField.h"

#include "Core/Log.h"
#include "Renderer/DepthBuffer.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/PostProcess/DepthOfFieldMath.h"
#include "Renderer/Shader/ShaderLibrary.h"
#include "Renderer/UploadBuffer.h"

#include <algorithm>
#include <cmath>

namespace
{
    constexpr D3D12_RESOURCE_STATES ShaderRead =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    constexpr D3D12_RESOURCE_STATES Unordered = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

    // PostDepthOfField.hlsl DepthOfFieldConstants.
    struct Constants
    {
        std::uint32_t colorIndex;
        std::uint32_t depthIndex;
        std::uint32_t cocIndex;
        std::uint32_t tileIndex;
        std::uint32_t dilatedIndex;
        std::uint32_t halfColorIndex;
        std::uint32_t halfCocIndex;
        std::uint32_t farIndex;
        std::uint32_t nearIndex;
        std::uint32_t outputIndex;
        std::uint32_t focusIndex;
        std::uint32_t mode;
        float outputSize[2];
        float halfSize[2];
        float nearPlane;
        float farPlane;
        float focusDistance;
        std::uint32_t autofocus;
        float focal;
        float fNumber;
        float sensorHeight;
        float maximumRadius;
        float nearBlurEnd;
        float nearSharpStart;
        float farSharpEnd;
        float farBlurStart;
        float artistRadius;
        std::uint32_t bladeCount;
        float bladeRotation;
        std::uint32_t ringCount;
        std::uint32_t tileCount[2];
        std::uint32_t tileReach;
        float focusBlend;
    };

    static_assert(sizeof(Constants) == 9 * 16);

    bool CreatePipeline(ID3D12Device* device, ShaderLibrary& library, const char* entryPoint, ComputePipeline& target)
    {
        ShaderDescription shaderDescription{};
        shaderDescription.path = "PostDepthOfField.hlsl";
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

void DepthOfField::Initialize(ID3D12Device* device, ShaderLibrary& shaderLibrary, DescriptorHeap& rtvHeap,
    DescriptorHeap& resourceHeap)
{
    m_device = device;
    m_shaderLibrary = &shaderLibrary;
    m_rtvHeap = &rtvHeap;
    m_resourceHeap = &resourceHeap;
}

void DepthOfField::Release()
{
    m_coc.Shutdown();
    m_tiles.Shutdown();
    m_dilated.Shutdown();
    m_halfColor.Shutdown();
    m_halfCoc.Shutdown();
    m_far.Shutdown();
    m_near.Shutdown();
    m_output.Shutdown();
    m_focus.Shutdown();
    m_width = m_height = 0;
    m_format = DXGI_FORMAT_UNKNOWN;
    m_focusValid = false;
}

void DepthOfField::Shutdown()
{
    Release();
    m_focusPipeline.Shutdown();
    m_cocPipeline.Shutdown();
    m_dilatePipeline.Shutdown();
    m_downsamplePipeline.Shutdown();
    m_gatherPipeline.Shutdown();
    m_compositePipeline.Shutdown();
    m_pipelinesTried = false;
    m_pipelinesReady = false;
}

bool DepthOfField::EnsurePipelines()
{
    if(!m_pipelinesTried)
    {
        m_pipelinesTried = true;
        m_pipelinesReady = m_device && m_shaderLibrary &&
            CreatePipeline(m_device, *m_shaderLibrary, "CSFocus", m_focusPipeline) &&
            CreatePipeline(m_device, *m_shaderLibrary, "CSCoc", m_cocPipeline) &&
            CreatePipeline(m_device, *m_shaderLibrary, "CSDilate", m_dilatePipeline) &&
            CreatePipeline(m_device, *m_shaderLibrary, "CSDownsample", m_downsamplePipeline) &&
            CreatePipeline(m_device, *m_shaderLibrary, "CSGather", m_gatherPipeline) &&
            CreatePipeline(m_device, *m_shaderLibrary, "CSComposite", m_compositePipeline);

        if(!m_pipelinesReady)
        {
            Log::Error("Post processing: the depth of field pipelines could not be created; depth of field is off for this session.");
        }
    }

    return m_pipelinesReady;
}

bool DepthOfField::EnsureTargets(const RenderTarget& color)
{
    if(m_width == color.GetWidth() && m_height == color.GetHeight() && m_format == color.GetFormat() && m_output.GetResource())
    {
        return true;
    }

    Release();
    const unsigned int width = color.GetWidth();
    const unsigned int height = color.GetHeight();
    const unsigned int halfWidth = (width + 1) / 2;
    const unsigned int halfHeight = (height + 1) / 2;
    const unsigned int tilesX = (width + Tile - 1) / Tile;
    const unsigned int tilesY = (height + Tile - 1) / Tile;
    const auto make = [&](RenderTarget& target, unsigned int w, unsigned int h, DXGI_FORMAT format)
    {
        return target.Initialize(m_device, w, h, format, *m_rtvHeap, *m_resourceHeap, {0.0f, 0.0f, 0.0f, 0.0f},
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) && target.CreateUAV(m_device);
    };

    if(!make(m_coc, width, height, DXGI_FORMAT_R16_FLOAT) || !make(m_tiles, tilesX, tilesY, DXGI_FORMAT_R16G16_FLOAT) ||
        !make(m_dilated, tilesX, tilesY, DXGI_FORMAT_R16G16_FLOAT) ||
        !make(m_halfColor, halfWidth, halfHeight, DXGI_FORMAT_R16G16B16A16_FLOAT) ||
        !make(m_halfCoc, halfWidth, halfHeight, DXGI_FORMAT_R16G16_FLOAT) ||
        !make(m_far, halfWidth, halfHeight, DXGI_FORMAT_R16G16B16A16_FLOAT) ||
        !make(m_near, halfWidth, halfHeight, DXGI_FORMAT_R16G16B16A16_FLOAT) ||
        !make(m_output, width, height, color.GetFormat()) || !make(m_focus, 1, 1, DXGI_FORMAT_R32_FLOAT))
    {
        Release();
        return false;
    }

    m_width = width;
    m_height = height;
    m_format = color.GetFormat();
    return true;
}

RenderTarget* DepthOfField::Record(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer, RenderTarget& color,
    DepthBuffer& depth, const CameraLens& lens, const Inputs& inputs)
{
    if(!EnsurePipelines() || !EnsureTargets(color))
    {
        return nullptr;
    }

    const unsigned int halfWidth = (m_width + 1) / 2;
    const unsigned int halfHeight = (m_height + 1) / 2;
    const unsigned int tilesX = (m_width + Tile - 1) / Tile;
    const unsigned int tilesY = (m_height + Tile - 1) / Tile;
    const float height = float(m_height);
    const float maximumRadius = DepthOfFieldMath::MaximumRadiusPixels(height);
    const bool artist = lens.focusMode == LensFocusMode::ArtistRanges;
    const bool autofocus = lens.autofocus;
    const bool focusJump = !m_focusValid || m_focusCut != inputs.cameraCutCount;

    Constants constants{};
    constants.colorIndex = color.GetSRVIndex();
    constants.depthIndex = depth.GetSRVIndex();
    constants.cocIndex = m_coc.GetUAVIndex();
    constants.tileIndex = m_tiles.GetUAVIndex();
    constants.dilatedIndex = m_dilated.GetUAVIndex();
    constants.halfColorIndex = m_halfColor.GetUAVIndex();
    constants.halfCocIndex = m_halfCoc.GetUAVIndex();
    constants.farIndex = m_far.GetUAVIndex();
    constants.nearIndex = m_near.GetUAVIndex();
    constants.outputIndex = m_output.GetUAVIndex();
    constants.focusIndex = m_focus.GetUAVIndex();
    constants.mode = artist ? 1u : 0u;
    constants.outputSize[0] = float(m_width);
    constants.outputSize[1] = height;
    constants.halfSize[0] = float(halfWidth);
    constants.halfSize[1] = float(halfHeight);
    constants.nearPlane = inputs.nearPlane;
    constants.farPlane = inputs.farPlane;
    constants.focusDistance = std::clamp(lens.focusDistance, CameraLens::MinimumFocusDistance, CameraLens::MaximumFocusDistance);
    constants.autofocus = autofocus ? 1u : 0u;
    constants.focal = 0.001f * DepthOfFieldMath::FocalLengthMillimeters(lens.sensorHeight, inputs.verticalFov);
    constants.fNumber = (std::max)(inputs.fNumber, 0.5f);
    constants.sensorHeight = 0.001f * lens.sensorHeight;
    constants.maximumRadius = maximumRadius;
    constants.nearBlurEnd = lens.nearBlurEnd;
    constants.nearSharpStart = lens.nearSharpStart;
    constants.farSharpEnd = lens.farSharpEnd;
    constants.farBlurStart = lens.farBlurStart;
    constants.artistRadius = (std::min)(0.5f * lens.maximumBlur * 0.01f * height, maximumRadius);
    constants.bladeCount = lens.bladeCount >= CameraLens::MinimumBlades ? lens.bladeCount : 0u;
    constants.bladeRotation = lens.bladeRotation * 3.14159265f / 180.0f;
    constants.ringCount = std::clamp(inputs.ringCount, 2u, 6u);
    constants.tileCount[0] = tilesX;
    constants.tileCount[1] = tilesY;
    constants.tileReach = static_cast<std::uint32_t>(std::ceil(maximumRadius / float(Tile)));
    constants.focusBlend = focusJump ? 1.0f : 1.0f - std::exp(-(std::max)(lens.autofocusSpeed, 0.0f) * (std::max)(inputs.deltaSeconds, 0.0f));

    // Each pass reads the earlier passes' targets through their SRV indices.
    Constants reading = constants;
    reading.cocIndex = m_coc.GetSRVIndex();
    reading.tileIndex = m_tiles.GetSRVIndex();
    reading.dilatedIndex = m_dilated.GetSRVIndex();
    reading.halfColorIndex = m_halfColor.GetSRVIndex();
    reading.halfCocIndex = m_halfCoc.GetSRVIndex();
    reading.farIndex = m_far.GetSRVIndex();
    reading.nearIndex = m_near.GetSRVIndex();
    reading.focusIndex = m_focus.GetSRVIndex();
    // CSFocus writes the focus; CSCoc reads it and writes the CoC and tiles; CSDilate writes the dilated tiles; CSDownsample the
    // half-resolution image; CSGather the fields; CSComposite the output.
    Constants focusPass = reading;
    focusPass.focusIndex = m_focus.GetUAVIndex();
    Constants cocPass = reading;
    cocPass.cocIndex = m_coc.GetUAVIndex();
    cocPass.tileIndex = m_tiles.GetUAVIndex();
    Constants dilatePass = reading;
    dilatePass.dilatedIndex = m_dilated.GetUAVIndex();
    Constants downsamplePass = reading;
    downsamplePass.halfColorIndex = m_halfColor.GetUAVIndex();
    downsamplePass.halfCocIndex = m_halfCoc.GetUAVIndex();
    Constants gatherPass = reading;
    gatherPass.farIndex = m_far.GetUAVIndex();
    gatherPass.nearIndex = m_near.GetUAVIndex();
    Constants compositePass = reading;
    compositePass.outputIndex = m_output.GetUAVIndex();
    const auto upload = [&](const Constants& value)
    {
        return uploadBuffer.Allocate(&value, sizeof(value), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
    };
    const D3D12_GPU_VIRTUAL_ADDRESS addresses[] = {upload(focusPass), upload(cocPass), upload(dilatePass), upload(downsamplePass),
        upload(gatherPass), upload(compositePass)};

    if(std::ranges::any_of(addresses, [](D3D12_GPU_VIRTUAL_ADDRESS address) { return address == 0; }))
    {
        return nullptr;
    }

    const auto run = [&](const ComputePipeline& pipeline, D3D12_GPU_VIRTUAL_ADDRESS address, unsigned int x, unsigned int y)
    {
        pipeline.Bind(commandList);
        commandList->SetComputeRootConstantBufferView(0, address);
        commandList->Dispatch(x, y, 1);
    };
    const auto barrier = [&](RenderTarget& target)
    {
        D3D12_RESOURCE_BARRIER uav{};
        uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uav.UAV.pResource = target.GetResource();
        commandList->ResourceBarrier(1, &uav);
    };

    color.Transition(commandList, ShaderRead);
    depth.Transition(commandList, ShaderRead);

    if(autofocus)
    {
        m_focus.Transition(commandList, Unordered);
        run(m_focusPipeline, addresses[0], 1, 1);
        barrier(m_focus);
        m_focusValid = true;
        m_focusCut = inputs.cameraCutCount;
    }
    else
    {
        m_focusValid = false;
    }

    m_focus.Transition(commandList, ShaderRead);
    m_coc.Transition(commandList, Unordered);
    m_tiles.Transition(commandList, Unordered);
    run(m_cocPipeline, addresses[1], tilesX, tilesY);

    m_coc.Transition(commandList, ShaderRead);
    m_tiles.Transition(commandList, ShaderRead);
    m_dilated.Transition(commandList, Unordered);
    m_halfColor.Transition(commandList, Unordered);
    m_halfCoc.Transition(commandList, Unordered);
    run(m_dilatePipeline, addresses[2], (tilesX + 7) / 8, (tilesY + 7) / 8);
    run(m_downsamplePipeline, addresses[3], (halfWidth + 7) / 8, (halfHeight + 7) / 8);

    m_dilated.Transition(commandList, ShaderRead);
    m_halfColor.Transition(commandList, ShaderRead);
    m_halfCoc.Transition(commandList, ShaderRead);
    m_far.Transition(commandList, Unordered);
    m_near.Transition(commandList, Unordered);
    run(m_gatherPipeline, addresses[4], (halfWidth + 7) / 8, (halfHeight + 7) / 8);

    m_far.Transition(commandList, ShaderRead);
    m_near.Transition(commandList, ShaderRead);
    m_output.Transition(commandList, Unordered);
    run(m_compositePipeline, addresses[5], tilesX, tilesY);
    m_output.Transition(commandList, ShaderRead);
    return &m_output;
}
