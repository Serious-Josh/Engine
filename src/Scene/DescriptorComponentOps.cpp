#include "Scene/DescriptorComponentOps.h"

#include "Ecs/Entity.h"
#include "Ecs/EntityRef.h"
#include "Math/Vector3.h"

#include <array>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace DescriptorComponentOps
{
    namespace
    {
        template<typename Value>
        const Value& As(const Ecs::FieldDescriptor& field, const void* owner)
        {
            return *static_cast<const Value*>(FieldAddress(field, owner));
        }

        template<typename Value>
        Value& As(const Ecs::FieldDescriptor& field, void* owner)
        {
            return *static_cast<Value*>(FieldAddress(field, owner));
        }

        bool SameVector(const Vector3& left, const Vector3& right)
        {
            return left.x == right.x && left.y == right.y && left.z == right.z;
        }
    }

    std::uint32_t ReadEnum(const Ecs::FieldDescriptor& field, const void* owner) noexcept
    {
        const void* address = FieldAddress(field, owner);

        switch(field.enumBytes)
        {
            case 1:
            {
                std::uint8_t value = 0;
                std::memcpy(&value, address, 1);
                return value;
            }
            case 2:
            {
                std::uint16_t value = 0;
                std::memcpy(&value, address, 2);
                return value;
            }
            default:
            {
                std::uint32_t value = 0;
                std::memcpy(&value, address, 4);
                return value;
            }
        }
    }

    void WriteEnum(const Ecs::FieldDescriptor& field, void* owner, std::uint32_t value) noexcept
    {
        void* address = FieldAddress(field, owner);

        switch(field.enumBytes)
        {
            case 1:
            {
                const auto narrow = static_cast<std::uint8_t>(value);
                std::memcpy(address, &narrow, 1);
                break;
            }
            case 2:
            {
                const auto narrow = static_cast<std::uint16_t>(value);
                std::memcpy(address, &narrow, 2);
                break;
            }
            default:
            {
                std::memcpy(address, &value, 4);
                break;
            }
        }
    }

    bool FieldEqual(const Ecs::FieldDescriptor& field, const void* left, const void* right)
    {
        using Ecs::FieldType;

        switch(field.type)
        {
            case FieldType::Bool:
                return As<bool>(field, left) == As<bool>(field, right);
            case FieldType::Int32:
                return As<std::int32_t>(field, left) == As<std::int32_t>(field, right);
            case FieldType::UInt32:
                return As<std::uint32_t>(field, left) == As<std::uint32_t>(field, right);
            case FieldType::Int64:
                return As<std::int64_t>(field, left) == As<std::int64_t>(field, right);
            case FieldType::UInt64:
                return As<std::uint64_t>(field, left) == As<std::uint64_t>(field, right);
            case FieldType::Float:
                return As<float>(field, left) == As<float>(field, right);
            case FieldType::Float3:
            case FieldType::ColorRgb:
                return SameVector(As<Vector3>(field, left), As<Vector3>(field, right));
            case FieldType::FloatArray3:
                return As<std::array<float, 3>>(field, left) == As<std::array<float, 3>>(field, right);
            case FieldType::Float3List:
                return As<std::vector<std::array<float, 3>>>(field, left) == As<std::vector<std::array<float, 3>>>(field, right);
            case FieldType::Enum:
                return ReadEnum(field, left) == ReadEnum(field, right);
            case FieldType::String:
            case FieldType::AssetReference:
                return As<std::string>(field, left) == As<std::string>(field, right);
            case FieldType::StringMap:
                return As<std::map<std::string, std::string>>(field, left) == As<std::map<std::string, std::string>>(field, right);
            case FieldType::EntityReference:
                return As<Ecs::Entity>(field, left) == As<Ecs::Entity>(field, right);
            case FieldType::EntityRef:
                return As<Ecs::EntityRef>(field, left) == As<Ecs::EntityRef>(field, right);
            case FieldType::Struct:
                return StructEqual(*field.nested, FieldAddress(field, left), FieldAddress(field, right));
            case FieldType::Custom:
                return field.custom->equal(FieldAddress(field, left), FieldAddress(field, right));
            case FieldType::Float2:
            case FieldType::Float4:
            case FieldType::Quaternion:
            case FieldType::ColorRgba:
                break;
        }

        // A field type no scene component uses: compare its fixed bytes.
        return std::memcmp(FieldAddress(field, left), FieldAddress(field, right), Ecs::FixedFieldSize(field.type)) == 0;
    }

    bool StructEqual(const Ecs::StructDescriptor& descriptor, const void* left, const void* right)
    {
        for(const Ecs::FieldDescriptor& field : descriptor.fields)
        {
            if(!FieldEqual(field, left, right))
            {
                return false;
            }
        }

        return true;
    }

    void CopyField(const Ecs::FieldDescriptor& field, const void* source, void* target)
    {
        using Ecs::FieldType;

        switch(field.type)
        {
            case FieldType::Bool:
                As<bool>(field, target) = As<bool>(field, source);
                return;
            case FieldType::UInt32:
                As<std::uint32_t>(field, target) = As<std::uint32_t>(field, source);
                return;
            case FieldType::Float:
                As<float>(field, target) = As<float>(field, source);
                return;
            case FieldType::Float3:
            case FieldType::ColorRgb:
                As<Vector3>(field, target) = As<Vector3>(field, source);
                return;
            case FieldType::FloatArray3:
                As<std::array<float, 3>>(field, target) = As<std::array<float, 3>>(field, source);
                return;
            case FieldType::Float3List:
                As<std::vector<std::array<float, 3>>>(field, target) = As<std::vector<std::array<float, 3>>>(field, source);
                return;
            case FieldType::Enum:
                WriteEnum(field, target, ReadEnum(field, source));
                return;
            case FieldType::String:
            case FieldType::AssetReference:
                As<std::string>(field, target) = As<std::string>(field, source);
                return;
            case FieldType::StringMap:
                As<std::map<std::string, std::string>>(field, target) = As<std::map<std::string, std::string>>(field, source);
                return;
            case FieldType::EntityReference:
                As<Ecs::Entity>(field, target) = As<Ecs::Entity>(field, source);
                return;
            case FieldType::EntityRef:
                As<Ecs::EntityRef>(field, target) = As<Ecs::EntityRef>(field, source);
                return;
            case FieldType::Custom:
                field.custom->copy(FieldAddress(field, target), FieldAddress(field, source));
                return;
            case FieldType::Struct:
                for(const Ecs::FieldDescriptor& nested : field.nested->fields)
                {
                    CopyField(nested, FieldAddress(field, source), FieldAddress(field, target));
                }

                return;
            case FieldType::Int32:
            case FieldType::Int64:
            case FieldType::UInt64:
            case FieldType::Float2:
            case FieldType::Float4:
            case FieldType::Quaternion:
            case FieldType::ColorRgba:
                break;
        }

        std::memcpy(FieldAddress(field, target), FieldAddress(field, source), Ecs::FixedFieldSize(field.type));
    }

    void ApplyDuplication(const Ecs::StructDescriptor& descriptor, void* value)
    {
        for(const Ecs::FieldDescriptor& field : descriptor.fields)
        {
            if(field.duplication == Ecs::FieldDuplication::Reset)
            {
                CopyField(field, descriptor.defaults, value);
            }
            else if(field.type == Ecs::FieldType::Struct)
            {
                ApplyDuplication(*field.nested, FieldAddress(field, value));
            }
        }
    }
}
