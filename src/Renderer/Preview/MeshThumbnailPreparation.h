#pragma once

#include "assets/ImportedMesh.h"
#include "assets/ModelImporter.h"
#include "assets/ProjectAssetRegistry.h"
#include "Renderer/Preview/MaterialThumbnailDiskCache.h"

#include <chrono>
#include <array>
#include <deque>
#include <future>
#include <map>
#include <memory>

class ProjectPaths;

// CPU-only service. Main-thread request/poll/access; one owned asynchronous task.
class MeshThumbnailPreparation
{
public:
    enum class State { Pending, Preparing, CacheHit, Prepared, Failed, Cancelled };
    struct Identity
    {
        std::filesystem::path project;
        std::string assetReference;
        std::string sourceFingerprint;
        std::string renderVersion = "mesh-v4-camera-yaw180-neutral-studio3-normalized-bounds-zoom1.30-margin0.90-agx-reference-exposure-256";
        std::uint32_t importRevision = ModelImporter::kImportRevision;
        std::string uvPolicy = "FlipV";
        MeshImportUnits units;
    };
    struct Job
    {
        Identity identity;
        State state = State::Pending;
        std::string error;
        ImportedMesh geometry;
        MaterialThumbnailDiskCache::Image cachedPixels;
        MaterialThumbnailDiskCache::Source diskSource;
    };

    // One retained entry per resident preview image (256 browser + 1 Scene Object Inspector), plus
    // entries for the eight admitted browser tiles and the inspector before their images exist.
    // Completed entries own no CPU bytes; kMaximumRetainedBytes bounds in-flight memory.
    static constexpr size_t kJobCapacity = 272;
    static constexpr size_t kMaximumJobBytes = 64 * 1024 * 1024;
    static constexpr size_t kMaximumRetainedBytes = 128 * 1024 * 1024;

    MeshThumbnailPreparation() = default;
    ~MeshThumbnailPreparation();
    bool Request(const ProjectPaths& paths, const ProjectAssetRegistry& registry,
        const AssetID& id, std::uint64_t& ticket, std::string& error);
    // Main thread, outside recording. Only polls ready futures; never waits for import.
    void Poll(const ProjectPaths& paths, const ProjectAssetRegistry& registry);
    const Job* Find(std::uint64_t ticket) const noexcept;
    // Transfers prepared geometry without duplicating the bounded CPU allocation.
    bool TakeGeometry(std::uint64_t ticket, ImportedMesh& geometry);
    bool TakeCachedPixels(std::uint64_t ticket, MaterialThumbnailDiskCache::Image& pixels);
    void Cancel(std::uint64_t ticket);
    void Discard(std::uint64_t ticket);
    void Shutdown();

private:
    struct Source
    {
        std::filesystem::path project;
        std::filesystem::path path;
        AssetRecord record;
        std::uintmax_t size = 0;
        std::filesystem::file_time_type modified{};
        std::string previousFingerprint;
    };
    struct Entry
    {
        Job job;
        Source source;
        size_t bytes = 0;

        // Next poll that repeats the file-system part of the staleness check (project root,
        // resolution, size and timestamp). Registration checks run on every poll.
        std::chrono::steady_clock::time_point nextSourceCheck{};
    };

    // Retained entries re-check their source at most this often instead of on every frame. Material fixes (2026-12-24): with
    // more than kSourceCheckEntries entries the interval stretches in proportion, so a folder of a few hundred meshes costs no
    // more file-system checks per second than 32 did (the project file watcher reports edits at once anyway).
    static constexpr std::chrono::milliseconds kSourceCheckInterval{250};
    static constexpr size_t kSourceCheckEntries = 32;
    struct Completion
    {
        Job job;
        Source source;
        size_t bytes = 0;
        bool reuse = false;
        // Pins source bytes until main-thread identity/registration revalidation.
        std::shared_ptr<void> sourceLock;
    };
    static Completion Prepare(Source source);
    void StartNext();
    void Release(Entry& entry);

    std::map<std::uint64_t, Entry> m_jobs;
    std::deque<std::uint64_t> m_pending;
    // Editor speed P3: two preparations run at once (each its own ticket); results are applied in Poll.
    struct Worker
    {
        std::future<Completion> completion;
        std::uint64_t ticket = 0;
    };
    static constexpr size_t kWorkerCount = 2;
    std::array<Worker, kWorkerCount> m_workers;
    void StartOn(Worker& worker);
    std::uint64_t m_nextTicket = 1;
    size_t m_retainedBytes = 0;
};
