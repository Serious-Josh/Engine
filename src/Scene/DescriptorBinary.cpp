#include "Scene/DescriptorBinary.h"

#include "Scene/DescriptorComponentOps.h"
#include "Ecs/EntityRef.h"
#include "Math/Vector3.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <stdexcept>

namespace DescriptorBinary
{
    namespace
    {
        using Ecs::FieldDescriptor;
        using Ecs::FieldType;
        using DescriptorComponentOps::FieldAddress;

        // Bounds on untrusted schemas: no described component comes near them.
        constexpr std::uint32_t MaximumSchemaFields = 256;
        constexpr int MaximumSchemaDepth = 8;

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

        [[noreturn]] void Fail(std::string_view component, const std::string& message)
        {
            throw std::runtime_error("Cooked component '" + std::string(component) + "': " + message);
        }

        // The record bytes a field of the type occupies (Struct: its nested schema's).
        std::size_t ScalarBytes(FieldType type)
        {
            switch(type)
            {
                case FieldType::Bool:
                    return 1;
                case FieldType::UInt32:
                case FieldType::Int32:
                case FieldType::Enum:
                case FieldType::Float:
                case FieldType::String:
                case FieldType::AssetReference:
                    return 4;
                case FieldType::EntityRef:
                case FieldType::Float3List:
                case FieldType::StringMap:
                case FieldType::Custom:
                    return 8;
                case FieldType::Float3:
                case FieldType::ColorRgb:
                case FieldType::FloatArray3:
                    return 12;
                default:
                    return 0;
            }
        }

        bool Persistable(FieldType type)
        {
            return type == FieldType::Struct || ScalarBytes(type) != 0;
        }

        // ---- Writing ----

        struct WriteContext
        {
            StringTable& strings;
            ByteWriter& records;
            ByteWriter& side;
            std::string_view component;
        };

        void WriteFloat3(ByteWriter& writer, float x, float y, float z)
        {
            writer.F32(x);
            writer.F32(y);
            writer.F32(z);
        }

        void WriteSchema(ByteWriter& writer, StringTable& strings, std::span<const FieldDescriptor> fields, std::string_view component,
            const WriteAlterations* alterations)
        {
            const bool omit = alterations != nullptr && !alterations->omitField.empty();
            const bool unknown = alterations != nullptr && !alterations->unknownField.empty();
            std::uint32_t count = 0;

            for(const FieldDescriptor& field : fields)
            {
                count += omit && KeyOf(field) == alterations->omitField ? 0 : 1;
            }

            writer.U32(count + (unknown ? 1 : 0));

            for(const FieldDescriptor& field : fields)
            {
                if(omit && KeyOf(field) == alterations->omitField)
                {
                    continue;
                }

                if(!Persistable(field.type))
                {
                    Fail(component, "field '" + std::string(field.name) + "' has a type the cooked codec does not persist.");
                }

                const bool retype = alterations != nullptr && !alterations->retypeField.empty() && KeyOf(field) == alterations->retypeField;
                writer.U32(strings.Intern(KeyOf(field)));
                writer.U8(static_cast<std::uint8_t>(retype ? alterations->retypeTo : field.type));
                writer.U8(field.type == FieldType::Enum ? field.enumBytes : 0);
                writer.U16(0);

                if(field.type == FieldType::Struct)
                {
                    WriteSchema(writer, strings, field.nested->fields, component, nullptr);
                }
            }

            if(unknown)
            {
                writer.U32(strings.Intern(alterations->unknownField));
                writer.U8(static_cast<std::uint8_t>(FieldType::Float));
                writer.U8(0);
                writer.U16(0);
            }
        }

        void WriteFields(const WriteContext& context, std::span<const FieldDescriptor> fields, const void* owner,
            const WriteAlterations* alterations);

