#pragma once

#include "Engine/ProjectFileWatcher.h"
#include "Project/ProjectPaths.h"
#include "assets/ProjectAssetDiscovery.h"
#include "assets/ProjectAssetRegistry.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

// Assets in any folder (decision D3): live updates of the asset registry while the Editor runs. A subscriber of the Engine's
// ProjectFileWatcher (no watch of its own): after asset files, .meta files or folders change (settled 1 s), a background thread
// walks the project and runs ProjectAssetDiscovery on a copy of the registry (hashing, .meta reads and writes all happen there).
// The worker saves the registry it computed; the main thread only swaps it in (Update) when its base is still the live
// registry, else runs again (the registry file is a rebuildable cache, so a save overtaken by an Editor save is repaired by
// that next run). A rename the watcher reports moves the record, its .meta and its remembered digest without re-hashing. A
// Rescan (lost events) is one more background run.
class ProjectAssetWatcher final
{
public:
    ProjectAssetWatcher() = default;
    ~ProjectAssetWatcher();
    ProjectAssetWatcher(const ProjectAssetWatcher&) = delete;
    ProjectAssetWatcher& operator=(const ProjectAssetWatcher&) = delete;

    // Subscribes to `watcher` (watching the project, outliving this subscription) and starts the worker.
    void Start(ProjectFileWatcher& watcher, const ProjectPaths& paths);
    void Stop() noexcept;
    bool IsStarted() const noexcept
    {
        return m_watcher != nullptr;
    }

    struct Applied
    {
        ProjectAssetDiscovery::Report report;
        // Main-thread cost of the swap (QueryPerformanceCounter), and of the registry copy the run started from.
        double applyMilliseconds = 0.0;
        double snapshotMilliseconds = 0.0;
    };

    // Main thread, once per frame. Starts a background run when changes are pending; swaps in a finished one whose base is still
    // the live registry (else runs again). Returns the applied run's report when the registry changed.
    std::optional<Applied> Update(ProjectAssetRegistry& registry);

    // Main thread: true once after any file or folder was added, removed or renamed (Asset Browser listings refresh), or a
    // Rescan was reported.
    bool TakeListingChange() noexcept
    {
        return std::exchange(m_listingChanged, false);
    }

private:
    struct Rename
    {
        std::filesystem::path from;
        std::filesystem::path to;
    };

    struct Job
    {
        ProjectAssetRegistry registry;
        std::uint64_t baseRevision = 0;
        std::vector<Rename> renames;
        double snapshotMilliseconds = 0.0;
        // The previous run's saved registry was overtaken by an Editor change: save even when nothing changes.
        bool forceSave = false;
    };

    struct Result
    {
        ProjectAssetRegistry registry;
        std::uint64_t baseRevision = 0;
        ProjectAssetDiscovery::Report report;
        bool ok = false;
        std::string error;
        double snapshotMilliseconds = 0.0;
    };

    void OnChanges(std::span<const ProjectFileWatcher::Change> changes);
    void WorkerLoop();
    Result Process(Job job);
    void ReclaimLateRename(ProjectAssetRegistry& registry, const AssetRecord& record, const std::filesystem::path& destination,
        ProjectAssetDiscovery::Report& report);

    // How long a record this watcher registered counts as just made (see m_fresh).
    static constexpr std::chrono::seconds FreshWindow{30};
    static constexpr std::chrono::seconds MaxSettleWait{5};

    ProjectFileWatcher* m_watcher = nullptr;
    ProjectFileWatcher::SubscriptionID m_subscription = 0;
    std::unique_ptr<ProjectPaths> m_paths;

    // Main thread only.
    bool m_pending = false;
    // When m_pending was set: a run waits until the file watcher has nothing left to hand over (so the walk does not run
    // ahead of a rename it has not been told about), but no longer than MaxSettleWait.
    std::chrono::steady_clock::time_point m_pendingSince;
    bool m_running = false;
    bool m_forceSave = false;
    bool m_listingChanged = false;
    std::vector<Rename> m_renames;

    // Shared with the worker.
    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::optional<Job> m_job;
    std::optional<Result> m_result;
    // The registry the main thread replaced, destroyed on the worker.
    std::optional<ProjectAssetRegistry> m_retired;
    bool m_stop = false;

    // Worker only: records this watcher registered recently under a new GUID, and when. The file watcher settles each path on
    // its own, so a walk can see a renamed file before the rename itself arrives: the file is registered as new and the old
    // record goes Missing. When the rename then arrives, the old record takes the path back and the just-made record goes.
    std::unordered_map<std::string, std::chrono::steady_clock::time_point> m_fresh;
    std::thread m_thread;
};
