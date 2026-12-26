#include "Renderer/CelestialDisk.h"

#include <algorithm>
#include <cmath>

namespace
{
    constexpr double Pi = 3.14159265358979323846;
}

double CelestialDisk::LimbProfile(double limbDarkening, double radius)
{
    const double clamped = std::clamp(radius, 0.0, 1.0);
    const double mu = std::sqrt(1.0 - clamped * clamped);
    return 1.0 - limbDarkening * (1.0 - mu);
}

CelestialDisk::FrameStatistics CelestialDisk::UntexturedStatistics(double limbDarkening)
{
    FrameStatistics statistics;
    statistics.normalization = 1.0 / (1.0 - limbDarkening / 3.0);
    // The profile is largest at the centre for any u >= 0.
    statistics.peak = statistics.normalization;
    return statistics;
}

std::vector<CelestialDisk::FrameStatistics> CelestialDisk::ComputeDiskStatistics(const std::vector<float>& luminance,
    std::uint32_t width, std::uint32_t height, std::uint32_t columns, std::uint32_t rows, double limbDarkening)
{
    std::vector<FrameStatistics> frames;

    if(width == 0 || height == 0 || columns == 0 || rows == 0 || luminance.size() < std::size_t(width) * height)
    {
        return frames;
    }

    const std::uint32_t cellWidth = width / columns;
    const std::uint32_t cellHeight = height / rows;

    if(cellWidth == 0 || cellHeight == 0)
    {
        return frames;
    }

    frames.reserve(std::size_t(columns) * rows);

    for(std::uint32_t frame = 0; frame < columns * rows; ++frame)
    {
        const std::uint32_t originX = (frame % columns) * cellWidth;
        const std::uint32_t originY = (frame / columns) * cellHeight;
        double sum = 0.0;
        double limbSum = 0.0;
        double largestProduct = 0.0;
        std::size_t count = 0;

        // Texel centres inside the circle inscribed in the cell: the disk's uniform area measure (its irradiance weight).
        for(std::uint32_t y = 0; y < cellHeight; ++y)
        {
            const double diskY = (double(y) + 0.5) / double(cellHeight) * 2.0 - 1.0;

            for(std::uint32_t x = 0; x < cellWidth; ++x)
            {
                const double diskX = (double(x) + 0.5) / double(cellWidth) * 2.0 - 1.0;
                const double radiusSquared = diskX * diskX + diskY * diskY;

                if(radiusSquared >= 1.0)
                {
                    continue;
                }

                const float stored = luminance[std::size_t(originY + y) * width + originX + x];
                const double value = std::isfinite(stored) ? (std::max)(double(stored), 0.0) : 0.0;
                const double mu = std::sqrt(1.0 - radiusSquared);
                sum += value;
                limbSum += value * (1.0 - mu);
                largestProduct = (std::max)(largestProduct, value * (1.0 - limbDarkening * (1.0 - mu)));
                ++count;
            }
        }

        // The product's mean: mean(T) - u mean(T (1 - mu)).
        const double mean = count > 0 ? (sum - limbDarkening * limbSum) / double(count) : 0.0;

        if(!(mean > 1.0e-12) || !std::isfinite(mean))
        {
            return {};
        }

        FrameStatistics statistics;
        statistics.normalization = 1.0 / mean;
        statistics.peak = largestProduct * statistics.normalization;
        frames.push_back(statistics);
    }

    return frames;
}

std::uint32_t CelestialDisk::FlipbookFrame(double timeSeconds, double framesPerSecond, std::uint32_t columns, std::uint32_t rows)
{
    const std::uint32_t frames = columns * rows;

    if(frames <= 1 || !(framesPerSecond > 0.0) || !std::isfinite(timeSeconds) || !std::isfinite(framesPerSecond))
    {
        return 0;
    }

    const double elapsed = std::floor((std::max)(timeSeconds, 0.0) * framesPerSecond);
    return static_cast<std::uint32_t>(std::fmod(elapsed, double(frames)));
}

double CelestialDisk::GlowProfile(double outside, double glowRadius, double falloff)
{
    if(!(glowRadius > 0.0) || outside < 0.0 || outside >= glowRadius)
    {
        return 0.0;
    }

    return std::pow(1.0 - outside / glowRadius, falloff);
}

double CelestialDisk::GlowSolidAngleWeight(double diskRadius, double glowRadius, double falloff)
{
    if(!(glowRadius > 0.0) || !std::isfinite(glowRadius) || !std::isfinite(diskRadius))
    {
        return 0.0;
    }

    // Midpoint rule over the ring; the profile is smooth, so 4096 steps are far below float precision.
    constexpr int Steps = 4096;
    const double step = glowRadius / Steps;
    double sum = 0.0;

    for(int index = 0; index < Steps; ++index)
    {
        const double outside = (double(index) + 0.5) * step;
        const double angle = (std::max)(diskRadius, 0.0) + outside;
        sum += GlowProfile(outside, glowRadius, falloff) * std::cos(angle) * std::sin(angle) * step;
    }

    return 2.0 * Pi * sum;
}

double CelestialDisk::GlowTextureMean(const std::vector<float>& luminance, std::uint32_t width, std::uint32_t height,
    double diskRadius, double glowRadius, double falloff)
{
    if(width == 0 || height == 0 || luminance.size() < std::size_t(width) * height || !(glowRadius > 0.0))
    {
        return 0.0;
    }

    const double outerRadius = (std::max)(diskRadius, 0.0) + glowRadius;
    double weightedSum = 0.0;
    double weightSum = 0.0;

    // The texture's radius is proportional to the angle from the light (r = angle / outer radius), so a texel's solid angle is
    // proportional to sin(angle) / angle times its area; cos(angle) is the irradiance weight.
    for(std::uint32_t y = 0; y < height; ++y)
    {
        const double diskY = (double(y) + 0.5) / double(height) * 2.0 - 1.0;

        for(std::uint32_t x = 0; x < width; ++x)
        {
            const double diskX = (double(x) + 0.5) / double(width) * 2.0 - 1.0;
            const double angle = std::sqrt(diskX * diskX + diskY * diskY) * outerRadius;
            const double weight = GlowProfile(angle - diskRadius, glowRadius, falloff) * std::cos(angle) *
                (angle > 0.0 ? std::sin(angle) / angle : 1.0);

            if(!(weight > 0.0))
            {
                continue;
            }

            const float stored = luminance[std::size_t(y) * width + x];
            const double value = std::isfinite(stored) ? (std::max)(double(stored), 0.0) : 0.0;
            weightedSum += weight * value;
            weightSum += weight;
        }
    }

    const double mean = weightSum > 0.0 ? weightedSum / weightSum : 0.0;
    return mean > 1.0e-12 && std::isfinite(mean) ? mean : 0.0;
}
