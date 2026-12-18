#pragma once

#include "Renderer/GBuffer.h"
#include "Renderer/Pipeline.h"
#include "Renderer/RenderTarget.h"
#include "Renderer/Shader/ShaderLibrary.h"

#include <cstdint>

// Debug panel "Colour levels of detail": tints the finished Editor image by the level each object is drawn at. Header-only,
// like EditorGridPass.
class EditorMeshLevelPass
{
public:
    bool Initialize(ID3D12Device* device, ShaderLibrary& shaderLibrary)
    {
        if(m_pipeline.IsInitialized())
        {
            return true;
        }

        PipelineDescription description;
        description.vertexShader = shaderLibrary.Load({"EditorMeshLevels.hlsl", "VSMain", ShaderStage::Vertex});
        description.pixelShader = shaderLibrary.Load({"EditorMeshLevels.hlsl", "PSMain", ShaderStage::Pixel});
        description.renderTargets.count = 1;
        description.renderTargets.formats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        // F-08: the display image is FP16 while HDR output runs.
        description.renderTarget0Variant = DXGI_FORMAT_R16G16B16A16_FLOAT;
        description.alphaBlend = true;
        description.rootParameters.push_back({RootParameterType::Constants, 0, 4, D3D12_SHADER_VISIBILITY_PIXEL});
        description.rootParameters.push_back({RootParameterType::ShaderResource, 0, 0, D3D12_SHADER_VISIBILITY_PIXEL});
        return description.vertexShader && description.pixelShader && m_pipeline.Initialize(device, description);
    }

    // Renderer calls this only after its existing GPU-confirmed teardown.
    void Shutdown()
    {
        m_pipeline.Shutdown();
    }

    // slotLevels: one uint per render slot. The caller sets the output viewport and scissor.
    void Execute(ID3D12GraphicsCommandList* commandList, RenderTarget& color, GBuffer& gBuffer,
        D3D12_GPU_VIRTUAL_ADDRESS slotLevels, std::uint32_t slotCount) const
    {
        gBuffer.GetIdentity().Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        const D3D12_CPU_DESCRIPTOR_HANDLE target = color.GetRTV();
        commandList->OMSetRenderTargets(1, &target, FALSE, nullptr);
        m_pipeline.Bind(commandList, false, color.GetFormat());
        commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const std::uint32_t constants[4] = {gBuffer.GetIdentity().GetSRVIndex(), slotCount, color.GetWidth(), color.GetHeight()};
        commandList->SetGraphicsRoot32BitConstants(0, 4, constants, 0);
        commandList->SetGraphicsRootShaderResourceView(1, slotLevels);
        commandList->DrawInstanced(3, 1, 0, 0);
    }

private:
    Pipeline m_pipeline;
};
