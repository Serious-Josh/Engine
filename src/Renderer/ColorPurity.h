#pragma once

#include "Renderer/ColorSpace.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <string_view>

// Working color space CS10 / CS10b / CS10c: light colors, material emission colors and decal emission colors may go
// beyond sRGB.
//
// - Input (CS10b/CS10c): how the color is authored. sRGB (linear Rec.709 numbers; the default, and every older file),
//   Display P3 or Rec.2020 (raw linear numbers in those primaries, D65), Kelvin (a black body's color; lights only) or
//   Wavelength (380-700 nm, the spectral color brought to the Rec.2020 edge at its hue; lights and emission colors).
//   Written only when not sRGB.
// - Purity (CS10): 0..1, 0 = the authored color exactly (written only when non-zero). 1 = the purest color of the same
//   hue Rec.2020 holds: the color's chroma in ICtCp (ITU-R BT.2100, intensity I and hue kept) scaled toward the Rec.2020
//   gamut edge along that hue, purity the fraction of the way.
//
// WorkingFromAuthored applies both once on the CPU where the renderer uploads the color (light records, material rows,
// decal rows), keeping the color's luminance, so photometric units and emission luminance mean the same. A color beyond
// Rec.709 in a Rec.709 project is brought inside by reducing its chroma at the same I and hue (the CS9 compression idea,
// applied at upload). sRGB values with purity 0 take exactly the old path (WorkingFromAsset), so older scenes are unchanged.
enum class ColorInputMode : std::uint8_t
{
    Srgb = 0,
    DisplayP3 = 1,
    Rec2020 = 2,
    Kelvin = 3,
    Wavelength = 4,
};

// How one authored color is read. The RGB numbers live beside it (the color field): sRGB, Display P3 or Rec.2020 values in
// those modes, and the color shown in sRGB (a preview, not read by the renderer) in the Kelvin and Wavelength modes.
struct ColorInput
{
    static constexpr float MinimumKelvin = 1000.0f;
    static constexpr float MaximumKelvin = 40000.0f;
    static constexpr float MinimumWavelength = 380.0f;
    static constexpr float MaximumWavelength = 700.0f;

    ColorInputMode mode = ColorInputMode::Srgb;
    float kelvin = 6500.0f;
    float wavelength = 589.0f;
    // 0 = the color as authored; 1 = the purest color of its hue in Rec.2020.
    float purity = 0.0f;

    bool IsDefault() const
    {
        return mode == ColorInputMode::Srgb && purity == 0.0f;
    }

    bool operator==(const ColorInput&) const = default;
};

namespace ColorSpace
{
    inline constexpr float MaximumPurity = 1.0f;

    // Serialized names ("srgb" is the default and is not written).
    inline const char* InputModeName(ColorInputMode mode)
    {
        switch(mode)
        {
        case ColorInputMode::DisplayP3: return "displayP3";
        case ColorInputMode::Rec2020: return "rec2020";
        case ColorInputMode::Kelvin: return "kelvin";
        case ColorInputMode::Wavelength: return "wavelength";
        default: return "srgb";
        }
    }

    inline bool ParseInputMode(std::string_view text, ColorInputMode& mode)
    {
        for(int value = 0; value <= static_cast<int>(ColorInputMode::Wavelength); ++value)
        {
            if(text == InputModeName(static_cast<ColorInputMode>(value)))
            {
                mode = static_cast<ColorInputMode>(value);
                return true;
            }
        }

        return false;
    }

    // Values a color input may hold (kelvin and wavelength ranges, purity 0..1, finite).
    inline bool ValidColorInput(const ColorInput& input)
    {
        return static_cast<int>(input.mode) <= static_cast<int>(ColorInputMode::Wavelength) && std::isfinite(input.purity) &&
            input.purity >= 0.0f && input.purity <= MaximumPurity && std::isfinite(input.kelvin) &&
            input.kelvin >= ColorInput::MinimumKelvin && input.kelvin <= ColorInput::MaximumKelvin &&
            std::isfinite(input.wavelength) && input.wavelength >= ColorInput::MinimumWavelength &&
            input.wavelength <= ColorInput::MaximumWavelength;
    }

