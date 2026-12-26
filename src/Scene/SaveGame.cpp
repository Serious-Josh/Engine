#include "Scene/SaveGame.h"

#include "Scene/DescriptorBinary.h"
#include "Scene/SceneEcsComponents.h"

#include <Windows.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>
#include <stdexcept>

namespace SaveGames
{
namespace
{
    using Ecs::FieldDescriptor;
    using Ecs::FieldType;

    const FieldDescriptor BodyFields[] = {
        {.name = "position", .type = FieldType::Float3, .offset = offsetof(BodyState, position)},
        {.name = "orientation", .type = FieldType::FloatArray3, .offset = offsetof(BodyState, orientation)},
        {.name = "orientationW", .type = FieldType::Float, .offset = offsetof(BodyState, orientationW)},
        {.name = "linearVelocity", .type = FieldType::Float3, .offset = offsetof(BodyState, linearVelocity)},
        {.name = "angularVelocity", .type = FieldType::Float3, .offset = offsetof(BodyState, angularVelocity)},
        {.name = "awake", .type = FieldType::Bool, .offset = offsetof(BodyState, awake)},
    };
    const FieldDescriptor CharacterFields[] = {
        {.name = "position", .type = FieldType::Float3, .offset = offsetof(CharacterState, position)},
        {.name = "yaw", .type = FieldType::Float, .offset = offsetof(CharacterState, yaw)},
        {.name = "verticalVelocity", .type = FieldType::Float, .offset = offsetof(CharacterState, verticalVelocity)},
    };
    const FieldDescriptor RotationFields[] = {
        {.name = "rotation", .type = FieldType::Float3, .offset = offsetof(RotationState, rotation)},
    };
    const FieldDescriptor AudioFields[] = {
        {.name = "enabled", .type = FieldType::Bool, .offset = offsetof(AudioSourceState, enabled)},
    };
    const FieldDescriptor SpawnFields[] = {
        {.name = "name", .type = FieldType::String, .offset = offsetof(SpawnState, name)},
        {.name = "position", .type = FieldType::Float3, .offset = offsetof(SpawnState, position)},
        {.name = "rotation", .type = FieldType::Float3, .offset = offsetof(SpawnState, rotation)},
        {.name = "scale", .type = FieldType::Float3, .offset = offsetof(SpawnState, scale)},
        {.name = "mesh", .type = FieldType::String, .offset = offsetof(SpawnState, meshReference)},
        {.name = "material", .type = FieldType::String, .offset = offsetof(SpawnState, materialReference)},
        {.name = "materialSlots", .type = FieldType::StringMap, .offset = offsetof(SpawnState, materialSlotBindings)},
    };

    template<typename Component>
    void Register(Ecs::DescriptorRegistry& registry, std::string_view key, std::span<const FieldDescriptor> fields)
    {
        Ecs::ComponentDescriptor descriptor = Ecs::DescribeComponent<Component>(key, 1, Ecs::ComponentPersistence::SaveState);
        descriptor.fields = fields;
        std::string error;

        if(!registry.Register(descriptor, error))
        {
            throw std::logic_error("Save state descriptor: " + error);
        }
    }

    constexpr char Magic[8] = {'E', 'N', 'G', 'S', 'A', 'V', 'E', '1'};
    // 4: Matter MP6's particle section after the weather.
    constexpr std::uint32_t FormatVersion = 4;
    constexpr std::uint32_t NoObject = 0xFFFFFFFFu;
    constexpr std::size_t MaximumFileBytes = std::size_t{1} << 30;

    enum class Kind : std::uint8_t
    {
        Bool,
        Integer,
        Number,
        Text,
        Vector
    };

    std::uint64_t Hash(std::span<const std::byte> bytes)
    {
        std::uint64_t hash = 14695981039346656037ull;

        for(const std::byte byte : bytes)
        {
            hash = (hash ^ static_cast<std::uint64_t>(byte)) * 1099511628211ull;
        }

        return hash;
    }

    // An object of a level with the place of each component it may have. Authored objects use `record` only.
    struct Row
    {
        ObjectRecord* record = nullptr;
        SpawnRecord* spawned = nullptr;
    };

