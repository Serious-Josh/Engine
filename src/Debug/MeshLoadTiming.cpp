#include "Debug/MeshLoadTiming.h"

#include "Core/Log.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>

#include <Windows.h>
#include <psapi.h>

namespace MeshLoadTiming
{
    namespace
    {
        std::atomic<std::int64_t> activationNanoseconds{0};
        std::atomic<std::uint64_t> hashedMainBytes{0};
        std::atomic<std::uint64_t> hashedOtherBytes{0};
        std::atomic<std::thread::id> mainThread{};
        // Main thread only: wall time between frames since activation (BatchFrame runs once per frame).
        std::int64_t lastFrameNanoseconds = 0;
        double worstFrameWallMilliseconds = 0.0;
        std::uint64_t framesOver100Milliseconds = 0;
        thread_local ImportSplit currentImport;

        struct BatchState
        {
            bool open = false;
            std::size_t objects = 0;
            double stageMilliseconds = 0.0;
            double frameMilliseconds = 0.0;
            double worstFrameMilliseconds = 0.0;
            std::uint64_t frames = 0;
            double stagedAt = 0.0;
            std::uint64_t index = 0;
        };

        BatchState batch;

        std::int64_t NowNanoseconds()
        {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
        }

        std::uint64_t ProcessCommitBytes()
        {
            PROCESS_MEMORY_COUNTERS_EX counters{};
            counters.cb = sizeof(counters);

            if(!K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
                sizeof(counters)))
            {
                return 0;
            }

            return counters.PrivateUsage;
        }