    namespace Purity
    {
        using Rgb = std::array<double, 3>;

        // BT.2100 Rec.2020 -> LMS, and LMS' -> ICtCp.
        inline constexpr double Rec2020ToLms[3][3] = {
            {1688.0 / 4096.0, 2146.0 / 4096.0, 262.0 / 4096.0},
            {683.0 / 4096.0, 2951.0 / 4096.0, 462.0 / 4096.0},
            {99.0 / 4096.0, 309.0 / 4096.0, 3688.0 / 4096.0},
        };
        inline constexpr double LmsToICtCp[3][3] = {
            {0.5, 0.5, 0.0},
            {6610.0 / 4096.0, -13613.0 / 4096.0, 7003.0 / 4096.0},
            {17933.0 / 4096.0, -17390.0 / 4096.0, -543.0 / 4096.0},
        };

        inline Rgb Multiply(const double (&m)[3][3], const Rgb& v)
        {
            return {m[0][0] * v[0] + m[0][1] * v[1] + m[0][2] * v[2], m[1][0] * v[0] + m[1][1] * v[1] + m[1][2] * v[2],
                m[2][0] * v[0] + m[2][1] * v[1] + m[2][2] * v[2]};
        }

        inline Rgb Inverse(const double (&m)[3][3], const Rgb& v)
        {
            // Cramer's rule (3x3, well conditioned).
            const double det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
            const auto column = [&](int c, const Rgb& r) {
                double t[3][3];

                for(int i = 0; i < 3; ++i)
                {
                    for(int j = 0; j < 3; ++j)
                    {
                        t[i][j] = j == c ? r[i] : m[i][j];
                    }
                }

                return t[0][0] * (t[1][1] * t[2][2] - t[1][2] * t[2][1]) - t[0][1] * (t[1][0] * t[2][2] - t[1][2] * t[2][0]) +
                    t[0][2] * (t[1][0] * t[2][1] - t[1][1] * t[2][0]);
            };
            return {column(0, v) / det, column(1, v) / det, column(2, v) / det};
        }

        // SMPTE ST 2084 on luminance / 10000 cd/m^2.
        inline double PqEncode(double x)
        {
            const double m1 = 2610.0 / 16384.0, m2 = 2523.0 / 4096.0 * 128.0;
            const double c1 = 3424.0 / 4096.0, c2 = 2413.0 / 4096.0 * 32.0, c3 = 2392.0 / 4096.0 * 32.0;
            const double p = std::pow((std::max)(x, 0.0), m1);
            return std::pow((c1 + c2 * p) / (1.0 + c3 * p), m2);
        }

        inline double PqDecode(double e)
        {
            const double m1 = 2610.0 / 16384.0, m2 = 2523.0 / 4096.0 * 128.0;
            const double c1 = 3424.0 / 4096.0, c2 = 2413.0 / 4096.0 * 32.0, c3 = 2392.0 / 4096.0 * 32.0;
            const double p = std::pow((std::max)(e, 0.0), 1.0 / m2);
            return std::pow((std::max)(p - c1, 0.0) / (c2 - c3 * p), 1.0 / m1);
        }

        // The colors are compared at a fixed brightness (luminance 1 = 100 cd/m^2) so the hue does not depend on the scale.
        inline constexpr double ReferenceScale = 100.0 / 10000.0;

        inline Rgb ICtCpFromRec2020(const Rgb& rgb)
        {
            Rgb lms = Multiply(Rec2020ToLms, rgb);

            for(double& value : lms)
            {
                value = PqEncode(value * ReferenceScale);
            }

            return Multiply(LmsToICtCp, lms);
        }

