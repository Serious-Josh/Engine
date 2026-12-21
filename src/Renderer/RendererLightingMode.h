#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

// RTXPT.1 renderer lighting mode. Selected per frame through RendererOptions; never serialized into
// scenes, projects or cooked archives. Legacy is the default everywhere.
// The Editor offers Legacy, "Reference Path Tracer" (PathTracedReference) and "Path Tracing"
// (PathTracedRasterPrimaryReSTIRPT). The exhaustive raster-primary mode and the old ReSTIR DI estimator's mode were
// retired on 2026-12-02.
enum class RendererLightingMode
{
    Legacy,
    PathTracedReference,
    // Path Tracing (the hybrid): the first vertex from the raster G-buffer (PathTracePrimary::RasterReSTIRDI), direct light
    // from the RTXDI direct pass (initial sampling, no reuse), indirect light from the ReSTIR PT bounce kernel with ReSTIR GI
    // and NVIDIA SHARC. Renders Legacy when unavailable. (The name is kept from ReSTIR PT Enhanced, configuration B.)
    PathTracedRasterPrimaryReSTIRPT
};

// Whether a mode is Path Tracing (the raster-primary hybrid). Everything it owns (preparation, DLSS and denoiser
// eligibility, status) asks this.
inline bool IsRasterPrimaryReSTIRMode(RendererLightingMode mode)
{
    return mode == RendererLightingMode::PathTracedRasterPrimaryReSTIRPT;
}

// How the path tracer forms the first path vertex.
enum class PathTracePrimary
{
    // The reference mode: jittered camera rays.
    Camera,
    // Diagnostic only (never selected by the Editor): unjittered camera rays through pixel centres,
    // the RT counterpart of the raster G-buffer sample for agreement measurements.
    PixelCenter,
    // Path Tracing (the hybrid): the G-buffer sample at the pixel centre, with vertex-0 direct light from the RTXDI direct
    // pass. (The plain raster primary, PathTracePrimary::Raster, was retired with PSR.1 on 2026-12-02.)
    RasterReSTIRDI
};

// Settings of the progressive reference path tracer. Any change restarts accumulation.
struct PathTraceReferenceSettings
{
    static constexpr std::uint32_t MaximumSamplesPerFrame = 64;
    static constexpr std::uint32_t MaximumPathDepth = 64;

    std::uint32_t samplesPerFrame = 1;

    // Surface interactions per path. 1 is direct lighting only (including the HDRI as a distant light).
    std::uint32_t maxPathDepth = 3;

    // First vertex index whose continuation is subject to Russian roulette. Larger than maxPathDepth
    // disables roulette entirely.
    std::uint32_t russianRouletteDepth = 3;

    // Accumulation stops once this many samples per pixel are reached; the image is then held.
    std::uint32_t maxAccumulatedSamples = 1u << 16;

    // Runtime-only selection: RayQuery by default; TraceRay retained for diagnostic comparison.
    bool secondaryShadowRayQuery = true;

    // Runtime-only Editor choice, not serialized. Two-bounce is requested by default only in supported
    // ReSTIR DI frames; preparation, path depth and geometric fallback decide the effective mode.
    bool primarySurfaceReplacementInPlace = true;

    // Longest supported delta chain; depth below three automatically uses K=1.
    std::uint32_t primarySurfaceReplacementChain = 2;

    // The reference mode (camera primary) is unclamped ground truth. True applies the real-time modes' indirect
    // luminance clamp to it as well (the behaviour before 2026-11-26), for comparisons against those clamped modes.
    // Part of the accumulation key.
    bool referenceIndirectLuminanceClamp = false;

    bool operator==(const PathTraceReferenceSettings&) const = default;
};

// The denoiser of the raster-primary path-traced mode (Path Tracing). R-45 (Josh, 2026-12-20): Path Tracing is denoised by
// DLSS Ray Reconstruction only; without it Path Tracing is unavailable and Ray Tracing renders. RayReconstruction is what
// Path Tracing always runs: the path tracer extracts its signal for RR, and a Path Tracing frame RR does not evaluate (an
// unlit frame, or one before RR takes effect) presents through the Engine stages. Off presents the progressive mean
// (Reference and diagnostics); Engine is the RTXPT D.2/D.3 temporal and spatial denoiser, which no setting selects any more.
// The NRD path-tracing denoisers (REBLUR, RELAX, the NRD Hybrid) were removed with R-45.
enum class PathTraceDenoiserMode
{
    Off,
    Engine,
    RayReconstruction
};

