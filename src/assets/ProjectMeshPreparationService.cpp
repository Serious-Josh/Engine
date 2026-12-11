#include "assets/ProjectMeshPreparationService.h"
#include "assets/ProjectMeshDiskCache.h"
#include "assets/SourceDigestMemo.h"
#include "Core/JobPool.h"
#include "Renderer/Mesh.h"
#include "Renderer/Vertex.h"
#include "Debug/MeshLoadTiming.h"
#include "Debug/StreamingTelemetry.h"
#include "Renderer/Preview/MaterialThumbnailValidation.h"

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <Windows.h>

namespace
{
    using PreparationStatus = ProjectMeshPreparationService::Status;

    PreparationStatus MapStatus(CookedMeshSource::Status status)
    {
        using S = CookedMeshSource::Status;
        using P = PreparationStatus;

        switch(status)
        {
            case S::Success: return P::Available;
            case S::Missing: return P::Missing;
            case S::Stale: return P::Stale;
            case S::Corrupt: return P::Corrupt;
            case S::Unsupported: return P::Unsupported;
            case S::IncompatibleCook: return P::IncompatibleCook;
            case S::IOFailure: return P::IOFailure;
            case S::AdmissionLimit: return P::AdmissionLimit;
            case S::AllocationFailure: return P::AllocationFailure;
            case S::IdentityFailure: return P::IdentityFailure;
        }

        return P::Failed;
    }

    PreparationStatus MapStatus(CookedMesh::Status status)
    {
        using S = CookedMesh::Status;
        using P = PreparationStatus;

        switch(status)
        {
            case S::Success: return P::Available;
            case S::Corrupt: return P::Corrupt;
            case S::Unsupported: return P::Unsupported;
            case S::IncompatibleCook: return P::IncompatibleCook;
            case S::AdmissionLimit: return P::AdmissionLimit;
            case S::AllocationFailure: return P::AllocationFailure;
            case S::IdentityFailure: return P::IdentityFailure;
        }

        return P::Failed;
    }

    PreparationStatus CheckCooked(const CookedMeshSource::Provider& provider,
        const CookedMeshSource::AssetEvidence& evidence, std::string& error)
    {
        if(provider.Mapping() != evidence.mapping)
        {
            error = "Cooked completion belongs to a different provider mapping.";
            return PreparationStatus::Stale;
        }

        const auto current = provider.CheckCurrent();

        if(current.status != CookedMeshSource::Status::Success)
        {
            error = current.message;
            return current.status == CookedMeshSource::Status::Missing ? PreparationStatus::Stale : MapStatus(current.status);
        }

        const auto lookup = provider.Lookup(evidence.assetID);

        if(lookup.status != CookedMeshSource::Status::Success || *lookup.evidence != evidence)
        {
            error = "Cooked AssetID, compatibility, payload or recipe mapping changed.";
            return PreparationStatus::Stale;
        }

        return PreparationStatus::Available;
    }

    std::string CookedDigest(const CookedMesh::Evidence& evidence)
    {
        std::string result;
        constexpr char hex[] = "0123456789abcdef";

        for(auto byte : evidence.payloadSHA256)
        {
            result += hex[byte >> 4];
            result += hex[byte & 15];
        }

        return result;
    }

    struct SourcePin
    {
        HANDLE handle = INVALID_HANDLE_VALUE;

        explicit SourcePin(const std::filesystem::path& path)
        {
            handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);

            if (handle == INVALID_HANDLE_VALUE)
            {
                throw std::runtime_error("Cannot pin mesh source against writes/deletion.");
            }
        }

        ~SourcePin() { CloseHandle(handle); }
        SourcePin(const SourcePin&) = delete;
        SourcePin& operator=(const SourcePin&) = delete;

        std::string Identity(size_t sourceLimit) const
        {
            BY_HANDLE_FILE_INFORMATION info{};

            if (!GetFileInformationByHandle(handle, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            {
                throw std::runtime_error("Cannot inspect mesh source identity.");
            }

            const auto size = (std::uint64_t(info.nFileSizeHigh) << 32) | info.nFileSizeLow;

            if (!size || size > sourceLimit)
            {
                throw std::runtime_error("Mesh source exceeds the configured source-file limit or is empty.");
            }

            // The same identity the process-wide digest memo uses (P4), so consumers can look digests up by it.
            return SourceDigestMemo::Identity(handle);
        }
    };

    std::string Digest(const std::filesystem::path& path)
    {
        MaterialThumbnailValidation validation;
        return validation.Digest(path);
    }

    using Reservation = ProjectMeshPreparationService::Reservation;

    struct GeometryLease
    {
        // Main-thread cache hits borrow immutable storage; imports own their buffers.
        std::shared_ptr<Reservation> reservation;
        std::shared_ptr<const ImportedMesh> cached;
        ImportedMesh imported;
    };

    struct CookedCPULease
    {
        std::shared_ptr<Reservation> reservation;
        std::shared_ptr<const ImportedMesh> geometry;
    };

    struct CookedMetadataLease
    {
        std::shared_ptr<Reservation> reservation;
        std::shared_ptr<const CookedMesh::MetadataSnapshot> metadata;
    };

    // P0 diagnostics: one worker stage's time split (mesh loading design §8).
    struct JobTiming
    {
        double startedAt = 0.0;
        double pinMilliseconds = 0.0;
        double digestMilliseconds = 0.0;
        double verifyMilliseconds = 0.0;
        // Persistent cache (P3): reading and decoding the entry, hit or not.
        double diskMilliseconds = 0.0;
        bool diskHit = false;
        MeshLoadTiming::ImportSplit import;
        std::uint64_t commitPeakBytes = 0;

        void Report(const char* stage, const std::filesystem::path& path, size_t resultBytes, bool succeeded) const
        {
            std::error_code ignored;
            const auto sourceBytes = std::filesystem::file_size(path, ignored);
            const double toMiB = 1.0 / (1024.0 * 1024.0);
            const double conversionOnly = import.convertMilliseconds - import.tangentMilliseconds;
            char text[640]{};
            std::snprintf(text, sizeof(text), "job|%s|%s|t=%.2f|ok=%d|sourceMiB=%.2f|pinMs=%.2f|digestMs=%.2f|diskMs=%.2f|"
                "parseMs=%.2f|convertMs=%.2f|tangentMs=%.2f|flattenMs=%.2f|verifyMs=%.2f|totalMs=%.2f|meshes=%llu|"
                "assimpMiB=%.1f|commitPeakMiB=%.1f|resultMiB=%.1f", diskHit ? "disk" : stage, path.filename().string().c_str(),
                startedAt, succeeded ? 1 : 0, double(sourceBytes) * toMiB, pinMilliseconds, digestMilliseconds,
                diskMilliseconds, import.parseMilliseconds, conversionOnly, import.tangentMilliseconds,
                import.flattenMilliseconds, verifyMilliseconds, MeshLoadTiming::Since() - startedAt,
                static_cast<unsigned long long>(import.meshes), double(import.assimpSceneBytes) * toMiB,
                double(commitPeakBytes) * toMiB, double(resultBytes) * toMiB);
            MeshLoadTiming::Log(text);
        }
    };
}

// A job's charge against the service budget (Limits::retainedBytes): its estimated peak while it is queued or running, then
// the bytes of the geometry it produced. The worker resizes it before it publishes Done under the state lock; after that only
// the owner thread touches it (IntegrateCache).
struct ProjectMeshPreparationService::Reservation
{
    std::shared_ptr<std::atomic_size_t> accounting;
    size_t bytes = 0;

