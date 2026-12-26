#include "Scene/SceneSerializer.h"
#include "Scene/LegacyLightingMigration.h"
#include "Scene/PhysicalLightingMigration.h"
#include "Scene/ColliderScaleMigration.h"
#include "Core/Log.h"
#include "Scene/DescriptorJson.h"
#include "Scene/WeatherSettingsJson.h"
#include "Scene/SceneEcsComponents.h"
#include "Debug/StreamingTelemetry.h"
#include "assets/AssetID.h"

#include <nlohmann/json.hpp>

#include <Windows.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <span>
#include <cmath>
#include <filesystem>
#include <system_error>
#include <fstream>
#include <stdexcept>
#include <set>
#include <utility>

namespace
{
    using Json = nlohmann::json;

    void ValidateFields(const Json& object, std::initializer_list<std::string_view> allowedFields)
    {
        if (!object.is_object())
        {
            throw std::runtime_error("Expected scene object fields.");
        }

        for (auto field = object.begin(); field != object.end(); ++field)
        {
            if (std::find(allowedFields.begin(), allowedFields.end(), field.key()) == allowedFields.end())
            {
                throw std::runtime_error("Unsupported scene field: " + field.key());
            }
        }
    }

    // Builds the scene's JSON tree exactly as Json::parse does, and refuses any object that repeats a field (plain parsing
    // would silently keep the last one). M3.5: this replaces Json::parse with a parser callback, whose cost grew
    // quadratically with the scene (5.2 s instead of 0.37 s for an 8,410-object scene, minutes at 65,536 objects); the SAX
    // handler forwards to nlohmann's own DOM builder (nlohmann::detail, pinned at 3.12.0) and is linear.
    class DuplicateCheckingSceneParser
    {
        public:
        explicit DuplicateCheckingSceneParser(Json& result) :
            m_dom(result, true)
        {
        }

        bool null() { return m_dom.null(); }
        bool boolean(bool value) { return m_dom.boolean(value); }
        bool number_integer(Json::number_integer_t value) { return m_dom.number_integer(value); }
        bool number_unsigned(Json::number_unsigned_t value) { return m_dom.number_unsigned(value); }
        bool number_float(Json::number_float_t value, const std::string& text) { return m_dom.number_float(value, text); }
        bool string(std::string& value) { return m_dom.string(value); }
        bool binary(Json::binary_t& value) { return m_dom.binary(value); }
        bool start_array(std::size_t size) { return m_dom.start_array(size); }
        bool end_array() { return m_dom.end_array(); }

        bool start_object(std::size_t size)
        {
            m_objectFields.emplace_back();
            return m_dom.start_object(size);
        }

        bool end_object()
        {
            m_objectFields.pop_back();
            return m_dom.end_object();
        }

        bool key(std::string& value)
        {
            if(!m_objectFields.back().insert(value).second)
            {
                throw std::runtime_error("Duplicate scene field: " + value);
            }

            return m_dom.key(value);
        }

        bool parse_error(std::size_t position, const std::string& token, const nlohmann::detail::exception& error)
        {
            return m_dom.parse_error(position, token, error);
        }

        private:
        nlohmann::detail::json_sax_dom_parser<Json, nlohmann::detail::string_input_adapter_type> m_dom;
        std::vector<std::set<std::string>> m_objectFields;
    };

    Json ParseSceneJson(std::string_view bytes)
    {
        Json result;
        DuplicateCheckingSceneParser parser(result);
        Json::sax_parse(bytes.data(), bytes.data() + bytes.size(), &parser);
        return result;
    }

    // ECS phase 8 (8e): the bytes of the top-level "objects" array's contents (between its brackets), found by a plain scan
    // that only follows nesting and strings (escapes included), so a header read skips them without tokenizing; npos when the
    // root object has no "objects" array (the caller then parses the whole source).
    std::pair<std::size_t, std::size_t> FindTopLevelObjectsContents(std::string_view bytes) noexcept
    {
        constexpr std::size_t none = std::string_view::npos;
        constexpr std::string_view key = "\"objects\"";
        const auto skipSpace = [&](std::size_t at)
        {
            while(at < bytes.size() && (bytes[at] == ' ' || bytes[at] == '\t' || bytes[at] == '\r' || bytes[at] == '\n'))
            {
                ++at;
            }

            return at;
        };
        const auto skipString = [&](std::size_t at)
        {
            // `at` is the opening quote; returns the index after the closing one.
            for(++at; at < bytes.size(); ++at)
            {
                if(bytes[at] == '\\')
                {
                    ++at;
                }
                else if(bytes[at] == '"')
                {
                    return at + 1;
                }
            }

            return at;
        };
        std::size_t depth = 0;

        for(std::size_t at = 0; at < bytes.size();)
        {
            const char c = bytes[at];

            if(c == '"')
            {
                const std::size_t after = skipString(at);

                if(depth == 1 && bytes.compare(at, key.size(), key) == 0 && after == at + key.size())
                {
                    std::size_t open = skipSpace(after);

                    if(open < bytes.size() && bytes[open] == ':')
                    {
                        open = skipSpace(open + 1);

                        if(open < bytes.size() && bytes[open] == '[')
                        {
                            std::size_t nested = 0;

                            for(std::size_t inside = open + 1; inside < bytes.size();)
                            {
                                const char d = bytes[inside];

                                if(d == '"')
                                {
                                    inside = skipString(inside);
                                    continue;
                                }

                                if(d == '[' || d == '{')
                                {
                                    ++nested;
                                }
                                else if(d == ']' || d == '}')
                                {
                                    if(nested == 0)
                                    {
                                        return d == ']' ? std::pair{open + 1, inside} : std::pair{none, none};
                                    }

                                    --nested;
                                }

                                ++inside;
                            }
                        }
                    }

                    return {none, none};
                }

                at = after;
                continue;
            }

            if(c == '{' || c == '[')
            {
                ++depth;
            }
            else if(c == '}' || c == ']')
            {
                --depth;
            }

            ++at;
        }

        return {none, none};
    }

    // M3.5: reads a whole scene source file after checking its size against MaximumSceneSourceBytes, so an oversized file is
    // refused before anything is allocated for it.
    bool ReadSceneSource(const std::filesystem::path& path, std::string& bytes, std::string& error)
    {
        std::error_code sizeError;
        const auto size = std::filesystem::file_size(path, sizeError);

        if(sizeError)
        {
            error = "Failed to open scene file.";
            return false;
        }

        if(size > MaximumSceneSourceBytes || size > SIZE_MAX)
        {
            error = "Scene file is " + std::to_string(size) + " bytes; the largest admitted scene file is " +
                std::to_string(MaximumSceneSourceBytes) + " bytes.";
            return false;
        }

        std::ifstream file(path, std::ios::binary);
        bytes.assign(static_cast<std::size_t>(size), '\0');

        if(!file || !file.read(bytes.data(), static_cast<std::streamsize>(bytes.size())) ||
            file.peek() != std::char_traits<char>::eof())
        {
            error = "Failed to read scene file (it may have changed while being read).";
            return false;
        }

        return true;
    }

    Json ToJson(const Vector3& value)
    {
        return Json::array({value.x, value.y, value.z});
    }

    float ReadNumber(const Json& value, const char* fieldName)
    {
        if (!value.is_number())
        {
            throw std::runtime_error(std::string(fieldName) + " must be a number.");
        }

        const float result = value.get<float>();
        if (!std::isfinite(result))
        {
            throw std::runtime_error(std::string(fieldName) + " must be finite and representable as a float.");
        }
        return result;
    }

    // ECS phase 8 (8b, D2): a Local Level placement's translation is read as double. It must stay finite as a float too, because
    // rendering, physics and AIR convert it once. An Engine-written (float-valued) placement round-trips to the same text.
    PlacementTranslation ReadPlacementTranslation(const Json& value)
    {
        if(!value.is_array() || value.size() != 3)
        {
            throw std::runtime_error("Expected a 3-element vector.");
        }

        PlacementTranslation result;
        double* const components[] = {&result.x, &result.y, &result.z};

        for(std::size_t index = 0; index < 3; ++index)
        {
            if(!value.at(index).is_number())
            {
                throw std::runtime_error("A placement position component must be a number.");
            }

            *components[index] = value.at(index).get<double>();

            if(!std::isfinite(*components[index]) || !std::isfinite(static_cast<float>(*components[index])))
            {
                throw std::runtime_error("A placement position component must be finite and representable as a float.");
            }
        }

        return result;
    }

    Json ToJson(const PlacementTranslation& value)
    {
        return Json::array({value.x, value.y, value.z});
    }

    Vector3 ReadVector3(const Json& value)
    {
        if (!value.is_array() || value.size() != 3)
        {
            throw std::runtime_error("Expected a 3-element vector.");
        }

        return {
            ReadNumber(value.at(0), "Vector x"),
            ReadNumber(value.at(1), "Vector y"),
            ReadNumber(value.at(2), "Vector z")
        };
    }

    // Only what differs from the defaults is written.
    Json ToJson(const LevelStreamingSettings& value)
    {
        const LevelStreamingSettings defaults;
        Json result = Json::object();
        const auto write = [&result](const char* name, const auto& field, const auto& fallback)
        {
            if(field != fallback)
            {
                result[name] = field;
            }
        };

        write("loadDistance", value.loadDistance, defaults.loadDistance);
        write("unloadDistance", value.unloadDistance, defaults.unloadDistance);
        write("activationDistance", value.activationDistance, defaults.activationDistance);
        write("deactivationDistance", value.deactivationDistance, defaults.deactivationDistance);
        write("proxyDistance", value.proxyDistance, defaults.proxyDistance);
        write("priority", value.priority, defaults.priority);
        write("alwaysLoaded", value.alwaysLoaded, defaults.alwaysLoaded);
        write("alwaysActive", value.alwaysActive, defaults.alwaysActive);
        write("authoredBounds", value.authoredBounds, defaults.authoredBounds);
        write("ownSky", value.ownSky, defaults.ownSky);
        write("ownFog", value.ownFog, defaults.ownFog);
        write("ownExposure", value.ownExposure, defaults.ownExposure);
        write("environmentBlendSeconds", value.environmentBlendSeconds, defaults.environmentBlendSeconds);

        for(const LevelBounds& box : value.bounds)
        {
            result["bounds"].push_back({{"minimum", ToJson(box.minimum)}, {"maximum", ToJson(box.maximum)}});
        }

        // A level baked and found empty keeps its hash, so it is not baked again.
        if(!value.proxy.inputHash.empty())
        {
            result["proxy"] = {{"mesh", value.proxy.mesh}, {"material", value.proxy.material}, {"inputHash", value.proxy.inputHash}};
        }

        return result;
    }

    Json ToJson(const WorldStreamingSettings& value)
    {
        return {{"byDistance", value.byDistance}, {"startLevels", value.startLevels}};
    }

    WorldStreamingSettings ReadWorldStreaming(const Json& value)
    {
        ValidateFields(value, {"byDistance", "startLevels"});
        return {value.at("byDistance").get<bool>(), value.at("startLevels").get<std::vector<std::string>>()};
    }

    // "byDistance" was a setting of each level before it was the World's; the World reads it.
    LevelStreamingSettings ReadLevelStreaming(const Json& value)
    {
        ValidateFields(value, {"loadDistance", "unloadDistance", "activationDistance", "deactivationDistance", "proxyDistance", "priority",
            "byDistance", "alwaysLoaded", "alwaysActive", "authoredBounds", "ownSky", "ownFog", "ownExposure", "environmentBlendSeconds",
            "bounds", "proxy"});
        LevelStreamingSettings result;
        const auto distance = [&value](const char* name, float& field)
        {
            if(const auto found = value.find(name); found != value.end())
            {
                field = ReadNumber(*found, name);
            }
        };
        const auto flag = [&value](const char* name, bool& field)
        {
            if(const auto found = value.find(name); found != value.end())
            {
                field = found->get<bool>();
            }
        };

        distance("loadDistance", result.loadDistance);
        distance("unloadDistance", result.unloadDistance);
        distance("activationDistance", result.activationDistance);
        distance("deactivationDistance", result.deactivationDistance);
        distance("proxyDistance", result.proxyDistance);
        flag("alwaysLoaded", result.alwaysLoaded);
        flag("alwaysActive", result.alwaysActive);
        flag("authoredBounds", result.authoredBounds);
        flag("ownSky", result.ownSky);
        flag("ownFog", result.ownFog);
        flag("ownExposure", result.ownExposure);
        distance("environmentBlendSeconds", result.environmentBlendSeconds);

        if(const auto found = value.find("priority"); found != value.end())
        {
            if(!found->is_number_integer())
            {
                throw std::runtime_error("priority must be a whole number.");
            }

            result.priority = found->get<int>();
        }

        if(const auto found = value.find("bounds"); found != value.end())
        {
            if(!found->is_array())
            {
                throw std::runtime_error("bounds must be a list.");
            }

            for(const Json& box : *found)
            {
                ValidateFields(box, {"minimum", "maximum"});
                result.bounds.push_back({ReadVector3(box.at("minimum")), ReadVector3(box.at("maximum"))});
            }
        }

        if(const auto found = value.find("proxy"); found != value.end())
        {
            ValidateFields(*found, {"mesh", "material", "inputHash"});
            result.proxy = {found->at("mesh").get<std::string>(), found->at("material").get<std::string>(),
                found->at("inputHash").get<std::string>()};
        }

        return result;
    }

