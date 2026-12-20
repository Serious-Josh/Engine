#include "Scene/DescriptorJson.h"

#include "Scene/DescriptorComponentOps.h"
#include "Ecs/EntityRef.h"
#include "Math/Vector3.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <stdexcept>
#include <vector>

namespace DescriptorJson
{
    namespace
    {
        using Ecs::FieldDescriptor;
        using Ecs::FieldType;
        using DescriptorComponentOps::FieldAddress;

        std::string_view KeyOf(const FieldDescriptor& field) noexcept
        {
            return field.persistence.key.empty() ? field.name : field.persistence.key;
        }

        template<typename Value>
        const Value& As(const FieldDescriptor& field, const void* owner)
        {
            return *static_cast<const Value*>(FieldAddress(field, owner));
        }

        template<typename Value>
        Value& As(const FieldDescriptor& field, void* owner)
        {
            return *static_cast<Value*>(FieldAddress(field, owner));
        }

        Json WriteVector(const Vector3& value)
        {
            return Json::array({value.x, value.y, value.z});
        }

        Vector3 ReadVector3(const Json& value)
        {
            if(!value.is_array() || value.size() != 3)
            {
                throw std::runtime_error("Expected a 3-element vector.");
            }

            return {
                ReadNumber(value.at(0), "Vector x"),
                ReadNumber(value.at(1), "Vector y"),
                ReadNumber(value.at(2), "Vector z")
            };
        }

        bool HasKind(const Json& value, Ecs::ValueKind kind)
        {
            switch(kind)
            {
                case Ecs::ValueKind::Bool:
                    return value.is_boolean();
                case Ecs::ValueKind::String:
                    return value.is_string();
                case Ecs::ValueKind::Number:
                    return value.is_number();
                case Ecs::ValueKind::Array:
                    return value.is_array();
                case Ecs::ValueKind::Object:
                    return value.is_object();
            }

            return false;
        }

        Json WriteField(const FieldDescriptor& field, const void* owner)
        {
            switch(field.type)
            {
                case FieldType::Bool:
                    return As<bool>(field, owner);
                case FieldType::UInt32:
                    return As<std::uint32_t>(field, owner);
                case FieldType::Int32:
                    return As<std::int32_t>(field, owner);
                case FieldType::Float:
                    return As<float>(field, owner);
                case FieldType::Float3:
                case FieldType::ColorRgb:
                    return WriteVector(As<Vector3>(field, owner));
                case FieldType::FloatArray3:
                    return As<std::array<float, 3>>(field, owner);
                case FieldType::Float3List:
                    return As<std::vector<std::array<float, 3>>>(field, owner);
                case FieldType::String:
                case FieldType::AssetReference:
                    return As<std::string>(field, owner);
                case FieldType::StringMap:
                    return As<std::map<std::string, std::string>>(field, owner);
                case FieldType::EntityRef:
                {
                    // 8d (provisional until the first component uses it): {"level": <asset id, empty = the owner's level>,
                    // "id": <GUID>}.
                    const Ecs::EntityRef& ref = As<Ecs::EntityRef>(field, owner);
                    return Json{{"level", ref.level}, {"id", ref.id}};
                }
                case FieldType::Struct:
                    return Write(*field.nested, FieldAddress(field, owner));
                case FieldType::Custom:
                    return Json::parse(field.custom->toJson(FieldAddress(field, owner)));
                case FieldType::Enum:
                {
                    const std::uint32_t value = DescriptorComponentOps::ReadEnum(field, owner);
                    const auto name = std::ranges::find(field.enumNames, value, &Ecs::EnumName::value);

                    if(name == field.enumNames.end())
                    {
                        throw std::runtime_error("Unsupported " + std::string(field.name) + " value.");
                    }

                    return std::string(name->name);
                }
                case FieldType::Int64:
                case FieldType::UInt64:
                case FieldType::Float2:
                case FieldType::Float4:
                case FieldType::Quaternion:
                case FieldType::ColorRgba:
                case FieldType::EntityReference:
                    break;
            }

            throw std::runtime_error("Field '" + std::string(field.name) + "' has a type the scene codec does not persist.");
        }

