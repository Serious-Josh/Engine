#pragma once

#include "Renderer/Pipeline.h"
#include "Renderer/Shader/ShaderLibrary.h"

#include <d3d12.h>

#include <cstdint>

// F-08 HDR output with DLSS Frame Generation (FrameGenerationHdr.hlsl): DLSS-G clamps FP16 color to [0, 1], so while HDR runs its
// color buffers are HDR10 PQ (R10G10B10A2_UNORM). Encode turns the display image into PQ for DLSS-G; Decode turns the generated
// PQ image back into a display image (R16G16B16A16_FLOAT). SDR never runs this pass.
class FrameGenerationHdrPass
{
    public:
    static constexpr unsigned int ConstantCount = 3;
    static constexpr DXGI_FORMAT EncodedFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
    static constexpr DXGI_FORMAT DecodedFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;

    enum class Mode : std::uint32_t
    {
        Encode = 0,
        Decode = 1
    };

    bool Initialize(ID3D12Device* device, ShaderLibrary& shaderLibrary)
    {
        if(m_pipeline.IsInitialized())
        {
            return true;
        }

        PipelineDescription description;
        description.vertexShader = shaderLibrary.Load({"FrameGenerationHdr.hlsl", "VSMain", ShaderStage::Vertex});
        description.pixelShader = shaderLibrary.Load({"FrameGenerationHdr.hlsl", "PSMain", ShaderStage::Pixel});
        description.renderTargets.count = 1;
        description.renderTargets.formats[0] = EncodedFormat;
        description.renderTarget0Variant = DecodedFormat;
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

    // sourceSrvIndex: readable by the pixel shader, the target's extent. The target is in RENDER_TARGET (EncodedFormat for
    // Encode, DecodedFormat for Decode); the caller has set the resource descriptor heap. Sets its own viewport and scissor.
    void Execute(ID3D12GraphicsCommandList* commandList, Mode mode, std::uint32_t sourceSrvIndex,
        D3D12_CPU_DESCRIPTOR_HANDLE target, std::uint32_t width, std::uint32_t height, float uiWhiteNits) const
    {
        const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
        const D3D12_RECT scissor{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
        commandList->RSSetViewports(1, &viewport);
        commandList->RSSetScissorRects(1, &scissor);
        commandList->OMSetRenderTargets(1, &target, FALSE, nullptr);
        m_pipeline.Bind(commandList, false, mode == Mode::Encode ? EncodedFormat : DecodedFormat);
        commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        struct
        {
            std::uint32_t sourceIndex;
            std::uint32_t mode;
            float uiWhiteNits;
        } constants{sourceSrvIndex, static_cast<std::uint32_t>(mode), uiWhiteNits};
        static_assert(sizeof(constants) == ConstantCount * sizeof(std::uint32_t), "FrameGenerationHdr.hlsl's constants");

        commandList->SetGraphicsRoot32BitConstants(0, ConstantCount, &constants, 0);
        commandList->DrawInstanced(3, 1, 0, 0);
    }

    private:
    Pipeline m_pipeline;
};