    // Calls `visit(descriptor, get)` per component type, in the order stored. `get(row, create)` is the row's component, made when
    // `create`; null when it has none.
    template<typename Visit>
    void ForEachComponent(const Visit& visit)
    {
        const auto state = [&]<typename Component>(std::optional<Component> ObjectRecord::* member)
        {
            visit(*StateDescriptors().FindByType(Ecs::ComponentTypeIdOf<Component>()), [member](const Row& row, bool create) -> void*
            {
                std::optional<Component>& value = row.record->*member;
                return value ? &*value : create ? &value.emplace() : nullptr;
            });
        };
        const auto authored = [&]<typename Component>(std::optional<Component> SpawnRecord::* member)
        {
            visit(*SceneEcs::Descriptors().FindByType(Ecs::ComponentTypeIdOf<Component>()), [member](const Row& row, bool create) -> void*
            {
                if(!row.spawned)
                {
                    return nullptr;
                }

                std::optional<Component>& value = row.spawned->*member;
                return value ? &*value : create ? &value.emplace() : nullptr;
            });
        };
        visit(*StateDescriptors().FindByType(Ecs::ComponentTypeIdOf<SpawnState>()), [](const Row& row, bool) -> void*
        {
            return row.spawned ? &row.spawned->spawn : nullptr;
        });
        authored(&SpawnRecord::physics);
        authored(&SpawnRecord::triggerCollider);
        authored(&SpawnRecord::characterController);
        authored(&SpawnRecord::script);
        authored(&SpawnRecord::light);
        state(&ObjectRecord::body);
        state(&ObjectRecord::character);
        state(&ObjectRecord::rotation);
        state(&ObjectRecord::audio);
    }

    void WriteVariables(DescriptorBinary::ByteWriter& writer, DescriptorBinary::StringTable& strings, const Variables& variables)
    {
        writer.U32(static_cast<std::uint32_t>(variables.size()));

        for(const auto& [name, value] : variables)
        {
            writer.U32(strings.Intern(name));
            writer.U8(static_cast<std::uint8_t>(value.index()));

            switch(static_cast<Kind>(value.index()))
            {
            case Kind::Bool:
                writer.U8(std::get<bool>(value) ? 1 : 0);
                break;
            case Kind::Integer:
                writer.U64(static_cast<std::uint64_t>(std::get<std::int64_t>(value)));
                break;
            case Kind::Number:
                writer.F32(std::get<float>(value));
                break;
            case Kind::Text:
                writer.U32(strings.Intern(std::get<std::string>(value)));
                break;
            case Kind::Vector:
            {
                const Vector3& vector = std::get<Vector3>(value);
                writer.F32(vector.x);
                writer.F32(vector.y);
                writer.F32(vector.z);
                break;
            }
            }
        }
    }

    const std::string& TextAt(const std::vector<std::string>& strings, std::uint32_t index)
    {
        if(index >= strings.size())
        {
            throw std::runtime_error("a text is missing");
        }

        return strings[index];
    }

    void ReadVariables(DescriptorBinary::ByteReader& reader, const std::vector<std::string>& strings, Variables& variables)
    {
        const std::uint32_t count = reader.U32();

        for(std::uint32_t index = 0; index < count; ++index)
        {
            const std::string& name = TextAt(strings, reader.U32());
            Value value;

            switch(static_cast<Kind>(reader.U8()))
            {
            case Kind::Bool:
                value = reader.U8() != 0;
                break;
            case Kind::Integer:
                value = static_cast<std::int64_t>(reader.U64());
                break;
            case Kind::Number:
                value = reader.F32();
                break;
            case Kind::Text:
                value = TextAt(strings, reader.U32());
                break;
            case Kind::Vector:
            {
                Vector3 vector;
                vector.x = reader.F32();
                vector.y = reader.F32();
                vector.z = reader.F32();
                value = vector;
                break;
            }
            default:
                throw std::runtime_error("a variable has an unknown kind");
            }

            std::string error;

            if(!SetVariable(variables, name, std::move(value), error))
            {
                throw std::runtime_error(error);
            }
        }
    }