        std::string Fixed(double value)
        {
            char text[32]{};
            std::snprintf(text, sizeof(text), "%.2f", value);
            return text;
        }
    }

    bool Enabled()
    {
        static const bool enabled = GetEnvironmentVariableA("ENGINE_MESH_LOAD_TIMING", nullptr, 0) != 0;
        return enabled;
    }

    double Since()
    {
        const std::int64_t elapsed = NowNanoseconds() - activationNanoseconds.load(std::memory_order_relaxed);
        return static_cast<double>(elapsed) / 1.0e6;
    }

    void MarkActivation(std::uint64_t session, std::size_t eligible)
    {
        if(!Enabled())
        {
            return;
        }

        mainThread.store(std::this_thread::get_id(), std::memory_order_relaxed);
        ReportHashedBytes("before activation");
        activationNanoseconds.store(NowNanoseconds(), std::memory_order_relaxed);
        lastFrameNanoseconds = 0;
        worstFrameWallMilliseconds = 0.0;
        framesOver100Milliseconds = 0;
        Log("activate|session=" + std::to_string(session) + "|eligible=" + std::to_string(eligible));
    }

    void AddHashedBytes(std::uint64_t bytes)
    {
        if(!Enabled())
        {
            return;
        }

        const bool onMainThread = mainThread.load(std::memory_order_relaxed) == std::this_thread::get_id();
        auto& counter = onMainThread ? hashedMainBytes : hashedOtherBytes;
        counter.fetch_add(bytes, std::memory_order_relaxed);
    }

    void ReportHashedBytes(std::string_view label)
    {
        if(!Enabled())
        {
            return;
        }

        const double mainMiB = static_cast<double>(hashedMainBytes.load()) / (1024.0 * 1024.0);
        const double otherMiB = static_cast<double>(hashedOtherBytes.load()) / (1024.0 * 1024.0);
        Log("hash|" + std::string(label) + "|t=" + Fixed(Since()) + "|mainMiB=" + Fixed(mainMiB) + "|otherMiB=" +
            Fixed(otherMiB) + "|worstFrameWallMs=" + Fixed(worstFrameWallMilliseconds) + "|framesOver100Ms=" +
            std::to_string(framesOver100Milliseconds));
    }

    void BeginImport()
    {
        currentImport = {};
    }

    ImportSplit& CurrentImport()
    {
        return currentImport;
    }

    ImportSplit TakeImport()
    {
        const ImportSplit result = currentImport;
        currentImport = {};
        return result;
    }

    struct CommitPeakSampler::State
    {
        std::uint64_t baseline = 0;
        std::atomic<std::uint64_t> peak{0};
        std::mutex mutex;
        std::condition_variable wake;
        bool stop = false;
        std::thread sampler;
    };

    CommitPeakSampler::CommitPeakSampler()
    {
        if(!Enabled())
        {
            return;
        }

        m_state = new State;
        m_state->baseline = ProcessCommitBytes();
        m_state->peak = m_state->baseline;
        State* state = m_state;

        m_state->sampler = std::thread([state]
        {
            std::unique_lock lock(state->mutex);

            while(!state->stop)
            {
                const std::uint64_t commit = ProcessCommitBytes();

                if(commit > state->peak.load(std::memory_order_relaxed))
                {
                    state->peak.store(commit, std::memory_order_relaxed);
                }

                state->wake.wait_for(lock, std::chrono::milliseconds(1));
            }
        });
    }

    CommitPeakSampler::~CommitPeakSampler()
    {
        if(!m_state)
        {
            return;
        }

        {
            std::lock_guard lock(m_state->mutex);
            m_state->stop = true;
        }

        m_state->wake.notify_all();
        m_state->sampler.join();
        delete m_state;
    }

    std::uint64_t CommitPeakSampler::PeakGrowthBytes() const
    {
        if(!m_state)
        {
            return 0;
        }

        const std::uint64_t peak = (std::max)(m_state->peak.load(std::memory_order_relaxed), ProcessCommitBytes());
        return peak > m_state->baseline ? peak - m_state->baseline : 0;
    }

    void BatchStaged(std::size_t objects, double stageMilliseconds)
    {
        if(!Enabled())
        {
            return;
        }

        batch.open = true;
        batch.objects = objects;
        batch.stageMilliseconds = stageMilliseconds;
        batch.frameMilliseconds = 0.0;
        batch.worstFrameMilliseconds = 0.0;
        batch.frames = 0;
        batch.stagedAt = Since();
    }

    void BatchFrame(double residencyMilliseconds, double acceptMilliseconds)
    {
        if(!Enabled())
        {
            return;
        }

        const std::int64_t now = NowNanoseconds();

        if(lastFrameNanoseconds != 0)
        {
            const double wall = static_cast<double>(now - lastFrameNanoseconds) / 1.0e6;
            worstFrameWallMilliseconds = (std::max)(worstFrameWallMilliseconds, wall);
            framesOver100Milliseconds += wall > 100.0 ? 1 : 0;
        }

        lastFrameNanoseconds = now;

        if(!batch.open)
        {
            return;
        }

        const double frameMilliseconds = residencyMilliseconds + acceptMilliseconds;
        batch.frameMilliseconds += frameMilliseconds;
        batch.worstFrameMilliseconds = (std::max)(batch.worstFrameMilliseconds, frameMilliseconds);
        ++batch.frames;
    }

    void BatchPublished(std::size_t objects)
    {
        if(!Enabled() || !batch.open)
        {
            return;
        }

        batch.open = false;
        ++batch.index;
        Log("batch|" + std::to_string(batch.index) + "|t=" + Fixed(Since()) + "|objects=" + std::to_string(objects) +
            "|stageMs=" + Fixed(batch.stageMilliseconds) + "|frames=" + std::to_string(batch.frames) + "|residencyCpuMs=" +
            Fixed(batch.frameMilliseconds) + "|worstFrameCpuMs=" + Fixed(batch.worstFrameMilliseconds) + "|wallMs=" +
            Fixed(Since() - batch.stagedAt));
    }

    void BatchDropped()
    {
        if(!Enabled() || !batch.open)
        {
            return;
        }

        batch.open = false;
        Log("batch|dropped|t=" + Fixed(Since()) + "|objects=" + std::to_string(batch.objects));
    }

    void Log(std::string_view line)
    {
        if(!Enabled())
        {
            return;
        }

        ::Log::Info("MESHLOAD|" + std::string(line));
    }
}
