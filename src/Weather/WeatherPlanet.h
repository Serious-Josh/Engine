#pragma once

// Atmosphere and weather S-20 (DESIGN.md §4.4, AT4/AT5): the planet the weather runs on. Earth's relief and monthly sea-surface
// temperature climatology come from assets/Weather/Planet/Earth.planet when it exists (converted from NOAA ETOPO 2022 and OISST v2 by
// build/atmosphere/tools/make_planet.py); otherwise a deterministic procedural stand-in with the same queries is used (idealised
// continents and mountains, sea temperature by latitude and season).
//
// Earth.planet (little endian): "EWPLANET", u32 version 1, u32 relief width, u32 relief height, int16 relief metres [height][width]
// (row 0 at 90 N, column 0 at 180 W, cell centres), u32 SST width, u32 SST height, u16 SST centi-kelvin [12][height][width] (same
// orientation; 0 = no sea data, land).

#include "Weather/WeatherColumn.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace Weather
{
    // A5 packaged runtime: the weather's data files by their path under the assets directory ("Weather/Planet/Earth.planet"); nullopt
    // when absent. The Editor reads the assets directory (DirectoryFiles); a packaged game reads its archive.
    using FileReader = std::function<std::optional<std::string>(const std::string& relativePath)>;
    FileReader DirectoryFiles(std::filesystem::path assetsDirectory);

    class Planet
    {
    public:
        // The data file if present and valid, else the stand-in; `note` says which (and why a file was refused).
        static std::shared_ptr<const Planet> Load(const std::filesystem::path& assetsDirectory, std::string* note = nullptr);
        static std::shared_ptr<const Planet> Load(const FileReader& files, std::string* note = nullptr);
        static std::shared_ptr<const Planet> Procedural();

        bool IsProcedural() const
        {
            return m_procedural;
        }

        const std::string& Source() const
        {
            return m_source;
        }

        // Surface height (m above sea level; negative: sea depth) at a latitude and longitude (degrees).
        double Elevation(double latitudeDegrees, double longitudeDegrees) const;
        // Monthly-mean sea temperature (K) interpolated in time (month 1-12, fractional: 1.5 = mid January to mid February, cyclic).
        double SeaTemperature(double latitudeDegrees, double longitudeDegrees, double month) const;
        // The surface there (kind, albedo, roughness, soil capacity, elevation; the sea's temperature for the month).
        Surface SurfaceAt(double latitudeDegrees, double longitudeDegrees, double month) const;
        // Climatological near-surface air temperature (K) at sea level for a latitude and month (the tiers' starting state).
        double AirTemperature(double latitudeDegrees, double longitudeDegrees, double month) const;

    private:
        double ReliefSample(double latitudeDegrees, double longitudeDegrees) const;
        double ProceduralElevation(double latitudeDegrees, double longitudeDegrees) const;
        double ProceduralVegetation(double latitudeDegrees, double longitudeDegrees) const;

        bool m_procedural = true;
        std::string m_source;
        int m_reliefWidth = 0;
        int m_reliefHeight = 0;
        std::vector<std::int16_t> m_relief;
        int m_seaWidth = 0;
        int m_seaHeight = 0;
        std::vector<std::uint16_t> m_sea;
    };

    // Day of the year (1-365) and fractional month (1-12.99) of a calendar date.
    int DayOfYear(int month, int day);
    double FractionalMonth(int month, int day);
    // The sun for a latitude, a day of the year and a local solar hour: cosine of the zenith angle and the top-of-atmosphere
    // irradiance on a horizontal surface (W/m^2). Daily: the day's mean instead (cosZenith the insolation-weighted mean).
    Sunlight SunAt(double latitudeDegrees, double dayOfYear, double solarHour);
    Sunlight DailyMeanSun(double latitudeDegrees, double dayOfYear);

    // A climatological column (no wind): sea-level temperature `seaLevelTemperatureK` falling 6.5 K/km to a tropopause at 16 km over
    // the equator and 9 km over the poles, isothermal above; relative humidity 75% at the ground falling to 25% at a quarter of the
    // surface pressure (times `humidityScale`), stratospheric vapour 5 mg/kg. The surface pressure follows the elevation.
    void ClimatologicalColumn(const VerticalGrid& vertical, double seaLevelTemperatureK, double latitudeDegrees, double humidityScale,
        double elevationMeters, Column& column);
}
