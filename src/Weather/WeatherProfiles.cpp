#include "Weather/WeatherProfiles.h"

#include "Scene/CloudPresets.h"
#include "Scene/WeatherSettingsJson.h"

#include <algorithm>
#include <fstream>
#include <sstream>

namespace Weather
{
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

        bool ReadFile(const std::filesystem::path& path, std::string& text)
        {
            std::ifstream stream(path, std::ios::binary);

            if(!stream)
            {
                return false;
            }

            std::ostringstream contents;
            contents << stream.rdbuf();
            text = contents.str();
            return true;
        }
    }

    const WeatherProfile* ProfileLibrary::Find(const std::string& name) const
    {
        const auto found = std::find_if(profiles.begin(), profiles.end(), [&](const WeatherProfile& profile)
        {
            return profile.name == name;
        });

        return found == profiles.end() ? nullptr : &*found;
    }

    std::vector<std::string> ProfileLibrary::Names() const
    {
        std::vector<std::string> names;
        names.reserve(profiles.size());

        for(const WeatherProfile& profile : profiles)
        {
            names.push_back(profile.name);
        }

        return names;
    }

    bool LoadProfileLibrary(const std::filesystem::path& assetsDirectory, ProfileLibrary& library, std::string* error)
    {
        library.profiles.clear();
        std::string presetError;
        const std::vector<CloudPreset> presets = CloudPresets::Load(assetsDirectory / "Sky" / "CloudPresets.json", &presetError);

        if(presets.empty())
        {
            return Fail(error, "The cloud presets could not be read: " + presetError);
        }

        std::string text;
        const std::filesystem::path profilesPath = assetsDirectory / "Weather" / "Profiles.json";

        if(!ReadFile(profilesPath, text))
        {
            return Fail(error, "The weather profile library " + profilesPath.generic_string() + " could not be read.");
        }

        // A library layer naming a preset starts from the preset's values (the preset label kept).
        std::vector<CloudLayerSettings> presetLayers;
        presetLayers.reserve(presets.size());

        for(const CloudPreset& preset : presets)
        {
            CloudLayerSettings layer = preset.layer;
            layer.preset = preset.name;
            presetLayers.push_back(layer);
        }

        const WeatherJson::PresetBase presetBase = [&](const std::string& name) -> const CloudLayerSettings*
        {
            const auto found = std::find_if(presetLayers.begin(), presetLayers.end(), [&](const CloudLayerSettings& layer)
            {
                return layer.preset == name;
            });

            return found == presetLayers.end() ? nullptr : &*found;
        };

        std::vector<WeatherProfile> profiles;
        std::string libraryError;

        if(!WeatherJson::ReadLibrary(text, profiles, &libraryError, presetBase))
        {
            return Fail(error, "The weather profile library is invalid: " + libraryError);
        }

        // Every preset is also a single-layer profile, unless the library already has a profile of that name.
        for(const CloudLayerSettings& layer : presetLayers)
        {
            const bool taken = std::any_of(profiles.begin(), profiles.end(), [&](const WeatherProfile& profile)
            {
                return profile.name == layer.preset;
            });

            if(!taken)
            {
                WeatherProfile profile;
                profile.name = layer.preset;
                profile.layers = std::vector<CloudLayerSettings>{layer};
                profiles.push_back(std::move(profile));
            }
        }

        for(std::size_t index = 0; index < profiles.size(); ++index)
        {
            for(std::size_t other = index + 1; other < profiles.size(); ++other)
            {
                if(profiles[index].name == profiles[other].name)
                {
                    return Fail(error, "The weather profile library names '" + profiles[index].name + "' twice.");
                }
            }
        }

        library.profiles = std::move(profiles);
        return true;
    }

    const WeatherProfile* ResolveProfile(const WeatherSettings& settings, const ProfileLibrary* library, const std::string& name)
    {
        const auto own = std::find_if(settings.profiles.begin(), settings.profiles.end(), [&](const WeatherProfile& profile)
        {
            return profile.name == name;
        });

        if(own != settings.profiles.end())
        {
            return &*own;
        }

        return library != nullptr ? library->Find(name) : nullptr;
    }

    bool EmbedBuiltinProfiles(WeatherSettings& settings, const ProfileLibrary& library, std::string* error)
    {
        std::vector<std::string> names;

        if(!settings.pinnedProfile.empty())
        {
            names.push_back(settings.pinnedProfile);
        }

        for(const WeatherVolume& volume : settings.volumes)
        {
            if(volume.kind == WeatherVolumeKind::Force && !volume.profile.empty())
            {
                names.push_back(volume.profile);
            }
        }

        for(const WeatherSteering& steering : settings.steering)
        {
            names.push_back(steering.profile);
        }

        for(const std::string& name : names)
        {
            const bool own = std::any_of(settings.profiles.begin(), settings.profiles.end(), [&](const WeatherProfile& profile)
            {
                return profile.name == name;
            });

            if(own)
            {
                continue;
            }

            const WeatherProfile* builtin = library.Find(name);

            if(builtin == nullptr)
            {
                return Fail(error, "The weather profile '" + name + "' is neither the scene's nor a built-in one.");
            }

            if(settings.profiles.size() >= WeatherSettings::MaximumProfiles)
            {
                return Fail(error, "The Weather block would hold more than " + std::to_string(WeatherSettings::MaximumProfiles) +
                    " profiles with the built-in ones it uses.");
            }

            settings.profiles.push_back(*builtin);
        }

        return true;
    }
}
