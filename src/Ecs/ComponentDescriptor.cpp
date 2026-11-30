#include "Ecs/ComponentDescriptor.h"

#include <algorithm>
#include <cstdint>

namespace Ecs
{
    namespace
    {
        constexpr std::size_t NotRegistered = SIZE_MAX;

        bool IsUsableKey(std::string_view key) noexcept
        {
            if(key.empty())
            {
                return false;
            }

            for(const char character : key)
            {
                const bool whitespace = character == ' ' || character == '\t' || character == '\n' || character == '\r';

                if(whitespace)
                {
                    return false;
                }
            }

            return true;
        }

        bool ValidateFields(const ComponentDescriptor& descriptor, std::string& error)
        {
            for(std::size_t index = 0; index < descriptor.fields.size(); ++index)
            {
                const FieldDescriptor& field = descriptor.fields[index];

                if(field.name.empty())
                {
                    error = "field " + std::to_string(index) + " has no name";
                    return false;
                }

                for(std::size_t earlier = 0; earlier < index; ++earlier)
                {
                    if(descriptor.fields[earlier].name == field.name)
                    {
                        error = "field '" + std::string(field.name) + "' is declared twice";
                        return false;
                    }
                }

                // Variable-size fields (strings, asset references) must at least start inside the component.
                std::size_t fieldSize = (std::max)(FixedFieldSize(field.type), std::size_t{1});

                if(field.type == FieldType::Enum)
                {
                    fieldSize = field.enumBytes;
                }
                else if(field.type == FieldType::Struct)
                {
                    if(field.nested == nullptr)
                    {
                        error = "struct field '" + std::string(field.name) + "' has no nested descriptor";
                        return false;
                    }

                    fieldSize = field.nested->size;
                }
                else if(field.type == FieldType::Custom)
                {
                    const CustomFieldCodec* codec = field.custom;

                    if(codec == nullptr || codec->equal == nullptr || codec->copy == nullptr || codec->toJson == nullptr ||
                        codec->fromJson == nullptr || codec->toBytes == nullptr || codec->fromBytes == nullptr)
                    {
                        error = "custom field '" + std::string(field.name) + "' has no complete codec";
                        return false;
                    }
                }

                const bool insideComponent = field.offset < descriptor.size && fieldSize <= descriptor.size - field.offset;

                if(!insideComponent)
                {
                    error = "field '" + std::string(field.name) + "' lies outside the component";
                    return false;
                }

                if(field.range && field.range->minimum > field.range->maximum)
                {
                    error = "field '" + std::string(field.name) + "' has a minimum above its maximum";
                    return false;
                }
            }

            return true;
        }

        bool ValidateRuleKeys(const ComponentDescriptor& descriptor, std::span<const std::string_view> keys,
            const char* ruleName, std::string& error)
        {
            for(const std::string_view key : keys)
            {
                if(!IsUsableKey(key))
                {
                    error = std::string(ruleName) + " lists an empty or malformed key";
                    return false;
                }

                if(key == descriptor.key)
                {
                    error = std::string(ruleName) + " names the component itself";
                    return false;
                }
            }

            return true;
        }
    }

    std::size_t FixedFieldSize(FieldType type) noexcept
    {
        switch(type)
        {
            case FieldType::Bool:
                return sizeof(bool);
            case FieldType::Int32:
            case FieldType::UInt32:
            case FieldType::Float:
            case FieldType::Enum:
                return 4;
            case FieldType::Int64:
            case FieldType::UInt64:
            case FieldType::Float2:
            case FieldType::EntityReference:
                return 8;
            case FieldType::Float3:
            case FieldType::ColorRgb:
                return 12;
            case FieldType::Float4:
            case FieldType::Quaternion:
            case FieldType::ColorRgba:
                return 16;
            case FieldType::FloatArray3:
                return 12;
            case FieldType::String:
            case FieldType::AssetReference:
            case FieldType::Struct:
            case FieldType::Float3List:
            case FieldType::StringMap:
            case FieldType::EntityRef:
            case FieldType::Custom:
                break;
        }

        return 0;
    }

    bool DescriptorRegistry::Register(const ComponentDescriptor& descriptor, std::string& error)
    {
        const std::string prefix = "component '" + std::string(descriptor.key) + "': ";

        if(!IsUsableKey(descriptor.key))
        {
            error = "component descriptor has an empty or malformed key";
            return false;
        }

        if(m_byKey.contains(descriptor.key))
        {
            error = prefix + "key is already registered";
            return false;
        }

        if(descriptor.typeId == InvalidComponentTypeId || descriptor.size == 0)
        {
            error = prefix + "type id or size is missing (use DescribeComponent)";
            return false;
        }

        if(descriptor.typeId < m_byType.size() && m_byType[descriptor.typeId] != NotRegistered)
        {
            error = prefix + "type is already registered under key '" +
                std::string(m_descriptors[m_byType[descriptor.typeId]].key) + "'";
            return false;
        }

        if(descriptor.version == 0)
        {
            error = prefix + "version must start at 1";
            return false;
        }

        std::string detail;
        const bool valid = ValidateFields(descriptor, detail) &&
            ValidateRuleKeys(descriptor, descriptor.rules.exclusiveWith, "exclusive-with", detail) &&
            ValidateRuleKeys(descriptor, descriptor.rules.required, "requires", detail);

        if(!valid)
        {
            error = prefix + detail;
            return false;
        }

        // All checks passed: reserve first so a failed allocation leaves the registry unchanged.
        m_descriptors.reserve(m_descriptors.size() + 1);
        m_byKey.reserve(m_byKey.size() + 1);

        if(descriptor.typeId >= m_byType.size())
        {
            m_byType.resize(static_cast<std::size_t>(descriptor.typeId) + 1, NotRegistered);
        }

        const std::size_t index = m_descriptors.size();
        m_descriptors.push_back(descriptor);
        m_byKey.emplace(descriptor.key, index);
        m_byType[descriptor.typeId] = index;
        return true;
    }

    const ComponentDescriptor* DescriptorRegistry::Find(std::string_view key) const noexcept
    {
        const auto found = m_byKey.find(key);
        return found != m_byKey.end() ? &m_descriptors[found->second] : nullptr;
    }

    const ComponentDescriptor* DescriptorRegistry::FindByType(ComponentTypeId typeId) const noexcept
    {
        if(typeId >= m_byType.size() || m_byType[typeId] == NotRegistered)
        {
            return nullptr;
        }

        return &m_descriptors[m_byType[typeId]];
    }
}
