#pragma once

#include "Scene/LevelStreaming.h"

#include <map>
#include <span>
#include <string>
#include <vector>

// What a game asks of level streaming by name: a level kept loaded, levels a loading screen waits for, and the levels around a teleport's
// destination. Each request is a set of claims that lives until it is released.
namespace LevelStreaming
{
using RequestHandle = std::uint64_t;

struct RequestProgress
{
    // Levels that reached the state asked for, or failed for good (a missing level never holds a loading screen).
    std::size_t done = 0;
    std::size_t failed = 0;
    std::size_t levels = 0;

    bool Complete() const noexcept
    {
        return done == levels;
    }
};

class Requests
{
public:
    // Keeps one level loaded or active, without holding a loading screen. 0 for an unknown level.
    RequestHandle RequestLevel(Controller& controller, std::string_view level, LevelState wanted);
    // 0 when none of the levels exist.
    RequestHandle RequestBlocking(Controller& controller, std::span<const std::string> levels);
    // The levels a player standing at `position` needs: those around it active, those in loading distance loaded, and an interior that
    // contains it. Does not block; 0 when nothing is there.
    RequestHandle PrepareTeleport(Controller& controller, const PlacementTranslation& position, bool blocking = false,
        std::span<const std::string> start = {});
    bool Release(Controller& controller, RequestHandle handle);
    void ReleaseAll(Controller& controller);

    // An unknown handle has no levels and is complete.
    RequestProgress Progress(const Controller& controller, RequestHandle handle) const;
    // Of every blocking request together: what a loading screen shows.
    RequestProgress BlockingProgress(const Controller& controller) const;

private:
    struct Part
    {
        std::string level;
        ClaimHandle claim = 0;
        LevelState wanted = LevelState::Active;
    };

    struct Request
    {
        std::vector<Part> parts;
        bool blocking = false;
    };

    RequestHandle Add(Request request);
    static void Count(const Controller& controller, const Request& request, RequestProgress& progress);

    std::map<RequestHandle, Request> m_requests;
    RequestHandle m_next = 1;
};
}
