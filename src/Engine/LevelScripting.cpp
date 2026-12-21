#include "Engine/LevelScripting.h"

#include "Core/Log.h"

namespace
{
Scripting::LevelStateName Simplify(SceneLevels::LevelState state)
{
    using SceneLevels::LevelState;

    switch(state)
    {
    case LevelState::Active:
        return Scripting::LevelStateName::Active;
    case LevelState::Revealed:
        return Scripting::LevelStateName::Loaded;
    case LevelState::Unloaded:
        return Scripting::LevelStateName::Unloaded;
    default:
        return Scripting::LevelStateName::Changing;
    }
}
}

std::string LevelScriptService::FindLevelID(std::string_view level) const
{
    std::string id = m_controller.FindLevel(level) ? std::string(level) : m_names(level);

    if(id.empty())
    {
        Log::Warning("Script: the World has no single Local Level named '" + std::string(level) + "'.");
    }

    return id;
}

std::string LevelScriptService::FindLevelAt(const float (&position)[3]) const
{
    const PlacementTranslation point = PlacementTranslation::FromFloat(Vector3(position[0], position[1], position[2]));
    const auto holds = [&](std::size_t index)
    {
        const SceneLevels::LevelState state = m_controller.StateOf(index);
        const bool loaded = state == SceneLevels::LevelState::Resident || state == SceneLevels::LevelState::Revealed ||
            state == SceneLevels::LevelState::Active;
        return loaded && m_controller.DistanceTo(index, point) == 0.0f;
    };
    const auto levels = m_controller.Levels();

    if(m_lastLevelAt && *m_lastLevelAt < levels.size() && holds(*m_lastLevelAt))
    {
        return levels[*m_lastLevelAt].id;
    }

    // Only the watched levels (loaded, claimed or near a source) can be loaded: a few, not the whole World.
    std::optional<std::size_t> best;

    for(const std::size_t index : m_controller.Watched())
    {
        if(index < levels.size() && holds(index) && (!best || levels[index].settings.priority > levels[*best].settings.priority))
        {
            best = index;
        }
    }

    m_lastLevelAt = best;
    return best ? levels[*best].id : std::string();
}

bool LevelScriptService::IsUnloadedLevelAt(const float (&position)[3]) const
{
    const PlacementTranslation point = PlacementTranslation::FromFloat(Vector3(position[0], position[1], position[2]));

    // Only watched levels: a level far from every source is not near enough to matter.
    for(const std::size_t index : m_controller.Watched())
    {
        const SceneLevels::LevelState state = m_controller.StateOf(index);
        const bool loaded = state == SceneLevels::LevelState::Resident || state == SceneLevels::LevelState::Revealed ||
            state == SceneLevels::LevelState::Active;

        if(!loaded && m_controller.DistanceTo(index, point) == 0.0f)
        {
            return true;
        }
    }

    return false;
}

std::uint64_t LevelScriptService::RequestLevel(std::string_view level, Scripting::LevelStateName wanted)
{
    if(wanted != Scripting::LevelStateName::Loaded && wanted != Scripting::LevelStateName::Active)
    {
        Log::Warning("Script: World::RequestLevel takes LevelState::Loaded or LevelState::Active.");
        return 0;
    }

    return m_requests.RequestLevel(m_controller, FindLevelID(level),
        wanted == Scripting::LevelStateName::Active ? SceneLevels::LevelState::Active : SceneLevels::LevelState::Revealed);
}

std::uint64_t LevelScriptService::RequestBlocking(std::string_view level)
{
    const std::string id = FindLevelID(level);
    return m_requests.RequestBlocking(m_controller, {&id, 1});
}

std::uint64_t LevelScriptService::PrepareTeleport(const float (&position)[3])
{
    return m_requests.PrepareTeleport(m_controller, {position[0], position[1], position[2]});
}

bool LevelScriptService::Release(std::uint64_t request)
{
    return m_requests.Release(m_controller, request);
}

float LevelScriptService::GetProgress(std::uint64_t request) const
{
    const LevelStreaming::RequestProgress progress = m_requests.Progress(m_controller, request);
    return progress.Complete() ? 1.0f : static_cast<float>(progress.done) / static_cast<float>(progress.levels);
}

Scripting::LevelStateName LevelScriptService::GetLevelState(std::string_view level) const
{
    const auto index = m_controller.FindLevel(FindLevelID(level));
    return index ? Simplify(m_controller.StateOf(*index)) : Scripting::LevelStateName::Unloaded;
}

bool LevelScriptService::SetSourceEnabled(const std::string& objectKey, bool enabled)
{
    m_sources.insert_or_assign(objectKey, enabled);
    return !objectKey.empty();
}

bool LevelScriptService::IsSourceEnabled(const std::string& objectID, bool authored) const
{
    const auto found = m_sources.find(objectID);
    return found == m_sources.end() ? authored : found->second;
}

void LevelScriptService::HoldStart(const PlacementTranslation& position, std::span<const std::string> levels)
{
    ReleaseStart();
    m_start = m_requests.PrepareTeleport(m_controller, position, true, levels);
}

void LevelScriptService::ReleaseStart()
{
    m_requests.Release(m_controller, std::exchange(m_start, 0));
}

void LevelScriptService::Reset()
{
    m_start = 0;
    m_requests.ReleaseAll(m_controller);
    m_sources.clear();
}

LevelStreaming::RequestProgress LevelScriptService::Blocking() const
{
    return m_requests.BlockingProgress(m_controller);
}