        inline Rgb Rec2020FromICtCp(const Rgb& ictcp)
        {
            Rgb lms = Inverse(LmsToICtCp, ictcp);

            for(double& value : lms)
            {
                value = PqDecode(value) / ReferenceScale;
            }

            return Inverse(Rec2020ToLms, lms);
        }

        inline double Luminance2020(const Rgb& rgb)
        {
            return Rec2020LuminanceWeights[0] * rgb[0] + Rec2020LuminanceWeights[1] * rgb[1] + Rec2020LuminanceWeights[2] * rgb[2];
        }

        inline Rgb ToRec709(const Rgb& rgb)
        {
            return Multiply(Rec2020ToRec709, rgb);
        }

        // Inside the gamut: Rec.2020 (or Rec.709) channels not negative. No upper bound: the color's luminance is set separately.
        inline bool Inside(const Rgb& rgb2020, bool rec709)
        {
            const Rgb rgb = rec709 ? ToRec709(rgb2020) : rgb2020;
            return rgb[0] >= -1.0e-9 && rgb[1] >= -1.0e-9 && rgb[2] >= -1.0e-9;
        }

        // Purity 1, spectral (Wavelength) colors and typed Rec.2020 / Display P3 colors stop just inside the Rec.2020 edge:
        // every channel at least MinimumChannel of the color's luminance. GT7's tone curve works partly per channel (40% of
        // its blend), and a channel of exactly 0 never rises, so a color on the edge never reaches white however bright (a
        // neon's white-hot core vanished at purity 1 while 0.99 kept it). 0.005 is about where purity 0.99 put the bright
        // neons (NeonPink 0.006, NeonCyan 0.005 of luminance), so the slider stays smooth to its end.
        inline constexpr double MinimumChannel = 0.005;

        inline bool InsideInset(const Rgb& rgb2020)
        {
            const double floor = MinimumChannel * (std::max)(Luminance2020(rgb2020), 0.0);
            return rgb2020[0] >= floor - 1.0e-12 && rgb2020[1] >= floor - 1.0e-12 && rgb2020[2] >= floor - 1.0e-12;
        }

        // The chroma scale at the gamut edge along the color's hue, at its I (ictcp of a unit-luminance color). Rec.2020's
        // edge is the inset one (InsideInset).
        inline double EdgeScale(const Rgb& ictcp, bool rec709, double inside, double outside)
        {
            for(int step = 0; step < 40; ++step)
            {
                const double middle = 0.5 * (inside + outside);

                const Rgb candidate = Rec2020FromICtCp({ictcp[0], ictcp[1] * middle, ictcp[2] * middle});

                if(rec709 ? Inside(candidate, true) : InsideInset(candidate))
                {
                    inside = middle;
                }
                else
                {
                    outside = middle;
                }
            }

            return inside;
        }

        inline Rgb WithChromaScale(const Rgb& ictcp, double scale, double luminance)
        {
            Rgb rgb = Rec2020FromICtCp({ictcp[0], ictcp[1] * scale, ictcp[2] * scale});

            for(double& value : rgb)
            {
                value = (std::max)(value, 0.0);
            }

            const double y = Luminance2020(rgb);
            const double k = y > 0.0 ? luminance / y : 0.0;
            return {rgb[0] * k, rgb[1] * k, rgb[2] * k};
        }

        // Near-neutral colors have no reliable hue, so purity fades out as the authored chroma (ICtCp, at unit luminance)
        // approaches neutral: no effect below NeutralChroma (6500 K, a (1, 0.95, 0.9) tint), full effect from
        // TintedChroma ((1, 0.8, 0.6), 2700 K), smoothstep between. White stays white at any purity.
        inline constexpr double NeutralChroma = 0.01;
        inline constexpr double TintedChroma = 0.04;

