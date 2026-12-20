#pragma once

#include "Core/BackgroundTasks.h"
#include "Engine/LevelProxyBake.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

// What a World's Local Levels have baked, and the bakes that bring it up to date. Everything is read from the saved files on one worker
// thread, one level at a time, so a World is baked whole whatever is loaded; a level whose input did not change is not baked again.
namespace WorldBakes
{
    enum class State
    {
        // Not looked at yet.
        Unknown,
        // Never baked, or its content changed since.
        Outdated,
        Baking,
        UpToDate,
        Failed
    };

    const char* StateName(State state) noexcept;

    struct LevelStatus
    {
        std::string id;
        State state = State::Unknown;
        // The last bake's numbers, or why it failed.
        std::string detail;
    };

    enum class Mode
    {
        // Compares only.
        Check,
        BakeOutdated,
        BakeAll
    };

    class Job
    {
    public:
        // `levels`: the ones to look at. `tasks` may be null.
        Job(LevelProxyBake::Project project, std::vector<LevelProxyBake::Level> levels, Mode mode, unsigned threads,
            BackgroundTaskManager* tasks);
        // Stops at the next step and waits for it.
        ~Job();
        Job(const Job&) = delete;
        Job& operator=(const Job&) = delete;

        void Cancel() noexcept;

        struct Result
        {
            LevelStatus status;
            // Files to publish.
            std::optional<LevelProxyBake::Files> files;
        };

        // The results since the last call, in order. A Baking one is followed by the outcome.
        std::vector<Result> Take();
        // Nothing is left to take.
        bool IsFinished() const;

        Mode GetMode() const noexcept
        {
            return m_mode;
        }

    private:
        void Run();
        void Add(Result result);

        // Results waiting to be taken hold files on disk: the worker goes no further ahead than this.
        static constexpr std::size_t MostWaiting = 8;

        const LevelProxyBake::Project m_project;
        const std::vector<LevelProxyBake::Level> m_levels;
        const Mode m_mode;
        const unsigned m_threads;
        BackgroundTaskHandle m_task;
        std::atomic<bool> m_cancel{false};
        mutable std::mutex m_mutex;
        std::condition_variable m_taken;
        std::deque<Result> m_results;
        bool m_done = false;
        std::thread m_thread;
    };
}
