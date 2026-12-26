#pragma once

#include "Engine/ProjectFileWatcher.h"

#include <chrono>
#include <filesystem>
#include <map>
#include <span>
#include <string>
#include <vector>

// Hot reload: reports changed .as files in any folder of a project (assets in any folder; not in the folders the Engine
// generates) as script section names, their project-relative paths ("Gameplay/Sub/File.as"), once their writes have
// settled. Editor speed P4: a subscriber of the Engine's shared
// ProjectFileWatcher instead of a watch of its own (same reports). Editor only; packaged games never watch files.
class ScriptSourceWatcher final
{
public:
    ScriptSourceWatcher() = default;
    ~ScriptSourceWatcher();
    ScriptSourceWatcher(const ScriptSourceWatcher&) = delete;
    ScriptSourceWatcher& operator=(const ScriptSourceWatcher&) = delete;

    // Subscribes to `watcher`, which must be watching `projectRoot` and outlive this subscription, replacing any earlier one.
    // A file is reported once it has been quiet for `quiet`. False (with a reason) if the project is not being watched.
    bool Start(ProjectFileWatcher& watcher, const std::filesystem::path& projectRoot, std::chrono::milliseconds quiet,
        std::string& error);
    void Stop() noexcept;
    bool IsWatching(const std::filesystem::path& projectRoot) const;

    // The settled files, each reported once. `overflow` is set when changes were lost or a folder that may hold scripts was
    // renamed or removed (the caller treats every script as changed).
    std::vector<std::string> TakeSettledChanges(bool& overflow);

private:
    void OnChanges(std::span<const ProjectFileWatcher::Change> changes);

    ProjectFileWatcher* m_watcher = nullptr;
    ProjectFileWatcher::SubscriptionID m_subscription = 0;
    std::filesystem::path m_root;
    std::vector<std::string> m_settled;
    bool m_overflow = false;
};
