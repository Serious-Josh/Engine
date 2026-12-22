#pragma once

#include "Renderer/Pipeline.h"
#include "Renderer/Shader/ShaderLibrary.h"

#include <d3d12.h>

#include <cstdint>

// CS10c follow-up: a color control's swatch with a float color (UiColorSwatch.hlsl), drawn from an ImGui draw callback into the UI
// target while HDR output runs (FP16, extended sRGB relative to UI white). The SDR variant (8-bit back buffer) exists only so a
// callback recorded just before a switch back to SDR still binds a matching pipeline.
class UiSwatchPass
{
    public:
    static constexpr unsigned int ConstantCount = 8;

    bool Initialize(ID3D12Device* device, ShaderLibrary& shaderLibrary)
    {
        if(m_pipeline.IsInitialized())
        {
            return true;
        }

        PipelineDescription description;
        description.vertexShader = shaderLibrary.Load({"UiColorSwatch.hlsl", "VSMain", ShaderStage::Vertex});
        description.pixelShader = shaderLibrary.Load({"UiColorSwatch.hlsl", "PSMain", ShaderStage::Pixel});
        description.renderTargets.count = 1;
        description.renderTargets.formats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
        description.renderTarget0Variant = DXGI_FORMAT_R8G8B8A8_UNORM;
        description.cullMode = D3D12_CULL_MODE_NONE;
        description.rootParameters.push_back({RootParameterType::Constants, 0, ConstantCount, D3D12_SHADER_VISIBILITY_ALL});
        return description.vertexShader && description.pixelShader && m_pipeline.Initialize(device, description);
    }

    void Shutdown()
    {
        m_pipeline.Shutdown();
    }

    bool IsInitialized() const noexcept
    {
        return m_pipeline.IsInitialized();
    }

    // clipRectangle: left, top, right, bottom in clip space. The caller has set the render target, the viewport and the scissor;
    // the pipeline, root signature and topology change (ImGui's own state is reset by the next callback).
    void Draw(ID3D12GraphicsCommandList* commandList, DXGI_FORMAT targetFormat, const float (&clipRectangle)[4],
        const float (&color)[3]) const
    {
        m_pipeline.Bind(commandList, false, targetFormat);
        commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        const float constants[ConstantCount] = {clipRectangle[0], clipRectangle[1], clipRectangle[2], clipRectangle[3], color[0],
            color[1], color[2], 0.0f};
        commandList->SetGraphicsRoot32BitConstants(0, ConstantCount, constants, 0);
        commandList->DrawInstanced(4, 1, 0, 0);
    }

    private:
    Pipeline m_pipeline;
};
