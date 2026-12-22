#pragma once

#include "SceneDepth.h"
#include "Renderer/VertexLayout.h"
#include "Renderer/Shader/Shader.h"
#include "PipelineDescription.h"
#include "PipelineRegistry.h"

#include <d3d12.h>
#include <array>
#include <cstdint>
#include <memory>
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
    // In place of the vertex shader and layout.
    const Shader* amplificationShader = nullptr;
    const Shader* meshShader = nullptr;

    const VertexLayout* vertexLayout = nullptr;

    PipelineRenderTargets renderTargets{};

    StaticSamplerDescription sampler{};

    std::vector<D3D12_STATIC_SAMPLER_DESC> additionalSamplers;

    std::vector<RootParameterDescription> rootParameters;

    D3D12_PRIMITIVE_TOPOLOGY_TYPE topologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    bool depthEnabled = false;

    DXGI_FORMAT depthFormat = DXGI_FORMAT_UNKNOWN;

    // Scene cameras; a pipeline that draws with an ordinary projection (shadow maps, the material preview) sets its own.
    D3D12_COMPARISON_FUNC depthComparison = SceneDepth::Nearer;

    D3D12_DEPTH_WRITE_MASK depthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;

    // Straight-alpha "over" blending of color; destination alpha is preserved. Off by default so
    // existing pipelines keep their opaque writes.
    bool alphaBlend = false;

    // destination * source alpha + source color (ONE, SRC_ALPHA); destination alpha is preserved. The shader writes the light to
    // add and, in alpha, the transmittance of what is already drawn (the camera clouds' composite). Takes precedence over alphaBlend.
    bool transmittanceBlend = false;

    // Forward transparency F1: dual-source blending on render target 0, destination * SV_Target1 + SV_Target0 (ONE,
    // SRC1_COLOR): the shader writes the premultiplied light to add and the RGB transmittance of what is already drawn.
    // Destination alpha is preserved. Takes precedence over the two above.
    bool dualSourceBlend = false;

    // Forward transparency F2: render target 0 gets source + destination * (1 - source) per channel (ONE, INV_SRC_COLOR), so a
    // shader that writes a layer's opacity accumulates 1 - (product of transmittances); destination alpha is preserved. Target 1
    // blends straight-alpha "over"; target 2 accumulates alpha only (a + a' (1 - a), RGB write-masked). Independent blending.
    // Takes precedence over the three above.
    bool opacityBlend = false;

    // Forward transparency F3: min(source, destination) on every target (BlendOp MIN; the front-layer depth). Takes precedence over
    // the four above.
    bool minBlend = false;

    // Masked materials: D3D12_CULL_MODE_NONE draws both faces (two-sided materials).
    D3D12_CULL_MODE cullMode = D3D12_CULL_MODE_BACK;

    // Editor view modes: Wireframe draws triangle edges only; the hidden-line depth prepass pushes its depth back by the
    // bias so the lines drawn on the same triangles pass LESS_EQUAL.
    D3D12_FILL_MODE fillMode = D3D12_FILL_MODE_SOLID;
    int depthBias = 0;
    float depthBiasClamp = 0.0f;
    float slopeScaledDepthBias = 0.0f;

    // Also creates the counterclockwise-front variant that Bind selects for mirrored (negative-determinant)
    // object transforms. Only pipelines that draw scene objects need it.
    bool mirroredWindingVariant = false;

    // F-08 HDR display output: also creates the variant whose render target 0 has this format (R16G16B16A16_FLOAT for passes that
    // draw on the display image, R8G8B8A8_UNORM in SDR and FP16 in HDR). Bind selects it by the target's format.
    DXGI_FORMAT renderTarget0Variant = DXGI_FORMAT_UNKNOWN;

    // Decal phase P0: per-target write masks (D3D12_COLOR_WRITE_ENABLE bits); 0 keeps the target's default (all channels). A pass
    // that rewrites part of a target (the decal write-back keeps the surface target's material row) masks the rest. Applied after
    // the blend modes above.
    std::uint8_t renderTargetWriteMasks[8] = {};
};

class Pipeline
{
    public:
    // p2b: registered with PipelineRegistry while it exists.
    Pipeline()
    {
        PipelineRegistry::Register(this);
    }

    ~Pipeline()
    {
        PipelineRegistry::Unregister(this);
    }

    Pipeline(const Pipeline&) = delete;
    Pipeline& operator=(const Pipeline&) = delete;

    bool Initialize(
        ID3D12Device* device,
        const PipelineDescription& description);
    void Swap(Pipeline& other) noexcept;
    void Shutdown();
    // mirroredWinding selects the counterclockwise-front variant when the pipeline has one; renderTarget0Format (F-08) selects the
    // render-target-format variant when it is that variant's format.
    void Bind(ID3D12GraphicsCommandList* commandList, bool mirroredWinding = false,
        DXGI_FORMAT renderTarget0Format = DXGI_FORMAT_UNKNOWN) const;

    ID3D12RootSignature* GetRootSignature() const;
    bool IsInitialized() const noexcept { return m_rootSignature && m_pipelineState; }

    // Optimization sweep t1-05: what a command list last had bound through BindTracked. A loop that binds per draw skips the
    // SetPipelineState / SetGraphicsRootSignature calls that repeat the bound state (each costs driver time; at 8,192 selected
    // objects they were most of the frame). Reset it whenever anything else may have bound on the list.
    struct BindCache
    {
        ID3D12GraphicsCommandList* commandList = nullptr;
        ID3D12PipelineState* pipelineState = nullptr;
        ID3D12RootSignature* rootSignature = nullptr;
    };
    // Bind, minus the calls that repeat what `cache` says is bound (a new root signature resets the root arguments, so the
    // caller sets them after every call either way).
    void BindTracked(ID3D12GraphicsCommandList* commandList, bool mirroredWinding, BindCache& cache) const;

    // p2b: builds the pipeline again from its last Initialize's description, its shaders found again in `library` by key,
    // and swaps the new objects in (PipelineRegistry::RebuildAll).
    PipelineRegistry::RebuildResult Rebuild(ID3D12Device* device, ShaderLibrary& library, std::string& problem);

    private:
    // p2b: the last successful Initialize's description, its vertex layout and its shaders' library keys.
    struct RebuildInfo
    {
        PipelineDescription description;
        bool hasVertexLayout = false;
        VertexLayout vertexLayout;
        PipelineRegistry::ShaderKey vertexShader;
        PipelineRegistry::ShaderKey pixelShader;
        PipelineRegistry::ShaderKey amplificationShader;
        PipelineRegistry::ShaderKey meshShader;
    };
    std::shared_ptr<const RebuildInfo> m_rebuild;

    ID3D12RootSignature* m_rootSignature = nullptr;

    ID3D12PipelineState* m_pipelineState = nullptr;

    ID3D12PipelineState* m_mirroredPipelineState = nullptr;

    // F-08: the render-target-format variant (and its mirrored form).
    DXGI_FORMAT m_variantFormat = DXGI_FORMAT_UNKNOWN;
    ID3D12PipelineState* m_variantPipelineState = nullptr;
    ID3D12PipelineState* m_mirroredVariantPipelineState = nullptr;

    ID3D12PipelineState* Select(bool mirroredWinding, DXGI_FORMAT renderTarget0Format) const;
};
