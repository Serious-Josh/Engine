#pragma once

#include "Math/Vector3.h"
#include "Renderer/ColorPurity.h"
#include "Renderer/ColorSpace.h"

#include <algorithm>
#include <cmath>

// Engine's physical lighting convention, shared by authoring, the scene codecs and every rendering path.
//
// Authored units:
// - Point and Spot Lights: luminous flux, lumens (lm). Point emits isotropically, I = flux / (4 pi) cd. Spot
//   flux is normalized over its actual emission profile (full on-axis inside the inner cone, the renderer's
//   squared linear-in-cosine falloff to zero at the outer cone), so I_axis = flux / SpotEmissionSolidAngle.
// - Directional Lights and the sun: illuminance on a surface facing the light, lux (lx). The sun disk has
//   uniform radiance L = E / (pi sin^2 alpha), which integrates exactly to E at normal incidence.
// - Environment maps: luminance in cd/m^2 = texel RGB (luminance-weighted) * the scene's environment
//   luminance scale (cd/m^2 per texel unit).
// - Emissive surfaces (future): luminance, cd/m^2 (nits), with the same unit-luminance color convention.
//
// Color: authored in linear Rec.709/sRGB primaries, D65 white, in every working color space (Renderer/ColorSpace.h).
// The renderer works in its working space (Rec.709 or Rec.2020); Luminance is the working space's relative luminance
// (Rec.709: Y = 0.2126 R + 0.7152 G + 0.0722 B; Rec.2020: 0.2627, 0.6780, 0.0593) and AuthoredLuminance always Rec.709.
// Light color is a tint only: UnitLuminanceColor converts the authored tint to the working space and divides it by its
// luminance, so the authored photometric value alone sets brightness (the conversion keeps luminance, so both modes agree).
// Every channel weight is at least 0.0593, so for any nonzero tint in [0, 1] each normalized channel is at most
// 1 / 0.0593 (about 16.9): saturated and near-black tints stay finite. A black tint emits nothing.
//
// Limitations of the RGB photometric approximation: there is no spectral data. "Lumens" and "lux" of a colored
// light are defined by the luminance of its RGB, which is exact only within this three-primary rendering model;
// metamerism and out-of-gamut spectra are not represented. No luminous efficacy is assumed anywhere, because
// nothing is expressed in watts.
//
// Rendering scale: GPU lighting values are physical luminance-weighted RGB times a fixed per-scene pre-scale
// S = (0.18 * 100 / K) * 2^-EV_ref, with K = 12.5 the ISO 2720 reflected-light meter calibration constant and
// EV_ref the scene's reference exposure (EV100). At EV_ref a metered mid-grey luminance lands at 0.18, which keeps
// fp16 buffers in their accurate range. S is a scene property: changing EV_ref changes every lighting value (and
// restarts accumulation); runtime exposure does not.
namespace Photometry
{
    inline constexpr double Pi = 3.14159265358979323846;
    inline constexpr double MeterCalibrationK = 12.5;
    inline constexpr double MeteredMidGrey = 0.18;
    inline constexpr float DefaultReferenceEV100 = 10.0f;
    inline constexpr float MinimumReferenceEV100 = -10.0f;
    inline constexpr float MaximumReferenceEV100 = 30.0f;

    // Working-space luminance of a linear RGB color in the working space (Renderer/ColorSpace.h).
    inline double Luminance(const Vector3& color)
    {
        return ColorSpace::WorkingLuminance(color);
    }

    // Rec.709 luminance of an authored linear RGB color (saved data, in every working space).
    inline double AuthoredLuminance(const Vector3& color)
    {
        const auto& weights = ColorSpace::Rec709LuminanceWeights;
        return weights[0] * double(color.x) + weights[1] * double(color.y) + weights[2] * double(color.z);
    }

    // A working-space color scaled to unit (working) luminance, or black when it has no luminance.
    inline Vector3 UnitLuminanceWorkingColor(const Vector3& color)
    {
        const double luminance = Luminance(color);

        if(!(luminance > 0.0) || !std::isfinite(luminance))
        {
            return {0.0f, 0.0f, 0.0f};
        }

        return {float(color.x / luminance), float(color.y / luminance), float(color.z / luminance)};
    }

    // An authored (Rec.709) tint in the working space, scaled to unit luminance, or black when it has no luminance. Every
    // light color passes here once, so mesh lights, light sampling and ReGIR see working-space radiance.
    inline Vector3 UnitLuminanceColor(const Vector3& color)
    {
        return UnitLuminanceWorkingColor(ColorSpace::WorkingFromAsset(color));
    }

