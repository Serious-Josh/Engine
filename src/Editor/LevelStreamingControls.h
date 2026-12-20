#pragma once

#include "Engine/WorldBakes.h"
#include "Scene/LevelStreaming.h"

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <vector>

// What the World window and the streaming overlay show of a World's Local Levels. The Engine fills it every frame.
struct LevelStreamingView
{
    struct Level
    {
        LevelStreaming::LevelState state = LevelStreaming::LevelState::Unloaded;
        LevelStreaming::LevelReport report;
        std::vector<LevelStreaming::LevelClaim> claims;
        // LevelStreaming::Level::byDistance.
        bool byDistance = true;
        // The person asked for it, so it stays loaded wherever the camera is.
        bool kept = false;
        bool eyeVisible = true;
        // Why it is still loaded although nothing keeps it.
        std::string refusal;
        // Its distant stand-in.
        WorldBakes::State bake = WorldBakes::State::Unknown;
        std::string bakeDetail;
    };

    bool aroundCamera = false;
    bool worldByDistance = true;
    std::vector<Level> levels;
    std::size_t queued = 0;
    double lastCommitMilliseconds = 0.0;
    double commitBudgetMilliseconds = 0.0;
    // Set while the game waits for levels: how much of them is there (0-1).
    std::optional<float> loadingScreen;
    // A World bake is running.
    bool baking = false;
};

// One thing asked for in the World window.
struct LevelStreamingRequest
{
    enum class Kind
    {
        StreamAroundCamera,
        Load,
        Unload,
        SaveAndUnload,
        DiscardAndUnload,
        Eye,
        // One level's settings, and the World's own.
        Settings,
        World,
        // Stand-ins of every level: compared with the saved files, the outdated ones baked, or all of them.
        CheckBakes,
        BakeOutdated,
        BakeAll,
        BakeLevel,
        CancelBake
    };

    Kind kind = Kind::Load;
    std::size_t level = 0;
    // StreamAroundCamera and Eye: on or off.
    bool enabled = true;
    LevelStreamingSettings settings;
    WorldStreamingSettings world;
};

struct CompositeWorld;
class ProjectAssetRegistry;

// The Local Levels a list can name: those of the open World, or without one every scene of the project.
struct LevelChoices
{
    const CompositeWorld* world = nullptr;
    const ProjectAssetRegistry* registry = nullptr;

    std::string Name(const std::string& levelID) const;
    void ForEach(const std::function<void(const std::string& levelID, const std::string& name)>& visit) const;
};

// A list of Local Levels, one slot each and an empty one below. A level is dragged into a slot from the Hierarchy or picked from the
// slot's menu. True when the list changed.
bool DrawLevelList(const char* title, const char* tooltip, std::vector<std::string>& levels, const LevelChoices& choices);
