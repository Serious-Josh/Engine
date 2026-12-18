#include "Scene/WeatherSettingsJson.h"

#include <cstring>
#include <span>
#include <stdexcept>

namespace
{
    using Json = nlohmann::json;

    void Fields(const Json& object, std::initializer_list<const char*> allowed, const char* what)
    {
        if(!object.is_object())
        {
            throw std::runtime_error(std::string(what) + " must be an object.");
        }

        for(auto field = object.begin(); field != object.end(); ++field)
        {
            bool known = false;

            for(const char* name : allowed)
            {
                known = known || field.key() == name;
            }

            if(!known)
            {
                throw std::runtime_error(std::string(what) + " has an unknown field '" + field.key() + "'.");
            }
        }
    }

    float Number(const Json& value, const char* field)
    {
        if(!value.is_number())
        {
            throw std::runtime_error(std::string("Weather field '") + field + "' must be a number.");
        }

        const float result = value.get<float>();

        if(!std::isfinite(result))
        {
            throw std::runtime_error(std::string("Weather field '") + field + "' must be finite.");
        }

        return result;
    }

    double Double(const Json& value, const char* field)
    {
        if(!value.is_number() || !std::isfinite(value.get<double>()))
        {
            throw std::runtime_error(std::string("Weather field '") + field + "' must be a finite number.");
        }

        return value.get<double>();
    }

    void ReadFloat(const Json& object, const char* field, float& target)
    {
        if(object.contains(field))
        {
            target = Number(object.at(field), field);
        }
    }

    void ReadDouble(const Json& object, const char* field, double& target)
    {
        if(object.contains(field))
        {
            target = Double(object.at(field), field);
        }
    }

    void ReadOptional(const Json& object, const char* field, std::optional<float>& target)
    {
        if(object.contains(field))
        {
            target = Number(object.at(field), field);
        }
    }

    void ReadBool(const Json& object, const char* field, bool& target)
    {
        if(!object.contains(field))
        {
            return;
        }

        if(!object.at(field).is_boolean())
        {
            throw std::runtime_error(std::string("Weather field '") + field + "' must be true or false.");
        }

        target = object.at(field).get<bool>();
    }

    void ReadString(const Json& object, const char* field, std::string& target)
    {
        if(!object.contains(field))
        {
            return;
        }

        if(!object.at(field).is_string())
        {
            throw std::runtime_error(std::string("Weather field '") + field + "' must be a string.");
        }

        target = object.at(field).get<std::string>();
    }

    void ReadInteger(const Json& object, const char* field, int& target)
    {
        if(!object.contains(field))
        {
            return;
        }

        if(!object.at(field).is_number_integer())
        {
            throw std::runtime_error(std::string("Weather field '") + field + "' must be an integer.");
        }

        target = object.at(field).get<int>();
    }

    // One of `names`, as its index.
    std::size_t Choice(const Json& object, const char* field, std::span<const char* const> names, std::size_t fallback)
    {
        if(!object.contains(field))
        {
            return fallback;
        }

        const Json& value = object.at(field);
        std::size_t index = 0;

        for(const char* name : names)
        {
            if(value.is_string() && value.get<std::string>() == name)
            {
                return index;
            }

            ++index;
        }

        throw std::runtime_error(std::string("Weather field '") + field + "' has an unknown value " + value.dump() + ".");
    }

    Json Channels(const std::array<float, 3>& value)
    {
        return Json::array({value[0], value[1], value[2]});
    }

    void ReadChannels(const Json& object, const char* field, std::array<float, 3>& target)
    {
        if(!object.contains(field))
        {
            return;
        }

        const Json& value = object.at(field);

        if(!value.is_array() || value.size() != 3)
        {
            throw std::runtime_error(std::string("Weather field '") + field + "' must be three numbers.");
        }

        for(std::size_t channel = 0; channel < 3; ++channel)
        {
            target[channel] = Number(value[channel], field);
        }
    }

    // The cloud types' names: the shared table (PhysicalSkySettings.h CloudTypeNames).
    constexpr const char* SurfaceNames[] = {"unchanged", "sea", "land", "forest", "urban", "ice"};
    constexpr const char* VolumeKindNames[] = {"force", "nudge"};
    constexpr const char* VolumeShapeNames[] = {"box", "sphere"};
    constexpr const char* LayerKindNames[] = {"layer", "volumetric"};
    constexpr const char* ControlModeNames[] = {"simple", "advanced", "manual"};
    constexpr const char* ModeNames[] = {"pinned", "simulated"};
    constexpr const char* PlanetNames[] = {"earth"};
    constexpr const char* OceanNames[] = {"prescribed", "slab"};

