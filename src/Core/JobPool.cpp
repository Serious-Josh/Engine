#include "Core/JobPool.h"

#include <algorithm>
#include <cstdlib>
#include <exception>
#include <stdexcept>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

namespace JobPool
{
    namespace Detail
    {
        struct Control
        {
            Pool* owner = nullptr;
            Priority priority = Priority::Background;
            std::uint64_t peakBytes = 0;
            Function function;
            std::atomic_bool cancel{false};
            mutable std::mutex mutex;
            mutable std::condition_variable finished;
            State state = State::Queued;
            std::string error;
        };
    }

    struct Pool::HelperTask
    {
        size_t count = 0;
        size_t grain = 1;
        size_t chunks = 0;
        const std::function<void(size_t, size_t)>* body = nullptr;
        bool background = false;
        std::atomic_size_t next{0};
        std::atomic_size_t done{0};
        std::mutex mutex;
        std::condition_variable allDone;
        std::exception_ptr failure;

        // Claims and runs chunks until none are left. `body` is read only after a successful claim, and the caller
        // returns only after every claimed chunk is done, so the reference stays valid. With `yield`, returns after a chunk
        // (so always with some progress) once it is non-zero.
        void Work(const std::atomic_size_t* yield = nullptr)
        {
            for(;;)
            {
                const size_t chunk = next.fetch_add(1, std::memory_order_relaxed);

                if(chunk >= chunks)
                {
                    return;
                }

                try
                {
                    const size_t begin = chunk * grain;
                    (*body)(begin, (std::min)(count, begin + grain));
                }
                catch(...)
                {
                    std::lock_guard lock(mutex);

                    if(!failure)
                    {
                        failure = std::current_exception();
                    }

                    // Remaining chunks are skipped; they still count as done.
                    const size_t skipped = next.exchange(chunks);
                    if(skipped < chunks)
                    {
                        done.fetch_add(chunks - skipped, std::memory_order_acq_rel);
                    }
                }

                if(done.fetch_add(1, std::memory_order_acq_rel) + 1 >= chunks)
                {
                    std::lock_guard lock(mutex);
                    allDone.notify_all();
                }

                if(yield && yield->load(std::memory_order_relaxed) != 0)
                {
                    return;
                }
            }
        }
    };

    namespace
    {
        // Whether this thread is running Background pool work: its ParallelFor helpers are Background too.
        thread_local bool t_background = false;

        unsigned ReadEnvironmentNumber(const char* name)
        {
#ifdef _WIN32
            char text[16]{};
            if(GetEnvironmentVariableA(name, text, sizeof(text)) == 0)
            {
                return 0;
            }
            return static_cast<unsigned>(std::strtoul(text, nullptr, 10));
#else
            const char* text = std::getenv(name);
            return text ? static_cast<unsigned>(std::strtoul(text, nullptr, 10)) : 0;
#endif
        }

        void SetCurrentThreadName(const std::string& name, unsigned index)
        {
#ifdef _WIN32
            const std::string full = name + " " + std::to_string(index);
            std::wstring wide(full.begin(), full.end());
            SetThreadDescription(GetCurrentThread(), wide.c_str());
#else
            (void)name;
            (void)index;
#endif
        }

        void Finish(Detail::Control& control, State state, std::string error = {})
        {
            {
                std::lock_guard lock(control.mutex);
                control.state = state;
                control.error = std::move(error);
            }
            control.finished.notify_all();
        }
    }

    void Handle::Cancel()
    {
        if(!m_control)
        {
            return;
        }

        m_control->cancel.store(true, std::memory_order_relaxed);
        bool cancelledQueued = false;

        {
            std::lock_guard lock(m_control->mutex);

            if(m_control->state == State::Queued)
            {
                // The pool skips cancelled entries when it reaches them.
                m_control->state = State::Cancelled;
                cancelledQueued = true;
            }
        }

        if(cancelledQueued)
        {
            m_control->finished.notify_all();
        }
    }

    State Handle::GetState() const
    {
        if(!m_control)
        {
            return State::Cancelled;
        }

        std::lock_guard lock(m_control->mutex);
        return m_control->state;
    }

    bool Handle::Finished() const
    {
        const State state = GetState();
        return state == State::Succeeded || state == State::Failed || state == State::Cancelled;
    }

    std::string Handle::Error() const
    {
        if(!m_control)
        {
            return {};
        }

        std::lock_guard lock(m_control->mutex);
        return m_control->error;
    }

    void Handle::Wait() const
    {
        if(!m_control)
        {
            return;
        }

        std::unique_lock lock(m_control->mutex);
        m_control->finished.wait(lock, [&]
        {
            return m_control->state == State::Succeeded || m_control->state == State::Failed ||
                m_control->state == State::Cancelled;
        });
    }

