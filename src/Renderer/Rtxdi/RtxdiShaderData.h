#pragma once

#include "Math/Matrix4.h"
#include "Renderer/Rtxdi/RtxdiLightBridge.h"

#include "Rtxdi/DI/ReSTIRDI.h"

#include <cstddef>
#include <cstdint>

// RTXPT.3 R3.4 fixed initial-sampling configuration (Gate 2): candidates per path sample at the primary
// vertex. Uniform local-light selection.
// PT.2C: 16 stratified uniform local candidates (was 8): 0.45-0.55x the raw variance in local-light scenes for +0.14-0.5 ms of
// direct pass at 720p. Candidates trace no rays; only the selected sample is shadow-tested.
inline constexpr std::uint32_t RtxdiInitialLocalLightSamples = 16;
inline constexpr std::uint32_t RtxdiInitialInfiniteLightSamples = 4;
// PT.2B, the Reservoir environment strategy only (RtxdiEnvironmentConfig.hlsli): HDRI candidates drawn through Engine's CDF
// warp, and BSDF candidates, each tracing one ray that enters the HDRI when it escapes.
inline constexpr std::uint32_t RtxdiInitialEnvironmentSamples = 1;
inline constexpr std::uint32_t RtxdiInitialBrdfSamples = 1;


// PT.2B: the frame's RTXDI light data, a raw buffer the direct pass reads (RtxdiResources::GetLightDataSRVIndex): one
// RtxdiLightRecord (64 bytes) per light of the frame.
struct RtxdiLightDataLayout
{
    static constexpr std::uint32_t RecordBytes = sizeof(RtxdiLightRecord);
    // Many-light M2: the initial allocation (the sun, the HDRI and one table light); the buffer grows with the light count
    // (RtxdiResources::RecordLightData).
    static constexpr std::uint32_t InitialBytes = 3 * RecordBytes;
    // Many-light M3: shaders address the buffer with 32-bit byte offsets, so the whole layout must stay within 4 GiB.
    // Sizes are computed in 64 bits so a caller can check them against this before narrowing.
    static constexpr std::uint64_t MaximumBytes = UINT32_MAX;

    static constexpr std::uint64_t Bytes(std::uint64_t lightCount) noexcept
    {
        return lightCount * RecordBytes;
    }
};

static_assert(RtxdiLightDataLayout::RecordBytes == 64);

// Root constant buffer b2 of the ReSTIR DI direct pass (PathTraceReSTIRDIDirectCS) only; identical layout to
// RtxdiConstants in PathTraceReference.hlsl.
struct PathTraceRtxdiConstants
{
    RTXDI_LightBufferParameters lightBuffer{};
    RTXDI_ReservoirBufferParameters reservoirBuffer{};

    // RWStructuredBuffer<RTXDI_PackedDIReservoir> UAV in the resource descriptor heap.
    std::uint32_t reservoirBufferIndex = 0;
    std::uint32_t localLightSamples = 0;
    std::uint32_t infiniteLightSamples = 0;
    // WNP.2: 1 shadow-tests the selected initial sample (PathTraceReference.hlsl rtxdiInitialVisibility).
    std::uint32_t initialVisibility = 0;

    // PT.2B: the raw SRV of the frame's light data (RtxdiLightDataLayout) and its record count.
    std::uint32_t lightDataIndex = 0xFFFFFFFFu;
    std::uint32_t currentLightCount = 0;
    // PT.2B, Reservoir environment strategy only: candidates per path sample (RTXDI's numEnvironmentSamples and
    // numBrdfSamples); 0 elsewhere.
    std::uint32_t environmentSamples = 0;
    std::uint32_t brdfSamples = 0;

    // ReSTIR GI reuse: Buffer<float2> neighbor offsets and the G-buffer motion texture (current UV - previous UV,
    // view-depth delta).
    std::uint32_t neighborOffsetsIndex = 0;
    std::uint32_t motionIndex = 0;
    // PT.2A: 1 lets final shading reuse the initial-visibility result for a provably identical ray.
    std::uint32_t reuseInitialVisibility = 0;
    // ReSTIR GI temporal reuse: the frame's permutation-sampling random number (RtxdiFrame::giRandomNumber).
    std::uint32_t giRandomNumber = 0;