    const char* NameAt(std::span<const char* const> names, std::size_t index)
    {
        return index < names.size() ? names[index] : "";
    }

    Json WriteTargets(const WeatherTargets& targets)
    {
        Json block = Json::object();
        const auto add = [&](const char* field, const std::optional<float>& value)
        {
            if(value)
            {
                block[field] = *value;
            }
        };

        add("surfaceTemperatureC", targets.surfaceTemperatureC);
        add("surfaceRelativeHumidity", targets.surfaceRelativeHumidity);
        add("midRelativeHumidity", targets.midRelativeHumidity);
        add("upperRelativeHumidity", targets.upperRelativeHumidity);
        add("inversionHeightMeters", targets.inversionHeightMeters);
        add("inversionStrengthK", targets.inversionStrengthK);
        add("windSpeedMetersPerSecond", targets.windSpeedMetersPerSecond);
        add("windFromDegrees", targets.windFromDegrees);
        add("pressureAnomalyHpa", targets.pressureAnomalyHpa);
        add("lapseRateKPerKm", targets.lapseRateKPerKm);
        add("ascentCentimetersPerSecond", targets.ascentCentimetersPerSecond);
        return block;
    }

    WeatherTargets ReadTargets(const Json& block)
    {
        Fields(block, {"surfaceTemperatureC", "surfaceRelativeHumidity", "midRelativeHumidity", "upperRelativeHumidity",
            "inversionHeightMeters", "inversionStrengthK", "windSpeedMetersPerSecond", "windFromDegrees", "pressureAnomalyHpa",
            "lapseRateKPerKm", "ascentCentimetersPerSecond"}, "A weather profile's targets");
        WeatherTargets targets;
        ReadOptional(block, "surfaceTemperatureC", targets.surfaceTemperatureC);
        ReadOptional(block, "surfaceRelativeHumidity", targets.surfaceRelativeHumidity);
        ReadOptional(block, "midRelativeHumidity", targets.midRelativeHumidity);
        ReadOptional(block, "upperRelativeHumidity", targets.upperRelativeHumidity);
        ReadOptional(block, "inversionHeightMeters", targets.inversionHeightMeters);
        ReadOptional(block, "inversionStrengthK", targets.inversionStrengthK);
        ReadOptional(block, "windSpeedMetersPerSecond", targets.windSpeedMetersPerSecond);
        ReadOptional(block, "windFromDegrees", targets.windFromDegrees);
        ReadOptional(block, "pressureAnomalyHpa", targets.pressureAnomalyHpa);
        ReadOptional(block, "lapseRateKPerKm", targets.lapseRateKPerKm);
        ReadOptional(block, "ascentCentimetersPerSecond", targets.ascentCentimetersPerSecond);
        return targets;
    }

    Json WriteVolume(const WeatherVolume& volume)
    {
        return {
            {"name", volume.name},
            {"enabled", volume.enabled},
            {"kind", volume.kind == WeatherVolumeKind::Force ? "force" : "nudge"},
            {"shape", volume.shape == WeatherVolumeShape::Box ? "box" : "sphere"},
            {"centerMeters", Json::array({volume.centerMeters[0], volume.centerMeters[1], volume.centerMeters[2]})},
            {"halfExtentsMeters", Channels(volume.halfExtentsMeters)},
            {"yawDegrees", volume.yawDegrees},
            {"falloffMeters", volume.falloffMeters},
            {"priority", volume.priority},
            {"strength", volume.strength},
            {"profile", volume.profile},
            {"nudge", {{"heatWattsPerSquareMeter", volume.heatWattsPerSquareMeter},
                {"moistureMillimetersPerDay", volume.moistureMillimetersPerDay},
                {"liftMetersPerSecond", volume.liftMetersPerSecond},
                {"surface", NameAt(SurfaceNames, static_cast<std::size_t>(volume.surface))},
                {"roughnessMeters", volume.roughnessMeters}}}
        };
    }

