#pragma once

#include "Core/JobPool.h"

#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

namespace JobPool
{
    // M-14 (decision C6): cooks items on the pool and consumes them in item order on the calling thread. Build Game uses it so
    // meshes and textures cook in parallel while one thread appends them to the archive in a deterministic order.
    //
    // - produce(i, context) runs as a pool job (with peak bytes estimate(i)) and returns item i's result. It follows the pool's
    //   job rules: pure inputs and outputs, no Wait().
    // - consume(i, result) runs on the calling thread, for i = 0, 1, 2... as each result arrives.
    // - At most inFlightBytes of estimates are submitted and not yet consumed, so finished results waiting for an earlier
    //   item cannot pile up. One item is always in flight, however large.
    // - A job that throws fails the whole run: its message is rethrown (std::runtime_error) when its turn comes. Whenever the
    //   run ends early (that, or consume throwing), queued jobs are cancelled and running ones awaited before the exception
    //   leaves, so jobs never outlive what they reference.
    // The calling thread must not be a pool job (it waits on handles).
    template<class Result, class Estimate, class Produce, class Consume>
    void RunOrdered(Pool& pool, Priority priority, std::size_t count, std::uint64_t inFlightBytes, Estimate&& estimate,
        Produce&& produce, Consume&& consume)
    {
        struct Slot
        {
            std::size_t index = 0;
            std::uint64_t bytes = 0;
            Handle handle;
            std::shared_ptr<std::optional<Result>> result;
        };

        std::deque<Slot> window;

        struct Drain
        {
            std::deque<Slot>& window;

            ~Drain()
            {
                for(auto& slot : window)
                {
                    slot.handle.Cancel();
                }

                for(auto& slot : window)
                {
                    slot.handle.Wait();
                }
            }
        } drain{window};

        std::size_t next = 0;
        std::uint64_t submittedBytes = 0;

        for(std::size_t index = 0; index < count; ++index)
        {
            while(next < count)
            {
                const std::uint64_t bytes = estimate(next);

                if(!window.empty() && (bytes > inFlightBytes || submittedBytes > inFlightBytes - bytes))
                {
                    break;
                }

                Slot slot;
                slot.index = next;
                slot.bytes = bytes;
                slot.result = std::make_shared<std::optional<Result>>();
                slot.handle = pool.Submit(priority, bytes,
                    [&produce, result = slot.result, item = next](const Context& context)
                    {
                        result->emplace(produce(item, context));
                    });
                submittedBytes += bytes;
                window.push_back(std::move(slot));
                ++next;
            }

            Slot& front = window.front();
            front.handle.Wait();

            if(front.handle.GetState() != State::Succeeded || !*front.result)
            {
                const std::string error = front.handle.Error();
                throw std::runtime_error(error.empty() ? "A cook job was cancelled." : error);
            }

            Result result = std::move(**front.result);
            submittedBytes -= front.bytes;
            window.pop_front();
            consume(index, std::move(result));
        }
    }
}
