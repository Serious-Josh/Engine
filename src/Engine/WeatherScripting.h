#pragma once

#include "Scripting/ScriptHost.h"
#include "Weather/WeatherSystem.h"

#include <optional>

// Atmosphere and weather S-20: the scripts' view of the Engine's weather (namespace Weather in scripts).
class WeatherScriptService final : public Scripting::WeatherService
{
public:
    explicit WeatherScriptService(Weather::WeatherSystem& weather) :
        m_weather(weather)
    {
    }

    bool Sample(const float (&position)[3], Scripting::WeatherReading& reading) const override;
    bool TransitionTo(std::string_view profile, float seconds) override;
    bool SetTimeScale(float scale) override;
    float GetTimeScale() const override;
    double GetTimeSeconds() const override;
    bool SwitchMode(bool simulated, std::string_view profile, float seconds) override;
    bool SetClimate(float seaSurfaceAnomalyK, float temperatureOffsetK, float humidityScale) override;
    bool Steer(const Scripting::WeatherSteerRequest& request) override;
    bool StopSteering(std::string_view name) override;
    bool SetVolume(const Scripting::WeatherVolumeRequest& request) override;
    bool RemoveVolume(std::string_view name) override;
    bool Skip(float hours) override;
    bool Pause() override;
    bool Resume() override;

    // The reading of a field sample (shared with the Editor's views).
    static Scripting::WeatherReading Reading(const Weather::Sample& sample);

private:
    Weather::WeatherSystem& m_weather;
    // The time scale Pause stopped (Resume restores it).
    std::optional<float> m_pausedScale;
};
