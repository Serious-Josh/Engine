#pragma once

#include "Renderer/ComputePipeline.h"
#include "Renderer/RenderTarget.h"
#include "Scene/PostProcessSettings.h"

#include <d3d12.h>

#include <cstdint>

class DepthBuffer;
class DescriptorHeap;
class ShaderLibrary;
class UploadBuffer;

// Post processing PP4: depth of field (PostDepthOfField.hlsl; design §8, D1, D2). Owned by PostProcessing, which runs it before
// motion blur and the exposure meter. Its targets exist only while depth of field runs:
//   coc       R16F output extent (signed radius), tiles and dilated RG16F per 16x16 tile,
//   half      RGBA16F color, RG16F radii, RGBA16F far and near fields at half the output extent,
//   output    the result (the color's format), focus R32F 1x1 (autofocus distance, kept between frames).
class DepthOfField
{
public:
    struct Inputs
    {
        float verticalFov = 1.0f;
        float fNumber = 4.0f;
        float nearPlane = 0.1f;
        float farPlane = 1000.0f;
        // A changed count (a camera cut) makes autofocus jump to the probe.
        std::uint64_t cameraCutCount = 0;
        float deltaSeconds = 0.0f;
        std::uint32_t ringCount = 4;
    };

    void Initialize(ID3D12Device* device, ShaderLibrary& shaderLibrary, DescriptorHeap& rtvHeap, DescriptorHeap& resourceHeap);
    void Release();
    void Shutdown();

    // Blurs `color` by the lens into the output; returns it (nullptr when depth of field cannot run: the frame continues sharp).
    RenderTarget* Record(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer, RenderTarget& color, DepthBuffer& depth,
        const CameraLens& lens, const Inputs& inputs);

    static constexpr unsigned int Tile = 16;

private:
    bool EnsurePipelines();
    bool EnsureTargets(const RenderTarget& color);

    ID3D12Device* m_device = nullptr;
    ShaderLibrary* m_shaderLibrary = nullptr;
    DescriptorHeap* m_rtvHeap = nullptr;
    DescriptorHeap* m_resourceHeap = nullptr;
    bool m_pipelinesTried = false;
    bool m_pipelinesReady = false;
    ComputePipeline m_focusPipeline;
    ComputePipeline m_cocPipeline;
    ComputePipeline m_dilatePipeline;
    ComputePipeline m_downsamplePipeline;
    ComputePipeline m_gatherPipeline;
    ComputePipeline m_compositePipeline;
    RenderTarget m_coc;
    RenderTarget m_tiles;
    RenderTarget m_dilated;
    RenderTarget m_halfColor;
    RenderTarget m_halfCoc;
    RenderTarget m_far;
    RenderTarget m_near;
    RenderTarget m_output;
    RenderTarget m_focus;
    unsigned int m_width = 0;
    unsigned int m_height = 0;
    DXGI_FORMAT m_format = DXGI_FORMAT_UNKNOWN;
    // Autofocus: the focus texture holds an eased distance when the last frame ran autofocus with the same camera cut.
    bool m_focusValid = false;
    std::uint64_t m_focusCut = 0;
};