    WeatherVolume ReadVolume(const Json& entry)
    {
        Fields(entry, {"name", "enabled", "kind", "shape", "centerMeters", "halfExtentsMeters", "yawDegrees", "falloffMeters", "priority",
            "strength", "profile", "nudge"}, "A weather volume");
        WeatherVolume volume;
        ReadString(entry, "name", volume.name);
        ReadBool(entry, "enabled", volume.enabled);
        volume.kind = static_cast<WeatherVolumeKind>(Choice(entry, "kind", VolumeKindNames, 0));
        volume.shape = static_cast<WeatherVolumeShape>(Choice(entry, "shape", VolumeShapeNames, 0));

        if(entry.contains("centerMeters"))
        {
            const Json& center = entry.at("centerMeters");

            if(!center.is_array() || center.size() != 3)
            {
                throw std::runtime_error("A weather volume's centerMeters must be three numbers.");
            }

            for(std::size_t axis = 0; axis < 3; ++axis)
            {
                volume.centerMeters[axis] = Double(center[axis], "centerMeters");
            }
        }

        ReadChannels(entry, "halfExtentsMeters", volume.halfExtentsMeters);
        ReadFloat(entry, "yawDegrees", volume.yawDegrees);
        ReadFloat(entry, "falloffMeters", volume.falloffMeters);
        ReadInteger(entry, "priority", volume.priority);
        ReadFloat(entry, "strength", volume.strength);
        ReadString(entry, "profile", volume.profile);

        if(entry.contains("nudge"))
        {
            const Json& nudge = entry.at("nudge");
            Fields(nudge, {"heatWattsPerSquareMeter", "moistureMillimetersPerDay", "liftMetersPerSecond", "surface", "roughnessMeters"},
                "A weather volume's nudge");
            ReadFloat(nudge, "heatWattsPerSquareMeter", volume.heatWattsPerSquareMeter);
            ReadFloat(nudge, "moistureMillimetersPerDay", volume.moistureMillimetersPerDay);
            ReadFloat(nudge, "liftMetersPerSecond", volume.liftMetersPerSecond);
            volume.surface = static_cast<WeatherSurfaceType>(Choice(nudge, "surface", SurfaceNames, 0));
            ReadFloat(nudge, "roughnessMeters", volume.roughnessMeters);
        }

        return volume;
    }

    Json WriteSteering(const WeatherSteering& steering)
    {
        return {
            {"name", steering.name},
            {"enabled", steering.enabled},
            {"profile", steering.profile},
            {"centerMeters", Json::array({steering.centerMeters[0], steering.centerMeters[1]})},
            {"radiusMeters", steering.radiusMeters},
            {"startHours", steering.startHours},
            {"peakHours", steering.peakHours},
            {"endHours", steering.endHours},
            {"strength", steering.strength}
        };
    }

    WeatherSteering ReadSteering(const Json& entry)
    {
        Fields(entry, {"name", "enabled", "profile", "centerMeters", "radiusMeters", "startHours", "peakHours", "endHours", "strength"},
            "A steering entry");
        WeatherSteering steering;
        ReadString(entry, "name", steering.name);
        ReadBool(entry, "enabled", steering.enabled);
        ReadString(entry, "profile", steering.profile);

        if(entry.contains("centerMeters"))
        {
            const Json& center = entry.at("centerMeters");

            if(!center.is_array() || center.size() != 2)
            {
                throw std::runtime_error("A steering entry's centerMeters must be two numbers (x, z).");
            }

            steering.centerMeters[0] = Double(center[0], "centerMeters");
            steering.centerMeters[1] = Double(center[1], "centerMeters");
        }

        ReadFloat(entry, "radiusMeters", steering.radiusMeters);
        ReadDouble(entry, "startHours", steering.startHours);
        ReadDouble(entry, "peakHours", steering.peakHours);
        ReadDouble(entry, "endHours", steering.endHours);
        ReadFloat(entry, "strength", steering.strength);
        return steering;
    }
}

