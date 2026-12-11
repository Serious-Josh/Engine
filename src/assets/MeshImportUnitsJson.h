#pragma once

#include "assets/MeshImportUnits.h"
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <utility>

inline nlohmann::json SerializeMeshImportUnits(const MeshImportUnits& units)
{
    if(!units.IsValid())
    {
        throw std::runtime_error("Invalid mesh import-unit policy.");
    }

    const char* mode = units.mode == MeshImportUnitMode::Legacy ? "Legacy" :
        units.mode == MeshImportUnitMode::FileUnits ? "FileUnits" : "Manual";
    nlohmann::json result{{"mode", mode}};

    if(units.mode == MeshImportUnitMode::Manual)
    {
        result["scale"] = units.scale;
    }

    if(units.vertexColors == MeshVertexColorImport::Ignore)
    {
        result["vertexColors"] = "Ignore";
    }

    if(units.vertexColorSpace == MeshVertexColorSpace::Linear)
    {
        result["vertexColorSpace"] = "Linear";
    }

    if(units.levels != MeshLevelMode::Auto)
    {
        result["levels"] = units.levels == MeshLevelMode::Standard ? "Standard" :
            units.levels == MeshLevelMode::Foliage ? "Foliage" : "Off";
    }

    if(units.levelBias != 0.0f)
    {
        result["levelBias"] = units.levelBias;
    }

    // Foliage wind: only a mesh whose profile is not Auto (the default) stores its wind, and only its non-default options. Off
    // is profile None.
    if(units.wind.profile != MeshWindProfile::Auto)
    {
        static constexpr const char* Profiles[] = {"Off", "Foliage", "ClothRipple", "Hanging"};
        static constexpr const char* Kinds[] = {"Custom", "Tree", "Conifer", "Bush", "Grass"};
        static constexpr const char* Anchors[] = {"Top", "Back", "Front", "Left", "Right"};
        nlohmann::json wind{{"profile", Profiles[static_cast<int>(units.wind.profile)]}};

        if(units.wind.anchor != MeshWindAnchor::Top)
        {
            wind["anchor"] = Anchors[static_cast<int>(units.wind.anchor)];
        }

        if(units.wind.stiffness != 1.0f)
        {
            wind["stiffness"] = units.wind.stiffness;
        }

        if(units.wind.fromVertexColors)
        {
            wind["fromVertexColors"] = true;
        }

        if(units.wind.kind != MeshWindKind::Tree)
        {
            wind["kind"] = Kinds[static_cast<int>(units.wind.kind)];
        }

        for(const auto& [name, strength] : {std::pair{"bend", units.wind.bend}, std::pair{"branches", units.wind.branches},
            std::pair{"flutter", units.wind.flutter}})
        {
            if(strength != 1.0f)
            {
                wind[name] = strength;
            }
        }

        result["wind"] = wind;
    }

    return result;
}

