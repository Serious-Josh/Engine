#pragma once

// Editor brush component (2026-12-21): the CPU side of a brush. Its settings, presets as JSON, the dabs a stroke lays as weighted
// samples, and a CPU preview of a stroke. No ImGui and no target: a client tool (Accumulation Paint first; vertex painting and
// other brushes later) turns samples into its own edits. BrushPanel.h draws the settings.

#include "Editor/Brush/BrushTips.h"
#include "Math/Vector3.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace Brush
{
    // One sample of a dab: a sphere of `radius` metres at `position`, full weight inside `hardness` (0-0.95) of its radius
    // (falling off with the squared distance outside, as 1 - d^2/r^2 widened by hardness), scaled by `weight` (0-1: the
    // stroke's flow times the sample's own share).
    struct Sample
    {
        Vector3 position;
        float radius = 0.0f;
        float hardness = 0.0f;
        float weight = 1.0f;
    };

    // Everything a preset holds that is not the client's.
    struct Settings
    {
        // Tip: the radius (metres) of the tip's long axis, hardness 0 (soft) to 0.95, the angle (degrees, in the surface's
        // plane) and roundness (short axis over long, 0.1-1), mirrored across either axis; dabs every `spacing` radii along
        // the stroke, or every frame the cursor moves when spacing is off.
        float radius = 0.5f;
        float hardness = 0.0f;
        float angleDegrees = 0.0f;
        float roundness = 1.0f;
        bool flipX = false;
        bool flipY = false;
        bool spacingEnabled = true;
        float spacing = 0.3f;
        // Flow (pressure): each dab's weight, 0.01-1. (0.35 until 2026-12-23: strokes took several passes to show.)
        float flow = 0.5f;
        // Scattering: `scatterCount` tips per dab, spread up to `scatter` radii from the cursor, each up to `sizeJitter`
        // smaller.
        bool scatterEnabled = false;
        float scatter = 1.0f;
        int scatterCount = 3;
        float sizeJitter = 0.0f;
        // Streaks: runs from the tip down the surface (or along the stroke), for rain runs and leaks.
        bool streaksEnabled = false;
        bool streaksAlongStroke = false;
        // Smoothing: the stroke follows the cursor this much behind it each frame (0-0.95).
        bool smoothingEnabled = false;
        float smoothing = 0.5f;
        // Build-up: overlapping dabs add up; off, a stroke never goes past one dab's weight (the client's max blend).
        bool buildUp = true;
        // Texture tips (2026-12-21): the tip's image, "" for the round tip, "builtin:<name>" (BrushTips.h) or a texture asset
        // reference the client resolves; the channel it reads and whether it is inverted. The image spans the tip's size
        // across and keeps its aspect down, times the roundness.
        std::string tipTexture;
        TipChannel tipChannel = TipChannel::Alpha;
        bool tipInvert = false;
        // The eraser's flow (Erase strength), kept apart from the brush's.
        float eraseFlow = 0.5f;

        bool operator==(const Settings&) const = default;
    };

    // 2 mm (paint canvases, 2026-12-23; one accumulation voxel, 6.25 cm, before): a client that stores coarser paint passes
    // its own minimum to MakeDab.
    inline constexpr float MinimumRadius = 0.002f;
    inline constexpr float MaximumRadius = 4.0f;
    // Build-up while the brush is held still (airbrush): dabs a second at the cursor. Brush fixes 2026-12-23.
    inline constexpr double HeldDabsPerSecond = 15.0;
    // A fast stroke lays its dabs along the cursor's path between frames, at most this many a frame. (64 until 2026-12-23: a
    // 2 mm canvas brush spaces its dabs under a millimetre apart.)
    inline constexpr int PathDabsPerFrameLimit = 256;
    // One mouse-wheel notch with Alt held scales the radius by this much.
    inline constexpr float RadiusStepPerNotch = 1.15f;
    inline constexpr int StreaksPerDab = 4;
    inline constexpr int SamplesPerStreakLimit = 24;
    // An elongated tip (roundness below 1) is a row of at most this many samples along its long axis.
    inline constexpr int TipSamplesLimit = 15;
    inline constexpr int ScatterCountLimit = 8;

    // A preset: the brush settings, and the client's own part as JSON (its sections' values; empty for built-in presets,
    // which leave the client's values alone).
    struct Preset
    {
        std::string name;
        Settings settings;
        nlohmann::json client;
        bool builtIn = false;
    };

    // Round soft, Round hard, Streaky, Speckle, and the textured Leak, Drip and Splatter.
    std::vector<Preset> BuiltInPresets();

    // The tool a brush client paints with: Paint adds, Erase removes (the client decides what). X switches; Shift held when a
    // stroke starts erases for that stroke.
    enum class Tool : std::uint8_t
    {
        Paint,
        Erase
    };

    // The settings a dab uses with a tool: the eraser's flow in place of the brush's.
    Settings SettingsForTool(const Settings& settings, Tool tool);

    nlohmann::json ToJson(const Settings& settings);
    // Missing or invalid members keep their defaults; values are clamped to their ranges.
    Settings FromJson(const nlohmann::json& json);
    // A presets file: {"presets": [{"name", "settings", "client"}]}. Reading never fails: an unreadable file gives none and
    // `error` says why.
    std::vector<Preset> ParsePresets(std::string_view text, std::string& error);
    std::string SerializePresets(const std::vector<Preset>& presets);

    // The radius after `notches` wheel notches (positive grows), clamped to the limits.
    float StepRadius(float radius, float notches);

    // The surface's frame at a dab: `tangent` is the tip's angle-0 axis (horizontal on walls, world X on floors), `bitangent`
    // its 90-degree axis.
    struct SurfaceFrame
    {
        Vector3 tangent;
        Vector3 bitangent;
    };
    SurfaceFrame FrameOf(const Vector3& normal);
    // The tip's axes on a surface: the long one (radius long, turned by the angle and mirrored by the flips) and the short one
    // (radius x roundness long). The viewport's brush outline draws the ellipse they span.
    struct TipAxes
    {
        Vector3 longAxis;
        Vector3 shortAxis;
    };
    TipAxes TipAxesOn(const Settings& settings, const Vector3& normal);

    // The direction a streak runs along the surface: world down (or `strokeDirection` when given) with the surface normal's part
    // removed. None when that direction lies (nearly) along the normal, as down does on a floor.
    std::optional<Vector3> StreakDirection(const Vector3& normal, const std::optional<Vector3>& strokeDirection);

    // Whether a stroke whose last dab was at `lastDab` lays the next one at `point`.
    bool DabDue(const Settings& settings, const std::optional<Vector3>& lastDab, const Vector3& point);

    // One dab at a surface point: the tip (one sample, or a row of them when not round), scattered copies of it, or streaks
    // (StreaksPerDab runs of small samples from across the tip, one to three radii along the streak direction, uneven and
    // fading; the tip itself where there is no streak direction, or on a stroke's first dab when streaks follow the stroke).
    // With a tip image (`tip`, the settings' tipTexture resolved) each tip is a grid of samples across the image, each
    // weighted by it, and streaks are off (a leak or drip image is its own streak). `seed` picks the random parts: the same
    // seed gives the same dab. `minimumRadius` is the smallest sample the target takes (its samples are never smaller, so a
    // coarse target such as the accumulation volume keeps its weights right); MinimumRadius by default.
    std::vector<Sample> MakeDab(const Settings& settings, const Vector3& point, const Vector3& normal,
        const std::optional<Vector3>& strokeDirection, std::uint32_t seed, const TipImage* tip = nullptr,
        float minimumRadius = MinimumRadius);

    // The CPU preview: per cell, the coverage the samples reach (0-1; summed, or the maximum without build-up), on a flat wall
    // facing the viewer (normal +Z, down -Y), the brush scaled so its radius is `cellsPerRadius` cells.
    struct PreviewImage
    {
        int width = 0;
        int height = 0;
        std::vector<float> coverage;
    };
    // A wavy stroke across the image, dabs laid as a stroke lays them.
    PreviewImage PreviewStroke(const Settings& settings, int width, int height, float cellsPerRadius,
        const TipImage* tip = nullptr);
    // One dab in the image (preset thumbnails).
    PreviewImage PreviewDab(const Settings& settings, int width, int height, float cellsPerRadius, const TipImage* tip = nullptr);
}
