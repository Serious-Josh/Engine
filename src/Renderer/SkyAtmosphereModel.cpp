#include "Renderer/SkyAtmosphereModel.h"
#include "Renderer/ColorSpace.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace
{
    // The observer and its ray in the planet's frame, written so that no quantity is a small difference of two numbers near the
    // planet radius squared: rho2 = r^2 - R^2 is formed from the altitude directly (the same scheme as SkyAtmosphereCommon.hlsli).
    struct Ray
    {
        double groundRadius = 0.0;
        double topRadius = 0.0;
        double radius = 0.0;
        double rho2 = 0.0;
        double cosZenith = 1.0;
    };

    Ray MakeRay(const PhysicalSkySettings& settings, double altitudeMeters, double cosZenith)
    {
        const double altitude = (std::max)(altitudeMeters, 0.0) / 1000.0;
        Ray ray;
        ray.groundRadius = double(settings.planetRadiusKm);
        ray.topRadius = ray.groundRadius + double(settings.atmosphereHeightKm);
        ray.radius = ray.groundRadius + altitude;
        ray.rho2 = altitude * (2.0 * ray.groundRadius + altitude);
        ray.cosZenith = std::clamp(cosZenith, -1.0, 1.0);
        return ray;
    }

    // |p(t)|^2 - R^2 along the ray: rho2 + 2 t r mu + t^2.
    double RadiusSquaredAboveGround(const Ray& ray, double distance)
    {
        return ray.rho2 + 2.0 * distance * ray.radius * ray.cosZenith + distance * distance;
    }

    // The altitude at a distance along the ray, (|p|^2 - R^2) / (|p| + R).
    double AltitudeAt(const Ray& ray, double distance)
    {
        const double aboveGround = (std::max)(RadiusSquaredAboveGround(ray, distance), 0.0);
        return aboveGround / (std::sqrt(ray.groundRadius * ray.groundRadius + aboveGround) + ray.groundRadius);
    }

    // The interval of the ray inside the atmosphere's top sphere ([0, 0] when it never enters).
    void AtmosphereInterval(const Ray& ray, double& start, double& end)
    {
        const double b = ray.radius * ray.cosZenith;
        const double topAboveGround = (ray.topRadius - ray.groundRadius) * (ray.topRadius + ray.groundRadius);
        // c = r^2 - top^2, negative inside the atmosphere.
        const double c = ray.rho2 - topAboveGround;
        const double discriminant = b * b - c;
        start = 0.0;
        end = 0.0;

        if(discriminant < 0.0)
        {
            return;
        }

        // The two roots without cancellation: q = -(b + sign(b) sqrt(D)), roots q and c / q.
        const double root = std::sqrt(discriminant);
        const double q = b >= 0.0 ? -(b + root) : -b + root;
        double first = q;
        double second = q != 0.0 ? c / q : 0.0;

        if(first > second)
        {
            std::swap(first, second);
        }

        if(second <= 0.0)
        {
            return;
        }

        start = (std::max)(first, 0.0);
        end = second;
    }
}

namespace
{
    // `authored` equals `earth` times one positive factor (within float rounding), returned in `factor`.
    bool MultipleOf(const std::array<float, 3>& authored, const std::array<float, 3>& earth, double& factor)
    {
        factor = double(authored[1]) / double(earth[1]);

        if(!(factor > 0.0) || !std::isfinite(factor))
        {
            return false;
        }

        for(std::size_t channel = 0; channel < 3; ++channel)
        {
            const double expected = double(earth[channel]) * factor;

            if(!(std::abs(double(authored[channel]) - expected) <= 1.0e-5 * expected))
            {
                return false;
            }
        }

        return true;
    }

    std::array<float, 3> Scaled(const std::array<float, 3>& values, double factor)
    {
        return {float(double(values[0]) * factor), float(double(values[1]) * factor), float(double(values[2]) * factor)};
    }

    // The value at `wavelength` of the quadratic through (x[i], y[i]) (Lagrange form).
    double Quadratic(const std::array<double, 3>& x, const std::array<double, 3>& y, double at)
    {
        double sum = 0.0;

        for(std::size_t i = 0; i < 3; ++i)
        {
            double term = y[i];

            for(std::size_t j = 0; j < 3; ++j)
            {
                if(j != i)
                {
                    term *= (at - x[j]) / (x[i] - x[j]);
                }
            }

            sum += term;
        }

        return sum;
    }

    // Piecewise linear in wavelength through the three authored points (sorted 440, 550, 680 nm).
    double Linear(const std::array<float, 3>& authored, double wavelength)
    {
        const std::array<double, 3> x{SkyAtmosphereModel::Rec709Wavelengths[2], SkyAtmosphereModel::Rec709Wavelengths[1],
            SkyAtmosphereModel::Rec709Wavelengths[0]};
        const std::array<double, 3> y{double(authored[2]), double(authored[1]), double(authored[0])};
        const std::size_t segment = wavelength <= x[1] ? 0 : 1;
        const double t = std::clamp((wavelength - x[segment]) / (x[segment + 1] - x[segment]), 0.0, 1.0);
        return y[segment] + (y[segment + 1] - y[segment]) * t;
    }
}

std::array<float, 3> SkyAtmosphereModel::ResampleToRec2020(const std::array<float, 3>& authored)
{
    if(authored[0] == authored[1] && authored[1] == authored[2])
    {
        return authored;
    }

    std::array<float, 3> result{};
    const bool positive = authored[0] > 0.0f && authored[1] > 0.0f && authored[2] > 0.0f &&
        std::isfinite(authored[0]) && std::isfinite(authored[1]) && std::isfinite(authored[2]);

    if(positive)
    {
        const std::array<double, 3> x{std::log(Rec709Wavelengths[0]), std::log(Rec709Wavelengths[1]), std::log(Rec709Wavelengths[2])};
        const std::array<double, 3> y{std::log(double(authored[0])), std::log(double(authored[1])), std::log(double(authored[2]))};

        for(std::size_t channel = 0; channel < 3; ++channel)
        {
            result[channel] = float(std::exp(Quadratic(x, y, std::log(Rec2020Wavelengths[channel]))));
        }

        return result;
    }

    for(std::size_t channel = 0; channel < 3; ++channel)
    {
        result[channel] = float((std::max)(Linear(authored, Rec2020Wavelengths[channel]), 0.0));
    }

    return result;
}

