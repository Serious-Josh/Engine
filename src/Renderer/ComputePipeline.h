#pragma once

#include "Renderer/Shader/Shader.h"
#include "PipelineDescription.h"
#include "PipelineRegistry.h"

#include <memory>

#include <d3d12.h>
#include <vector>

struct ComputePipelineDescription
{
    const Shader* computeShader = nullptr;

    std::vector<RootParameterDescription> rootParameters;

    std::vector<D3D12_STATIC_SAMPLER_DESC> staticSamplers;

    // Layered prep (F3): create through the persistent pipeline cache (PipelineStateCache), so a pipeline seen before on
    // this adapter and driver skips the driver's compile, whichever executable compiled it first.
    bool persistentCache = false;
};

// PSR.2 Stage 3B: Triangle.hlsl's material sampler (Pipeline's default trilinear clamp) at register s<shaderRegister>, for
// the denoisers' PSR variants (the mirror's textures, PsrDenoise.hlsli).
inline D3D12_STATIC_SAMPLER_DESC PsrDenoiseMirrorSampler(UINT shaderRegister)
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
    sampler.ShaderRegister = shaderRegister;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    return sampler;
}

// The path tracer's material sampler (RayTracingPipeline: trilinear wrap) at register s<shaderRegister>.
inline D3D12_STATIC_SAMPLER_DESC PathTraceMaterialSampler(UINT shaderRegister)
{
    D3D12_STATIC_SAMPLER_DESC sampler = PsrDenoiseMirrorSampler(shaderRegister);
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
    return sampler;
}

class ComputePipeline
{
    public:
    // p2b: registered with PipelineRegistry while it exists.
    ComputePipeline()
    {
        PipelineRegistry::Register(this);
    }

    ~ComputePipeline()
    {
        PipelineRegistry::Unregister(this);
    }

    ComputePipeline(const ComputePipeline&) = delete;
    ComputePipeline& operator=(const ComputePipeline&) = delete;

    bool Initialize(
        ID3D12Device* device,
        const ComputePipelineDescription& description);
    // Shares immutable device objects; caller keeps the source alive through all submitted uses.
    void CopyFrom(const ComputePipeline& source);
    void Shutdown();

    void Bind(ID3D12GraphicsCommandList* commandList) const;

    ID3D12RootSignature* GetRootSignature() const;

    // Layered prep (F3): whether the last Initialize took the pipeline from the persistent cache (no driver compile).
    bool WasCreatedFromCache() const
    {
        return m_createdFromCache;
    }

    // p2b: builds the pipeline again from its last Initialize's description, its shader found again in `library` by key
    // (PipelineRegistry::RebuildAll). A CopyFrom copy rebuilds from its source's description.
    PipelineRegistry::RebuildResult Rebuild(ID3D12Device* device, ShaderLibrary& library, std::string& problem);

    private:
    struct RebuildInfo
    {
        ComputePipelineDescription description;
        PipelineRegistry::ShaderKey computeShader;
    };
    std::shared_ptr<const RebuildInfo> m_rebuild;
    bool m_createdFromCache = false;

    ID3D12RootSignature* m_rootSignature = nullptr;

    ID3D12PipelineState* m_pipelineState = nullptr;
};
