#pragma once

#include <vector>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

// S0.0 scene-streaming diagnostics. Observational only: nothing here changes streaming, scheduling, synchronization or
// resource ownership. Off unless the process starts with ENGINE_STREAMING_TELEMETRY set; disabled, every call is one cached
// flag test and nothing is allocated.
//
// Enabled:
// - metrics are process-wide relaxed atomics (counts, bytes, nanoseconds), written by any thread;
// - EndFrame, called once per Engine frame on the main thread, stores each metric's change during that frame in a
//   preallocated ring, with the unsmoothed frame time;
// - a measurement window (BeginWindow .. ReportWindow) logs totals, the frame-time distribution and the slowest frames
//   with what happened in them. ENGINE_STREAMING_TELEMETRY_CSV=<directory> also writes the window's frames as CSV.
//
// Times are CPU wall-clock time on the calling thread. "Wait" metrics are CPU time blocked on a fence or event, so they
// include GPU execution and queue latency; GPU execution alone comes from the GPU timestamp gauges.
namespace StreamingTelemetry
{
    enum class Metric : std::uint32_t
    {
        // ResourceUploader: one call per UploadBuffer/UploadTexture.
        UploadCalls,
        UploadCallsOffMainThread,
        UploadBytes,
        UploadStagingCreateNs,
        UploadCopyNs,
        UploadWaitNs,
        UploadTotalNs,

        // CommandContext waits (CPU blocked on GPU completion).
        FrameFenceWaitCalls,
        FrameFenceWaitNs,
        GpuIdleWaitCalls,
        GpuIdleWaitNs,

        // Bottom-level acceleration structures (every BLAS recording: initial scene, candidate, rebuild).
        BlasBuilds,
        BlasAllocations,
        BlasResultBytes,
        BlasScratchBytes,
        BlasRecordNs,
        BlasRetirementReleases,

        // Top-level acceleration structures.
        TlasBuilds,
        TlasBuildInstances,
        TlasBuildBytes,
        TlasBuildNs,
        TlasUpdates,
        TlasUpdateInstances,
        TlasUpdateNs,

        // Mesh residency: candidate preparation (renderer), adoption (Engine boundary), automatic scheduling.
        CandidatePrepares,
        CandidateProposals,
        CandidatePrepareNs,
        CandidateSlotWaitNs,
        PublicationAttempts,
        Publications,
        PublicationEntries,
        PublicationNs,
        ResidencyBatchesSubmitted,
        ResidencyBatchEntries,
        ResidencySingleRequests,
        ResidencyAdvanceNs,
        TextureStreamingNs,

        // Publication and candidate detail (nested inside PublicationNs / CandidatePrepareNs; do not add to them).
        PublicationIdentityNs,
        PublicationPollNs,
        PublicationSourceValidationNs,
        PublicationAdoptionNs,
        PublicationApplyNs,
        CandidateBuildNs,
        CandidateRecordNs,

        // Preparation workers: jobs finished, time queued before the worker took them, and time processing.
        MeshJobs,
        MeshJobQueueNs,
        MeshJobWorkNs,
        TextureJobs,
        TextureJobQueueNs,
        TextureJobWorkNs,
        MaterialJobs,
        MaterialJobQueueNs,
        MaterialJobWorkNs,

        // Scene switch (Engine main thread).
        SceneSwitches,
        SceneSwitchNs,
        SceneDrainReleaseNs,
        SceneInitialAsNs,
        SceneInitialAsWaitNs,
        SceneActivatedCallbackNs,
        SceneEditorActivatedNs,
        SceneEnvironmentNs,

        // FileSceneRuntime metadata lookups: each validates the whole scene state (document + mapping).
        ObjectMetadataCalls,
        ObjectMetadataNs,
        SceneDocumentValidationNs,

        // S0.4 import prefetch (inside ResidencyAdvanceNs): service polling, and catalog integration split into cache
        // integration and source-validated GPU geometry preparation.
        MeshPrefetchPollNs,
        MeshPrefetchIntegrations,
        MeshPrefetchCacheNs,
        MeshPrefetchResolveNs,
        MeshPrefetchRequestNs,
        ResidencyDescribeCalls,
        ResidencyDescribeNs,