std::array<float, 3> SkyAtmosphereModel::ResampleRayleighToRec2020(const std::array<float, 3>& authored)
{
    double factor = 0.0;
    return MultipleOf(authored, PhysicalSkySettings::EarthRayleighScattering, factor) ?
        Scaled(EarthRayleighScatteringRec2020, factor) : ResampleToRec2020(authored);
}

std::array<float, 3> SkyAtmosphereModel::ResampleOzoneToRec2020(const std::array<float, 3>& authored)
{
    double factor = 0.0;
    return MultipleOf(authored, PhysicalSkySettings::EarthOzoneAbsorption, factor) ?
        Scaled(EarthOzoneAbsorptionRec2020, factor) : ResampleToRec2020(authored);
}

SkyAtmosphereModel::Coefficients SkyAtmosphereModel::Rec2020Coefficients(const PhysicalSkySettings& settings)
{
    return {ResampleRayleighToRec2020(settings.rayleighScattering), ResampleToRec2020(settings.rayleighAbsorption),
        ResampleToRec2020(settings.mieScattering), ResampleToRec2020(EffectiveMieAbsorption(settings)),
        ResampleOzoneToRec2020(settings.ozoneAbsorption)};
}

SkyAtmosphereModel::Coefficients SkyAtmosphereModel::WorkingCoefficients(const PhysicalSkySettings& settings)
{
    if(ColorSpace::WorkingIsRec2020())
    {
        return Rec2020Coefficients(settings);
    }

    return {settings.rayleighScattering, settings.rayleighAbsorption, settings.mieScattering, EffectiveMieAbsorption(settings),
        settings.ozoneAbsorption};
}

double SkyAtmosphereModel::CameraAltitudeMeters(const PhysicalSkySettings& settings, double cameraY)
{
    return (std::max)(cameraY - double(settings.seaLevelMeters), MinimumCameraAltitudeMeters);
}

namespace
{
    SkyAtmosphereModel::Rgb ExtinctionWith(const PhysicalSkySettings& settings, const SkyAtmosphereModel::Coefficients& medium,
        double altitudeKm);
}

SkyAtmosphereModel::Rgb SkyAtmosphereModel::Extinction(const PhysicalSkySettings& settings, double altitudeKm)
{
    return ExtinctionWith(settings, WorkingCoefficients(settings), altitudeKm);
}

namespace
{
SkyAtmosphereModel::Rgb ExtinctionWith(const PhysicalSkySettings& settings, const SkyAtmosphereModel::Coefficients& medium,
    double altitudeKm)
{
    using SkyAtmosphereModel::Rgb;
    const double altitude = (std::max)(altitudeKm, 0.0);
    const double rayleighDensity = std::exp(-altitude / double(settings.rayleighScaleHeightKm));
    const double mieDensity = std::exp(-altitude / double(settings.mieScaleHeightKm));
    const double ozoneHalfWidth = 0.5 * double(settings.ozoneLayerWidthKm);
    const double ozoneCentre = double(settings.ozoneMinimumAltitudeKm) + ozoneHalfWidth;
    const double ozoneDensity = (std::max)(0.0, 1.0 - std::abs(altitude - ozoneCentre) / ozoneHalfWidth);

    Rgb extinction{};

    // Coefficients are stored per metre; the model works per kilometre.
    for(std::size_t channel = 0; channel < 3; ++channel)
    {
        const double rayleigh = double(medium.rayleighScattering[channel]) + double(medium.rayleighAbsorption[channel]);
        const double mie = double(medium.mieScattering[channel]) + double(medium.mieAbsorption[channel]);
        const double ozone = double(medium.ozoneAbsorption[channel]);
        extinction[channel] = 1000.0 * (rayleigh * rayleighDensity + mie * mieDensity + ozone * ozoneDensity);
    }

    return extinction;
}
}

SkyAtmosphereModel::Rgb SkyAtmosphereModel::OpticalDepth(const PhysicalSkySettings& settings, double altitudeMeters,
    double cosZenith, int steps)
{
    const Ray ray = MakeRay(settings, altitudeMeters, cosZenith);
    double start = 0.0;
    double end = 0.0;
    AtmosphereInterval(ray, start, end);

    Rgb depth{0.0, 0.0, 0.0};
    const int stepCount = (std::max)(steps, 1);
    const double length = end - start;

    if(!(length > 0.0))
    {
        return depth;
    }

    const Coefficients medium = WorkingCoefficients(settings);

    // Midpoints of quadratically spaced segments, dense near the observer where the density is highest.
    for(int step = 0; step < stepCount; ++step)
    {
        const double first = double(step) / double(stepCount);
        const double second = double(step + 1) / double(stepCount);
        const double segmentStart = start + length * first * first;
        const double segmentEnd = start + length * second * second;
        const double segment = segmentEnd - segmentStart;
        const Rgb extinction = ExtinctionWith(settings, medium, AltitudeAt(ray, 0.5 * (segmentStart + segmentEnd)));

        for(std::size_t channel = 0; channel < 3; ++channel)
        {
            depth[channel] += extinction[channel] * segment;
        }
    }

    return depth;
}

bool SkyAtmosphereModel::HitsGround(const PhysicalSkySettings& settings, double altitudeMeters, double cosZenith)
{
    const Ray ray = MakeRay(settings, altitudeMeters, cosZenith);

    // Below the geometric horizon of the observer, cos(zenith) < -sqrt(r^2 - R^2) / r.
    return ray.cosZenith < -std::sqrt(ray.rho2) / ray.radius;
}

