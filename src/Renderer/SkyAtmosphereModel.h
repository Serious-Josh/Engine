#pragma once

#include "Math/Vector3.h"
#include "Scene/PhysicalSkySettings.h"

#include <array>

// Physical sky S0: the float64 CPU twin of the atmosphere in SkyAtmosphereCommon.hlsli (Hillaire 2020): the same media (exponential
// Rayleigh and Mie densities, the ozone tent) over the same spherical planet, integrated in double precision. S2's
// BuildFrameLighting attenuates the sun with Transmittance; the CPU tests check it against the design's reference model
// (Documentation/Rendering/validation/PhysicalSkyReferenceModel.py).
//
// Geometry: the planet's centre is below the observer; the observer stands altitudeMeters above the planet's top (the ground
// sphere of radius planetRadiusKm), and a direction is given by the cosine of its angle to the local zenith (world +Y at the
// observer). Distances are kilometres inside the model, coefficients per kilometre.
namespace SkyAtmosphereModel
{
    using Rgb = std::array<double, 3>;

    // Working color space CS4. The stored coefficients (PhysicalSkySettings, per metre) are Hillaire's: the medium sampled at
    // 680 / 550 / 440 nm, the wavelengths Rec.709's channels stand for. A Rec.2020 working space evaluates the medium at Rec.2020's
    // primaries, 630 / 532 / 467 nm (ITU-R BT.2020's monochromatic primaries); the stored settings stay as authored.
    //   Rayleigh: lambda^-4 from Hillaire's values (Earth 7.875e-6, 15.488e-6, 26.084e-6 per metre).
    //   Ozone: the absorption cross-section at those wavelengths (Serdyuchenko et al. 2014, "High spectral resolution ozone
    //     absorption cross-sections - Part 2", Atmos. Meas. Tech. 7, 625-636, 293 K; the 10 nm table of Bruneton's "Precomputed
    //     Atmospheric Scattering: a New Implementation" (2017) demo, interpolated linearly) times 300 DU over 15 km
    //     (5.374e18 per cubic metre), which reproduces Hillaire's 680 / 550 / 440 nm values to four digits.
    //   Mie (grey) stays equal. Any other authored triple, or a non-Earth Rayleigh or ozone that is not a multiple of Earth's, is
    //   resampled through the quadratic in log(coefficient) over log(wavelength) through its three values (exact for a power law
    //   such as lambda^-4); a triple with a zero or negative value is interpolated linearly in wavelength instead (the Rec.2020
    //   wavelengths lie inside 440-680 nm, so neither extrapolates).
    inline constexpr std::array<double, 3> Rec709Wavelengths{680.0, 550.0, 440.0};
    inline constexpr std::array<double, 3> Rec2020Wavelengths{630.0, 532.0, 467.0};
    inline constexpr std::array<float, 3> EarthRayleighScatteringRec2020{7.875e-6f, 15.488e-6f, 26.084e-6f};
    inline constexpr std::array<float, 3> EarthOzoneAbsorptionRec2020{1.7277e-6f, 1.5167e-6f, 0.24438e-6f};

    // The medium the renderer evaluates in the working color space (per metre; mieAbsorption is EffectiveMieAbsorption's).
    // Rec.709: the stored values, unchanged.
    struct Coefficients
    {
        std::array<float, 3> rayleighScattering;
        std::array<float, 3> rayleighAbsorption;
        std::array<float, 3> mieScattering;
        std::array<float, 3> mieAbsorption;
        std::array<float, 3> ozoneAbsorption;
    };

    Coefficients WorkingCoefficients(const PhysicalSkySettings& settings);
    Coefficients Rec2020Coefficients(const PhysicalSkySettings& settings);

    // The resampling rules above, for one authored triple (Rayleigh, ozone, or any other coefficient).
    std::array<float, 3> ResampleRayleighToRec2020(const std::array<float, 3>& authored);
    std::array<float, 3> ResampleOzoneToRec2020(const std::array<float, 3>& authored);
    std::array<float, 3> ResampleToRec2020(const std::array<float, 3>& authored);

    // The lowest camera altitude the sky is evaluated at (§4.2): a camera at or below the planet's top sees it from 0.5 m.
    inline constexpr double MinimumCameraAltitudeMeters = 0.5;
    // Quadratically spaced midpoint steps; 512 keep the optical depth within about 3e-6 of the converged integral on Earth.
    inline constexpr int DefaultSteps = 512;

