#include "Weather/WeatherPlanet.h"

#include "Weather/WeatherThermo.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <sstream>

namespace Weather
{
    namespace
    {
        constexpr double Pi = 3.14159265358979323846;
        constexpr double Degrees = Pi / 180.0;

        std::uint32_t Hash(std::int32_t x, std::int32_t y, std::int32_t z, std::uint32_t seed)
        {
            std::uint32_t h = seed * 0x9E3779B1u;
            h ^= std::uint32_t(x) * 0x85EBCA77u;
            h = (h << 13) | (h >> 19);
            h ^= std::uint32_t(y) * 0xC2B2AE3Du;
            h = (h << 13) | (h >> 19);
            h ^= std::uint32_t(z) * 0x27D4EB2Fu;
            h ^= h >> 15;
            h *= 0x2C1B3C6Du;
            h ^= h >> 12;
            h *= 0x297A2D39u;
            h ^= h >> 15;
            return h;
        }

        // Smooth 3D value noise in [-1, 1].
        double ValueNoise(double x, double y, double z, std::uint32_t seed)
        {
            const double fx = std::floor(x);
            const double fy = std::floor(y);
            const double fz = std::floor(z);
            const std::int32_t ix = std::int32_t(fx);
            const std::int32_t iy = std::int32_t(fy);
            const std::int32_t iz = std::int32_t(fz);
            const auto fade = [](double t)
            {
                return t * t * t * (t * (t * 6.0 - 15.0) + 10.0);
            };
            const double tx = fade(x - fx);
            const double ty = fade(y - fy);
            const double tz = fade(z - fz);
            double corners[8];

            for(int c = 0; c < 8; ++c)
            {
                const std::uint32_t h = Hash(ix + (c & 1), iy + ((c >> 1) & 1), iz + ((c >> 2) & 1), seed);
                corners[c] = double(h) / 2147483647.5 - 1.0;
            }

            const auto lerp = [](double a, double b, double t)
            {
                return a + (b - a) * t;
            };
            const double x00 = lerp(corners[0], corners[1], tx);
            const double x10 = lerp(corners[2], corners[3], tx);
            const double x01 = lerp(corners[4], corners[5], tx);
            const double x11 = lerp(corners[6], corners[7], tx);
            return lerp(lerp(x00, x10, ty), lerp(x01, x11, ty), tz);
        }

        double Fractal(double x, double y, double z, int octaves, std::uint32_t seed, bool ridged)
        {
            double sum = 0.0;
            double amplitude = 0.5;
            double frequency = 1.0;
            double norm = 0.0;

            for(int octave = 0; octave < octaves; ++octave)
            {
                double value = ValueNoise(x * frequency, y * frequency, z * frequency, seed + std::uint32_t(octave) * 101u);

                if(ridged)
                {
                    value = 1.0 - std::abs(value);
                    value = value * value;
                }

                sum += amplitude * value;
                norm += amplitude;
                amplitude *= 0.5;
                frequency *= 2.03;
            }

            return sum / norm;
        }

        void UnitVector(double latitudeDegrees, double longitudeDegrees, double& x, double& y, double& z)
        {
            const double latitude = latitudeDegrees * Degrees;
            const double longitude = longitudeDegrees * Degrees;
            x = std::cos(latitude) * std::cos(longitude);
            y = std::cos(latitude) * std::sin(longitude);
            z = std::sin(latitude);
        }

        template<typename T>
        bool ReadValue(std::istream& stream, T& value)
        {
            return bool(stream.read(reinterpret_cast<char*>(&value), sizeof(T)));
        }
    }

    std::shared_ptr<const Planet> Planet::Procedural()
    {
        auto planet = std::make_shared<Planet>();
        planet->m_procedural = true;
        planet->m_source = "procedural Earth stand-in (no assets/Weather/Planet/Earth.planet)";
        return planet;
    }