SkyAtmosphereModel::Rgb SkyAtmosphereModel::Transmittance(const PhysicalSkySettings& settings, double altitudeMeters,
    double cosZenith, int steps)
{
    if(HitsGround(settings, altitudeMeters, cosZenith))
    {
        return {0.0, 0.0, 0.0};
    }

    const Rgb depth = OpticalDepth(settings, altitudeMeters, cosZenith, steps);
    return {std::exp(-depth[0]), std::exp(-depth[1]), std::exp(-depth[2])};
}

SkyAtmosphereModel::Rgb SkyAtmosphereModel::DiskTransmittance(const PhysicalSkySettings& settings, double altitudeMeters,
    const Vector3& direction, double angularRadius, int steps)
{
    const double length = std::sqrt(double(direction.x) * direction.x + double(direction.y) * direction.y +
        double(direction.z) * direction.z);

    if(!(length > 0.0) || !std::isfinite(length))
    {
        return {0.0, 0.0, 0.0};
    }

    const double cosZenith = (std::max)(-1.0, (std::min)(1.0, double(direction.y) / length));
    const Ray ray = MakeRay(settings, altitudeMeters, cosZenith);
    const double elevation = std::asin(cosZenith);
    const double horizon = std::asin(-std::sqrt(ray.rho2) / ray.radius);
    const double radius = std::isfinite(angularRadius) ? (std::max)(angularRadius, 0.0) : 0.0;

    if(!(radius > 0.0) || elevation - horizon >= 4.0 * radius)
    {
        return Transmittance(settings, altitudeMeters, cosZenith, steps);
    }

    constexpr int Strips = 8;
    Rgb sum{0.0, 0.0, 0.0};
    double weight = 0.0;

    // A strip the horizon crosses counts by its visible height, transmitted at that part's middle: continuous as it sets.
    const double halfHeight = radius / Strips;

    for(int strip = 0; strip < Strips; ++strip)
    {
        const double offset = -1.0 + (2.0 * strip + 1.0) / Strips;
        const double chord = std::sqrt((std::max)(0.0, 1.0 - offset * offset));
        const double centre = elevation + offset * radius;
        const double top = (std::min)(centre + halfHeight, 0.5 * 3.14159265358979323846);
        const double bottom = (std::max)(centre - halfHeight, horizon);
        weight += chord;

        if(top <= bottom)
        {
            continue;
        }

        const double visible = (top - bottom) / (2.0 * halfHeight);
        const Rgb transmittance = Transmittance(settings, altitudeMeters, std::sin(0.5 * (top + bottom)), steps);

        for(std::size_t channel = 0; channel < 3; ++channel)
        {
            sum[channel] += chord * visible * transmittance[channel];
        }
    }

    return {sum[0] / weight, sum[1] / weight, sum[2] / weight};
}

SkyAtmosphereModel::Rgb SkyAtmosphereModel::Transmittance(const PhysicalSkySettings& settings, double altitudeMeters,
    const Vector3& direction, int steps)
{
    const double length = std::sqrt(double(direction.x) * direction.x + double(direction.y) * direction.y +
        double(direction.z) * direction.z);

    if(!(length > 0.0) || !std::isfinite(length))
    {
        return {0.0, 0.0, 0.0};
    }

    return Transmittance(settings, altitudeMeters, double(direction.y) / length, steps);
}


// ---------------------------------------------------------------------------------------------------------------------------------
// Custom sky SK-3: the sky's radiance (the GPU's SkyRadianceFromAltitudeFor, in double), the Sky Color solver and the Absorber view.
// ---------------------------------------------------------------------------------------------------------------------------------

namespace
{
    using Direction = std::array<double, 3>;

    // SkyAtmosphere.cpp's LUT sizes and SkyAtmosphere.hlsl's step counts.
    constexpr int TransmittanceLutWidth = 256;
    constexpr int TransmittanceLutHeight = 64;
    constexpr int TransmittanceLutSteps = 128;
    constexpr int MultipleScatteringLutSize = 32;
    constexpr int MultipleScatteringSteps = 32;
    constexpr int MultipleScatteringDirectionsPerAxis = 8;
    constexpr int EnvironmentSteps = 40;
    constexpr double Pi = 3.14159265358979323846;

    // SkyAtmosphereParameters: kilometres, coefficients per kilometre, in the working space (WorkingCoefficients).
    struct Medium
    {
        double bottomRadius = 0.0;
        double topRadius = 0.0;
        double rayleighDensityScale = 0.0;
        double mieDensityScale = 0.0;
        SkyAtmosphereModel::Rgb rayleighScattering{};
        SkyAtmosphereModel::Rgb rayleighExtinction{};
        SkyAtmosphereModel::Rgb mieScattering{};
        SkyAtmosphereModel::Rgb mieExtinction{};
        double miePhaseG = 0.0;
        SkyAtmosphereModel::Rgb ozoneAbsorption{};
        double ozoneCenter = 0.0;
        double ozoneHalfWidth = 1.0;
        SkyAtmosphereModel::Rgb groundAlbedo{};
        double multipleScatteringFactor = 1.0;
    };

    Medium MakeMedium(const PhysicalSkySettings& settings)
    {
        const SkyAtmosphereModel::Coefficients coefficients = SkyAtmosphereModel::WorkingCoefficients(settings);
        Medium medium;
        medium.bottomRadius = double(settings.planetRadiusKm);
        medium.topRadius = double(settings.planetRadiusKm) + double(settings.atmosphereHeightKm);
        medium.rayleighDensityScale = 1.0 / double(settings.rayleighScaleHeightKm);
        medium.mieDensityScale = 1.0 / double(settings.mieScaleHeightKm);
        medium.miePhaseG = double(settings.mieAnisotropy);
        medium.ozoneHalfWidth = 0.5 * double(settings.ozoneLayerWidthKm);
        medium.ozoneCenter = double(settings.ozoneMinimumAltitudeKm) + medium.ozoneHalfWidth;
        medium.multipleScatteringFactor = double(settings.multipleScattering);

        for(std::size_t channel = 0; channel < 3; ++channel)
        {
            medium.rayleighScattering[channel] = 1000.0 * double(coefficients.rayleighScattering[channel]);
            medium.rayleighExtinction[channel] = 1000.0 * (double(coefficients.rayleighScattering[channel]) +
                double(coefficients.rayleighAbsorption[channel]));
            medium.mieScattering[channel] = 1000.0 * double(coefficients.mieScattering[channel]);
            medium.mieExtinction[channel] = 1000.0 * (double(coefficients.mieScattering[channel]) +
                double(coefficients.mieAbsorption[channel]));
            medium.ozoneAbsorption[channel] = 1000.0 * double(coefficients.ozoneAbsorption[channel]);
            medium.groundAlbedo[channel] = double(settings.groundAlbedo[channel]);
        }

        return medium;
    }

