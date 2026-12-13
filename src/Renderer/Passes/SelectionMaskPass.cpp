#include "SelectionMaskPass.h"
#include "Debug/MemoryRegistry.h"

#include "Core/Log.h"
#include <cassert>

#include "Renderer/Shader/ShaderLibrary.h"

bool SelectionMaskPass::Initialize(
    ID3D12Device* device,
    ShaderLibrary& shaderLibrary,
    const VertexLayout& vertexLayout)
{
    if (IsInitialized() || !device)
    {
        return false;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::Editor);

    std::vector<LayoutAttribute> layout;

    for (const auto& attribute : vertexLayout.GetAttributes())
    {
        if (!attribute.semantic)
        {
            return false;
        }

        layout.push_back({attribute.semantic, attribute.semanticIndex, attribute.type, attribute.offset});
    }

    ShaderDescription vertexDescription{};
    vertexDescription.path = "SelectionMask.hlsl";
    vertexDescription.entryPoint = "VSMain";
    vertexDescription.stage = ShaderStage::Vertex;

    Shader* vertexShader = shaderLibrary.Load(vertexDescription);

    if (!vertexShader)
    {
        Log::Error("Failed to load selection mask vertex shader.");
        return false;
    }

    ShaderDescription pixelDescription{};

    pixelDescription.path = "SelectionMask.hlsl";
    pixelDescription.entryPoint = "PSMain";
    pixelDescription.stage = ShaderStage::Pixel;

    Shader* pixelShader = shaderLibrary.Load(pixelDescription);

    if (!pixelShader)
    {
        Log::Error("Failed to load selection mask pixel shader.");
        return false;
    }

    PipelineDescription description{};

    description.vertexShader = vertexShader;
    description.pixelShader = pixelShader;
    description.vertexLayout = &vertexLayout;

    description.renderTargets.count = 1;
    description.renderTargets.formats[0] = DXGI_FORMAT_R8_UNORM;

    description.depthEnabled = true;
    description.mirroredWindingVariant = true;
    description.depthFormat = DXGI_FORMAT_D32_FLOAT;
    description.depthComparison = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    description.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;

    RootParameterDescription cameraParameter{};
    cameraParameter.type = RootParameterType::ConstantBuffer;
    cameraParameter.shaderRegister = 1;
    cameraParameter.visibility = D3D12_SHADER_VISIBILITY_VERTEX;
    description.rootParameters.push_back(cameraParameter);

    RootParameterDescription objectParameter{};
    objectParameter.type = RootParameterType::ConstantBuffer;
    objectParameter.shaderRegister = 2;
    objectParameter.visibility = D3D12_SHADER_VISIBILITY_VERTEX;
    description.rootParameters.push_back(objectParameter);

    if (!m_pipeline.Initialize(device, description))
    {
        Log::Error("Failed to initialize selection mask pipeline.");
        return false;
    }

    // The overlay depth prepass variant: nearest surface wins and is written.
    description.depthComparison = D3D12_COMPARISON_FUNC_LESS;
    description.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;

    if (!m_depthPrepassPipeline.Initialize(device, description))
    {
        Log::Error("Failed to initialize the Editor overlay depth prepass pipeline.");
        m_pipeline.Shutdown();
        return false;
    }

    // Haze depth step 1: the depth-only variant (no mask target) for the packaged prepass. Not fatal: without it the packaged
    // prepass writes its mask target as the Editor's does.
    Shader* depthOnlyShader = shaderLibrary.Load({"SelectionMask.hlsl", "PSDepthOnly", ShaderStage::Pixel});

    if(depthOnlyShader)
    {
        description.pixelShader = depthOnlyShader;
        description.renderTargets.count = 0;
        description.renderTargets.formats[0] = DXGI_FORMAT_UNKNOWN;

        if(!m_depthOnlyPipeline.Initialize(device, description))
        {
            Log::Warning("The packaged overlay depth-only pipeline failed to build; the mask-writing prepass is used.");
        }
    }

    m_layout.swap(layout);
    m_stride = vertexLayout.GetStride();
    InitializeVariants(device, shaderLibrary, vertexLayout);
    return true;
}