    // Physical sky S0: the scene JSON names of the sky type and the physical sky's enums.
    const char* SkyTypeName(SkyType type)
    {
        switch(type)
        {
        case SkyType::Hdri:
            return "hdri";
        case SkyType::Physical:
            return "physical";
        case SkyType::Neutral:
        default:
            return "neutral";
        }
    }

    SkyType ReadSkyType(const Json& value)
    {
        if(value.is_string())
        {
            const std::string text = value.get<std::string>();

            if(text == "neutral")
            {
                return SkyType::Neutral;
            }

            if(text == "hdri")
            {
                return SkyType::Hdri;
            }

            if(text == "physical")
            {
                return SkyType::Physical;
            }
        }

        throw std::runtime_error("Sky type must be \"neutral\", \"hdri\" or \"physical\"; found " + value.dump() + ".");
    }

    const char* PhysicalSkyModelName(PhysicalSkyModel model)
    {
        switch(model)
        {
        case PhysicalSkyModel::EarthAdvanced:
            return "earthAdvanced";
        case PhysicalSkyModel::CustomPlanet:
            return "customPlanet";
        case PhysicalSkyModel::EarthSimple:
        default:
            return "earthSimple";
        }
    }

    const char* PhysicalSkyIntensityModeName(PhysicalSkyIntensityMode mode)
    {
        return mode == PhysicalSkyIntensityMode::Multiplier ? "multiplier" : "exposure";
    }

    const char* PhysicalSkyUpdateModeName(PhysicalSkyUpdateMode mode)
    {
        switch(mode)
        {
        case PhysicalSkyUpdateMode::OnDemand:
            return "onDemand";
        case PhysicalSkyUpdateMode::Realtime:
            return "realtime";
        case PhysicalSkyUpdateMode::OnChanged:
        default:
            return "onChanged";
        }
    }

    // One of `names` (matched exactly), as its index; anything else refuses the scene.
    std::size_t ReadPhysicalSkyChoice(const Json& value, const char* field, std::span<const char* const> names)
    {
        if(value.is_string())
        {
            for(std::size_t index = 0; index < names.size(); ++index)
            {
                if(value.get<std::string>() == names[index])
                {
                    return index;
                }
            }
        }

        throw std::runtime_error(std::string("Physical sky ") + field + " has an unknown value " + value.dump() + ".");
    }

    std::size_t ReadPhysicalSkyChoice(const Json& value, const char* field, std::initializer_list<const char*> names)
    {
        if(value.is_string())
        {
            std::size_t index = 0;

            for(const char* name : names)
            {
                if(value.get<std::string>() == name)
                {
                    return index;
                }

                ++index;
            }
        }

        throw std::runtime_error(std::string("Physical sky ") + field + " has an unknown value " + value.dump() + ".");
    }

    Json ToJson(const std::array<float, 3>& value)
    {
        return Json::array({value[0], value[1], value[2]});
    }

    void ReadChannels(const Json& value, const char* field, std::array<float, 3>& channels)
    {
        if(!value.is_array() || value.size() != 3)
        {
            throw std::runtime_error(std::string("Physical sky ") + field + " must be three numbers.");
        }

        for(std::size_t channel = 0; channel < 3; ++channel)
        {
            channels[channel] = ReadNumber(value[channel], field);
        }
    }

    // The air; custom sky SK-3: the Sky Color pick only when set, so scenes without it are unchanged.
    Json AirJson(const PhysicalSkySettings& sky)
    {
        Json air = {{"scatteringPerMeter", ToJson(sky.rayleighScattering)}, {"absorptionPerMeter", ToJson(sky.rayleighAbsorption)},
            {"scaleHeightKm", sky.rayleighScaleHeightKm}};

        if(sky.skyColorPick)
        {
            static const char* const modes[] = {"srgb", "displayP3", "rec2020"};
            air["skyColor"] = {{"color", ToJson(sky.skyColorPick->color)}, {"mode", modes[std::min<int>(sky.skyColorPick->mode, 2)]},
                {"thickness", sky.skyColorPick->thickness}};
        }

        return air;
    }

    // Every field, grouped as the Sky window shows them, so a saved scene never depends on the defaults of a later version.
    Json ToJson(const PhysicalSkySettings& sky)
    {
        return {
            {"model", PhysicalSkyModelName(sky.model)},
            {"planet", {{"radiusKm", sky.planetRadiusKm}, {"seaLevelMeters", sky.seaLevelMeters},
                {"atmosphereHeightKm", sky.atmosphereHeightKm}, {"groundAlbedo", ToJson(sky.groundAlbedo)}}},
            {"air", AirJson(sky)},
            {"aerosols", {{"scatteringPerMeter", ToJson(sky.mieScattering)}, {"absorptionPerMeter", ToJson(sky.mieAbsorption)},
                {"anisotropy", sky.mieAnisotropy}, {"scaleHeightKm", sky.mieScaleHeightKm}}},
            {"ozone", {{"absorptionPerMeter", ToJson(sky.ozoneAbsorption)}, {"minimumAltitudeKm", sky.ozoneMinimumAltitudeKm},
                {"layerWidthKm", sky.ozoneLayerWidthKm}}},
            {"multipleScattering", sky.multipleScattering},
            {"atmosphericScattering", sky.atmosphericScattering},
            {"showGroundBelowHorizon", sky.showGroundBelowHorizon},
            {"sampleBelowHorizon", sky.sampleBelowHorizon},
            {"intensity", {{"mode", PhysicalSkyIntensityModeName(sky.intensityMode)},
                {"exposureCompensation", sky.exposureCompensation}, {"multiplier", sky.multiplier}}},
            {"artisticOverrides", {{"colorSaturation", sky.colorSaturation}, {"horizonTint", ToJson(sky.horizonTint)},
                {"zenithTint", ToJson(sky.zenithTint)}, {"horizonZenithShift", sky.horizonZenithShift}}},
            {"update", {{"mode", PhysicalSkyUpdateModeName(sky.updateMode)}, {"periodSeconds", sky.updatePeriodSeconds}}}
        };
    }

    // S5: the night sky and the cloud layers, added to a physical sky's block only when they differ from the defaults, so a
    // document without them is unchanged.
    void AddNightAndClouds(Json& block, const PhysicalSkySettings& sky)
    {
        const PhysicalSkySettings defaults;

        if(sky.nightSkyIntensity != defaults.nightSkyIntensity || sky.airglowLuminance != defaults.airglowLuminance ||
            sky.planetRotationDegrees != defaults.planetRotationDegrees)
        {
            block["night"] = {{"intensity", sky.nightSkyIntensity}, {"airglowCdM2", sky.airglowLuminance},
                {"planetRotationDegrees", sky.planetRotationDegrees}};
        }

        // Cloud rebuild K3: the camera clouds' quality, only when not the default (Reference while the look is iterated).
        if(sky.cloudQuality != defaults.cloudQuality)
        {
            constexpr const char* qualityNames[] = {"low", "medium", "high", "ultra", "reference"};
            block["cloudQuality"] = qualityNames[static_cast<std::size_t>(sky.cloudQuality)];
        }

        // Powder effect (2026-12-17), only when not the default (0, off).
        if(sky.cloudPowder != defaults.cloudPowder)
        {
            block["cloudPowder"] = sky.cloudPowder;
        }

        if(sky.cloudPowderAllDirections != defaults.cloudPowderAllDirections)
        {
            block["cloudPowderAllDirections"] = sky.cloudPowderAllDirections;
        }

        if(sky.cloudLayers.empty())
        {
            return;
        }

        Json layers = Json::array();

        for(const CloudLayerSettings& layer : sky.cloudLayers)
        {
            layers.push_back({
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
                {"lighting", {{"albedo", ToJson(layer.albedo)}, {"phaseForward", layer.phaseForward},
                    {"phaseBackward", layer.phaseBackward}, {"phaseBlend", layer.phaseBlend},
                    {"multipleScattering", layer.multipleScattering}, {"ambientStrength", layer.ambientStrength}}},
                {"wind", {{"directionDegrees", layer.windDirectionDegrees}, {"speedMetersPerSecond", layer.windSpeedMetersPerSecond}}},
                {"castShadows", layer.castShadows},
                {"coverageMap", {{"reference", layer.coverageMap}, {"extentKm", layer.coverageMapExtentKm}}}
            });

            // Cloud rebuild K1: the cloud type, only when chosen (Automatic is derived), so earlier documents are unchanged.
            if(layer.type != CloudType::Automatic)
            {
                layers.back()["type"] = CloudTypeNames[static_cast<std::size_t>(layer.type)];
            }

            // Ten types T3: the species and variety, only when chosen.
            if(layer.species != CloudSpecies::Automatic)
            {
                layers.back()["species"] = CloudSpeciesNames[static_cast<std::size_t>(layer.species)];
            }

            if(layer.variety != CloudVariety::None)
            {
                layers.back()["variety"] = CloudVarietyNames[static_cast<std::size_t>(layer.variety)];
            }
        }

        block["clouds"] = std::move(layers);
    }