    struct MediumSample
    {
        SkyAtmosphereModel::Rgb rayleighScattering{};
        SkyAtmosphereModel::Rgb mieScattering{};
        SkyAtmosphereModel::Rgb scattering{};
        SkyAtmosphereModel::Rgb extinction{};
    };

    MediumSample SampleMedium(const Medium& medium, double altitude)
    {
        altitude = (std::max)(altitude, 0.0);
        const double rayleighDensity = std::exp(-altitude * medium.rayleighDensityScale);
        const double mieDensity = std::exp(-altitude * medium.mieDensityScale);
        const double ozoneDensity = std::clamp(1.0 - std::abs(altitude - medium.ozoneCenter) / medium.ozoneHalfWidth, 0.0, 1.0);
        MediumSample sample;

        for(std::size_t channel = 0; channel < 3; ++channel)
        {
            sample.rayleighScattering[channel] = rayleighDensity * medium.rayleighScattering[channel];
            sample.mieScattering[channel] = mieDensity * medium.mieScattering[channel];
            sample.scattering[channel] = sample.rayleighScattering[channel] + sample.mieScattering[channel];
            sample.extinction[channel] = rayleighDensity * medium.rayleighExtinction[channel] +
                mieDensity * medium.mieExtinction[channel] + ozoneDensity * medium.ozoneAbsorption[channel];
        }

        return sample;
    }

    double RayleighPhase(double cosTheta)
    {
        return 3.0 / (16.0 * Pi) * (1.0 + cosTheta * cosTheta);
    }

    double CornetteShanksPhase(double g, double cosTheta)
    {
        const double gSquared = g * g;
        const double normalization = 3.0 / (8.0 * Pi) * (1.0 - gSquared) / (2.0 + gSquared);
        const double denominator = (std::max)(1.0 + gSquared - 2.0 * g * cosTheta, 1.0e-6);
        return normalization * (1.0 + cosTheta * cosTheta) / (denominator * std::sqrt(denominator));
    }

    // SkyRay: a point on the frame's +Y axis at `radius`, rho2 = radius^2 - R^2 formed from the altitude.
    struct SkyRay
    {
        double radius = 0.0;
        double rho2 = 0.0;
        Direction direction{0.0, 1.0, 0.0};
    };

    SkyRay MakeSkyRay(const Medium& medium, double altitude, const Direction& direction)
    {
        SkyRay ray;
        ray.radius = medium.bottomRadius + altitude;
        ray.rho2 = altitude * (2.0 * medium.bottomRadius + altitude);
        ray.direction = direction;
        return ray;
    }

    double RadiusSquaredAboveGroundAt(const SkyRay& ray, double distance)
    {
        return ray.rho2 + 2.0 * distance * ray.radius * ray.direction[1] + distance * distance;
    }

    double SkyAltitudeAt(const Medium& medium, const SkyRay& ray, double distance)
    {
        const double aboveGround = (std::max)(RadiusSquaredAboveGroundAt(ray, distance), 0.0);
        return aboveGround / (std::sqrt(medium.bottomRadius * medium.bottomRadius + aboveGround) + medium.bottomRadius);
    }

    bool SolveQuadratic(double b, double c, double& nearRoot, double& farRoot)
    {
        nearRoot = 0.0;
        farRoot = 0.0;
        const double discriminant = b * b - c;

        if(discriminant < 0.0)
        {
            return false;
        }

        const double root = std::sqrt(discriminant);
        const double q = b >= 0.0 ? -(b + root) : -b + root;
        const double other = q != 0.0 ? c / q : 0.0;
        nearRoot = (std::min)(q, other);
        farRoot = (std::max)(q, other);
        return true;
    }

    double DistanceToGround(const SkyRay& ray)
    {
        double nearRoot = 0.0;
        double farRoot = 0.0;

        if(ray.direction[1] >= 0.0 || !SolveQuadratic(ray.radius * ray.direction[1], ray.rho2, nearRoot, farRoot))
        {
            return -1.0;
        }

        return nearRoot >= 0.0 ? nearRoot : (farRoot >= 0.0 ? farRoot : -1.0);
    }

    bool AtmosphereSpan(const Medium& medium, const SkyRay& ray, double& start, double& end)
    {
        const double topAboveGround = (medium.topRadius - medium.bottomRadius) * (medium.topRadius + medium.bottomRadius);
        double nearRoot = 0.0;
        double farRoot = 0.0;
        start = 0.0;
        end = 0.0;

        if(!SolveQuadratic(ray.radius * ray.direction[1], ray.rho2 - topAboveGround, nearRoot, farRoot) || farRoot <= 0.0)
        {
            return false;
        }

        start = (std::max)(nearRoot, 0.0);
        end = farRoot;
        return end > start;
    }

    double QuadraticStep(double start, double end, int index, int count)
    {
        const double fraction = double(index) / double(count);
        return start + (end - start) * fraction * fraction;
    }

    SkyAtmosphereModel::Rgb SegmentIntegral(const SkyAtmosphereModel::Rgb& extinction, const SkyAtmosphereModel::Rgb& transmittance,
        double length)
    {
        SkyAtmosphereModel::Rgb integral{};

        for(std::size_t channel = 0; channel < 3; ++channel)
        {
            integral[channel] = extinction[channel] > 1.0e-8 ? (1.0 - transmittance[channel]) / extinction[channel] : length;
        }

        return integral;
    }