        void WriteValue(const WriteContext& context, const FieldDescriptor& field, const void* owner, bool badEnum)
        {
            ByteWriter& records = context.records;

            switch(field.type)
            {
                case FieldType::Bool:
                    records.U8(As<bool>(field, owner) ? 1 : 0);
                    return;
                case FieldType::UInt32:
                    records.U32(As<std::uint32_t>(field, owner));
                    return;
                case FieldType::Int32:
                    records.U32(static_cast<std::uint32_t>(As<std::int32_t>(field, owner)));
                    return;
                case FieldType::Enum:
                    records.U32(badEnum ? 0xFFFFFFFFu : DescriptorComponentOps::ReadEnum(field, owner));
                    return;
                case FieldType::Float:
                    records.F32(As<float>(field, owner));
                    return;
                case FieldType::Float3:
                case FieldType::ColorRgb:
                {
                    const Vector3& value = As<Vector3>(field, owner);
                    WriteFloat3(records, value.x, value.y, value.z);
                    return;
                }
                case FieldType::FloatArray3:
                {
                    const auto& value = As<std::array<float, 3>>(field, owner);
                    WriteFloat3(records, value[0], value[1], value[2]);
                    return;
                }
                case FieldType::String:
                case FieldType::AssetReference:
                    records.U32(context.strings.Intern(As<std::string>(field, owner)));
                    return;
                case FieldType::EntityRef:
                {
                    const Ecs::EntityRef& reference = As<Ecs::EntityRef>(field, owner);
                    records.U32(context.strings.Intern(reference.level));
                    records.U32(context.strings.Intern(reference.id));
                    return;
                }
                case FieldType::Float3List:
                {
                    const auto& list = As<std::vector<std::array<float, 3>>>(field, owner);
                    records.U32(static_cast<std::uint32_t>(context.side.Size()));
                    records.U32(static_cast<std::uint32_t>(list.size()));

                    for(const auto& element : list)
                    {
                        WriteFloat3(context.side, element[0], element[1], element[2]);
                    }

                    return;
                }
                case FieldType::StringMap:
                {
                    const auto& map = As<std::map<std::string, std::string>>(field, owner);
                    records.U32(static_cast<std::uint32_t>(context.side.Size()));
                    records.U32(static_cast<std::uint32_t>(map.size()));

                    for(const auto& [key, value] : map)
                    {
                        context.side.U32(context.strings.Intern(key));
                        context.side.U32(context.strings.Intern(value));
                    }

                    return;
                }
                case FieldType::Struct:
                    WriteFields(context, field.nested->fields, FieldAddress(field, owner), nullptr);
                    return;
                case FieldType::Custom:
                {
                    // u32 offset + u32 byte count; the bytes are padded with zeros to a multiple of 4 in the side column.
                    const std::vector<std::byte> bytes = field.custom->toBytes(FieldAddress(field, owner));
                    records.U32(static_cast<std::uint32_t>(context.side.Size()));
                    records.U32(static_cast<std::uint32_t>(bytes.size()));
                    context.side.Append(bytes);

                    for(std::size_t pad = bytes.size(); pad % 4 != 0; ++pad)
                    {
                        context.side.U8(0);
                    }

                    return;
                }
                default:
                    Fail(context.component, "field '" + std::string(field.name) + "' has a type the cooked codec does not persist.");
            }
        }

        void WriteFields(const WriteContext& context, std::span<const FieldDescriptor> fields, const void* owner,
            const WriteAlterations* alterations)
        {
            for(const FieldDescriptor& field : fields)
            {
                if(alterations != nullptr && !alterations->omitField.empty() && KeyOf(field) == alterations->omitField)
                {
                    continue;
                }

                const bool badEnum = alterations != nullptr && field.type == FieldType::Enum && KeyOf(field) == alterations->badEnumField;
                WriteValue(context, field, owner, badEnum);
            }

            if(alterations != nullptr && !alterations->unknownField.empty())
            {
                context.records.F32(0.0f);
            }
        }

        // ---- Reading ----

        // One field of the data's schema, matched to the descriptor's field of the same key.
        struct SchemaField
        {
            const FieldDescriptor* field = nullptr;
            FieldType type = FieldType::Bool;
            std::vector<SchemaField> nested;
        };

