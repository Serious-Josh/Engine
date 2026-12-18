#pragma once

// Atmosphere and weather S-20 (build/atmosphere/DESIGN.md §7, AT7/AT13): a World's Weather block. It decides where the clouds
// come from:
//   Pinned     a Weather Profile's fixed layer stack (or, with no profile named, the scene's own sky layers, physicalSky.cloudLayers:
//              exactly how every scene rendered before the weather system), changed only by scripted transitions;
//   Simulated  the nested atmosphere simulation (Global -> Regional -> Local) for the World's place on the planet and its date.
// In both modes Force volumes override the Weather Field's output in their region, and in Simulated mode steering profiles,
// Nudge volumes and the climate inputs act on the physics. There are no cloud-layer objects in scenes and no random preset tables.
//
// Stored per World (SceneDocument::weather; a Local Level inside a valid World uses its World's block and cannot override it, a
// standalone Local Level its own). Scene JSON from schema 37 ("weather"), cooked from payload 43. A scene without the block is
// Pinned to its own layers. Like the other environment settings, invalid values are refused, never clamped
// (ValidateWeatherSettings).

#include "Scene/PhysicalSkySettings.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

enum class WeatherMode : std::uint8_t
{
    Pinned,
    Simulated
};

// AT4: Earth now; custom planets later in the same data format.
enum class WeatherPlanet : std::uint8_t
{
    Earth
};

// AT5: the sea's temperature, the monthly climatology (Prescribed) or a slab ocean relaxed toward it (Slab).
enum class WeatherOcean : std::uint8_t
{
    Prescribed,
    Slab
};

enum class WeatherVolumeShape : std::uint8_t
{
    Box,
    Sphere
};

// Force: overrides the Weather Field's output (the clouds drawn, and WeatherAt's cloud and rain values) inside the volume, blended over
// its falloff. Nudge: a physical source acting on the simulation's air and surface (Simulated mode only).
enum class WeatherVolumeKind : std::uint8_t
{
    Force,
    Nudge
};

// A Nudge volume's surface override (Unchanged keeps the planet's surface).
enum class WeatherSurfaceType : std::uint8_t
{
    Unchanged,
    Sea,
    Land,
    Forest,
    Urban,
    Ice
};

// A Weather Profile's atmospheric targets: what a steering profile pushes the simulated air toward. Every target is optional.
struct WeatherTargets
{
    // 2 m air temperature (degrees C) and relative humidity (0-1).
    std::optional<float> surfaceTemperatureC;
    std::optional<float> surfaceRelativeHumidity;
    // Mean relative humidity of the mid troposphere (700-500 hPa) and of the upper troposphere (400-250 hPa), 0-1.
    std::optional<float> midRelativeHumidity;
    std::optional<float> upperRelativeHumidity;
    // A capping inversion: its base above the ground (metres) and the temperature step across it (K).
    std::optional<float> inversionHeightMeters;
    std::optional<float> inversionStrengthK;
    // The boundary layer's wind: speed and the direction it blows from (meteorological degrees, 0 = from the north).
    std::optional<float> windSpeedMetersPerSecond;
    std::optional<float> windFromDegrees;
    // Surface pressure against the climate (hPa): negative for a low, positive for a high.
    std::optional<float> pressureAnomalyHpa;
    // The 0-6 km lapse rate (K/km): 9.8 dry-adiabatic and unstable, 6.5 standard, below 5 stable.
    std::optional<float> lapseRateKPerKm;
    // ns-front (2026-12-18): large-scale ascent (cm/s at its peak, near 600 hPa): a warm front's slow lift through the troposphere.
    // It brings the moisture below up into the cloud, so saturated layers condense and rain (the front's nimbostratus); the warm
    // advection that drives it balances its cooling, so temperature is left to the physics. Warm fronts lift 5-20 cm/s; scaled by the
    // steering's strength.
    std::optional<float> ascentCentimetersPerSecond;

    bool operator==(const WeatherTargets&) const = default;
};

// AT7: one asset type with two optional parts. Its targets are used for steering; its layer stack when pinned or forced. Built-in
// profiles live in assets/Weather/Profiles.json (today's cloud presets migrated there); scenes can add their own in the Weather
// block. A profile names no other profile.
struct WeatherProfile
{
    static constexpr std::size_t MaximumNameLength = 64;

    std::string name;
    std::optional<WeatherTargets> targets;
    // Bottom to top, at most PhysicalSkySettings::MaximumCloudLayers, validated as a sky's layers. An empty stack is a clear sky.
    std::optional<std::vector<CloudLayerSettings>> layers;

    bool operator==(const WeatherProfile&) const = default;
};

// A Force or Nudge volume (§7), in world coordinates. A box has half extents and a yaw; a sphere's radius is halfExtentsMeters[0].
// The volume's weight is 1 inside (times strength) and falls to 0 over falloffMeters outside it (smoothstep). Volumes apply in
// priority order, the highest last (it wins where they overlap).
struct WeatherVolume
{
    static constexpr float MaximumExtentMeters = 1.0e7f;
    static constexpr double MaximumCenterMeters = 1.0e8;
    static constexpr float MaximumHeatWattsPerSquareMeter = 5000.0f;
    static constexpr float MaximumMoistureMillimetersPerDay = 500.0f;
    static constexpr float MaximumLiftMetersPerSecond = 10.0f;
    static constexpr float MaximumRoughnessMeters = 10.0f;
    static constexpr int MaximumPriority = 1000;