    // Level: the objects (id, flags, variables), the level's variables, then one blob per component type that any object has, each with
    // its size, so a type that no longer exists can be passed over.
    void WriteLevel(DescriptorBinary::ByteWriter& writer, DescriptorBinary::StringTable& strings, const LevelRecord& level)
    {
        // The component list is shared with reading, which fills the rows in; writing only looks.
        LevelRecord& source = const_cast<LevelRecord&>(level);
        std::vector<Row> rows;
        const auto written = [](const auto& entry)
        {
            if constexpr(requires { entry.second.state; })
            {
                return !entry.second.state.sessionOnly;
            }
            else
            {
                return !entry.second.sessionOnly;
            }
        };
        writer.U32(static_cast<std::uint32_t>(std::ranges::count_if(level.objects, written) + std::ranges::count_if(level.spawned, written)));
        const auto add = [&](const std::string& id, const Row& row)
        {
            if(row.record->sessionOnly)
            {
                return;
            }

            writer.U32(strings.Intern(id));
            writer.U8((row.record->destroyed ? 1 : 0) | (row.spawned ? 2 : 0));
            WriteVariables(writer, strings, row.record->variables);
            rows.push_back(row);
        };

        for(auto& [id, record] : source.objects)
        {
            add(id, {&record, nullptr});
        }

        for(auto& [id, record] : source.spawned)
        {
            add(id, {&record.state, &record});
        }

        WriteVariables(writer, strings, level.variables);
        ForEachComponent([&](const Ecs::ComponentDescriptor& descriptor, const auto& get)
        {
            std::vector<std::uint32_t> entities;
            std::vector<const void*> values;

            for(std::uint32_t index = 0; index < rows.size(); ++index)
            {
                if(const void* value = get(rows[index], false))
                {
                    entities.push_back(index);
                    values.push_back(value);
                }
            }

            if(entities.empty())
            {
                return;
            }

            DescriptorBinary::ByteWriter section;
            DescriptorBinary::WriteSection(section, strings, descriptor, entities, values);
            writer.U32(static_cast<std::uint32_t>(section.Size()));
            writer.U32(strings.Intern(descriptor.key));
            writer.Append(section.Bytes());
        });
        writer.U32(0);

        // Version 3: the level's saved runtime decals.
        writer.U32(static_cast<std::uint32_t>(level.decals.size()));

        for(const DecalRecord& decal : level.decals)
        {
            writer.U32(strings.Intern(decal.material));

            for(const float value : decal.world)
            {
                writer.F32(value);
            }

            writer.F32(decal.opacity);
            writer.U32(static_cast<std::uint32_t>(decal.priority));
            writer.U8(decal.receiverMask);
            writer.F32(decal.lifetime);
            writer.F32(decal.fadeSeconds);
        }
    }