    FileReader DirectoryFiles(std::filesystem::path assetsDirectory)
    {
        return [directory = std::move(assetsDirectory)](const std::string& relativePath) -> std::optional<std::string>
        {
            std::ifstream stream(directory / std::filesystem::u8path(relativePath), std::ios::binary);

            if(!stream)
            {
                return std::nullopt;
            }

            std::ostringstream bytes;
            bytes << stream.rdbuf();
            return bytes.str();
        };
    }

    std::shared_ptr<const Planet> Planet::Load(const std::filesystem::path& assetsDirectory, std::string* note)
    {
        return Load(DirectoryFiles(assetsDirectory), note);
    }

    std::shared_ptr<const Planet> Planet::Load(const FileReader& files, std::string* note)
    {
        const std::string path = "Weather/Planet/Earth.planet";
        const std::optional<std::string> bytes = files ? files(path) : std::nullopt;

        if(!bytes)
        {
            if(note != nullptr)
            {
                *note = "Weather planet: " + path + " not found, using the procedural Earth stand-in.";
            }

            return Procedural();
        }

        auto planet = std::make_shared<Planet>();
        std::istringstream stream(*bytes, std::ios::binary);
        char magic[8] = {};
        std::uint32_t version = 0;
        std::uint32_t reliefWidth = 0;
        std::uint32_t reliefHeight = 0;
        bool valid = stream.read(magic, 8) && std::memcmp(magic, "EWPLANET", 8) == 0 && ReadValue(stream, version) && version == 1 &&
            ReadValue(stream, reliefWidth) && ReadValue(stream, reliefHeight) && reliefWidth >= 2 && reliefHeight >= 2 &&
            reliefWidth <= 43200 && reliefHeight <= 21600;

        if(valid)
        {
            planet->m_reliefWidth = int(reliefWidth);
            planet->m_reliefHeight = int(reliefHeight);
            planet->m_relief.resize(std::size_t(reliefWidth) * reliefHeight);
            valid = bool(stream.read(reinterpret_cast<char*>(planet->m_relief.data()), std::streamsize(planet->m_relief.size() * 2)));
        }

        std::uint32_t seaWidth = 0;
        std::uint32_t seaHeight = 0;
        valid = valid && ReadValue(stream, seaWidth) && ReadValue(stream, seaHeight) && seaWidth >= 2 && seaHeight >= 2 &&
            seaWidth <= 4320 && seaHeight <= 2160;

        if(valid)
        {
            planet->m_seaWidth = int(seaWidth);
            planet->m_seaHeight = int(seaHeight);
            planet->m_sea.resize(std::size_t(12) * seaWidth * seaHeight);
            valid = bool(stream.read(reinterpret_cast<char*>(planet->m_sea.data()), std::streamsize(planet->m_sea.size() * 2)));
        }

        if(!valid)
        {
            if(note != nullptr)
            {
                *note = "Weather planet: " + path + " is not a valid EWPLANET v1 file, using the procedural stand-in.";
            }

            return Procedural();
        }

        planet->m_procedural = false;
        planet->m_source = path;

        if(note != nullptr)
        {
            *note = "Weather planet: " + planet->m_source + " (relief " + std::to_string(reliefWidth) + "x" + std::to_string(reliefHeight) +
                ", sea temperature " + std::to_string(seaWidth) + "x" + std::to_string(seaHeight) + ").";
        }

        return planet;
    }

    double Planet::ReliefSample(double latitudeDegrees, double longitudeDegrees) const
    {
        // Cell centres: row r at 90 - (r + 0.5) h, column c at -180 + (c + 0.5) w.
        const double row = (90.0 - latitudeDegrees) / 180.0 * double(m_reliefHeight) - 0.5;
        const double column = (longitudeDegrees + 180.0) / 360.0 * double(m_reliefWidth) - 0.5;
        const double r0 = std::floor(row);
        const double c0 = std::floor(column);
        const double tr = row - r0;
        const double tc = column - c0;

        const auto at = [&](int r, int c)
        {
            r = std::clamp(r, 0, m_reliefHeight - 1);
            c = ((c % m_reliefWidth) + m_reliefWidth) % m_reliefWidth;
            return double(m_relief[std::size_t(r) * std::size_t(m_reliefWidth) + std::size_t(c)]);
        };

        const int ri = int(r0);
        const int ci = int(c0);
        return (at(ri, ci) * (1.0 - tc) + at(ri, ci + 1) * tc) * (1.0 - tr) + (at(ri + 1, ci) * (1.0 - tc) + at(ri + 1, ci + 1) * tc) * tr;
    }