    unsigned Pool::DefaultWorkerCount(unsigned logicalCores)
    {
        // L2 (Josh, 2026-12-03): logical cores minus 8, capped at 16, never below a quarter of the cores (at least 1).
        const unsigned leaveEight = logicalCores > 8 ? (std::min)(16u, logicalCores - 8) : 0u;
        const unsigned quarter = (std::max)(1u, logicalCores / 4);
        return (std::max)(leaveEight, quarter);
    }

    Pool::Pool(const Options& options)
        : m_lowerPriority(options.lowerThreadPriority), m_threadName(options.threadName)
    {
        unsigned workers = options.workers;

        if(workers == 0)
        {
            workers = ReadEnvironmentNumber("ENGINE_JOB_WORKERS");
            workers = workers ? (std::min)(workers, 64u) : DefaultWorkerCount(std::thread::hardware_concurrency());
        }

        m_budget = options.memoryBudgetBytes;

        if(m_budget == 0)
        {
            const unsigned megabytes = ReadEnvironmentNumber("ENGINE_JOB_MEMORY_MB");
            m_budget = megabytes ? std::uint64_t(megabytes) * 1024 * 1024 : 2ull * 1024 * 1024 * 1024;
        }

        m_workerCount = workers;
        m_workers.reserve(workers);

        for(unsigned index = 0; index < workers; ++index)
        {
            m_workers.emplace_back([this, index] { WorkerMain(index); });
        }
    }

    Pool::~Pool()
    {
        std::vector<std::shared_ptr<Detail::Control>> abandoned;

        {
            std::lock_guard lock(m_mutex);
            m_stopping = true;
            abandoned.insert(abandoned.end(), m_load.begin(), m_load.end());
            abandoned.insert(abandoned.end(), m_background.begin(), m_background.end());
            m_load.clear();
            m_background.clear();
            m_queuedLoad.store(0, std::memory_order_relaxed);
        }

        for(const auto& job : abandoned)
        {
            job->cancel.store(true);
            std::unique_lock lock(job->mutex);
            if(job->state == State::Queued)
            {
                job->state = State::Cancelled;
                lock.unlock();
                job->finished.notify_all();
            }
        }

        m_wake.notify_all();

        for(auto& worker : m_workers)
        {
            worker.join();
        }
    }

    Handle Pool::Submit(Priority priority, std::uint64_t peakBytes, Function function)
    {
        if(!function)
        {
            throw std::invalid_argument("JobPool::Submit needs a function.");
        }

        auto control = std::make_shared<Detail::Control>();
        control->owner = this;
        control->priority = priority;
        control->peakBytes = peakBytes;
        control->function = std::move(function);

        {
            std::lock_guard lock(m_mutex);

            if(m_stopping)
            {
                throw std::runtime_error("JobPool is shutting down.");
            }

            (priority == Priority::Load ? m_load : m_background).push_back(control);
            m_queuedLoad.store(m_load.size(), std::memory_order_relaxed);
            ++m_statistics.submitted;
        }

        m_wake.notify_one();
        Handle handle;
        handle.m_control = std::move(control);
        return handle;
    }

    bool Pool::Admissible(const Detail::Control& job) const
    {
        return m_running == 0 || m_admittedBytes + job.peakBytes <= m_budget;
    }

    bool Pool::TakeWork(std::unique_lock<std::mutex>&, std::shared_ptr<Detail::Control>& job,
        std::shared_ptr<HelperTask>& helper)
    {
        const auto takeHelper = [&helper](std::deque<std::shared_ptr<HelperTask>>& helpers)
        {
            while(!helpers.empty())
            {
                auto candidate = std::move(helpers.front());
                helpers.pop_front();

                if(candidate->next.load(std::memory_order_relaxed) < candidate->chunks)
                {
                    helper = std::move(candidate);
                    return true;
                }
            }

            return false;
        };

        // ParallelFor helpers first: their caller is already running and waiting on them.
        if(takeHelper(m_helpers))
        {
            return true;
        }

        const auto dropCancelled = [this](std::deque<std::shared_ptr<Detail::Control>>& queue)
        {
            while(!queue.empty())
            {
                bool cancelled = false;
                {
                    std::lock_guard lock(queue.front()->mutex);
                    cancelled = queue.front()->state == State::Cancelled;
                }
                if(!cancelled)
                {
                    break;
                }
                queue.pop_front();
                ++m_statistics.cancelled;
            }
        };

        const size_t backgroundCap = (std::max<size_t>)(1, m_workerCount / 2);

        for(;;)
        {
            dropCancelled(m_load);
            dropCancelled(m_background);
            m_queuedLoad.store(m_load.size(), std::memory_order_relaxed);
            const bool backgroundOpen = m_load.empty() || m_runningBackground + m_runningBackgroundHelpers < backgroundCap;
            std::deque<std::shared_ptr<Detail::Control>>* queue = nullptr;

            if(!m_load.empty() && Admissible(*m_load.front()))
            {
                queue = &m_load;
            }
            else if(backgroundOpen && takeHelper(m_backgroundHelpers))
            {
                ++m_runningBackgroundHelpers;
                return true;
            }
            else if(!m_background.empty() && backgroundOpen && Admissible(*m_background.front()))
            {
                queue = &m_background;
            }

            if(!queue)
            {
                return false;
            }

            auto candidate = queue->front();
            {
                // Handle::Cancel may have won the race since dropCancelled looked.
                std::lock_guard lock(candidate->mutex);
                if(candidate->state != State::Queued)
                {
                    continue; // dropCancelled removes it on the next pass.
                }
                candidate->state = State::Running;
            }

            queue->pop_front();
            m_queuedLoad.store(m_load.size(), std::memory_order_relaxed);
            ++m_running;
            if(candidate->priority == Priority::Background)
            {
                ++m_runningBackground;
            }
            m_admittedBytes += candidate->peakBytes;
            job = std::move(candidate);
            return true;
        }
    }