        void ReadField(const FieldDescriptor& field, const Json& value, void* owner, const Context& context)
        {
            const Ecs::FieldPersistence& persistence = field.persistence;

            switch(field.type)
            {
                case FieldType::Bool:
                {
                    if(!persistence.typeMessage.empty() && !value.is_boolean())
                    {
                        throw std::runtime_error(Expand(persistence.typeMessage, context));
                    }

                    As<bool>(field, owner) = value.get<bool>();
                    return;
                }
                case FieldType::UInt32:
                    As<std::uint32_t>(field, owner) = value.get<std::uint32_t>();
                    return;
                case FieldType::Int32:
                    As<std::int32_t>(field, owner) = value.get<std::int32_t>();
                    return;
                case FieldType::Float:
                    As<float>(field, owner) = persistence.errorLabel.empty() ? value.get<float>() :
                        ReadNumber(value, persistence.errorLabel);
                    return;
                case FieldType::Float3:
                case FieldType::ColorRgb:
                    As<Vector3>(field, owner) = ReadVector3(value);
                    return;
                case FieldType::FloatArray3:
                    As<std::array<float, 3>>(field, owner) = value.get<std::array<float, 3>>();
                    return;
                case FieldType::Float3List:
                    As<std::vector<std::array<float, 3>>>(field, owner) = value.get<std::vector<std::array<float, 3>>>();
                    return;
                case FieldType::String:
                case FieldType::AssetReference:
                {
                    if(!persistence.typeMessage.empty() && !value.is_string())
                    {
                        throw std::runtime_error(Expand(persistence.typeMessage, context));
                    }

                    As<std::string>(field, owner) = value.get<std::string>();
                    return;
                }
                case FieldType::StringMap:
                    As<std::map<std::string, std::string>>(field, owner) = value.get<std::map<std::string, std::string>>();
                    return;
                case FieldType::EntityRef:
                {
                    if(!value.is_object() || value.size() != 2 || !value.contains("level") || !value.contains("id") ||
                        !value.at("level").is_string() || !value.at("id").is_string())
                    {
                        throw std::runtime_error("Field '" + std::string(field.name) + "' must be an entity reference " +
                            "{\"level\": <level asset id or empty>, \"id\": <entity GUID>}.");
                    }

                    As<Ecs::EntityRef>(field, owner) = {value.at("level").get<std::string>(), value.at("id").get<std::string>()};
                    return;
                }
                case FieldType::Struct:
                    ReadStruct(*field.nested, value, FieldAddress(field, owner), context);
                    return;
                case FieldType::Custom:
                {
                    std::string error;

                    if(!field.custom->fromJson(FieldAddress(field, owner), value.dump(), error))
                    {
                        throw std::runtime_error("Field '" + std::string(field.name) + "': " + error);
                    }

                    return;
                }
                case FieldType::Enum:
                {
                    if(!persistence.typeMessage.empty() && !value.is_string())
                    {
                        throw std::runtime_error(Expand(persistence.typeMessage, context));
                    }

                    const std::string name = value.get<std::string>();

                    for(const Ecs::EnumName& candidate : field.enumNames)
                    {
                        if(candidate.name == name && candidate.sinceVersion <= context.version)
                        {
                            DescriptorComponentOps::WriteEnum(field, owner, candidate.value);
                            return;
                        }
                    }

                    throw std::runtime_error(Expand(persistence.invalidMessage, context, {}, name));
                }
                case FieldType::Int64:
                case FieldType::UInt64:
                case FieldType::Float2:
                case FieldType::Float4:
                case FieldType::Quaternion:
                case FieldType::ColorRgba:
                case FieldType::EntityReference:
                    break;
            }

            throw std::runtime_error("Field '" + std::string(field.name) + "' has a type the scene codec does not persist.");
        }
    }

