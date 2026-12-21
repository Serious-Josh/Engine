#pragma once

#include "Scene/RenderSlotTable.h"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <deque>
#include <functional>
#include <vector>

// The objects whose meshes are still to be made resident, grouped by the Local Level they came with. A level appears only once
// all its meshes are resident, so the level nearest to a streaming source is finished before another one is started.
class ResidencyOrder
{
public:
    // Objects without a level (created by hand, or given back by a canceled batch) come before every level.
    static constexpr std::size_t NoLevel = static_cast<std::size_t>(-1);

    // ENGINE_RESIDENCY_NEAREST_FIRST=0: objects in the order they were committed.
    static bool NearestFirst()
    {
        static const bool enabled = []
        {
            const char* value = std::getenv("ENGINE_RESIDENCY_NEAREST_FIRST");
            return !value || value[0] != '0';
        }();
        return enabled;
    }

    void Add(std::size_t level, const std::vector<RenderObjectID>& slots)
    {
        if(slots.empty())
        {
            return;
        }

        const auto found = std::ranges::find(m_groups, level, &Group::level);
        Group& group = found != m_groups.end() ? *found : m_groups.emplace_back(Group{level, {}});
        group.slots.insert(group.slots.end(), slots.begin(), slots.end());
        m_size += slots.size();
    }

    void AddFirst(RenderObjectID slot)
    {
        Add(NoLevel, {slot});
    }

    // Once per frame, before the first Front: `distance` is asked for each waiting level (metres; negative when unknown, which
    // comes last). Levels at equal distances keep the order they arrived in.
    void Choose(const std::function<float(std::size_t)>& distance)
    {
        for(Group& group : m_groups)
        {
            group.distance = group.level == NoLevel ? -1.0f : distance(group.level);

            if(group.level != NoLevel && !(group.distance >= 0.0f))
            {
                group.distance = UnknownDistance;
            }
        }

        std::ranges::stable_sort(m_groups, {}, &Group::distance);
    }

    bool Empty() const
    {
        return m_size == 0;
    }

    std::size_t Size() const
    {
        return m_size;
    }

    RenderObjectID Front() const
    {
        return m_groups.front().slots.front();
    }

    void PopFront()
    {
        m_groups.front().slots.pop_front();
        --m_size;

        if(m_groups.front().slots.empty())
        {
            m_groups.erase(m_groups.begin());
        }
    }

    // The level the front object came with.
    std::size_t FrontLevel() const
    {
        return m_groups.front().level;
    }

    // Puts an object a batch had no room for back in front of its level.
    void Return(std::size_t level, RenderObjectID slot)
    {
        auto found = std::ranges::find(m_groups, level, &Group::level);
        found = found != m_groups.end() ? found : m_groups.insert(m_groups.begin(), Group{level, {}});
        found->slots.push_front(slot);
        ++m_size;
    }

    void Clear()
    {
        m_groups.clear();
        m_size = 0;
    }

private:
    static constexpr float UnknownDistance = 1.0e30f;

    struct Group
    {
        std::size_t level = NoLevel;
        std::deque<RenderObjectID> slots;
        float distance = UnknownDistance;
    };

    std::vector<Group> m_groups;
    std::size_t m_size = 0;
};