// Not fatal: a missing variant draws its slots with the base pipeline (holes outlined as solid).
void SelectionMaskPass::InitializeVariants(ID3D12Device* device, ShaderLibrary& shaderLibrary,
    const VertexLayout& vertexLayout)
{
    for(unsigned int variant = 1u; variant < VariantCount; ++variant)
    {
        const bool masked = (variant & VariantMasked) != 0u;
        Shader* vertexShader = shaderLibrary.Load({"SelectionMask.hlsl", masked ? "VSMainMasked" : "VSMain",
            ShaderStage::Vertex});
        Shader* pixelShader = shaderLibrary.Load({"SelectionMask.hlsl", masked ? "PSMainMasked" : "PSMain",
            ShaderStage::Pixel});

        if(!vertexShader || !pixelShader)
        {
            Log::Warning("Selection mask variant " + std::to_string(variant) + " shaders are unavailable.");
            continue;
        }

        PipelineDescription description{};
        description.vertexShader = vertexShader;
        description.pixelShader = pixelShader;
        description.vertexLayout = &vertexLayout;
        description.renderTargets.count = 1;
        description.renderTargets.formats[0] = DXGI_FORMAT_R8_UNORM;
        description.depthEnabled = true;
        description.mirroredWindingVariant = true;
        description.depthFormat = DXGI_FORMAT_D32_FLOAT;
        description.depthComparison = D3D12_COMPARISON_FUNC_LESS_EQUAL;
        description.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        description.cullMode = (variant & VariantTwoSided) != 0u ? D3D12_CULL_MODE_NONE : D3D12_CULL_MODE_BACK;
        description.rootParameters.push_back({RootParameterType::ConstantBuffer, 1, 0, D3D12_SHADER_VISIBILITY_VERTEX});
        description.rootParameters.push_back({RootParameterType::ConstantBuffer, 2, 0, D3D12_SHADER_VISIBILITY_VERTEX});

        if(masked)
        {
            description.rootParameters.push_back({RootParameterType::Constants, 0, 2, D3D12_SHADER_VISIBILITY_PIXEL});
            // The G-buffer's material sampler (wrap, anisotropic): masked UVs tile, and the default clamp sampler read
            // the opacity texture's edge texels beyond the first tile, so the selection outline and the overlay depth
            // (Editor overlays and haze) treated most of a tiled fence as solid.
            description.sampler = MaterialSamplerDescription();
        }

        const bool maskBuilt = m_variantPipelines[variant].Initialize(device, description);
        description.depthComparison = D3D12_COMPARISON_FUNC_LESS;
        description.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        const bool prepassBuilt = m_variantDepthPrepassPipelines[variant].Initialize(device, description);

        if(!maskBuilt || !prepassBuilt)
        {
            m_variantPipelines[variant].Shutdown();
            m_variantDepthPrepassPipelines[variant].Shutdown();
            Log::Warning("Selection mask variant " + std::to_string(variant) + " pipelines failed to build.");
            continue;
        }

        // Haze depth step 1: the depth-only prepass variant (optional, as the base one).
        Shader* depthOnlyShader = shaderLibrary.Load({"SelectionMask.hlsl", masked ? "PSDepthOnlyMasked" : "PSDepthOnly",
            ShaderStage::Pixel});

        if(depthOnlyShader)
        {
            description.pixelShader = depthOnlyShader;
            description.renderTargets.count = 0;
            description.renderTargets.formats[0] = DXGI_FORMAT_UNKNOWN;
            m_variantDepthOnlyPipelines[variant].Initialize(device, description);
        }
    }
}

bool SelectionMaskPass::HasVariant(unsigned int variant) const noexcept
{
    return variant > 0u && variant < VariantCount && m_variantPipelines[variant].IsInitialized();
}

