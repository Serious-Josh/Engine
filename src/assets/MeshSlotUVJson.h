#pragma once

#include "assets/SurfaceUV.h"

#include <nlohmann/json.hpp>

#include <stdexcept>
#include <string>
#include <vector>

// UV tiling per mesh (U2): a mesh's per-slot default transforms in its .meta and in the registry cache, as
// [{"slot": "<id>", "tiling": [u, v], "offset": [u, v]}, ...]; tiling and offset are omitted at their identity values and an
// identity entry is not written at all. Header-only so every executable that reads .meta files gets it without another source.
inline nlohmann::json SerializeMeshSlotUVTransforms(const std::vector<MeshSlotUVTransform>& defaults)
{
    nlohmann::json result = nlohmann::json::array();

    for(const auto& entry : defaults)
    {
        if(entry.transform.IsIdentity())
        {
            continue;
        }

        nlohmann::json item{{"slot", entry.slot}};

        if(entry.transform.tiling != std::array<float, 2>{1.0f, 1.0f})
        {
            item["tiling"] = entry.transform.tiling;
        }

        if(entry.transform.offset != std::array<float, 2>{0.0f, 0.0f})
        {
            item["offset"] = entry.transform.offset;
        }

        result.push_back(std::move(item));
    }

    return result;
}

// Throws std::runtime_error on malformed data (not an array, no slot, a slot twice, wrong types, tiling <= 0).
template<class JsonValue>
std::vector<MeshSlotUVTransform> DeserializeMeshSlotUVTransforms(const JsonValue& value)
{
    if(!value.is_array())
    {
        throw std::runtime_error("Mesh default UV transforms must be an array.");
    }

    std::vector<MeshSlotUVTransform> result;

    const auto readPair = [](const JsonValue& item, const char* key, std::array<float, 2>& pair)
    {
        if(!item.contains(key))
        {
            return;
        }

        const auto& member = item.at(key);

        if(!member.is_array() || member.size() != 2 || !member[0].is_number() || !member[1].is_number())
        {
            throw std::runtime_error(std::string("Mesh default UV ") + key + " must be two numbers.");
        }

        pair = {member[0].template get<float>(), member[1].template get<float>()};
    };

    for(const auto& item : value)
    {
        if(!item.is_object() || !item.contains("slot") || !item.at("slot").is_string() ||
            item.at("slot").template get<std::string>().empty())
        {
            throw std::runtime_error("A mesh default UV transform needs a slot id.");
        }

        MeshSlotUVTransform entry;
        entry.slot = item.at("slot").template get<std::string>();
        readPair(item, "tiling", entry.transform.tiling);
        readPair(item, "offset", entry.transform.offset);

        if(!SurfaceUV::IsValid(entry.transform))
        {
            throw std::runtime_error("Mesh default UV tiling must be positive and its values finite: " + entry.slot);
        }

        for(const auto& known : result)
        {
            if(known.slot == entry.slot)
            {
                throw std::runtime_error("A mesh default UV transform names a slot twice: " + entry.slot);
            }
        }

        if(!entry.transform.IsIdentity())
        {
            result.push_back(std::move(entry));
        }
    }

    return result;
}
