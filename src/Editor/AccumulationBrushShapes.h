#pragma once

// Paint tool additions (2026-12-21): Accumulation Paint as a client of the Editor brush component (Editor/Brush). This is the
// client's own part, apart from the Editor so the tests can reach it: what a dab deposits (channels, erase) and the brush's
// weighted samples turned into the volume's splats.

#include "Editor/Brush/BrushStroke.h"
#include "Scene/Accumulation/AccumulationBricks.h"
#include "Scene/Accumulation/PaintCanvas.h"

#include <array>
#include <span>
#include <vector>

namespace AccumulationBrushShapes
{
    // Paint canvases (2026-12-23): the brush's smallest tip is a canvas's; strokes stored in the volume keep their samples at
    // least one voxel wide (ToSplats, and MinimumSampleRadius for MakeDab).
    static_assert(Brush::MinimumRadius == Accumulation::CanvasMinimumRadius, "The brush's smallest tip is a canvas texel.");
    static_assert(Brush::MaximumRadius == Accumulation::MaximumSplatRadius, "The brush's largest tip is the largest splat.");

    // A dab's amount at full weight (of 255): a few overlapping dabs build up a full deposit. (96 until 2026-12-23.)
    inline constexpr float DabAmountAtFullWeight = 128.0f;

    // Where a stroke's paint goes (the Storage section): Auto by the brush's size at the stroke's start (narrower than
    // Accumulation::CanvasRoutingRadius: canvases), or always canvases, or always the volume.
    enum class Storage : std::uint8_t
    {
        Auto,
        Canvas,
        Volume
    };

    // The client's sections: Channels (each channel's share of a dab: grime, soot, dust, wetness, snow, ice), Erase, Object
    // Lock (each stroke keeps to the object it starts on, as with Ctrl held) and Storage.
    struct Target
    {
        std::array<float, Accumulation::ChannelCount> channelAmounts = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
        bool erase = false;
        bool eraseAllChannels = false;
        bool objectLock = false;
        Storage storage = Storage::Auto;

        bool operator==(const Target&) const = default;
    };

    nlohmann::json ToJson(const Target& target);
    // Missing or invalid members keep their defaults.
    Target TargetFromJson(const nlohmann::json& json);

    // The splats for a dab's samples: each channel gets weight x share x DabAmountAtFullWeight (at least 1 where the share is
    // above zero), added (build-up), or the maximum kept (no build-up), or erased.
    std::vector<Accumulation::Splat> ToSplats(std::span<const Brush::Sample> samples, const Target& target, bool buildUp);

    // Whether a stroke starting with this brush radius stores its paint on canvases (decided once, at the stroke's start).
    bool StrokeUsesCanvas(const Target& target, float radius);
    // The smallest sample a stroke's dabs make (Brush::MakeDab): a canvas texel, or one voxel for the volume.
    float MinimumSampleRadius(bool canvas);

    // A canvas stroke's dab: its samples as canvas dabs (the dry channels, as ToSplats weighs them) at the dab's surface point
    // and normal, which pick the canvas plane.
    std::vector<Accumulation::CanvasDab> ToCanvasDabs(std::span<const Brush::Sample> samples, const Target& target, bool buildUp,
        const Vector3& point, const Vector3& normal);
    // The part of a canvas stroke's dab the volume keeps: snow and ice alone (empty when the target paints neither, or erases).
    std::vector<Accumulation::Splat> ToVolumeOnlySplats(std::span<const Brush::Sample> samples, const Target& target,
        bool buildUp);
}