// SHARC is NVIDIA SHARC v1.8.3 (Documentation/Rendering/NVIDIA_SHARC_Integration_A.md). Build Game cooks its shaders
// (PS.5D) when the SHARC headers are present; a build without them reports SHARC unavailable in packaged games. Engine's
// own D6 cache was retired on 2026-11-24.
//
// SHARC.4E experimental cached-radiance rendering (Path Traced Raster Primary, and with ReSTIR DI since SHARC.5B;
// off by default, not saved).
struct SharcSettings
{
    bool enabled = false;
    // One sparse training path per trainingTile x trainingTile pixels per frame: 8 (production) or 5.
    std::uint32_t trainingTile = 8;
    // No training, insertion or resolve; the existing cache keeps being queried.
    bool freezeTraining = false;
    // Lookup and termination counters for the statistics display (a small per-frame readback).
    bool statistics = false;
    // Incremented to request a cache reset.
    std::uint32_t resetRequest = 0;

    // NVIDIA's cache resampling in its update pass (its multi-bounce feedback). False: the depth-matched diagnostic, whose
    // cache holds exactly what the production-depth path traces after the query vertex.
    bool nvidiaCacheFeedback = true;
    // log2 entries: 20 (40 MiB, production), 21 or 22 (80 or 160 MiB).
    std::uint32_t nvidiaCapacityLog2 = 20;
    // NVIDIA's accumulation window in frames: 4 (NVIDIA's default is 16). Measured as free here: identical accuracy and RR
    // noise in every test scene, with about twice the speed after lighting changes (SHARC_ReSTIR_PT_Investigation.md §9.5).
    std::uint32_t nvidiaAccumulationFrames = 4;
    std::uint32_t nvidiaStaleFrames = 64;
    float nvidiaSceneScale = 35.0f;

    bool operator==(const SharcSettings&) const = default;
};

// A short GPU-side summary of the cache for the statistics display, two frames old.
struct SharcStatus
{
    bool active = false;
    bool statisticsValid = false;
    std::uint32_t eligibleQueries = 0;
    std::uint32_t lookupHits = 0;
    std::uint32_t substitutions = 0;
    std::uint32_t occupiedEntries = 0;
    std::uint64_t trainedFrames = 0;
    std::uint64_t cacheBytes = 0;
    // ER.1 Phase 2: why a requested SHARC is not active yet (its libraries are compiling or failed); empty otherwise.
    std::string preparation;
    // NVIDIA SHARC's statistics (SharcCache::Statistic*, two frames old).
    std::uint32_t nvidiaStatistics[16]{};
};

inline bool IsValidPathTraceReferenceSettings(const PathTraceReferenceSettings& settings)
{
    return settings.samplesPerFrame >= 1 && settings.samplesPerFrame <= PathTraceReferenceSettings::MaximumSamplesPerFrame &&
        settings.maxPathDepth >= 1 && settings.maxPathDepth <= PathTraceReferenceSettings::MaximumPathDepth &&
        settings.russianRouletteDepth >= 1 && settings.maxAccumulatedSamples >= settings.samplesPerFrame &&
        settings.maxAccumulatedSamples <= (1u << 24);
}

enum class PathTraceReferenceAvailability
{
    // Never requested in this renderer lifetime; no resources exist.
    NotRequested,
    Available,
    // Capability, shader, descriptor or allocation failure. Legacy keeps rendering.
    Unavailable
};

// The G-buffer stores the material row in an fp16 channel (MaterialRowChannel.hlsli: exact for every row up to 7167). The
// raster-primary mode covers the whole material table (MaterialAdmissionLimit). PathTracePrimarySurface.hlsli matches this.
inline constexpr std::size_t PathTraceRasterPrimaryMaximumMaterials = 4096;

enum class PathTraceRasterPrimaryAvailability
{
    // Never requested in this renderer lifetime.
    NotRequested,
    // A prerequisite is missing: ray tracing, the G-buffer, a representable material count, anything the
    // reference mode needs, or the raster-primary entry point in the DXR library. Legacy keeps rendering.
    Unavailable,
    Available
};

// One availability assessment and, when unavailable, why.
struct PathTraceModeAvailability
{
    PathTraceRasterPrimaryAvailability availability = PathTraceRasterPrimaryAvailability::NotRequested;
    std::string reason;

    bool operator==(const PathTraceModeAvailability&) const = default;
};


