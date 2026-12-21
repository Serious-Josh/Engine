#pragma once

#include "Math/Matrix4.h"
#include "Math/Vector3.h"
#include "Renderer/Buffer.h"
#include "Renderer/ComputePipeline.h"
#include "Renderer/Texture.h"

#include <cstdint>

class DescriptorHeap;
class ShaderLibrary;
class UploadBuffer;

// Ray Tracing mode L3b (R-26, D4): the DDGI-style probe volume that gives Ray Tracing's GI its further bounces (Metro Exodus
// Enhanced: a world probe grid fed by the previous frame, "infinite bounce" over time). A camera-centred grid of
// CountX x CountY x CountZ probes, Spacing apart in world-aligned cells; each frame 1 / UpdateStride of them trace RaysPerProbe
// rays (CSProbeTrace) and blend them in with hysteresis (CSProbeBlend). Readers take the data buffer's descriptor
// (ProbeVolume.hlsli). Nothing is baked: everything follows the scene and its lights.
class GIProbeVolume
{
public:
    static constexpr std::uint32_t CountX = 24;
    static constexpr std::uint32_t CountY = 12;
    static constexpr std::uint32_t CountZ = 24;
    static constexpr std::uint32_t ProbeCount = CountX * CountY * CountZ;
    static constexpr std::uint32_t RaysPerProbe = 64;
    static constexpr std::uint32_t UpdateStride = 4;
    static_assert(ProbeCount % UpdateStride == 0);
    static constexpr float Spacing = 2.5f;
    // With a quarter of the probes updated per frame, each keeps 0.9 of its history per update.
    static constexpr float Hysteresis = 0.9f;

    struct FrameInputs
    {
        Vector3 cameraPosition;
        Vector3 sunDirectionToLight;
        Vector3 sunRadiance;
        std::uint32_t shadowDataIndex = UINT32_MAX;
        std::uint32_t lightBufferIndex = UINT32_MAX;
        std::uint32_t lightCount = 0;
        std::uint32_t instanceDataIndex = UINT32_MAX;
        std::uint32_t materialBufferIndex = UINT32_MAX;
        std::uint32_t environmentIndex = UINT32_MAX;
        float emissionScale = 0.0f;
        std::uint32_t frameIndex = 0;
        D3D12_GPU_VIRTUAL_ADDRESS topLevel = 0;
    };

    bool Initialize(ID3D12Device* device, ShaderLibrary& shaderLibrary);
    bool IsInitialized() const noexcept { return m_blendPipeline.GetRootSignature() != nullptr; }
    void Shutdown();
    // The textures and buffers (created on first use); the pipelines stay.
    void ReleaseResources();

    // Every probe starts again from its next update, as in a new volume.
    void RestartProbes() noexcept
    {
        ++m_generation;
        m_updateOffset = 0;
    }

    // Updates this frame's share of the probes. Returns the data buffer's descriptor for readers, or UINT32_MAX (no volume
    // this frame: readers fall back to the unoccluded sky irradiance).
    std::uint32_t Record(ID3D12GraphicsCommandList* commandList, ID3D12Device* device, DescriptorHeap& descriptorHeap,
        UploadBuffer& upload, const FrameInputs& inputs);

    std::uint64_t GetBytes() const noexcept;

private:
    bool EnsureResources(ID3D12Device* device, DescriptorHeap& descriptorHeap);

    ComputePipeline m_tracePipeline;
    ComputePipeline m_blendPipeline;
    Texture m_irradiance;
    Texture m_depth;
    Buffer m_rays;
    Buffer m_coords;
    Buffer m_data;
    bool m_resources = false;
    bool m_resourcesFailed = false;
    std::uint32_t m_generation = 0;
    std::uint32_t m_updateOffset = 0;
};
