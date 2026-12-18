#pragma once

#include "Renderer/Pipeline.h"
#include "Renderer/Shader/ShaderLibrary.h"

#include <d3d12.h>

#include <cstdint>

// F-08 HDR display output: the display image (extended sRGB relative to UI white) into the back buffer or a Frame Generation
// present composite. HDR writes scRGB (FP16); SDR would pass the image through (SDR output never runs this pass: its frames are
// drawn straight into the 8-bit back buffer, as before).
class PresentEncodePass
{
    public:
    static constexpr unsigned int ConstantCount = 5;

    bool Initialize(ID3D12Device* device, ShaderLibrary& shaderLibrary)
    {
        if(m_pipeline.IsInitialized())
        {
            return true;
        }

        PipelineDescription description;
        description.vertexShader = shaderLibrary.Load({"PresentEncode.hlsl", "VSMain", ShaderStage::Vertex});
        description.pixelShader = shaderLibrary.Load({"PresentEncode.hlsl", "PSMain", ShaderStage::Pixel});
        description.renderTargets.count = 1;
        description.renderTargets.formats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        description.renderTarget0Variant = DXGI_FORMAT_R16G16B16A16_FLOAT;
        description.rootParameters.push_back({RootParameterType::Constants, 0, ConstantCount, D3D12_SHADER_VISIBILITY_PIXEL});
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

    // sourceSrvIndex: the display image, readable by the pixel shader. The target is in RENDER_TARGET; the caller has set the
    // resource descriptor heap. Sets its own viewport and scissor.
    void Execute(ID3D12GraphicsCommandList* commandList, std::uint32_t sourceSrvIndex, D3D12_CPU_DESCRIPTOR_HANDLE target,
        DXGI_FORMAT targetFormat, std::uint32_t width, std::uint32_t height, bool hdr, float uiWhiteNits) const
    {
        const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
        const D3D12_RECT scissor{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
        commandList->RSSetViewports(1, &viewport);
        commandList->RSSetScissorRects(1, &scissor);
        commandList->OMSetRenderTargets(1, &target, FALSE, nullptr);
        m_pipeline.Bind(commandList, false, targetFormat);
        commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        struct
        {
            std::uint32_t sourceIndex;
            std::uint32_t mode;
            float scRgbScale;
            std::uint32_t targetWidth;
            std::uint32_t targetHeight;
        } constants{sourceSrvIndex, hdr ? 1u : 0u, uiWhiteNits / 80.0f, width, height};
        static_assert(sizeof(constants) == ConstantCount * sizeof(std::uint32_t), "PresentEncode.hlsl's constants");

        commandList->SetGraphicsRoot32BitConstants(0, ConstantCount, &constants, 0);
        commandList->DrawInstanced(3, 1, 0, 0);
    }

    private:
    Pipeline m_pipeline;
};
