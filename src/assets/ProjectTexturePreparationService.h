#pragma once

#include "Renderer/ProjectTextureLoader.h"
#include "assets/ProjectAssetResolver.h"

#include <atomic>
#include <memory>
#include <optional>
#ifdef ENGINE_TEXTURE_PREPARATION_TESTS
#include <functional>
#endif

class TextureSourceEvidence;
namespace CookedMeshSource { class ArchiveProvider; }

// Main-thread request/poll/cancel API. The single worker owns CPU inputs only.
class ProjectTexturePreparationService
{
public:
    void RestrictToArchive() noexcept { m_archiveOnly=true; }
    struct Limits
    {
        size_t requests = 16; // Includes subscribers, active and completed requests.
        size_t completed = 4;
        // 4K 16-bit PNG exports (Substance Designer) run to ~110 MB; was 64 MiB (Josh 2026-12-24).
        size_t sourceBytes = 256 * 1024 * 1024;
        // M-14 (decision C4): a cooked texture may hold 256 MiB (CookedSurface::TextureLimit, was 128 MiB). Reading one
        // reserves twice its size (archive bytes and decoded image), so the preparation budget is 512 MiB.
        // Was 512 MiB; a 4K decode reserves 512 MiB + twice the source, so every 4K source was refused (Josh 2026-12-24).
        size_t preparationBytes = 1024 * 1024 * 1024;
        // Start() requires retainedBytes >= preparationBytes.
        size_t retainedBytes = 1024 * 1024 * 1024;
        size_t archiveBytes = 256 * 1024 * 1024;
    };

    // Streaming phase 1 (p1-04): a source whose content was already hashed (a resident texture's). While the file still has this
    // size and modification time, a request takes its digest as known instead of reading the whole source twice for it.
    struct KnownSource
    {
        std::uintmax_t bytes = 0;
        std::filesystem::file_time_type modified;
        std::string digest;
        bool operator==(const KnownSource&) const = default;
    };

    struct Options
    {
        unsigned int policyRevision = 1; // Existing PrepareProjectTexture policy.
        // M-13: key of the texture's effective import settings for this interpretation (TextureImport::KeyFor), set by
        // Request. A settings change gives a new identity, so cached CPU results are not reused.
        std::uint64_t importKey = 0;
        // p1-04: the levels wanted. A partial request takes the digest of an unchanged file (identity, size and write time) from
        // SourceDigestMemo, and hashes a new one once, under its pin, instead of before and after.
        TextureMipRange range;
        std::optional<KnownSource> known;
        bool operator==(const Options&) const = default;
    };

    struct Identity
    {
        std::filesystem::path project;
        std::filesystem::path path;
        std::string assetID;
        std::string digest;
        ProjectTextureInterpretation interpretation = ProjectTextureInterpretation::LinearData;
        Options options;
        std::shared_ptr<const CookedMeshSource::ArchiveProvider> archive;
        std::uint64_t contentGeneration = 0;
        bool operator==(const Identity&) const = default;
    };

    struct Completion
    {
        Identity identity;
        std::uint64_t ticket = 0;
        std::uint64_t generation = 0;
        std::shared_ptr<const PreparedProjectTexture> prepared;
        std::string error;
        std::shared_ptr<const std::atomic_bool> current;
        // Worker-owned read/delete exclusion, retained through GPU acceptance.
        // Opaque and revocable; callers must validate it, not inspect timestamps.
        std::shared_ptr<TextureSourceEvidence> source;
        std::uintmax_t sourceBytes = 0;
        std::filesystem::file_time_type sourceModified;
        // p1-04: the file bytes this preparation read, hashing included, and what it reads without a range or known source.
        TextureReadReport read;
    };

    ProjectTexturePreparationService();
    ~ProjectTexturePreparationService();
    ProjectTexturePreparationService(const ProjectTexturePreparationService&) = delete;
    ProjectTexturePreparationService& operator=(const ProjectTexturePreparationService&) = delete;

    bool Start(const Limits& limits, std::string& error);
    void Shutdown();
    std::uint64_t Generation() const;
    void Invalidate(); // Cancels all subscribers; retained CPU results remain valid.
    void Cancel(std::uint64_t ticket);
    bool Request(const ProjectPaths& paths, const ProjectAssetRegistry& registry, const AssetID& asset,
        ProjectTextureInterpretation interpretation, Options options, std::uint64_t generation,
        std::uint64_t& ticket, std::string& error);
    bool RequestArchive(std::shared_ptr<const CookedMeshSource::ArchiveProvider>, const AssetID&, ProjectTextureInterpretation,
        std::uint64_t generation, std::uint64_t& ticket, std::string& error, TextureMipRange range = {});
    std::optional<Completion> PollArchive(std::uint64_t ticket);
    bool ValidateArchive(const Completion&, std::string& error) const;
    std::optional<Completion> Poll(std::uint64_t ticket, const ProjectPaths& paths,
        const ProjectAssetRegistry& registry);
    // Must be checked again at future publication; a completion is never authorization by itself.
    bool IsCurrent(const Completion& completion) const;
    // Main thread, immediately before consumption/publication. Bounded registry,
    // path and file-ID checks only. Completion must live through acceptance.
    bool ValidateSource(const Completion& completion, const ProjectPaths& paths,
        const ProjectAssetRegistry& registry, std::string& error) const;
    static size_t EstimateForCooking(const std::filesystem::path& path);
    size_t RetainedBytes() const; // Includes active reservations and consumer-held leases.
    struct Statistics
    {
        std::uint64_t workerHashes = 0;
        std::uint64_t decodes = 0;
        std::uint64_t cacheHits = 0;
        std::uint64_t deduplicated = 0;
    };
    Statistics GetStatistics() const;
#ifdef ENGINE_TEXTURE_PREPARATION_TESTS
    enum class TestStage { Pinned, Hashed, Prepared };
    void SetTestHook(std::function<void(TestStage)> hook);
#endif

private:
    bool m_archiveOnly = false;
    bool RequestIdentity(Identity, std::uint64_t generation, std::uint64_t& ticket, std::string& error);
    std::optional<Completion> PollInternal(std::uint64_t, const ProjectPaths*, const ProjectAssetRegistry*);
    struct State;
    std::unique_ptr<State> m_state;
};