    double UnitToTexelCenter(double unit, double size)
    {
        return 0.5 / size + unit * (1.0 - 1.0 / size);
    }

    double TexelCenterToUnit(double coordinate, double size)
    {
        return (coordinate - 0.5 / size) / (1.0 - 1.0 / size);
    }

    double HorizonDistance(const Medium& medium)
    {
        return std::sqrt((medium.topRadius - medium.bottomRadius) * (medium.topRadius + medium.bottomRadius));
    }

    // The atmosphere's LUTs, as the GPU bakes them (transmittance 256 x 64; the multiple-scattering LUT's columns on demand), sampled
    // bilinearly between texel centres with clamping, as SkyAtmosphere.hlsl's lutSampler does.
    class SkyTables
    {
    public:
        explicit SkyTables(const Medium& medium) : m_medium(medium)
        {
            BuildTransmittance();
        }

        SkyAtmosphereModel::Rgb Transmittance(double radius, double rho2, double cosZenith) const
        {
            const double horizon = HorizonDistance(m_medium);
            const double rho = std::sqrt((std::max)(rho2, 0.0));
            double nearRoot = 0.0;
            double farRoot = 0.0;
            SolveQuadratic(radius * cosZenith, rho2 - horizon * horizon, nearRoot, farRoot);
            const double distance = (std::max)(farRoot, 0.0);
            const double minimumDistance = m_medium.topRadius - radius;
            const double maximumDistance = rho + horizon;
            const double xMu = (distance - minimumDistance) / (std::max)(maximumDistance - minimumDistance, 1.0e-6);
            const double xR = rho / horizon;
            const double u = UnitToTexelCenter(std::clamp(xMu, 0.0, 1.0), TransmittanceLutWidth);
            const double v = UnitToTexelCenter(std::clamp(xR, 0.0, 1.0), TransmittanceLutHeight);
            return Bilinear(m_transmittance, TransmittanceLutWidth, TransmittanceLutHeight, u, v);
        }

        // SkySunTransmittance: zero below the point's geometric horizon.
        SkyAtmosphereModel::Rgb SunTransmittance(double radius, double rho2, double cosSunZenith) const
        {
            if(cosSunZenith < -std::sqrt((std::max)(rho2, 0.0)) / radius)
            {
                return {0.0, 0.0, 0.0};
            }

            return Transmittance(radius, rho2, cosSunZenith);
        }

        SkyAtmosphereModel::Rgb MultipleScattering(double altitude, double cosSunZenith)
        {
            const double u = std::clamp(cosSunZenith * 0.5 + 0.5, 0.0, 1.0);
            const double v = std::clamp(altitude / (m_medium.topRadius - m_medium.bottomRadius), 0.0, 1.0);
            const double x = u * MultipleScatteringLutSize - 0.5;
            const int column0 = std::clamp(int(std::floor(x)), 0, MultipleScatteringLutSize - 1);
            const int column1 = std::clamp(int(std::floor(x)) + 1, 0, MultipleScatteringLutSize - 1);
            const double weight = std::clamp(x - std::floor(x), 0.0, 1.0);
            const std::vector<SkyAtmosphereModel::Rgb>& first = Column(column0);
            const std::vector<SkyAtmosphereModel::Rgb>& second = Column(column1);
            const double y = v * MultipleScatteringLutSize - 0.5;
            const int row0 = std::clamp(int(std::floor(y)), 0, MultipleScatteringLutSize - 1);
            const int row1 = std::clamp(int(std::floor(y)) + 1, 0, MultipleScatteringLutSize - 1);
            const double rowWeight = std::clamp(y - std::floor(y), 0.0, 1.0);
            SkyAtmosphereModel::Rgb result{};

            for(std::size_t channel = 0; channel < 3; ++channel)
            {
                const double low = first[row0][channel] + (second[row0][channel] - first[row0][channel]) * weight;
                const double high = first[row1][channel] + (second[row1][channel] - first[row1][channel]) * weight;
                result[channel] = low + (high - low) * rowWeight;
            }

            return result;
        }

    private:
        static SkyAtmosphereModel::Rgb Bilinear(const std::vector<SkyAtmosphereModel::Rgb>& table, int width, int height, double u,
            double v)
        {
            const double x = u * width - 0.5;
            const double y = v * height - 0.5;
            const int x0 = std::clamp(int(std::floor(x)), 0, width - 1);
            const int x1 = std::clamp(int(std::floor(x)) + 1, 0, width - 1);
            const int y0 = std::clamp(int(std::floor(y)), 0, height - 1);
            const int y1 = std::clamp(int(std::floor(y)) + 1, 0, height - 1);
            const double wx = std::clamp(x - std::floor(x), 0.0, 1.0);
            const double wy = std::clamp(y - std::floor(y), 0.0, 1.0);
            SkyAtmosphereModel::Rgb result{};

            for(std::size_t channel = 0; channel < 3; ++channel)
            {
                const double top = table[y0 * width + x0][channel] + (table[y0 * width + x1][channel] - table[y0 * width + x0][channel]) * wx;
                const double bottom = table[y1 * width + x0][channel] + (table[y1 * width + x1][channel] - table[y1 * width + x0][channel]) * wx;
                result[channel] = top + (bottom - top) * wy;
            }

            return result;
        }

