#pragma once

#include <algorithm>
#include <cmath>

// Post processing PP4 (design §8, D1): the circle of confusion of the depth of field, as PostDepthOfField.hlsl computes it (the
// shader's CocRadius mirrors these functions; PostProcessTests checks them against the thin-lens image distances).
//
// Physical lens: a thin lens of focal length f (from the sensor height and the vertical field of view), f-number N, focused at S.
// A point at distance z images at v(z) = f z / (z - f); its blur on the sensor has diameter
//     c(z) = (f / N) * |v(z) - v(S)| / v(z) = f^2 / (N (S - f)) * |1 - S / z|,
// signed here (negative in front of the focus plane, positive behind), then scaled from sensor millimetres to output pixels.
// Artist ranges: full near blur up to nearBlurEnd, a linear ramp to sharp at nearSharpStart, sharp to farSharpEnd, a ramp to full
// far blur at farBlurStart; full blur is maximumBlur percent of the image height (a diameter).
namespace DepthOfFieldMath
{
    // Focal length (millimetres) of a lens whose vertical field of view spans the sensor height.
    inline float FocalLengthMillimeters(float sensorHeightMillimeters, float verticalFov)
    {
        return 0.5f * sensorHeightMillimeters / std::tan(0.5f * verticalFov);
    }

    // The signed physical CoC diameter on the sensor (millimetres) for a point `distance` metres away.
    inline float PhysicalCocMillimeters(float focalMillimeters, float fNumber, float focusDistance, float distance)
    {
        const float focal = focalMillimeters * 0.001f;
        const float focus = (std::max)(focusDistance, focal * 1.001f);
        const float scale = focal * focal / ((std::max)(fNumber, 0.1f) * (focus - focal));
        return 1000.0f * scale * (1.0f - focus / (std::max)(distance, 1e-4f));
    }

    // The signed CoC radius in output pixels: the sensor diameter scaled by the image height (`sensorHeight` spans `imageHeight`).
    inline float PhysicalCocRadiusPixels(float sensorHeightMillimeters, float verticalFov, float fNumber, float focusDistance,
        float distance, float imageHeight)
    {
        const float focal = FocalLengthMillimeters(sensorHeightMillimeters, verticalFov);
        return 0.5f * PhysicalCocMillimeters(focal, fNumber, focusDistance, distance) / sensorHeightMillimeters * imageHeight;
    }

    inline float ArtistCocRadiusPixels(float nearBlurEnd, float nearSharpStart, float farSharpEnd, float farBlurStart,
        float maximumBlurPercent, float distance, float imageHeight)
    {
        const float radius = 0.5f * maximumBlurPercent * 0.01f * imageHeight;
        const float nearRamp = std::clamp((nearSharpStart - distance) / (std::max)(nearSharpStart - nearBlurEnd, 1e-4f), 0.0f, 1.0f);
        const float farRamp = std::clamp((distance - farSharpEnd) / (std::max)(farBlurStart - farSharpEnd, 1e-4f), 0.0f, 1.0f);
        return radius * (farRamp - nearRamp);
    }

    // The largest blur radius the gather reaches (output pixels at a 1440-pixel-high output; scaled with the height).
    constexpr float MaximumRadiusAt1440 = 36.0f;

    inline float MaximumRadiusPixels(float imageHeight)
    {
        return MaximumRadiusAt1440 * imageHeight / 1440.0f;
    }
}
