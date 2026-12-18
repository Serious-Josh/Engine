#pragma once

#include <algorithm>
#include <cmath>

// F-08 HDR display output: the CPU form of the HDR encode maths (ToneMap.hlsl, PresentEncode.hlsl) and the brightness the renderer
// uses (RendererDisplay.cpp). Header-only so CPU tests check the same code the renderer runs; the shader functions mirror these
// line for line.
namespace HdrOutputMath
{
    // ToneMap.hlsl ExtendedSRGBEncode: sRGB extended to any value, odd-symmetric, the power curve also above 1.
    inline float ExtendedSRGBEncode(float value)
    {
        const float magnitude = std::fabs(value);
        const float encoded = magnitude <= 0.0031308f ? magnitude * 12.92f :
            1.055f * std::pow(magnitude, 1.0f / 2.4f) - 0.055f;
        return value < 0.0f ? -encoded : encoded;
    }

    // PresentEncode.hlsl ExtendedSRGBDecode, the inverse.
    inline float ExtendedSRGBDecode(float encoded)
    {
        const float magnitude = std::fabs(encoded);
        const float decoded = magnitude <= 0.04045f ? magnitude / 12.92f :
            std::pow((magnitude + 0.055f) / 1.055f, 2.4f);
        return encoded < 0.0f ? -decoded : decoded;
    }

    // PresentEncode.hlsl, HDR mode: a display-image value (extended sRGB relative to UI white) to scRGB (1.0 = 80 cd/m^2).
    inline float ScRgbFromDisplayImage(float encoded, float uiWhiteNits)
    {
        return ExtendedSRGBDecode(encoded) * (uiWhiteNits / 80.0f);
    }

    // ToneMap.hlsl, HDR mode: GT7's display output (frame-buffer units, 1 = 100 cd/m^2, Rec.709) to the display image.
    inline float DisplayImageFromGt7(float frameBuffer, float uiWhiteNits)
    {
        return ExtendedSRGBEncode(frameBuffer * (100.0f / uiWhiteNits));
    }

    struct Brightness
    {
        float peakNits = 1000.0f;
        float paperWhiteNits = 203.0f;
    };

    constexpr float MinimumPaperWhiteNits = 80.0f;
    constexpr float MaximumPaperWhiteNits = 500.0f;
    constexpr float UnknownPeakNits = 1000.0f;

    // H3: Auto takes the display's peak (1000 nits when it reports none) and Windows' SDR content brightness as paper white;
    // Manual the saved values. Paper white stays in 80-500 nits, and the peak is never below paper white (GT7's curve needs the
    // headroom; a display reporting less gets its paper white as the peak).
    inline Brightness ResolveBrightness(bool automatic, float displayPeakNits, float displaySdrWhiteNits, float manualPeakNits,
        float manualPaperWhiteNits)
    {
        const float peak = automatic ? (displayPeakNits > 0.0f ? displayPeakNits : UnknownPeakNits) : manualPeakNits;
        const float paperWhite = automatic ? displaySdrWhiteNits : manualPaperWhiteNits;
        Brightness brightness;
        brightness.paperWhiteNits = std::clamp(std::isfinite(paperWhite) ? paperWhite : 203.0f, MinimumPaperWhiteNits,
            MaximumPaperWhiteNits);
        brightness.peakNits = (std::max)(std::isfinite(peak) ? peak : UnknownPeakNits, brightness.paperWhiteNits);
        return brightness;
    }

    // ToneMap.hlsl GT7CurveHdr (GT7's curve V2 initialised for `peak`, frame-buffer units): what a neutral grey becomes.
    inline float Gt7Curve(float x, float peak)
    {
        constexpr float alpha = 0.25f;
        constexpr float midPoint = 0.538f;
        constexpr float linearSection = 0.444f;
        constexpr float toeStrength = 1.280f;
        const float k = (linearSection - 1.0f) / (alpha - 1.0f);
        const float kA = peak * linearSection + peak * k;
        const float kB = -peak * k * std::exp(linearSection / k);
        const float kC = -1.0f / (k * peak);

        if(x < 0.0f)
        {
            return 0.0f;
        }

        const float t = x / midPoint;
        const float weightLinear = x > midPoint ? 1.0f : t * t * (3.0f - 2.0f * t);
        const float weightToe = 1.0f - weightLinear;

        if(x < linearSection * peak)
        {
            const float toeMapped = midPoint * std::pow(x / midPoint, toeStrength);
            return weightToe * toeMapped + weightLinear * x;
        }

        return kA + kB * std::exp(x * kC);
    }
}