        std::vector<SchemaField> ReadSchema(ByteReader& reader, std::span<const std::string> strings,
            std::span<const FieldDescriptor> fields, std::string_view component, int depth)
        {
            if(depth > MaximumSchemaDepth)
            {
                Fail(component, "the schema nests too deeply.");
            }

            const std::uint32_t count = reader.U32();

            if(count > MaximumSchemaFields)
            {
                Fail(component, "the schema has " + std::to_string(count) + " fields.");
            }

            std::vector<SchemaField> schema;
            schema.reserve(count);

            for(std::uint32_t index = 0; index < count; ++index)
            {
                const std::uint32_t keyIndex = reader.U32();
                const auto type = static_cast<FieldType>(reader.U8());
                const std::uint8_t enumBytes = reader.U8();

                if(reader.U16() != 0)
                {
                    Fail(component, "a schema entry's reserved bytes are not zero.");
                }

                if(keyIndex >= strings.size())
                {
                    Fail(component, "a schema entry names string " + std::to_string(keyIndex) + " of " + std::to_string(strings.size()) + ".");
                }

                const std::string& key = strings[keyIndex];
                const auto found = std::ranges::find_if(fields, [&](const FieldDescriptor& candidate)
                {
                    return KeyOf(candidate) == key;
                });

                if(found == fields.end())
                {
                    Fail(component, "the data has field '" + key + "', which this Engine does not know (newer data).");
                }

                if(found->type != type || std::ranges::any_of(schema, [&](const SchemaField& entry) { return entry.field == &*found; }))
                {
                    Fail(component, "field '" + key + "' has a different type or appears twice.");
                }

                if(type == FieldType::Enum && enumBytes != found->enumBytes)
                {
                    Fail(component, "enum field '" + key + "' has a different storage size.");
                }

                SchemaField entry{&*found, type, {}};

                if(type == FieldType::Struct)
                {
                    entry.nested = ReadSchema(reader, strings, found->nested->fields, component, depth + 1);
                }

                schema.push_back(std::move(entry));
            }

            return schema;
        }

        std::size_t RecordBytes(std::span<const SchemaField> schema)
        {
            std::size_t bytes = 0;

            for(const SchemaField& entry : schema)
            {
                bytes += entry.type == FieldType::Struct ? RecordBytes(entry.nested) : ScalarBytes(entry.type);
            }

            return bytes;
        }

        struct ReadContext
        {
            std::span<const std::string> strings;
            std::span<const std::byte> side;
            std::string_view component;
        };

        const std::string& StringAt(const ReadContext& context, std::uint32_t index)
        {
            if(index >= context.strings.size())
            {
                Fail(context.component, "a record names string " + std::to_string(index) + " of " + std::to_string(context.strings.size()) + ".");
            }

            return context.strings[index];
        }

        float FiniteFloat(const ReadContext& context, ByteReader& reader, const FieldDescriptor& field)
        {
            const float value = reader.F32();

            if(!std::isfinite(value))
            {
                Fail(context.component, "field '" + std::string(field.name) + "' is not finite.");
            }

            return value;
        }

        // The side-column span of `count` elements of `elementBytes` at `offset`.
        ByteReader SideRange(const ReadContext& context, std::uint32_t offset, std::uint32_t count, std::size_t elementBytes,
            const FieldDescriptor& field)
        {
            const std::uint64_t end = std::uint64_t(offset) + std::uint64_t(count) * elementBytes;

            if(end > context.side.size())
            {
                Fail(context.component, "field '" + std::string(field.name) + "' reaches past the side column.");
            }

            return ByteReader(context.side.subspan(offset, static_cast<std::size_t>(end - offset)));
        }

        void Validate(const ReadContext& context, const Ecs::ComponentValidator validator, std::string_view message, const void* value)
        {
            std::string error;

            if(validator != nullptr && !validator(value, error))
            {
                std::string text(message);
                const std::size_t placeholder = text.find("{error}");
                text = placeholder == std::string::npos ? text + ": " + error : text.replace(placeholder, 7, error);
                Fail(context.component, text);
            }
        }

        void ReadFields(const ReadContext& context, ByteReader& record, std::span<const SchemaField> schema, void* owner);

