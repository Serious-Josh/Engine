#pragma once

#include "Math/Matrix4.h"
#include "Math/Vector3.h"
#include "Renderer/DepthBuffer.h"
#include "Renderer/Pipeline.h"

#include <array>
#include <cstdint>

class DescriptorHeap;
class ShaderLibrary;
class VertexLayout;

// Ray Tracing mode L2 (R-30, Legacy_Lighting_Assessment.md §6.1): cascaded shadow maps for the sun, the Metro Exodus
// Enhanced recipe's default sun shadows (the ray-traced sun shadow stays as the High option). The caster pipelines are
// SelectionMask.hlsl's depth-only entry points with a depth bias; one D32 map per cascade. The maps are sampled by the Ray
// Tracing sun shadow pass in place of its traced ray (RayTracedShadow.hlsl), which keeps its relief self-shadowing,
// translucency handling, temporal accumulation and denoiser.
class DirectionalShadowMaps
{
public:
    static constexpr std::uint32_t MaximumCascades = 4;
    static constexpr std::uint32_t DefaultResolution = 2048;
    // Shadowed distance from the camera (m); beyond it the sun is unshadowed by the maps.
    static constexpr float DefaultDistance = 150.0f;
    // How far towards the sun casters outside a cascade's slice are still caught (m).
    static constexpr float CasterReach = 1000.0f;

    // Caster pipeline variants: masked (alpha test) and two-sided (no culling), as SelectionMaskPass's.
    static constexpr unsigned int VariantMasked = 1u;
    static constexpr unsigned int VariantTwoSided = 2u;
    static constexpr unsigned int VariantCount = 4u;

    struct Cascade
    {
        Matrix4 viewProjection;
        // World size of one shadow-map texel, and the light-space depth range (m) the map's [0, 1] covers.
        float texelWorldSize = 0.0f;
        float depthRange = 0.0f;
    };

    struct Frame
    {
        std::array<Cascade, MaximumCascades> cascades{};
        std::uint32_t cascadeCount = 0;
    };

    // Pipelines for the scene's vertex layout. Not fatal for the frame: without them the caller keeps ray-traced shadows.
    bool InitializePipelines(ID3D12Device* device, ShaderLibrary& shaderLibrary, const VertexLayout& vertexLayout);
    bool HasPipelines() const noexcept { return m_pipelines[0].IsInitialized(); }
    // True after a failed InitializePipelines, until ShutdownPipelines (the next scene): no retry every frame.
    bool PipelinesFailed() const noexcept { return m_pipelinesFailed; }
    void ShutdownPipelines();

    // The maps (created on first use, released with Ray Tracing's other resources).
    bool EnsureMaps(ID3D12Device* device, DescriptorHeap& dsvHeap, DescriptorHeap& resourceHeap,
        std::uint32_t cascadeCount, std::uint32_t resolution);
    void ReleaseMaps();
    bool HasMaps() const noexcept { return m_mapCount > 0; }

    // Fits the cascades to the camera's frustum up to `distance` (practical split scheme), bounding spheres for stable
    // edges, and centres snapped to whole texels so the maps do not shimmer as the camera moves.
    Frame Fit(const Matrix4& view, const Matrix4& projection, const Vector3& cameraPosition, float nearPlane,
        const Vector3& directionToLight, float distance) const;

    DepthBuffer& GetMap(std::uint32_t cascade) { return m_maps[cascade]; }
    std::uint32_t GetResolution() const noexcept { return m_resolution; }
    std::uint32_t GetMapCount() const noexcept { return m_mapCount; }

    // Binds the caster pipeline for a variant; root parameter 0 is the cascade's camera constants, 1 the object's,
    // 2 (masked) the material buffer descriptor and index.
    void Bind(ID3D12GraphicsCommandList* commandList, unsigned int variant, bool mirroredWinding) const;
    bool HasVariant(unsigned int variant) const noexcept
    {
        return variant < VariantCount && m_pipelines[variant].IsInitialized();
    }

private:
    std::array<Pipeline, VariantCount> m_pipelines;
    std::array<DepthBuffer, MaximumCascades> m_maps;
    std::uint32_t m_mapCount = 0;
    std::uint32_t m_resolution = 0;
    bool m_pipelinesFailed = false;
};