        inline double PurityWeight(double chroma)
        {
            const double t = (std::clamp)((chroma - NeutralChroma) / (TintedChroma - NeutralChroma), 0.0, 1.0);
            return t * t * (3.0 - 2.0 * t);
        }

        // purity in [0, 1]: chroma scaled from the color's own (1) toward the Rec.2020 edge, weighted by PurityWeight.
        // Luminance kept.
        inline Rgb Purify(const Rgb& rgb2020, double purity)
        {
            const double luminance = Luminance2020(rgb2020);

            if(!(purity > 0.0) || !(luminance > 0.0) || !std::isfinite(luminance))
            {
                return rgb2020;
            }

            const Rgb unit{rgb2020[0] / luminance, rgb2020[1] / luminance, rgb2020[2] / luminance};
            const Rgb ictcp = ICtCpFromRec2020(unit);

            const double weightedPurity = (std::min)(purity, 1.0) * PurityWeight(std::sqrt(ictcp[1] * ictcp[1] + ictcp[2] * ictcp[2]));

            if(!(weightedPurity > 0.0))
            {
                return rgb2020;
            }

            double outside = 2.0;

            while(outside < 1.0e4 && InsideInset(Rec2020FromICtCp({ictcp[0], ictcp[1] * outside, ictcp[2] * outside})))
            {
                outside *= 2.0;
            }

            const double edge = EdgeScale(ictcp, false, 1.0, outside);
            const double scale = 1.0 + (edge - 1.0) * weightedPurity;
            return WithChromaScale(ictcp, scale, luminance);
        }

        // A Rec.2020 color inside Rec.709: chroma reduced at the same I and hue until no Rec.709 channel is negative.
        inline Rgb IntoRec709(const Rgb& rgb2020)
        {
            if(Inside(rgb2020, true))
            {
                return rgb2020;
            }

            const double luminance = Luminance2020(rgb2020);

            if(!(luminance > 0.0) || !std::isfinite(luminance))
            {
                return {0.0, 0.0, 0.0};
            }

            const Rgb unit{rgb2020[0] / luminance, rgb2020[1] / luminance, rgb2020[2] / luminance};
            const Rgb ictcp = ICtCpFromRec2020(unit);
            return WithChromaScale(ictcp, EdgeScale(ictcp, true, 0.0, 1.0), luminance);
        }

        // A color beyond the (inset) Rec.2020 edge (a spectral color, typed edge numbers) brought to it: chroma reduced at the
        // same I and hue.
        inline Rgb IntoRec2020(const Rgb& rgb2020)
        {
            if(InsideInset(rgb2020))
            {
                return rgb2020;
            }

            const double luminance = Luminance2020(rgb2020);

            if(!(luminance > 0.0) || !std::isfinite(luminance))
            {
                return {0.0, 0.0, 0.0};
            }

            const Rgb unit{rgb2020[0] / luminance, rgb2020[1] / luminance, rgb2020[2] / luminance};
            const Rgb ictcp = ICtCpFromRec2020(unit);
            return WithChromaScale(ictcp, EdgeScale(ictcp, false, 0.0, 1.0), luminance);
        }

        // Display P3 (D65) -> Rec.2020, and CIE XYZ -> Rec.2020 (from the primaries of SMPTE EG 432-1 and ITU-R BT.2020).
        inline constexpr double DisplayP3ToRec2020[3][3] = {
            {0.7538330344, 0.1985973691, 0.0475695966},
            {0.0457438490, 0.9417772198, 0.0124789312},
            {-0.0012103404, 0.0176017173, 0.9836086231},
        };
        inline constexpr double XyzToRec2020[3][3] = {
            {1.7166511880, -0.3556707838, -0.2533662814},
            {-0.6666843518, 1.6164812366, 0.0157685458},
            {0.0176398574, -0.0427706133, 0.9421031212},
        };

