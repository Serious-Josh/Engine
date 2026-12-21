#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string_view>

// How fast mesh residency batches go out while a level streams in: one per frame, sized from what batches measured, with a
// bounded number of them still running on the GPU.
namespace ResidencyPacing
{
    // The main thread's streaming time per frame, and the part of it mesh batches get even beside a level's commit.
    // (Aims below the 2 ms a frame may spend: batches vary around their estimate.)
    inline constexpr double FrameBudgetMilliseconds = 1.6;
    inline constexpr double GuaranteedMilliseconds = 0.8;
    // A level's commit and a mesh batch that together would take longer than this go in different frames: most of a batch's cost
    // does not depend on its size, so a small one beside a commit is the expensive way to load. ENGINE_RESIDENCY_SHARED_MS=<ms>
    // (2: as before).
    inline double SharedFrameMilliseconds()
    {
        static const double milliseconds = []
        {
            const char* value = std::getenv("ENGINE_RESIDENCY_SHARED_MS");
            return value && *value ? std::atof(value) : FrameBudgetMilliseconds;
        }();
        return milliseconds;
    }

    // Verification: overrides ENGINE_RESIDENCY_OVERLAP.
    inline std::optional<bool> overlapForTesting;

    // A batch is published in the frame that submits it: its GPU work runs on the frame queue ahead of the frame that first
    // uses it. ENGINE_RESIDENCY_OVERLAP=0: one batch at a time, published once the GPU finished it, in turns with level commits.
    inline bool OverlapEnabled()
    {
        static const bool enabled = []
        {
            const char* value = std::getenv("ENGINE_RESIDENCY_OVERLAP");
            return !value || value[0] != '0';
        }();
        return overlapForTesting.value_or(enabled);
    }

    // The main-thread cost of a batch, as a fixed part plus a part per object, fitted to the batches measured so far (recent ones
    // weigh more). Starts from typical costs, which keep some weight so equally sized batches still give a usable fit.
    class BatchCost
    {
    public:
        void Observe(std::size_t objects, double milliseconds)
        {
            if(objects == 0 || !(milliseconds > 0.0))
            {
                return;
            }

            // A hitch from elsewhere in the frame must not shrink the next batches to nothing.
            const double cost = (std::min)(milliseconds, OutlierFactor * Estimate(objects));
            const double count = static_cast<double>(objects);
            m_weight = m_weight * Decay + 1.0;
            m_count = m_count * Decay + count;
            m_countSquared = m_countSquared * Decay + count * count;
            m_cost = m_cost * Decay + cost;
            m_countCost = m_countCost * Decay + count * cost;
            Fit();
        }

        double Estimate(std::size_t objects) const
        {
            return m_fixed + m_perObject * static_cast<double>(objects);
        }

        // The most objects a batch may hold to fit the budget (at least MinimumBatch, so loading always goes on).
        std::size_t BatchFor(double budgetMilliseconds, std::size_t maximum) const
        {
            const double room = (budgetMilliseconds - m_fixed) / m_perObject;
            const double bounded = std::clamp(room, 0.0, static_cast<double>(maximum));
            return std::clamp(static_cast<std::size_t>(bounded), (std::min)(MinimumBatch, maximum), maximum);
        }

        static constexpr std::size_t MinimumBatch = 4;

    private:
        static constexpr double Decay = 0.9;
        static constexpr double OutlierFactor = 3.0;
        static constexpr double PriorWeight = 0.5;
        static constexpr double PriorFixed = 0.8;
        static constexpr double PriorPerObject = 0.04;
        static constexpr double PriorCount = 32.0;
        static constexpr double MinimumPerObject = 0.001;

        void Fit()
        {
            // Two standing observations: the typical cost of an empty batch and of one of PriorCount objects.
            const double weight = m_weight + 2.0 * PriorWeight;
            const double count = m_count + PriorWeight * PriorCount;
            const double countSquared = m_countSquared + PriorWeight * PriorCount * PriorCount;
            const double priorCost = PriorFixed + PriorPerObject * PriorCount;
            const double cost = m_cost + PriorWeight * (PriorFixed + priorCost);
            const double countCost = m_countCost + PriorWeight * PriorCount * priorCost;
            const double spread = weight * countSquared - count * count;
            m_perObject = (std::max)((weight * countCost - count * cost) / spread, MinimumPerObject);
            m_fixed = (std::max)((cost - m_perObject * count) / weight, 0.0);
        }

