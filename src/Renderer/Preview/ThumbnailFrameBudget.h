#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>

// Editor speed P3 (decision T3, 2026-12-22): one main-thread time budget per frame for all thumbnail work: material and mesh
// result handling, texture and pixel uploads, and their recording. Measured with a steady clock. At least one item runs every
// frame, so progress never stalls; after that an item starts only while the frame's spent time is under the budget, so the
// budget is exceeded by at most the one item that crossed it. Main thread only.
namespace ThumbnailFrameBudget
{
    inline constexpr double kBudgetMilliseconds = 0.5;

    struct State
    {
        double spentMilliseconds = 0.0;
        std::uint32_t items = 0;
        // Diagnostics: the wall time of the frame's thumbnail entry points (EntryPoint scopes) and the largest single item.
        double frameMilliseconds = 0.0;
        double largestItemMilliseconds = 0.0;
        std::uint64_t frame = 0;
    };

    inline State& Current()
    {
        static State state;
        return state;
    }

    // The Engine frame's first thumbnail call (Renderer::PrepareMaterialPreviewTextures).
    inline void BeginFrame()
    {
        State& state = Current();
        const std::uint64_t frame = state.frame + 1;
        state = State{};
        state.frame = frame;
    }

    inline bool MayStart()
    {
        const State& state = Current();
        return state.items == 0 || state.spentMilliseconds < kBudgetMilliseconds;
    }

    // One budgeted item (a result applied, an upload or a job recorded). Ends when destroyed.
    class Item
    {
    public:
        Item() : m_start(std::chrono::steady_clock::now())
        {
        }

        ~Item()
        {
            const double elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - m_start).count();
            State& state = Current();
            state.spentMilliseconds += elapsed;
            state.largestItemMilliseconds = (std::max)(state.largestItemMilliseconds, elapsed);
            ++state.items;
        }

        Item(const Item&) = delete;
        Item& operator=(const Item&) = delete;

    private:
        std::chrono::steady_clock::time_point m_start;
    };

    // The outermost thumbnail calls of a frame (Renderer's preview poll, mesh poll and the recording of thumbnail work), for
    // the Editor phase timing. Never nest one inside another.
    class EntryPoint
    {
    public:
        EntryPoint() : m_start(std::chrono::steady_clock::now())
        {
        }

        ~EntryPoint()
        {
            Current().frameMilliseconds +=
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - m_start).count();
        }

        EntryPoint(const EntryPoint&) = delete;
        EntryPoint& operator=(const EntryPoint&) = delete;

    private:
        std::chrono::steady_clock::time_point m_start;
    };
}
