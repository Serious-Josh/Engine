#pragma once

#include "../../../assets/Shaders/PathTraceSharcDiagnosticConfig.hlsli"

#include "Core/Log.h"
#include "Renderer/DepthBuffer.h"
#include "Renderer/Pipeline.h"
#include "Renderer/RenderTarget.h"
#include "Renderer/Shader/ShaderLibrary.h"

#include <d3d12.h>

#include <cstdint>
#include <cstring>

// UPSCALING.2C diagnostic presentation resolve (PresentationResolve.hlsl): resamples the render-resolution HDR scene
// colour, selection mask and depth to the output extent so tone mapping and the Editor overlays run there unchanged.
// Recorded only while the render extent differs from the output extent; never in Native. Header-only so that it needs
// no build-system change; the DLSS evaluation is meant to replace its colour output.
class PresentationResolvePass
{
public:
    // Created on the first reduced-resolution frame; the packaged runtime never renders one.
    bool Initialize(ID3D12Device* device, ShaderLibrary& shaderLibrary)
    {
        if(m_pipeline.IsInitialized())
        {
            return true;
        }

        ShaderDescription vertexDescription{};
        vertexDescription.path = "PresentationResolve.hlsl";
        vertexDescription.entryPoint = "VSMain";
        vertexDescription.stage = ShaderStage::Vertex;
        Shader* vertexShader = shaderLibrary.Load(vertexDescription);

        ShaderDescription pixelDescription{};
        pixelDescription.path = "PresentationResolve.hlsl";
        pixelDescription.entryPoint = "PSMain";
        pixelDescription.stage = ShaderStage::Pixel;
        Shader* pixelShader = shaderLibrary.Load(pixelDescription);

        if(!vertexShader || !pixelShader)
        {
            Log::Error("Failed to load presentation resolve shaders.");
            return false;
        }

        PipelineDescription pipelineDescription{};
        pipelineDescription.vertexShader = vertexShader;
        pipelineDescription.pixelShader = pixelShader;
        pipelineDescription.renderTargets.count = 2;
        pipelineDescription.renderTargets.formats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
        pipelineDescription.renderTargets.formats[1] = DXGI_FORMAT_R8_UNORM;
        pipelineDescription.depthEnabled = true;
        pipelineDescription.depthFormat = DXGI_FORMAT_D32_FLOAT;
        pipelineDescription.depthComparison = D3D12_COMPARISON_FUNC_ALWAYS;
        pipelineDescription.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        pipelineDescription.rootParameters.push_back({RootParameterType::Constants, 0, 9, D3D12_SHADER_VISIBILITY_PIXEL});

        if(!m_pipeline.Initialize(device, pipelineDescription))
        {
            Log::Error("Failed to initialize presentation resolve pipeline.");
            return false;
        }

#if PATH_TRACE_SHARC_SPATIAL_DIAGNOSTIC != 0
        pixelDescription.entryPoint = "PSSharcDiagnostic";
        pipelineDescription.pixelShader = shaderLibrary.Load(pixelDescription);
        if(!pipelineDescription.pixelShader || !m_sharcDiagnosticPipeline.Initialize(device, pipelineDescription))
        {
            Log::Error("Failed to initialize SHARC diagnostic presentation resolve.");
            Shutdown();
            return false;
        }
#endif

        return true;
    }

    // ExecuteDepth's pipeline. Editor only: PSDepth is not among the packaged shaders.
    bool InitializeDepth(ID3D12Device* device, ShaderLibrary& shaderLibrary)
    {
        if(m_depthPipeline.IsInitialized())
        {
            return true;
        }

        ShaderDescription vertexDescription{};
        vertexDescription.path = "PresentationResolve.hlsl";
        vertexDescription.entryPoint = "VSMain";
        vertexDescription.stage = ShaderStage::Vertex;

        ShaderDescription pixelDescription{};
        pixelDescription.path = "PresentationResolve.hlsl";
        pixelDescription.entryPoint = "PSDepth";
        pixelDescription.stage = ShaderStage::Pixel;

        PipelineDescription pipelineDescription{};
        pipelineDescription.vertexShader = shaderLibrary.Load(vertexDescription);
        pipelineDescription.pixelShader = shaderLibrary.Load(pixelDescription);
        pipelineDescription.renderTargets.count = 0;
        pipelineDescription.depthEnabled = true;
        pipelineDescription.depthFormat = DXGI_FORMAT_D32_FLOAT;
        pipelineDescription.depthComparison = D3D12_COMPARISON_FUNC_ALWAYS;
        pipelineDescription.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        pipelineDescription.rootParameters.push_back({RootParameterType::Constants, 0, 9, D3D12_SHADER_VISIBILITY_PIXEL});
        pipelineDescription.rootParameters.push_back({RootParameterType::Constants, 1, 3, D3D12_SHADER_VISIBILITY_PIXEL});

        if(!pipelineDescription.vertexShader || !pipelineDescription.pixelShader ||
            !m_depthPipeline.Initialize(device, pipelineDescription))
        {
            Log::Error("Failed to initialize the presentation resolve's depth pipeline.");
            return false;
        }

        return true;
    }