        // CIE 1931 2-degree color-matching functions, the multi-lobe fit of Wyman, Sloan and Shirley, "Simple Analytic
        // Approximations to the CIE XYZ Color Matching Functions", JCGT 2(2), 2013.
        inline double Lobe(double lambda, double mean, double below, double above)
        {
            const double t = (lambda - mean) / (lambda < mean ? below : above);
            return std::exp(-0.5 * t * t);
        }

        inline Rgb MatchingFunctions(double lambda)
        {
            return {1.056 * Lobe(lambda, 599.8, 37.9, 31.0) + 0.362 * Lobe(lambda, 442.0, 16.0, 26.7) -
                    0.065 * Lobe(lambda, 501.1, 20.4, 26.2),
                0.821 * Lobe(lambda, 568.8, 46.9, 40.5) + 0.286 * Lobe(lambda, 530.9, 16.3, 31.1),
                1.217 * Lobe(lambda, 437.0, 11.8, 36.0) + 0.681 * Lobe(lambda, 459.0, 26.0, 13.8)};
        }

        inline Rgb UnitLuminance(const Rgb& rgb)
        {
            const double y = Luminance2020(rgb);
            return y > 0.0 && std::isfinite(y) ? Rgb{rgb[0] / y, rgb[1] / y, rgb[2] / y} : Rgb{0.0, 0.0, 0.0};
        }

        // A black body at kelvin (Planck's law against the matching functions, 360-830 nm in 1 nm steps), unit luminance.
        inline Rgb Rec2020FromKelvin(double kelvin)
        {
            constexpr double c2 = 1.438776877e-2; // hc/k, m K.
            Rgb xyz{0.0, 0.0, 0.0};

            for(int nm = 360; nm <= 830; ++nm)
            {
                const double lambda = nm * 1.0e-9;
                const double radiance = 1.0 / (std::pow(lambda, 5.0) * (std::exp(c2 / (lambda * kelvin)) - 1.0));
                const Rgb cmf = MatchingFunctions(double(nm));

                for(int c = 0; c < 3; ++c)
                {
                    xyz[c] += radiance * cmf[c];
                }
            }

            return UnitLuminance(IntoRec2020(Multiply(XyzToRec2020, xyz)));
        }

        // A spectral color at its hue on the Rec.2020 edge, unit luminance.
        inline Rgb Rec2020FromWavelength(double nanometres)
        {
            return UnitLuminance(IntoRec2020(Multiply(XyzToRec2020, MatchingFunctions(nanometres))));
        }

        // Rec.2020 values of an authored color (before purity), negatives cleared.
        inline Rgb Rec2020Values(const float* rgb, const ColorInput& input)
        {
            switch(input.mode)
            {
            case ColorInputMode::Kelvin:
                return Rec2020FromKelvin(input.kelvin);
            case ColorInputMode::Wavelength:
                return Rec2020FromWavelength(input.wavelength);
            case ColorInputMode::Rec2020:
                return {(std::max)(double(rgb[0]), 0.0), (std::max)(double(rgb[1]), 0.0), (std::max)(double(rgb[2]), 0.0)};
            case ColorInputMode::DisplayP3:
            {
                const Rgb p3{(std::max)(double(rgb[0]), 0.0), (std::max)(double(rgb[1]), 0.0), (std::max)(double(rgb[2]), 0.0)};
                return Multiply(DisplayP3ToRec2020, p3);
            }
            default:
                return Detail::Multiply(Rec709ToRec2020, rgb[0], rgb[1], rgb[2]);
            }
        }

        inline Rgb Rec2020Values(const float* rgb, bool rec2020Values)
        {
            ColorInput input;
            input.mode = rec2020Values ? ColorInputMode::Rec2020 : ColorInputMode::Srgb;
            return Rec2020Values(rgb, input);
        }

