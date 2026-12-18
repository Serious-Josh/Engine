#include "Scene/WeatherSettings.h"

#include <algorithm>
#include <set>

namespace
{
    bool Fail(std::string* error, const std::string& message)
    {
        if(error != nullptr)
        {
            *error = message;
        }

        return false;
    }

    bool Within(float value, float minimum, float maximum)
    {
        return std::isfinite(value) && value >= minimum && value <= maximum;
    }

    bool WithinDouble(double value, double minimum, double maximum)
    {
        return std::isfinite(value) && value >= minimum && value <= maximum;
    }

    bool OptionalWithin(const std::optional<float>& value, float minimum, float maximum)
    {
        return !value || Within(*value, minimum, maximum);
    }

    bool ValidName(const std::string& name)
    {
        return !name.empty() && name.size() <= WeatherProfile::MaximumNameLength;
    }

    bool ValidateTargets(const WeatherTargets& targets, std::string* error)
    {
        if(!OptionalWithin(targets.surfaceTemperatureC, -90.0f, 60.0f))
        {
            return Fail(error, "A weather profile's surface temperature target must be from -90 to 60 C.");
        }

        if(!OptionalWithin(targets.surfaceRelativeHumidity, 0.0f, 1.0f) || !OptionalWithin(targets.midRelativeHumidity, 0.0f, 1.0f) ||
            !OptionalWithin(targets.upperRelativeHumidity, 0.0f, 1.0f))
        {
            return Fail(error, "A weather profile's relative humidity targets must be from 0 to 1.");
        }

        if(!OptionalWithin(targets.inversionHeightMeters, 0.0f, 10000.0f) || !OptionalWithin(targets.inversionStrengthK, 0.0f, 30.0f))
        {
            return Fail(error, "A weather profile's inversion height must be from 0 to 10,000 m and its strength from 0 to 30 K.");
        }

        if(!OptionalWithin(targets.windSpeedMetersPerSecond, 0.0f, 100.0f) || !OptionalWithin(targets.windFromDegrees, -360.0f, 360.0f))
        {
            return Fail(error, "A weather profile's wind target must be from 0 to 100 m/s, its direction from -360 to 360 degrees.");
        }

        if(!OptionalWithin(targets.pressureAnomalyHpa, -100.0f, 100.0f) || !OptionalWithin(targets.lapseRateKPerKm, 0.0f, 12.0f))
        {
            return Fail(error, "A weather profile's pressure anomaly must be from -100 to 100 hPa and its lapse rate from 0 to 12 K/km.");
        }

        if(!OptionalWithin(targets.ascentCentimetersPerSecond, 0.0f, 50.0f))
        {
            return Fail(error, "A weather profile's ascent must be from 0 to 50 cm/s.");
        }

        return true;
    }

    bool NameResolves(const std::string& name, const WeatherSettings& settings, const std::vector<std::string>* builtinProfileNames)
    {
        if(builtinProfileNames == nullptr)
        {
            return true;
        }

        const auto sceneProfile = std::find_if(settings.profiles.begin(), settings.profiles.end(), [&](const WeatherProfile& profile)
        {
            return profile.name == name;
        });

        return sceneProfile != settings.profiles.end() ||
            std::find(builtinProfileNames->begin(), builtinProfileNames->end(), name) != builtinProfileNames->end();
    }