namespace WeatherJson
{
    // The scene's sky "clouds" entry form (SceneSerializer.cpp AddNightAndClouds / ReadPhysicalSky), field for field.
    Json WriteLayer(const CloudLayerSettings& layer)
    {
        Json entry = {
            {"kind", layer.kind == CloudLayerKind::Layer ? "layer" : "volumetric"},
            {"controlMode", layer.controlMode == CloudControlMode::Simple ? "simple" :
                (layer.controlMode == CloudControlMode::Advanced ? "advanced" : "manual")},
            {"preset", layer.preset},
            {"altitudeKm", layer.altitudeKm},
            {"thicknessKm", layer.thicknessKm},
            {"coverage", layer.coverage},
            {"density", layer.density},
            {"shape", {{"scaleKm", layer.shapeScaleKm}, {"detailScaleKm", layer.detailScaleKm}, {"erosion", layer.erosion},
                {"factor", layer.shapeFactor}}},
            {"lighting", {{"albedo", Channels(layer.albedo)}, {"phaseForward", layer.phaseForward},
                {"phaseBackward", layer.phaseBackward}, {"phaseBlend", layer.phaseBlend},
                {"multipleScattering", layer.multipleScattering}, {"ambientStrength", layer.ambientStrength}}},
            {"wind", {{"directionDegrees", layer.windDirectionDegrees}, {"speedMetersPerSecond", layer.windSpeedMetersPerSecond}}},
            {"castShadows", layer.castShadows},
            {"coverageMap", {{"reference", layer.coverageMap}, {"extentKm", layer.coverageMapExtentKm}}}
        };

        if(layer.type != CloudType::Automatic)
        {
            entry["type"] = NameAt(CloudTypeNames, static_cast<std::size_t>(layer.type));
        }

        if(layer.species != CloudSpecies::Automatic)
        {
            entry["species"] = NameAt(CloudSpeciesNames, static_cast<std::size_t>(layer.species));
        }

        if(layer.variety != CloudVariety::None)
        {
            entry["variety"] = NameAt(CloudVarietyNames, static_cast<std::size_t>(layer.variety));
        }

        return entry;
    }

    CloudLayerSettings ReadLayer(const Json& entry)
    {
        return ReadLayer(entry, CloudLayerSettings{});
    }

    CloudLayerSettings ReadLayer(const Json& entry, const CloudLayerSettings& base)
    {
        Fields(entry, {"kind", "controlMode", "preset", "altitudeKm", "thicknessKm", "coverage", "density", "shape", "lighting", "wind",
            "castShadows", "coverageMap", "type", "species", "variety"}, "A cloud layer");
        CloudLayerSettings layer = base;
        layer.type = static_cast<CloudType>(Choice(entry, "type", CloudTypeNames, static_cast<std::size_t>(base.type)));
        layer.species = static_cast<CloudSpecies>(Choice(entry, "species", CloudSpeciesNames, static_cast<std::size_t>(base.species)));
        layer.variety = static_cast<CloudVariety>(Choice(entry, "variety", CloudVarietyNames, static_cast<std::size_t>(base.variety)));
        layer.kind = static_cast<CloudLayerKind>(Choice(entry, "kind", LayerKindNames, static_cast<std::size_t>(base.kind)));
        layer.controlMode = static_cast<CloudControlMode>(Choice(entry, "controlMode", ControlModeNames,
            static_cast<std::size_t>(base.controlMode)));
        ReadString(entry, "preset", layer.preset);
        ReadFloat(entry, "altitudeKm", layer.altitudeKm);
        ReadFloat(entry, "thicknessKm", layer.thicknessKm);
        ReadFloat(entry, "coverage", layer.coverage);
        ReadFloat(entry, "density", layer.density);

        if(entry.contains("shape"))
        {
            const Json& shape = entry.at("shape");
            Fields(shape, {"scaleKm", "detailScaleKm", "erosion", "factor"}, "A cloud layer's shape");
            ReadFloat(shape, "scaleKm", layer.shapeScaleKm);
            ReadFloat(shape, "detailScaleKm", layer.detailScaleKm);
            ReadFloat(shape, "erosion", layer.erosion);
            ReadFloat(shape, "factor", layer.shapeFactor);
        }

        if(entry.contains("lighting"))
        {
            const Json& lighting = entry.at("lighting");
            Fields(lighting, {"albedo", "phaseForward", "phaseBackward", "phaseBlend", "multipleScattering", "ambientStrength"},
                "A cloud layer's lighting");
            ReadChannels(lighting, "albedo", layer.albedo);
            ReadFloat(lighting, "phaseForward", layer.phaseForward);
            ReadFloat(lighting, "phaseBackward", layer.phaseBackward);
            ReadFloat(lighting, "phaseBlend", layer.phaseBlend);
            ReadFloat(lighting, "multipleScattering", layer.multipleScattering);
            ReadFloat(lighting, "ambientStrength", layer.ambientStrength);
        }

        if(entry.contains("wind"))
        {
            const Json& wind = entry.at("wind");
            Fields(wind, {"directionDegrees", "speedMetersPerSecond"}, "A cloud layer's wind");
            ReadFloat(wind, "directionDegrees", layer.windDirectionDegrees);
            ReadFloat(wind, "speedMetersPerSecond", layer.windSpeedMetersPerSecond);
        }

        ReadBool(entry, "castShadows", layer.castShadows);

        if(entry.contains("coverageMap"))
        {
            const Json& map = entry.at("coverageMap");
            Fields(map, {"reference", "extentKm"}, "A cloud layer's coverage map");
            ReadString(map, "reference", layer.coverageMap);
            ReadFloat(map, "extentKm", layer.coverageMapExtentKm);
        }

        return layer;
    }

