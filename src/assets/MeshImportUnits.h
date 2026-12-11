#pragma once

#include "assets/MeshWind.h"

#include <cmath>
#include <compare>
#include <cstdint>

enum class MeshImportUnitMode : std::uint8_t
{
    Legacy,
    FileUnits,
    Manual
};

enum class MeshVertexColorImport : std::uint8_t
{
    // The source's first colour layer, unless it is all white.
    Auto,
    Ignore
};

// How the source encodes its vertex colours. glTF is always linear (its specification) whatever this says.
enum class MeshVertexColorSpace : std::uint8_t
{
    SRGB,
    Linear
};

// Levels of detail of an imported mesh. Authored levels win; the modes choose how the missing ones are generated.
enum class MeshLevelMode : std::uint8_t
{
    // Standard or Foliage, whichever suits the mesh.
    Auto,
    Standard,
    Foliage,
    // Level 0 only, whatever the source holds.
    Off
};

// Asset-local conversion, independent of authored object transforms. Missing registry data
// is Legacy; callers importing external FBX files explicitly select FileUnits.
// The vertex colour and level options travel with the units: all are per-mesh import inputs that every cache key must hold.
struct MeshImportUnits
{
    MeshImportUnitMode mode = MeshImportUnitMode::Legacy;
    double scale = 1.0;
    MeshVertexColorImport vertexColors = MeshVertexColorImport::Auto;
    MeshVertexColorSpace vertexColorSpace = MeshVertexColorSpace::SRGB;
    MeshLevelMode levels = MeshLevelMode::Auto;
    // Each step up draws every level of this mesh at half the distance; each step down at twice.
    float levelBias = 0.0f;
    // Foliage wind: how the mesh moves in the wind (the import analyses its bend data for this profile). Auto by default: the
    // import gives detected foliage the wind its kind suggests (MeshWind::Resolve).
    MeshWindParameters wind{MeshWindProfile::Auto};

    static constexpr float MaximumLevelBias = 4.0f;

    bool IsValid() const noexcept
    {
        if(vertexColors > MeshVertexColorImport::Ignore || vertexColorSpace > MeshVertexColorSpace::Linear ||
            levels > MeshLevelMode::Off || !(std::abs(levelBias) <= MaximumLevelBias) || !wind.IsValid() || wind.profile == MeshWindProfile::Thread)
        {
            return false;
        }

        if(mode == MeshImportUnitMode::Manual)
        {
            return std::isfinite(scale) && scale > 0.0;
        }

        return (mode == MeshImportUnitMode::Legacy || mode == MeshImportUnitMode::FileUnits) && scale == 1.0;
    }

    bool operator==(const MeshImportUnits&) const = default;
    auto operator<=>(const MeshImportUnits&) const = default;
};