        // RGB numbers of a Rec.2020 color in an RGB input mode (sRGB brought inside sRGB at its hue; P3 by matrix, clipped).
        inline Rgb ValuesFromRec2020(const Rgb& rgb2020, ColorInputMode mode)
        {
            switch(mode)
            {
            case ColorInputMode::Rec2020:
                return rgb2020;
            case ColorInputMode::DisplayP3:
            {
                Rgb p3 = Inverse(DisplayP3ToRec2020, rgb2020);

                if(p3[0] < 0.0 || p3[1] < 0.0 || p3[2] < 0.0)
                {
                    // Beyond P3: bring inside P3 the same way (chroma at I and hue), by bisection on the chroma scale.
                    const double luminance = Luminance2020(rgb2020);
                    const Rgb ictcp = ICtCpFromRec2020(UnitLuminance(rgb2020));
                    double inside = 0.0, outside = 1.0;

                    for(int step = 0; step < 40; ++step)
                    {
                        const double middle = 0.5 * (inside + outside);
                        const Rgb candidate = Inverse(DisplayP3ToRec2020, Rec2020FromICtCp({ictcp[0], ictcp[1] * middle, ictcp[2] * middle}));
                        (candidate[0] >= 0.0 && candidate[1] >= 0.0 && candidate[2] >= 0.0 ? inside : outside) = middle;
                    }

                    p3 = Inverse(DisplayP3ToRec2020, WithChromaScale(ictcp, inside, luminance));
                }

                return p3;
            }
            default:
                return ToRec709(IntoRec709(rgb2020));
            }
        }
    }

    // Working color space CS11: HDR output's soft gamut compression into the display's gamut (ToneMap.hlsl HdrGamutCompress is
    // the shader form; this is its CPU reference for tests). rgb2020: linear Rec.2020 in frame-buffer units (1 = 100 cd/m^2).
    // targetFromRec2020: Rec.2020 -> the display's RGB. In GT7's ICtCp the intensity and hue stay; r is the chroma relative to
    // the display's boundary, L the Rec.2020 boundary relative to it (per hue). Below the knee t = clamp(1 - (L - 1) / 4, 0.8, 1)
    // the color is unchanged; from the knee r maps through t + (r - t) / (1 + a (r - t)), so the Rec.2020 edge lands on the
    // display's edge. Where the display covers Rec.2020 (L <= 1.001) nothing changes.
    namespace Purity
    {
        inline bool InsideTarget(const Rgb& rgb2020, const double (&targetFromRec2020)[3][3])
        {
            const Rgb rgb = Multiply(targetFromRec2020, rgb2020);
            return rgb[0] >= -1.0e-6 && rgb[1] >= -1.0e-6 && rgb[2] >= -1.0e-6;
        }

        inline Rgb CompressToDisplayGamut(Rgb rgb2020, const double (&targetFromRec2020)[3][3])
        {
            for(double& value : rgb2020)
            {
                value = (std::max)(value, 0.0);
            }

            Rgb lms = Multiply(Rec2020ToLms, rgb2020);

            for(double& value : lms)
            {
                value = PqEncode(value / 100.0);
            }

            const Rgb ictcp = Multiply(LmsToICtCp, lms);
            const auto at = [&](double scale)
            {
                Rgb shifted = Inverse(LmsToICtCp, Rgb{ictcp[0], ictcp[1] * scale, ictcp[2] * scale});

                for(double& value : shifted)
                {
                    value = PqDecode(value) * 100.0;
                }

                return Inverse(Rec2020ToLms, shifted);
            };

            if(!(ictcp[1] * ictcp[1] + ictcp[2] * ictcp[2] > 1.0e-12) || InsideTarget(at(1.0 / 0.8), targetFromRec2020))
            {
                return rgb2020;
            }

            const auto bisect = [&](double inside, double outside, bool rec2020)
            {
                for(int step = 0; step < 24; ++step)
                {
                    const double middle = 0.5 * (inside + outside);
                    const Rgb candidate = at(middle);
                    const bool in = rec2020 ? Inside(candidate, false) : InsideTarget(candidate, targetFromRec2020);
                    (in ? inside : outside) = middle;
                }

                return inside;
            };

            const double boundary = (std::max)(bisect(0.0, 1.0 / 0.8, false), 1.0e-6);
            const double edge2020 = Inside(at(8.0), false) ? 8.0 : bisect(1.0, 8.0, true);
            const double limit = edge2020 / boundary;
            const double r = 1.0 / boundary;

            if(limit <= 1.001)
            {
                return rgb2020;
            }

            const double knee = std::clamp(1.0 - 0.25 * (limit - 1.0), 0.8, 1.0);

            if(r <= knee)
            {
                return rgb2020;
            }

            const double a = 1.0 / (1.0 - knee) - 1.0 / (limit - knee);
            const double excess = (std::min)(r, limit) - knee;
            const double compressed = knee + excess / (1.0 + a * excess);
            Rgb result = at(compressed * boundary);

            for(double& value : result)
            {
                value = (std::max)(value, 0.0);
            }

            return result;
        }