    Json WriteProfile(const WeatherProfile& profile)
    {
        Json entry = {{"name", profile.name}};

        if(profile.targets)
        {
            entry["targets"] = WriteTargets(*profile.targets);
        }

        if(profile.layers)
        {
            Json layers = Json::array();

            for(const CloudLayerSettings& layer : *profile.layers)
            {
                layers.push_back(WriteLayer(layer));
            }

            entry["layers"] = std::move(layers);
        }

        return entry;
    }

    WeatherProfile ReadProfile(const Json& entry)
    {
        return ReadProfile(entry, {});
    }

    WeatherProfile ReadProfile(const Json& entry, const PresetBase& presetBase)
    {
        Fields(entry, {"name", "targets", "layers"}, "A weather profile");
        WeatherProfile profile;
        ReadString(entry, "name", profile.name);

        if(entry.contains("targets"))
        {
            profile.targets = ReadTargets(entry.at("targets"));
        }

        if(entry.contains("layers"))
        {
            const Json& layers = entry.at("layers");

            if(!layers.is_array() || layers.size() > PhysicalSkySettings::MaximumCloudLayers)
            {
                throw std::runtime_error("A weather profile's layers must be an array of at most 10 cloud layers.");
            }

            profile.layers.emplace();

            for(const Json& layer : layers)
            {
                // A library layer may start from a cloud preset (its "preset" names one) and change only some of its values.
                const CloudLayerSettings* base = nullptr;

                if(presetBase && layer.is_object() && layer.contains("preset") && layer.at("preset").is_string())
                {
                    base = presetBase(layer.at("preset").get<std::string>());
                }

                profile.layers->push_back(base ? ReadLayer(layer, *base) : ReadLayer(layer));
            }
        }

        std::string error;

        if(!ValidateWeatherProfile(profile, &error))
        {
            throw std::runtime_error(error);
        }

        return profile;
    }

    // Every field, so a saved scene never depends on the defaults of a later version.
    Json Write(const WeatherSettings& settings)
    {
        Json profiles = Json::array();
        Json volumes = Json::array();
        Json steering = Json::array();

        for(const WeatherProfile& profile : settings.profiles)
        {
            profiles.push_back(WriteProfile(profile));
        }

        for(const WeatherVolume& volume : settings.volumes)
        {
            volumes.push_back(WriteVolume(volume));
        }

        for(const WeatherSteering& entry : settings.steering)
        {
            steering.push_back(WriteSteering(entry));
        }

        return {
            {"mode", settings.mode == WeatherMode::Pinned ? "pinned" : "simulated"},
            {"pinnedProfile", settings.pinnedProfile},
            {"location", {{"planet", "earth"}, {"latitudeDegrees", settings.latitudeDegrees},
                {"longitudeDegrees", settings.longitudeDegrees}, {"northDegrees", settings.northDegrees}}},
            {"date", {{"month", settings.month}, {"day", settings.day}, {"startHour", settings.startHour}}},
            {"seed", settings.seed},
            {"timeScale", settings.timeScale},
            {"ocean", settings.ocean == WeatherOcean::Prescribed ? "prescribed" : "slab"},
            {"climate", {{"seaSurfaceAnomalyK", settings.climate.seaSurfaceAnomalyK},
                {"temperatureOffsetK", settings.climate.temperatureOffsetK}, {"humidityScale", settings.climate.humidityScale}}},
            {"profiles", std::move(profiles)},
            {"volumes", std::move(volumes)},
            {"steering", std::move(steering)}
        };
    }

