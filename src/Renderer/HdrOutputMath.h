#pragma once

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

#include "Renderer/ColorPurity.h"

// F-08 HDR display output: the CPU form of the HDR encode maths (ToneMap.hlsl, PresentEncode.hlsl) and the brightness the renderer
// uses (RendererDisplay.cpp). Header-only so CPU tests check the same code the renderer runs; the shader functions mirror these
// line for line.
namespace HdrOutputMath
{
    // Working color space CS11: the gamut HDR output compresses into. choice 0 Auto (the display's reported primaries when
    // plausible, else Display P3), 1 Display P3, 2 Rec.2020 (no compression). compress is false when the target holds Rec.2020.
    struct DisplayGamut
    {
        bool compress = false;
        double targetFromRec2020[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
        std::string name = "Rec.2020";
    };

    // Plausible: inside the CIE 1931 chart's box, counter-clockwise red-green-blue, a triangle at least 80 % of Rec.709's and at
    // most 110 % of Rec.2020's, and (when reported) a white point within 0.02 of D65.
    inline bool PlausiblePrimaries(const float (&primaries)[3][2], const float (&white)[2])
    {
        for(const auto& primary : primaries)
        {
            if(!(primary[0] > 0.0f && primary[0] < 0.8f && primary[1] > 0.0f && primary[1] < 0.9f))
            {
                return false;
            }
        }

        const double area = 0.5 * ((double(primaries[1][0]) - primaries[0][0]) * (double(primaries[2][1]) - primaries[0][1]) -
            (double(primaries[2][0]) - primaries[0][0]) * (double(primaries[1][1]) - primaries[0][1]));
        const double area709 = 0.5 * ((0.30 - 0.64) * (0.06 - 0.33) - (0.15 - 0.64) * (0.60 - 0.33));
        const double area2020 = 0.5 * ((0.170 - 0.708) * (0.046 - 0.292) - (0.131 - 0.708) * (0.797 - 0.292));
        const bool whiteKnown = white[0] > 0.0f || white[1] > 0.0f;
        const bool whiteNearD65 = !whiteKnown || std::hypot(white[0] - 0.3127, white[1] - 0.3290) < 0.02;
        return area >= 0.8 * area709 && area <= 1.1 * area2020 && whiteNearD65;
    }

    inline DisplayGamut ResolveDisplayGamut(int choice, const float (&primaries)[3][2], const float (&white)[2])
    {
        DisplayGamut gamut;

        if(choice == 2)
        {
            gamut.name = "Rec.2020 (manual, no compression)";
            return gamut;
        }

        double xy[3][2] = {{0.680, 0.320}, {0.265, 0.690}, {0.150, 0.060}};
        gamut.name = choice == 1 ? "Display P3 (manual)" : "Display P3 (the display reports no usable primaries)";

        if(choice == 0 && PlausiblePrimaries(primaries, white))
        {
            char text[160];
            std::snprintf(text, sizeof(text), "reported by the display (R %.3f,%.3f G %.3f,%.3f B %.3f,%.3f)", primaries[0][0],
                primaries[0][1], primaries[1][0], primaries[1][1], primaries[2][0], primaries[2][1]);
            gamut.name = text;

            for(int c = 0; c < 3; ++c)
            {
                xy[c][0] = primaries[c][0];
                xy[c][1] = primaries[c][1];
            }
        }

        if(!ColorSpace::Purity::TargetFromRec2020(xy, gamut.targetFromRec2020))
        {
            gamut = DisplayGamut{};
            return gamut;
        }

        // A target that holds every Rec.2020 primary needs no compression.
        bool holds2020 = true;

        for(int c = 0; c < 3; ++c)
        {
            const ColorSpace::Purity::Rgb primary{c == 0 ? 1.0 : 0.0, c == 1 ? 1.0 : 0.0, c == 2 ? 1.0 : 0.0};
            holds2020 = holds2020 && ColorSpace::Purity::InsideTarget(primary, gamut.targetFromRec2020);
        }

        gamut.compress = !holds2020;
        return gamut;
    }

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