    bool ValidateVolume(const WeatherVolume& volume, const WeatherSettings& settings, const std::vector<std::string>* builtinProfileNames,
        std::string* error)
    {
        using V = WeatherVolume;

        if(!ValidName(volume.name))
        {
            return Fail(error, "A weather volume's name must be 1 to 64 characters.");
        }

        const bool knownKind = volume.kind == WeatherVolumeKind::Force || volume.kind == WeatherVolumeKind::Nudge;
        const bool knownShape = volume.shape == WeatherVolumeShape::Box || volume.shape == WeatherVolumeShape::Sphere;
        const bool knownSurface = static_cast<std::uint8_t>(volume.surface) <= static_cast<std::uint8_t>(WeatherSurfaceType::Ice);

        if(!knownKind || !knownShape || !knownSurface)
        {
            return Fail(error, "Weather volume '" + volume.name + "': its kind, shape and surface must be known values.");
        }

        for(const double coordinate : volume.centerMeters)
        {
            if(!WithinDouble(coordinate, -V::MaximumCenterMeters, V::MaximumCenterMeters))
            {
                return Fail(error, "Weather volume '" + volume.name + "': its centre must be within 100,000 km of the origin.");
            }
        }

        for(const float extent : volume.halfExtentsMeters)
        {
            if(!Within(extent, 1.0f, V::MaximumExtentMeters))
            {
                return Fail(error, "Weather volume '" + volume.name + "': its half extents must be from 1 m to 10,000 km.");
            }
        }

        if(!Within(volume.yawDegrees, -360.0f, 360.0f) || !Within(volume.falloffMeters, 0.0f, V::MaximumExtentMeters) ||
            !Within(volume.strength, 0.0f, 1.0f) || volume.priority < -V::MaximumPriority || volume.priority > V::MaximumPriority)
        {
            return Fail(error, "Weather volume '" + volume.name + "': its yaw must be from -360 to 360 degrees, its falloff from 0 to "
                "10,000 km, its strength from 0 to 1 and its priority from -1000 to 1000.");
        }

        if(!volume.profile.empty() && (volume.profile.size() > WeatherProfile::MaximumNameLength ||
            !NameResolves(volume.profile, settings, builtinProfileNames)))
        {
            return Fail(error, "Weather volume '" + volume.name + "': its profile '" + volume.profile + "' does not exist.");
        }

        if(!Within(volume.heatWattsPerSquareMeter, -V::MaximumHeatWattsPerSquareMeter, V::MaximumHeatWattsPerSquareMeter) ||
            !Within(volume.moistureMillimetersPerDay, -V::MaximumMoistureMillimetersPerDay, V::MaximumMoistureMillimetersPerDay) ||
            !Within(volume.liftMetersPerSecond, -V::MaximumLiftMetersPerSecond, V::MaximumLiftMetersPerSecond) ||
            !Within(volume.roughnessMeters, 0.0f, V::MaximumRoughnessMeters))
        {
            return Fail(error, "Weather volume '" + volume.name + "': its heat (-5,000 to 5,000 W/m^2), moisture (-500 to 500 mm/day), "
                "lift (-10 to 10 m/s) or roughness (0 to 10 m) is out of range.");
        }

        return true;
    }

    bool ValidateSteering(const WeatherSteering& steering, const WeatherSettings& settings,
        const std::vector<std::string>* builtinProfileNames, std::string* error)
    {
        using S = WeatherSteering;

        if(!ValidName(steering.name) || !ValidName(steering.profile))
        {
            return Fail(error, "A steering entry's name and profile must be 1 to 64 characters.");
        }

        if(!NameResolves(steering.profile, settings, builtinProfileNames))
        {
            return Fail(error, "Steering '" + steering.name + "': its profile '" + steering.profile + "' does not exist.");
        }

        if(!WithinDouble(steering.centerMeters[0], -WeatherVolume::MaximumCenterMeters, WeatherVolume::MaximumCenterMeters) ||
            !WithinDouble(steering.centerMeters[1], -WeatherVolume::MaximumCenterMeters, WeatherVolume::MaximumCenterMeters) ||
            !Within(steering.radiusMeters, 1.0f, WeatherVolume::MaximumExtentMeters))
        {
            return Fail(error, "Steering '" + steering.name + "': its centre must be within 100,000 km and its radius from 1 m to "
                "10,000 km.");
        }

        const bool ordered = steering.startHours <= steering.peakHours && steering.peakHours <= steering.endHours;

        if(!WithinDouble(steering.startHours, 0.0, S::MaximumHours) || !WithinDouble(steering.peakHours, 0.0, S::MaximumHours) ||
            !WithinDouble(steering.endHours, 0.0, S::MaximumHours) || !ordered || !Within(steering.strength, 0.0f, 1.0f))
        {
            return Fail(error, "Steering '" + steering.name + "': start, peak and end must be ordered hours from 0 to 87,600 and its "
                "strength from 0 to 1.");
        }

        return true;
    }
}

