#pragma once

#include "Scene/LevelRequests.h"
#include "Scripting/ScriptHost.h"

#include <functional>
#include <map>
#include <optional>
#include <string>

// The scripts' view of level streaming (namespace World in scripts). Levels are given by asset id or by name.
class LevelScriptService final : public Scripting::LevelService
{
public:
    // `names`: finds a level's id from its name (empty: none, or more than one).
    LevelScriptService(LevelStreaming::Controller& controller, std::function<std::string(std::string_view)> names) :
        m_controller(controller), m_names(std::move(names))
    {
    }

    std::uint64_t RequestLevel(std::string_view level, Scripting::LevelStateName wanted) override;
    std::uint64_t RequestBlocking(std::string_view level) override;
    std::uint64_t PrepareTeleport(const float (&position)[3]) override;
    bool Release(std::uint64_t request) override;
    float GetProgress(std::uint64_t request) const override;
    Scripting::LevelStateName GetLevelState(std::string_view level) const override;
    bool SetSourceEnabled(const std::string& objectKey, bool enabled) override;
    std::string FindLevelID(std::string_view level) const override;
    std::string FindLevelAt(const float (&position)[3]) const override;
    // Decal phase P4: a level holds the point but is not loaded (accumulation splats there are dropped).
    bool IsUnloadedLevelAt(const float (&position)[3]) const;

    // Whether a streaming source counts now: as authored, unless a script switched it.
    bool IsSourceEnabled(const std::string& objectID, bool authored) const;
    // Holds the game behind the loading screen until the levels around its start, and those it starts with, are there.
    void HoldStart(const PlacementTranslation& position, std::span<const std::string> levels);
    // The levels are there: the sources keep them from now on.
    void ReleaseStart();

    bool IsHoldingStart() const noexcept
    {
        return m_start != 0;
    }

    // A session ends: nothing it asked for stays.
    void Reset();
    // What a loading screen waits for now.
    LevelStreaming::RequestProgress Blocking() const;

private:
    LevelStreaming::Controller& m_controller;
    std::function<std::string(std::string_view)> m_names;
    std::map<std::string, bool> m_sources;
    LevelStreaming::Requests m_requests;
    LevelStreaming::RequestHandle m_start = 0;
    // Decal phase P3: the level the last FindLevelAt found; spawns come in bursts at one place, so it is asked first.
    mutable std::optional<std::size_t> m_lastLevelAt;
};