        double m_weight = 0.0;
        double m_count = 0.0;
        double m_countSquared = 0.0;
        double m_cost = 0.0;
        double m_countCost = 0.0;
        double m_fixed = PriorFixed;
        double m_perObject = PriorPerObject;
    };

    // How many batches may be running on the GPU at once: two, more only while the GPU keeps falling behind.
    class Depth
    {
    public:
        static constexpr unsigned int Minimum = 2;
        static constexpr unsigned int Maximum = 4;

        // Asked once per frame that could submit a batch.
        bool Admit(unsigned int inFlight)
        {
            if(inFlight >= m_limit)
            {
                m_spareFrames = 0;
                m_limit = (std::min)(m_limit + 1, Maximum);
                return false;
            }

            m_spareFrames = inFlight + 1 < m_limit ? m_spareFrames + 1 : 0;

            if(m_spareFrames >= ShrinkAfterFrames)
            {
                m_spareFrames = 0;
                m_limit = (std::max)(m_limit - 1, Minimum);
            }

            return true;
        }

        unsigned int GetLimit() const
        {
            return m_limit;
        }

    private:
        static constexpr unsigned int ShrinkAfterFrames = 30;

        unsigned int m_limit = Minimum;
        unsigned int m_spareFrames = 0;
    };

    // ENGINE_BLAS_TRIANGLES_PER_FRAME=<n>: the most triangles of new acceleration structures one frame builds while levels stream
    // in (default 250,000, about 2 ms of GPU time). 0: the former limit per batch.
    inline std::size_t MaximumTrianglesPerFrame()
    {
        static const std::size_t maximum = []
        {
            const char* value = std::getenv("ENGINE_BLAS_TRIANGLES_PER_FRAME");
            return value && *value ? static_cast<std::size_t>((std::max)(std::atoll(value), 0LL)) : std::size_t{250000};
        }();
        return maximum;
    }

    // A streamed level's objects are checked on the worker that reads it, objects of one insertion share the answers about the assets
    // they name, and a mesh batch published in the frame that prepared it is not validated a second time. Debug checks again and
    // compares. ENGINE_STREAM_PREPARED=0: everything is checked again at every stage, as before.
    inline bool PreparedRecordsEnabled()
    {
        static const bool enabled = []
        {
            const char* value = std::getenv("ENGINE_STREAM_PREPARED");
            return !value || std::string_view(value) != "0";
        }();
        return enabled;
    }

    // What a batch joining a running game, or a frame's physics poses, cannot have changed is not checked again. Debug checks it
    // again and compares. ENGINE_SESSION_KEEP_CHECK=0: the whole World is checked each time, as before.
    inline bool KeepSessionChecksEnabled()
    {
        static const bool enabled = []
        {
            const char* value = std::getenv("ENGINE_SESSION_KEEP_CHECK");
            return !value || std::string_view(value) != "0";
        }();
        return enabled;
    }

    // A batch checks each of its meshes once while the mesh's source stays locked, not once for every object and step. Debug checks
    // again and compares. ENGINE_RESIDENCY_CHECK_ONCE=0: every time, as before.
    inline bool CheckMeshesOnceEnabled()
    {
        static const bool enabled = []
        {
            const char* value = std::getenv("ENGINE_RESIDENCY_CHECK_ONCE");
            return !value || std::string_view(value) != "0";
        }();
        return enabled;
    }

    // Staging checks every object of a batch; its preparation in the same frame uses those answers while nothing they read has changed.
    // Debug checks again and compares. ENGINE_RESIDENCY_REUSE_STAGED=0: each step checks every object again, as before.
    inline bool ReuseStagedChecksEnabled()
    {
        static const bool enabled = []
        {
            const char* value = std::getenv("ENGINE_RESIDENCY_REUSE_STAGED");
            return !value || std::string_view(value) != "0";
        }();
        return enabled && OverlapEnabled() && PreparedRecordsEnabled();
    }