        void ReadValue(const ReadContext& context, ByteReader& record, const SchemaField& entry, void* owner)
        {
            const FieldDescriptor& field = *entry.field;

            switch(entry.type)
            {
                case FieldType::Bool:
                {
                    const std::uint8_t value = record.U8();

                    if(value > 1)
                    {
                        Fail(context.component, "field '" + std::string(field.name) + "' is not a bool.");
                    }

                    As<bool>(field, owner) = value == 1;
                    return;
                }
                case FieldType::UInt32:
                    As<std::uint32_t>(field, owner) = record.U32();
                    return;
                case FieldType::Int32:
                    As<std::int32_t>(field, owner) = static_cast<std::int32_t>(record.U32());
                    return;
                case FieldType::Enum:
                {
                    const std::uint32_t value = record.U32();

                    if(std::ranges::find(field.enumNames, value, &Ecs::EnumName::value) == field.enumNames.end())
                    {
                        Fail(context.component, "field '" + std::string(field.name) + "' has value " + std::to_string(value) +
                            ", which this Engine does not name.");
                    }

                    DescriptorComponentOps::WriteEnum(field, owner, value);
                    return;
                }
                case FieldType::Float:
                    As<float>(field, owner) = FiniteFloat(context, record, field);
                    return;
                case FieldType::Float3:
                case FieldType::ColorRgb:
                {
                    Vector3& value = As<Vector3>(field, owner);
                    value.x = FiniteFloat(context, record, field);
                    value.y = FiniteFloat(context, record, field);
                    value.z = FiniteFloat(context, record, field);
                    return;
                }
                case FieldType::FloatArray3:
                {
                    for(float& channel : As<std::array<float, 3>>(field, owner))
                    {
                        channel = FiniteFloat(context, record, field);
                    }

                    return;
                }
                case FieldType::String:
                case FieldType::AssetReference:
                    As<std::string>(field, owner) = StringAt(context, record.U32());
                    return;
                case FieldType::EntityRef:
                {
                    Ecs::EntityRef& reference = As<Ecs::EntityRef>(field, owner);
                    reference.level = StringAt(context, record.U32());
                    reference.id = StringAt(context, record.U32());
                    return;
                }
                case FieldType::Float3List:
                {
                    const std::uint32_t offset = record.U32();
                    const std::uint32_t count = record.U32();
                    ByteReader side = SideRange(context, offset, count, 12, field);
                    auto& list = As<std::vector<std::array<float, 3>>>(field, owner);
                    list.assign(count, {});

                    for(auto& element : list)
                    {
                        for(float& channel : element)
                        {
                            channel = FiniteFloat(context, side, field);
                        }
                    }

                    return;
                }
                case FieldType::StringMap:
                {
                    const std::uint32_t offset = record.U32();
                    const std::uint32_t count = record.U32();
                    ByteReader side = SideRange(context, offset, count, 8, field);
                    auto& map = As<std::map<std::string, std::string>>(field, owner);
                    map.clear();

                    for(std::uint32_t index = 0; index < count; ++index)
                    {
                        const std::string& key = StringAt(context, side.U32());
                        const std::string& value = StringAt(context, side.U32());

                        if(!map.emplace(key, value).second)
                        {
                            Fail(context.component, "field '" + std::string(field.name) + "' repeats key '" + key + "'.");
                        }
                    }

                    return;
                }
                case FieldType::Custom:
                {
                    const std::uint32_t offset = record.U32();
                    const std::uint32_t count = record.U32();
                    ByteReader side = SideRange(context, offset, count, 1, field);
                    std::string error;

                    if(!field.custom->fromBytes(FieldAddress(field, owner), side.Take(count), error))
                    {
                        Fail(context.component, "field '" + std::string(field.name) + "': " + error);
                    }

                    return;
                }
                case FieldType::Struct:
                {
                    void* nested = FieldAddress(field, owner);
                    ReadFields(context, record, entry.nested, nested);
                    Validate(context, field.nested->validate, field.nested->validateMessage, nested);
                    return;
                }
                default:
                    Fail(context.component, "field '" + std::string(field.name) + "' has a type the cooked codec does not persist.");
            }
        }

        void ReadFields(const ReadContext& context, ByteReader& record, std::span<const SchemaField> schema, void* owner)
        {
            for(const SchemaField& entry : schema)
            {
                ReadValue(context, record, entry, owner);
            }
        }
    }

    // ---- ByteWriter ----

    void ByteWriter::U8(std::uint8_t value)
    {
        m_bytes.push_back(std::byte(value));
    }

    void ByteWriter::U16(std::uint16_t value)
    {
        for(int shift = 0; shift < 16; shift += 8)
        {
            m_bytes.push_back(std::byte((value >> shift) & 0xFF));
        }
    }

    void ByteWriter::U32(std::uint32_t value)
    {
        for(int shift = 0; shift < 32; shift += 8)
        {
            m_bytes.push_back(std::byte((value >> shift) & 0xFF));
        }
    }