        // [1] CSTransmittance.
        void BuildTransmittance()
        {
            m_transmittance.assign(std::size_t(TransmittanceLutWidth) * TransmittanceLutHeight, {1.0, 1.0, 1.0});
            const double horizon = HorizonDistance(m_medium);

            for(int row = 0; row < TransmittanceLutHeight; ++row)
            {
                for(int column = 0; column < TransmittanceLutWidth; ++column)
                {
                    const double xMu = std::clamp(TexelCenterToUnit((column + 0.5) / TransmittanceLutWidth, TransmittanceLutWidth), 0.0, 1.0);
                    const double xR = std::clamp(TexelCenterToUnit((row + 0.5) / TransmittanceLutHeight, TransmittanceLutHeight), 0.0, 1.0);
                    const double rho = horizon * xR;
                    SkyRay ray;
                    ray.rho2 = rho * rho;
                    ray.radius = std::sqrt(ray.rho2 + m_medium.bottomRadius * m_medium.bottomRadius);
                    const double minimumDistance = m_medium.topRadius - ray.radius;
                    const double maximumDistance = rho + horizon;
                    const double distance = minimumDistance + xMu * (maximumDistance - minimumDistance);
                    double cosZenith = distance <= 0.0 ? 1.0 : (horizon * horizon - ray.rho2 - distance * distance) / (2.0 * ray.radius * distance);
                    cosZenith = std::clamp(cosZenith, -1.0, 1.0);
                    ray.direction = {std::sqrt(std::max(0.0, 1.0 - cosZenith * cosZenith)), cosZenith, 0.0};
                    SkyAtmosphereModel::Rgb depth{};
                    double start = 0.0;
                    double end = 0.0;

                    if(AtmosphereSpan(m_medium, ray, start, end))
                    {
                        for(int step = 0; step < TransmittanceLutSteps; ++step)
                        {
                            const double segmentStart = QuadraticStep(start, end, step, TransmittanceLutSteps);
                            const double segmentEnd = QuadraticStep(start, end, step + 1, TransmittanceLutSteps);
                            const MediumSample sample = SampleMedium(m_medium, SkyAltitudeAt(m_medium, ray, 0.5 * (segmentStart + segmentEnd)));

                            for(std::size_t channel = 0; channel < 3; ++channel)
                            {
                                depth[channel] += sample.extinction[channel] * (segmentEnd - segmentStart);
                            }
                        }
                    }

                    m_transmittance[std::size_t(row) * TransmittanceLutWidth + column] = {std::exp(-depth[0]), std::exp(-depth[1]),
                        std::exp(-depth[2])};
                }
            }
        }

        double CosSunZenithAt(const SkyRay& ray, double distance, double radiusAt, const Direction& sun) const
        {
            const double along = ray.direction[0] * sun[0] + ray.direction[1] * sun[1] + ray.direction[2] * sun[2];
            return std::clamp((ray.radius * sun[1] + distance * along) / radiusAt, -1.0, 1.0);
        }

        // [2] CSMultipleScattering, one column (the sun's zenith cosine) of every altitude row.
        const std::vector<SkyAtmosphereModel::Rgb>& Column(int column)
        {
            std::vector<SkyAtmosphereModel::Rgb>& stored = m_multipleScattering[column];

            if(!stored.empty())
            {
                return stored;
            }

            stored.resize(MultipleScatteringLutSize);
            const double cosSunZenith = (column + 0.5) / MultipleScatteringLutSize * 2.0 - 1.0;
            const Direction sun{std::sqrt(std::max(0.0, 1.0 - cosSunZenith * cosSunZenith)), cosSunZenith, 0.0};

            for(int row = 0; row < MultipleScatteringLutSize; ++row)
            {
                const double altitude = (row + 0.5) / MultipleScatteringLutSize * (m_medium.topRadius - m_medium.bottomRadius);
                SkyAtmosphereModel::Rgb secondOrderSum{};
                SkyAtmosphereModel::Rgb transferSum{};
                const int directions = MultipleScatteringDirectionsPerAxis * MultipleScatteringDirectionsPerAxis;

                for(int index = 0; index < directions; ++index)
                {
                    const int directionColumn = index % MultipleScatteringDirectionsPerAxis;
                    const int directionRow = index / MultipleScatteringDirectionsPerAxis;
                    const double azimuth = 2.0 * Pi * (directionColumn + 0.5) / MultipleScatteringDirectionsPerAxis;
                    const double cosPolar = 1.0 - 2.0 * (directionRow + 0.5) / MultipleScatteringDirectionsPerAxis;
                    const double sinPolar = std::sqrt(std::max(0.0, 1.0 - cosPolar * cosPolar));
                    const SkyRay ray = MakeSkyRay(m_medium, altitude,
                        {std::cos(azimuth) * sinPolar, cosPolar, std::sin(azimuth) * sinPolar});
                    double start = 0.0;
                    double end = 0.0;

                    if(!AtmosphereSpan(m_medium, ray, start, end))
                    {
                        continue;
                    }

                    const double groundDistance = DistanceToGround(ray);
                    const bool hitsGround = groundDistance >= 0.0;

                    if(hitsGround)
                    {
                        end = (std::min)(end, groundDistance);
                    }

                    SkyAtmosphereModel::Rgb throughput{1.0, 1.0, 1.0};

                    for(int step = 0; step < MultipleScatteringSteps; ++step)
                    {
                        const double segmentStart = QuadraticStep(start, end, step, MultipleScatteringSteps);
                        const double segmentEnd = QuadraticStep(start, end, step + 1, MultipleScatteringSteps);
                        const double segmentLength = segmentEnd - segmentStart;
                        const double distance = 0.5 * (segmentStart + segmentEnd);
                        const double altitudeAt = SkyAltitudeAt(m_medium, ray, distance);
                        const double radiusAt = m_medium.bottomRadius + altitudeAt;
                        const double rho2At = (std::max)(RadiusSquaredAboveGroundAt(ray, distance), 0.0);
                        const MediumSample sample = SampleMedium(m_medium, altitudeAt);
                        SkyAtmosphereModel::Rgb segmentTransmittance{};

                        for(std::size_t channel = 0; channel < 3; ++channel)
                        {
                            segmentTransmittance[channel] = std::exp(-sample.extinction[channel] * segmentLength);
                        }

                        const SkyAtmosphereModel::Rgb integral = SegmentIntegral(sample.extinction, segmentTransmittance, segmentLength);
                        const SkyAtmosphereModel::Rgb sunTransmittance = SunTransmittance(radiusAt, rho2At,
                            CosSunZenithAt(ray, distance, radiusAt, sun));

                        for(std::size_t channel = 0; channel < 3; ++channel)
                        {
                            secondOrderSum[channel] += throughput[channel] * sample.scattering[channel] * sunTransmittance[channel] /
                                (4.0 * Pi) * integral[channel];
                            transferSum[channel] += throughput[channel] * sample.scattering[channel] * integral[channel];
                            throughput[channel] *= segmentTransmittance[channel];
                        }
                    }

                    if(hitsGround)
                    {
                        const double cosSunGround = CosSunZenithAt(ray, groundDistance, m_medium.bottomRadius, sun);
                        const SkyAtmosphereModel::Rgb sunAtGround = SunTransmittance(m_medium.bottomRadius, 0.0, cosSunGround);

                        for(std::size_t channel = 0; channel < 3; ++channel)
                        {
                            secondOrderSum[channel] += throughput[channel] * sunAtGround[channel] * std::clamp(cosSunGround, 0.0, 1.0) *
                                m_medium.groundAlbedo[channel] / Pi;
                        }
                    }
                }

                for(std::size_t channel = 0; channel < 3; ++channel)
                {
                    const double meanSecondOrder = secondOrderSum[channel] / directions;
                    const double meanTransfer = transferSum[channel] / directions;
                    stored[row][channel] = meanSecondOrder / (std::max)(1.0 - meanTransfer, 1.0e-4);
                }
            }

            return stored;
        }