        // S0.5 asynchronous scene environment: requests, worker time (decode, calibration, importance CDF, staging writes),
        // main-thread resource creation, per-frame command recording (copies and precompute), the GPU work it issued, and
        // publication. Superseded counts requests replaced before publishing; releases count fence-retired owners.
        EnvironmentRequests,
        EnvironmentWorkerNs,
        EnvironmentCreateNs,
        EnvironmentRecordNs,
        EnvironmentRecordFrames,
        EnvironmentCopyBytes,
        EnvironmentWorkUnits,
        EnvironmentPublishNs,
        EnvironmentPublications,
        EnvironmentSuperseded,
        EnvironmentRetirementReleases,

        // S0.7B staged activation: frames spent staging a requested file scene before its switch, and their time.
        SceneStagingSteps,
        SceneStagingNs,

        // S0.8B asynchronous geometry uploads: batches queued, bytes recorded into frames, and the recording time.
        GeometryUploadsQueued,
        GeometryUploadBytes,
        GeometryUploadRecordNs,

        // W6.0 scene documents: files presented to SceneDocumentCache after their consumer read them, cache hits and the
        // exact-content comparison each costs, document copies made for consumers that edit, and every full scene parse
        // (through the cache or not; a write's read-back verification is one).
        SceneDocumentReads,
        SceneDocumentReadBytes,
        SceneDocumentCacheHits,
        SceneDocumentCompareNs,
        SceneDocumentCopies,
        SceneDocumentCopyNs,
        SceneParses,
        SceneParseBytes,
        SceneParseNs,

        // ECS phase 9 (9b-4 measurement): a residency candidate's lookup tables (instance records, triangle slots, slot
        // materials): their GPU storage and staging allocations and the staging fill (nested in CandidateBuildNs), and their
        // bytes; a material-binding publication's tables (records and slot materials, copied, rebuilt and uploaded), their
        // bytes and the publications that built them.
        CandidateTableAllocNs,
        CandidateTableStagingNs,
        CandidateTableBytes,
        BindingTablesNs,
        BindingTableBytes,
        BindingTablePublications,
        // ECS phase 9 (9c-4): drawn spawns. Batches the spawn residency staged, the spawns that became drawn, and the summed time
        // from a spawn's pending presentation to its drawn frame (and frames).
        SpawnResidencyBatches,
        SpawnsDrawn,
        SpawnToDrawnNs,
        SpawnToDrawnFrames,
        // ECS phase 9 (9e-0): incremental candidates that took the changed-only path, those the binding journal could not answer
        // (compared every slot), and copy-path candidates (the changed-only path included).
        CandidatesChangedOnly,
        CandidateJournalMisses,
        CandidatesCopied,
        // ECS phase 9 (9e-0): a mesh source's first use in a validation pass (filesystem resolution, lock and content digest).
        MeshSourceFirstUseNs,
        // ECS phase 9 (9e-0): first uses that reused the cross-pass digest (the locked file unchanged).
        MeshSourceDigestReuses,
        // ECS phase 9 (9e-0): staging ranges taken from the staging ring, and staging that got an upload buffer of its own.
        StagingRingRanges,
        StagingFallbacks,
        // ECS phase 9 (9e-7): batches of batched level commits (9e-8: and unloads).
        LevelCommitBatches,
        LevelUnloadBatches,
        // ECS phase 9 (9e-8): BLAS registry compactions requested and adopted.
        RegistryCompactionRequests,
        RegistryCompactions,
        // ECS phase 9 (9e-0): binding-publication tables taken from the pool, and created.
        PooledTableReuses,
        PooledTableCreations,
        // ECS phase 9 (9f): AIR field resets (a Play-time level load or unload must not add one).
        AirResets,
        // Memory expansion phase C: streamed texture bytes recorded (either queue), and bytes recorded on the copy queue
        // (textures and geometry).
        TextureUploadBytes,
        CopyQueueUploadBytes,
        // CPU time recording streamed texture uploads (staging writes, copies, barriers), either queue.
        TextureUploadRecordNs,

        Count
    };

    // Per-frame maxima and last values: reset by EndFrame, recorded, never summed across frames.
    enum class Gauge : std::uint32_t
    {
        MeshQueueDepth,
        TextureQueueDepth,
        MaterialQueueDepth,
        GpuFrameMicroseconds,
        GpuTlasUpdateMicroseconds,
        Count
    };

    inline constexpr std::size_t MetricCount = static_cast<std::size_t>(Metric::Count);
    inline constexpr std::size_t GaugeCount = static_cast<std::size_t>(Gauge::Count);

