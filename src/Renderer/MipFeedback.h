#pragma once

#include <d3d12.h>

#include <array>
#include <cstdint>
#include <vector>

#include "Renderer/CommandContext.h"
#include "Renderer/ComputePipeline.h"

class DescriptorHeap;
class ShaderLibrary;

// Memory expansion phase E: texture mip streaming feedback (assets/Shaders/MipFeedback.hlsli). One uint per material table row,
// at the bindless heap's reserved last descriptor, which material read sites lower with InterlockedMin to the finest footprint
// they read the material at (fixed point log2 of the UV footprint; UINT_MAX: not read finer than the residency floor). The
// frame recording resets it before the first material consumer (BeginFrame) and copies it to a readback slot after the last
// (EndFrame); Poll reads completed slots, newest first. 16 KiB per frame each way. Committed resources made once at renderer
// initialization and kept for the session.
class MipFeedback
{
public:
    // Material rows (MIP_FEEDBACK_CAPACITY), then decal phase P2's decal material rows (MIP_FEEDBACK_DECAL_BASE, _ROWS).
    static constexpr unsigned int MaterialRows = 4096;      // MIP_FEEDBACK_CAPACITY
    static constexpr unsigned int DecalBase = 4096;         // MIP_FEEDBACK_DECAL_BASE
    static constexpr unsigned int DecalRows = 1024;         // MIP_FEEDBACK_DECAL_ROWS
    static constexpr unsigned int Capacity = DecalBase + DecalRows;
    static constexpr std::uint32_t Unseen = 0xFFFFFFFFu;     // MIP_FEEDBACK_UNSEEN
    static constexpr float Offset = 64.0f;                   // MIP_FEEDBACK_OFFSET
    static constexpr float Scale = 64.0f;                    // MIP_FEEDBACK_SCALE

    // ENGINE_MIP_STREAMING=0 turns mip streaming off for the run (read once): no G-buffer footprint target, no residency
    // changes, shaders compiled without feedback (MIP_STREAMING_OFF).
    static bool Enabled();

    bool Initialize(ID3D12Device* device, DescriptorHeap& heap, unsigned int descriptorIndex);
    // The G-buffer footprint reduction (MipFeedbackReduce.hlsl). Without it the raster feedback is missing and nothing shrinks
    // below what ray hits ask for, so a failure turns streaming off (IsReady false).
    bool InitializeRaster(ID3D12Device* device, ShaderLibrary& shaders);
    void Shutdown();
    bool IsReady() const noexcept { return m_ready; }

    // The frame recording: reset before material consumers, copy out after them.
    void BeginFrame(ID3D12GraphicsCommandList* commands);
    void EndFrame(ID3D12GraphicsCommandList* commands, unsigned int frameIndex);
    void MarkSubmitted(unsigned int frameIndex, std::uint64_t fence);
    // Reads every completed slot; the newest becomes the latest feedback.
    void Poll(std::uint64_t completedFence);

    // The newest completed feedback (Capacity values) and its serial (0: none yet; increments per new readback).
    const std::vector<std::uint32_t>& GetLatest() const noexcept { return m_latest; }
    std::uint64_t GetLatestSerial() const noexcept { return m_latestSerial; }
    // After the G-buffer pass (its targets readable): each pixel's footprint (GBuffer::GetMipFootprint) into the feedback of its
    // material (the G-buffer surface's w).
    void RecordRaster(ID3D12GraphicsCommandList* commands, unsigned int surfaceIndex, unsigned int footprintIndex,
        unsigned int width, unsigned int height);

    // logFootprint from a stored value (Unseen: none).
    static float Decode(std::uint32_t value) noexcept
    {
        return static_cast<float>(value) / Scale - Offset;
    }

private:
    struct Slot
    {
        ID3D12Resource* readback = nullptr;
        std::uint64_t fence = 0;
        bool recorded = false;
    };

    ID3D12Resource* m_feedback = nullptr;
    ID3D12Resource* m_reset = nullptr;
    std::array<Slot, CommandContext::FrameCount + 1> m_slots{};
    bool m_ready = false;
    bool m_begun = false;
    std::uint64_t m_latestFence = 0;
    std::uint64_t m_latestSerial = 0;
    ComputePipeline m_rasterReduce;
    std::vector<std::uint32_t> m_latest;
};