        Medium m_medium;
        std::vector<SkyAtmosphereModel::Rgb> m_transmittance;
        std::array<std::vector<SkyAtmosphereModel::Rgb>, MultipleScatteringLutSize> m_multipleScattering;
    };
}

namespace
{
    // [3] SkyRadianceFromAltitudeFor with multiple scattering: the sky toward `direction` from `altitude` (kilometres) for a unit sun
    // irradiance from `sun`, including the Lambertian ground the GPU adds.
    SkyAtmosphereModel::Rgb SkyRadiance(const Medium& medium, SkyTables& tables, double altitude, const Direction& direction,
        const Direction& sun)
    {
        const SkyRay ray = MakeSkyRay(medium, altitude, direction);
        double start = 0.0;
        double end = 0.0;
        SkyAtmosphereModel::Rgb radiance{};

        if(!AtmosphereSpan(medium, ray, start, end))
        {
            return radiance;
        }

        const double groundDistance = DistanceToGround(ray);
        const bool hitsGround = groundDistance >= 0.0;

        if(hitsGround)
        {
            end = (std::min)(end, groundDistance);
        }

        const double cosView = direction[0] * sun[0] + direction[1] * sun[1] + direction[2] * sun[2];
        const double rayleighPhase = RayleighPhase(cosView);
        const double miePhase = CornetteShanksPhase(medium.miePhaseG, cosView);
        SkyAtmosphereModel::Rgb throughput{1.0, 1.0, 1.0};
        const auto cosSunZenithAt = [&](double distance, double radiusAt)
        {
            const double along = direction[0] * sun[0] + direction[1] * sun[1] + direction[2] * sun[2];
            return std::clamp((ray.radius * sun[1] + distance * along) / radiusAt, -1.0, 1.0);
        };

        for(int step = 0; step < EnvironmentSteps; ++step)
        {
            const double segmentStart = QuadraticStep(start, end, step, EnvironmentSteps);
            const double segmentEnd = QuadraticStep(start, end, step + 1, EnvironmentSteps);
            const double segmentLength = segmentEnd - segmentStart;
            const double distance = 0.5 * (segmentStart + segmentEnd);
            const double altitudeAt = SkyAltitudeAt(medium, ray, distance);
            const double radiusAt = medium.bottomRadius + altitudeAt;
            const double rho2At = (std::max)(RadiusSquaredAboveGroundAt(ray, distance), 0.0);
            const double cosSunAt = cosSunZenithAt(distance, radiusAt);
            const MediumSample sample = SampleMedium(medium, altitudeAt);
            SkyAtmosphereModel::Rgb segmentTransmittance{};

            for(std::size_t channel = 0; channel < 3; ++channel)
            {
                segmentTransmittance[channel] = std::exp(-sample.extinction[channel] * segmentLength);
            }

            const SkyAtmosphereModel::Rgb sunTransmittance = tables.SunTransmittance(radiusAt, rho2At, cosSunAt);
            const SkyAtmosphereModel::Rgb multipleScattering = tables.MultipleScattering(altitudeAt, cosSunAt);
            const SkyAtmosphereModel::Rgb integral = SegmentIntegral(sample.extinction, segmentTransmittance, segmentLength);

            for(std::size_t channel = 0; channel < 3; ++channel)
            {
                const double source = (sample.rayleighScattering[channel] * rayleighPhase + sample.mieScattering[channel] * miePhase) *
                    sunTransmittance[channel] + sample.scattering[channel] * multipleScattering[channel] * medium.multipleScatteringFactor;
                radiance[channel] += throughput[channel] * source * integral[channel];
                throughput[channel] *= segmentTransmittance[channel];
            }
        }

        if(hitsGround)
        {
            const double cosSunGround = cosSunZenithAt(groundDistance, medium.bottomRadius);
            const SkyAtmosphereModel::Rgb sunAtGround = tables.SunTransmittance(medium.bottomRadius, 0.0, cosSunGround);

            for(std::size_t channel = 0; channel < 3; ++channel)
            {
                radiance[channel] += throughput[channel] * sunAtGround[channel] * std::clamp(cosSunGround, 0.0, 1.0) *
                    medium.groundAlbedo[channel] / Pi;
            }
        }

        return radiance;
    }

    double WorkingLuminance(const SkyAtmosphereModel::Rgb& color)
    {
        const std::array<double, 3> weights = ColorSpace::WorkingLuminanceWeights();
        return weights[0] * color[0] + weights[1] * color[1] + weights[2] * color[2];
    }

    // The stored Rayleigh coefficients' luminance-weighted sum (Rec.709 weights: they are Rec.709's channels).
    double StoredRayleighLuminance(const std::array<float, 3>& rayleigh)
    {
        return 0.2126 * double(rayleigh[0]) + 0.7152 * double(rayleigh[1]) + 0.0722 * double(rayleigh[2]);
    }
}

