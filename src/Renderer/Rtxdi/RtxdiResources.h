#pragma once

#include "Renderer/Buffer.h"
#include "Renderer/Rtxdi/RtxdiLightBridge.h"
#include "Renderer/Rtxdi/RtxdiShaderData.h"

#include "Rtxdi/DI/ReSTIRDI.h"

#include <d3d12.h>

#include <climits>
#include <cstdint>
#include <optional>
#include <deque>
#include <string>
#include <vector>

class DescriptorHeap;
class UploadBuffer;

// What the previous frame's ReSTIR GI reservoirs were computed against. (ReSTIR DI reuses nothing since 2026-12-01; its
// reuse code was removed on 2026-12-20.) Reuse always needs the same scene resources, the same TLAS (address) referencing the
// same geometry (TopLevelAccelerationStructure::GetGeometryIdentity: no rebuilt BLAS, membership change or re-resolved
// instance) and the same materials. topLevelRecording changes with every TLAS recording, including transform-only updates; it
// is compared only under the conservative policy. When it differs, bias-correction visibility of previous surfaces is traced
// through the moved TLAS.
struct RtxdiHistorySignature
{
    std::uint64_t sceneResourceLifetime = 0;
    D3D12_GPU_VIRTUAL_ADDRESS topLevelAddress = 0;
    std::uint64_t topLevelGeometry = 0;
    std::uint64_t topLevelRecording = 0;
    std::uint64_t materialRevision = 0;

    bool operator==(const RtxdiHistorySignature&) const = default;
};

// PT.2A: why the most recent BeginFrame did or did not reuse history (the first failing condition, in this order).
enum class RtxdiHistoryDecision : std::uint8_t
{
    Reused,
    NoCommittedFrame,
    PreviousSurfacesUnavailable,
    SceneResources,
    TopLevel,
    Geometry,
    Material,
    Transforms
};

// Which changes keep history. preserveThroughTransforms (PT.2A): moved instances keep history; otherwise any TLAS recording
// change drops it.
struct RtxdiHistoryPolicy
{
    bool preserveThroughTransforms = true;
    // Objects that arrive, leave or change their mesh keep history too, as moved ones do. For callers that know which objects
    // changed (a streamed Level): the surfaces of the rest of the scene are unchanged. So does a TLAS that moved to a larger buffer.
    bool preserveThroughGeometry = false;
};

// What one direct pass recording and its ReSTIR GI reuse may use. Values only; valid until the next BeginFrame, CommitFrame,
// AbandonFrame or InvalidateHistory.
struct RtxdiFrame
{
    RTXDI_ReservoirBufferParameters reservoirBufferParameters{};
    RTXDI_RuntimeParameters runtimeParameters{};
    RTXDI_LightBufferParameters lightBufferParameters{};
    // ReSTIR GI's permutation sampling: a new value every frame, since a fixed one pairs every pixel with the same temporal
    // partner each frame (RTXPT.3 diagnostic: per-frame estimates correlated 0.9 two frames apart).
    std::uint32_t giRandomNumber = 0;

    // False: no shader may read the previous frame's GI reservoirs or surfaces this frame.
    bool historyValid = false;

    // PT.2B: the light data RecordLightData copies to the GPU.
    std::vector<RtxdiLightRecord> lightRecords;
};

// RTXPT.3: renderer-owned RTXDI state of Path Tracing's direct pass (RTXDI initial sampling, no reuse) and ReSTIR GI. Owns
// the DI reservoir buffer (RTXDI_PackedDIReservoir in the SDK's block-linear layout), the GI reservoirs, the SDK's
// neighbor-offset table (immutable), the light data buffer (PT.2B, RtxdiLightDataLayout, rewritten every frame), the SDK's
// ReSTIRDIContext (reservoir layout and frame index) and the history signature the previous GI reservoirs refer to.
//
// Lifetime follows PreviousGBufferHistory and the WaitForGPU model: Initialize, Resize and Shutdown release
// immediately, so the caller guarantees the queue is idle. History follows R4: BeginFrame prepares a pending
// frame from the committed state; only CommitFrame, called after the command list was submitted, makes it the
// previous frame. A recording that fails or is never submitted is abandoned and changes nothing.
class RtxdiResources
{
    public:
    // Path Tracing's ReSTIR DI does no reuse (Josh, 2026-12-01), so the DI reservoir buffer holds one array: the split direct
    // pass's initial reservoirs (PATH_TRACE_RTXDI_INITIAL_RESERVOIR_ARRAY, PathTraceReference.hlsl).
    static constexpr std::uint32_t ReservoirArrayCount = 1u;
    static constexpr std::uint32_t ReservoirStride = sizeof(RTXDI_PackedDIReservoir);
    static constexpr std::uint32_t NeighborOffsetCount = 8192;