    ~Reservation()
    {
        if (accounting)
        {
            accounting->fetch_sub(bytes);
        }
    }

    // Usually shrinks the estimate to the retained bytes. A result above the estimate (a cache hit's verification job, or an
    // estimate that was too low) grows the charge instead.
    void Reduce(size_t retained)
    {
        if (retained <= bytes)
        {
            accounting->fetch_sub(bytes - retained);
        }
        else
        {
            accounting->fetch_add(retained - bytes);
        }

        bytes = retained;
    }
};

namespace
{
    // Mesh loading P0 (measured on Foliage): a FBX import peaks at about 10x its source size (Assimp scene, converted meshes,
    // flattened copy). The estimate adds 20 % and a floor so small files still reserve their fixed overheads.
    constexpr size_t EstimatePerSourceByte = 12;
    constexpr size_t EstimateFloorBytes = 8 * 1024 * 1024;
    constexpr size_t VerificationBytes = 1024 * 1024;

    std::string RequestMemoKey(const std::filesystem::path& requestPath, std::uint64_t size, const FILETIME& lastWrite)
    {
        return requestPath.string() + "|" + std::to_string(size) + ":" + std::to_string(lastWrite.dwHighDateTime) + ":" +
            std::to_string(lastWrite.dwLowDateTime);
    }
}

struct ProjectMeshPreparationService::State
{
    enum class Stage { Queued, Running, Done };

    struct Job
    {
        Identity identity;
        Stage stage = Stage::Queued;
        Status status = Status::Pending;
        bool cacheHit = false;
        // Done: the result. Before that, for an owner-thread CPU cache hit: the cached geometry the worker verifies.
        std::shared_ptr<const ImportedMesh> geometry;
        std::string cachedDigest;
        std::shared_ptr<const CookedMesh::MetadataSnapshot> metadata;
        std::shared_ptr<const CookedMeshSource::Provider> provider;
        std::shared_ptr<Reservation> reservation;
        std::string error;
        // FBX: what the owner thread captured from the registry. The job resolves, canonicalizes and pins from it, so the
        // owner thread never touches the source file beyond one attribute query.
        std::filesystem::path projectRoot;
        std::optional<AssetRecord> record; // FBX only.
        std::filesystem::path requestPath; // Project root / registered relative path, not canonical.
        std::string memoKey;               // requestPath + size + last-write time seen at Request (CPU cache memo).
        size_t peakBytes = 0;
        StreamingTelemetry::Clock::time_point queuedAt{}; // S0.0 diagnostics.

        bool SameRequest(const Job& other) const
        {
            if (identity.sourceKind != other.identity.sourceKind)
            {
                return false;
            }

            if (identity.sourceKind == MeshPreparationSourceKind::Cooked)
            {
                return identity == other.identity;
            }

            return identity.assetID == other.identity.assetID && identity.units == other.identity.units &&
                identity.uvPolicy == other.identity.uvPolicy && identity.importerRevision == other.identity.importerRevision &&
                requestPath == other.requestPath;
        }
    };

    struct Subscriber
    {
        std::shared_ptr<Job> job;
        std::shared_ptr<std::atomic_bool> current;
        std::uint64_t generation;
    };

    Limits limits;
    const std::thread::id owner = std::this_thread::get_id();
    std::shared_ptr<std::atomic_size_t> bytes = std::make_shared<std::atomic_size_t>(0);
    std::mutex mutex;
    JobPool::Pool* pool = nullptr;
    size_t concurrency = 1;
    size_t running = 0; // Jobs handed to the pool whose Execute has not finished.
    std::vector<JobPool::Handle> inflight;
    std::deque<std::shared_ptr<Job>> queue; // Accepted, not yet handed to the pool.
    std::vector<std::weak_ptr<Job>> jobs;
    std::map<std::uint64_t, Subscriber> subscribers;
    std::map<std::uint64_t, std::weak_ptr<std::atomic_bool>> tokens;
    // Owner thread: CPU cache keys of delivered FBX completions, by request memo key (path, size, last-write time). Lets a
    // Request find a CPU cache hit without hashing; the worker still verifies the digest before the hit is delivered.
    std::map<std::string, ProjectMeshCPUCache::Key> cacheKeys;

    std::uint64_t generation = 1;
    std::uint64_t nextTicket = 1;
    bool started = false;
    bool accepting = false;
    bool stop = false;

    bool OnOwner() const { return owner == std::this_thread::get_id(); }

    bool Wanted(const std::shared_ptr<Job>& job) const
    {
        return std::any_of(subscribers.begin(), subscribers.end(), [&](const auto& entry)
        {
            return entry.second.job == job;
        });
    }