    void Pool::WorkerMain(unsigned index)
    {
#ifdef _WIN32
        if(m_lowerPriority)
        {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        }
#endif
        SetCurrentThreadName(m_threadName, index);

        for(;;)
        {
            std::shared_ptr<Detail::Control> job;
            std::shared_ptr<HelperTask> helper;

            {
                std::unique_lock lock(m_mutex);
                m_wake.wait(lock, [&] { return m_stopping || TakeWork(lock, job, helper); });

                if(!job && !helper)
                {
                    return; // Stopping with nothing taken.
                }
            }

            if(helper)
            {
                t_background = helper->background;
                helper->Work(helper->background ? &m_queuedLoad : nullptr);
                t_background = false;

                if(helper->background)
                {
                    {
                        std::lock_guard lock(m_mutex);
                        --m_runningBackgroundHelpers;

                        // Left for a Load job with chunks to go: an idle worker may carry on.
                        if(helper->next.load(std::memory_order_relaxed) < helper->chunks)
                        {
                            m_backgroundHelpers.push_front(std::move(helper));
                        }
                    }
                    m_wake.notify_one();
                }

                continue;
            }

            State result = State::Succeeded;
            std::string error;
            t_background = job->priority == Priority::Background;

            try
            {
                Context context;
                context.m_cancel = &job->cancel;
                job->function(context);
            }
            catch(const std::exception& exception)
            {
                result = State::Failed;
                error = exception.what();
            }
            catch(...)
            {
                result = State::Failed;
                error = "Unknown exception in job.";
            }

            t_background = false;
            job->function = nullptr; // Release captured inputs before reporting.

            {
                std::lock_guard lock(m_mutex);
                --m_running;
                if(job->priority == Priority::Background)
                {
                    --m_runningBackground;
                }
                m_admittedBytes -= job->peakBytes;
                ++(result == State::Failed ? m_statistics.failed : m_statistics.completed);
            }

            Finish(*job, result, std::move(error));
            // Admission and the background cap may have opened for queued jobs.
            m_wake.notify_all();
        }
    }

    void Pool::ParallelFor(size_t count, size_t grain, const std::function<void(size_t, size_t)>& body)
    {
        if(count == 0)
        {
            return;
        }

        grain = (std::max<size_t>)(1, grain);
        auto task = std::make_shared<HelperTask>();
        task->count = count;
        task->grain = grain;
        task->chunks = (count + grain - 1) / grain;
        task->body = &body;
        task->background = t_background;

        const size_t helpers = (std::min)(task->chunks - 1, size_t(m_workerCount));

        if(helpers > 0)
        {
            {
                std::lock_guard lock(m_mutex);
                for(size_t index = 0; index < helpers; ++index)
                {
                    (task->background ? m_backgroundHelpers : m_helpers).push_back(task);
                }
            }
            m_wake.notify_all();
        }

        task->Work();

        {
            std::unique_lock lock(task->mutex);
            task->allDone.wait(lock, [&] { return task->done.load(std::memory_order_acquire) >= task->chunks; });
        }

        if(task->failure)
        {
            std::rethrow_exception(task->failure);
        }
    }

    Statistics Pool::GetStatistics() const
    {
        std::lock_guard lock(m_mutex);
        Statistics statistics = m_statistics;
        statistics.queuedLoad = m_load.size();
        statistics.queuedBackground = m_background.size();
        statistics.running = m_running;
        statistics.admittedBytes = m_admittedBytes;
        return statistics;
    }

    Pool& Pool::Shared()
    {
        static Pool pool;
        return pool;
    }
}
