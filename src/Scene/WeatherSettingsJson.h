#pragma once

#include "Scene/WeatherSettings.h"

#include <nlohmann/json.hpp>

#include <functional>
#include <string>
#include <string_view>
#include <vector>

// Atmosphere and weather S-20: the JSON form of a World's Weather block (scene "weather", schema 37) and of Weather Profiles (the same
// form in assets/Weather/Profiles.json and in a scene's "profiles"). Cloud layers use exactly the scene's sky "clouds" entry form.
// Readers refuse unknown fields, wrong types and invalid values (std::runtime_error); missing fields keep their defaults. The cooked
// payload (V43) stores the block as this JSON text, read back with the same reader.
namespace WeatherJson
{
    nlohmann::json Write(const WeatherSettings& settings);
    WeatherSettings Read(const nlohmann::json& block);

    // A library's cloud layers may start from a cloud preset: the preset's layer for a name, or null.
    using PresetBase = std::function<const CloudLayerSettings*(const std::string& name)>;

    nlohmann::json WriteProfile(const WeatherProfile& profile);
    WeatherProfile ReadProfile(const nlohmann::json& entry);
    WeatherProfile ReadProfile(const nlohmann::json& entry, const PresetBase& presetBase);

    nlohmann::json WriteLayer(const CloudLayerSettings& layer);
    CloudLayerSettings ReadLayer(const nlohmann::json& entry);
    // Missing values keep `base`'s.
    CloudLayerSettings ReadLayer(const nlohmann::json& entry, const CloudLayerSettings& base);

    // The block as compact text, and back (false with `error` on any refusal).
    std::string WriteText(const WeatherSettings& settings);
    bool ReadText(std::string_view text, WeatherSettings& settings, std::string* error = nullptr);

    // A profile library document: {"format": "EngineWeatherProfiles", "version": 1, "profiles": [...]}. With `presetBase`, a layer
    // whose "preset" names a cloud preset starts from that preset's values.
    bool ReadLibrary(std::string_view text, std::vector<WeatherProfile>& profiles, std::string* error = nullptr,
        const PresetBase& presetBase = {});
}
