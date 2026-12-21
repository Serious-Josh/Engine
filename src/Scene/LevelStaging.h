#pragma once
// ECS phase 9 (9d-4, 9d-5; streaming design P6 and 19.12): staged level loads and their deterministic scheduling.
//
// A staged level is one composite World member read, parsed, validated and composed off the owner thread into plain buffers: its
// source (document and exact bytes), its slice (the node and entities a whole-level commit inserts, ComposeMemberSlice), its GUID
// table, the catalog references it needs, and a content hash. It is the in-memory target a cooked level payload will decode into
// (P10); it is not a file format.
//
// Threading rule: StageLevel is a pure function of its request and the file's bytes. It reads the file and parses it through
// SceneDocumentCache (thread-safe), and never touches a registry, catalog, scene or renderer. Only the owner thread commits a
// staged level (FileBackedDemoScene::CommitStagedLevel).
//
// LevelLoader runs the requests on one or two worker threads (Threaded) or on the owner thread, one stage per Poll, in request
// order (Deterministic). Either way Poll hands completions out in request order: a later request that finished first waits for
// the earlier ones, so the commit order is the request order. The commit log records each commit (19.12) so a harness can replay
// a run and compare.
#include "Scene/CompositeWorld.h"
#include "Scene/SceneLevelTable.h"

#include <span>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace CookedMeshSource
{
    class ArchiveProvider;
}

struct LevelStageRequest
{
    // Assigned by LevelLoader::Submit (request order).
    std::uint64_t sequence = 0;
    // The member's index in CompositeWorld::levels.
    std::size_t levelIndex = 0;
    std::string levelID;
    std::string worldID;
    ScenePlacement placement;
    std::filesystem::path projectRoot;
    std::filesystem::path relativePath;
    SceneLevels::WorldPolicies policies;
    // ECS phase 9 (9g-6): when set, the level is read from this archive (its cooked v2 Local payload under the asset ID levelID)
    // and decoded on the worker instead of reading the file. A packaged game never saves, so the source then has no bytes.
    std::shared_ptr<const CookedMeshSource::ArchiveProvider> archive;
};

// ECS phase 9 (9e-9, P9): what a level references, counted per object (streaming design 19.5): mesh and material references
// (fallback and slot overrides) of every object with a MeshRenderer, and script assets. Built at staging from the composed slice;
// the World's aggregate counts are the loaded levels' manifests summed (an asset in two levels counts twice), and a Debug audit
// recounts them from the registry at every commit and unload.
struct LevelManifest
{
    std::map<std::string, std::uint32_t> meshes;
    std::map<std::string, std::uint32_t> materials;
    std::map<std::string, std::uint32_t> scripts;

    static LevelManifest FromObjects(std::span<const SceneObjectDocument> objects);
    // `aggregate` += this (or -= this; a count reaching 0 is erased).
    void AddTo(std::map<std::string, std::uint32_t>& aggregate) const;
    void SubtractFrom(std::map<std::string, std::uint32_t>& aggregate) const;

    bool operator==(const LevelManifest&) const = default;
};

struct StagedLevel
{
    std::uint64_t sequence = 0;
    std::size_t levelIndex = 0;
    std::string levelID;
    bool succeeded = false;
    std::string error;
    CompositeWorldSource source;
    std::vector<SceneObjectDocument> slice;
    // Every object of the slice passed ValidateSceneObjectComponents, on the staging thread.
    bool componentsValidated = false;
    // The member's own object ids (its GUID table), in document order.
    std::vector<std::string> guids;
    // What the level references (P9's manifest input): mesh and material references, script assets.
    std::vector<std::string> meshReferences;
    std::vector<std::string> materialReferences;
    std::vector<std::string> scriptReferences;
    // ECS phase 9 (9e-9): the slice's manifest.
    LevelManifest manifest;
    // FNV-1a of the bytes read (the file's, or the archive entry's).
    std::uint64_t contentHash = 0;
};

// Pure: reads `request.relativePath` under `request.projectRoot` and composes the member. Safe on any thread.
StagedLevel StageLevel(const LevelStageRequest& request);

// The FNV-1a digest of `bytes` (the content hash and the commit log's digests).
std::uint64_t LevelDigest(std::string_view bytes, std::uint64_t seed = 0xCBF29CE484222325ull) noexcept;

class LevelLoader
{
public:
    enum class Mode
    {
        Threaded,
        Deterministic
    };

    explicit LevelLoader(Mode mode = Mode::Threaded, std::size_t workers = 1);
    ~LevelLoader();
    LevelLoader(const LevelLoader&) = delete;
    LevelLoader& operator=(const LevelLoader&) = delete;

    Mode GetMode() const noexcept
    {
        return m_mode;
    }

    // Queues a request (its sequence is assigned here and returned).
    std::uint64_t Submit(LevelStageRequest request);
    // Owner thread. Deterministic: stages the oldest request not yet staged (one per call). Both modes: moves out every completion
    // whose earlier requests have all completed, in request order.
    void Poll(std::vector<StagedLevel>& completed);
    // Requests not yet handed out.
    std::size_t Outstanding() const;
    // Drops every request not yet handed out (a running stage finishes and is discarded).
    void CancelAll();
    // Drops one request; the ones after it no longer wait for it.
    void Cancel(std::uint64_t sequence);

private:
    void Work();

    const Mode m_mode;
    mutable std::mutex m_mutex;
    std::condition_variable m_wake;
    std::deque<LevelStageRequest> m_queue;
    std::map<std::uint64_t, StagedLevel> m_done;
    std::uint64_t m_nextSequence = 1;
    std::uint64_t m_nextHandOut = 1;
    std::uint64_t m_canceledBelow = 0;
    // Canceled, and not passed by the hand-out yet.
    std::set<std::uint64_t> m_canceled;
    bool m_stop = false;
    std::vector<std::thread> m_threads;
};

// 19.12: the ordered record of level commits. Each entry is the commit's sequence, level, kind, the staged content hash and a
// digest of the resulting state (the caller's: the registry and level rows). Two runs compare by their entries.
struct LevelCommitRecord
{
    std::uint64_t sequence = 0;
    std::string levelID;
    bool load = true;
    std::uint64_t contentHash = 0;
    std::uint64_t stateDigest = 0;

    bool operator==(const LevelCommitRecord&) const = default;
};

class LevelCommitLog
{
public:
    void Record(LevelCommitRecord record)
    {
        m_records.push_back(std::move(record));
    }

    const std::vector<LevelCommitRecord>& Records() const noexcept
    {
        return m_records;
    }

    void Clear() noexcept
    {
        m_records.clear();
    }

private:
    std::vector<LevelCommitRecord> m_records;
};