    size_t Completed() const
    {
        size_t count = 0;

        for (const auto& weak : jobs)
        {
            if (const auto job = weak.lock(); job && job->stage == Stage::Done)
            {
                ++count;
            }
        }

        return count;
    }

    // Caller holds `mutex`. Hands queued jobs to the shared pool while fewer than `concurrency` are there and fewer than
    // `limits.completed` finished jobs wait for delivery (backpressure). The pool's own memory gate then admits each job by
    // its estimated peak. A pool entry holds only a weak reference: a job nobody wants any more is skipped when it starts.
    void Dispatch()
    {
        std::erase_if(inflight, [](const JobPool::Handle& handle) { return handle.Finished(); });

        // Running jobs count against the completed limit too: each becomes an undelivered completion when it finishes.
        while (!stop && !queue.empty() && running < concurrency && running + Completed() < limits.completed)
        {
            auto job = queue.front();
            queue.pop_front();

            if (!Wanted(job))
            {
                continue;
            }

            std::weak_ptr<Job> weak = job;
            inflight.push_back(pool->Submit(JobPool::Priority::Load, job->peakBytes, [this, weak](const JobPool::Context&)
            {
                Execute(weak);
            }));
            ++running;
        }
    }

    RequestResult Submit(std::shared_ptr<Job> candidate, std::uint64_t generation)
    {
        std::lock_guard lock(mutex);
        std::erase_if(tokens, [](const auto& entry) { return entry.second.expired(); });
        std::erase_if(jobs, [](const auto& weak) { return weak.expired(); });

        if (tokens.size() >= limits.requests || nextTicket == UINT64_MAX)
        {
            return {Status::Retry, 0, "Mesh subscriber capacity exhausted."};
        }

        std::shared_ptr<Job> job;
        size_t pending = 0;

        for (const auto& weak : jobs)
        {
            if (const auto existing = weak.lock())
            {
                if (existing->stage != Stage::Done)
                {
                    ++pending;
                }

                if (existing->SameRequest(*candidate) && Wanted(existing))
                {
                    job = existing;
                }
            }
        }

        bool created = false;

        if (!job)
        {
            const size_t accounted = bytes->load();
            const size_t estimate = candidate->peakBytes;
            const bool overBudget = estimate > limits.retainedBytes || accounted > limits.retainedBytes - estimate;

            if (overBudget && jobs.empty())
            {
                // Nothing this service holds can release budget: every accounted byte belongs to completions that a
                // consumer kept without handing them to IntegrateCache. Waiting would never end, so refuse for good.
                return {Status::AdmissionLimit, 0, "Mesh preparation budget exhausted by geometry held outside the CPU "
                    "cache (" + std::to_string(accounted >> 20) + " MiB accounted, this job needs " +
                    std::to_string(estimate >> 20) + " MiB of " + std::to_string(limits.retainedBytes >> 20) +
                    " MiB); no import can free it."};
            }

            if (pending >= limits.pending || Completed() >= limits.completed || overBudget)
            {
                return {Status::Retry, 0, "Mesh pending/completed capacity or consumer-held memory budget exhausted."};
            }

            job = std::move(candidate);
            job->reservation = std::make_shared<Reservation>();
            job->reservation->accounting = bytes;
            job->reservation->bytes = job->peakBytes;
            bytes->fetch_add(job->peakBytes);
            jobs.push_back(job);
            created = true;
        }

        const auto ticket = nextTicket++;
        auto current = std::make_shared<std::atomic_bool>(true);
        tokens.emplace(ticket, current);

        try
        {
            subscribers.emplace(ticket, Subscriber{job, current, generation});

            if (created)
            {
                job->queuedAt = StreamingTelemetry::QueueStamp();
                queue.push_back(job);
            }
        }
        catch (...)
        {
            tokens.erase(ticket);
            subscribers.erase(ticket);
            throw;
        }

        Dispatch();
        return {job->stage == Stage::Done && (job->geometry || job->metadata) ? Status::Available : Status::Accepted, ticket, {}};
    }

    void PrepareCooked(const std::shared_ptr<Job>& job, Status& status, std::string& error,
        std::shared_ptr<const ImportedMesh>& geometry, std::shared_ptr<const CookedMesh::MetadataSnapshot>& metadata,
        size_t& retained)
    {
        status = CheckCooked(*job->provider, *job->identity.cooked, error);
        if(status != Status::Available) { return; }
        CookedMesh::Policy policy;
        policy.maxDecodedBytes = limits.geometryBytes;
        auto acquired = job->provider->Acquire(job->identity.cooked->assetID, policy);

        if(acquired.status != CookedMeshSource::Status::Success)
        {
            status = MapStatus(acquired.status);
            error = acquired.message;
            return;
        }

        if(acquired.lease->Evidence() != *job->identity.cooked)
        {
            status = Status::Stale;
            error = "Acquired payload evidence differs from the requested cooked mapping.";
            return;
        }

        auto lease = std::make_shared<CookedCPULease>();
        lease->reservation = job->reservation;
        const auto snapshot = acquired.lease->Metadata();

        if(job->identity.mode == PreparationMode::Geometry)
        {
            if(job->cacheHit)
            {
                lease->geometry = job->geometry;
            }
            else
            {
                const auto decoded = CookedMesh::Decode(acquired.lease->Bytes(), policy);

                if(decoded.status != CookedMesh::Status::Success)
                {
                    status = MapStatus(decoded.status);
                    error = decoded.message;
                    return;
                }

                if(decoded.evidence != job->identity.cooked->payload)
                {
                    status = Status::Corrupt;
                    error = "Decoded cooked identity differs from requested payload evidence.";
                    return;
                }

                lease->geometry = decoded.geometry;
            }

            if(lease->geometry->vertices.size() != snapshot->vertexCount || lease->geometry->indices.size() != snapshot->indexCount ||
                lease->geometry->metadata != snapshot->metadata ||
                lease->geometry->boundsMin.x != snapshot->boundsMin.x ||
                lease->geometry->boundsMin.y != snapshot->boundsMin.y ||
                lease->geometry->boundsMin.z != snapshot->boundsMin.z ||
                lease->geometry->boundsMax.x != snapshot->boundsMax.x ||
                lease->geometry->boundsMax.y != snapshot->boundsMax.y ||
                lease->geometry->boundsMax.z != snapshot->boundsMax.z)
            {
                status = Status::Corrupt;
                error = "Cached/decoded cooked geometry differs from exact payload metadata.";
                return;
            }
        }

        retained = sizeof(CookedCPULease) + sizeof(CookedMetadataLease) + sizeof(CookedMesh::MetadataSnapshot) + 256 +
            ProjectMeshCPUCache::MetadataBytes(snapshot->metadata);

        if(retained > limits.preparationBytes)
        {
            status = Status::AdmissionLimit;
            error = "Cooked retained metadata exceeds service allocation limits.";
            return;
        }

        if(lease->geometry)
        {
            const auto geometryBytes = ProjectMeshCPUCache::GeometryBytes(*lease->geometry);

            if(geometryBytes > limits.geometryBytes || geometryBytes > limits.preparationBytes - retained)
            {
                status = Status::AdmissionLimit;
                error = "Cooked retained geometry exceeds service allocation limits.";
                return;
            }

            retained += geometryBytes;
        }

        acquired.lease.reset(); // Do not retain encoded bytes with completion/cache output.
        status = CheckCooked(*job->provider, *job->identity.cooked, error);
        if(status != Status::Available) { return; }
        auto metadataLease = std::make_shared<CookedMetadataLease>();
        metadataLease->reservation = job->reservation;
        metadataLease->metadata = snapshot;
        metadata = {metadataLease, snapshot.get()};
        if(lease->geometry) { geometry = {lease, lease->geometry.get()}; }
    }