    std::string name = "Weather Volume";
    bool enabled = true;
    WeatherVolumeKind kind = WeatherVolumeKind::Force;
    WeatherVolumeShape shape = WeatherVolumeShape::Box;
    std::array<double, 3> centerMeters{0.0, 0.0, 0.0};
    std::array<float, 3> halfExtentsMeters{5000.0f, 5000.0f, 5000.0f};
    float yawDegrees = 0.0f;
    float falloffMeters = 2000.0f;
    int priority = 0;
    // 0-1: the weight inside the volume.
    float strength = 1.0f;

    // Force: the profile whose layer stack replaces the field here (its slots; slots it has no layer for clear). Empty: a clear sky.
    std::string profile;

    // Nudge: surface heat flux (W/m^2, positive heats the air), moisture flux (mm of water per day, positive moistens), forced lift
    // through the boundary layer (m/s), and surface overrides (type; roughness length in metres, 0 keeps the planet's).
    float heatWattsPerSquareMeter = 0.0f;
    float moistureMillimetersPerDay = 0.0f;
    float liftMetersPerSecond = 0.0f;
    WeatherSurfaceType surface = WeatherSurfaceType::Unchanged;
    float roughnessMeters = 0.0f;

    bool operator==(const WeatherVolume&) const = default;
};

// A steering profile in use (§7): the simulation is nudged toward the profile's targets around a place, ramping in from startHours to
// peakHours, held to endHours and released after it (hours of weather time since the session's start). strength 1 relaxes the air
// toward the targets with a one-hour time scale at the peak; 0.1 with ten hours.
struct WeatherSteering
{
    static constexpr double MaximumHours = 24.0 * 3650.0;

    std::string name = "Steering";
    bool enabled = true;
    std::string profile;
    std::array<double, 2> centerMeters{0.0, 0.0};
    float radiusMeters = 50000.0f;
    double startHours = 0.0;
    double peakHours = 1.0;
    double endHours = 24.0;
    float strength = 0.5f;

    bool operator==(const WeatherSteering&) const = default;
};

// Climate inputs (§7): offsets on the planet's climate.
struct WeatherClimate
{
    // Added to the sea-surface temperature everywhere (K).
    float seaSurfaceAnomalyK = 0.0f;
    // Added to the air's temperature at the start and to the climatology the tiers relax toward (K).
    float temperatureOffsetK = 0.0f;
    // Scales the starting humidity and the surface evaporation (1: Earth).
    float humidityScale = 1.0f;

    bool operator==(const WeatherClimate&) const = default;
};

struct WeatherSettings
{
    static constexpr float MaximumTimeScale = 100000.0f;
    static constexpr std::size_t MaximumProfiles = 64;
    static constexpr std::size_t MaximumVolumes = 256;
    static constexpr std::size_t MaximumSteering = 64;
    static constexpr float MaximumTransitionSeconds = 86400.0f;

    WeatherMode mode = WeatherMode::Pinned;
    // Pinned: the profile drawn (a scene profile, else a built-in one); empty: the scene's own sky layers.
    std::string pinnedProfile;

    // The World's place: the planet, latitude (-89 to 89) and longitude (-180 to 180) of the World's origin, the direction of
    // geographic north in the World (degrees from world +z toward +x), and the date that sets the season (month 1-12, day 1-31).
    WeatherPlanet planet = WeatherPlanet::Earth;
    double latitudeDegrees = 47.0;
    double longitudeDegrees = 8.0;
    float northDegrees = 0.0f;
    int month = 6;
    int day = 21;
    // The local solar time (hours) the weather starts at; the game drives the sun, this only places the session's first hour on the
    // planet's clock (the Global and Regional tiers' daily cycle).
    float startHour = 9.0f;

    // AT6: the same seed gives the same weather.
    std::uint64_t seed = 1;
    // AT12: weather time = game time x timeScale (0 pauses).
    float timeScale = 1.0f;
    WeatherOcean ocean = WeatherOcean::Prescribed;
    WeatherClimate climate;

    std::vector<WeatherProfile> profiles;
    std::vector<WeatherVolume> volumes;
    std::vector<WeatherSteering> steering;

    bool operator==(const WeatherSettings&) const = default;
};

// The days in a month of a non-leap year (the weather's calendar has no leap years).
inline int WeatherDaysInMonth(int month)
{
    constexpr int days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return month >= 1 && month <= 12 ? days[month - 1] : 0;
}

// Day of the year, 0-364, of a valid month and day.
inline int WeatherDayOfYear(int month, int day)
{
    int dayOfYear = day - 1;

    for(int earlier = 1; earlier < month; ++earlier)
    {
        dayOfYear += WeatherDaysInMonth(earlier);
    }

    return dayOfYear;
}

// Every value finite and inside its range, every enum known, profile names unique and present. Invalid values are refused, never
// clamped. With `builtinProfileNames`, every profile a pinned choice, volume or steering entry names must exist (a scene profile or a
// built-in one); without it (loading a document, which reads no asset files) the names are not resolved, and a name that resolves to
// nothing at run time draws a clear sky and logs it.
bool ValidateWeatherProfile(const WeatherProfile& profile, std::string* error = nullptr);
bool ValidateWeatherSettings(const WeatherSettings& settings, std::string* error = nullptr,
    const std::vector<std::string>* builtinProfileNames = nullptr);
