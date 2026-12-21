#pragma once

// Paint tool additions (2026-12-21): Accumulation Paint as a client of the Editor brush component (Editor/Brush). This is the
// client's own part, apart from the Editor so the tests can reach it: what a dab deposits (channels, erase) and the brush's
// weighted samples turned into the volume's splats.

#include "Editor/Brush/BrushStroke.h"
#include "Scene/Accumulation/AccumulationBricks.h"

#include <array>
#include <span>
#include <vector>

namespace AccumulationBrushShapes
{
    static_assert(Brush::MinimumRadius == Accumulation::VoxelSize, "The brush's smallest tip is one accumulation voxel.");
    static_assert(Brush::MaximumRadius == Accumulation::MaximumSplatRadius, "The brush's largest tip is the largest splat.");

    // A dab's amount at full weight (of 255): several overlapping dabs build up a full deposit.
    inline constexpr float DabAmountAtFullWeight = 96.0f;

    // The client's sections: Channels (each channel's share of a dab: grime, soot, dust, wetness, snow, ice), Erase and
    // Object Lock (each stroke keeps to the object it starts on, as with Ctrl held).
    struct Target
    {
        std::array<float, Accumulation::ChannelCount> channelAmounts = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
        bool erase = false;
        bool eraseAllChannels = false;
        bool objectLock = false;

        bool operator==(const Target&) const = default;
    };

    nlohmann::json ToJson(const Target& target);
    // Missing or invalid members keep their defaults.
    Target TargetFromJson(const nlohmann::json& json);

    // The splats for a dab's samples: each channel gets weight x share x DabAmountAtFullWeight (at least 1 where the share is
    // above zero), added (build-up), or the maximum kept (no build-up), or erased.
    std::vector<Accumulation::Splat> ToSplats(std::span<const Brush::Sample> samples, const Target& target, bool buildUp);
}