    // The caller sets the output viewport and scissor. Leaves the outputs shader-readable. jitterX/Y: the frame's camera
    // jitter (render pixels, CameraJitterStatus convention; 0 without jitter), which places each render sample.
    void Execute(ID3D12GraphicsCommandList* commandList, RenderTarget& sceneColor, DepthBuffer& sceneDepth,
        RenderTarget& selectionMask, RenderTarget& outputColor, RenderTarget& outputSelectionMask,
        DepthBuffer& outputDepth, float jitterX, float jitterY
#if PATH_TRACE_SHARC_SPATIAL_DIAGNOSTIC != 0
        , bool sharcDiagnostic = false
#endif
        ) const
    {
        constexpr D3D12_RESOURCE_STATES shaderRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        sceneColor.Transition(commandList, shaderRead);
        sceneDepth.Transition(commandList, shaderRead);
        selectionMask.Transition(commandList, shaderRead);
        outputColor.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
        outputSelectionMask.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
        outputDepth.Transition(commandList, D3D12_RESOURCE_STATE_DEPTH_WRITE);

        const D3D12_CPU_DESCRIPTOR_HANDLE targets[] = {outputColor.GetRTV(), outputSelectionMask.GetRTV()};
        const D3D12_CPU_DESCRIPTOR_HANDLE depth = outputDepth.GetDSV();
        commandList->OMSetRenderTargets(2, targets, FALSE, &depth);
#if PATH_TRACE_SHARC_SPATIAL_DIAGNOSTIC != 0
        if(sharcDiagnostic)
        {
            m_sharcDiagnosticPipeline.Bind(commandList);
        }
        else
#endif
        m_pipeline.Bind(commandList);

        std::uint32_t constants[9] = {sceneColor.GetSRVIndex(), sceneDepth.GetSRVIndex(), selectionMask.GetSRVIndex(),
            sceneColor.GetWidth(), sceneColor.GetHeight(), outputColor.GetWidth(), outputColor.GetHeight(), 0u, 0u};
        std::memcpy(&constants[7], &jitterX, sizeof(float));
        std::memcpy(&constants[8], &jitterY, sizeof(float));
        commandList->SetGraphicsRoot32BitConstants(0, 9, constants, 0);
        commandList->DrawInstanced(3, 1, 0, 0);

        outputColor.Transition(commandList, shaderRead);
        outputSelectionMask.Transition(commandList, shaderRead);
        outputDepth.Transition(commandList, shaderRead);
    }

    // The depth alone, for the Editor overlays, after InitializeDepth. The caller sets the output viewport and scissor.
    // history: an R32G32_FLOAT unordered-access target of the output extent, kept between frames; historyValid and
    // allowedMisses as PresentationResolve.hlsl's OverlayHistoryConstants.
    void ExecuteDepth(ID3D12GraphicsCommandList* commandList, DepthBuffer& sceneDepth, std::uint32_t sceneWidth,
        std::uint32_t sceneHeight, DepthBuffer& outputDepth, std::uint32_t outputWidth, std::uint32_t outputHeight,
        float jitterX, float jitterY, RenderTarget& history, bool historyValid, std::uint32_t allowedMisses) const
    {
        sceneDepth.Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        outputDepth.Transition(commandList, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        history.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        // The previous frame wrote it.
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barrier.UAV.pResource = history.GetResource();
        commandList->ResourceBarrier(1, &barrier);
        const D3D12_CPU_DESCRIPTOR_HANDLE depth = outputDepth.GetDSV();
        commandList->OMSetRenderTargets(0, nullptr, FALSE, &depth);
        m_depthPipeline.Bind(commandList);

        std::uint32_t constants[9] = {0u, sceneDepth.GetSRVIndex(), 0u, sceneWidth, sceneHeight, outputWidth, outputHeight,
            0u, 0u};
        std::memcpy(&constants[7], &jitterX, sizeof(float));
        std::memcpy(&constants[8], &jitterY, sizeof(float));
        commandList->SetGraphicsRoot32BitConstants(0, 9, constants, 0);
        const std::uint32_t historyConstants[3] = {history.GetUAVIndex(), historyValid ? 1u : 0u, allowedMisses};
        commandList->SetGraphicsRoot32BitConstants(1, 3, historyConstants, 0);
        commandList->DrawInstanced(3, 1, 0, 0);
    }

    void Shutdown()
    {
        m_pipeline.Shutdown();
        m_depthPipeline.Shutdown();
#if PATH_TRACE_SHARC_SPATIAL_DIAGNOSTIC != 0
        m_sharcDiagnosticPipeline.Shutdown();
#endif
    }

private:
    Pipeline m_pipeline;
    Pipeline m_depthPipeline;
#if PATH_TRACE_SHARC_SPATIAL_DIAGNOSTIC != 0
    Pipeline m_sharcDiagnosticPipeline;
#endif
};