        // Rec.2020 -> an RGB space with these CIE 1931 xy primaries and a D65 white (the display's; scRGB's white is D65).
        inline bool TargetFromRec2020(const double (&primaries)[3][2], double (&target)[3][3])
        {
            double toXyz[3][3];
            const double white[3] = {0.3127 / 0.3290, 1.0, (1.0 - 0.3127 - 0.3290) / 0.3290};

            for(int c = 0; c < 3; ++c)
            {
                const double x = primaries[c][0], y = primaries[c][1];

                if(!(y > 1.0e-4))
                {
                    return false;
                }

                toXyz[0][c] = x / y;
                toXyz[1][c] = 1.0;
                toXyz[2][c] = (1.0 - x - y) / y;
            }

            const Rgb scale = Inverse(toXyz, Rgb{white[0], white[1], white[2]});

            for(int r = 0; r < 3; ++r)
            {
                for(int c = 0; c < 3; ++c)
                {
                    toXyz[r][c] *= scale[c];
                }
            }

            // target = inverse(toXyz) * Rec2020ToXyz, column by column: Rec2020ToXyz column c = inverse(XyzToRec2020) e_c.
            for(int c = 0; c < 3; ++c)
            {
                const Rgb unit{c == 0 ? 1.0 : 0.0, c == 1 ? 1.0 : 0.0, c == 2 ? 1.0 : 0.0};
                const Rgb column = Inverse(toXyz, Inverse(XyzToRec2020, unit));

                for(int r = 0; r < 3; ++r)
                {
                    target[r][c] = column[r];
                }
            }

            return true;
        }
    }

    // Test switch: ENGINE_COLOR_PURITY=<0..1> gives every light, emission and decal emission color at least this purity (A/B
    // captures of CS10 without editing scenes). Read once.
    inline ColorInput WithTestPurity(ColorInput input)
    {
        static const float purity = []
        {
            const char* value = std::getenv("ENGINE_COLOR_PURITY");
            const float parsed = value ? float(std::atof(value)) : 0.0f;
            return std::isfinite(parsed) ? std::clamp(parsed, 0.0f, MaximumPurity) : 0.0f;
        }();
        input.purity = (std::max)(input.purity, purity);
        return input;
    }

    // An authored color (CS10 / CS10b / CS10c) in the working space, in place: the input mode's color, then purity. sRGB
    // with purity 0 is WorkingFromAsset exactly. Kelvin and Wavelength give unit luminance (the light's intensity or the
    // emission luminance sets the brightness); the RGB modes keep the authored color's luminance.
    inline void WorkingFromAuthored(float* rgb, const ColorInput& input)
    {
        const bool pure = std::isfinite(input.purity) && input.purity > 0.0f;

        if(input.mode == ColorInputMode::Srgb && !pure)
        {
            WorkingFromAsset(rgb);
            return;
        }

        // Inside the (inset) Rec.2020 edge first (typed Rec.2020 / Display P3 numbers), then the purity.
        Purity::Rgb color = Purity::Purify(Purity::IntoRec2020(Purity::Rec2020Values(rgb, input)), pure ? double(input.purity) : 0.0);

        if(!WorkingIsRec2020())
        {
            color = Purity::ToRec709(Purity::IntoRec709(color));
        }

        for(int channel = 0; channel < 3; ++channel)
        {
            rgb[channel] = float((std::max)(color[channel], 0.0));
        }
    }

