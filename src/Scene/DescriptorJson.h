#pragma once

#include "Ecs/ComponentDescriptor.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

// ECS phase 3: the scene JSON codec for descriptor-described values (component blocks and the structs nested in them).
//
// Writing produces exactly the JSON values the hand-written scene writer produced: the same keys, value types (a float is
// stored as the double it converts to, a Vector3 as a three-float array, an enum as its name) and omissions
// (FieldWrite::WhenNotDefault). Key order needs no care: the scene's nlohmann::json objects keep keys sorted.
//
// Reading follows the scene reader's order of work, which decides which fault is reported when several are present:
//   1. ValidateKeys: the value must be an object of known keys (fields stored by the data version, plus caller extras);
//   2. RunChecks: the descriptor's value-check groups, in order;
//   3. ReadFields: each field in descriptor order, with its label, type message and enum message;
//   4. Validate: the descriptor's validator.
// Every message is the scene reader's own text; "{id}" expands to the owning object's id.
namespace DescriptorJson
{
    using Json = nlohmann::json;

    struct Context
    {
        // The scene schema version the data was written with.
        std::uint32_t version = 0;
        std::string_view objectId;
    };

    Json Write(const Ecs::StructDescriptor& descriptor, const void* value);

    void ValidateKeys(const Ecs::StructDescriptor& descriptor, const Json& json, std::uint32_t version,
        std::span<const std::string_view> extraKeys = {});
    void RunChecks(const Ecs::StructDescriptor& descriptor, const Json& json, const Context& context);
    void ReadFields(const Ecs::StructDescriptor& descriptor, const Json& json, void* value, const Context& context);
    void Validate(const Ecs::StructDescriptor& descriptor, const void* value, const Context& context);

    // Steps 1-4 for a nested struct.
    void ReadStruct(const Ecs::StructDescriptor& descriptor, const Json& json, void* value, const Context& context);

    // "{id}", "{error}" and "{name}" expanded.
    std::string Expand(std::string_view text, const Context& context, std::string_view error = {}, std::string_view name = {});

    // The scene reader's number and vector rules (also used by legacy hooks).
    float ReadNumber(const Json& value, std::string_view label);
}