    RTXDI_RuntimeParameters runtime{};

    // ReSTIR GI reuse: the previous frame's G-buffer and camera, set while history is usable.
    std::uint32_t previousDepthIndex = 0;
    std::uint32_t previousSurfaceIndex = 0;
    std::uint32_t previousGeometricNormalIndex = 0;
    std::uint32_t previousMaterialIndex = 0;

    // Linear depth is dot(forward, position - camera position) for the current and the previous camera.
    float previousCameraPosition[3]{};
    // M4.3 ReGIR: the presampled slots' UAV, or 0xFFFFFFFF (Renderer::PrepareRtxdiFrame).
    std::uint32_t padding0 = 0;
    float cameraForward[3]{};
    // ReSTIR GI for the hybrid (step 2, former padding): the GI reservoirs (structured UAV), or 0xFFFFFFFF; 1 when last
    // frame's GI reservoirs may be reused.
    std::uint32_t giReservoirIndex = 0xFFFFFFFFu;
    float previousCameraForward[3]{};
    std::uint32_t giHistoryValid = 0;

    Matrix4 previousInverseCameraRelativeViewProjection;

    // ReSTIR GI boiling filter by distance (2026-12-06, appended): the filter strength is lerp(near, far, t) with
    // t = saturate((camera distance - start) / (end - start)) when giBoilingByDistance is 1; 0 keeps the fixed
    // RTXDI_HYBRID_GI_BOILING (PathTraceReference.hlsl). Read only by the GI temporal pass (stage 8).
    float giBoilingNear = 0.2f;
    float giBoilingFar = 0.5f;
    float giBoilingStart = 30.0f;
    float giBoilingEnd = 50.0f;
    std::uint32_t giBoilingByDistance = 0;
    // The published light-sampling buffer the direct pass's light walk reads, or 0xFFFFFFFF (Renderer::PrepareRtxdiFrame).
    std::uint32_t padding1 = 0;
    std::uint32_t giBoilingPadding = 0;
    // Matter MP6 feedback 3: the ember light block in RTXDI's light data (its first light index in bits 0-21, its size in bits 22-31),
    // or 0 without one. RTXDI's uniform local candidates skip its empty slots (RtxdiApplicationBridge.hlsli).
    std::uint32_t matterEmberBlock = 0;
};

static_assert(sizeof(RTXDI_LightBufferParameters) == 48);
static_assert(sizeof(RTXDI_ReservoirBufferParameters) == 16);
static_assert(sizeof(RTXDI_RuntimeParameters) == 16);
static_assert(sizeof(Matrix4) == 64);
static_assert(offsetof(PathTraceRtxdiConstants, reservoirBuffer) == 48);
static_assert(offsetof(PathTraceRtxdiConstants, reservoirBufferIndex) == 64);
static_assert(offsetof(PathTraceRtxdiConstants, lightDataIndex) == 80);
static_assert(offsetof(PathTraceRtxdiConstants, neighborOffsetsIndex) == 96);
// HLSL starts each structure member on a 16-byte register.
static_assert(offsetof(PathTraceRtxdiConstants, runtime) == 112);
static_assert(offsetof(PathTraceRtxdiConstants, previousDepthIndex) == 128);
static_assert(offsetof(PathTraceRtxdiConstants, previousCameraPosition) == 144);
static_assert(offsetof(PathTraceRtxdiConstants, cameraForward) == 160);
static_assert(offsetof(PathTraceRtxdiConstants, previousCameraForward) == 176);
static_assert(offsetof(PathTraceRtxdiConstants, previousInverseCameraRelativeViewProjection) == 192);
// Matches the HLSL cbuffer size DXC reflects for RtxdiConstants.
static_assert(offsetof(PathTraceRtxdiConstants, giBoilingNear) == 256);
static_assert(sizeof(PathTraceRtxdiConstants) == 288);