    static_assert(ReservoirStride == 24, "RTXDI_PackedDIReservoir layout changed; check RtxdiResources sizing.");

    RtxdiResources() = default;

    RtxdiResources(const RtxdiResources&) = delete;
    RtxdiResources& operator=(const RtxdiResources&) = delete;

    // The reservoir buffer is created in COMMON; consumers transition it with GetReservoirBuffer().Transition.
    // A failure leaves the resources unallocated.
    bool Initialize(
        ID3D12Device* device,
        DescriptorHeap& descriptorHeap,
        unsigned int width,
        unsigned int height);

    // Recreates everything at the new extent and drops history; does nothing while unallocated. Caller
    // guarantees the queue is idle. A failure leaves the resources unallocated.
    bool Resize(
        ID3D12Device* device,
        DescriptorHeap& descriptorHeap,
        unsigned int width,
        unsigned int height);

    void Shutdown();

    // Prepares this recording from the committed state and the frame's light set. History is usable only if
    // a committed frame exists, the previous surfaces it was computed on are available (`previousSurfacesAvailable`)
    // and its signature matches `signature`: every field except topLevelRecording, which must also match only without
    // policy.preserveThroughTransforms. Replaces any earlier pending frame. Returns false, leaving `frame` untouched, while
    // unallocated.
    bool BeginFrame(const RtxdiLightSet& lights, const RtxdiHistorySignature& signature,
        bool previousSurfacesAvailable, const RtxdiHistoryPolicy& policy, RtxdiFrame& frame);

    // PT.2B: copies the frame's light data (RtxdiLightDataLayout) from a frame upload allocation into the light data buffer
    // and leaves it readable by non-pixel shaders. The copy runs on the GPU timeline after every earlier reader of the
    // buffer in this queue, so one buffer serves all frames in flight. Many-light M2: when the frame needs more room the
    // buffer is replaced by one twice as large (at least the need), the old one retired with lastSubmittedFence and
    // released once completedFence reaches it. Returns false while unallocated, or when allocation or the upload fails.
    bool RecordLightData(ID3D12Device* device, ID3D12GraphicsCommandList* commandList, UploadBuffer& upload,
        const RtxdiFrame& frame, std::uint64_t lastSubmittedFence, std::uint64_t completedFence);

    // Matter MP5: copies `count` RTXDI light records (64 bytes each) from `source` at `sourceOffset` over records [firstLight,
    // firstLight + count) of the light data RecordLightData just copied (the ember lights' GPU records), and returns it to
    // NON_PIXEL_SHADER_RESOURCE. The source must be readable as a copy source on this list. False (nothing recorded) past the data.
    bool RecordLightDataPatch(ID3D12GraphicsCommandList* commandList, ID3D12Resource* source, std::uint64_t sourceOffset,
        std::uint32_t firstLight, std::uint32_t count);

    // Many-light M3: grows the light data, as RecordLightData would, so it can hold a frame of `lightCount` lights. The
    // renderer calls it before any consumer reads the frame's lights, so an allocation failure is found while the frame can
    // still be lit consistently without table lights. False (with `error`) while unallocated, above the 32-bit addressable
    // size, or when the allocation fails; the current buffer is then unchanged.
    bool ReserveLightData(ID3D12Device* device, std::size_t lightCount, std::uint64_t lastSubmittedFence,
        std::uint64_t completedFence, std::string& error);

    std::uint64_t GetLightDataCapacityBytes() const noexcept
    {
        return m_lightDataCapacityBytes;
    }

    // Test-only: light data growth beyond this many bytes fails as if the allocation had failed; nullopt removes the limit.
    void SetLightDataCapacityLimitForTesting(std::optional<std::uint64_t> bytes) noexcept
    {
        m_lightDataCapacityLimitForTesting = bytes;
    }

    // After the recording's command list was submitted: its GI reservoirs become the previous frame's.
    // Does nothing without a pending frame.
    void CommitFrame();

    // The recording was not submitted; the committed state is unchanged.
    void AbandonFrame();

    // Drops the pending frame and makes the committed reservoirs unreadable until a frame is committed.
    void InvalidateHistory();

    bool IsInitialized() const noexcept
    {
        return m_initialized;
    }

    bool HasHistory() const noexcept
    {
        return m_historyValid;
    }

