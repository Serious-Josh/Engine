#pragma once

#include "assets/MeshImportUnits.h"
#include <nlohmann/json.hpp>
#include <stdexcept>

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

    if(value.size() != expectedFields || !units.IsValid())
    {
        throw std::runtime_error("Mesh import units contain invalid fields or a nonpositive/nonfinite factor.");
    }

    return units;
}