    void ByteWriter::U64(std::uint64_t value)
    {
        for(int shift = 0; shift < 64; shift += 8)
        {
            m_bytes.push_back(std::byte((value >> shift) & 0xFF));
        }
    }

    void ByteWriter::F32(float value)
    {
        std::uint32_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        U32(bits);
    }

    void ByteWriter::Align16()
    {
        m_bytes.resize((m_bytes.size() + 15) & ~std::size_t(15), std::byte{0});
    }

    void ByteWriter::Append(std::span<const std::byte> bytes)
    {
        m_bytes.insert(m_bytes.end(), bytes.begin(), bytes.end());
    }

    void ByteWriter::PatchU32(std::size_t offset, std::uint32_t value)
    {
        if(offset + 4 > m_bytes.size())
        {
            throw std::logic_error("ByteWriter::PatchU32 outside the buffer.");
        }

        for(int index = 0; index < 4; ++index)
        {
            m_bytes[offset + index] = std::byte((value >> (8 * index)) & 0xFF);
        }
    }

    // ---- ByteReader ----

    void ByteReader::Need(std::size_t count) const
    {
        if(count > Remaining())
        {
            throw std::runtime_error("Cooked data is truncated (" + std::to_string(count) + " bytes needed at offset " +
                std::to_string(m_position) + ", " + std::to_string(Remaining()) + " remain).");
        }
    }

    std::uint8_t ByteReader::U8()
    {
        Need(1);
        return std::to_integer<std::uint8_t>(m_bytes[m_position++]);
    }

    std::uint16_t ByteReader::U16()
    {
        Need(2);
        std::uint16_t value = 0;

        for(int index = 0; index < 2; ++index)
        {
            value |= std::uint16_t(std::to_integer<std::uint16_t>(m_bytes[m_position++]) << (8 * index));
        }

        return value;
    }

    std::uint32_t ByteReader::U32()
    {
        Need(4);
        std::uint32_t value = 0;

        for(int index = 0; index < 4; ++index)
        {
            value |= std::to_integer<std::uint32_t>(m_bytes[m_position++]) << (8 * index);
        }

        return value;
    }

    std::uint64_t ByteReader::U64()
    {
        Need(8);
        std::uint64_t value = 0;

        for(int index = 0; index < 8; ++index)
        {
            value |= std::to_integer<std::uint64_t>(m_bytes[m_position++]) << (8 * index);
        }

        return value;
    }

    float ByteReader::F32()
    {
        const std::uint32_t bits = U32();
        float value = 0.0f;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    }

    void ByteReader::Align16()
    {
        const std::size_t aligned = (m_position + 15) & ~std::size_t(15);
        Need(aligned - m_position);

        for(; m_position < aligned; ++m_position)
        {
            if(m_bytes[m_position] != std::byte{0})
            {
                throw std::runtime_error("Cooked data has non-zero padding at offset " + std::to_string(m_position) + ".");
            }
        }
    }

    void ByteReader::RequireAligned(std::string_view what) const
    {
        if(m_position % 16 != 0)
        {
            throw std::runtime_error("Cooked " + std::string(what) + " is misaligned (offset " + std::to_string(m_position) + ").");
        }
    }

    std::span<const std::byte> ByteReader::Take(std::size_t count)
    {
        Need(count);
        const std::span<const std::byte> result = m_bytes.subspan(m_position, count);
        m_position += count;
        return result;
    }

    // ---- StringTable ----

    std::uint32_t StringTable::Intern(std::string_view text)
    {
        const auto [found, inserted] = m_indices.try_emplace(std::string(text), static_cast<std::uint32_t>(m_strings.size()));

        if(inserted)
        {
            m_strings.emplace_back(text);
        }

        return found->second;
    }

    // ---- Sections ----