    double Planet::ProceduralElevation(double latitudeDegrees, double longitudeDegrees) const
    {
        double x = 0.0;
        double y = 0.0;
        double z = 0.0;
        UnitVector(latitudeDegrees, longitudeDegrees, x, y, z);
        // Continents (~30% land), coastal shelves, ridged mountain belts inside them, and kilometre-scale hills.
        const double continent = Fractal(x * 1.6 + 7.1, y * 1.6 - 3.3, z * 1.6 + 1.9, 7, 17u, false);
        const double land = continent - 0.08;

        if(land < 0.0)
        {
            return (std::max)(-5500.0, land * 18000.0 - 40.0);
        }

        const double ridges = Fractal(x * 6.0 + 2.0, y * 6.0, z * 6.0 - 5.0, 6, 29u, true);
        const double hills = Fractal(x * 800.0, y * 800.0, z * 800.0, 4, 41u, false);
        const double inland = std::clamp(land / 0.12, 0.0, 1.0);
        return 20.0 + land * 1500.0 + inland * (std::pow(ridges, 3.0) * 3200.0) + inland * 250.0 * (hills + 0.3);
    }

    double Planet::ProceduralVegetation(double latitudeDegrees, double longitudeDegrees) const
    {
        double x = 0.0;
        double y = 0.0;
        double z = 0.0;
        UnitVector(latitudeDegrees, longitudeDegrees, x, y, z);
        return Fractal(x * 12.0 - 1.0, y * 12.0 + 4.0, z * 12.0, 5, 53u, false);
    }

    double Planet::Elevation(double latitudeDegrees, double longitudeDegrees) const
    {
        return m_procedural ? ProceduralElevation(latitudeDegrees, longitudeDegrees) : ReliefSample(latitudeDegrees, longitudeDegrees);
    }

    double Planet::SeaTemperature(double latitudeDegrees, double longitudeDegrees, double month) const
    {
        if(m_procedural || m_sea.empty())
        {
            // The thermal equator follows the sun with ~2 months' lag.
            const double shift = 6.0 * std::sin(2.0 * Pi * (month - 5.5) / 12.0);
            const double latitude = (latitudeDegrees - shift) * Degrees;
            const double celsius = 29.0 * std::pow(std::cos(latitude), 2.0) - 2.0;
            return Thermo::Freezing + (std::max)(celsius, -1.8);
        }

        // Months are centred mid-month: interpolate between the two nearest.
        const double position = month - 1.5;
        const double m0 = std::floor(position);
        const double t = position - m0;
        const int first = ((int(m0) % 12) + 12) % 12;
        const int second = (first + 1) % 12;
        const double row = (90.0 - latitudeDegrees) / 180.0 * double(m_seaHeight) - 0.5;
        const double column = (longitudeDegrees + 180.0) / 360.0 * double(m_seaWidth) - 0.5;
        double sum = 0.0;
        double weight = 0.0;

        // Bilinear over the sea cells only (land cells hold 0).
        for(int dr = 0; dr <= 1; ++dr)
        {
            for(int dc = 0; dc <= 1; ++dc)
            {
                const int r = std::clamp(int(std::floor(row)) + dr, 0, m_seaHeight - 1);
                const int c = ((int(std::floor(column)) + dc) % m_seaWidth + m_seaWidth) % m_seaWidth;
                const double w = (dr == 0 ? 1.0 - (row - std::floor(row)) : row - std::floor(row)) *
                    (dc == 0 ? 1.0 - (column - std::floor(column)) : column - std::floor(column));
                const std::size_t cell = std::size_t(r) * std::size_t(m_seaWidth) + std::size_t(c);
                const std::uint16_t a = m_sea[std::size_t(first) * m_sea.size() / 12 + cell];
                const std::uint16_t b = m_sea[std::size_t(second) * m_sea.size() / 12 + cell];

                if(a != 0 && b != 0)
                {
                    sum += w * (double(a) * (1.0 - t) + double(b) * t) / 100.0;
                    weight += w;
                }
            }
        }

        if(weight > 0.0)
        {
            return sum / weight;
        }

        // Inland water or a coast the data marks as land: the procedural curve.
        const double latitude = latitudeDegrees * Degrees;
        return Thermo::Freezing + (std::max)(29.0 * std::pow(std::cos(latitude), 2.0) - 2.0, -1.8);
    }

