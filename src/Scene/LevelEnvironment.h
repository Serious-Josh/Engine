#pragma once

#include "Scene/CameraExposure.h"
#include "Scene/EnvironmentalHazeSettings.h"
#include "Scene/LevelStreaming.h"
#include "Scene/MistRenderSettings.h"

#include <functional>
#include <optional>
#include <span>
#include <string>

// Which Local Level's own fog, exposure and sky a frame of a World shows, and the blend between them. Nothing here is saved: the World's
// authored values stay as they are and a frame reads the blended ones.
namespace LevelStreaming
{
// A streaming source that drives the environment (normally the player or the Editor camera).
struct EnvironmentViewer
{
    std::string id;
    PlacementTranslation position;
    int priority = 0;
};

// The level around the highest-priority viewer: among levels that contain it, the highest priority, then the smallest (a building in a
// street). Once chosen, a level stays until the viewer is `LeaveMargin` outside it, so standing in a doorway does not switch back and
// forth. None: the World's own environment.
class EnvironmentChooser
{
public:
    static constexpr float LeaveMargin = 0.5f;

    std::optional<std::size_t> Update(std::span<const EnvironmentViewer> viewers, const Controller& controller,
        const std::function<bool(std::size_t)>& eligible);

private:
    std::optional<std::size_t> m_level;
};

struct EnvironmentValues
{
    EnvironmentalHazeSettings haze;
    MistRenderSettings mist;
    CameraExposure exposure;

    bool operator==(const EnvironmentValues&) const = default;
};

EnvironmentalHazeSettings BlendHaze(const EnvironmentalHazeSettings& from, const EnvironmentalHazeSettings& to, float weight);
MistRenderSettings BlendMist(const MistRenderSettings& from, const MistRenderSettings& to, float weight);
// `startEV100`: the effective exposure on screen when the blend began. Toward a manual exposure the result is manual and moves from
// there; toward an automatic one the meter adapts from what is on screen by itself.
CameraExposure BlendExposure(const CameraExposure& from, const CameraExposure& to, float weight, float startEV100);

class EnvironmentBlend
{
public:
    // The values to show this frame. `target` may change every frame (it is edited, or another level takes over): a new `level` starts
    // a blend of `seconds` from what is shown now; the same level's edits show at once. The first call shows its target.
    const EnvironmentValues& Advance(std::optional<std::size_t> level, const EnvironmentValues& target, float seconds, float deltaSeconds,
        float effectiveEV100);

    bool Blending() const noexcept
    {
        return m_elapsed < m_seconds;
    }

private:
    bool m_started = false;
    std::optional<std::size_t> m_level;
    EnvironmentValues m_from;
    EnvironmentValues m_shown;
    float m_startEV100 = 0.0f;
    float m_seconds = 0.0f;
    float m_elapsed = 0.0f;
};
}
