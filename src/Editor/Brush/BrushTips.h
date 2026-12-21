#pragma once

// Editor brush component, texture tips (2026-12-21): a brush tip from an image. A tip image is a grid of coverage values
// (0-1); a dab with one lays a grid of small samples across the tip's ellipse (its size, angle, roundness and flips), each
// weighted by the image there. Built-in tips (Leak, Drip, Splatter) are generated here; any other tip is a texture asset the
// client loads (Brush::TipFromPixels: a decal's colour alpha, or a mask's red channel).

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace Brush
{
    // Tip images are scaled to at most this many cells on their long side, so a dab is at most TipGridLimit^2 samples.
    inline constexpr int TipImageLimit = 64;
    inline constexpr int TipGridLimit = 24;
    // Cells darker than this lay no sample.
    inline constexpr float TipCoverageFloor = 1.0f / 255.0f;

    struct TipImage
    {
        int width = 0;
        int height = 0;
        // Row-major, row 0 at the top of the tip (the surface's "up" at angle 0).
        std::vector<float> coverage;

        // Bilinear, at (u, v) in [0, 1] (u right, v down); 0 outside.
        float Sample(float u, float v) const;
    };

    // Which channel of a texture a tip reads.
    enum class TipChannel : std::uint8_t
    {
        Alpha,
        Red,
        Luminance
    };

    // The built-in tips' names ("builtin:<name>"), and the tip for one (null for an unknown name). Generated once and kept.
    inline constexpr std::string_view BuiltInTipPrefix = "builtin:";
    std::vector<std::string> BuiltInTipNames();
    std::shared_ptr<const TipImage> BuiltInTip(std::string_view reference);

    // A tip from 8-bit pixels (`channels` 1-4 per pixel, row 0 at the top), box-filtered down to TipImageLimit cells on its long
    // side, inverted when asked. Null for an empty image.
    std::shared_ptr<const TipImage> TipFromPixels(const unsigned char* pixels, int width, int height, int channels,
        TipChannel channel, bool invert);
}
