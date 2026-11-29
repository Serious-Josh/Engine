#pragma once

#include "Math/Vector3.h"

// ECS phase 8 (8b, streaming design 19.1 / D2): a Local Level placement's translation, stored and saved in double. Rendering,
// physics and AIR convert it to float once (ToFloat), as before.
struct PlacementTranslation
{
    double x = 0.0;
    double y = 0.0;
    double z = 0.0;

    static PlacementTranslation FromFloat(const Vector3& value) noexcept
    {
        return {value.x, value.y, value.z};
    }

    Vector3 ToFloat() const noexcept
    {
        return {static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)};
    }

    // Whether this placement is the double behind a float position (a level root that was not moved since it was placed).
    bool Presents(const Vector3& position) const noexcept
    {
        const Vector3 converted = ToFloat();
        return converted.x == position.x && converted.y == position.y && converted.z == position.z;
    }

    bool operator==(const PlacementTranslation&) const = default;
};
