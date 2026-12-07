#pragma once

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

// Asset-local conversion, independent of authored object transforms. Missing registry data
// is Legacy; callers importing external FBX files explicitly select FileUnits.
// The vertex colour options travel with the units: both are per-mesh import inputs that every cache key must hold.
struct MeshImportUnits
{
    MeshImportUnitMode mode = MeshImportUnitMode::Legacy;
    double scale = 1.0;
    MeshVertexColorImport vertexColors = MeshVertexColorImport::Auto;
    MeshVertexColorSpace vertexColorSpace = MeshVertexColorSpace::SRGB;

    bool IsValid() const noexcept
    {
        if(vertexColors > MeshVertexColorImport::Ignore || vertexColorSpace > MeshVertexColorSpace::Linear)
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