    double Planet::AirTemperature(double latitudeDegrees, double longitudeDegrees, double month) const
    {
        // Zonal-mean sea-level air climatology: ~301 K at the equator, ~279 K annual at 47 degrees (290 K in July, 268 K in
        // January), the winter pole near 240 K.
        const double season = std::cos(2.0 * Pi * (month - 7.0) / 12.0) * (latitudeDegrees >= 0.0 ? 1.0 : -1.0);
        const double latitude = std::abs(latitudeDegrees) * Degrees;
        const double annual = 301.0 - 41.0 * std::pow(std::sin(latitude), 2.0);
        const double amplitude = 20.0 * std::pow(std::sin(latitude), 2.0);
        (void)longitudeDegrees;
        return annual + amplitude * season;
    }

    Surface Planet::SurfaceAt(double latitudeDegrees, double longitudeDegrees, double month) const
    {
        Surface surface;
        const double elevation = Elevation(latitudeDegrees, longitudeDegrees);
        const double seaTemperature = SeaTemperature(latitudeDegrees, longitudeDegrees, month);
        surface.seaTemperature = seaTemperature;
        surface.seaClimateTemperature = seaTemperature;

        if(elevation <= 0.0)
        {
            surface.elevation = 0.0;
            surface.kind = seaTemperature <= Thermo::Freezing - 1.7 ? SurfaceKind::Ice : SurfaceKind::Sea;
            surface.albedo = surface.kind == SurfaceKind::Ice ? 0.6 : 0.06;
            surface.roughness = surface.kind == SurfaceKind::Ice ? 1.0e-3 : 2.0e-4;
            surface.skinTemperature = (std::min)(seaTemperature, Thermo::Freezing);
            surface.deepTemperature = surface.skinTemperature;
            return surface;
        }

        surface.elevation = elevation;
        const double air = AirTemperature(latitudeDegrees, longitudeDegrees, month) - 0.0065 * elevation;
        surface.skinTemperature = air;
        surface.deepTemperature = air;
        const double absolute = std::abs(latitudeDegrees);

        if(absolute > 72.0 || elevation > 4800.0)
        {
            surface.kind = SurfaceKind::Ice;
            surface.albedo = 0.6;
            surface.roughness = 1.0e-3;
            surface.snowWater = 200.0;
            return surface;
        }

        // Subtropical deserts dry and bright; forests where the vegetation noise and the climate allow.
        const double dryness = std::exp(-std::pow((absolute - 25.0) / 9.0, 2.0));
        const double vegetation = ProceduralVegetation(latitudeDegrees, longitudeDegrees) - dryness * 0.4;
        surface.soilCapacity = 150.0;
        surface.soilMoisture = std::clamp(110.0 - dryness * 95.0, 10.0, 140.0);

        if(vegetation > 0.08 && absolute < 66.0 && elevation < 2500.0)
        {
            surface.kind = SurfaceKind::Forest;
            surface.albedo = 0.13;
            surface.roughness = 1.0;
        }
        else
        {
            surface.kind = SurfaceKind::Land;
            surface.albedo = 0.18 + 0.14 * dryness;
            surface.roughness = 0.05 + 0.002 * std::clamp(elevation / 10.0, 0.0, 100.0);
        }

        return surface;
    }