    // UI white: the brightness the Editor panels (display-image 1.0) are shown at, Auto and Manual alike: Windows' SDR content
    // brightness of the window's display, so the panels match the desktop whatever the scene's paper white is (80-500 nits).
    // The resolved paper white only when the display reports no SDR white level.
    inline float ResolveUiWhiteNits(float displaySdrWhiteNits, float paperWhiteNits)
    {
        if(std::isfinite(displaySdrWhiteNits) && displaySdrWhiteNits > 0.0f)
        {
            return std::clamp(displaySdrWhiteNits, MinimumPaperWhiteNits, MaximumPaperWhiteNits);
        }

        return paperWhiteNits;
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

    // CS10c follow-up: a color control's swatch in HDR output (an Editor UI color, so 1 is UI white, not scene nits).
    // encoded: what the UI target holds (extended sRGB relative to UI white, PresentEncode's input). beyond: the swatch does not
    // show the authored color as it is; the marker stays.
    struct HdrSwatch
    {
        float encoded[3] = {};
        bool beyond = false;
    };

    // The authored color (input mode + purity, as ColorSpace::WorkingFromAuthored resolves it) as the project renders it: brought
    // inside sRGB at its hue in a Rec.709 project (beyond = beyond sRGB), as it is in a Rec.2020 project, then compressed into the
    // display's gamut like the scene (ToneMap.hlsl HdrGamutCompress, at UI white's brightness; beyond = beyond the display's
    // gamut). Kelvin and Wavelength are scaled as on the SDR swatch (ColorSpace::PreviewAuthored: largest sRGB channel 1).
    inline HdrSwatch ResolveHdrSwatch(const float* rgb, const ColorInput& input, bool workingRec2020, const DisplayGamut& gamut,
        float uiWhiteNits)
    {
        namespace Purity = ColorSpace::Purity;
        const bool pure = std::isfinite(input.purity) && input.purity > 0.0f;
        Purity::Rgb color = Purity::Rec2020Values(rgb, input);

        // sRGB with purity 0 is exactly the asset conversion; every other color takes WorkingFromAuthored's inset edge.
        if(input.mode != ColorInputMode::Srgb || pure)
        {
            color = Purity::Purify(Purity::IntoRec2020(color), pure ? double(input.purity) : 0.0);
        }

        if(input.mode == ColorInputMode::Kelvin || input.mode == ColorInputMode::Wavelength)
        {
            const Purity::Rgb shown = Purity::ToRec709(Purity::IntoRec709(color));
            const double largest = (std::max)({shown[0], shown[1], shown[2], 1.0e-9});
            color = {color[0] / largest, color[1] / largest, color[2] / largest};
        }

        HdrSwatch swatch;
        Purity::Rgb shown = color;

        if(!workingRec2020)
        {
            swatch.beyond = !Purity::Inside(color, true);
            shown = Purity::IntoRec709(color);
        }
        else if(gamut.compress)
        {
            // CompressToDisplayGamut works in frame-buffer units (1 = 100 cd/m^2); the swatch's 1 is UI white.
            const double scale = (std::max)(double(uiWhiteNits), 1.0) / 100.0;
            swatch.beyond = !Purity::InsideTarget(color, gamut.targetFromRec2020);
            shown = Purity::CompressToDisplayGamut({color[0] * scale, color[1] * scale, color[2] * scale},
                gamut.targetFromRec2020);
            shown = {shown[0] / scale, shown[1] / scale, shown[2] / scale};
        }

        Purity::Rgb rec709 = Purity::ToRec709(shown);

        for(int channel = 0; channel < 3; ++channel)
        {
            // A Rec.709 project renders no negative channel (WorkingFromAuthored).
            rec709[channel] = workingRec2020 ? rec709[channel] : (std::max)(rec709[channel], 0.0);
            swatch.encoded[channel] = std::isfinite(rec709[channel]) ? ExtendedSRGBEncode(float(rec709[channel])) : 0.0f;
        }

        return swatch;
    }
}