    // Missing fields keep their defaults; unknown fields, wrong types and invalid values refuse the scene (never clamped).
    PhysicalSkySettings ReadPhysicalSky(const Json& block, std::uint32_t schemaVersion)
    {
        ValidateFields(block, {"model", "planet", "air", "aerosols", "ozone", "multipleScattering", "atmosphericScattering",
            "showGroundBelowHorizon", "sampleBelowHorizon", "intensity", "artisticOverrides", "update", "night", "clouds",
            "cloudQuality", "cloudPowder", "cloudPowderAllDirections"});
        PhysicalSkySettings sky;

        if((block.contains("night") || block.contains("clouds")) && schemaVersion < SceneDocument::kCloudSchemaVersion)
        {
            throw std::runtime_error("The physical sky's night and clouds require scene schema 34.");
        }

        const auto readFlag = [](const Json& object, const char* field, bool& target)
        {
            if(!object.contains(field))
            {
                return;
            }

            if(!object.at(field).is_boolean())
            {
                throw std::runtime_error(std::string("Physical sky ") + field + " must be a boolean.");
            }

            target = object.at(field).get<bool>();
        };

        const auto readFloat = [](const Json& object, const char* field, float& target)
        {
            if(object.contains(field))
            {
                target = ReadNumber(object.at(field), field);
            }
        };

        const auto readChannels = [](const Json& object, const char* field, std::array<float, 3>& target)
        {
            if(object.contains(field))
            {
                ReadChannels(object.at(field), field, target);
            }
        };

        if(block.contains("model"))
        {
            sky.model = static_cast<PhysicalSkyModel>(ReadPhysicalSkyChoice(block.at("model"), "model",
                {"earthSimple", "earthAdvanced", "customPlanet"}));
        }

        if(block.contains("planet"))
        {
            const Json& planet = block.at("planet");
            ValidateFields(planet, {"radiusKm", "seaLevelMeters", "atmosphereHeightKm", "groundAlbedo"});
            readFloat(planet, "radiusKm", sky.planetRadiusKm);
            readFloat(planet, "seaLevelMeters", sky.seaLevelMeters);
            readFloat(planet, "atmosphereHeightKm", sky.atmosphereHeightKm);
            readChannels(planet, "groundAlbedo", sky.groundAlbedo);
        }

        if(block.contains("air"))
        {
            const Json& air = block.at("air");
            ValidateFields(air, {"scatteringPerMeter", "absorptionPerMeter", "scaleHeightKm", "skyColor"});
            readChannels(air, "scatteringPerMeter", sky.rayleighScattering);
            readChannels(air, "absorptionPerMeter", sky.rayleighAbsorption);
            readFloat(air, "scaleHeightKm", sky.rayleighScaleHeightKm);

            // Custom sky SK-3: the Sky Color pick (optional).
            if(air.contains("skyColor"))
            {
                const Json& pick = air.at("skyColor");
                ValidateFields(pick, {"color", "mode", "thickness"});
                PhysicalSkySettings::SkyColorPick skyColor;
                readChannels(pick, "color", skyColor.color);
                readFloat(pick, "thickness", skyColor.thickness);

                if(pick.contains("mode"))
                {
                    skyColor.mode = static_cast<std::uint8_t>(ReadPhysicalSkyChoice(pick.at("mode"), "mode",
                        {"srgb", "displayP3", "rec2020"}));
                }

                sky.skyColorPick = skyColor;
            }
        }

        if(block.contains("aerosols"))
        {
            const Json& aerosols = block.at("aerosols");
            ValidateFields(aerosols, {"scatteringPerMeter", "absorptionPerMeter", "anisotropy", "scaleHeightKm"});
            readChannels(aerosols, "scatteringPerMeter", sky.mieScattering);
            readChannels(aerosols, "absorptionPerMeter", sky.mieAbsorption);
            readFloat(aerosols, "anisotropy", sky.mieAnisotropy);
            readFloat(aerosols, "scaleHeightKm", sky.mieScaleHeightKm);
        }

        if(block.contains("ozone"))
        {
            const Json& ozone = block.at("ozone");
            ValidateFields(ozone, {"absorptionPerMeter", "minimumAltitudeKm", "layerWidthKm"});
            readChannels(ozone, "absorptionPerMeter", sky.ozoneAbsorption);
            readFloat(ozone, "minimumAltitudeKm", sky.ozoneMinimumAltitudeKm);
            readFloat(ozone, "layerWidthKm", sky.ozoneLayerWidthKm);
        }

        readFloat(block, "multipleScattering", sky.multipleScattering);
        readFlag(block, "atmosphericScattering", sky.atmosphericScattering);
        readFlag(block, "showGroundBelowHorizon", sky.showGroundBelowHorizon);
        readFlag(block, "sampleBelowHorizon", sky.sampleBelowHorizon);

        if(block.contains("intensity"))
        {
            const Json& intensity = block.at("intensity");
            ValidateFields(intensity, {"mode", "exposureCompensation", "multiplier"});

            if(intensity.contains("mode"))
            {
                sky.intensityMode = static_cast<PhysicalSkyIntensityMode>(ReadPhysicalSkyChoice(intensity.at("mode"),
                    "intensity mode", {"exposure", "multiplier"}));
            }

            readFloat(intensity, "exposureCompensation", sky.exposureCompensation);
            readFloat(intensity, "multiplier", sky.multiplier);
        }

        if(block.contains("artisticOverrides"))
        {
            const Json& overrides = block.at("artisticOverrides");
            ValidateFields(overrides, {"colorSaturation", "horizonTint", "zenithTint", "horizonZenithShift"});
            readFloat(overrides, "colorSaturation", sky.colorSaturation);
            readChannels(overrides, "horizonTint", sky.horizonTint);
            readChannels(overrides, "zenithTint", sky.zenithTint);
            readFloat(overrides, "horizonZenithShift", sky.horizonZenithShift);
        }

        if(block.contains("update"))
        {
            const Json& update = block.at("update");
            ValidateFields(update, {"mode", "periodSeconds"});

            if(update.contains("mode"))
            {
                sky.updateMode = static_cast<PhysicalSkyUpdateMode>(ReadPhysicalSkyChoice(update.at("mode"), "update mode",
                    {"onChanged", "onDemand", "realtime"}));
            }

            readFloat(update, "periodSeconds", sky.updatePeriodSeconds);
        }

        // S5: the night sky.
        if(block.contains("night"))
        {
            const Json& night = block.at("night");
            ValidateFields(night, {"intensity", "airglowCdM2", "planetRotationDegrees"});
            readFloat(night, "intensity", sky.nightSkyIntensity);
            readFloat(night, "airglowCdM2", sky.airglowLuminance);
            readFloat(night, "planetRotationDegrees", sky.planetRotationDegrees);
        }

        // Cloud rebuild K3: the camera clouds' quality (absent: the default).
        if(block.contains("cloudQuality"))
        {
            sky.cloudQuality = static_cast<CloudQuality>(ReadPhysicalSkyChoice(block.at("cloudQuality"), "cloud quality",
                {"low", "medium", "high", "ultra", "reference"}));
        }

        // Powder effect (absent: 0, off).
        readFloat(block, "cloudPowder", sky.cloudPowder);
        readFlag(block, "cloudPowderAllDirections", sky.cloudPowderAllDirections);

        // S5: the cloud layers, bottom to top.
        if(block.contains("clouds"))
        {
            const Json& clouds = block.at("clouds");

            if(!clouds.is_array() || clouds.size() > PhysicalSkySettings::MaximumCloudLayers)
            {
                throw std::runtime_error("Physical sky clouds must be an array of at most 10 layers.");
            }

            for(const Json& entry : clouds)
            {
                ValidateFields(entry, {"kind", "controlMode", "preset", "altitudeKm", "thicknessKm", "coverage", "density", "shape",
                    "lighting", "wind", "castShadows", "coverageMap", "type", "species", "variety"});
                CloudLayerSettings layer;

                if(entry.contains("species"))
                {
                    layer.species = static_cast<CloudSpecies>(ReadPhysicalSkyChoice(entry.at("species"), "cloud species",
                        std::span<const char* const>(CloudSpeciesNames)));
                }

                if(entry.contains("variety"))
                {
                    layer.variety = static_cast<CloudVariety>(ReadPhysicalSkyChoice(entry.at("variety"), "cloud variety",
                        std::span<const char* const>(CloudVarietyNames)));
                }

                if(entry.contains("type"))
                {
                    // The shared name table (PhysicalSkySettings.h): the ten types since 2026-12-16 (names only added).
                    layer.type = static_cast<CloudType>(ReadPhysicalSkyChoice(entry.at("type"), "cloud type",
                        std::span<const char* const>(CloudTypeNames)));
                }

                if(entry.contains("kind"))
                {
                    layer.kind = static_cast<CloudLayerKind>(ReadPhysicalSkyChoice(entry.at("kind"), "cloud layer kind",
                        {"layer", "volumetric"}));
                }

                if(entry.contains("controlMode"))
                {
                    layer.controlMode = static_cast<CloudControlMode>(ReadPhysicalSkyChoice(entry.at("controlMode"),
                        "cloud control mode", {"simple", "advanced", "manual"}));
                }

                if(entry.contains("preset"))
                {
                    if(!entry.at("preset").is_string())
                    {
                        throw std::runtime_error("A cloud layer's preset must be a string.");
                    }

                    layer.preset = entry.at("preset").get<std::string>();
                }

                readFloat(entry, "altitudeKm", layer.altitudeKm);
                readFloat(entry, "thicknessKm", layer.thicknessKm);
                readFloat(entry, "coverage", layer.coverage);
                readFloat(entry, "density", layer.density);

                if(entry.contains("shape"))
                {
                    const Json& shape = entry.at("shape");
                    ValidateFields(shape, {"scaleKm", "detailScaleKm", "erosion", "factor"});
                    readFloat(shape, "scaleKm", layer.shapeScaleKm);
                    readFloat(shape, "detailScaleKm", layer.detailScaleKm);
                    readFloat(shape, "erosion", layer.erosion);
                    readFloat(shape, "factor", layer.shapeFactor);
                }

                if(entry.contains("lighting"))
                {
                    const Json& lighting = entry.at("lighting");
                    ValidateFields(lighting, {"albedo", "phaseForward", "phaseBackward", "phaseBlend", "multipleScattering",
                        "ambientStrength"});
                    readChannels(lighting, "albedo", layer.albedo);
                    readFloat(lighting, "phaseForward", layer.phaseForward);
                    readFloat(lighting, "phaseBackward", layer.phaseBackward);
                    readFloat(lighting, "phaseBlend", layer.phaseBlend);
                    readFloat(lighting, "multipleScattering", layer.multipleScattering);
                    readFloat(lighting, "ambientStrength", layer.ambientStrength);
                }

                if(entry.contains("wind"))
                {
                    const Json& wind = entry.at("wind");
                    ValidateFields(wind, {"directionDegrees", "speedMetersPerSecond"});
                    readFloat(wind, "directionDegrees", layer.windDirectionDegrees);
                    readFloat(wind, "speedMetersPerSecond", layer.windSpeedMetersPerSecond);
                }

                readFlag(entry, "castShadows", layer.castShadows);

                if(entry.contains("coverageMap"))
                {
                    const Json& map = entry.at("coverageMap");
                    ValidateFields(map, {"reference", "extentKm"});

                    if(map.contains("reference"))
                    {
                        if(!map.at("reference").is_string())
                        {
                            throw std::runtime_error("A cloud layer's coverage map reference must be a string.");
                        }

                        layer.coverageMap = map.at("reference").get<std::string>();
                    }

                    readFloat(map, "extentKm", layer.coverageMapExtentKm);
                }

                sky.cloudLayers.push_back(std::move(layer));
            }
        }

        std::string error;

        if(!ValidatePhysicalSkySettings(sky, &error))
        {
            throw std::runtime_error("Invalid physical sky: " + error);
        }

        return sky;
    }

    Json ToJson(const Transform& value)
    {
        return {
            {"position", ToJson(value.position)},
            {"rotation", ToJson(value.rotation)},
            {"scale", ToJson(value.scale)}
        };
    }

    Transform ReadTransform(const Json& value)
    {
        ValidateFields(value, {"position", "rotation", "scale"});
        Transform result;
        result.position = ReadVector3(value.at("position"));
        result.rotation = ReadVector3(value.at("rotation"));
        result.scale = ReadVector3(value.at("scale"));
        return result;
    }

    // ECS phase 3: the descriptor-driven component codec. Component blocks are written and read from their descriptors
    // (SceneEcsComponents.cpp) by DescriptorJson; this table adds what is specific to the scene file: where each block
    // sits, the schema version that introduced it, the error wrapper the reader puts around its faults, and the legacy
    // hooks that hold the migrations needing values a component no longer stores. Messages are the reader's own texts.
    struct ComponentReadState
    {
        std::uint32_t schemaVersion = 0;
        const SceneObjectDocument* object = nullptr;
        std::size_t objectIndex = 0;
        std::vector<LegacyLightValues>* legacyLights = nullptr;
        std::vector<size_t>* camerasWithoutExposure = nullptr;
    };

    struct ComponentCodec
    {
        // The descriptor key ("trigger_collider"); empty for a gate-only step.
        std::string_view key;
        // Gate-only steps: the persisted keys any of which triggers the gate.
        std::array<std::string_view, 3> gateKeys{};
        // A block from a scene older than this is refused with gateMessage.
        std::uint32_t gateVersion = 0;
        std::string_view gateMessage;
        // Whether the gate fault is wrapped like the block's own faults.
        bool gateInsideWrapper = false;
        // Prefixed to every fault of the block ("{id}" expands); empty: faults are reported as they are.
        std::string_view wrapper;
        // The block as it is written now.
        Json (*migrate)(Json block) = nullptr;
        // Keys the data version accepts beyond the descriptor's fields (legacy fields read by afterFields).
        std::span<const std::string_view> (*extraKeys)(std::uint32_t schemaVersion) = nullptr;
        // After the key check, before the value checks.
        void (*afterKeys)(const Json& block, const ComponentReadState& state) = nullptr;
        // After the fields, before the validator. True when the hook validated the value itself.
        bool (*afterFields)(const Json& block, void* component, ComponentReadState& state) = nullptr;
    };

    // Light (legacy units, schema < 14): the range is kept for MigrateLegacyLightUnits and the historical rules apply.
    bool LightLegacyHook(const Json&, void* component, ComponentReadState& state)
    {
        if(state.schemaVersion >= SceneDocument::kPhysicalLightingSchemaVersion)
        {
            return false;
        }

        LightComponent& light = *static_cast<LightComponent*>(component);
        const float legacyRange = light.range;
        // Historical lights always faded to zero at their range.
        light.rangeAttenuation = true;
        ValidateLegacyLightValues(light, legacyRange);

        if(light.type != LightType::Directional)
        {
            state.legacyLights->push_back({state.object->id, legacyRange});
        }

        return true;
    }

    // Camera: cameras authored before exposure existed take the reference exposure once the scene's is known.
    bool CameraExposureHook(const Json& block, void*, ComponentReadState& state)
    {
        if(!block.contains("exposure"))
        {
            state.camerasWithoutExposure->push_back(state.objectIndex);
        }

        return false;
    }

    std::span<const std::string_view> AirMotorExtraKeys(std::uint32_t schemaVersion)
    {
        static constexpr std::string_view EmissionRadius[] = {"emissionRadius"};
        const bool emissionRadiusSchema = schemaVersion >= SceneDocument::kAirMotorEmissionSchemaVersion &&
            schemaVersion < SceneDocument::kAirMotorShapeSchemaVersion;
        return emissionRadiusSchema ? std::span<const std::string_view>(EmissionRadius) : std::span<const std::string_view>{};
    }

