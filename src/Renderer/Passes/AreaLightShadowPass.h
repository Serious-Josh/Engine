#pragma once

#include "Math/Matrix4.h"
#include "Renderer/ComputePipeline.h"
#include "Renderer/Texture.h"

#include <cstdint>

class DescriptorHeap;
class ShaderLibrary;
class UploadBuffer;

// Area lights (A3, decision AL4; stochastic since A6): Ray Tracing (Legacy) mode's Area Light shadow ratio
// (AreaLightShadow.hlsl). One shadow ray per pixel, to a point on one Area Light picked from the pixel's light-grid tile by its
// unshadowed irradiance, covers every Area Light at a fixed cost; the RGBA16F output holds the accumulated and filtered
// visible (R) and unshadowed (G) irradiance estimates, and the composite multiplies all of the pixel's Area Light LTC light by
// R / G. Textures are created on the first frame with Area Lights and released with the Legacy set's, so scenes without Area
// Lights allocate and record nothing.
class AreaLightShadowPass
{
public:
    struct Inputs
    {
        Matrix4 inverseViewProjection;
        Matrix4 previousViewProjection;
        std::uint32_t depthIndex = UINT32_MAX;
        std::uint32_t geometricNormalIndex = UINT32_MAX;
        std::uint32_t lightBufferIndex = UINT32_MAX;
        std::uint32_t instanceDataIndex = UINT32_MAX;
        std::uint32_t materialBufferIndex = UINT32_MAX;
        std::uint32_t areaCount = 0;
        std::uint32_t frameIndex = 0;
        // The composite's light grid (LightTilesPass): its lists (UINT32_MAX: none), tiles across, and the table's count.
        std::uint32_t tileListIndex = UINT32_MAX;
        std::uint32_t tilesX = 0;
        std::uint32_t lightCount = 0;
        D3D12_GPU_VIRTUAL_ADDRESS topLevel = 0;
        unsigned int width = 0;
        unsigned int height = 0;
    };

    bool Initialize(ID3D12Device* device, ShaderLibrary& shaderLibrary);
    void Shutdown();
    void Release();
    void ResetHistory() noexcept { m_historyValid = false; }

    // Records the trace and the filter. Returns the ratios' SRV index for the composite, or UINT32_MAX (unshadowed) when the
    // pass is unavailable or the textures could not be created.
    std::uint32_t Record(ID3D12GraphicsCommandList* commandList, ID3D12Device* device, DescriptorHeap& descriptorHeap,
        UploadBuffer& upload, const Inputs& inputs);

    bool IsInitialized() const noexcept { return m_filterPipeline.GetRootSignature() != nullptr; }

private:
    bool EnsureTextures(ID3D12Device* device, DescriptorHeap& descriptorHeap, unsigned int width, unsigned int height);

    ComputePipeline m_tracePipeline;
    ComputePipeline m_filterPipeline;
    Texture m_blend[2];
    Texture m_depth[2];
    Texture m_filtered;
    unsigned int m_width = 0;
    unsigned int m_height = 0;
    unsigned int m_current = 0;
    bool m_historyValid = false;
};