    // One FBX job, start to finish on a pool worker: resolve the captured registry record, pin and identify the source, digest
    // it once, then either verify an owner-thread CPU cache hit against that digest, decode the persistent cache entry for
    // that digest (Cache/Meshes), or import and queue the entry's write. The live registry, cache, scene and renderer are
    // never accessed; the owner thread revalidates everything on delivery.
    void PrepareFBX(Job& job, Identity& identity, const std::shared_ptr<const ImportedMesh>& cached, Status& status,
        std::shared_ptr<const ImportedMesh>& geometry, size_t& retainedBytes, JobTiming& timing)
    {
        std::optional<MeshLoadTiming::AddScope> pinTiming(std::in_place, timing.pinMilliseconds);
        ProjectAssetRegistry single;

        if (!job.record || !single.Register(*job.record))
        {
            status = Status::Invalid;
            throw std::runtime_error("Mesh request requires an accessible registered FBX within the project.");
        }

        const auto resolved = ProjectAssetResolver::Resolve(ProjectPaths(job.projectRoot), single, job.record->id);

        if (resolved.status != AssetAvailability::Available || _wcsicmp(resolved.resolvedPath.extension().c_str(), L".fbx") != 0)
        {
            status = Status::Invalid;
            throw std::runtime_error("Mesh request requires an accessible registered FBX within the project.");
        }

        SourcePin source(resolved.resolvedPath);
        identity.project = std::filesystem::canonical(job.projectRoot);
        identity.path = std::filesystem::canonical(resolved.resolvedPath);
        identity.sourceIdentity = source.Identity(limits.sourceBytes);
        pinTiming.reset();

        {
            // Once per process for this file identity (P4); later consumers read it from the memo under their own pins.
            const MeshLoadTiming::AddScope digestTiming(timing.digestMilliseconds);
            identity.digest = SourceDigestMemo::Digest(identity.path, source.handle);
        }

        if (cached && identity.digest == job.cachedDigest)
        {
            auto lease = std::make_shared<GeometryLease>();
            lease->reservation = job.reservation;
            lease->cached = cached;
            geometry = std::shared_ptr<const ImportedMesh>(lease, lease->cached.get());
            retainedBytes = ProjectMeshCPUCache::GeometryBytes(*geometry);
            return;
        }

        auto lease = std::make_shared<GeometryLease>();
        lease->reservation = job.reservation;
        const auto diskEntry = ProjectMeshDiskCache::EntryPath(identity.project, identity.digest, identity.importerRevision,
            identity.uvPolicy, identity.units, ModelImporter::LevelFilesDigest(identity.path));

        if (ProjectMeshDiskCache::Enabled())
        {
            const MeshLoadTiming::AddScope diskTiming(timing.diskMilliseconds);

            if (auto stored = ProjectMeshDiskCache::Read(diskEntry, limits.geometryBytes))
            {
                lease->imported = std::move(*stored);
                timing.diskHit = true;
            }
        }

        if (!timing.diskHit)
        {
            const MeshLoadTiming::CommitPeakSampler commitPeak;
            MeshLoadTiming::BeginImport();
            // ModelImporter uses a separate Assimp::Importer per call;
            // it installs no global logger, IO handler, or shared scene.
            lease->imported = ModelImporter::LoadFlattened(identity.path, identity.uvPolicy, limits.geometryBytes, identity.units);
            timing.import = MeshLoadTiming::TakeImport();
            timing.commitPeakBytes = commitPeak.PeakGrowthBytes();
        }

        // Off the main thread: the upload would otherwise compute the silhouette edges and clusters (CreateProjectMesh).
        {
            auto& imported = lease->imported;

            // First: it reorders the triangles.
            if (RayClusters::Enabled())
            {
                const auto build = [](auto& geometry, const std::vector<MeshSubmesh>& submeshes)
                {
                    geometry.rayClusters = std::make_shared<RayClusters>(
                        RayClusters::Build(geometry.vertices, geometry.indices, submeshes));
                };
                build(imported, imported.metadata.submeshes);

                for (ImportedMeshLevel& level : imported.coarserLevels)
                {
                    build(level, level.submeshes);
                }
            }

            // The cook carries it, but Mega Geometry reorders the triangles (and older cache entries lack it).
            if (RayClusters::Enabled() ||
                !imported.displacementAdjacency.Matches(imported.vertices.size(), imported.indices.size()))
            {
                imported.displacementAdjacency = BuildMeshDisplacementAdjacency(imported.vertices, imported.indices);
            }

            imported.silhouetteEdges = Mesh::CalculateSilhouetteEdges(imported.vertices.data(), imported.vertices.size(),
                CreateVertexLayout(), imported.indices.data(), imported.indices.size());

            for (ImportedMeshLevel& level : imported.coarserLevels)
            {
                level.silhouetteEdges = Mesh::CalculateSilhouetteEdges(level.vertices.data(), level.vertices.size(),
                    CreateVertexLayout(), level.indices.data(), level.indices.size());
            }

            if (MeshClusters::Enabled())
            {
                imported.clusters = BuildMeshClusters(imported.vertices, imported.indices, imported.metadata.submeshes,
                    imported.levelMorph);

                for (ImportedMeshLevel& level : imported.coarserLevels)
                {
                    level.clusters = BuildMeshClusters(level.vertices, level.indices, level.submeshes, level.levelMorph);
                }
            }
        }

        if (ProjectMeshCPUCache::GeometryBytes(lease->imported) > limits.geometryBytes)
        {
            throw std::runtime_error("Prepared mesh exceeds the configured geometry limit.");
        }

        std::optional<MeshLoadTiming::AddScope> verifyTiming(std::in_place, timing.verifyMilliseconds);

        // The pin has excluded writers since the digest, so the same identity means the same bytes (P4: no second digest).
        if (source.Identity(limits.sourceBytes) != identity.sourceIdentity)
        {
            status = Status::Stale;
            throw std::runtime_error("Mesh source changed during import.");
        }

        verifyTiming.reset();
        geometry = std::shared_ptr<const ImportedMesh>(lease, &lease->imported);
        retainedBytes = ProjectMeshCPUCache::GeometryBytes(*geometry);

        if (!timing.diskHit && ProjectMeshDiskCache::Enabled())
        {
            // Off the Load path: the entry is written by a Background job, which keeps this geometry (and its reservation)
            // until it is done. A write that is cancelled at exit or fails only costs a later import.
            const size_t geometryLimit = limits.geometryBytes;
            pool->Submit(JobPool::Priority::Background, retainedBytes,
                [geometry, diskEntry, geometryLimit](const JobPool::Context&)
                {
                    ProjectMeshDiskCache::Write(diskEntry, *geometry, geometryLimit);
                });
        }
    }

