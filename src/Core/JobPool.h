#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Shared engine-wide pool for CPU asset work: texture decode and BC encode (M-13), mesh import (mesh loading design
// §6.1, decision L8), later OMM baking and streaming decode. One process-wide instance (JobPool::Shared()); tests make
// their own.
//
// Rules every job follows:
// - Pure inputs and outputs. No registry, scene, renderer or UI access, no nested main loop. Results go back through the
//   owner's own Poll/Integrate contract.
// - Never Wait() on another pool job from inside a job (the pool has no work stealing). Split work inside a job with
//   ParallelFor instead, which never deadlocks: the calling thread processes chunks itself.
//
// Scheduling:
// - Two priority classes. Load (something visible is waiting) always runs first. Background (cache fill, re-encodes after
//   an Inspector Save, prefetch, weather steps) never takes more than half the workers while a Load job is queued.
// - The ParallelFor helpers of a Background job are Background work too (streaming phase 1, p1-07): they count towards that
//   half, start after a Load job that can run, and leave after their current chunk when one is queued. Helpers of any other
//   caller come first: that caller is already running and waits on them.
// - First-in first-out within a class. A class's head job blocks the rest of its class until it is admitted, so a large
//   job cannot starve.
// - Memory admission: a job declares its estimated peak bytes. It starts only while the running jobs' sum plus its own
//   fits the budget, except that a job is always admitted when nothing else is running.
namespace JobPool
{
    enum class Priority : std::uint8_t
    {
        Load,
        Background,
    };

    enum class State : std::uint8_t
    {
        Queued,
        Running,
        Succeeded,
        Failed,    // The job threw; Error() has the message.
        Cancelled, // Cancelled before it started; it never ran.
    };

    struct Options
    {
        // 0 picks the default: logical cores minus 8, capped at 16 (half the cores on machines with 8 or fewer, at
        // least 1). ENGINE_JOB_WORKERS=n overrides the default (not an explicit value).
        unsigned workers = 0;
        // 0 picks the default, 2 GiB. ENGINE_JOB_MEMORY_MB=n overrides the default.
        std::uint64_t memoryBudgetBytes = 0;
        // Workers run below normal priority on Windows so the main and render threads stay clear.
        bool lowerThreadPriority = true;
        std::string threadName = "Engine Job";
    };

    class Context
    {
    public:
        // A running job polls this at convenient points and returns early when set. The job's result is then ignored.
        bool CancelRequested() const noexcept
        {
            return m_cancel && m_cancel->load(std::memory_order_relaxed);
        }

    private:
        friend class Pool;
        const std::atomic_bool* m_cancel = nullptr;
    };

    using Function = std::function<void(const Context&)>;

    namespace Detail
    {
        struct Control;
    }

    class Handle
    {
    public:
        Handle() = default;
        bool Valid() const noexcept
        {
            return bool(m_control);
        }
        // A queued job is removed and never runs; a running job sees Context::CancelRequested().
        void Cancel();
        State GetState() const;
        bool Finished() const; // Succeeded, Failed or Cancelled.
        std::string Error() const;
        // Blocks until finished. Never call it from inside a pool job.
        void Wait() const;

    private:
        friend class Pool;
        std::shared_ptr<Detail::Control> m_control;
    };

    struct Statistics
    {
        std::uint64_t submitted = 0;
        std::uint64_t completed = 0;
        std::uint64_t failed = 0;
        std::uint64_t cancelled = 0;
        size_t queuedLoad = 0;
        size_t queuedBackground = 0;
        size_t running = 0;
        std::uint64_t admittedBytes = 0;
    };

    class Pool
    {
    public:
        explicit Pool(const Options& options = {});
        ~Pool(); // Cancels queued jobs, waits for running ones, joins the workers.
        Pool(const Pool&) = delete;
        Pool& operator=(const Pool&) = delete;

        Handle Submit(Priority priority, std::uint64_t peakBytes, Function function);

        // Splits [0, count) into chunks of `grain` and runs `body(begin, end)` on them. The calling thread (a pool job,
        // the main thread, or a cook thread) works on chunks too, and idle workers help, so this returns when every
        // chunk is done. Helpers take no memory admission. Exceptions from `body` are rethrown in the caller.
        void ParallelFor(size_t count, size_t grain, const std::function<void(size_t begin, size_t end)>& body);

        unsigned WorkerCount() const noexcept
        {
            return m_workerCount;
        }
        std::uint64_t MemoryBudget() const noexcept
        {
            return m_budget;
        }
        Statistics GetStatistics() const;

        // The process-wide pool, created on first use with default options and destroyed at exit.
        static Pool& Shared();

        static unsigned DefaultWorkerCount(unsigned logicalCores);

    private:
        struct HelperTask;
        void WorkerMain(unsigned index);
        bool TakeWork(std::unique_lock<std::mutex>& lock, std::shared_ptr<Detail::Control>& job,
            std::shared_ptr<HelperTask>& helper);
        bool Admissible(const Detail::Control& job) const;

        mutable std::mutex m_mutex;
        std::condition_variable m_wake;
        std::deque<std::shared_ptr<Detail::Control>> m_load;
        std::deque<std::shared_ptr<Detail::Control>> m_background;
        std::deque<std::shared_ptr<HelperTask>> m_helpers;
        std::deque<std::shared_ptr<HelperTask>> m_backgroundHelpers;
        std::vector<std::thread> m_workers;
        unsigned m_workerCount = 0; // Set before any worker starts; workers read it, never m_workers.
        std::uint64_t m_budget = 0;
        std::uint64_t m_admittedBytes = 0;
        size_t m_running = 0;
        size_t m_runningBackground = 0;
        size_t m_runningBackgroundHelpers = 0;
        // m_load.size(), readable without the lock by helpers between chunks.
        std::atomic_size_t m_queuedLoad{0};
        bool m_stopping = false;
        Statistics m_statistics;
        bool m_lowerPriority = true;
        std::string m_threadName;
    };
}
