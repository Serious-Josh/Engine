#pragma once

// Atmosphere and weather S-20 (AT7): the built-in Weather Profile library. assets/Weather/Profiles.json holds the multi-layer
// profiles; every cloud preset (assets/Sky/CloudPresets.json) is also a single-layer pinned profile of its own name, so the presets
// are not duplicated. A scene's own profiles (its Weather block) come first when a name is looked up.

#include "Scene/WeatherSettings.h"

#include <filesystem>
#include <string>
#include <vector>

namespace Weather
{
    struct ProfileLibrary
    {
        std::vector<WeatherProfile> profiles;

        const WeatherProfile* Find(const std::string& name) const;
        std::vector<std::string> Names() const;
    };

    // Reads <assetsDirectory>/Weather/Profiles.json and <assetsDirectory>/Sky/CloudPresets.json. False with `error` when either is
    // missing or invalid (the library is then empty).
    bool LoadProfileLibrary(const std::filesystem::path& assetsDirectory, ProfileLibrary& library, std::string* error = nullptr);

    // The profile a name resolves to: the scene's own first, then the library's; null when neither has it.
    const WeatherProfile* ResolveProfile(const WeatherSettings& settings, const ProfileLibrary* library, const std::string& name);

    // Copies every built-in profile the settings name (pinned, volumes, steering) into the settings' own profiles, so the block needs
    // no library (a cooked game ships without development assets). False with `error` when a name resolves nowhere.
    bool EmbedBuiltinProfiles(WeatherSettings& settings, const ProfileLibrary& library, std::string* error = nullptr);
}