bool ValidateWeatherProfile(const WeatherProfile& profile, std::string* error)
{
    if(!ValidName(profile.name))
    {
        return Fail(error, "A weather profile's name must be 1 to 64 characters.");
    }

    if(profile.targets && !ValidateTargets(*profile.targets, error))
    {
        return false;
    }

    if(profile.layers)
    {
        // The stack validates exactly as a sky's layers (ordered by base, inside the default atmosphere; layers may overlap).
        PhysicalSkySettings sky;
        sky.cloudLayers = *profile.layers;
        std::string skyError;

        if(!ValidatePhysicalSkySettings(sky, &skyError))
        {
            return Fail(error, "Weather profile '" + profile.name + "': " + skyError);
        }
    }

    return true;
}

bool ValidateWeatherSettings(const WeatherSettings& settings, std::string* error, const std::vector<std::string>* builtinProfileNames)
{
    using W = WeatherSettings;
    const bool knownMode = settings.mode == WeatherMode::Pinned || settings.mode == WeatherMode::Simulated;
    const bool knownPlanet = settings.planet == WeatherPlanet::Earth;
    const bool knownOcean = settings.ocean == WeatherOcean::Prescribed || settings.ocean == WeatherOcean::Slab;

    if(!knownMode || !knownPlanet || !knownOcean)
    {
        return Fail(error, "The weather's mode, planet and ocean must be known values.");
    }

    if(!WithinDouble(settings.latitudeDegrees, -89.0, 89.0) || !WithinDouble(settings.longitudeDegrees, -180.0, 180.0) ||
        !Within(settings.northDegrees, -360.0f, 360.0f))
    {
        return Fail(error, "The weather's latitude must be from -89 to 89 degrees, its longitude from -180 to 180 and north from -360 "
            "to 360.");
    }

    if(settings.month < 1 || settings.month > 12 || settings.day < 1 || settings.day > WeatherDaysInMonth(settings.month) ||
        !Within(settings.startHour, 0.0f, 24.0f))
    {
        return Fail(error, "The weather's date must be a real month and day (no leap days) and its start hour from 0 to 24.");
    }

    if(!Within(settings.timeScale, 0.0f, W::MaximumTimeScale))
    {
        return Fail(error, "The weather's time scale must be from 0 to 100,000.");
    }

    if(!Within(settings.climate.seaSurfaceAnomalyK, -10.0f, 10.0f) || !Within(settings.climate.temperatureOffsetK, -20.0f, 20.0f) ||
        !Within(settings.climate.humidityScale, 0.0f, 3.0f))
    {
        return Fail(error, "The weather's climate inputs are out of range (sea anomaly -10 to 10 K, temperature offset -20 to 20 K, "
            "humidity scale 0 to 3).");
    }

    if(settings.profiles.size() > W::MaximumProfiles || settings.volumes.size() > W::MaximumVolumes ||
        settings.steering.size() > W::MaximumSteering)
    {
        return Fail(error, "The weather has at most 64 profiles, 256 volumes and 64 steering entries.");
    }

    std::set<std::string> names;

    for(const WeatherProfile& profile : settings.profiles)
    {
        if(!ValidateWeatherProfile(profile, error))
        {
            return false;
        }

        if(!names.insert(profile.name).second)
        {
            return Fail(error, "Weather profile names must be unique ('" + profile.name + "' repeats).");
        }
    }

    if(!settings.pinnedProfile.empty() && (settings.pinnedProfile.size() > WeatherProfile::MaximumNameLength ||
        !NameResolves(settings.pinnedProfile, settings, builtinProfileNames)))
    {
        return Fail(error, "The pinned weather profile '" + settings.pinnedProfile + "' does not exist.");
    }

    for(const WeatherVolume& volume : settings.volumes)
    {
        if(!ValidateVolume(volume, settings, builtinProfileNames, error))
        {
            return false;
        }
    }

    for(const WeatherSteering& steering : settings.steering)
    {
        if(!ValidateSteering(steering, settings, builtinProfileNames, error))
        {
            return false;
        }
    }

    return true;
}
