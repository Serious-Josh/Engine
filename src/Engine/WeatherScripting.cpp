#include "Engine/WeatherScripting.h"

#include "Core/Log.h"

#include <cmath>
#include <string>
#include <utility>

Scripting::WeatherReading WeatherScriptService::Reading(const Weather::Sample& sample)
{
    const Weather::GroundSample& ground = sample.ground;
    Scripting::WeatherReading reading;
    reading.temperatureC = ground.temperatureK - 273.15f;
    reading.relativeHumidity = ground.relativeHumidity;
    reading.pressureHpa = ground.pressurePa / 100.0f;
    reading.rainMmPerHour = ground.rainMmPerHour;
    reading.snowMmPerHour = ground.snowMmPerHour;
    reading.wind[0] = ground.windX;
    reading.wind[1] = 0.0f;
    reading.wind[2] = ground.windZ;
    reading.gustMetersPerSecond = ground.gustMetersPerSecond;
    reading.cloudCover = ground.totalCover;
    // Koschmieder: visibility = 3.912 / extinction (2% contrast).
    reading.fogVisibilityMeters = ground.fogExtinctionPerMeter > 0.0f ? 3.912f / ground.fogExtinctionPerMeter : 0.0f;
    reading.wetness = ground.wetness;
    reading.snowCover = ground.snowCover;
    reading.lightning = ground.lightning;
    reading.capeJoulesPerKilogram = ground.capeJoulesPerKilogram;
    reading.boundaryLayerHeightMeters = ground.boundaryLayerHeightMeters;
    return reading;
}

bool WeatherScriptService::Sample(const float (&position)[3], Scripting::WeatherReading& reading) const
{
    if(!m_weather.Active() || !m_weather.NewestState())
    {
        return false;
    }

    reading = Reading(m_weather.At(double(position[0]), double(position[2])));
    return true;
}

bool WeatherScriptService::TransitionTo(std::string_view profile, float seconds)
{
    std::string error;

    if(!m_weather.Transition(std::string(profile), double(seconds), &error))
    {
        Log::Warning("Weather.TransitionTo: " + error);
        return false;
    }

    return true;
}

bool WeatherScriptService::SetTimeScale(float scale)
{
    std::string error;

    if(!m_weather.Active() || !m_weather.SetTimeScale(scale, &error))
    {
        Log::Warning("Weather.SetTimeScale: " + (error.empty() ? std::string("the scene has no weather.") : error));
        return false;
    }

    return true;
}

float WeatherScriptService::GetTimeScale() const
{
    return m_weather.TimeScale();
}

double WeatherScriptService::GetTimeSeconds() const
{
    return m_weather.TimeSeconds();
}

namespace
{
    bool Report(const char* command, bool succeeded, const std::string& error)
    {
        if(!succeeded)
        {
            Log::Warning(std::string("Weather.") + command + ": " + (error.empty() ? std::string("the scene has no weather.") : error));
        }

        return succeeded;
    }
}

bool WeatherScriptService::SwitchMode(bool simulated, std::string_view profile, float seconds)
{
    std::string error;
    const bool switched = m_weather.SwitchMode(simulated ? WeatherMode::Simulated : WeatherMode::Pinned, std::string(profile),
        double(seconds), &error);
    return Report(simulated ? "Simulate" : "Pin", switched, error);
}

bool WeatherScriptService::SetClimate(float seaSurfaceAnomalyK, float temperatureOffsetK, float humidityScale)
{
    WeatherClimate climate;
    climate.seaSurfaceAnomalyK = seaSurfaceAnomalyK;
    climate.temperatureOffsetK = temperatureOffsetK;
    climate.humidityScale = humidityScale;
    std::string error;
    return Report("SetClimate", m_weather.SetClimate(climate, &error), error);
}

bool WeatherScriptService::Steer(const Scripting::WeatherSteerRequest& request)
{
    WeatherSteering steering;
    steering.name = request.name;
    steering.profile = request.profile;
    steering.centerMeters = {double(request.center[0]), double(request.center[2])};
    steering.radiusMeters = request.radiusMeters;
    // The script's hours count from now.
    const double now = m_weather.TimeSeconds() / 3600.0;
    steering.startHours = now + double(request.startHours);
    steering.peakHours = now + double(request.peakHours);
    steering.endHours = now + double(request.endHours);
    steering.strength = request.strength;
    std::string error;
    return Report("Steer", m_weather.StartSteering(steering, &error), error);
}

bool WeatherScriptService::StopSteering(std::string_view name)
{
    return Report("StopSteering", m_weather.StopSteering(std::string(name)), std::string());
}

bool WeatherScriptService::SetVolume(const Scripting::WeatherVolumeRequest& request)
{
    WeatherVolume volume;
    volume.name = request.name;
    volume.kind = request.force ? WeatherVolumeKind::Force : WeatherVolumeKind::Nudge;
    volume.shape = WeatherVolumeShape::Box;
    volume.centerMeters = {double(request.center[0]), double(request.center[1]), double(request.center[2])};
    volume.halfExtentsMeters = {request.halfExtents[0], request.halfExtents[1], request.halfExtents[2]};
    volume.falloffMeters = request.falloffMeters;
    volume.strength = request.strength;
    volume.profile = request.profile;
    volume.heatWattsPerSquareMeter = request.heatWattsPerSquareMeter;
    volume.moistureMillimetersPerDay = request.moistureMillimetersPerDay;
    volume.liftMetersPerSecond = request.liftMetersPerSecond;
    std::string error;
    return Report(request.force ? "SetForceVolume" : "SetNudgeVolume", m_weather.SetVolume(volume, &error), error);
}

bool WeatherScriptService::RemoveVolume(std::string_view name)
{
    return Report("RemoveVolume", m_weather.RemoveVolume(std::string(name)), std::string());
}

bool WeatherScriptService::Skip(float hours)
{
    std::string error;
    return Report("Skip", m_weather.Skip(double(hours) * 3600.0, &error), error);
}

bool WeatherScriptService::Pause()
{
    if(!m_weather.Active())
    {
        return Report("Pause", false, std::string());
    }

    if(!m_pausedScale)
    {
        m_pausedScale = m_weather.TimeScale();
    }

    return m_weather.SetTimeScale(0.0f);
}

bool WeatherScriptService::Resume()
{
    if(!m_weather.Active() || !m_pausedScale)
    {
        return false;
    }

    const float scale = *std::exchange(m_pausedScale, std::nullopt);
    return m_weather.SetTimeScale(scale);
}