    std::string Expand(std::string_view text, const Context& context, std::string_view error, std::string_view name)
    {
        std::string result;
        result.reserve(text.size() + context.objectId.size() + error.size());
        std::size_t position = 0;

        while(position < text.size())
        {
            const std::size_t open = text.find('{', position);

            if(open == std::string_view::npos)
            {
                result.append(text.substr(position));
                break;
            }

            result.append(text.substr(position, open - position));
            const std::size_t close = text.find('}', open);
            const std::string_view placeholder = close == std::string_view::npos ? std::string_view{} :
                text.substr(open + 1, close - open - 1);

            if(placeholder == "id")
            {
                result.append(context.objectId);
            }
            else if(placeholder == "error")
            {
                result.append(error);
            }
            else if(placeholder == "name")
            {
                result.append(name);
            }
            else
            {
                // Not a placeholder: keep the brace as written.
                result.push_back('{');
                position = open + 1;
                continue;
            }

            position = close + 1;
        }

        return result;
    }

    float ReadNumber(const Json& value, std::string_view label)
    {
        if(!value.is_number())
        {
            throw std::runtime_error(std::string(label) + " must be a number.");
        }

        const float result = value.get<float>();

        if(!std::isfinite(result))
        {
            throw std::runtime_error(std::string(label) + " must be finite and representable as a float.");
        }

        return result;
    }

    Json Write(const Ecs::StructDescriptor& descriptor, const void* value)
    {
        Json json = Json::object();

        for(const FieldDescriptor& field : descriptor.fields)
        {
            const bool omitted = field.persistence.write == Ecs::FieldWrite::WhenNotDefault &&
                DescriptorComponentOps::FieldEqual(field, value, descriptor.defaults);

            if(!omitted)
            {
                json[std::string(KeyOf(field))] = WriteField(field, value);
            }
        }

        return json;
    }

    void ValidateKeys(const Ecs::StructDescriptor& descriptor, const Json& json, std::uint32_t version,
        std::span<const std::string_view> extraKeys)
    {
        if(!json.is_object())
        {
            throw std::runtime_error("Expected scene object fields.");
        }

        for(auto entry = json.begin(); entry != json.end(); ++entry)
        {
            const std::string& key = entry.key();
            const bool field = std::ranges::any_of(descriptor.fields, [&](const FieldDescriptor& candidate)
            {
                return KeyOf(candidate) == key && candidate.persistence.sinceVersion <= version;
            });
            const bool extra = std::ranges::find(extraKeys, std::string_view(key)) != extraKeys.end();

            if(!field && !extra)
            {
                throw std::runtime_error("Unsupported scene field: " + key);
            }
        }
    }

    void RunChecks(const Ecs::StructDescriptor& descriptor, const Json& json, const Context& context)
    {
        for(const Ecs::ValueCheckGroup& group : descriptor.checks)
        {
            for(const Ecs::ValueCheck& check : group.checks)
            {
                if(check.optional && !json.contains(check.key))
                {
                    continue;
                }

                const Json& value = json.at(std::string(check.key));
                bool passes = HasKind(value, check.kind);

                if(passes && !check.oneOf.empty())
                {
                    const std::string text = value.get<std::string>();
                    passes = std::ranges::find(check.oneOf, std::string_view(text)) != check.oneOf.end();
                }

                if(!passes)
                {
                    throw std::runtime_error(Expand(group.message, context));
                }
            }
        }
    }

    void ReadFields(const Ecs::StructDescriptor& descriptor, const Json& json, void* value, const Context& context)
    {
        for(const FieldDescriptor& field : descriptor.fields)
        {
            if(field.persistence.sinceVersion > context.version)
            {
                continue;
            }

            const std::string key(KeyOf(field));

            if(field.persistence.read == Ecs::FieldRead::Optional && !json.contains(key))
            {
                continue;
            }

            ReadField(field, json.at(key), value, context);
        }
    }

    void Validate(const Ecs::StructDescriptor& descriptor, const void* value, const Context& context)
    {
        if(descriptor.validate == nullptr)
        {
            return;
        }

        std::string error;

        if(!descriptor.validate(value, error))
        {
            throw std::runtime_error(Expand(descriptor.validateMessage, context, error));
        }
    }

    void ReadStruct(const Ecs::StructDescriptor& descriptor, const Json& json, void* value, const Context& context)
    {
        ValidateKeys(descriptor, json, context.version);
        RunChecks(descriptor, json, context);
        ReadFields(descriptor, json, value, context);
        Validate(descriptor, value, context);
    }
}
