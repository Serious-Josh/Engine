#include "Ecs/EntityRef.h"

#include <algorithm>
#include <utility>

namespace Ecs
{
    std::optional<std::size_t> ResolveRefLevel(const EntityRef& ref, std::size_t ownerLevel, std::span<const std::string> levelIDs)
    {
        if(ref.level.empty())
        {
            return ownerLevel;
        }

        const auto found = std::ranges::find(levelIDs, ref.level);

        if(found == levelIDs.end())
        {
            return std::nullopt;
        }

        return static_cast<std::size_t>(found - levelIDs.begin());
    }

    EntityRef MakeEntityRef(std::size_t targetLevel, std::string guid, std::size_t ownerLevel, std::span<const std::string> levelIDs)
    {
        EntityRef ref;
        ref.id = std::move(guid);

        if(targetLevel != ownerLevel && targetLevel < levelIDs.size())
        {
            ref.level = levelIDs[targetLevel];
        }

        return ref;
    }

    std::uint32_t AvailabilityQueue::Watch(EntityRef ref, std::size_t ownerLevel, const Resolver& resolve)
    {
        Watched watched;
        watched.watch = m_nextWatch++;
        watched.resolved = resolve(ref, ownerLevel);
        watched.ref = std::move(ref);
        watched.ownerLevel = ownerLevel;
        m_watches.push_back(std::move(watched));
        return m_watches.back().watch;
    }

    bool AvailabilityQueue::Unwatch(std::uint32_t watch)
    {
        const auto removed = std::erase_if(m_watches, [watch](const Watched& watched) { return watched.watch == watch; });
        // A dropped watch's pending events are dropped too: nobody consumes them.
        std::erase_if(m_events, [watch](const AvailabilityEvent& event) { return event.watch == watch; });
        return removed != 0;
    }

    void AvailabilityQueue::Record(const Resolver& resolve)
    {
        for(Watched& watched : m_watches)
        {
            const Entity now = resolve(watched.ref, watched.ownerLevel);

            if(now == watched.resolved)
            {
                continue;
            }

            if(watched.resolved != NullEntity)
            {
                m_events.push_back({watched.watch, false, NullEntity});
            }

            if(now != NullEntity)
            {
                m_events.push_back({watched.watch, true, now});
            }

            watched.resolved = now;
        }
    }

    std::vector<AvailabilityEvent> AvailabilityQueue::Drain()
    {
        return std::exchange(m_events, {});
    }

    void AvailabilityQueue::Clear() noexcept
    {
        m_watches.clear();
        m_events.clear();
    }
}
