#pragma once

#include <d3d12.h>
#include <cstdint>

class GpuTimestampProfiler
{
    public:
    static constexpr unsigned int FrameCount = 2;

    enum class Region : unsigned int
    {
        TotalFrame,
        Geometry,
        RayTracedShadows,
        ShadowDenoise,
        RayTracedReflections,
        ReflectionContributionLimiter,
        NrdPrepare,
        NrdReblurSpecular,
        NrdResolve,
        DeferredLighting,
        ToneMap,
        TlasUpdate,
        SelectionMask,
        RayTracedAO,
        AOTemporal,
        AODenoise,
        RayTracedGI,
        // Ray Tracing mode L3b: the GI probe volume's update (the slot of the removed Native reflection temporal pass, D8).
        GIProbeVolume,
        // Ray Tracing mode L4: NRD REBLUR diffuse on the GI rays (the slot of the removed Native reflection spatial denoiser,
        // D8).
        RayTracingGIReblur,
        NrdDiffuseResolve,
        DebugUI,
        GISpatialDenoise,
        // Ray Tracing mode L2: the sun's cascaded shadow maps (the slot of the removed Legacy GI REBLUR, R-25).
        SunShadowMaps,
        PathTraceReference,
        // RTXPT.3 ReSTIR DI: each split dispatch, nested inside PathTraceReference, which
        // also spans the barrier between them.
        PathTraceSplitDirect,
        PathTraceSplitIndirect,
        // RTXPT D.3B spatial filter, after (not inside) PathTraceReference.
        PathTraceSpatial,
        // NVIDIA SHARC: the frame begin (clear), the resolve and the sparse training dispatch.
        RadianceCacheGeneration,
        RadianceCacheResolve,
        // The hybrid's ReSTIR GI passes (temporal and spatial reuse, then shading), after RestirPtInitial inside
        // PathTraceReference (2026-12-02; the slot of the removed D6 cache's insertion, the masks hold 64 regions).
        HybridGi,
        RadianceCacheTraining,
        // UPSCALING.2C diagnostic presentation resolve (reduced render scale only), before ToneMap.
        PresentationResolve,
        // UPSCALING.3B DLSS input preparation (diagnostic only), before PresentationResolve.
        DlssInputPreparation,
        // UPSCALING.3C NGX DLSS Super Resolution evaluation, after PresentationResolve.
        DlssEvaluate,
        // UPSCALING.3C.4 Editor overlay depth/mask prepass (jittered Editor frames only), before ToneMap.
        EditorOverlayPrepass,
        // NRD.3 path-traced NRD preparation and bypass reconstruction (diagnostic only), after PathTraceSpatial.
        NrdPathTracePrepare,
        NrdPathTraceResolve,
        // NRD.4B path-traced REBLUR dispatch, between NrdPathTracePrepare and NrdPathTraceResolve.
        NrdPathTraceDenoise,
        // NRD.4B: the Engine denoiser's temporal pass, nested inside PathTraceReference (its spatial pass is
        // PathTraceSpatial).
        PathTraceTemporal,
        // NRD.RELAX.3 diagnostic RELAX dispatch (never presented): preparation, RELAX and the diagnostic resolve, after
        // the path-tracing work of the frame.
        NrdRelaxPrepare,
        NrdRelaxDenoise,
        NrdRelaxResolve,
        NrdHybridPrepare,
        NrdHybridDiffuse,
        NrdHybridSpecular,
        // HYBRID.5: the selected hybrid's production resolve.
        NrdHybridResolve,
        // PSR.1a-P: the primary surface replacement record pass and the PSR raster primary, nested inside
        // PathTraceReference on frames that record PSR.
        PathTracePsrRecord,
        PathTracePsrRaster,
        // PSR.2: the in-place replacement pass, after the geometry pass.
        PsrInPlaceReplace,
        // M4.1: the shared light-sampling structures' copy (lighting-revision changes only).
        LightSamplingUpload,
        // RR.1B: the Ray Reconstruction input preparation (RR frames, or the diagnostic hook), after DlssInputPreparation.
        RrInputPreparation,
        // RR.1C: the NGX Ray Reconstruction evaluation (in DlssEvaluate's place on RR frames).
        RrEvaluate,
        // M5.1 ReSTIR PT Enhanced (configuration B): the light-tile presampling and the unified initial path sampling, in
        // the split passes' place inside PathTraceReference on ReSTIR PT frames.
        RestirPtLightTiles,
        RestirPtInitial,
        // M5.3: the paired spatial reuse's pre-pass (shifts into partners) and resampling pass.
        RestirPtSpatialPairs,
        RestirPtSpatialResample,
        // M5.4 C1: temporal reuse in its own pass, after the initial sampling (one sample per frame).
        RestirPtTemporal,
        // M5.4 C7: the duplication map of the final reservoirs (when on).
        RestirPtDuplication,
        // M5.6 O0: the shared ReGIR presampling and ReSTIR PT's ReGIR light map, on ReSTIR PT frames that use ReGIR.
        RestirPtReGIR,
        // FG.3: the NGX Frame Generation evaluation (generated frame), after the Editor overlays.
        FrameGenerationEvaluate,
        // Physical sky S1: SkyAtmosphere's re-bake (passes [1]-[5]) on the frames that record one; about zero otherwise.
        PhysicalSkyBake,
        // Physical sky S3: the aerial perspective's composite, and (S4) its volume.
        PhysicalSkyAerialPerspective,
        PhysicalSkyAerialVolume,
        // Forward transparency F1: the Light lists and the transparent draws, on frames that draw transparents.
        ForwardTransparency,
        Count
    };

