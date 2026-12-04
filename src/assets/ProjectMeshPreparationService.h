#pragma once

#include "assets/ProjectMeshCPUCache.h"
#include "assets/ProjectAssetResolver.h"
#include "assets/ModelImporter.h"
#include "assets/CookedMeshProvider.h"

#include <atomic>
#include <memory>
#include <optional>

// Owner-thread API; CPU inputs only. Jobs run on the shared JobPool (mesh loading design §6.2): each FBX job resolves, pins,
// digests and imports (or verifies a CPU cache hit) in one go. Completions never authorize GPU upload or residency.
// Consumers must repeat source and scene-binding validation.
class ProjectMeshPreparationService
{
public:
    void RestrictToArchive() noexcept { m_archiveOnly=true; }
    struct Limits
    {
        size_t requests = 512; // Includes delivered, consumer-held cancellation tokens.
        size_t pending = 256; // Accepted jobs not finished yet (waiting here or in the pool, or running).
        size_t concurrent = 0; // Jobs handed to the JobPool at once; 0 = the pool's worker count.
        size_t completed = 64; // Running jobs plus finished ones not delivered by Poll yet; at the limit no further job starts.
        size_t sourceBytes = 32 * 1024 * 1024;
        size_t geometryBytes = 128 * 1024 * 1024;
        // One job's largest estimated peak: an FBX job reserves 12 x its source + 8 MiB (P0 measured ~10x), capped here;
        // a cooked job reserves all of it. Also the pool's admission size for the job.
        size_t preparationBytes = 384 * 1024 * 1024;
        // Estimates of queued and running jobs plus finished geometry no consumer has handed to IntegrateCache yet.
        size_t retainedBytes = 2048ull * 1024 * 1024;
    };

    enum class Status
    {
        Accepted, Available, Pending, Retry, Invalid, Failed, Stale, Canceled,
        Missing, Unsupported, IncompatibleCook, Corrupt, IOFailure, AdmissionLimit,
        AllocationFailure, IdentityFailure
    };

    enum class PreparationMode { Geometry, MetadataOnly };

    struct CookedRequest
    {
        std::shared_ptr<const CookedMeshSource::Provider> provider;
        AssetID asset;
        std::uint64_t generation = 0;
        PreparationMode mode = PreparationMode::Geometry;
    };

    struct Identity
    {
        MeshPreparationSourceKind sourceKind = MeshPreparationSourceKind::FBX;
        PreparationMode mode = PreparationMode::Geometry;
        std::shared_ptr<const CookedMeshSource::AssetEvidence> cooked;

        std::filesystem::path project;
        std::filesystem::path path;
        std::string assetID;
        std::string sourceIdentity; // File ID, size and last-write time captured under a read pin.
        std::string digest; // Filled on the worker, never hashed on the owner thread.
        std::uint32_t importerRevision = ModelImporter::kImportRevision;
        MeshUVOrientation uvPolicy = MeshUVOrientation::FlipV;
        MeshImportUnits units;
        bool operator==(const Identity&) const = default;
        ProjectMeshCPUCache::Key CacheKey() const;
    };

    struct RequestResult
    {
        Status status = Status::Invalid;
        std::uint64_t ticket = 0;
        std::string error;
    };

    // A job's charge against the preparation budget (Limits::retainedBytes); released when its last holder goes.
    struct Reservation;

    struct Completion
    {
        Status status = Status::Pending;
        Identity identity;
        std::uint64_t ticket = 0;
        std::uint64_t generation = 0;
        std::shared_ptr<const ImportedMesh> geometry;
        std::shared_ptr<const CookedMesh::MetadataSnapshot> metadata;
        std::shared_ptr<const CookedMeshSource::Provider> provider;
        std::shared_ptr<const std::atomic_bool> current;
        std::string error;
        bool cacheHit = false;
        // The budget charge of geometry/metadata. IntegrateCache releases it: from then on the CPU cache accounts the
        // geometry (cached, or pinned outside the cache by a consumer such as the scene catalog), so geometry a consumer
        // keeps for the scene's lifetime no longer holds back the preparation of further meshes.
        std::shared_ptr<Reservation> reservation;
    };

    ProjectMeshPreparationService();
    ~ProjectMeshPreparationService();
    ProjectMeshPreparationService(const ProjectMeshPreparationService&) = delete;
    ProjectMeshPreparationService& operator=(const ProjectMeshPreparationService&) = delete;

    bool Start(const Limits& limits, std::string& error);
    void Shutdown(); // Cancels subscribers and queued jobs, then waits for any running (noninterruptible) import.
    std::uint64_t Generation() const;
    void Invalidate();
    void Cancel(std::uint64_t ticket);
    // Cheap on the owner thread: registry lookups and one file attribute query. With `cache`, a CPU cache entry for the same
    // source (path, size, last-write time) is handed to the job, which delivers it as a hit once the source digest matches.
    RequestResult Request(const ProjectPaths& paths, const ProjectAssetRegistry& registry,
        const AssetID& asset, std::uint64_t generation, ProjectMeshCPUCache* cache = nullptr);
    // Development/diagnostic selection only. Same worker/queues/cache; no FBX fallback.
    RequestResult RequestCooked(const CookedRequest& request, ProjectMeshCPUCache& cache);
    Completion PollCooked(std::uint64_t ticket);
    Status ValidateCookedCompletion(const Completion& completion, std::string& error) const;
    // No hashing, importing or GPU work occurs here. Poll Pending tickets again. `cache` is unused (hits are found at
    // Request time); kept for callers.
    Completion Poll(std::uint64_t ticket, const ProjectPaths& paths,
        const ProjectAssetRegistry& registry, ProjectMeshCPUCache& cache);
    bool IsCurrent(const Completion& completion) const;
    // Optional owner-thread cache integration, after successful Poll validation.
    // Caller must still perform final source validation before any future GPU use.
    bool IntegrateCache(Completion& completion, ProjectMeshCPUCache& cache, std::string& error);
    size_t RetainedBytes() const;
#ifndef NDEBUG
    // Read-only phase observation for deterministic lifecycle diagnostics.
    enum class DiagnosticStage { Missing, Queued, Running, Completed };
    DiagnosticStage ObserveDiagnosticStage(std::uint64_t ticket) const;
#endif
    static std::string InspectSourceIdentity(const std::filesystem::path& path);

private:
    bool m_archiveOnly = false;
    struct State;
    std::unique_ptr<State> m_state;
};
