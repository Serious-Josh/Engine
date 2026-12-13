#pragma once

#include "Renderer/Pipeline.h"

class ShaderLibrary;
class VertexLayout;

class SelectionMaskPass
{
    public:
    bool IsCompatible(const VertexLayout& layout) const noexcept;

    bool Initialize(
      ID3D12Device* device,
      ShaderLibrary& shaderLibrary,
      const VertexLayout& vertexLayout);
    void Bind(ID3D12GraphicsCommandList* commandList, bool mirroredWinding = false) const;
    // UPSCALING.3C.4: the same shaders and bindings with depth written (LESS) for the Editor overlay depth prepass; its
    // mask output is cleared by the caller afterwards.
    // Haze depth step 1: depthOnly binds the twin without a colour target (the packaged prepass), when it was built.
    void BindDepthPrepass(ID3D12GraphicsCommandList* commandList, bool mirroredWinding = false, bool depthOnly = false) const;
    // Masked materials: variant bits VariantMasked (alpha test; root parameter 2 takes the material buffer descriptor
    // and material index as two constants) and VariantTwoSided (no culling). Variant 0 is Bind/BindDepthPrepass.
    static constexpr unsigned int VariantMasked = 1u;
    static constexpr unsigned int VariantTwoSided = 2u;
    static constexpr unsigned int VariantCount = 4u;
    // Whether the variant exists (false for 0 and for one that failed to build: callers then use the base pipeline).
    bool HasVariant(unsigned int variant) const noexcept;
    void BindVariant(ID3D12GraphicsCommandList* commandList, unsigned int variant, bool depthPrepass,
        bool mirroredWinding, bool depthOnly = false) const;
    // The pipeline BindDepthPrepass (variant 0) and BindVariant (with depthPrepass) bind.
    const Pipeline& DepthPrepassPipeline(unsigned int variant, bool depthOnly) const noexcept;
    // Whether the depth-only prepass can draw every slot (the base pipeline and every built variant's twin exist).
    bool HasDepthOnly() const noexcept;
    void Shutdown();
    bool IsInitialized() const noexcept { return m_pipeline.IsInitialized(); }
    // Optimization sweep t1-05: the Bind* calls skip what the previous one already bound on the same command list. Call before
    // each run of selection mask draws (anything recorded in between may bind other pipelines).
    void ResetBindCache() const noexcept { m_bound = Pipeline::BindCache{}; }

    private:
    friend class Renderer;
    // Only for an empty active pass, after final validation before recording.
    void AdoptPrepared(SelectionMaskPass& candidate) noexcept;

    struct LayoutAttribute
    {
        std::string semantic;
        unsigned int index;
        VertexAttributeType type;
        unsigned int offset;
    };

    std::vector<LayoutAttribute> m_layout;
    unsigned int m_stride = 0;
    Pipeline m_pipeline;
    Pipeline m_depthPrepassPipeline;
    Pipeline m_variantPipelines[VariantCount];
    Pipeline m_variantDepthPrepassPipelines[VariantCount];
    Pipeline m_depthOnlyPipeline;
    Pipeline m_variantDepthOnlyPipelines[VariantCount];
    mutable Pipeline::BindCache m_bound;

    void InitializeVariants(ID3D12Device* device, ShaderLibrary& shaderLibrary, const VertexLayout& vertexLayout);
};