    // Air Motor (schema < 22): the emission radius (schema 21; schema 20 had none) becomes the emission shape.
    bool AirMotorLegacyHook(const Json& value, void* component, ComponentReadState& state)
    {
        if(state.schemaVersion >= SceneDocument::kAirMotorShapeSchemaVersion)
        {
            return false;
        }

        AirMotorComponent& motor = *static_cast<AirMotorComponent*>(component);
        const bool emissionSchema = state.schemaVersion >= SceneDocument::kAirMotorEmissionSchemaVersion;
        // Schema 20 had no emission radius: every AIR.3 motor emitted from a point.
        const float legacyEmissionRadius = emissionSchema ? ReadNumber(value.at("emissionRadius"), "Air Motor emission radius") : 0.0f;

        if(!std::isfinite(legacyEmissionRadius) || legacyEmissionRadius < 0.0f || legacyEmissionRadius > AirMotorComponent::MaximumSize)
        {
            throw std::runtime_error("Invalid Air Motor: emission radius must be finite, from 0 to 256 m.");
        }

        if(MigrateLegacyAirMotorEmission(motor, legacyEmissionRadius))
        {
            LogAirMotorReconfiguration(state.object->name, state.object->id, motor.type,
                "schema " + std::to_string(state.schemaVersion));
        }

        return false;
    }

    // Mist Emitter: the mode fields (schema 25) are accepted as keys by every schema from 23, but refused by older scenes.
    void MistModeSchemaHook(const Json& value, const ComponentReadState& state)
    {
        bool modeFields = false;

        for(const char* name : {"mode", "emissionRate", "jetSpeed", "temperatureResponseRate", "targetDensity", "replenishmentRate",
            "fillHeight", "edgeSoftness", "volumeTemperatureRate"})
        {
            modeFields = modeFields || value.contains(name);
        }

        if(modeFields && state.schemaVersion < SceneDocument::kMistEmitterModeSchemaVersion)
        {
            throw std::runtime_error("Mist Emitter modes require scene schema version 25.");
        }
    }

    // In the reader's order: which block's fault is reported first when several are bad.
    // A Streaming Crossing named one level and what it made of it, and held it only while a source was inside or beyond the box. The
    // level moves to the Load list; nothing else of it has a meaning any more.
    Json MigrateStreamingCrossing(Json block)
    {
        if(block.is_object() && (block.contains("level") || block.contains("passThrough")))
        {
            const std::string level = block.value("level", std::string());
            block.erase("level");
            block.erase("passThrough");
            block["load"] = level.empty() ? Json::array() : Json::array({level});
            block["unload"] = Json::array();
        }

        return block;
    }

    const ComponentCodec ComponentCodecs[] = {
        {.key = "physics", .wrapper = "Invalid physics for object {id}: "},
        {.key = "trigger_collider", .gateVersion = SceneDocument::kTriggerColliderSchemaVersion,
            .gateMessage = "Trigger Collider fields require scene schema version 7.", .gateInsideWrapper = true,
            .wrapper = "Invalid trigger collider for object {id}: "},
        {.key = "character_controller", .gateVersion = SceneDocument::kCharacterControllerSchemaVersion,
            .gateMessage = "Character Controller fields require scene schema version 8.",
            .wrapper = "Invalid Character Controller for object {id}: "},
        {.key = "camera", .gateVersion = SceneDocument::kCameraSchemaVersion,
            .gateMessage = "Camera component fields require scene schema version 10.", .wrapper = "Invalid Camera for object {id}: ",
            .afterFields = CameraExposureHook},
        {.key = "light", .gateVersion = SceneDocument::kLightSchemaVersion,
            .gateMessage = "Light component fields require scene schema version 11.", .wrapper = "Invalid Light for object {id}: ",
            .afterFields = LightLegacyHook},
        {.key = "script", .gateVersion = SceneDocument::kScriptSchemaVersion,
            .gateMessage = "Script component fields require scene schema version 15."},
        // Both audio blocks are gated here, ahead of acoustics, as the reader always did; they are read last.
        {.gateKeys = {"audioSource", "audioListener"}, .gateVersion = SceneDocument::kAudioSchemaVersion,
            .gateMessage = "Audio component fields require scene schema version 16."},
        {.key = "acoustics", .gateVersion = SceneDocument::kAcousticsSchemaVersion,
            .gateMessage = "Acoustics fields require scene schema version 18."},
        {.key = "air_motor", .gateVersion = SceneDocument::kAirMotorSchemaVersion,
            .gateMessage = "Air Motors require scene schema version 20.", .extraKeys = AirMotorExtraKeys,
            .afterFields = AirMotorLegacyHook},
        {.key = "mist_emitter", .gateVersion = SceneDocument::kMistEmitterSchemaVersion,
            .gateMessage = "Mist Emitters require scene schema version 23.", .afterKeys = MistModeSchemaHook},
        {.key = "voxel", .gateVersion = SceneDocument::kVoxelSchemaVersion,
            .gateMessage = "Voxel fields require scene schema version 19."},
        {.key = "thread_set", .gateVersion = SceneDocument::kThreadSetSchemaVersion,
            .gateMessage = "Thread Sets require scene schema version 35.", .wrapper = "Invalid Thread Set for object {id}: "},
        {.gateKeys = {"streamingSource", "streamingCrossing", "saveState"}, .gateVersion = SceneDocument::kLevelStreamingSchemaVersion,
            .gateMessage = "Streaming Sources, Streaming Crossings and Save States require scene schema version 38."},
        {.key = "streaming_source"},
        {.key = "streaming_crossing", .migrate = MigrateStreamingCrossing},
        {.key = "save_state"},
        {.key = "probe_volume"},
        {.key = "decal", .wrapper = "Invalid Decal for object {id}: "},
        {.key = "post_volume", .wrapper = "Invalid Post Volume for object {id}: "},
        {.key = "render_options", .wrapper = "Invalid Render Options for object {id}: "},
        {.key = "matter_volume", .wrapper = "Invalid Matter Volume for object {id}: "},
        {.key = "matter_emitter", .wrapper = "Invalid Matter Emitter for object {id}: "},
        {.key = "surface_uv", .wrapper = "Invalid Surface UV for object {id}: "},
        {.key = "matter_surface", .wrapper = "Invalid Matter Surface for object {id}: "},
        {.key = "audio_source"},
        {.key = "audio_listener"},
    };

    // The Camera exposure's descriptor, shared by Camera components and the document's viewport camera.
    const Ecs::StructDescriptor& ExposureDescriptor()
    {
        for(const Ecs::FieldDescriptor& field : SceneEcs::DescriptorFor("camera").fields)
        {
            if(field.name == "exposure")
            {
                return *field.nested;
            }
        }

        throw std::logic_error("The Camera descriptor has no exposure field.");
    }

    void WriteComponents(const SceneObjectDocument& object, Json& block)
    {
        for(const ComponentCodec& codec : ComponentCodecs)
        {
            if(codec.key.empty())
            {
                continue;
            }

            const void* component = SceneEcs::FindDocumentComponentSlot(codec.key)->get(object);

            if(component != nullptr)
            {
                const Ecs::ComponentDescriptor& descriptor = SceneEcs::DescriptorFor(codec.key);
                block[std::string(descriptor.PersistedKey())] = DescriptorJson::Write(descriptor.AsStruct(), component);
            }
        }
    }

    void ReadComponent(const ComponentCodec& codec, const Json& item, SceneObjectDocument& object, ComponentReadState& state)
    {
        const Ecs::ComponentDescriptor& descriptor = SceneEcs::DescriptorFor(codec.key);
        const std::string persistedKey(descriptor.PersistedKey());

        if(!item.contains(persistedKey))
        {
            return;
        }

        const bool gated = state.schemaVersion < codec.gateVersion;

        if(gated && !codec.gateInsideWrapper)
        {
            throw std::runtime_error(std::string(codec.gateMessage));
        }

        const DescriptorJson::Context context{state.schemaVersion, object.id};
        const Ecs::StructDescriptor structure = descriptor.AsStruct();

        try
        {
            if(gated)
            {
                throw std::runtime_error(std::string(codec.gateMessage));
            }

            const Json migrated = codec.migrate != nullptr ? codec.migrate(item.at(persistedKey)) : Json();
            const Json& block = codec.migrate != nullptr ? migrated : item.at(persistedKey);
            DescriptorJson::ValidateKeys(structure, block, state.schemaVersion,
                codec.extraKeys != nullptr ? codec.extraKeys(state.schemaVersion) : std::span<const std::string_view>{});

            if(codec.afterKeys != nullptr)
            {
                codec.afterKeys(block, state);
            }

            DescriptorJson::RunChecks(structure, block, context);
            void* component = SceneEcs::FindDocumentComponentSlot(codec.key)->emplace(object);
            DescriptorJson::ReadFields(structure, block, component, context);
            const bool validated = codec.afterFields != nullptr && codec.afterFields(block, component, state);

            if(!validated)
            {
                DescriptorJson::Validate(structure, component, context);
            }
        }
        catch(const std::exception& exception)
        {
            if(codec.wrapper.empty())
            {
                throw;
            }

            throw std::runtime_error(DescriptorJson::Expand(codec.wrapper, context) + exception.what());
        }
    }

    void ReadComponents(const Json& item, SceneObjectDocument& object, ComponentReadState& state)
    {
        for(const ComponentCodec& codec : ComponentCodecs)
        {
            if(!codec.key.empty())
            {
                ReadComponent(codec, item, object, state);
                continue;
            }

            const bool present = std::ranges::any_of(codec.gateKeys, [&](std::string_view key)
            {
                return !key.empty() && item.contains(std::string(key));
            });

            if(present && state.schemaVersion < codec.gateVersion)
            {
                throw std::runtime_error(std::string(codec.gateMessage));
            }
        }
    }


