#pragma once

#include <chrono>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Hot reload: watches a project's Content/Scripts folder (subfolders included) on a worker thread and reports changed .as
// files as script section names ("Content/Scripts/Sub/File.as") once their writes have settled. Editor only; packaged games
// never watch files.
class ScriptSourceWatcher final
{
public:
    ScriptSourceWatcher() = default;
    ~ScriptSourceWatcher();
    ScriptSourceWatcher(const ScriptSourceWatcher&) = delete;
    ScriptSourceWatcher& operator=(const ScriptSourceWatcher&) = delete;

    // Watches <projectRoot>/Content/Scripts, replacing any earlier watch. False (with a reason) if it cannot be watched.
    bool Start(const std::filesystem::path& projectRoot, std::string& error);
    void Stop() noexcept;
    bool IsWatching(const std::filesystem::path& projectRoot) const;

    // The files whose last change is at least `quiet` old, each reported once. `overflow` is set when the system dropped
    // change events (the caller treats every script as changed).
    std::vector<std::string> TakeSettledChanges(std::chrono::milliseconds quiet, bool& overflow);

private:
    void Run(void* directory, void* stopEvent);

    std::filesystem::path m_root;
    void* m_directory = nullptr;
    void* m_stopEvent = nullptr;
    std::thread m_thread;
    std::mutex m_mutex;
    std::map<std::string, std::chrono::steady_clock::time_point> m_pending;
    bool m_overflow = false;
    std::chrono::steady_clock::time_point m_overflowTime;
};
