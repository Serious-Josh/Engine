#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// Local Levels of a World load and activate around an object with this component while the game runs: the player, or a camera that looks
// ahead. Several are allowed.
struct StreamingSourceComponent
{
    static constexpr float MaximumDistanceScale = 100.0f;
    static constexpr float MaximumPredictSeconds = 60.0f;

    bool enabled = true;
    // Multiplies every level's distances for this source (a fast vehicle needs more).
    float distanceScale = 1.0f;
    // Levels near the position this many seconds ahead load too.
    float predictSeconds = 1.5f;
    // Added to the levels' own priority while this source wants them.
    std::int32_t priority = 0;
    // Streaming Crossings react to this source.
    bool drivesCrossings = true;
    // The level this source is in decides the sky, fog and exposure.
    bool drivesEnvironment = true;

    bool operator==(const StreamingSourceComponent&) const = default;
};

// A box, centred on its object, that loads and unloads Local Levels when a streaming source enters it: a doorway in front of an
// interior. Levels stay as they are until a source enters another crossing; leaving the box does nothing.
struct StreamingCrossingComponent
{
    static constexpr float MaximumSize = 10000.0f;

    enum class Wanted : std::uint8_t
    {
        // Loaded and visible, without physics and scripts.
        Loaded,
        Active
    };

    bool enabled = true;
    // Local Levels by their asset IDs, as in the World's members. A level is in one list at most.
    std::vector<std::string> load;
    std::vector<std::string> unload;
    // Metres, before the object's own rotation and scale.
    std::array<float, 3> size{2.0f, 2.5f, 2.0f};
    // What the levels in `load` become.
    Wanted wanted = Wanted::Active;

    // Whether either list has the level.
    bool Names(std::string_view level) const;

    bool operator==(const StreamingCrossingComponent&) const = default;
};

// What the game remembers of an object that moved, changed or was destroyed. Without the component: Save.
struct SaveStateComponent
{
    enum class Policy : std::uint8_t
    {
        // Kept while its level is unloaded, and in saved games.
        Save,
        // Kept while its level is unloaded, until the game ends; saved games leave it out.
        Session,
        // As authored again whenever its level loads.
        Reset
    };

    Policy policy = Policy::Save;

    bool operator==(const SaveStateComponent&) const = default;
};

bool ValidateStreamingSource(const StreamingSourceComponent& source, std::string* error = nullptr);
bool ValidateSaveState(const SaveStateComponent& state, std::string* error = nullptr);
bool ValidateStreamingCrossing(const StreamingCrossingComponent& crossing, std::string* error = nullptr);