    Json ToJson(const SceneDocument& document)
    {
        Json objects = Json::array();

        for (const SceneObjectDocument& object : document.objects)
        {
            // Schema 9 writes parentID on every object: "" is a root. Only authored local TRS
            // is persisted; derived world matrices are never written.
            objects.push_back({
                {"id", object.id},
                {"parentID", object.parentID},
                {"name", object.name},
                {"transform", ToJson(object.transform)},
                {"meshReference", object.meshReference},
                {"materialReference", object.materialReference}
            });

            if(!object.materialSlotBindings.empty())
            {
                Json bindings = Json::array();

                for(const auto& [slotID, reference] : object.materialSlotBindings)
                {
                    bindings.push_back({{"slotID", slotID}, {"materialReference", reference}});
                }

                objects.back()["materialSlotBindings"] = std::move(bindings);
            }

            WriteComponents(object, objects.back());
        }

        const auto& camera = document.camera;


        Json scene = {
            {"schemaVersion", SceneDocument::kSchemaVersion},
            {"kind", document.kind == SceneKind::World ? "world" : "local"},
            {"id", document.id},
            {"name", document.name},
            {"environmentReference",document.environmentReference},
            {"objects", std::move(objects)},
            {"camera", {
                {"position", ToJson(camera.position)},
                {"target", ToJson(camera.target)},
                {"verticalFov", camera.verticalFov},
                {"aspectRatio", camera.aspectRatio},
                {"nearPlane", camera.nearPlane},
                {"farPlane", camera.farPlane},
                {"exposure", DescriptorJson::Write(ExposureDescriptor(), &camera.exposure)}
            }},
            {"lightingSettings", {{"referenceEV100", document.lightingSettings.referenceEV100},
                {"environmentLuminanceScale", document.lightingSettings.environmentLuminanceScale}}}
        };

        // Physical sky S4: only a rotated HDRI writes its yaw, so other documents are unchanged.
        if(document.lightingSettings.environmentRotationDegrees != 0.0f)
        {
            scene["lightingSettings"]["environmentRotationDegrees"] = document.lightingSettings.environmentRotationDegrees;
        }

        // W2: a Local Level always states its owner (null when unassigned); a World always lists its members.
        if(document.kind == SceneKind::Local)
        {
            scene["owningWorld"] = document.owningWorld.empty() ? Json(nullptr) : Json(document.owningWorld);
            const auto& overrides = document.environmentOverrides;
            scene["environmentOverrides"] = {{"sky", overrides.sky}, {"exposure", overrides.exposure}, {"haze", overrides.haze},
                {"mist", overrides.mist}, {"airEnvironment", overrides.airEnvironment}, {"wind", overrides.wind}};
        }
        else
        {
            Json members = Json::array();

            for(const auto& member : document.members)
            {
                Json entry = {{"level", member.level}, {"placement", {{"position", ToJson(member.placement.position)},
                    {"rotation", ToJson(member.placement.rotation)}}}};

                if(member.streaming != LevelStreamingSettings{})
                {
                    entry["streaming"] = ToJson(member.streaming);
                }

                members.push_back(std::move(entry));
            }

            scene["members"] = std::move(members);

            if(document.levelStreaming != WorldStreamingSettings{})
            {
                scene["levelStreaming"] = ToJson(document.levelStreaming);
            }
        }

        if(document.voxelBake)
        {
            const VoxelBakeSettings& bake = *document.voxelBake;
            scene["voxelBake"] = {
                {"baseExponent", bake.baseExponent},
                {"regionBricks", bake.regionBricks},
                {"narrowBand", bake.narrowBand},
                {"coarseClamp", bake.coarseClamp},
                {"manifest", bake.manifestReference}
            };
        }

        // AIR.4F F4.4.1: every field, so a saved scene never depends on the defaults of a later version.
        if(document.mistRendering)
        {
            const MistRenderSettings& mist = *document.mistRendering;
            scene["mistRendering"] = {
                {"opacity", mist.opacity},
                {"worley", {{"enabled", mist.detail}, {"strength", mist.detailStrength}, {"scale", mist.detailScale}}},
                {"curl", {{"enabled", mist.curl}, {"strength", mist.curlStrength}, {"scale", mist.curlScale}, {"flowInfluence", mist.curlFlow}}},
                {"wisps", {{"enabled", mist.wisps}, {"strength", mist.wispStrength}, {"scale", mist.wispScale}}},
                {"densityDetail", {{"enabled", mist.densityDetail}, {"strength", mist.densityDetailStrength}}},
                {"billows", {{"mode", mist.detailMode == MistDetailMode::Billows ? "billows" : "worley"}, {"strength", mist.billowStrength},
                    {"still", mist.billowStill}, {"scale", mist.billowScale}}},
                {"water", {{"dropletSize", mist.dropletSize}}},
                {"lighting", {{"enabled", mist.lighting}, {"sunShadows", mist.sunShadows}, {"scattering", mist.scattering},
                    {"anisotropy", mist.anisotropy}, {"ambient", mist.ambient}, {"scatteringTint", mist.scatteringTint},
                    {"multipleScattering", mist.multipleScattering}, {"indirectScattering", mist.indirectScattering},
                    {"ambientScale", mist.ambientScale}, {"multipleScatteringOctaves", mist.multipleScatteringOctaves}}},
                {"nearClearance", {{"distance", mist.nearDistance}, {"transition", mist.nearTransition}}}
            };
        }

        // AIR.4F F4.5.1b: every field, as for mistRendering.
        if(document.airEnvironment)
        {
            scene["airEnvironment"] = {
                {"ambientTemperature", document.airEnvironment->ambientTemperature},
                {"relaxationTime", document.airEnvironment->relaxationTime},
                {"humidity", document.airEnvironment->humidity},
                {"relativeHumidity", document.airEnvironment->relativeHumidity}
            };
        }

        // R1.1: every field, as for airEnvironment.
        if(document.airSimulation)
        {
            const AirSimulationSettings& simulation = *document.airSimulation;
            scene["airSimulation"] = {
                {"enabled", simulation.enabled},
                {"pressureProjection", simulation.pressureProjection},
                {"buoyancy", simulation.buoyancy},
                {"buoyancyGravity", simulation.buoyancyGravity},
                {"maximumStepsPerFrame", simulation.maximumStepsPerFrame},
                {"ambientVelocity", ToJson(simulation.ambientVelocity)},
                {"dampingRate", simulation.dampingRate},
                {"maximumMotorSpeed", simulation.maximumMotorSpeed},
                {"mistDissipationRate", simulation.mistDissipationRate},
                {"movingSolids", simulation.movingSolids}
            };

            // Foliage wind (schema 36): only when not the default.
            if(simulation.gustStrength != AirSimulationSettings::DefaultGustStrength)
            {
                scene["airSimulation"]["gustStrength"] = simulation.gustStrength;
            }

            if(simulation.gustSize != AirSimulationSettings::DefaultGustSize)
            {
                scene["airSimulation"]["gustSize"] = simulation.gustSize;
            }

            if(simulation.canopyShelter != AirSimulationSettings::DefaultCanopyShelter)
            {
                scene["airSimulation"]["canopyShelter"] = simulation.canopyShelter;
            }
        }

        // AIR.4F.2d.3: every field.
        if(document.environmentalHaze)
        {
            const EnvironmentalHazeSettings& haze = *document.environmentalHaze;
            scene["environmentalHaze"] = {
                {"enabled", haze.enabled},
                {"attenuationDistance", haze.attenuationDistance},
                {"color", haze.color},
                {"nearDistance", haze.nearDistance},
                {"nearTransition", haze.nearTransition},
                {"ambient", haze.ambient},
                {"heightBounds", {{"enabled", haze.heightBounds}, {"baseHeight", haze.baseHeight}, {"maxHeight", haze.maxHeight},
                    {"transition", haze.heightTransition}}}
            };
        }

        // Physical sky S0: the block exists only for a stored sky type or physical sky, so a scene that never chose either keeps
        // exactly its earlier content (and its type stays derived from the environment reference).
        if(document.skyType || document.physicalSky)
        {
            Json sky = Json::object();

            if(document.skyType)
            {
                sky["type"] = SkyTypeName(*document.skyType);
            }

            if(document.physicalSky)
            {
                sky["physical"] = ToJson(*document.physicalSky);
                AddNightAndClouds(sky["physical"], *document.physicalSky);
            }

            scene["sky"] = std::move(sky);
        }

        // Atmosphere and weather (S-20): only a scene with weather writes the block.
        if(document.weather)
        {
            scene["weather"] = WeatherJson::Write(*document.weather);
        }

        // Post processing: only a scene with its own Look writes the block (fields at their defaults are omitted).
        if(document.postLook)
        {
            scene["postLook"] = DescriptorJson::Write(SceneEcs::PostLookDescriptor(), &*document.postLook);
        }

        return scene;
    }

