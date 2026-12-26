#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

// Editor speed P4: one watcher of the open project's folder (subfolders included) for every Editor system that reacts to file
// changes. A background thread waits on ReadDirectoryChangesW (overlapped, recursive) and costs nothing while nothing changes.
// Changes under Cache/ and .engine/ and changes to paths the Engine suppressed (its own writes) are dropped. Subscribers
// receive merged changes on the main thread from Dispatch, once each changed path has been quiet for the subscriber's settle
// time; a lost-events overflow reaches every subscriber as one Rescan change. Editor only; packaged games never watch files.
// See build/editorspeed/review/WATCHER_API.md.
class ProjectFileWatcher final
{
public:
    enum class ChangeKind
    {
        Added,
        Removed,
        Modified,
        // `path` is the new name and `oldPath` the old one.
        Renamed,
        // Events were lost (system buffer overflow): treat everything as changed. The paths are empty.
        Rescan
    };

    struct Change
    {
        ChangeKind kind = ChangeKind::Modified;
        // Absolute paths (the watched root joined with the reported relative path).
        std::filesystem::path path;
        std::filesystem::path oldPath;
        // The same paths relative to the root, with '/' separators.
        std::string relativePath;
        std::string oldRelativePath;
    };

    using Callback = std::function<void(std::span<const Change> changes)>;
    using SubscriptionID = std::uint64_t;

    // How long a path must be quiet before subscribers hear of it unless they ask otherwise (writers save in several steps).
    static constexpr std::chrono::milliseconds kDefaultSettle{1000};

    ProjectFileWatcher() = default;
    ~ProjectFileWatcher();
    ProjectFileWatcher(const ProjectFileWatcher&) = delete;
    ProjectFileWatcher& operator=(const ProjectFileWatcher&) = delete;

    // Watches `projectRoot`, replacing any earlier watch (subscriptions stay). False, with a reason, when the folder cannot
    // be watched; HasFailed then stays true for that root, so callers try once per project.
    bool Start(const std::filesystem::path& projectRoot, std::string& error);
    void Stop() noexcept;
    bool IsWatching(const std::filesystem::path& projectRoot) const;
    bool HasFailed(const std::filesystem::path& projectRoot) const;

    // Main thread. The callback runs inside Dispatch only. Unsubscribe before the callback's captures go away.
    SubscriptionID Subscribe(Callback callback, std::chrono::milliseconds settle = kDefaultSettle);
    void Unsubscribe(SubscriptionID subscription) noexcept;

    // Any thread: changes to `path` (absolute) are dropped until `duration` has passed (the Engine's own writes).
    void Suppress(const std::filesystem::path& path, std::chrono::milliseconds duration = std::chrono::milliseconds(2000));

    // Main thread, once per frame: hands new events to every subscriber's merge queue and calls the subscribers that have
    // settled changes. Takes one lock and returns at once while nothing changed.
    void Dispatch();

    // Main thread: true while `subscription` has changes not yet handed to it (still settling, or not yet dispatched). A
    // subscriber that rescans the folder can wait for this to clear, so its scan does not run ahead of changes it has not
    // been told about.
    bool HasPendingChanges(SubscriptionID subscription);

private:
    friend class EditorSpeedVerification;

    struct Event
    {
        ChangeKind kind = ChangeKind::Modified;
        std::wstring relative;
        std::wstring oldRelative;
        std::chrono::steady_clock::time_point time;
    };

    struct Pending
    {
        Change change;
        std::chrono::steady_clock::time_point last;
    };

    struct Subscription
    {
        Callback callback;
        std::chrono::milliseconds settle{};
        // Keyed by the lower-cased relative path.
        std::map<std::wstring, Pending> pending;
        bool rescan = false;
        std::chrono::steady_clock::time_point rescanTime;
    };

    void Run(void* directory, void* stopEvent);
    void Merge(Subscription& subscription, const Event& event) const;
    Change Describe(ChangeKind kind, const std::wstring& relative, const std::wstring& oldRelative) const;
    static std::wstring Key(const std::wstring& path);
    static bool IsFiltered(const std::wstring& relative);

    std::filesystem::path m_root;
    std::filesystem::path m_failedRoot;
    void* m_directory = nullptr;
    void* m_stopEvent = nullptr;
    std::thread m_thread;

    // Filled by the watcher thread, emptied by Dispatch.
    std::mutex m_mutex;
    std::vector<Event> m_events;
    std::map<std::wstring, std::chrono::steady_clock::time_point> m_suppressed;

    std::map<SubscriptionID, Subscription> m_subscriptions;
    SubscriptionID m_nextSubscription = 1;
};