    // C9 (W-20b): while levels stream (not while a scene opens or behind the loading screen), a mesh batch staged in a frame
    // prepares its renderer candidate in the next one, so gathering and staging and the candidate's preparation each get a frame;
    // staging's checks (and its source pins) then serve the next frame's preparation too. The batch cost model sizes batches by
    // the larger half. ENGINE_RESIDENCY_SPLIT_PREPARE=0: both in one frame (before C9).
    inline bool PreparationSplitEnabled()
    {
        static const bool enabled = []
        {
            const char* value = std::getenv("ENGINE_RESIDENCY_SPLIT_PREPARE");
            return !value || value[0] != '0';
        }();
        return enabled && OverlapEnabled();
    }

    // While levels stream in, the ray-tracing scene structure is kept and rebuilt in place instead of being created again for a
    // batch. ENGINE_STREAM_KEEP_TLAS=0: created again whenever it is full or many instances changed, as before.
    inline bool KeepTopLevelEnabled()
    {
        static const bool enabled = []
        {
            const char* value = std::getenv("ENGINE_STREAM_KEEP_TLAS");
            return !value || std::string_view(value) != "0";
        }();
        return enabled;
    }

    // A batch that keeps the live ray-tracing scene structure updates every instance whose geometry has another address. Clearing out
    // unused geometry renumbers the rest, so equal numbers do not mean the same geometry: an instance hidden before and after kept the
    // address of freed memory. ENGINE_STREAM_TLAS_ADDRESSES=0: only numbers and masks are compared, as before.
    inline bool CompareInstanceAddresses()
    {
        static const bool enabled = []
        {
            const char* value = std::getenv("ENGINE_STREAM_TLAS_ADDRESSES");
            return !value || std::string_view(value) != "0";
        }();
        return enabled;
    }

    // The instances a structure for `slots` objects has room for when they outgrew the previous one: a scene that grew once
    // usually goes on growing, and every further structure costs a whole pass over the scene.
    inline std::size_t GrownInstanceCapacity(std::size_t slots)
    {
        return slots + (std::max)(std::size_t{1024}, slots / 2);
    }

    // The triangles of new acceleration structures frames may build: about 1 ms of GPU time always, more while the GPU waits.
    class TriangleBudget
    {
    public:
        // Once per frame. Spare: the GPU's idle time in recent frames. An overdraft is paid back by the frames after it.
        void BeginFrame(double spareGpuMilliseconds, std::size_t maximum)
        {
            const double guaranteed = static_cast<double>(maximum) * GuaranteedShare;
            const double allowance = (std::min)(static_cast<double>(maximum),
                guaranteed + (std::max)(spareGpuMilliseconds, 0.0) * TrianglesPerMillisecond);
            m_left = (std::min)(m_left + allowance, allowance);
            m_spent = 0.0;
        }

        // A mesh over the whole budget still builds, as the only new one of its frame.
        bool Allows(std::size_t triangles) const
        {
            return m_left > 0.0 && (m_spent == 0.0 || static_cast<double>(triangles) <= m_left);
        }

        void Spend(std::size_t triangles)
        {
            m_left -= static_cast<double>(triangles);
            m_spent += static_cast<double>(triangles);
        }

        // The GPU time of what was built since BeginFrame.
        double SpentMilliseconds() const
        {
            return m_spent / TrianglesPerMillisecond;
        }

    private:
        static constexpr double GuaranteedShare = 0.5;
        static constexpr double TrianglesPerMillisecond = 125000.0;

        double m_left = 0.0;
        double m_spent = 0.0;
    };

    // The GPU's idle time per frame, averaged over recent ones: the frame's length less its own GPU work and less the
    // acceleration structures built beside it, which the frame's GPU time does not include.
    class SpareGpuTime
    {
    public:
        void Observe(double frameMilliseconds, double gpuMilliseconds, double buildMilliseconds)
        {
            // Without a GPU time nothing is known to be spare.
            const double spare = gpuMilliseconds > 0.0 ?
                std::clamp(frameMilliseconds - gpuMilliseconds - buildMilliseconds, 0.0, MaximumMilliseconds) : 0.0;
            m_milliseconds += (spare - m_milliseconds) * Blend;
        }

        double Milliseconds() const
        {
            return (std::max)(m_milliseconds - Margin, 0.0);
        }

    private:
        static constexpr double Blend = 0.1;
        // Frames always wait a little, also when the GPU is busy all the time.
        static constexpr double Margin = 0.5;
        static constexpr double MaximumMilliseconds = 10.0;

        double m_milliseconds = 0.0;
    };
}
