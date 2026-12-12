#pragma once

#include "Math/Matrix4.h"
#include "Renderer/Buffer.h"
#include "Renderer/ComputePipeline.h"

#include <cstdint>

class DescriptorHeap;
class ShaderLibrary;
class UploadBuffer;

// Ray Tracing mode L2b (R-30): the deferred composite's light grid. Lists, per 16 x 16 pixel tile, the table Lights that
// reach the tile's surfaces (LightTiles.hlsl), so DeferredLighting.hlsl loops over a few Lights per pixel instead of the
// whole table. Built only on frames with at least MinimumLights Lights; below that the whole-table loop is cheaper.
class LightTilesPass
{
public:
    static constexpr std::uint32_t TileSize = 16;
    static constexpr std::uint32_t TileBytes = 1024;
    static constexpr std::uint32_t MinimumLights = 8;

    bool Initialize(ID3D12Device* device, ShaderLibrary& shaderLibrary);
    bool IsInitialized() const noexcept { return m_pipeline.GetRootSignature() != nullptr; }
    void Shutdown();
    // The lists (sized to the render extent on first use); the pipeline stays.
    void ReleaseLists();

    // Builds the lists for the depth at depthIndex (render extent width x height). Returns the lists' SRV descriptor index
    // with the tile count across in tilesX, or UINT32_MAX when no lists were built (the composite walks the whole table).
    std::uint32_t Execute(ID3D12GraphicsCommandList* commandList, ID3D12Device* device, DescriptorHeap& descriptorHeap,
        UploadBuffer& upload, const Matrix4& inverseViewProjection, const float (&cameraPosition)[3],
        std::uint32_t depthIndex, std::uint32_t lightBufferIndex, std::uint32_t lightCount, std::uint32_t width,
        std::uint32_t height, std::uint32_t& tilesX);

    std::uint64_t GetListBytes() const noexcept { return m_listBytes; }

private:
    ComputePipeline m_pipeline;
    Buffer m_lists;
    std::uint64_t m_listBytes = 0;
    bool m_listsFailed = false;
};