    void Execute(const std::weak_ptr<Job>& weak)
    {
        const auto job = weak.lock();
        Identity identity;
        std::shared_ptr<const ImportedMesh> cached;

        {
            std::lock_guard lock(mutex);

            if (stop || !job || !Wanted(job))
            {
                --running;
                Dispatch();
                return;
            }

            job->stage = Stage::Running;
            identity = job->identity;
            cached = job->geometry;
            StreamingTelemetry::RecordJobStart(job->queuedAt, StreamingTelemetry::Metric::MeshJobQueueNs,
                StreamingTelemetry::Gauge::MeshQueueDepth, queue.size() + running);
        }

        const StreamingTelemetry::Scope workTiming(StreamingTelemetry::Metric::MeshJobWorkNs,
            StreamingTelemetry::Metric::MeshJobs);
        std::string error;
        Status status = Status::Available;
        std::shared_ptr<const ImportedMesh> geometry;
        std::shared_ptr<const CookedMesh::MetadataSnapshot> metadata;
        size_t retainedBytes = 0;
        // P0 diagnostics (ENGINE_MESH_LOAD_TIMING): this job's split, logged once it finishes.
        JobTiming timing;
        timing.startedAt = MeshLoadTiming::Since();

        try
        {
            if (identity.sourceKind == MeshPreparationSourceKind::Cooked)
            {
                PrepareCooked(job, status, error, geometry, metadata, retainedBytes);
            }
            else
            {
                PrepareFBX(*job, identity, cached, status, geometry, retainedBytes, timing);
            }
        }
        catch (const std::bad_alloc&)
        {
            status = identity.sourceKind == MeshPreparationSourceKind::Cooked ? Status::AllocationFailure : Status::Failed;
            error = "Allocation"; // SSO diagnostic remains available on allocation failure.
        }
        catch (const std::exception& exception)
        {
            if (status != Status::Stale && status != Status::Invalid)
            {
                status = Status::Failed;
            }

            error = exception.what();
        }
        catch (...)
        {
            status = Status::Failed;
            error = "Unknown mesh preparation failure.";
        }

        // A cooked job keeps the cache-hit flag it was submitted with; an FBX hit counts only once the digest matched.
        const bool cooked = identity.sourceKind == MeshPreparationSourceKind::Cooked;
        const bool cacheHit = cooked ? job->cacheHit : cached && geometry && identity.digest == job->cachedDigest;

        if (MeshLoadTiming::Enabled() && !cooked)
        {
            timing.Report(cacheHit ? "verify" : "import", identity.path, retainedBytes, status == Status::Available);
        }

        std::lock_guard lock(mutex);
        --running;

        if (!stop && Wanted(job))
        {
            if (geometry || metadata)
            {
                job->reservation->Reduce(retainedBytes);
            }

            job->identity = std::move(identity);
            job->error = std::move(error);
            job->status = status;
            job->cacheHit = cacheHit;
            job->geometry = std::move(geometry);
            job->metadata = std::move(metadata);
            job->stage = Stage::Done;
        }

        Dispatch();
    }
};

ProjectMeshCPUCache::Key ProjectMeshPreparationService::Identity::CacheKey() const
{
    if(sourceKind == MeshPreparationSourceKind::Cooked)
    {
        if(!cooked) { throw std::invalid_argument("Cooked cache identity requires typed payload evidence."); }
        return {std::filesystem::path(cooked->mapping.providerNamespace), cooked->assetID.ToString(), CookedDigest(cooked->payload),
            cooked->payload.cookCompatibility, MeshUVOrientation::PreserveSource, MeshPreparationSourceKind::Cooked};
    }

    return {project, assetID, digest, importerRevision, uvPolicy, MeshPreparationSourceKind::FBX, units};
}

ProjectMeshPreparationService::ProjectMeshPreparationService() : m_state(std::make_unique<State>()) {}
ProjectMeshPreparationService::~ProjectMeshPreparationService() { Shutdown(); }

bool ProjectMeshPreparationService::Start(const Limits& limits, std::string& error)
{
    auto& state = *m_state;
    error.clear();

    if (!state.OnOwner() || state.started || !limits.requests || !limits.pending || !limits.completed ||
        !limits.sourceBytes || !limits.geometryBytes || limits.geometryBytes > limits.preparationBytes ||
        limits.sourceBytes > limits.preparationBytes / 2 || limits.preparationBytes > limits.retainedBytes)
    {
        error = "Invalid mesh preparation limits, owner thread, or service already started.";
        return false;
    }

    try
    {
        state.pool = &JobPool::Pool::Shared();
    }
    catch (const std::exception& exception)
    {
        error = exception.what();
        return false;
    }

    std::lock_guard lock(state.mutex);
    state.limits = limits;
    state.concurrency = limits.concurrent ? limits.concurrent : (std::max<size_t>)(1, state.pool->WorkerCount());
    state.running = 0;
    state.stop = false;
    state.accepting = true;
    state.started = true;
    return true;
}

void ProjectMeshPreparationService::Shutdown()
{
    auto& state = *m_state;
    std::vector<JobPool::Handle> inflight;

    {
        std::lock_guard lock(state.mutex);
        state.accepting = false;
        state.stop = true;

        for (const auto& [ticket, weak] : state.tokens)
        {
            if (const auto current = weak.lock())
            {
                current->store(false);
            }
        }

        state.subscribers.clear();
        state.tokens.clear();
        state.queue.clear();
        inflight = std::move(state.inflight);
        state.inflight.clear();
    }

    // Jobs still waiting in the pool never start; a running import (Assimp cannot be interrupted) is waited for, because it
    // reports back into this state.
    for (auto& handle : inflight)
    {
        handle.Cancel();
    }

    for (const auto& handle : inflight)
    {
        handle.Wait();
    }

    std::lock_guard lock(state.mutex);
    state.running = 0;
    state.jobs.clear();
    state.cacheKeys.clear();
    state.started = false;
}

std::uint64_t ProjectMeshPreparationService::Generation() const { return m_state->generation; }
size_t ProjectMeshPreparationService::RetainedBytes() const { return m_state->bytes->load(); }

void ProjectMeshPreparationService::Invalidate()
{
    auto& state = *m_state;

    if (!state.OnOwner())
    {
        return;
    }

    std::lock_guard lock(state.mutex);

    if (state.generation == UINT64_MAX)
    {
        state.accepting = false;
    }
    else
    {
        ++state.generation;
    }

    for (const auto& [ticket, weak] : state.tokens)
    {
        if (const auto current = weak.lock())
        {
            current->store(false);
        }
    }

    state.tokens.clear();
    state.subscribers.clear();
    state.queue.clear();
    state.Dispatch();
}

void ProjectMeshPreparationService::Cancel(std::uint64_t ticket)
{
    auto& state = *m_state;

    if (!state.OnOwner())
    {
        return;
    }

    std::lock_guard lock(state.mutex);
    const auto found = state.tokens.find(ticket);

    if (found != state.tokens.end())
    {
        if (const auto current = found->second.lock())
        {
            current->store(false);
        }

        state.tokens.erase(found);
    }

    state.subscribers.erase(ticket);
    std::erase_if(state.queue, [&](const auto& job) { return !state.Wanted(job); });
    state.Dispatch();
}

ProjectMeshPreparationService::RequestResult ProjectMeshPreparationService::Request(const ProjectPaths& paths,
    const ProjectAssetRegistry& registry, const AssetID& asset, std::uint64_t generation, ProjectMeshCPUCache* cache)
{
    if(m_archiveOnly) { return {Status::Invalid,0,"Loose mesh access rejected by packaged policy."}; }
    auto& state = *m_state;

    if (!state.OnOwner() || !state.accepting || generation != state.generation)
    {
        return {Status::Stale, 0, "Mesh request owner or subscriber generation is stale."};
    }

    try
    {
        // Owner-thread work is registry lookups and one file attribute query. Resolution, canonicalization, the source pin and
        // every digest happen in the job.
        const auto* record = registry.Find(asset);

        if (!record || record->type != AssetType::Mesh || _wcsicmp(record->relativePath.extension().c_str(), L".fbx") != 0)
        {
            return {Status::Invalid, 0, "Mesh request requires an accessible registered FBX within the project."};
        }

        auto job = std::make_shared<State::Job>();
        job->projectRoot = paths.GetRoot();
        job->record = *record;
        job->requestPath = paths.GetRoot() / record->relativePath;
        job->identity.assetID = asset.ToString();
        job->identity.units = record->meshImportUnits;
        job->peakBytes = EstimateFloorBytes;
        WIN32_FILE_ATTRIBUTE_DATA attributes{};

        if (GetFileAttributesExW(job->requestPath.c_str(), GetFileExInfoStandard, &attributes))
        {
            const auto size = (std::uint64_t(attributes.nFileSizeHigh) << 32) | attributes.nFileSizeLow;
            const auto estimate = size > (state.limits.preparationBytes - EstimateFloorBytes) / EstimatePerSourceByte ?
                state.limits.preparationBytes : size_t(size) * EstimatePerSourceByte + EstimateFloorBytes;
            job->peakBytes = (std::min)(estimate, state.limits.preparationBytes);
            job->memoKey = RequestMemoKey(job->requestPath, size, attributes.ftLastWriteTime);
            const auto remembered = state.cacheKeys.find(job->memoKey);

            if (cache && remembered != state.cacheKeys.end())
            {
                auto cached = cache->FindVerified(remembered->second);

                if (cached && ProjectMeshCPUCache::GeometryBytes(*cached) <= state.limits.geometryBytes)
                {
                    // The worker still digests the source and delivers the hit only if the digest matches.
                    job->peakBytes = ProjectMeshCPUCache::GeometryBytes(*cached) + VerificationBytes;
                    job->cachedDigest = std::get<2>(remembered->second);
                    job->geometry = std::move(cached);
                    job->cacheHit = true;
                }
            }
        }

        return state.Submit(std::move(job), generation);
    }
    catch (const std::bad_alloc&)
    {
        return {Status::Retry, 0, "Mesh request storage allocation failed."};
    }
    catch (const std::exception& exception)
    {
        return {Status::Invalid, 0, exception.what()};
    }
}

ProjectMeshPreparationService::RequestResult ProjectMeshPreparationService::RequestCooked(
    const CookedRequest& request, ProjectMeshCPUCache& cache)
{
    if(m_archiveOnly && (!request.provider || !request.provider->Mapping().projectNamespace.empty()))
        return {Status::Invalid,0,"Development cooked providers rejected by packaged policy."};
    auto& state = *m_state;

    if(!state.OnOwner() || !state.accepting || request.generation != state.generation)
    {
        return {Status::Stale, 0, "Cooked request owner or subscriber generation is stale."};
    }

    if(!request.provider) { return {Status::Invalid, 0, "Cooked preparation requires an explicit provider snapshot."}; }
    if(request.mode != PreparationMode::Geometry && request.mode != PreparationMode::MetadataOnly)
    {
        return {Status::Invalid, 0, "Unsupported cooked preparation mode."};
    }

    try
    {
        const auto lookup = request.provider->Lookup(request.asset);

        if(lookup.status != CookedMeshSource::Status::Success)
        {
            return {MapStatus(lookup.status), 0, std::string(lookup.message)};
        }

        // Reserve for provider metadata validation plus full decoding while its
        // payload and metadata are still alive. Check by subtraction, not overflow-
        // prone addition. Provider acquisition is tightened to the service policy.
        const auto payloadBytes = lookup.evidence->payload.payloadBytes;
        constexpr size_t overhead = 1024 * 1024;
        const size_t copies = request.mode == PreparationMode::Geometry ? 2 : 1;

        if(payloadBytes > state.limits.preparationBytes || overhead > state.limits.preparationBytes - payloadBytes ||
            state.limits.geometryBytes > (state.limits.preparationBytes - payloadBytes - overhead) / copies)
        {
            return {Status::AdmissionLimit, 0, "Cooked payload/geometry/metadata peak exceeds service preparation budget."};
        }

        auto job = std::make_shared<State::Job>();
        job->identity.sourceKind = MeshPreparationSourceKind::Cooked;
        job->identity.mode = request.mode;
        job->identity.cooked = lookup.evidence;
        job->identity.assetID = request.asset.ToString();
        job->identity.importerRevision = 0;
        job->identity.uvPolicy = MeshUVOrientation::PreserveSource;
        job->provider = request.provider;
        job->peakBytes = state.limits.preparationBytes;

        if(request.mode == PreparationMode::Geometry)
        {
            auto cached = cache.FindVerified(job->identity.CacheKey());

            if(cached && ProjectMeshCPUCache::GeometryBytes(*cached) <= state.limits.geometryBytes)
            {
                job->geometry = std::move(cached);
                job->cacheHit = true;
            }
        }

        return state.Submit(std::move(job), request.generation);
    }
    catch(const std::bad_alloc&) { return {Status::AllocationFailure, 0, "Allocation"}; }
    catch(const std::exception& error) { return {Status::Invalid, 0, error.what()}; }
}

ProjectMeshPreparationService::Status ProjectMeshPreparationService::ValidateCookedCompletion(
    const Completion& completion, std::string& error) const try
{
    error.clear();

    if(!m_state->OnOwner() || !m_state->accepting || completion.generation != Generation())
    {
        error = "Cooked completion service/session generation is stale.";
        return Status::Stale;
    }

    if(!completion.current || !completion.current->load())
    {
        error = "Cooked completion was canceled or invalidated.";
        return Status::Canceled;
    }

    if(completion.identity.sourceKind != MeshPreparationSourceKind::Cooked || !completion.identity.cooked || !completion.provider ||
        completion.identity.assetID != completion.identity.cooked->assetID.ToString() ||
        (completion.metadata && completion.metadata->evidence != completion.identity.cooked->payload))
    {
        error = "Cooked completion source/mapping/metadata evidence is incomplete or inconsistent.";
        return Status::Invalid;
    }

    return CheckCooked(*completion.provider, *completion.identity.cooked, error);
}
catch(const std::bad_alloc&)
{
    error.clear();
    return Status::AllocationFailure;
}

#ifndef NDEBUG
ProjectMeshPreparationService::DiagnosticStage ProjectMeshPreparationService::ObserveDiagnosticStage(std::uint64_t ticket) const
{
    auto& state = *m_state;
    if(!state.OnOwner()) { return DiagnosticStage::Missing; }
    std::lock_guard lock(state.mutex);
    const auto found = state.subscribers.find(ticket);
    if(found == state.subscribers.end()) { return DiagnosticStage::Missing; }
    const auto& job = found->second.job;

    if(job->stage == State::Stage::Done)
    {
        return DiagnosticStage::Completed;
    }

    // Queued covers both waiting here and waiting in the job pool; Running means a pool worker has started it.
    return job->stage == State::Stage::Running ? DiagnosticStage::Running : DiagnosticStage::Queued;
}
#endif

ProjectMeshPreparationService::Completion ProjectMeshPreparationService::PollCooked(std::uint64_t ticket) try
{
    auto& state = *m_state;
    Completion result;
    result.ticket = ticket;

    if(!state.OnOwner())
    {
        result.status = Status::Invalid;
        result.error = "Cooked polling requires the owner thread.";
        return result;
    }

    std::shared_ptr<State::Job> job;

    {
        std::lock_guard lock(state.mutex);
        const auto found = state.subscribers.find(ticket);

        if(found == state.subscribers.end())
        {
            result.status = Status::Canceled;
            result.error = "Cooked request canceled, invalidated or already delivered.";
            return result;
        }

        job = found->second.job;

        if(job->identity.sourceKind != MeshPreparationSourceKind::Cooked)
        {
            result.status = Status::Invalid;
            result.error = "FBX requests require the existing Poll API.";
            return result;
        }

        result.generation = found->second.generation;
        result.current = found->second.current;

        if(job->stage != State::Stage::Done) { return result; }
        result.identity = job->identity;
        result.provider = job->provider;
        result.geometry = job->geometry;
        result.metadata = job->metadata;
        result.reservation = job->reservation;

        result.cacheHit = job->cacheHit;
        result.status = job->status;
        result.error = job->error;
    }

    if(result.status == Status::Available)
    {
        const auto validity = ValidateCookedCompletion(result, result.error);
        if(validity != Status::Available) { result.status = validity; }
    }

    if(result.status != Status::Available)
    {
        result.geometry.reset();
        result.metadata.reset();
    }

    {
        std::lock_guard lock(state.mutex);
        state.subscribers.erase(ticket);
        job.reset();
        state.Dispatch();
    }

    return result;
}
catch(const std::bad_alloc&)
{
    Cancel(ticket);
    Completion failure;
    failure.ticket = ticket;
    failure.status = Status::AllocationFailure;
    return failure;
}

ProjectMeshPreparationService::Completion ProjectMeshPreparationService::Poll(std::uint64_t ticket,
    const ProjectPaths& paths, const ProjectAssetRegistry& registry, ProjectMeshCPUCache& cache)
{
    (void)cache; // CPU cache hits are found at Request time and verified by the job.
    auto& state = *m_state;
    Completion result;
    result.ticket = ticket;

    if (!state.OnOwner())
    {
        result.status = Status::Invalid;
        result.error = "Mesh polling requires the owner thread.";
        return result;
    }

    std::shared_ptr<State::Job> job;

    {
        std::lock_guard lock(state.mutex);
        const auto found = state.subscribers.find(ticket);

        if (found == state.subscribers.end())
        {
            result.status = Status::Canceled;
            result.error = "Mesh request canceled, invalidated or already delivered.";
            return result;
        }

        job = found->second.job;
        if(job->identity.sourceKind != MeshPreparationSourceKind::FBX)
        {
            result.status = Status::Invalid;
            result.error = "Cooked requests require PollCooked.";
            return result;
        }
        result.generation = found->second.generation;
        result.current = found->second.current;
        result.cacheHit = job->cacheHit;

        if (job->stage != State::Stage::Done)
        {
            return result;
        }

        result.identity = job->identity;
    }

    try
    {
        // Registry and cheap file-identity rejection on delivery: the registered record the job resolved must be unchanged and
        // the pinned source must still be the file the job read. Worker digests prove preparation freshness; the scene catalog
        // validates the source again before any GPU use.
        result.status = Status::Stale;
        const auto asset = AssetID::Parse(result.identity.assetID);
        const auto* record = asset ? registry.Find(*asset) : nullptr;

        if (!IsCurrent(result) || !record || record->type != AssetType::Mesh ||
            record->meshImportUnits != result.identity.units || !job->record || record->relativePath != job->record->relativePath ||
            paths.GetRoot() != job->projectRoot)
        {
            result.status = Status::Stale;
            throw std::runtime_error("Mesh completion project, registry or subscriber is stale.");
        }

        if (job->status == Status::Available)
        {
            SourcePin source(result.identity.path);

            if (source.Identity(state.limits.sourceBytes) != result.identity.sourceIdentity)
            {
                result.status = Status::Stale;
                throw std::runtime_error("Mesh completion source identity is stale.");
            }

            if (!job->memoKey.empty())
            {
                if (state.cacheKeys.size() >= 4096)
                {
                    state.cacheKeys.clear();
                }

                state.cacheKeys.insert_or_assign(job->memoKey, result.identity.CacheKey());
            }
        }

        result.status = job->status;
        result.geometry = job->geometry;
        result.reservation = job->reservation;
        result.error = job->error;
    }
    catch (const std::bad_alloc&)
    {
        result.status = Status::Retry;
        result.error = "Mesh completion storage allocation failed; poll again.";
        return result;
    }
    catch (const std::exception& exception)
    {
        if (result.status != Status::Stale)
        {
            result.status = Status::Failed;
        }

        result.error = exception.what();
        result.geometry.reset();
    }

    {
        std::lock_guard lock(state.mutex);
        state.subscribers.erase(ticket);
        job.reset();
        state.Dispatch();
    }

    return result;
}

bool ProjectMeshPreparationService::IsCurrent(const Completion& completion) const
{
    const bool current = m_state->OnOwner() && m_state->accepting && completion.generation == Generation() &&
        completion.current && completion.current->load();

    if(!current || completion.identity.sourceKind == MeshPreparationSourceKind::FBX) { return current; }
    std::string error;
    return ValidateCookedCompletion(completion, error) == Status::Available;
}

bool ProjectMeshPreparationService::IntegrateCache(Completion& completion, ProjectMeshCPUCache& cache,
    std::string& error)
{
    error.clear();

    if (!IsCurrent(completion) || completion.status != Status::Available || !completion.geometry ||
        (completion.identity.sourceKind == MeshPreparationSourceKind::FBX && completion.identity.digest.empty()))
    {
        error = "Only a current, validated mesh completion can enter the CPU cache.";
        return false;
    }

    try
    {
        completion.geometry = cache.StorePreparedVerified(completion.identity.CacheKey(), completion.geometry);

        // The CPU cache now accounts the geometry: drop its preparation-budget charge. Idempotent, so a job shared by
        // several subscribers is released once.
        // A cooked completion's metadata snapshot stays with its consumer and stays charged.
        if (completion.reservation)
        {
            const size_t metadataBytes = completion.metadata ?
                ProjectMeshCPUCache::MetadataBytes(completion.metadata->metadata) : 0;
            completion.reservation->Reduce((std::min)(metadataBytes, completion.reservation->bytes));
        }

        return true;
    }
    catch (const std::exception& exception)
    {
        error = exception.what();
        return false;
    }
}

std::string ProjectMeshPreparationService::InspectSourceIdentity(const std::filesystem::path& path)
{
    SourcePin source(path);
    return source.Identity((std::numeric_limits<size_t>::max)());
}
