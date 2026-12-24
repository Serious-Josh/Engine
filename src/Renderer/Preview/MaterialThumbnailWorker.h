#pragma once

#include "Renderer/Preview/MaterialPreviewRequest.h"
#include "Renderer/Preview/MaterialThumbnailDiskCache.h"
#include "Renderer/ProjectTextureLoader.h"
#include "assets/AssetID.h"
#include "assets/ProjectAssetRegistry.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

class ProjectPaths;

// Editor speed P2 (decision T2): the CPU half of a saved material thumbnail, on one worker thread. It resolves and parses the
// .material, builds its fingerprint (digests from ContentDigestCache, so an unchanged file is never read), reads the disk cache
// and, on a miss, prepares the material's textures at no more than about 512 texels (the smallest level of at least 512,
// read from the project's compressed texture cache where present, decoded otherwise) exactly as the scene imports them. It
// also writes captured thumbnails to the disk cache after re-checking their fingerprint. No GPU, Renderer or live-registry
// access: requests carry an immutable registry snapshot. The main thread creates GPU resources, records and reads back.
class MaterialThumbnailWorker
{
public:
    // Bump whenever preview shaders, BRDFs, tone mapping, geometry, studio setup or the thumbnail texture rule change.
    static constexpr const char* kRenderVersion =
        "v5-full-normal-unit-sphere32x64-camera2.6,1.7,-3.2-fov.65-yaw0-pitch0-studio3-POM3-AgX-refexposure-tex512-import";
    // The texture rule: the smallest level whose longer side is at least this many texels.
    static constexpr unsigned int kTextureExtent = 512;
    // Prepared results waiting for the main thread are bounded (each may hold up to ten small textures).
    static constexpr std::size_t kMaximumPending = 4;

    enum class Lane { Generation, Revalidation };

    struct Request
    {
        std::filesystem::path projectRoot; // Canonical.
        AssetID id;
        std::shared_ptr<const ProjectAssetRegistry> registry;
        // Revalidation of a displayed image: an unchanged fingerprint returns Unchanged before any disk-cache or texture work.
        std::string currentFingerprint;
        Lane lane = Lane::Generation;
        std::uint64_t ticket = 0;
    };

    // One prepared texture and the identity the main thread's texture cache keys it by.
    struct PreparedTexture
    {
        std::shared_ptr<const PreparedProjectTexture> image;
        std::string assetID;
        ProjectTextureInterpretation interpretation = ProjectTextureInterpretation::LinearData;
        std::filesystem::path path;
        std::filesystem::file_time_type modified{};
        std::uintmax_t size = 0;
        std::string digest;
    };

    struct StoreRequest
    {
        std::filesystem::path projectRoot;
        std::shared_ptr<const ProjectAssetRegistry> registry;
        MaterialPreviewRequest request;
        std::string fingerprint;
        MaterialThumbnailDiskCache::Source diskSource;
        MaterialThumbnailDiskCache::Image pixels;
        std::uint64_t ticket = 0;
    };

    struct Result
    {
        enum class Kind { Failed, Unchanged, DiskHit, Render, Stored, StoreStale };
        Kind kind = Kind::Failed;
        // The answer to a StoreRequest (Stored, StoreStale, or Failed when the write itself failed).
        bool fromStore = false;
        Lane lane = Lane::Generation;
        std::uint64_t ticket = 0;
        std::filesystem::path projectRoot;
        // Unset only in the answer to a StoreRequest (AssetID has no empty value).
        std::optional<AssetID> id;
        std::string error;
        std::string fingerprint;
        std::shared_ptr<const ProjectAssetRegistry> registry;

        MaterialPreviewRequest request;
        MaterialThumbnailDiskCache::Source diskSource;
        MaterialThumbnailDiskCache::Image pixels;
        std::array<std::optional<PreparedTexture>, 10> textures;
        bool cacheEligible = true;

        // The material's reference form ("asset:..."), or empty when id is unset.
        std::string Identity() const
        {
            return id ? id->ToReference() : std::string();
        }
    };

    // Material fixes (2026-12-24): one texture of the Inspector's or an asset tab's material preview, decoded here instead of on
    // the main thread. Texture requests go before thumbnail work (someone is looking at that preview).
    struct TextureRequest
    {
        std::uint64_t ticket = 0;
        std::filesystem::path path; // Resolved and containment-validated by the requester.
        ProjectTextureInterpretation interpretation = ProjectTextureInterpretation::LinearData;
        // The smallest level whose longer side is at least this many texels (TextureMipRange::minimumTopExtent).
        unsigned int minimumTopExtent = 0;
    };

    struct TextureResult
    {
        std::uint64_t ticket = 0;
        std::shared_ptr<const PreparedProjectTexture> image; // Null on failure.
        std::string error;
    };

    MaterialThumbnailWorker() = default;
    ~MaterialThumbnailWorker();
    MaterialThumbnailWorker(const MaterialThumbnailWorker&) = delete;
    MaterialThumbnailWorker& operator=(const MaterialThumbnailWorker&) = delete;

    // Main thread. Starts the thread on first use.
    void Submit(Request request);
    void SubmitStore(StoreRequest request);
    // Queued (not started) requests that fail `keep` are dropped (tiles that left the working set) and returned.
    template<typename Predicate>
    std::vector<Request> DropQueued(Predicate keep)
    {
        std::vector<Request> dropped;
        std::lock_guard lock(m_mutex);

        for(auto* queue : {&m_generation, &m_revalidation})
        {
            for(auto request = queue->begin(); request != queue->end();)
            {
                if(keep(*request))
                {
                    ++request;
                    continue;
                }

                --m_outstanding[static_cast<std::size_t>(request->lane)];
                dropped.push_back(std::move(*request));
                request = queue->erase(request);
            }
        }

        return dropped;
    }
    // Requests submitted and not yet returned as results (queued, running or waiting), per lane.
    std::size_t Outstanding(Lane lane) const;
    std::size_t OutstandingStores() const;
    std::vector<Result> TakeResults(std::size_t maximum);
    // Preview textures: submitted, dropped while still queued (tickets whose preview no longer needs them; returned), and
    // collected. Their results are kept apart from thumbnail results.
    void SubmitTexture(TextureRequest request);
    std::vector<std::uint64_t> DropQueuedTextures(const std::vector<std::uint64_t>& keep);
    std::vector<TextureResult> TakeTextureResults();
    // Joins the thread (after the item it is working on); queued work is dropped.
    void Stop();

    // The fingerprint of a material thumbnail request. Reads ContentDigestCache (hashing a changed file once). Throws when a
    // dependency is unavailable or unreadable.
    static std::string Fingerprint(const ProjectPaths& paths, const ProjectAssetRegistry& registry,
        const MaterialPreviewRequest& request);

private:
    void Run();
    Result Prepare(const Request& request);
    Result Store(StoreRequest request);
    static TextureResult PrepareTexture(const TextureRequest& request);
    void StartLocked();

    mutable std::mutex m_mutex;
    std::condition_variable m_wake;
    std::thread m_thread;
    std::deque<Request> m_generation;
    std::deque<Request> m_revalidation;
    std::deque<StoreRequest> m_stores;
    std::deque<Result> m_results;
    std::deque<TextureRequest> m_textures;
    std::deque<TextureResult> m_textureResults;
    std::array<std::size_t, 2> m_outstanding{};
    std::size_t m_outstandingStores = 0;
    bool m_stop = false;
};