    using Clock = std::chrono::steady_clock;

    bool Enabled();

    // Engine startup records its thread, so upload calls from other threads can be counted separately.
    void SetMainThread();
    bool IsMainThread();

    std::atomic<std::uint64_t>& MetricStorage(Metric metric);
    std::atomic<std::uint64_t>& GaugeStorage(Gauge gauge);

    inline void Add(Metric metric, std::uint64_t value)
    {
        if(Enabled())
        {
            MetricStorage(metric).fetch_add(value, std::memory_order_relaxed);
        }
    }

    inline void Raise(Gauge gauge, std::uint64_t value)
    {
        if(!Enabled())
        {
            return;
        }

        auto& storage = GaugeStorage(gauge);
        std::uint64_t current = storage.load(std::memory_order_relaxed);

        while(current < value && !storage.compare_exchange_weak(current, value, std::memory_order_relaxed))
        {
        }
    }

    inline std::uint64_t ElapsedNanoseconds(Clock::time_point start)
    {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
    }

    // A preparation worker took a job: time it spent queued (when its queue time was stamped) and the queue depth then.
    inline void RecordJobStart(Clock::time_point queuedAt, Metric queueWait, Gauge queueDepth, std::uint64_t depth)
    {
        if(!Enabled())
        {
            return;
        }

        if(queuedAt != Clock::time_point{})
        {
            Add(queueWait, ElapsedNanoseconds(queuedAt));
        }

        Raise(queueDepth, depth);
    }

    // Stamps a job's enqueue time (only when enabled, so a disabled process never reads the clock).
    inline Clock::time_point QueueStamp()
    {
        return Enabled() ? Clock::now() : Clock::time_point{};
    }

    // Adds the scope's duration to `duration` and, when given, one to `count`.
    class Scope
    {
    public:
        Scope(Metric duration, Metric count)
            : m_enabled(Enabled()), m_duration(duration), m_count(count), m_hasCount(true)
        {
            if(m_enabled)
            {
                m_start = Clock::now();
            }
        }

        explicit Scope(Metric duration)
            : m_enabled(Enabled()), m_duration(duration), m_count(duration), m_hasCount(false)
        {
            if(m_enabled)
            {
                m_start = Clock::now();
            }
        }

        ~Scope()
        {
            if(!m_enabled)
            {
                return;
            }

            MetricStorage(m_duration).fetch_add(ElapsedNanoseconds(m_start), std::memory_order_relaxed);

            if(m_hasCount)
            {
                MetricStorage(m_count).fetch_add(1, std::memory_order_relaxed);
            }
        }

        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

    private:
        bool m_enabled = false;
        Metric m_duration;
        Metric m_count;
        bool m_hasCount = false;
        Clock::time_point m_start{};
    };

    // Main thread, once per Engine frame: `frameStart` is when this frame began.
    void EndFrame(Clock::time_point frameStart);

    // Starts a new window: clears the frame ring and records the metric baseline.
    void BeginWindow(std::string_view label);

    // Logs the window since BeginWindow, without ending it.
    void ReportWindow(std::string_view label);

    // Current cumulative value (for harness checks).
    std::uint64_t Read(Metric metric);