    // max(camera y - sea level, 0.5 m).
    double CameraAltitudeMeters(const PhysicalSkySettings& settings, double cameraY);

    // Extinction (Rayleigh, Mie and ozone; per kilometre, per channel) at an altitude above the ground (kilometres).
    Rgb Extinction(const PhysicalSkySettings& settings, double altitudeKm);

    // Optical depth (per channel) along the ray from altitudeMeters toward cosZenith, through the whole atmosphere above the
    // observer up to its top. The ground is ignored here; Transmittance applies it. Zero when the ray never crosses the atmosphere.
    Rgb OpticalDepth(const PhysicalSkySettings& settings, double altitudeMeters, double cosZenith, int steps = DefaultSteps);

    // exp(-OpticalDepth), or zero when the planet blocks the direction (the sun below the observer's geometric horizon).
    Rgb Transmittance(const PhysicalSkySettings& settings, double altitudeMeters, double cosZenith, int steps = DefaultSteps);

    // The same for a world direction (Y up; any non-zero length).
    Rgb Transmittance(const PhysicalSkySettings& settings, double altitudeMeters, const Vector3& direction, int steps = DefaultSteps);

    // Whether a ray from altitudeMeters toward cosZenith meets the planet.
    bool HitsGround(const PhysicalSkySettings& settings, double altitudeMeters, double cosZenith);

    // S5B: the transmittance averaged over a disk of angularRadius (radians) centred on `direction`: the sun's or the moon's light.
    // Near the observer's geometric horizon (the disk's centre within 4 radii of it) the disk is cut into 8 horizontal strips, each
    // weighted by its chord and by the part of it above the horizon, and transmitted at that part's middle, so the light fades
    // continuously as the disk sets instead of stopping when its centre does. Elsewhere, and with no radius, the centre's
    // Transmittance.
    Rgb DiskTransmittance(const PhysicalSkySettings& settings, double altitudeMeters, const Vector3& direction,
        double angularRadius, int steps = DefaultSteps);

    // Custom sky SK-3 (Custom Planet > Air > Sky Color): the sky's radiance as the GPU bakes it (SkyRadianceFromAltitudeFor: single
    // scattering through the transmittance LUT plus the multiple-scattering LUT's approximation, with the ground), in double, in the
    // working color space. ZenithSkyRadiance: straight up from 0.5 m for a white sun of unit irradiance at SkyColorSunElevationDegrees.
    inline constexpr double SkyColorSunElevationDegrees = 45.0;
    Rgb ZenithSkyRadiance(const PhysicalSkySettings& settings);

    // Thickness: the stored Rayleigh coefficients' luminance-weighted sum (Rec.709 weights) relative to Earth's (1 = Earth).
    inline constexpr double MinimumSkyThickness = 0.05;
    inline constexpr double MaximumSkyThickness = 20.0;
    double SkyThickness(const PhysicalSkySettings& settings);

    // The Rayleigh scattering (stored, per metre) whose zenith sky (ZenithSkyRadiance) has the chromaticity of `target` (working space,
    // any luminance) at `thickness`: each channel scaled toward the target's share (damped), then rescaled to the thickness, for at
    // most SkyColorIterations. A color scattering cannot make (a channel at or below 0, or beyond what the air's balance can reach)
    // ends at the nearest found: reachable false, achieved the chromaticity it gives (unit working luminance).
    inline constexpr int SkyColorIterations = 40;
    inline constexpr double SkyColorTolerance = 0.01;

    struct SkyColorSolution
    {
        std::array<float, 3> rayleighScattering{};
        bool reachable = false;
        Rgb achieved{};
        double error = 0.0;
        int iterations = 0;
    };

    SkyColorSolution SolveSkyColor(const PhysicalSkySettings& settings, const Rgb& target, double thickness);

    // Custom sky CK4 (the Absorber, every model's former Ozone section): a view of ozoneAbsorption. color is the absorption's shape
    // (its largest channel 1), density its largest channel over Earth ozone's (green, 1.881e-6 per metre). Earth's color at density 1
    // gives EarthOzoneAbsorption exactly.
    struct Absorber
    {
        std::array<float, 3> color{};
        float density = 0.0f;
    };

    Absorber AbsorberFromOzone(const std::array<float, 3>& ozone);
    std::array<float, 3> OzoneFromAbsorber(const Absorber& absorber);
}
