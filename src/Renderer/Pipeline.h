#pragma once

#include "Renderer/VertexLayout.h"
#include "Renderer/Shader/Shader.h"
#include "PipelineDescription.h"

#include <d3d12.h>
#include <array>
#include <vector>

struct PipelineRenderTargets
{
    std::array<DXGI_FORMAT, 8> formats{};
    unsigned int count = 0;
};

struct StaticSamplerDescription
{
    D3D12_FILTER filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;

    D3D12_TEXTURE_ADDRESS_MODE addressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    D3D12_TEXTURE_ADDRESS_MODE addressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    D3D12_TEXTURE_ADDRESS_MODE addressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;

    unsigned int shaderRegister = 0;

    D3D12_SHADER_VISIBILITY visibility = D3D12_SHADER_VISIBILITY_PIXEL;

    // Used only with an anisotropic filter.
    unsigned int maxAnisotropy = 1;
};

// The G-buffer's material sampler (Triangle.hlsl s0): tiled UVs wrap, as the ray tracers' material sampler does
// (RayTracingPipeline.cpp), and 16x anisotropic filtering keeps texture detail along surfaces seen at grazing angles
// (trilinear filtering blurs it along the view direction).
inline StaticSamplerDescription MaterialSamplerDescription()
{
    StaticSamplerDescription sampler{};
    sampler.filter = D3D12_FILTER_ANISOTROPIC;
    sampler.addressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    sampler.addressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    sampler.addressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    sampler.maxAnisotropy = 16;
    return sampler;
}

struct PipelineDescription
{
    const Shader* vertexShader = nullptr;
    const Shader* pixelShader = nullptr;

    const VertexLayout* vertexLayout = nullptr;

    PipelineRenderTargets renderTargets{};

    StaticSamplerDescription sampler{};

    std::vector<D3D12_STATIC_SAMPLER_DESC> additionalSamplers;

    std::vector<RootParameterDescription> rootParameters;

    D3D12_PRIMITIVE_TOPOLOGY_TYPE topologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    bool depthEnabled = false;

    DXGI_FORMAT depthFormat = DXGI_FORMAT_UNKNOWN;

    D3D12_COMPARISON_FUNC depthComparison = D3D12_COMPARISON_FUNC_LESS;

    D3D12_DEPTH_WRITE_MASK depthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;

    // Straight-alpha "over" blending of color; destination alpha is preserved. Off by default so
    // existing pipelines keep their opaque writes.
    bool alphaBlend = false;

    // destination * source alpha + source color (ONE, SRC_ALPHA); destination alpha is preserved. The shader writes the light to
    // add and, in alpha, the transmittance of what is already drawn (the camera clouds' composite). Takes precedence over alphaBlend.
    bool transmittanceBlend = false;

    // Masked materials: D3D12_CULL_MODE_NONE draws both faces (two-sided materials).
    D3D12_CULL_MODE cullMode = D3D12_CULL_MODE_BACK;

    // Also creates the counterclockwise-front variant that Bind selects for mirrored (negative-determinant)
    // object transforms. Only pipelines that draw scene objects need it.
    bool mirroredWindingVariant = false;
};

class Pipeline
{
    public:
    Pipeline() = default;

    Pipeline(const Pipeline&) = delete;
    Pipeline& operator=(const Pipeline&) = delete;

    bool Initialize(
        ID3D12Device* device,
        const PipelineDescription& description);
    void Swap(Pipeline& other) noexcept;
    void Shutdown();
    // mirroredWinding selects the counterclockwise-front variant when the pipeline has one.
    void Bind(ID3D12GraphicsCommandList* commandList, bool mirroredWinding = false) const;

    ID3D12RootSignature* GetRootSignature() const;
    bool IsInitialized() const noexcept { return m_rootSignature && m_pipelineState; }

    private:
    ID3D12RootSignature* m_rootSignature = nullptr;

    ID3D12PipelineState* m_pipelineState = nullptr;

    ID3D12PipelineState* m_mirroredPipelineState = nullptr;
};