inline MeshImportUnits DeserializeMeshImportUnits(const nlohmann::json& value)
{
    if(!value.is_object() || !value.contains("mode") || !value.at("mode").is_string())
    {
        throw std::runtime_error("Mesh import units require an explicit mode.");
    }

    MeshImportUnits units;
    const auto mode = value.at("mode").get<std::string>();

    if(mode == "Legacy")
    {
        units.mode = MeshImportUnitMode::Legacy;
    }
    else if(mode == "FileUnits")
    {
        units.mode = MeshImportUnitMode::FileUnits;
    }
    else if(mode == "Manual" && value.contains("scale") && value.at("scale").is_number())
    {
        units.mode = MeshImportUnitMode::Manual;
        units.scale = value.at("scale").get<double>();
    }
    else
    {
        throw std::runtime_error("Unsupported mesh import-unit mode or missing manual factor.");
    }

    size_t expectedFields = units.mode == MeshImportUnitMode::Manual ? 2 : 1;

    // Only non-default vertex colour and level options are stored.
    const auto option = [&](const char* name, const char* expected)
    {
        if(!value.contains(name))
        {
            return false;
        }

        if(value.at(name) != expected)
        {
            throw std::runtime_error("Unsupported mesh vertex colour import option.");
        }

        ++expectedFields;
        return true;
    };

    if(option("vertexColors", "Ignore"))
    {
        units.vertexColors = MeshVertexColorImport::Ignore;
    }

    if(option("vertexColorSpace", "Linear"))
    {
        units.vertexColorSpace = MeshVertexColorSpace::Linear;
    }

    if(value.contains("levels"))
    {
        const auto& levels = value.at("levels");
        units.levels = levels == "Standard" ? MeshLevelMode::Standard : levels == "Foliage" ? MeshLevelMode::Foliage :
            levels == "Off" ? MeshLevelMode::Off : MeshLevelMode::Auto;

        if(units.levels == MeshLevelMode::Auto)
        {
            throw std::runtime_error("Unsupported mesh level mode.");
        }

        ++expectedFields;
    }

    if(value.contains("levelBias"))
    {
        if(!value.at("levelBias").is_number())
        {
            throw std::runtime_error("Unsupported mesh level bias.");
        }

        units.levelBias = value.at("levelBias").get<float>();
        ++expectedFields;
    }

    if(value.contains("wind"))
    {
        const auto& wind = value.at("wind");

        if(!wind.is_object() || !wind.contains("profile") || !wind.at("profile").is_string())
        {
            throw std::runtime_error("Mesh wind requires a profile.");
        }

        const auto profile = wind.at("profile").get<std::string>();
        units.wind.profile = profile == "Foliage" ? MeshWindProfile::Foliage : profile == "ClothRipple" ?
            MeshWindProfile::ClothRipple : profile == "Hanging" ? MeshWindProfile::Hanging : profile == "Off" ?
            MeshWindProfile::None : profile == "Auto" ? MeshWindProfile::Auto : MeshWindProfile::Thread;

        if(units.wind.profile == MeshWindProfile::Thread)
        {
            throw std::runtime_error("Unsupported mesh wind profile.");
        }

        std::size_t windFields = 1;

        if(wind.contains("anchor"))
        {
            const auto& anchor = wind.at("anchor");
            units.wind.anchor = anchor == "Back" ? MeshWindAnchor::Back : anchor == "Front" ? MeshWindAnchor::Front :
                anchor == "Left" ? MeshWindAnchor::Left : anchor == "Right" ? MeshWindAnchor::Right : MeshWindAnchor::Top;

            if(units.wind.anchor == MeshWindAnchor::Top)
            {
                throw std::runtime_error("Unsupported mesh wind anchor.");
            }

            ++windFields;
        }

        if(wind.contains("stiffness"))
        {
            if(!wind.at("stiffness").is_number())
            {
                throw std::runtime_error("Unsupported mesh wind stiffness.");
            }

            units.wind.stiffness = wind.at("stiffness").get<float>();
            ++windFields;
        }

        if(wind.contains("fromVertexColors"))
        {
            if(wind.at("fromVertexColors") != true)
            {
                throw std::runtime_error("Unsupported mesh wind colour option.");
            }

            units.wind.fromVertexColors = true;
            ++windFields;
        }

        if(wind.contains("kind"))
        {
            const auto& kind = wind.at("kind");
            units.wind.kind = kind == "Custom" ? MeshWindKind::Custom : kind == "Conifer" ? MeshWindKind::Conifer :
                kind == "Bush" ? MeshWindKind::Bush : kind == "Grass" ? MeshWindKind::Grass : MeshWindKind::Tree;

            if(units.wind.kind == MeshWindKind::Tree)
            {
                throw std::runtime_error("Unsupported mesh wind kind.");
            }

            ++windFields;
        }

        for(const auto& [name, strength] : {std::pair{"bend", &units.wind.bend}, std::pair{"branches", &units.wind.branches},
            std::pair{"flutter", &units.wind.flutter}})
        {
            if(wind.contains(name))
            {
                if(!wind.at(name).is_number())
                {
                    throw std::runtime_error("Unsupported mesh wind strength.");
                }

                *strength = MeshWind::SnapStrength(wind.at(name).get<float>());
                ++windFields;
            }
        }

        if(wind.size() != windFields)
        {
            throw std::runtime_error("Mesh wind contains unknown fields.");
        }

        ++expectedFields;
    }

    if(value.size() != expectedFields || !units.IsValid())
    {
        throw std::runtime_error("Mesh import units contain invalid fields or a nonpositive/nonfinite factor.");
    }

    return units;
}