    // The same for a color with an input mode and purity (CS10/CS10c); sRGB with purity 0 is UnitLuminanceColor(color).
    inline Vector3 UnitLuminanceColor(const Vector3& color, const ColorInput& authoredInput)
    {
        const ColorInput input = ColorSpace::WithTestPurity(authoredInput);
        return input.IsDefault() ? UnitLuminanceColor(color) :
            UnitLuminanceWorkingColor(ColorSpace::WorkingFromAuthored(color, input));
    }

    // S: GPU lighting value per physical unit (cd/m^2, lux or cd) at reference exposure referenceEV100.
    inline double RenderScale(double referenceEV100)
    {
        return MeteredMidGrey * 100.0 / MeterCalibrationK * std::exp2(-referenceEV100);
    }

    // The environment luminance scale under which an HDRI texel value is unchanged on the GPU (cd/m^2 per unit).
    inline double NeutralEnvironmentLuminanceScale(double referenceEV100)
    {
        return 1.0 / RenderScale(referenceEV100);
    }

    // The neutral environment calibration as a float whose GPU multiplier float(scale * S) is exactly 1, so texels
    // upload unchanged (the nearest float to 1 / S can round the product just below 1).
    inline float NeutralEnvironmentLuminanceScaleFloat(double referenceEV100)
    {
        const double renderScale = RenderScale(referenceEV100);
        float scale = float(NeutralEnvironmentLuminanceScale(referenceEV100));

        for(int step = 0; step < 8 && float(double(scale) * renderScale) != 1.0f; ++step)
        {
            scale = std::nextafter(scale, float(double(scale) * renderScale) < 1.0f ? INFINITY : 0.0f);
        }

        return scale;
    }

    // Integral of the Spot emission profile over the sphere (sr): 2 pi * integral of f(mu) d mu, with f = 1 inside
    // the inner cone and ((mu - cosOuter) / width)^2 in the transition, width = max(cosInner - cosOuter, 1e-4) as in
    // SceneLights.hlsli. The cosines are the float values the renderer uploads, so the normalization matches the
    // profile it evaluates.
    inline double SpotEmissionSolidAngle(float innerConeAngle, float outerConeAngle)
    {
        const double cosOuter = double(std::cos(outerConeAngle));
        const double cosInner = double(std::cos(innerConeAngle));
        const double width = (std::max)(cosInner - cosOuter, 1.0e-4);
        const double full = (std::max)(1.0 - cosOuter - width, 0.0);
        return 2.0 * Pi * (full + width / 3.0);
    }

    // Luminous intensity (cd) on the emission axis of a Point (isotropic) or Spot Light of the given flux (lm).
    inline double PointIntensity(double luminousFlux)
    {
        return luminousFlux / (4.0 * Pi);
    }

    inline double SpotAxisIntensity(double luminousFlux, float innerConeAngle, float outerConeAngle)
    {
        return luminousFlux / SpotEmissionSolidAngle(innerConeAngle, outerConeAngle);
    }

    // Area lights (AL3): the luminance (nits) of a Lambertian panel of `faceArea` m^2 per face and `faces` emitting faces that
    // emits `luminousFlux` lm: flux = pi * L * area * faces. The spread and the source texture are normalized to keep it.
    inline double AreaLuminance(double luminousFlux, double faceArea, double faces)
    {
        const double emitting = (std::max)(faceArea * faces, 1.0e-12);
        return luminousFlux / (Pi * emitting);
    }

    // Area lights (AL5, Blender's softbox-grid spread): a direction at angle theta from the panel normal emits
    // max(tan(a) - tan(theta), 0) * normalization of the Lambertian radiance, a = spread / 2. The normalization 1 / (tan(a) - a)
    // (3 / a^3 for small a, its limit) keeps the flux: the cosine-weighted integral of the profile is pi (tan(a) - a). A spread of
    // 180 degrees has no effect (tan(a) 0 marks it).
    inline bool AreaSpreadActive(float spread)
    {
        return spread < 3.1398473f; // Below 179.9 degrees.
    }

    inline double AreaSpreadTangent(float spread)
    {
        return AreaSpreadActive(spread) ? std::tan(0.5 * double(spread)) : 0.0;
    }

    inline double AreaSpreadNormalization(float spread)
    {
        if(!AreaSpreadActive(spread))
        {
            return 1.0;
        }

        const double halfSpread = 0.5 * double(spread);
        return halfSpread > 0.05 ? 1.0 / (std::tan(halfSpread) - halfSpread) : 3.0 / (halfSpread * halfSpread * halfSpread);
    }
}