    // An authored color as linear Rec.709 (sRGB), brought inside sRGB at its hue: tools that keep Rec.709 data (level proxies).
    inline void Rec709FromAuthored(float* rgb, const ColorInput& input)
    {
        if(input.IsDefault())
        {
            return;
        }

        const Purity::Rgb color = Purity::ToRec709(Purity::IntoRec709(
            Purity::Purify(Purity::IntoRec2020(Purity::Rec2020Values(rgb, input)), double((std::max)(input.purity, 0.0f)))));

        for(int channel = 0; channel < 3; ++channel)
        {
            rgb[channel] = float((std::max)(color[channel], 0.0));
        }
    }

    inline Vector3 WorkingFromAuthored(const Vector3& color, const ColorInput& input)
    {
        float rgb[3] = {color.x, color.y, color.z};
        WorkingFromAuthored(rgb, input);
        return {rgb[0], rgb[1], rgb[2]};
    }

    // The input mode changes: the RGB numbers for the new mode, so the color itself stays (sRGB <-> P3 <-> Rec.2020 exact
    // while the color is inside the target; beyond it the color is brought inside at its hue). Kelvin and Wavelength keep
    // their own numbers; their RGB field holds the sRGB preview. maximum > 0 rescales so no channel exceeds it (unit pickers;
    // the luminance then drops with it).
    inline void ConvertInputMode(float* rgb, const ColorInput& from, ColorInputMode to, float maximum)
    {
        ColorInput source = from;
        source.purity = 0.0f;
        const Purity::Rgb rec2020 = Purity::Rec2020Values(rgb, source);
        const ColorInputMode target = to == ColorInputMode::Kelvin || to == ColorInputMode::Wavelength ? ColorInputMode::Srgb : to;
        Purity::Rgb color = Purity::ValuesFromRec2020(rec2020, target);
        double largest = 0.0;

        for(double& value : color)
        {
            value = (std::max)(value, 0.0);
            largest = (std::max)(largest, value);
        }

        const double k = maximum > 0.0f && largest > maximum ? maximum / largest : 1.0;

        for(int channel = 0; channel < 3; ++channel)
        {
            rgb[channel] = float(color[channel] * k);
        }
    }

    // The authored color (purity included) on an sRGB swatch, brought inside sRGB at its hue; true when it is beyond sRGB.
    // Kelvin and Wavelength previews are scaled so the largest channel is 1.
    inline bool PreviewAuthored(const float* rgb, const ColorInput& input, float* rec709Preview)
    {
        Purity::Rgb color = Purity::Purify(Purity::Rec2020Values(rgb, input), double((std::max)(input.purity, 0.0f)));

        if(input.mode == ColorInputMode::Kelvin || input.mode == ColorInputMode::Wavelength)
        {
            const Purity::Rgb shown = Purity::ToRec709(Purity::IntoRec709(color));
            const double largest = (std::max)({shown[0], shown[1], shown[2], 1.0e-9});
            color = {color[0] / largest, color[1] / largest, color[2] / largest};
        }

        const bool beyond = !Purity::Inside(color, true);
        const Purity::Rgb shown = Purity::ToRec709(Purity::IntoRec709(color));

        for(int channel = 0; channel < 3; ++channel)
        {
            rec709Preview[channel] = float((std::max)(shown[channel], 0.0));
        }

        return beyond;
    }
}
