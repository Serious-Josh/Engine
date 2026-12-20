#pragma once

#include "Math/Vector3.h"

#include <string>
#include <vector>

// One box of a Local Level's bounds, in the level's own space (metres).
struct LevelBounds
{
    Vector3 minimum{0.0f, 0.0f, 0.0f};
    Vector3 maximum{0.0f, 0.0f, 0.0f};

    bool operator==(const LevelBounds& other) const
    {
        return minimum.x == other.minimum.x && minimum.y == other.minimum.y && minimum.z == other.minimum.z &&
            maximum.x == other.maximum.x && maximum.y == other.maximum.y && maximum.z == other.maximum.z;
    }
};

// A level's baked distant stand-in (asset references), and what it was baked from (LevelProxyBake::InputHash).
struct LevelProxyAsset
{
    std::string mesh;
    std::string material;
    std::string inputHash;

    // Baked, and there was something to show.
    explicit operator bool() const noexcept
    {
        return !mesh.empty();
    }

    bool operator==(const LevelProxyAsset&) const = default;
};

// When a World streams one of its Local Levels. Distances are metres from a streaming source to the level's bounds. Each "un" distance
// is larger than its partner, so a source at the edge does not load and unload the level over and over.
struct LevelStreamingSettings
{
    float loadDistance = 150.0f;
    float unloadDistance = 187.5f;
    float activationDistance = 60.0f;
    float deactivationDistance = 75.0f;
    // Past this, the level's distant stand-in is hidden too.
    float proxyDistance = 2000.0f;
    // Higher loads first at equal urgency, and decides the environment where levels overlap.
    int priority = 0;
    bool alwaysLoaded = false;
    bool alwaysActive = false;
    // Set: `bounds` were authored. Otherwise they are recomputed from the level's content whenever it is saved.
    bool authoredBounds = false;
    // While the player is inside the level's bounds a World shows the level's own values instead of its own (off: the World's):
    // the clouds and sky type; haze and mist; the Local Level's viewport exposure in place of the camera's.
    bool ownSky = false;
    bool ownFog = false;
    bool ownExposure = false;
    float environmentBlendSeconds = 2.0f;
    std::vector<LevelBounds> bounds;
    // Written by the World bake.
    LevelProxyAsset proxy;

    bool HasOwnEnvironment() const noexcept
    {
        return ownSky || ownFog || ownExposure;
    }

    bool operator==(const LevelStreamingSettings&) const = default;
};

// How a World streams its Local Levels.
struct WorldStreamingSettings
{
    // Levels load by their distance from a streaming source. A level that a Streaming Crossing names loads through crossings only,
    // and with this off every level does.
    bool byDistance = true;
    // With `byDistance` off: the levels (asset IDs) that are loaded and active when the game starts.
    std::vector<std::string> startLevels;

    bool operator==(const WorldStreamingSettings&) const = default;
};

// Null when valid, otherwise what is wrong.
const char* ValidateLevelStreamingSettings(const LevelStreamingSettings& settings) noexcept;
const char* ValidateWorldStreamingSettings(const WorldStreamingSettings& settings);