    // Evidence only: whether the most recent BeginFrame allowed reuse of history, and why.
    bool LastFrameUsedHistory() const noexcept
    {
        return m_lastFrameUsedHistory;
    }

    RtxdiHistoryDecision LastHistoryDecision() const noexcept
    {
        return m_lastHistoryDecision;
    }

    Buffer& GetReservoirBuffer() noexcept
    {
        return m_reservoirs;
    }

    // RWStructuredBuffer<RTXDI_PackedDIReservoir> UAV, ReservoirArrayCount * arrayPitch elements.
    unsigned int GetReservoirUAVIndex() const noexcept
    {
        return m_reservoirUAVIndex;
    }

    // ReSTIR GI for the hybrid (step 2): RWStructuredBuffer<RTXDI_PackedGIReservoir> UAV of three arrays (the DI reservoirs'
    // pitch), created on first use; UINT_MAX when it cannot be.
    unsigned int EnsureGIReservoirs(ID3D12Device* device);

    // Buffer<float2> SRV (R8G8_SNORM) of the SDK's neighbor offsets; upload heap, GENERIC_READ for its lifetime.
    unsigned int GetNeighborOffsetsSRVIndex() const noexcept
    {
        return m_neighborOffsetsSRVIndex;
    }

    // ByteAddressBuffer SRV of the light data (grown by RecordLightData); valid while allocated. Read it after the frame's
    // RecordLightData, since growth replaces the buffer and its descriptor.
    unsigned int GetLightDataSRVIndex() const noexcept
    {
        return m_lightData.GetDescriptorIndex();
    }

    // Left in NON_PIXEL_SHADER_RESOURCE by RecordLightData.
    Buffer& GetLightDataBuffer() noexcept
    {
        return m_lightData;
    }

    // Bytes of GPU memory owned; 0 while unallocated.
    std::uint64_t GetResourceBytes() const noexcept;

    // Reservoirs in one array at the given extent, including the block-linear padding.
    static std::uint64_t ReservoirArrayElements(unsigned int width, unsigned int height);

    private:
    // Local diagnostics only: reads m_context's reservoir layout.
    friend class SceneHierarchyVerification;

    bool CreateReservoirUAV(ID3D12Device* device, DescriptorHeap& descriptorHeap, std::uint64_t elements);
    bool CreateNeighborOffsets(ID3D12Device* device, DescriptorHeap& descriptorHeap);
    void ReleaseCompletedLightData(std::uint64_t completedFence);
    bool GrowLightData(ID3D12Device* device, std::uint64_t neededBytes, std::uint64_t lastSubmittedFence, std::string& error);

    struct PendingFrame
    {
        rtxdi::ReSTIRDIContext context;
        RtxdiHistorySignature signature;
    };

    Buffer m_reservoirs;
    // ReSTIR GI for the hybrid (step 2): the GI reservoirs (32-byte RTXDI_PackedGIReservoir, three arrays).
    static constexpr std::uint32_t GIReservoirStride = 32;
    static constexpr std::uint32_t GIReservoirArrayCount = 3;
    Buffer m_giReservoirs;
    unsigned int m_giReservoirUAVIndex = UINT_MAX;
    Buffer m_lightData;
    // Matter MP5: the records the last RecordLightData copied (RecordLightDataPatch stays within them).
    std::size_t m_lightDataRecords = 0;
    std::uint64_t m_lightDataCapacityBytes = 0;
    std::optional<std::uint64_t> m_lightDataCapacityLimitForTesting;

    struct RetiredLightData
    {
        Buffer buffer;
        std::uint64_t submissionFence = 0;
    };

    std::deque<RetiredLightData> m_retiredLightData;
    DescriptorHeap* m_descriptorHeap = nullptr;
    unsigned int m_reservoirUAVIndex = UINT_MAX;
    ID3D12Resource* m_neighborOffsets = nullptr;
    unsigned int m_neighborOffsetsSRVIndex = UINT_MAX;

    std::optional<rtxdi::ReSTIRDIContext> m_context;
    // What the last committed frame's GI reservoirs refer to; meaningful only while m_historyValid.
    RtxdiHistorySignature m_committedSignature;
    std::optional<PendingFrame> m_pending;
    std::uint32_t m_frameIndex = 0;
    bool m_historyValid = false;
    bool m_lastFrameUsedHistory = false;
    RtxdiHistoryDecision m_lastHistoryDecision = RtxdiHistoryDecision::NoCommittedFrame;

    unsigned int m_width = 0;
    unsigned int m_height = 0;
    bool m_initialized = false;
};