    SceneDocument FromJson(const Json& value, const LegacyLightingMigrationOptions& migration = {})
    {
        ValidateFields(value, {"schemaVersion", "kind", "owningWorld", "members", "levelStreaming", "environmentOverrides", "id", "name", "camera", "directionalLight", "objects", "environmentReference", "lightingSettings",
            "voxelBake", "mistRendering", "airEnvironment", "airSimulation", "environmentalHaze", "sky", "weather", "postLook"});
        const auto& schemaVersion = value.at("schemaVersion");
        if (!schemaVersion.is_number_integer() ||
            (schemaVersion != SceneDocument::kLegacySchemaVersion &&
             schemaVersion != SceneDocument::kBoxPhysicsSchemaVersion &&
             schemaVersion != SceneDocument::kSphereSchemaVersion &&
             schemaVersion != SceneDocument::kCapsuleSchemaVersion &&
             schemaVersion != SceneDocument::kCapsuleRotationSchemaVersion &&
             schemaVersion != SceneDocument::kContactEventsSchemaVersion &&
             schemaVersion != SceneDocument::kTriggerColliderSchemaVersion &&
             schemaVersion != SceneDocument::kCharacterControllerSchemaVersion &&
             schemaVersion != SceneDocument::kHierarchySchemaVersion &&
             schemaVersion != SceneDocument::kCameraSchemaVersion &&
             schemaVersion != SceneDocument::kLightSchemaVersion &&
             schemaVersion != SceneDocument::kEnvironmentNoneSchemaVersion &&
             schemaVersion != SceneDocument::kObjectLightingSchemaVersion &&
             schemaVersion != SceneDocument::kPhysicalLightingSchemaVersion &&
             schemaVersion != SceneDocument::kScriptSchemaVersion &&
             schemaVersion != SceneDocument::kAudioSchemaVersion &&
             schemaVersion != SceneDocument::kColliderScaleSchemaVersion &&
             schemaVersion != SceneDocument::kAcousticsSchemaVersion &&
             schemaVersion != SceneDocument::kVoxelSchemaVersion &&
             schemaVersion != SceneDocument::kAirMotorSchemaVersion &&
             schemaVersion != SceneDocument::kAirMotorEmissionSchemaVersion &&
             schemaVersion != SceneDocument::kAirMotorShapeSchemaVersion &&
             schemaVersion != SceneDocument::kMistEmitterSchemaVersion &&
             schemaVersion != SceneDocument::kMistRenderingSchemaVersion &&
             schemaVersion != SceneDocument::kMistEmitterModeSchemaVersion &&
             schemaVersion != SceneDocument::kAirSimulationSchemaVersion &&
             schemaVersion != SceneDocument::kMovingSolidParticipationSchemaVersion &&
             schemaVersion != SceneDocument::kSceneKindSchemaVersion &&
             schemaVersion != SceneDocument::kMembershipSchemaVersion &&
             schemaVersion != SceneDocument::kEnvironmentOverridesSchemaVersion &&
             schemaVersion != SceneDocument::kPhysicalSkySchemaVersion &&
             schemaVersion != SceneDocument::kLightAtmosphereSchemaVersion &&
             schemaVersion != SceneDocument::kHdriRotationSchemaVersion &&
             schemaVersion != SceneDocument::kCloudSchemaVersion &&
             schemaVersion != SceneDocument::kThreadSetSchemaVersion &&
             schemaVersion != SceneDocument::kWindGustSchemaVersion &&
             schemaVersion != SceneDocument::kWeatherSchemaVersion &&
             schemaVersion != SceneDocument::kLevelStreamingSchemaVersion))
        {
            throw std::runtime_error("Unsupported scene schema version.");
        }
        const bool legacySchema = schemaVersion == SceneDocument::kLegacySchemaVersion;
        const bool hierarchySchema = schemaVersion.get<std::uint32_t>() >= SceneDocument::kHierarchySchemaVersion;
        SceneDocument result;

        // Transitional readers preserve protected project content. New saves write v13;
        // no migration is written to disk merely by loading a historical document.
        result.id = value.at("id").get<std::string>();

        // W1.1: from schema 28 the kind is explicit and the id is a canonical GUID. Older documents are Local Levels whose id is kept
        // exactly as written (never canonicalized on load; only migration changes it).
        if(schemaVersion.get<std::uint32_t>() >= SceneDocument::kSceneKindSchemaVersion)
        {
            const auto kind = value.find("kind");

            if(kind == value.end())
            {
                throw std::runtime_error("Scene schema " + std::to_string(SceneDocument::kSceneKindSchemaVersion) +
                    " requires a kind (\"local\" or \"world\").");
            }

            if(!kind->is_string() || (*kind != "local" && *kind != "world"))
            {
                throw std::runtime_error("Invalid scene kind " + kind->dump() + "; expected \"local\" or \"world\".");
            }

            result.kind = *kind == "world" ? SceneKind::World : SceneKind::Local;

            if(!AssetID::Parse(result.id))
            {
                throw std::runtime_error("Scene ID '" + result.id + "' is not a canonical GUID (lowercase 8-4-4-4-12 hex), "
                    "required from scene schema " + std::to_string(SceneDocument::kSceneKindSchemaVersion) + ".");
            }
        }
        else if(value.contains("kind"))
        {
            throw std::runtime_error("Unsupported scene field: kind (introduced in scene schema " +
                std::to_string(SceneDocument::kSceneKindSchemaVersion) + ").");
        }

        // W2: membership. From schema 29 a Local Level states its owning World (a GUID or null) and a World lists its members;
        // the other kind's field is refused. Earlier documents carry neither.
        if(schemaVersion.get<std::uint32_t>() >= SceneDocument::kMembershipSchemaVersion)
        {
            const char* const required = result.kind == SceneKind::World ? "members" : "owningWorld";
            const char* const forbidden = result.kind == SceneKind::World ? "owningWorld" : "members";

            if(result.kind == SceneKind::Local && value.contains("levelStreaming"))
            {
                throw std::runtime_error("A Local Level cannot have \"levelStreaming\".");
            }

            if(!value.contains(required))
            {
                throw std::runtime_error(std::string("Scene schema ") + std::to_string(SceneDocument::kMembershipSchemaVersion) +
                    " requires \"" + required + "\" in a " + (result.kind == SceneKind::World ? "World." : "Local Level."));
            }

            if(value.contains(forbidden))
            {
                throw std::runtime_error(std::string("A ") + (result.kind == SceneKind::World ? "World" : "Local Level") +
                    " cannot have \"" + forbidden + "\".");
            }

            if(result.kind == SceneKind::Local)
            {
                const auto& owner = value.at("owningWorld");

                if(!owner.is_null() && !owner.is_string())
                {
                    throw std::runtime_error("owningWorld must be a World's asset ID or null.");
                }

                result.owningWorld = owner.is_null() ? std::string{} : owner.get<std::string>();

                if(owner.is_string() && !AssetID::Parse(result.owningWorld))
                {
                    throw std::runtime_error("owningWorld '" + result.owningWorld + "' is not a canonical GUID.");
                }
            }
            else
            {
                const auto& members = value.at("members");

                if(!members.is_array())
                {
                    throw std::runtime_error("members must be an array.");
                }

                std::size_t notByDistance = 0;

                for(const auto& item : members)
                {
                    ValidateFields(item, {"level", "placement", "streaming"});
                    const auto& placement = item.at("placement");
                    // Placement is translation and rotation only: a scale (or any other field) is refused.
                    ValidateFields(placement, {"position", "rotation"});
                    SceneMembership member;

                    if(!item.at("level").is_string())
                    {
                        throw std::runtime_error("A member's level must be a Local Level's asset ID.");
                    }

                    member.level = item.at("level").get<std::string>();
                    member.placement.position = ReadPlacementTranslation(placement.at("position"));
                    member.placement.rotation = ReadVector3(placement.at("rotation"));

                    if(const auto streaming = item.find("streaming"); streaming != item.end())
                    {
                        if(schemaVersion.get<std::uint32_t>() < SceneDocument::kLevelStreamingSchemaVersion)
                        {
                            throw std::runtime_error("Unsupported scene field: streaming (introduced in scene schema " +
                                std::to_string(SceneDocument::kLevelStreamingSchemaVersion) + ").");
                        }

                        member.streaming = ReadLevelStreaming(*streaming);
                        notByDistance += streaming->value("byDistance", true) ? 0 : 1;
                    }

                    result.members.push_back(std::move(member));
                }

                // A World none of whose levels loaded by distance streams without it. In any other, the levels that did not are the
                // ones its Streaming Crossings name, which load through crossings only.
                result.levelStreaming.byDistance = result.members.empty() || notByDistance < result.members.size();

                if(const auto streaming = value.find("levelStreaming"); streaming != value.end())
                {
                    if(schemaVersion.get<std::uint32_t>() < SceneDocument::kLevelStreamingSchemaVersion)
                    {
                        throw std::runtime_error("Unsupported scene field: levelStreaming (introduced in scene schema " +
                            std::to_string(SceneDocument::kLevelStreamingSchemaVersion) + ").");
                    }

                    result.levelStreaming = ReadWorldStreaming(*streaming);
                }
            }
        }
        else if(value.contains("owningWorld") || value.contains("members"))
        {
            throw std::runtime_error("Unsupported scene field: owningWorld/members (introduced in scene schema " +
                std::to_string(SceneDocument::kMembershipSchemaVersion) + ").");
        }

        // W3: a Local Level's six environment override switches, required from schema 30 (exact keys, booleans); Worlds have none.
        // Earlier Local Levels keep the default (every group enabled), which is how they behaved before W3.
        if(schemaVersion.get<std::uint32_t>() >= SceneDocument::kEnvironmentOverridesSchemaVersion && result.kind == SceneKind::Local)
        {
            const auto overrides = value.find("environmentOverrides");

            if(overrides == value.end())
            {
                throw std::runtime_error("Scene schema " + std::to_string(SceneDocument::kEnvironmentOverridesSchemaVersion) +
                    " requires \"environmentOverrides\" in a Local Level.");
            }

            ValidateFields(*overrides, {"sky", "exposure", "haze", "mist", "airEnvironment", "wind"});
            const auto flag = [&](const char* name)
            {
                const auto found = overrides->find(name);

                if(found == overrides->end() || !found->is_boolean())
                {
                    throw std::runtime_error(std::string("environmentOverrides.") + name + " must be true or false.");
                }

                return found->get<bool>();
            };

            result.environmentOverrides = {flag("sky"), flag("exposure"), flag("haze"), flag("mist"), flag("airEnvironment"), flag("wind")};
        }
        else if(value.contains("environmentOverrides"))
        {
            throw std::runtime_error(result.kind == SceneKind::World ? "A World cannot have \"environmentOverrides\"." :
                "Unsupported scene field: environmentOverrides (introduced in scene schema " +
                std::to_string(SceneDocument::kEnvironmentOverridesSchemaVersion) + ").");
        }

        result.name = value.at("name").get<std::string>();
        result.environmentReference=value.value("environmentReference",std::string{});

        // Physical sky S0 (schema 31): the optional sky block. Without it (or without its type) the type stays derived from the
        // environment reference exactly as every earlier scene rendered (DeriveSkyType); nothing is converted.
        if(value.contains("sky"))
        {
            if(schemaVersion.get<std::uint32_t>() < SceneDocument::kPhysicalSkySchemaVersion)
            {
                throw std::runtime_error("The sky block requires scene schema version " +
                    std::to_string(SceneDocument::kPhysicalSkySchemaVersion) + ".");
            }

            const Json& sky = value.at("sky");
            ValidateFields(sky, {"type", "physical"});

            if(sky.contains("type"))
            {
                result.skyType = ReadSkyType(sky.at("type"));
            }

            if(sky.contains("physical"))
            {
                result.physicalSky = ReadPhysicalSky(sky.at("physical"), schemaVersion.get<std::uint32_t>());
            }
        }

        // Post processing: the level's Look (optional block, any schema; missing fields keep their defaults).
        if(value.contains("postLook"))
        {
            PostLook look;
            DescriptorJson::ReadStruct(SceneEcs::PostLookDescriptor(), value.at("postLook"), &look,
                DescriptorJson::Context{schemaVersion.get<std::uint32_t>(), {}});
            result.postLook = std::move(look);
        }

        if(value.contains("weather"))
        {
            if(schemaVersion.get<std::uint32_t>() < SceneDocument::kWeatherSchemaVersion)
            {
                throw std::runtime_error("The weather block requires scene schema version " +
                    std::to_string(SceneDocument::kWeatherSchemaVersion) + ".");
            }

            result.weather = WeatherJson::Read(value.at("weather"));
        }

        if(value.contains("voxelBake"))
        {
            if(schemaVersion.get<std::uint32_t>() < SceneDocument::kVoxelSchemaVersion)
            {
                throw std::runtime_error("Voxel bake settings require scene schema version 19.");
            }

            const Json& voxelBake = value.at("voxelBake");
            ValidateFields(voxelBake, {"baseExponent", "regionBricks", "narrowBand", "coarseClamp", "manifest"});
            VoxelBakeSettings bake;
            bake.baseExponent = voxelBake.at("baseExponent").get<std::int32_t>();
            bake.regionBricks = voxelBake.at("regionBricks").get<std::uint32_t>();
            bake.narrowBand = voxelBake.at("narrowBand").get<std::uint32_t>();
            bake.coarseClamp = voxelBake.at("coarseClamp").get<std::uint32_t>();
            bake.manifestReference = voxelBake.at("manifest").get<std::string>();
            std::string voxelError;

            if(!ValidateVoxelBakeSettings(bake, &voxelError))
            {
                throw std::runtime_error("Invalid voxel bake settings: " + voxelError);
            }

            result.voxelBake = std::move(bake);
        }

        // AIR.4F F4.4.1: a missing field keeps its default; a value that is not a finite number (or not a boolean) keeps the default
        // too, and a number out of its range is clamped, so no file can hand the renderer an invalid constant.
        if(value.contains("mistRendering"))
        {
            if(schemaVersion.get<std::uint32_t>() < SceneDocument::kMistRenderingSchemaVersion)
            {
                throw std::runtime_error("Mist rendering settings require scene schema version 24.");
            }

            const Json& block = value.at("mistRendering");

            if(!block.is_object())
            {
                throw std::runtime_error("Mist rendering settings must be an object.");
            }

            // AIR.4F F4.4.2 added "wisps" and F4.4.2e "densityDetail" to the schema 24 block (absent: off, as before).
            // AIR.4F.2d.3b added "nearClearance" (absent: off).
            // AIR humidity H1 added "billows" (absent: the Worley detail mode, so an existing scene keeps its look).
            // AIR humidity H2 added "water" (absent: the default droplet size; scenes before H2 hold no liquid water).
            ValidateFields(block, {"opacity", "worley", "curl", "wisps", "densityDetail", "billows", "water", "lighting", "nearClearance"});
            MistRenderSettings mist;
            mist.detailMode = MistDetailMode::Worley;
            const auto readNumber = [](const Json& group, const char* key, float& target)
            {
                if(group.contains(key) && group.at(key).is_number())
                {
                    target = group.at(key).get<float>();
                }
            };
            const auto readFlag = [](const Json& group, const char* key, bool& target)
            {
                if(group.contains(key) && group.at(key).is_boolean())
                {
                    target = group.at(key).get<bool>();
                }
            };
            const auto readGroup = [&](const char* key, std::initializer_list<std::string_view> fields) -> const Json*
            {
                if(!block.contains(key))
                {
                    return nullptr;
                }

                if(!block.at(key).is_object())
                {
                    throw std::runtime_error(std::string("Mist rendering '") + key + "' must be an object.");
                }

                ValidateFields(block.at(key), fields);
                return &block.at(key);
            };

            readNumber(block, "opacity", mist.opacity);

            if(const Json* worley = readGroup("worley", {"enabled", "strength", "scale"}))
            {
                readFlag(*worley, "enabled", mist.detail);
                readNumber(*worley, "strength", mist.detailStrength);
                readNumber(*worley, "scale", mist.detailScale);
            }

            if(const Json* curl = readGroup("curl", {"enabled", "strength", "scale", "flowInfluence"}))
            {
                readFlag(*curl, "enabled", mist.curl);
                readNumber(*curl, "strength", mist.curlStrength);
                readNumber(*curl, "scale", mist.curlScale);
                readNumber(*curl, "flowInfluence", mist.curlFlow);
            }

            if(const Json* wisps = readGroup("wisps", {"enabled", "strength", "scale"}))
            {
                readFlag(*wisps, "enabled", mist.wisps);
                readNumber(*wisps, "strength", mist.wispStrength);
                readNumber(*wisps, "scale", mist.wispScale);
            }

            if(const Json* densityDetail = readGroup("densityDetail", {"enabled", "strength"}))
            {
                readFlag(*densityDetail, "enabled", mist.densityDetail);
                readNumber(*densityDetail, "strength", mist.densityDetailStrength);
            }

            if(const Json* billows = readGroup("billows", {"mode", "strength", "still", "scale"}))
            {
                if(billows->contains("mode") && billows->at("mode").is_string())
                {
                    mist.detailMode = billows->at("mode").get<std::string>() == "billows" ? MistDetailMode::Billows : MistDetailMode::Worley;
                }

                readNumber(*billows, "strength", mist.billowStrength);
                readNumber(*billows, "still", mist.billowStill);
                readNumber(*billows, "scale", mist.billowScale);
            }

            if(const Json* water = readGroup("water", {"dropletSize"}))
            {
                readNumber(*water, "dropletSize", mist.dropletSize);
            }

            // AIR.4F.2d.2 added "scatteringTint" (three numbers) and "multipleScattering", AIR.4F.2d.3e "indirectScattering"; absent,
            // their neutral defaults (so an older scene keeps its look). AIR humidity H0 added "ambientScale" and
            // "multipleScatteringOctaves"; absent, their defaults (1: the mean light that arrives, and the octaves on).
            if(const Json* lighting = readGroup("lighting", {"enabled", "sunShadows", "scattering", "anisotropy", "ambient", "scatteringTint",
                "multipleScattering", "indirectScattering", "ambientScale", "multipleScatteringOctaves"}))
            {
                readFlag(*lighting, "enabled", mist.lighting);
                readFlag(*lighting, "sunShadows", mist.sunShadows);
                readNumber(*lighting, "scattering", mist.scattering);
                readNumber(*lighting, "anisotropy", mist.anisotropy);
                readNumber(*lighting, "ambient", mist.ambient);
                readNumber(*lighting, "multipleScattering", mist.multipleScattering);
                readNumber(*lighting, "indirectScattering", mist.indirectScattering);
                readNumber(*lighting, "ambientScale", mist.ambientScale);
                readNumber(*lighting, "multipleScatteringOctaves", mist.multipleScatteringOctaves);

                // Like every number in the block, a malformed tint keeps its default rather than failing the load.
                if(lighting->contains("scatteringTint") && lighting->at("scatteringTint").is_array() && lighting->at("scatteringTint").size() == 3)
                {
                    for(std::size_t channel = 0; channel < 3; ++channel)
                    {
                        const Json& value = lighting->at("scatteringTint")[channel];

                        if(value.is_number())
                        {
                            mist.scatteringTint[channel] = value.get<float>();
                        }
                    }
                }
            }

            if(const Json* clearance = readGroup("nearClearance", {"distance", "transition"}))
            {
                readNumber(*clearance, "distance", mist.nearDistance);
                readNumber(*clearance, "transition", mist.nearTransition);
            }

            result.mistRendering = SanitizeMistRenderSettings(mist);
        }

        // AIR.4F F4.5.1b: the air environment, in schema 24 files (as F4.4.2 added "wisps"). A missing field keeps its default; a value
        // that is not a number, or is out of range, refuses the scene (it drives the simulation, so it is never silently changed).
        // AIR.4F.2d.3: the environmental haze (schema 25). Missing fields keep their defaults; invalid values are refused.
        if(value.contains("environmentalHaze"))
        {
            if(schemaVersion.get<std::uint32_t>() < SceneDocument::kMistEmitterModeSchemaVersion)
            {
                throw std::runtime_error("Environmental haze requires scene schema version 25.");
            }

            const Json& block = value.at("environmentalHaze");

            if(!block.is_object())
            {
                throw std::runtime_error("Environmental haze must be an object.");
            }

            ValidateFields(block, {"enabled", "attenuationDistance", "color", "nearDistance", "nearTransition", "ambient", "heightBounds"});
            EnvironmentalHazeSettings haze;
            // AIR.4F.2d.3a: a block saved before the ambient contribution existed scattered the sun alone, and keeps doing so.
            haze.ambient = 0.0f;

            if(block.contains("enabled"))
            {
                if(!block.at("enabled").is_boolean())
                {
                    throw std::runtime_error("Environmental haze 'enabled' must be a boolean.");
                }

                haze.enabled = block.at("enabled").get<bool>();
            }

            if(block.contains("attenuationDistance"))
            {
                haze.attenuationDistance = ReadNumber(block.at("attenuationDistance"), "Fog attenuation distance");
            }

            if(block.contains("color"))
            {
                const Json& color = block.at("color");

                if(!color.is_array() || color.size() != 3)
                {
                    throw std::runtime_error("Haze color must be three numbers.");
                }

                for(std::size_t channel = 0; channel < 3; ++channel)
                {
                    haze.color[channel] = ReadNumber(color[channel], "Haze color");
                }
            }

            if(block.contains("nearDistance"))
            {
                haze.nearDistance = ReadNumber(block.at("nearDistance"), "Near fog distance");
            }

            if(block.contains("nearTransition"))
            {
                haze.nearTransition = ReadNumber(block.at("nearTransition"), "Near fog transition");
            }

            if(block.contains("ambient"))
            {
                haze.ambient = ReadNumber(block.at("ambient"), "Haze ambient contribution");
            }

            // AIR.4F.2d.3b: the height bounds (absent: off). Every block written since has the group, so its absence also marks a block
            // from before the clearances were separated.
            const bool sharedClearance = !block.contains("heightBounds");

            if(!sharedClearance)
            {
                const Json& bounds = block.at("heightBounds");

                if(!bounds.is_object())
                {
                    throw std::runtime_error("Haze height bounds must be an object.");
                }

                ValidateFields(bounds, {"enabled", "baseHeight", "maxHeight", "transition"});

                if(bounds.contains("enabled"))
                {
                    if(!bounds.at("enabled").is_boolean())
                    {
                        throw std::runtime_error("Haze height bounds 'enabled' must be a boolean.");
                    }

                    haze.heightBounds = bounds.at("enabled").get<bool>();
                }

                if(bounds.contains("baseHeight"))
                {
                    haze.baseHeight = ReadNumber(bounds.at("baseHeight"), "Haze base height");
                }

                if(bounds.contains("maxHeight"))
                {
                    haze.maxHeight = ReadNumber(bounds.at("maxHeight"), "Haze max height");
                }

                if(bounds.contains("transition"))
                {
                    haze.heightTransition = ReadNumber(bounds.at("transition"), "Haze height transition");
                }
            }

            std::string hazeError;

            if(!ValidateEnvironmentalHazeSettings(haze, &hazeError))
            {
                throw std::runtime_error("Invalid environmental haze: " + hazeError);
            }

            result.environmentalHaze = haze;

            // Before AIR.4F.2d.3b the haze block's clearance also cleared the AIR mist. Such a scene keeps that look: the AIR mist gets
            // the same clearance (its rendering block is created with the defaults if the scene had none).
            if(sharedClearance && haze.nearDistance > 0.0f)
            {
                MistRenderSettings mist = result.mistRendering.value_or(MistRenderSettings{});
                mist.nearDistance = haze.nearDistance;
                mist.nearTransition = haze.nearTransition;
                result.mistRendering = SanitizeMistRenderSettings(mist);
            }
        }

        if(value.contains("airEnvironment"))
        {
            if(schemaVersion.get<std::uint32_t>() < SceneDocument::kMistRenderingSchemaVersion)
            {
                throw std::runtime_error("Air environment settings require scene schema version 24.");
            }

            const Json& block = value.at("airEnvironment");

            if(!block.is_object())
            {
                throw std::runtime_error("Air environment settings must be an object.");
            }

            // AIR humidity H2 added "humidity" and "relativeHumidity"; absent, their defaults (humidity on, 0.6).
            ValidateFields(block, {"ambientTemperature", "relaxationTime", "humidity", "relativeHumidity"});
            AirEnvironmentSettings environment;

            if(block.contains("humidity"))
            {
                if(!block.at("humidity").is_boolean())
                {
                    throw std::runtime_error("Air environment humidity must be true or false.");
                }

                environment.humidity = block.at("humidity").get<bool>();
            }

            if(block.contains("relativeHumidity"))
            {
                environment.relativeHumidity = ReadNumber(block.at("relativeHumidity"), "Relative humidity");
            }

            if(block.contains("ambientTemperature"))
            {
                environment.ambientTemperature = ReadNumber(block.at("ambientTemperature"), "Ambient temperature");
            }

            if(block.contains("relaxationTime"))
            {
                environment.relaxationTime = ReadNumber(block.at("relaxationTime"), "Thermal relaxation time");
            }

            std::string environmentError;

            if(!ValidateAirEnvironmentSettings(environment, &environmentError))
            {
                throw std::runtime_error("Invalid air environment: " + environmentError);
            }

            result.airEnvironment = environment;
        }

        // R1.1: missing fields keep their defaults; unknown fields, wrong types and out-of-range values refuse the scene.
        if(value.contains("airSimulation"))
        {
            if(schemaVersion.get<std::uint32_t>() < SceneDocument::kAirSimulationSchemaVersion)
            {
                throw std::runtime_error("AIR simulation settings require scene schema version 26.");
            }

            const Json& block = value.at("airSimulation");

            if(!block.is_object())
            {
                throw std::runtime_error("AIR simulation settings must be an object.");
            }

            // R1.5: movingSolids exists from schema 27; a schema 26 block carrying it is refused, as any unknown field.
            // Foliage wind: gustStrength, gustSize and canopyShelter exist from schema 36.
            if(schemaVersion.get<std::uint32_t>() >= SceneDocument::kWindGustSchemaVersion)
            {
                ValidateFields(block, {"enabled", "pressureProjection", "buoyancy", "buoyancyGravity", "maximumStepsPerFrame",
                    "ambientVelocity", "dampingRate", "maximumMotorSpeed", "mistDissipationRate", "movingSolids", "gustStrength",
                    "gustSize", "canopyShelter"});
            }
            else if(schemaVersion.get<std::uint32_t>() >= SceneDocument::kMovingSolidParticipationSchemaVersion)
            {
                ValidateFields(block, {"enabled", "pressureProjection", "buoyancy", "buoyancyGravity", "maximumStepsPerFrame",
                    "ambientVelocity", "dampingRate", "maximumMotorSpeed", "mistDissipationRate", "movingSolids"});
            }
            else
            {
                ValidateFields(block, {"enabled", "pressureProjection", "buoyancy", "buoyancyGravity", "maximumStepsPerFrame",
                    "ambientVelocity", "dampingRate", "maximumMotorSpeed", "mistDissipationRate"});
            }

            AirSimulationSettings simulation;

            const auto readFlag = [&](const char* field, bool& target)
            {
                if(!block.contains(field))
                {
                    return;
                }

                if(!block.at(field).is_boolean())
                {
                    throw std::runtime_error(std::string("AIR simulation ") + field + " must be a boolean.");
                }

                target = block.at(field).get<bool>();
            };
            const auto readFloat = [&](const char* field, float& target)
            {
                if(block.contains(field))
                {
                    target = ReadNumber(block.at(field), field);
                }
            };

            readFlag("enabled", simulation.enabled);
            readFlag("pressureProjection", simulation.pressureProjection);
            readFlag("buoyancy", simulation.buoyancy);
            readFlag("movingSolids", simulation.movingSolids);
            readFloat("buoyancyGravity", simulation.buoyancyGravity);
            readFloat("dampingRate", simulation.dampingRate);
            readFloat("maximumMotorSpeed", simulation.maximumMotorSpeed);
            readFloat("mistDissipationRate", simulation.mistDissipationRate);
            readFloat("gustStrength", simulation.gustStrength);
            readFloat("gustSize", simulation.gustSize);
            readFloat("canopyShelter", simulation.canopyShelter);

            if(block.contains("maximumStepsPerFrame"))
            {
                if(!block.at("maximumStepsPerFrame").is_number_integer())
                {
                    throw std::runtime_error("AIR simulation maximumStepsPerFrame must be an integer.");
                }

                // Read wide, so a huge value is refused by validation instead of wrapping into range.
                const std::int64_t steps = block.at("maximumStepsPerFrame").get<std::int64_t>();
                simulation.maximumStepsPerFrame = steps == 1 || steps == 2 ? static_cast<int>(steps) : 0;
            }

            if(block.contains("ambientVelocity"))
            {
                simulation.ambientVelocity = ReadVector3(block.at("ambientVelocity"));
            }

            std::string simulationError;

            if(!ValidateAirSimulationSettings(simulation, &simulationError))
            {
                throw std::runtime_error("Invalid AIR simulation settings: " + simulationError);
            }

            result.airSimulation = simulation;
        }

        const Json& camera = value.at("camera");
        ValidateFields(camera, {"position", "target", "verticalFov", "aspectRatio", "nearPlane", "farPlane", "exposure"});
        const bool viewportExposure = camera.contains("exposure");
        if(viewportExposure)
        {
            const DescriptorJson::Context exposureContext{schemaVersion.get<std::uint32_t>(), {}};
            DescriptorJson::ReadStruct(ExposureDescriptor(), camera.at("exposure"), &result.camera.exposure, exposureContext);
        }
        std::vector<size_t> camerasWithoutExposure;
        result.camera.position = ReadVector3(camera.at("position"));
        result.camera.target = ReadVector3(camera.at("target"));
        result.camera.verticalFov = ReadNumber(camera.at("verticalFov"), "Camera vertical FOV");
        result.camera.aspectRatio = ReadNumber(camera.at("aspectRatio"), "Camera aspect ratio");
        result.camera.nearPlane = ReadNumber(camera.at("nearPlane"), "Camera near plane");
        result.camera.farPlane = ReadNumber(camera.at("farPlane"), "Camera far plane");

        std::optional<LegacySceneSun> legacySun;
        const bool physicalLighting = schemaVersion.get<std::uint32_t>() >= SceneDocument::kPhysicalLightingSchemaVersion;
        float legacyAmbientStrength = 0.0f;
        std::vector<LegacyLightValues> legacyLights;
        // Current settings/objects take precedence if both representations are present.
        const bool objectLighting = value.contains("lightingSettings") ||
            schemaVersion.get<std::uint32_t>() >= SceneDocument::kObjectLightingSchemaVersion;
        if(physicalLighting)
        {
            const auto& settings = value.at("lightingSettings");
            ValidateFields(settings, {"referenceEV100", "environmentLuminanceScale", "environmentRotationDegrees"});
            result.lightingSettings.referenceEV100 = ReadNumber(settings.at("referenceEV100"), "Reference exposure");
            result.lightingSettings.environmentLuminanceScale =
                ReadNumber(settings.at("environmentLuminanceScale"), "Environment luminance scale");

            if(settings.contains("environmentRotationDegrees"))
            {
                if(schemaVersion.get<std::uint32_t>() < SceneDocument::kHdriRotationSchemaVersion)
                {
                    throw std::runtime_error("HDRI rotation requires scene schema 33.");
                }

                result.lightingSettings.environmentRotationDegrees =
                    ReadNumber(settings.at("environmentRotationDegrees"), "HDRI rotation");
            }
        }
        else if(objectLighting)
        {
            const auto& settings = value.at("lightingSettings");
            ValidateFields(settings, {"ambientStrength"});
            legacyAmbientStrength = ReadNumber(settings.at("ambientStrength"), "Ambient strength");
            if(!std::isfinite(legacyAmbientStrength) || legacyAmbientStrength < 0.0f)
                throw std::runtime_error("Invalid scene ambient strength.");
        }
        else if(value.contains("directionalLight"))
        {
            const Json& light = value.at("directionalLight");
            ValidateFields(light, {"direction", "color", "intensity", "ambientStrength", "angularRadius"});
            legacySun.emplace();
            legacySun->direction = ReadVector3(light.at("direction"));
            legacySun->color = ReadVector3(light.at("color"));
            legacySun->intensity = ReadNumber(light.at("intensity"), "Light intensity");
            legacySun->ambientStrength = ReadNumber(light.at("ambientStrength"), "Ambient strength");
            legacySun->angularRadius = ReadNumber(light.at("angularRadius"), "Angular radius");
        }

        const Json& objects = value.at("objects");

        if (!objects.is_array())
        {
            throw std::runtime_error("Scene objects must be an array.");
        }

        for (const Json& item : objects)
        {
            ValidateFields(item, {"id", "parentID", "name", "transform", "meshReference", "materialReference",
                "materialSlotBindings", "physics", "triggerCollider", "characterController", "camera", "light", "script",
                "audioSource", "audioListener", "acoustics", "probeVolume", "voxel", "airMotor", "mistEmitter", "threadSet",
                "streamingSource", "streamingCrossing", "saveState", "decal", "postVolume", "renderOptions", "matterVolume", "matterEmitter",
                "surfaceUV", "matterSurface"});
            if (legacySchema && item.contains("physics"))
            {
                throw std::runtime_error("Physics fields require scene schema version 2.");
            }

            SceneObjectDocument object;
            object.id = item.at("id").get<std::string>();

            // Versions 1-8 have no parent field and load every object as a root. Version 9
            // requires an explicit string on every object; the whole forest is validated after
            // migration and is never flattened or repaired.
            if(hierarchySchema)
            {
                const auto& parent = item.at("parentID");

                if(!parent.is_string())
                {
                    throw std::runtime_error("parentID must be a string for object: " + object.id);
                }

                object.parentID = parent.get<std::string>();
            }
            else if(item.contains("parentID"))
            {
                throw std::runtime_error("parentID requires scene schema version 9.");
            }

            object.name = item.at("name").get<std::string>();
            object.transform = ReadTransform(item.at("transform"));
            object.meshReference =
                item.at("meshReference").get<std::string>();
            object.materialReference =
                item.at("materialReference").get<std::string>();

            if(item.contains("materialSlotBindings"))
            {
                const auto& bindings = item.at("materialSlotBindings");

                if(!bindings.is_array())
                {
                    throw std::runtime_error("Material-slot bindings must be an array.");
                }

                for(const auto& binding : bindings)
                {
                    ValidateFields(binding, {"slotID", "materialReference"});
                    const auto slotID = binding.at("slotID").get<std::string>();
                    const auto reference = binding.at("materialReference").get<std::string>();

                    if(!object.materialSlotBindings.emplace(slotID, reference).second)
                    {
                        throw std::runtime_error("Duplicate material-slot ID: " + slotID);
                    }
                }
            }

            ComponentReadState componentState;
            componentState.schemaVersion = schemaVersion.get<std::uint32_t>();
            componentState.object = &object;
            componentState.objectIndex = result.objects.size();
            componentState.legacyLights = &legacyLights;
            componentState.camerasWithoutExposure = &camerasWithoutExposure;
            ReadComponents(item, object, componentState);

            result.objects.push_back(std::move(object));
        }

        if(!objectLighting) legacyAmbientStrength = MigrateLegacyLighting(result, legacySun);
        const auto applyReferenceExposure = [&]()
        {
            // Cameras authored before exposure existed take the default exposure (Auto), with manual settings at the
            // scene reference exposure.
            const auto reference = Photometry::ReferenceCameraExposure(result.lightingSettings.referenceEV100);
            if(!viewportExposure) result.camera.exposure = reference;
            for(const size_t index : camerasWithoutExposure) result.objects[index].camera->exposure = reference;
        };
        if(!physicalLighting)
        {
            LegacyLightingReport report;
            LegacyLightingMigrationOptions options = migration;
            if(!options.report) options.report = &report;
            MigrateLegacyLightUnits(result, schemaVersion.get<std::uint32_t>(), legacyAmbientStrength, legacyLights, options);
            result.schemaVersion = SceneDocument::kSchemaVersion;
            Log::Info("Scene '" + result.name + "' converted from schema " + std::to_string(schemaVersion.get<std::uint32_t>()) +
                " legacy light units at reference exposure EV100 " + std::to_string(options.referenceEV100) + " (" +
                std::to_string(options.report->lights.size()) + " lights; ranges kept with range attenuation on). Save to persist.");
        }
        applyReferenceExposure();

        // Runs after every object and transform is read. Only older schemas convert, and saves write the current
        // schema, so a scene is converted at most once.
        const std::uint32_t loadedSchema = schemaVersion.get<std::uint32_t>();

        if(loadedSchema < SceneDocument::kColliderScaleSchemaVersion)
        {
            LogColliderScaleMigration(result, MigrateStoredColliderScale(result),
                "schema " + std::to_string(loadedSchema));
        }

        return result;
    }