void SelectionMaskPass::BindVariant(ID3D12GraphicsCommandList* commandList, unsigned int variant, bool depthPrepass,
    bool mirroredWinding, bool depthOnly) const
{
    (depthPrepass ? DepthPrepassPipeline(variant, depthOnly) : m_variantPipelines[variant]).BindTracked(commandList,
        mirroredWinding, m_bound);
}

const Pipeline& SelectionMaskPass::DepthPrepassPipeline(unsigned int variant, bool depthOnly) const noexcept
{
    const Pipeline& depthOnlyPipeline = variant == 0u ? m_depthOnlyPipeline : m_variantDepthOnlyPipelines[variant];

    if(depthOnly && depthOnlyPipeline.IsInitialized())
    {
        return depthOnlyPipeline;
    }

    return variant == 0u ? m_depthPrepassPipeline : m_variantDepthPrepassPipelines[variant];
}

bool SelectionMaskPass::HasDepthOnly() const noexcept
{
    if(!m_depthOnlyPipeline.IsInitialized())
    {
        return false;
    }

    // Every variant that exists needs its depth-only twin, or the caller binds a mask target for the whole prepass.
    for(unsigned int variant = 1u; variant < VariantCount; ++variant)
    {
        if(m_variantPipelines[variant].IsInitialized() && !m_variantDepthOnlyPipelines[variant].IsInitialized())
        {
            return false;
        }
    }

    return true;
}

void SelectionMaskPass::Bind(ID3D12GraphicsCommandList* commandList, bool mirroredWinding) const
{
    m_pipeline.BindTracked(commandList, mirroredWinding, m_bound);
}

void SelectionMaskPass::BindDepthPrepass(ID3D12GraphicsCommandList* commandList, bool mirroredWinding, bool depthOnly) const
{
    DepthPrepassPipeline(0u, depthOnly).BindTracked(commandList, mirroredWinding, m_bound);
}

void SelectionMaskPass::Shutdown()
{
    m_pipeline.Shutdown();
    m_depthPrepassPipeline.Shutdown();
    m_depthOnlyPipeline.Shutdown();

    for(unsigned int variant = 0; variant < VariantCount; ++variant)
    {
        m_variantPipelines[variant].Shutdown();
        m_variantDepthPrepassPipelines[variant].Shutdown();
        m_variantDepthOnlyPipelines[variant].Shutdown();
    }

    m_layout.clear();
    m_stride = 0;
}

bool SelectionMaskPass::IsCompatible(const VertexLayout& layout) const noexcept
{
    if (!IsInitialized() || m_stride != layout.GetStride() || m_layout.size() != layout.GetAttributes().size())
    {
        return false;
    }

    for (size_t i = 0; i < m_layout.size(); ++i)
    {
        const auto& expected = m_layout[i];
        const auto& actual = layout.GetAttributes()[i];

        if (!actual.semantic || expected.semantic != actual.semantic || expected.index != actual.semanticIndex ||
            expected.type != actual.type || expected.offset != actual.offset)
        {
            return false;
        }
    }

    return true;
}

void SelectionMaskPass::AdoptPrepared(SelectionMaskPass& candidate) noexcept
{
    assert(!IsInitialized() && candidate.IsInitialized());
    m_pipeline.Swap(candidate.m_pipeline);
    m_depthPrepassPipeline.Swap(candidate.m_depthPrepassPipeline);
    m_depthOnlyPipeline.Swap(candidate.m_depthOnlyPipeline);

    for(unsigned int variant = 0; variant < VariantCount; ++variant)
    {
        m_variantPipelines[variant].Swap(candidate.m_variantPipelines[variant]);
        m_variantDepthPrepassPipelines[variant].Swap(candidate.m_variantDepthPrepassPipelines[variant]);
        m_variantDepthOnlyPipelines[variant].Swap(candidate.m_variantDepthOnlyPipelines[variant]);
    }

    m_layout.swap(candidate.m_layout);
    std::swap(m_stride, candidate.m_stride);
}