    WeatherSettings Read(const Json& block)
    {
        Fields(block, {"mode", "pinnedProfile", "location", "date", "seed", "timeScale", "ocean", "climate", "profiles", "volumes",
            "steering"}, "The weather block");
        WeatherSettings settings;
        settings.mode = static_cast<WeatherMode>(Choice(block, "mode", ModeNames, 0));
        ReadString(block, "pinnedProfile", settings.pinnedProfile);

        if(block.contains("location"))
        {
            const Json& location = block.at("location");
            Fields(location, {"planet", "latitudeDegrees", "longitudeDegrees", "northDegrees"}, "The weather location");
            settings.planet = static_cast<WeatherPlanet>(Choice(location, "planet", PlanetNames, 0));
            ReadDouble(location, "latitudeDegrees", settings.latitudeDegrees);
            ReadDouble(location, "longitudeDegrees", settings.longitudeDegrees);
            ReadFloat(location, "northDegrees", settings.northDegrees);
        }

        if(block.contains("date"))
        {
            const Json& date = block.at("date");
            Fields(date, {"month", "day", "startHour"}, "The weather date");
            ReadInteger(date, "month", settings.month);
            ReadInteger(date, "day", settings.day);
            ReadFloat(date, "startHour", settings.startHour);
        }

        if(block.contains("seed"))
        {
            if(!block.at("seed").is_number_unsigned())
            {
                throw std::runtime_error("The weather seed must be a non-negative integer.");
            }

            settings.seed = block.at("seed").get<std::uint64_t>();
        }

        ReadFloat(block, "timeScale", settings.timeScale);
        settings.ocean = static_cast<WeatherOcean>(Choice(block, "ocean", OceanNames, 0));

        if(block.contains("climate"))
        {
            const Json& climate = block.at("climate");
            Fields(climate, {"seaSurfaceAnomalyK", "temperatureOffsetK", "humidityScale"}, "The weather climate");
            ReadFloat(climate, "seaSurfaceAnomalyK", settings.climate.seaSurfaceAnomalyK);
            ReadFloat(climate, "temperatureOffsetK", settings.climate.temperatureOffsetK);
            ReadFloat(climate, "humidityScale", settings.climate.humidityScale);
        }

        const auto readArray = [&](const char* field, auto&& readEntry)
        {
            if(!block.contains(field))
            {
                return;
            }

            const Json& entries = block.at(field);

            if(!entries.is_array())
            {
                throw std::runtime_error(std::string("The weather's ") + field + " must be an array.");
            }

            for(const Json& entry : entries)
            {
                readEntry(entry);
            }
        };

        readArray("profiles", [&](const Json& entry)
        {
            settings.profiles.push_back(ReadProfile(entry));
        });
        readArray("volumes", [&](const Json& entry)
        {
            settings.volumes.push_back(ReadVolume(entry));
        });
        readArray("steering", [&](const Json& entry)
        {
            settings.steering.push_back(ReadSteering(entry));
        });

        std::string error;

        if(!ValidateWeatherSettings(settings, &error))
        {
            throw std::runtime_error("Invalid weather: " + error);
        }

        return settings;
    }

    std::string WriteText(const WeatherSettings& settings)
    {
        return Write(settings).dump();
    }

    bool ReadText(std::string_view text, WeatherSettings& settings, std::string* error)
    {
        try
        {
            settings = Read(Json::parse(text.begin(), text.end()));
            return true;
        }
        catch(const std::exception& exception)
        {
            if(error != nullptr)
            {
                *error = exception.what();
            }

            return false;
        }
    }

    bool ReadLibrary(std::string_view text, std::vector<WeatherProfile>& profiles, std::string* error, const PresetBase& presetBase)
    {
        try
        {
            const Json document = Json::parse(text.begin(), text.end());
            Fields(document, {"format", "version", "comment", "profiles"}, "A weather profile library");

            if(document.value("format", std::string()) != "EngineWeatherProfiles" || document.value("version", 0) != 1)
            {
                throw std::runtime_error("A weather profile library must be format EngineWeatherProfiles, version 1.");
            }

            std::vector<WeatherProfile> result;

            for(const Json& entry : document.at("profiles"))
            {
                result.push_back(ReadProfile(entry, presetBase));
            }

            profiles = std::move(result);
            return true;
        }
        catch(const std::exception& exception)
        {
            if(error != nullptr)
            {
                *error = exception.what();
            }

            return false;
        }
    }
}