    struct FrameGap
    {
        uint64_t previousSerial = 0;
        uint64_t currentSerial = 0;

        double milliseconds = 0.0;
    };

    struct Results
    {
        uint64_t frameSerial = 0;
        // Every valid pair resolved in this batch, including older buffered frames.
        FrameGap resolvedGaps[FrameCount]{};
        unsigned int resolvedGapCount = 0;
        double milliseconds[static_cast<unsigned int>(Region::Count)]{};
        uint64_t validRegions = 0;

        bool interFrameGapValid = false;
        bool interFrameGapOutOfOrder = false;

        double interFrameGapMilliseconds = 0.0;
        double interFrameGapAverage = 0.0;
        double interFrameGapMaximum = 0.0;
        unsigned int interFrameGapSampleCount = 0;
    };

    bool Initialize(
        ID3D12Device* device,
        ID3D12CommandQueue* commandQueue);
    void Shutdown();

    uint64_t GetTimestampFrequency() const;

    void BeginFrame(
        ID3D12GraphicsCommandList* commandList,
        unsigned int frameIndex);
    void BeginRegion(
        ID3D12GraphicsCommandList* commandList,
        unsigned int frameIndex,
        Region region);
    void EndRegion(
        ID3D12GraphicsCommandList* commandList,
        unsigned int frameIndex,
        Region region);
    void EndFrameAndResolve(
        ID3D12GraphicsCommandList* commandList,
        unsigned int frameIndex);

    void MarkSubmitted(
        unsigned int frameIndex,
        uint64_t submissionFence,
        uint64_t frameSerial);

    bool CollectCompleted(uint64_t completedFenceValue);

    const Results& GetResults() const;
    void BreakFrameSequence();

    private:
    static unsigned int GetBeginQueryIndex(
      unsigned int frameIndex,
      Region region);
    static unsigned int GetEndQueryIndex(
        unsigned int frameIndex,
        Region region);

    static constexpr unsigned int RegionCount = static_cast<unsigned int>(Region::Count);
    static_assert(RegionCount <= 64, "GPU region validity masks use 64 bits.");

    static constexpr unsigned int QueriesPerRegion = 2;
    static constexpr unsigned int QueriesPerFrame = RegionCount * QueriesPerRegion;
    static constexpr unsigned int QueryCount = QueriesPerFrame * FrameCount;

    static constexpr uint64_t ReadbackBytesPerFrame = QueriesPerFrame * sizeof(uint64_t);
    static constexpr uint64_t ReadbackBufferSize = ReadbackBytesPerFrame * FrameCount;

    ID3D12QueryHeap* m_queryHeap = nullptr;

    ID3D12Resource* m_readbackBuffer = nullptr;

    uint64_t m_timestampFrequency = 0;

    struct FrameSlot
    {
        uint64_t submissionFence = 0;
        uint64_t frameSerial = 0;

        uint64_t recordedRegions = 0;

        bool pending = false;

        uint64_t sequence = 0;
    };

    FrameSlot m_frameSlots[FrameCount]{};
    Results m_results{};

    void CollectInterFrameGap(
        const FrameSlot& slot,
        const uint64_t* timestamps,
        Results& results);
    uint64_t m_frameSequence = 0;
    uint64_t m_previousBoundarySequence = 0;
    uint64_t m_previousBoundarySerial = 0;
    uint64_t m_previousFrameEnd = 0;

    bool m_previousBoundaryValid = false;
    double m_gapSamples[120]{};
    unsigned int m_gapSampleCount = 0;
    unsigned int m_nextGapSample = 0;
};