    // ECS phase 9 (9e-0): individual samples of a phase (one per candidate, poll or publication), so a harness takes medians
    // rather than window sums. Recorded only while telemetry is enabled; owner thread.
    enum class Sample : std::uint32_t
    {
        CandidateObjects,
        CandidateProposals,
        CandidateInstances,
        CandidateSnapshot,
        CandidateTables,
        CandidateTotal,
        CandidateValidate,
        CandidatePoll,
        CandidateAdoptionPrepare,
        CandidateAdopt,
        BindingPrepare,
        BindingPublish,
        // Not a time: the slot count of each candidate (CandidateTotal's sample of the same candidate has the same index).
        CandidateSlots,
        // Not a time: the proposal count of each residency candidate.
        CandidateProposalCount,
        // The part of a candidate's preparation (proposals) and of a validation spent on mesh sources' first use in the pass.
        CandidateProposalSources,
        CandidateValidateSources,
        // ECS phase 9 (9e-7): one batched level commit's batch (9e-8: and an unload's).
        LevelCommitBatch,
        LevelUnloadBatch,
        // The parts of one level batch, in order (CommitObjects is a count, not a time): checks; looking up each object's
        // materials; joining the material table; slots; parent links; the document; ids and bindings; the registry; the object
        // tree; the remaining tables. Then what the Engine does with the batch: the Editor, the Play session, queueing its meshes.
        CommitObjects,
        CommitChecks,
        CommitMaterials,
        CommitAdmission,
        CommitSlots,
        CommitParents,
        CommitDocument,
        CommitMapping,
        CommitRegistry,
        CommitTree,
        CommitTables,
        CommitEditor,
        CommitSession,
        CommitMeshQueue,
        // A batch joining a running game (CommitSession's parts).
        SessionInputs,
        SessionBodies,
        SessionDocument,
        SessionSnapshot,
        SessionMembership,
        SessionApply,
        SessionScripts,
        // Staging one level on the loader's worker: its bytes, the decode (JSON or cooked), the save baseline of a cooked one,
        // composing its slice, its reference lists, and the component check.
        StageRead,
        StageDecode,
        StageBaseline,
        StageCompose,
        StageReferences,
        StageChecks,
        // CommitMaterials' parts: checking a batch's distinct meshes, finding their loaded geometry, and finding its materials.
        LookupMeshCheck,
        LookupMeshFind,
        LookupMaterial,
        // One walk over every mesh object of the scene, and how many it found (a count).
        MeshObjectWalk,
        MeshObjectWalkCount,
        // A mesh batch: staging it, from its submission to its publication (time, then boundaries tried: a count), and the
        // triangles of its new acceleration structures (a count).
        ResidencyGather,
        ResidencyStage,
        ResidencyPrepare,
        ResidencyPublish,
        ResidencyInFlight,
        ResidencyBoundaries,
        CandidateNewTriangles,
        // Recording a batch's acceleration structures: waiting for and opening its command list, the driver's size queries, new
        // memory blocks, the build calls, and the submission; and new buffers for the candidate's tables.
        CandidateOpenList,
        BlasSizes,
        PoolBlockCreate,
        BlasBuildCalls,
        CandidateSubmit,
        CandidateTableCreate,
        // The rest of a batch's preparation: checking its sources, its selection mask, waiting for a command list slot, and recording
        // and closing the list.
        PrepareSources,
        PrepareSelectionMask,
        CandidateSlotWait,
        CandidateRecord,
        CandidateCloseList,
        // Of recording, a new TLAS; of opening a list, its allocator and list reset and the pending texture activations.
        CandidateTopLevel,
        ListReset,
        ListActivations,

        Count
    };

    void AddSample(Sample sample, std::uint64_t nanoseconds);
    std::vector<std::uint64_t> ReadSamples(Sample sample);
    void ClearSamples();
    const char* SampleName(Sample sample);
    // The samples since BeginFrameSamples, summed by name, those of 50 us and more ("name=us ..."); empty when disabled.
    void BeginFrameSamples();
    std::string DescribeFrameSamples();

    // Records the time since construction as one sample (when enabled).
    class SampleScope
    {
    public:
        explicit SampleScope(Sample sample) noexcept
            : m_sample(sample), m_enabled(Enabled()), m_start(m_enabled ? Clock::now() : Clock::time_point{})
        {
        }

        ~SampleScope()
        {
            if(m_enabled)
            {
                AddSample(m_sample, static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - m_start).count()));
            }
        }

        SampleScope(const SampleScope&) = delete;
        SampleScope& operator=(const SampleScope&) = delete;

    private:
        Sample m_sample;
        bool m_enabled;
        Clock::time_point m_start;
    };

    // Consecutive phases of one operation: each Mark records the time since the previous one (or construction) as `sample`.
    class PhaseClock
    {
    public:
        PhaseClock() noexcept
            : m_enabled(Enabled()), m_start(m_enabled ? Clock::now() : Clock::time_point{}), m_last(m_start)
        {
        }

        void Mark(Sample sample) noexcept
        {
            if(m_enabled)
            {
                const auto now = Clock::now();
                AddSample(sample, static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - m_last).count()));
                m_last = now;
            }
        }

        void Total(Sample sample) noexcept
        {
            if(m_enabled)
            {
                AddSample(sample, static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - m_start).count()));
            }
        }

    private:
        bool m_enabled;
        Clock::time_point m_start;
        Clock::time_point m_last;
    };

    const char* MetricName(Metric metric);
    const char* GaugeName(Gauge gauge);
}