    int DayOfYear(int month, int day)
    {
        static constexpr std::array<int, 12> Start{0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
        return Start[std::size_t(std::clamp(month, 1, 12) - 1)] + std::clamp(day, 1, 31);
    }

    double FractionalMonth(int month, int day)
    {
        static constexpr std::array<int, 12> Days{31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        const int clamped = std::clamp(month, 1, 12);
        return double(clamped) + (double(std::clamp(day, 1, 31)) - 1.0) / double(Days[std::size_t(clamped - 1)]);
    }

    Sunlight SunAt(double latitudeDegrees, double dayOfYear, double solarHour)
    {
        const double declination = 0.409 * std::sin(2.0 * Pi * (dayOfYear - 81.0) / 365.0);
        const double hourAngle = (solarHour - 12.0) / 24.0 * 2.0 * Pi;
        const double latitude = latitudeDegrees * Degrees;
        const double cosine = std::sin(latitude) * std::sin(declination) + std::cos(latitude) * std::cos(declination) * std::cos(hourAngle);
        Sunlight sun;
        sun.cosZenith = (std::max)(cosine, 0.0);
        sun.irradiance = Thermo::SolarConstant * sun.cosZenith;
        return sun;
    }

    Sunlight DailyMeanSun(double latitudeDegrees, double dayOfYear)
    {
        const double declination = 0.409 * std::sin(2.0 * Pi * (dayOfYear - 81.0) / 365.0);
        const double latitude = std::clamp(latitudeDegrees, -89.9, 89.9) * Degrees;
        const double product = -std::tan(latitude) * std::tan(declination);
        const double sunset = product >= 1.0 ? 0.0 : product <= -1.0 ? Pi : std::acos(product);
        const double mean = (sunset * std::sin(latitude) * std::sin(declination) + std::cos(latitude) * std::cos(declination) *
            std::sin(sunset)) / Pi;
        Sunlight sun;
        sun.irradiance = (std::max)(Thermo::SolarConstant * mean, 0.0);
        // The path length a daytime-mean sun sees: the insolation-weighted mean cosine (mean / daylight fraction).
        sun.cosZenith = sunset > 0.0 ? std::clamp(mean * Pi / sunset, 0.05, 1.0) : 0.0;
        return sun;
    }

    void ClimatologicalColumn(const VerticalGrid& vertical, double seaLevelTemperatureK, double latitudeDegrees, double humidityScale,
        double elevationMeters, Column& column)
    {
        constexpr double SeaLevelPressure = 101325.0;
        constexpr double Lapse = 0.0065;
        const int levels = vertical.Levels();
        const double exponent = Thermo::Gravity / (Thermo::DryGasConstant * Lapse);
        const double cosine = std::cos(latitudeDegrees * Degrees);
        const double tropopauseHeight = 9000.0 + 7000.0 * cosine * cosine;
        const double tropopause = (std::max)(seaLevelTemperatureK - Lapse * tropopauseHeight, 190.0);
        const double surfacePressure = SeaLevelPressure * std::pow(1.0 - Lapse * elevationMeters / seaLevelTemperatureK, exponent);
        column.Resize(levels);
        column.surfacePressure = surfacePressure;

        for(int k = 0; k < levels; ++k)
        {
            const std::size_t level = std::size_t(k);
            const double sigma = 0.5 * (vertical.sigmaHalf[level] + vertical.sigmaHalf[level + 1]);
            const double pressure = vertical.topPressure + sigma * (surfacePressure - vertical.topPressure);
            const double temperature = (std::max)(seaLevelTemperatureK * std::pow(pressure / SeaLevelPressure, 1.0 / exponent), tropopause);
            const double fraction = std::clamp((pressure / surfacePressure - 0.25) / 0.75, 0.0, 1.0);
            const double humidity = std::clamp(0.75 * std::pow(fraction, 0.7) * humidityScale, 0.03, 0.95);
            column.theta[level] = Thermo::PotentialTemperature(temperature, pressure);
            column.vapor[level] = temperature <= tropopause + 0.01 ? 5.0e-6 : humidity * Thermo::SaturationMixingRatio(temperature, pressure);
            column.u[level] = 0.0;
            column.v[level] = 0.0;
        }
    }
}
