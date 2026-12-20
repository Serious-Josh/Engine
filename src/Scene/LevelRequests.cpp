#include "Scene/LevelRequests.h"

#include <algorithm>

namespace LevelStreaming
{
RequestHandle Requests::Add(Request request)
{
    if(request.parts.empty())
    {
        return 0;
    }

    m_requests.emplace(m_next, std::move(request));
    return m_next++;
}

RequestHandle Requests::RequestLevel(Controller& controller, std::string_view level, LevelState wanted)
{
    const auto index = controller.FindLevel(level);
    const ClaimHandle claim = index ? controller.AddClaim(*index, ClaimKind::Manual, wanted, "Game") : 0;
    return claim == 0 ? 0 : Add({{{std::string(level), claim, wanted}}, false});
}

RequestHandle Requests::RequestBlocking(Controller& controller, std::span<const std::string> levels)
{
    Request request{{}, true};

    for(const std::string& level : levels)
    {
        if(const auto index = controller.FindLevel(level))
        {
            request.parts.push_back({level, controller.AddClaim(*index, ClaimKind::Blocking, LevelState::Active, "Loading screen"),
                LevelState::Active});
        }
    }

    return Add(std::move(request));
}

RequestHandle Requests::PrepareTeleport(Controller& controller, const PlacementTranslation& position, bool blocking,
    std::span<const std::string> start)
{
    Request request{{}, blocking};
    const std::span<const Level> levels = controller.Levels();

    for(std::size_t index = 0; index < levels.size(); ++index)
    {
        const LevelStreamingSettings& settings = levels[index].settings;
        const float distance = controller.DistanceTo(index, position);
        LevelState wanted = LevelState::Unloaded;

        if(!levels[index].byDistance && !start.empty())
        {
            wanted = std::ranges::find(start, levels[index].id) != start.end() ? LevelState::Active : LevelState::Unloaded;
        }
        else if(distance <= (levels[index].byDistance ? settings.activationDistance : 0.0f))
        {
            wanted = LevelState::Active;
        }
        else if(levels[index].byDistance && distance <= settings.loadDistance)
        {
            wanted = LevelState::Revealed;
        }

        if(const ClaimHandle claim = controller.AddClaim(index, ClaimKind::Manual, wanted, "Teleport"))
        {
            request.parts.push_back({levels[index].id, claim, wanted});
        }
    }

    return Add(std::move(request));
}

bool Requests::Release(Controller& controller, RequestHandle handle)
{
    const auto found = m_requests.find(handle);

    if(found == m_requests.end())
    {
        return false;
    }

    for(const Part& part : found->second.parts)
    {
        controller.ReleaseClaim(part.claim);
    }

    m_requests.erase(found);
    return true;
}

void Requests::ReleaseAll(Controller& controller)
{
    while(!m_requests.empty())
    {
        Release(controller, m_requests.begin()->first);
    }
}

void Requests::Count(const Controller& controller, const Request& request, RequestProgress& progress)
{
    for(const Part& part : request.parts)
    {
        const auto index = controller.FindLevel(part.level);
        const LevelState state = index ? controller.StateOf(*index) : LevelState::Unloaded;
        const bool reached = state == LevelState::Active || (part.wanted == LevelState::Revealed && state == LevelState::Revealed);
        const bool failed = !index || controller.GaveUp(*index);
        ++progress.levels;
        progress.done += reached || failed ? 1 : 0;
        progress.failed += failed && !reached ? 1 : 0;
    }
}

RequestProgress Requests::Progress(const Controller& controller, RequestHandle handle) const
{
    RequestProgress progress;

    if(const auto found = m_requests.find(handle); found != m_requests.end())
    {
        Count(controller, found->second, progress);
    }

    return progress;
}

RequestProgress Requests::BlockingProgress(const Controller& controller) const
{
    RequestProgress progress;

    for(const auto& [handle, request] : m_requests)
    {
        if(request.blocking)
        {
            Count(controller, request, progress);
        }
    }

    return progress;
}
}