    void ReadLevel(DescriptorBinary::ByteReader& reader, const std::vector<std::string>& strings, LevelRecord& level,
        std::vector<std::string>* notes, std::uint32_t version)
    {
        const std::uint32_t count = reader.U32();
        std::vector<Row> rows;

        for(std::uint32_t index = 0; index < count; ++index)
        {
            const std::string& id = TextAt(strings, reader.U32());
            const std::uint8_t flags = reader.U8();
            Row row;

            if(flags & 2)
            {
                SpawnRecord& spawned = level.spawned[id];
                row = {&spawned.state, &spawned};
            }
            else
            {
                row = {&level.objects[id], nullptr};
            }

            row.record->destroyed = (flags & 1) != 0;
            ReadVariables(reader, strings, row.record->variables);
            rows.push_back(row);
        }

        ReadVariables(reader, strings, level.variables);

        while(const std::uint32_t size = reader.U32())
        {
            const std::string& key = TextAt(strings, reader.U32());
            const std::span<const std::byte> bytes = reader.Take(size);
            bool known = false;
            ForEachComponent([&](const Ecs::ComponentDescriptor& descriptor, const auto& get)
            {
                if(descriptor.key != key)
                {
                    return;
                }

                known = true;
                DescriptorBinary::ByteReader section(bytes);
                DescriptorBinary::ReadSection(section, strings, descriptor, [&](std::uint32_t entity) -> void*
                {
                    return entity < rows.size() ? get(rows[entity], true) : nullptr;
                });
            });

            if(!known && notes)
            {
                notes->push_back("'" + key + "' no longer exists and was left out.");
            }
        }

        if(version < 3)
        {
            return;
        }

        for(std::uint32_t count = reader.U32(); count > 0; --count)
        {
            DecalRecord decal;
            decal.material = TextAt(strings, reader.U32());

            for(float& value : decal.world)
            {
                value = reader.F32();
            }

            decal.opacity = reader.F32();
            decal.priority = static_cast<std::int32_t>(reader.U32());
            decal.receiverMask = reader.U8();
            decal.lifetime = reader.F32();
            decal.fadeSeconds = reader.F32();
            level.decals.push_back(std::move(decal));
        }
    }
}

const Ecs::DescriptorRegistry& StateDescriptors()
{
    static const Ecs::DescriptorRegistry registry = []
    {
        Ecs::DescriptorRegistry built;
        Register<BodyState>(built, "body_state", BodyFields);
        Register<CharacterState>(built, "character_state", CharacterFields);
        Register<RotationState>(built, "rotation_state", RotationFields);
        Register<AudioSourceState>(built, "audio_source_state", AudioFields);
        Register<SpawnState>(built, "spawn_state", SpawnFields);
        return built;
    }();
    return registry;
}

bool SetVariable(Variables& variables, std::string_view name, Value value, std::string& error)
{
    if(name.empty() || name.size() > MaximumVariableName)
    {
        error = "A saved variable needs a name of 1 to " + std::to_string(MaximumVariableName) + " characters.";
        return false;
    }

    const auto* text = std::get_if<std::string>(&value);
    const auto* number = std::get_if<float>(&value);
    const auto* vector = std::get_if<Vector3>(&value);

    if(text && text->size() > MaximumVariableText)
    {
        error = "A saved text can be at most " + std::to_string(MaximumVariableText) + " bytes long.";
        return false;
    }

    if((number && !std::isfinite(*number)) ||
        (vector && (!std::isfinite(vector->x) || !std::isfinite(vector->y) || !std::isfinite(vector->z))))
    {
        error = "A saved number must be finite.";
        return false;
    }

    const auto found = variables.find(name);

    if(found != variables.end())
    {
        found->second = std::move(value);
        return true;
    }

    if(variables.size() >= MaximumVariables)
    {
        error = "At most " + std::to_string(MaximumVariables) + " variables can be saved in one place.";
        return false;
    }

    variables.emplace(std::string(name), std::move(value));
    return true;
}

std::vector<std::byte> Encode(const Data& data)
{
    DescriptorBinary::StringTable strings;
    DescriptorBinary::ByteWriter body;
    body.U32(strings.Intern(data.scene));
    WriteVariables(body, strings, data.game);
    body.U32(static_cast<std::uint32_t>(data.levels.size()));

    for(const auto& [id, level] : data.levels)
    {
        body.U32(strings.Intern(id));
        WriteLevel(body, strings, level);
    }

    body.U8(data.heldLevels ? 1 : 0);

    if(data.heldLevels)
    {
        body.U32(static_cast<std::uint32_t>(data.heldLevels->size()));

        for(const auto& [id, active] : *data.heldLevels)
        {
            body.U32(strings.Intern(id));
            body.U8(active ? 1 : 0);
        }
    }

    DescriptorBinary::ByteWriter content;
    content.U32(static_cast<std::uint32_t>(strings.Strings().size()));

    for(const std::string& text : strings.Strings())
    {
        content.U32(static_cast<std::uint32_t>(text.size()));
        content.Append(std::as_bytes(std::span(text.data(), text.size())));
    }

    content.Append(body.Bytes());
    content.U64(data.weather.size());
    content.Append(data.weather);
    content.U64(data.matter.size());
    content.Append(data.matter);

    DescriptorBinary::ByteWriter file;
    file.Append(std::as_bytes(std::span(Magic)));
    file.U32(FormatVersion);
    file.U32(0);
    file.U64(content.Size());
    file.U64(Hash(content.Bytes()));
    file.Append(content.Bytes());
    return file.Take();
}

bool Decode(std::span<const std::byte> bytes, Data& data, std::string& error, std::vector<std::string>* notes)
{
    Data read;

    try
    {
        DescriptorBinary::ByteReader header(bytes);

        if(bytes.size() < 32 || std::memcmp(header.Take(sizeof(Magic)).data(), Magic, sizeof(Magic)) != 0)
        {
            throw std::runtime_error("it is not a saved game");
        }

        const std::uint32_t version = header.U32();

        if(version > FormatVersion)
        {
            throw std::runtime_error("it was written by a newer version of the game");
        }

        header.U32();
        const std::uint64_t size = header.U64();
        const std::uint64_t hash = header.U64();

        if(size != header.Remaining() || hash != Hash(bytes.subspan(header.Position())))
        {
            throw std::runtime_error("the file is damaged");
        }

        DescriptorBinary::ByteReader reader(bytes.subspan(header.Position()));
        std::vector<std::string> strings;
        const std::uint32_t texts = reader.U32();

        for(std::uint32_t index = 0; index < texts; ++index)
        {
            const std::span<const std::byte> text = reader.Take(reader.U32());
            strings.emplace_back(reinterpret_cast<const char*>(text.data()), text.size());
        }

        read.scene = TextAt(strings, reader.U32());
        ReadVariables(reader, strings, read.game);
        const std::uint32_t levels = reader.U32();

        for(std::uint32_t index = 0; index < levels; ++index)
        {
            ReadLevel(reader, strings, read.levels[TextAt(strings, reader.U32())], notes, version);
        }

        if(version >= 2 && reader.U8() != 0)
        {
            read.heldLevels.emplace();

            for(std::uint32_t count = reader.U32(); count > 0; --count)
            {
                const std::string& id = TextAt(strings, reader.U32());
                read.heldLevels->insert_or_assign(id, reader.U8() != 0);
            }
        }

        const std::uint64_t weather = reader.U64();

        if(version >= 4 ? weather > reader.Remaining() : weather != reader.Remaining())
        {
            throw std::runtime_error("the file is damaged");
        }

        const std::span<const std::byte> state = reader.Take(static_cast<std::size_t>(weather));
        read.weather.assign(state.begin(), state.end());

        if(version >= 4)
        {
            const std::uint64_t matter = reader.U64();

            if(matter != reader.Remaining())
            {
                throw std::runtime_error("the file is damaged");
            }

            const std::span<const std::byte> particles = reader.Take(static_cast<std::size_t>(matter));
            read.matter.assign(particles.begin(), particles.end());
        }
    }
    catch(const std::exception& exception)
    {
        error = std::string("The saved game cannot be read: ") + exception.what() + ".";
        return false;
    }

    data = std::move(read);
    error.clear();
    return true;
}

bool IsSlotName(std::string_view slot)
{
    const auto allowed = [](char character)
    {
        return std::isalnum(static_cast<unsigned char>(character)) || character == '-' || character == '_' || character == ' ';
    };

    if(slot.empty() || slot.size() > 64 || slot.front() == ' ' || slot.back() == ' ' || !std::ranges::all_of(slot, allowed))
    {
        return false;
    }

    // Device names stay devices with an extension.
    std::string upper(slot);
    std::ranges::transform(upper, upper.begin(), [](char character) { return static_cast<char>(std::toupper(static_cast<unsigned char>(character))); });
    const bool numbered = upper.size() == 4 && (upper.starts_with("COM") || upper.starts_with("LPT")) && std::isdigit(static_cast<unsigned char>(upper[3]));
    return upper != "CON" && upper != "PRN" && upper != "AUX" && upper != "NUL" && !numbered;
}

std::filesystem::path SlotPath(const std::filesystem::path& directory, std::string_view slot)
{
    return directory / (std::string(slot) + ".save");
}

bool WriteSlot(const std::filesystem::path& directory, std::string_view slot, std::span<const std::byte> bytes, std::string& error)
{
    const std::filesystem::path path = SlotPath(directory, slot);
    std::filesystem::path partial = path;
    partial += ".partial";
    std::error_code code;
    std::filesystem::create_directories(directory, code);

    {
        std::ofstream file(partial, std::ios::binary | std::ios::trunc);
        file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        file.flush();

        if(!file)
        {
            error = "The saved game could not be written to " + directory.string() + ".";
            file.close();
            std::filesystem::remove(partial, code);
            return false;
        }
    }

    if(!MoveFileExW(partial.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        error = "The saved game could not replace the older one (Windows error " + std::to_string(GetLastError()) + ").";
        std::filesystem::remove(partial, code);
        return false;
    }

    error.clear();
    return true;
}

bool ReadSlot(const std::filesystem::path& directory, std::string_view slot, std::vector<std::byte>& bytes, std::string& error)
{
    const std::filesystem::path path = SlotPath(directory, slot);
    std::error_code code;
    const std::uintmax_t size = std::filesystem::file_size(path, code);

    if(code || size > MaximumFileBytes)
    {
        error = "There is no readable saved game '" + std::string(slot) + "'.";
        return false;
    }

    bytes.resize(static_cast<std::size_t>(size));
    std::ifstream file(path, std::ios::binary);

    if(!file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size())))
    {
        error = "The saved game '" + std::string(slot) + "' could not be read.";
        return false;
    }

    error.clear();
    return true;
}
}