    bool Fail(
        std::string* errorMessage,
        const std::string& message)
    {
        if (errorMessage)
        {
            *errorMessage = message;
        }

        return false;
    }
}

// The written form of a document that passed ValidateSceneDocumentWrite; shared by SaveSceneDocument and SerializeSceneDocument.
static std::string SceneDocumentBytes(const SceneDocument& document)
{
    return ToJson(document).dump(4) + '\n';
}

static CreateSceneDocumentResult WriteSceneDocument(
    const SceneDocument& document,
    const std::filesystem::path& path,
    std::string* errorMessage,
    bool replaceExisting)
{
    std::string validationError;

    if (!ValidateSceneDocumentWrite(document, &validationError))
    {
        Fail(errorMessage, validationError);
        return CreateSceneDocumentResult::Error;
    }

    std::filesystem::path temporaryPath;

    try
    {
        // Serialize before touching the filesystem.
        const std::string serialized = SceneDocumentBytes(document);

        if (path.empty() || path.filename().empty())
        {
            Fail(errorMessage, "Invalid scene file path.");
            return CreateSceneDocumentResult::Error;
        }

        // The destination directory must already exist.
        const std::filesystem::path directory =
            path.has_parent_path()
                ? path.parent_path()
                : std::filesystem::path(".");

        wchar_t temporaryName[MAX_PATH + 1]{};

        // Creates a unique, empty file in the destination directory.
        if (GetTempFileNameW(
                directory.c_str(),
                L"SCN",
                0,
                temporaryName) == 0)
        {
            Fail(
                errorMessage,
                "Failed to create temporary scene file.");
            return CreateSceneDocumentResult::Error;
        }

        temporaryPath = temporaryName;

        {
            std::ofstream file(
                temporaryPath,
                std::ios::binary | std::ios::trunc);

            if (!file)
            {
                throw std::runtime_error(
                    "Failed to open temporary scene file.");
            }

            file.write(serialized.data(),
                       static_cast<std::streamsize>(serialized.size()));

            file.flush();

            if (!file)
            {
                throw std::runtime_error(
                    "Failed to write temporary scene file.");
            }

            file.close();

            if (!file)
            {
                throw std::runtime_error(
                    "Failed to close temporary scene file.");
            }
        }

        // Same-directory rename publishes the complete file. Never allow a copy fallback.
        if (!MoveFileExW(
                temporaryPath.c_str(),
                path.c_str(),
                MOVEFILE_WRITE_THROUGH |
                    (replaceExisting ? MOVEFILE_REPLACE_EXISTING : 0)))
        {
            const DWORD error = GetLastError();

            if (!replaceExisting && (error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS))
            {
                std::error_code cleanupError;
                std::filesystem::remove(temporaryPath, cleanupError);

                if (cleanupError)
                {
                    throw std::runtime_error("Destination collision; temporary cleanup failed: " +
                        cleanupError.message());
                }

                Fail(errorMessage, "Destination scene file already exists.");
                return CreateSceneDocumentResult::Collision;
            }

            throw std::runtime_error(
                "Failed to publish scene file (Windows error " + std::to_string(error) + ").");
        }

        temporaryPath.clear();

        if (errorMessage)
        {
            errorMessage->clear();
        }

        return CreateSceneDocumentResult::Created;
    }
    catch (const std::exception& exception)
    {
        if (!temporaryPath.empty())
        {
            std::error_code cleanupError;
            std::filesystem::remove(temporaryPath, cleanupError);
        }

        Fail(errorMessage, exception.what());
        return CreateSceneDocumentResult::Error;
    }
}