    void WriteSection(ByteWriter& writer, StringTable& strings, const Ecs::ComponentDescriptor& descriptor,
        std::span<const std::uint32_t> entities, std::span<const void* const> values, const WriteAlterations& alterations)
    {
        if(entities.size() != values.size() || entities.size() > UINT32_MAX)
        {
            throw std::logic_error("DescriptorBinary::WriteSection: entity and value counts differ.");
        }

        for(std::size_t index = 1; index < entities.size(); ++index)
        {
            if(entities[index] <= entities[index - 1])
            {
                throw std::logic_error("DescriptorBinary::WriteSection: entity indices must increase.");
            }
        }

        writer.Align16();
        writer.U32(strings.Intern(descriptor.key));
        writer.U32(descriptor.version);
        writer.U32(static_cast<std::uint32_t>(entities.size()));
        writer.U32(0);
        WriteSchema(writer, strings, descriptor.fields, descriptor.key, &alterations);
        writer.Align16();

        for(const std::uint32_t entity : entities)
        {
            writer.U32(entity);
        }

        writer.Align16();
        ByteWriter records;
        ByteWriter side;
        const WriteContext context{strings, records, side, descriptor.key};

        for(const void* value : values)
        {
            WriteFields(context, descriptor.fields, value, &alterations);
        }

        if(side.Size() > UINT32_MAX)
        {
            throw std::runtime_error("Cooked component '" + std::string(descriptor.key) + "': the side column exceeds 4 GiB.");
        }

        writer.Append(records.Bytes());
        writer.Align16();
        writer.U32(static_cast<std::uint32_t>(side.Size()));
        writer.U32(0);
        writer.U64(0);
        writer.Append(side.Bytes());
        writer.Align16();
    }

    std::string_view PeekSectionKey(const ByteReader& reader, std::span<const std::string> strings)
    {
        ByteReader peek = reader;
        peek.RequireAligned("component section");
        const std::uint32_t key = peek.U32();

        if(key >= strings.size())
        {
            throw std::runtime_error("A cooked component section names string " + std::to_string(key) + " of " +
                std::to_string(strings.size()) + ".");
        }

        return strings[key];
    }

    std::size_t ReadSection(ByteReader& reader, std::span<const std::string> strings, const Ecs::ComponentDescriptor& descriptor,
        const std::function<void*(std::uint32_t entity)>& emplace)
    {
        const std::string_view component = descriptor.key;
        reader.RequireAligned("component section '" + std::string(component) + "'");
        const std::uint32_t keyIndex = reader.U32();

        if(keyIndex >= strings.size() || strings[keyIndex] != descriptor.key)
        {
            Fail(component, "the section belongs to another component.");
        }

        const std::uint32_t version = reader.U32();

        if(version == 0 || version > descriptor.version)
        {
            Fail(component, "data version " + std::to_string(version) + " is newer than this Engine's " +
                std::to_string(descriptor.version) + ".");
        }

        const std::uint32_t count = reader.U32();

        if(reader.U32() != 0)
        {
            Fail(component, "the section header's reserved bytes are not zero.");
        }

        const std::vector<SchemaField> schema = ReadSchema(reader, strings, descriptor.fields, component, 0);
        reader.Align16();
        std::vector<std::uint32_t> entities(count);

        if(std::uint64_t(count) * 4 > reader.Remaining())
        {
            Fail(component, std::to_string(count) + " records do not fit in the data.");
        }

        for(std::uint32_t& entity : entities)
        {
            entity = reader.U32();
        }

        for(std::size_t index = 1; index < entities.size(); ++index)
        {
            if(entities[index] <= entities[index - 1])
            {
                Fail(component, "the entity indices do not increase.");
            }
        }

        reader.Align16();
        const std::size_t recordBytes = RecordBytes(schema);

        if(recordBytes != 0 && count > reader.Remaining() / recordBytes)
        {
            Fail(component, std::to_string(count) + " records do not fit in the data.");
        }

        const std::span<const std::byte> records = reader.Take(recordBytes * count);
        reader.Align16();
        const std::uint32_t sideBytes = reader.U32();

        if(reader.U32() != 0 || reader.U64() != 0)
        {
            Fail(component, "the side column's reserved bytes are not zero.");
        }

        const std::span<const std::byte> side = reader.Take(sideBytes);
        reader.Align16();
        const ReadContext context{strings, side, component};
        const Ecs::StructDescriptor structure = descriptor.AsStruct();

        for(std::uint32_t index = 0; index < count; ++index)
        {
            void* target = emplace(entities[index]);

            if(target == nullptr)
            {
                Fail(component, "record " + std::to_string(index) + " names entity " + std::to_string(entities[index]) +
                    ", which the level does not have.");
            }

            ByteReader record(records.subspan(index * recordBytes, recordBytes));
            ReadFields(context, record, schema, target);
            Validate(context, structure.validate, structure.validateMessage, target);
        }

        return count;
    }
}
