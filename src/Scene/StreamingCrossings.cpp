#include "Scene/StreamingCrossings.h"

#include <algorithm>
#include <cmath>
#include <optional>

namespace LevelStreaming
{
namespace
{
Vector3 ToLocal(const Matrix4& inverse, const Vector3& point)
{
    const auto row = [&](int index)
    {
        return inverse[index][0] * point.x + inverse[index][1] * point.y + inverse[index][2] * point.z + inverse[index][3];
    };
    return Vector3(row(0), row(1), row(2));
}

// How far along the segment (0-1) it enters the box of these half sizes around the origin; none when it misses it.
std::optional<float> Enters(const Vector3& from, const Vector3& to, const std::array<float, 3>& half)
{
    const float start[] = {from.x, from.y, from.z};
    const float step[] = {to.x - from.x, to.y - from.y, to.z - from.z};
    float enter = 0.0f;
    float leave = 1.0f;

    for(int axis = 0; axis < 3; ++axis)
    {
        if(std::abs(step[axis]) < 1.0e-6f)
        {
            if(std::abs(start[axis]) > half[axis])
            {
                return std::nullopt;
            }

            continue;
        }

        const float first = (-half[axis] - start[axis]) / step[axis];
        const float second = (half[axis] - start[axis]) / step[axis];
        enter = (std::max)(enter, (std::min)(first, second));
        leave = (std::min)(leave, (std::max)(first, second));
    }

    return enter <= leave ? std::optional(enter) : std::nullopt;
}
}

void Crossings::Hold(Controller& controller, const std::string& level, Claim claim)
{
    if(const auto index = controller.FindLevel(level))
    {
        // Removed and made again, so a level that failed to load is tried again.
        Drop(controller, level);
        controller.SetClaim(*index, claim.kind, claim.wanted, claim.owner);
        m_held.insert_or_assign(level, std::move(claim));
    }
}

void Crossings::Drop(Controller& controller, const std::string& level)
{
    const auto held = m_held.find(level);

    if(held == m_held.end())
    {
        return;
    }

    if(const auto index = controller.FindLevel(level))
    {
        controller.SetClaim(*index, held->second.kind, LevelState::Unloaded, held->second.owner);
    }

    m_held.erase(held);
}

void Crossings::SetStartLevels(Controller& controller, std::span<const std::string> levels)
{
    if(std::ranges::equal(m_startLevels, levels))
    {
        return;
    }

    for(const std::string& level : m_startLevels)
    {
        const auto held = m_held.find(level);

        if(held != m_held.end() && held->second.kind == ClaimKind::Start && std::ranges::find(levels, level) == levels.end())
        {
            Drop(controller, level);
        }
    }

    for(const std::string& level : levels)
    {
        if(std::ranges::find(m_startLevels, level) == m_startLevels.end())
        {
            Hold(controller, level, {ClaimKind::Start, LevelState::Active, "World"});
        }
    }

    m_startLevels.assign(levels.begin(), levels.end());
}

void Crossings::Reset(Controller& controller)
{
    while(!m_held.empty())
    {
        Drop(controller, std::string(m_held.begin()->first));
    }

    *this = {};
}

std::vector<Crossings::HeldLevel> Crossings::Held() const
{
    std::vector<HeldLevel> levels;

    for(const auto& [level, claim] : m_held)
    {
        levels.push_back({level, claim.wanted == LevelState::Active});
    }

    return levels;
}

void Crossings::Restore(Controller& controller, std::span<const HeldLevel> levels)
{
    while(!m_held.empty())
    {
        Drop(controller, std::string(m_held.begin()->first));
    }

    for(const HeldLevel& level : levels)
    {
        Hold(controller, level.level, {ClaimKind::Crossing, level.active ? LevelState::Active : LevelState::Revealed, "Saved game"});
    }

    m_restored = true;
}

void Crossings::Update(Controller& controller, std::span<const Crossing> crossings, std::span<const Traveller> travellers)
{
    struct Entry
    {
        float along = 0.0f;
        const Crossing* crossing = nullptr;
    };

    std::set<std::pair<std::string, std::string>> inside;
    const bool entersBoxes = !std::exchange(m_restored, false);
    const bool startHolds = !m_started && (!m_held.empty() || !entersBoxes);

    for(const Traveller& traveller : travellers)
    {
        const auto previous = m_previous.find(traveller.id);
        const bool walked = previous != m_previous.end() && (traveller.position - previous->second).Length() <= LongestStep;
        std::vector<Entry> entries;

        for(const Crossing& crossing : crossings)
        {
            const Matrix4 inverse = crossing.world.Inverse();
            const std::array<float, 3>& size = crossing.component->size;
            const std::array<float, 3> half = {0.5f * size[0], 0.5f * size[1], 0.5f * size[2]};
            const Vector3 now = ToLocal(inverse, traveller.position);
            std::pair<std::string, std::string> key{crossing.objectID, traveller.id};
            const bool wasInside = walked && m_inside.contains(key);

            if(Enters(now, now, half))
            {
                inside.insert(std::move(key));
            }

            const std::optional<float> along = Enters(walked ? ToLocal(inverse, previous->second) : now, now, half);

            if(along && !wasInside && entersBoxes)
            {
                entries.push_back({*along, &crossing});
            }
        }

        if(!walked && !startHolds)
        {
            for(std::size_t index = 0; index < controller.Levels().size(); ++index)
            {
                const Level& level = controller.Levels()[index];

                if(!level.byDistance && !m_held.contains(level.id) &&
                    controller.DistanceTo(index, PlacementTranslation::FromFloat(traveller.position)) <= 0.0f)
                {
                    Hold(controller, level.id, {ClaimKind::Crossing, LevelState::Active, traveller.id + " appeared in it"});
                }
            }
        }

        std::ranges::stable_sort(entries, {}, &Entry::along);

        for(const Entry& entry : entries)
        {
            const StreamingCrossingComponent& component = *entry.crossing->component;

            for(const std::string& level : component.unload)
            {
                Drop(controller, level);
            }

            for(const std::string& level : component.load)
            {
                Hold(controller, level, {ClaimKind::Crossing, component.wanted == StreamingCrossingComponent::Wanted::Active ?
                    LevelState::Active : LevelState::Revealed, entry.crossing->objectID});
            }
        }
    }

    m_started = m_started || !travellers.empty();
    m_inside = std::move(inside);
    m_previous.clear();

    for(const Traveller& traveller : travellers)
    {
        m_previous.emplace(traveller.id, traveller.position);
    }
}
}