bool SaveSceneDocument(
    const SceneDocument& document,
    const std::filesystem::path& path,
    std::string* errorMessage)
{
    return WriteSceneDocument(document, path, errorMessage, true) == CreateSceneDocumentResult::Created;
}

CreateSceneDocumentResult CreateSceneDocument(
    const SceneDocument& document,
    const std::filesystem::path& path,
    std::string* errorMessage)
{
    return WriteSceneDocument(document, path, errorMessage, false);
}

bool LoadSceneDocument(
    const std::filesystem::path& path,
    SceneDocument& document,
    std::string* errorMessage)
{
    return LoadSceneDocument(path, document, errorMessage, LegacyLightingMigrationOptions{});
}

bool LoadSceneDocument(
    const std::filesystem::path& path,
    SceneDocument& document,
    std::string* errorMessage,
    const LegacyLightingMigrationOptions& migration)
{
    try
    {
        std::string bytes;
        std::string readError;

        if(!ReadSceneSource(path, bytes, readError))
        {
            return Fail(errorMessage, readError);
        }

        const StreamingTelemetry::Scope parseTiming(StreamingTelemetry::Metric::SceneParseNs, StreamingTelemetry::Metric::SceneParses);
        Json json = ParseSceneJson(bytes);

        SceneDocument loaded = FromJson(json, migration);

        std::string validationError;

        if (!ValidateSceneDocument(loaded, &validationError))
        {
            return Fail(errorMessage, validationError);
        }

        document = std::move(loaded);

        if (errorMessage)
        {
            errorMessage->clear();
        }

        return true;
    }
    catch (const std::exception& exception)
    {
        return Fail(errorMessage, exception.what());
    }
}

bool ParseSceneDocument(std::string_view bytes, SceneDocument& document, std::string* errorMessage,
    std::uint64_t* storedSchemaVersion)
{
    if (storedSchemaVersion)
    {
        *storedSchemaVersion = 0;
    }

    const StreamingTelemetry::Scope parseTiming(StreamingTelemetry::Metric::SceneParseNs, StreamingTelemetry::Metric::SceneParses);
    StreamingTelemetry::Add(StreamingTelemetry::Metric::SceneParseBytes, bytes.size());

    try
    {
        if(bytes.size() > MaximumSceneSourceBytes)
        {
            return Fail(errorMessage, "Scene source exceeds the largest admitted scene file (" +
                std::to_string(MaximumSceneSourceBytes) + " bytes).");
        }

        const Json json = ParseSceneJson(bytes);

        if (storedSchemaVersion && json.is_object())
        {
            const auto version = json.find("schemaVersion");

            if (version != json.end() && version->is_number_unsigned())
            {
                *storedSchemaVersion = version->get<std::uint64_t>();
            }
        }

        SceneDocument loaded = FromJson(json);
        std::string validationError;

        if (!ValidateSceneDocument(loaded, &validationError))
        {
            return Fail(errorMessage, validationError);
        }

        document = std::move(loaded);

        if (errorMessage)
        {
            errorMessage->clear();
        }

        return true;
    }
    catch (const std::exception& exception)
    {
        return Fail(errorMessage, exception.what());
    }
}

bool ParseSceneHeader(std::string_view bytes, SceneDocument& header, std::string* errorMessage)
{
    try
    {
        if(bytes.size() > MaximumSceneSourceBytes)
        {
            return Fail(errorMessage, "Scene source exceeds the largest admitted scene file (" +
                std::to_string(MaximumSceneSourceBytes) + " bytes).");
        }

        // The source without the objects' contents ("objects": []), parsed as ParseSceneDocument parses a whole source.
        const auto [first, last] = FindTopLevelObjectsContents(bytes);
        std::string reduced;

        if(first != std::string_view::npos)
        {
            reduced.reserve(first + (bytes.size() - last));
            reduced.append(bytes.substr(0, first));
            reduced.append(bytes.substr(last));
        }

        const Json json = ParseSceneJson(first != std::string_view::npos ? std::string_view(reduced) : bytes);
        SceneDocument loaded = FromJson(json);
        std::string validationError;

        if(!ValidateSceneDocument(loaded, &validationError))
        {
            return Fail(errorMessage, validationError);
        }

        header = std::move(loaded);

        if(errorMessage)
        {
            errorMessage->clear();
        }

        return true;
    }
    catch(const std::exception& exception)
    {
        return Fail(errorMessage, exception.what());
    }
}

bool SerializeSceneDocument(const SceneDocument& document, std::string& bytes, std::string* errorMessage)
{
    std::string validationError;

    if (!ValidateSceneDocumentWrite(document, &validationError))
    {
        return Fail(errorMessage, validationError);
    }

    try
    {
        bytes = SceneDocumentBytes(document);
    }
    catch (const std::exception& exception)
    {
        return Fail(errorMessage, exception.what());
    }

    if (errorMessage)
    {
        errorMessage->clear();
    }

    return true;
}

bool LoadSceneDocumentForCooking(const std::filesystem::path& path, SceneDocument& document, size_t maxBytes, std::string* error)
{
    try
    {
        const auto size = std::filesystem::file_size(path);
        if(size > maxBytes || size > SIZE_MAX) throw std::runtime_error("Loose scene exceeds cooker admission.");
        std::ifstream stream(path,std::ios::binary);
        std::string bytes(static_cast<size_t>(size),'\0');
        if(!stream.read(bytes.data(),static_cast<std::streamsize>(bytes.size())) || stream.peek()!=std::char_traits<char>::eof())
            throw std::runtime_error("Cannot read stable bounded cooker input.");
        const auto json = ParseSceneJson(bytes);
        auto candidate = FromJson(json);
        if(!ValidateSceneDocument(candidate,error)) return false;
        document = std::move(candidate); return true;
    }
    catch(const std::exception& exception) { if(error) *error=exception.what(); return false; }
}
