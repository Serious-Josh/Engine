#pragma once

#include <cstdint>
#include <vector>

// Custom sky SK-1 and SK-2 (build/customsky/Custom_Sky_Design.md, CK1, CK2): the numbers the visible sun and moon disks and the
// sun's glow need, computed once on the CPU from a texture's luminance and the light's settings.
//
// The disk (CK1, display only): a point x of the unit disk (the disk projected on the plane facing the viewer, r = sin(angle) /
// sin(angular radius)) shows the texture at x times Eddington's limb darkening 1 - u (1 - mu), mu = sqrt(1 - r^2), times a
// normalization that makes the product's mean over the unit disk exactly 1. The mean over the projected disk is the mean weighted
// by cos(angle) d(solid angle), so the disk's irradiance stays E: lighting keeps the uniform cone and never changes.
// The untextured disk is the texture 1: its normalization is 1 / (1 - u / 3) (Common.hlsli's SUN_LIMB_DARKENING rule).
//
// The glow (CK2): a ring of radiance outside the disk, glowRadiance * profile(t) for t = angle - disk radius in [0, glow radius],
// profile(t) = (1 - t / glow radius)^falloff. glowRadiance is the light's above-atmosphere irradiance times
// intensity / GlowSolidAngleWeight, so the glow's integrated irradiance at normal incidence is intensity times the light's (extra
// light: the light's own illuminance is unchanged). A glow texture maps its square onto the glow's outer circle (radius = disk
// radius + glow radius, proportional to the angle) and is divided by its profile-weighted mean, so it changes the look only.
namespace CelestialDisk
{
    inline constexpr float DefaultLimbDarkening = 0.6f;
    inline constexpr float DefaultGlowFalloff = 3.0f;
    // The largest flipbook grid on either axis (the frame info packs columns, rows and the frame in 8 bits each).
    inline constexpr std::uint32_t MaximumFlipbookCells = 16;

    // One flipbook frame of a textured disk: the factor that makes the product's mean 1, and the product's largest value after it
    // (the display maximum is applied there, so the pattern survives the clamp).
    struct FrameStatistics
    {
        double normalization = 1.0;
        double peak = 1.0;
    };

    // Eddington's linear law at projected radius r (0 centre, 1 limb).
    double LimbProfile(double limbDarkening, double radius);

    // The untextured disk: normalization 1 / (1 - u / 3); peak the centre's value.
    FrameStatistics UntexturedStatistics(double limbDarkening);

    // Every frame of a columns x rows flipbook of a width x height luminance image (row 0 at the top; frame k at column k % columns,
    // row k / columns), each over the circle inscribed in its cell. Empty when the image or a cell is empty, or the image is black
    // over a frame's disk.
    std::vector<FrameStatistics> ComputeDiskStatistics(const std::vector<float>& luminance, std::uint32_t width,
        std::uint32_t height, std::uint32_t columns, std::uint32_t rows, double limbDarkening);

    // The flipbook frame at a time (seconds) and rate (frames per second); 0 for a single frame or a rate of 0.
    std::uint32_t FlipbookFrame(double timeSeconds, double framesPerSecond, std::uint32_t columns, std::uint32_t rows);

    // The glow's profile at t radians outside the disk (1 at the edge, 0 at and beyond glowRadius).
    double GlowProfile(double outside, double glowRadius, double falloff);

    // 2 pi * integral over the ring of profile(angle - diskRadius) cos(angle) sin(angle) d(angle) (sr): the glow's irradiance at
    // normal incidence per unit glow radiance. 0 for an empty ring.
    double GlowSolidAngleWeight(double diskRadius, double glowRadius, double falloff);

    // The mean of a glow texture's luminance over the ring, weighted like GlowSolidAngleWeight. 0 when it cannot be formed.
    double GlowTextureMean(const std::vector<float>& luminance, std::uint32_t width, std::uint32_t height, double diskRadius,
        double glowRadius, double falloff);
}