SkyAtmosphereModel::Rgb SkyAtmosphereModel::ZenithSkyRadiance(const PhysicalSkySettings& settings)
{
    const Medium medium = MakeMedium(settings);
    SkyTables tables(medium);
    const double elevation = SkyColorSunElevationDegrees * Pi / 180.0;
    return SkyRadiance(medium, tables, MinimumCameraAltitudeMeters / 1000.0, {0.0, 1.0, 0.0},
        {std::cos(elevation), std::sin(elevation), 0.0});
}

double SkyAtmosphereModel::SkyThickness(const PhysicalSkySettings& settings)
{
    return StoredRayleighLuminance(settings.rayleighScattering) / StoredRayleighLuminance(PhysicalSkySettings::EarthRayleighScattering);
}

SkyAtmosphereModel::SkyColorSolution SkyAtmosphereModel::SolveSkyColor(const PhysicalSkySettings& settings, const Rgb& target,
    double thickness)
{
    SkyColorSolution solution;
    solution.rayleighScattering = settings.rayleighScattering;
    const double targetLuminance = WorkingLuminance(target);
    const double maximum = double(PhysicalSkySettings::MaximumCoefficientPerMeter);
    const double wantedLuminance = std::clamp(thickness, MinimumSkyThickness, MaximumSkyThickness) *
        StoredRayleighLuminance(PhysicalSkySettings::EarthRayleighScattering);

    if(!(targetLuminance > 0.0) || !std::isfinite(targetLuminance))
    {
        return solution;
    }

    // The target's chromaticity: the color at unit luminance; a channel at or below 0 cannot be reached by scattering, so it aims
    // at a small positive share (the nearest reachable color).
    Rgb wanted{};

    for(std::size_t channel = 0; channel < 3; ++channel)
    {
        wanted[channel] = (std::max)(target[channel] / targetLuminance, 1.0e-4);
    }

    std::array<double, 3> rayleigh{};

    for(std::size_t channel = 0; channel < 3; ++channel)
    {
        rayleigh[channel] = (std::max)(double(settings.rayleighScattering[channel]), 1.0e-9);
    }

    const auto rescale = [&]
    {
        const double luminance = 0.2126 * rayleigh[0] + 0.7152 * rayleigh[1] + 0.0722 * rayleigh[2];

        for(double& value : rayleigh)
        {
            value = std::clamp(value * wantedLuminance / luminance, 1.0e-9, maximum);
        }
    };

    rescale();
    PhysicalSkySettings trial = settings;
    double bestError = std::numeric_limits<double>::max();

    for(int iteration = 0; iteration < SkyColorIterations; ++iteration)
    {
        for(std::size_t channel = 0; channel < 3; ++channel)
        {
            trial.rayleighScattering[channel] = float(rayleigh[channel]);
        }

        const Rgb radiance = ZenithSkyRadiance(trial);
        const double luminance = WorkingLuminance(radiance);

        if(!(luminance > 0.0))
        {
            break;
        }

        double error = 0.0;
        Rgb achieved{};

        for(std::size_t channel = 0; channel < 3; ++channel)
        {
            achieved[channel] = radiance[channel] / luminance;
            error = (std::max)(error, std::abs(achieved[channel] - wanted[channel]) / (std::max)(wanted[channel], 0.05));
        }

        if(error < bestError)
        {
            bestError = error;
            solution.rayleighScattering = trial.rayleighScattering;
            solution.achieved = achieved;
            solution.error = error;
        }

        solution.iterations = iteration + 1;

        if(error < SkyColorTolerance)
        {
            break;
        }

        // A channel's sky brightens roughly with its own coefficient: scale each toward the target's share (damped), then keep
        // the thickness.
        for(std::size_t channel = 0; channel < 3; ++channel)
        {
            rayleigh[channel] *= std::pow(wanted[channel] / (std::max)(achieved[channel], 1.0e-9), 0.7);
        }

        rescale();
    }

    solution.reachable = solution.error < SkyColorTolerance;
    return solution;
}

SkyAtmosphereModel::Absorber SkyAtmosphereModel::AbsorberFromOzone(const std::array<float, 3>& ozone)
{
    const double earthMaximum = double(PhysicalSkySettings::EarthOzoneAbsorption[1]);
    const double maximum = (std::max)({double(ozone[0]), double(ozone[1]), double(ozone[2])});
    Absorber absorber;

    if(!(maximum > 0.0))
    {
        absorber.color = {0.0f, 0.0f, 0.0f};
        absorber.density = 0.0f;
        return absorber;
    }

    for(std::size_t channel = 0; channel < 3; ++channel)
    {
        absorber.color[channel] = float(double(ozone[channel]) / maximum);
    }

    absorber.density = float(maximum / earthMaximum);
    return absorber;
}

std::array<float, 3> SkyAtmosphereModel::OzoneFromAbsorber(const Absorber& absorber)
{
    // Earth's color at density 1 is Earth's ozone exactly (no rounding through the color).
    const Absorber earth = AbsorberFromOzone(PhysicalSkySettings::EarthOzoneAbsorption);

    if(absorber.density == 1.0f && absorber.color == earth.color)
    {
        return PhysicalSkySettings::EarthOzoneAbsorption;
    }

    const double maximum = (std::max)({double(absorber.color[0]), double(absorber.color[1]), double(absorber.color[2])});
    std::array<float, 3> ozone{0.0f, 0.0f, 0.0f};

    if(!(maximum > 0.0) || !(absorber.density > 0.0f))
    {
        return ozone;
    }

    const double scale = double(absorber.density) * double(PhysicalSkySettings::EarthOzoneAbsorption[1]) / maximum;

    for(std::size_t channel = 0; channel < 3; ++channel)
    {
        ozone[channel] = float(std::clamp(double(absorber.color[channel]) * scale, 0.0,
            double(PhysicalSkySettings::MaximumCoefficientPerMeter)));
    }

    return ozone;
}
