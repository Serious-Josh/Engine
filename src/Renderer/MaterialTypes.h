#pragma once

#include <cstdint>

enum class SurfaceDetailMode : std::uint32_t
{
    NormalOnly = 0,
    ParallaxOcclusion = 1,
    GeometryWithParallaxFallback = 2
};

// How a material's surface covers it (masked materials, 2026-12-03). Opaque everywhere, or Masked: each point is solid
// or a hole, by its opacity (opacity texture x geometry_opacity) against the cutoff. Values 2-4 are reserved for forward
// transparency (Blend, Additive, Premultiplied); GPUMaterial::opacityFlags keeps 3 bits for the mode.
enum class MaterialOpacityMode : std::uint32_t
{
    Opaque = 0,
    Masked = 1
};
