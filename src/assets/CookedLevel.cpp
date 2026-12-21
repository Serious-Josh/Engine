#include "assets/CookedLevel.h"

#include "assets/CookedValidation.h"
#include "Core/JobPool.h"
#include "Scene/DescriptorBinary.h"
#include "Scene/SceneEcsComponents.h"
#include "Scene/SceneSerializer.h"

#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>

namespace CookedLevel
{
namespace
{
using DescriptorBinary::ByteReader;
using DescriptorBinary::ByteWriter;
using DescriptorBinary::StringTable;

constexpr char Magic[8] = {'E', 'N', 'G', 'C', 'L', 'V', '0', '1'};
constexpr std::uint32_t HeaderBytes = 64;
constexpr std::uint32_t SectionEntryBytes = 32;
constexpr std::uint32_t SectionVersion = 1;
constexpr std::uint32_t NoIndex = 0xFFFFFFFFu;

constexpr std::uint32_t FourCC(const char (&text)[5])
{
    return std::uint32_t(std::uint8_t(text[0])) | (std::uint32_t(std::uint8_t(text[1])) << 8) |
        (std::uint32_t(std::uint8_t(text[2])) << 16) | (std::uint32_t(std::uint8_t(text[3])) << 24);
}

constexpr std::uint32_t Strings = FourCC("STRS");
constexpr std::uint32_t Guids = FourCC("GUID");
constexpr std::uint32_t Objects = FourCC("OBJS");
constexpr std::uint32_t Components = FourCC("CMPS");
constexpr std::uint32_t Settings = FourCC("SETT");
constexpr std::uint32_t Meshes = FourCC("MESH");
constexpr std::uint32_t Environment = FourCC("ENVB");
constexpr std::uint32_t Manifest = FourCC("RESM");
constexpr std::uint32_t Levels = FourCC("LEVL");

constexpr std::array<std::uint32_t, 8> LocalSections{Strings, Guids, Objects, Components, Settings, Meshes, Environment, Manifest};
constexpr std::array<std::uint32_t, 9> WorldSections{Strings, Guids, Objects, Components, Settings, Meshes, Environment, Manifest,
    Levels};

[[noreturn]] void Fail(const std::string& message)
{
    throw std::runtime_error("Cooked level: " + message);
}

void Require(bool condition, const std::string& message)
{
    if(!condition)
    {
        Fail(message);
    }
}

std::string SectionName(std::uint32_t id)
{
    std::string name(4, ' ');

    for(int index = 0; index < 4; ++index)
    {
        name[index] = static_cast<char>((id >> (8 * index)) & 0xFF);
    }

    return name;
}

// ---- Writing ----

void WriteTransformFloats(ByteWriter& writer, const Vector3& value)
{
    writer.F32(value.x);
    writer.F32(value.y);
    writer.F32(value.z);
}

void WriteManifest(ByteWriter& writer, StringTable& strings, const LevelManifest& manifest)
{
    writer.U32(static_cast<std::uint32_t>(manifest.meshes.size()));
    writer.U32(static_cast<std::uint32_t>(manifest.materials.size()));
    writer.U32(static_cast<std::uint32_t>(manifest.scripts.size()));
    writer.U32(0);

    for(const auto* map : {&manifest.meshes, &manifest.materials, &manifest.scripts})
    {
        for(const auto& [reference, count] : *map)
        {
            writer.U32(strings.Intern(reference));
            writer.U32(count);
        }
    }
}

ByteWriter WriteGuids(StringTable& strings, const SceneDocument& document)
{
    ByteWriter writer;
    writer.U32(static_cast<std::uint32_t>(document.objects.size()));
    writer.U32(0);
    writer.U64(0);

    for(const SceneObjectDocument& object : document.objects)
    {
        writer.U32(strings.Intern(object.id));
    }

    return writer;
}

ByteWriter WriteObjects(StringTable& strings, const SceneDocument& document)
{
    std::size_t pairs = 0;

    for(const SceneObjectDocument& object : document.objects)
    {
        Require(!object.parentIsLevelNode, "object " + object.id + " is a composite Level-node child, which is never cooked.");
        pairs += object.materialSlotBindings.size();
    }

    Require(pairs <= NoIndex, "too many material slot bindings.");
    ByteWriter writer;
    writer.U32(static_cast<std::uint32_t>(document.objects.size()));
    writer.U32(static_cast<std::uint32_t>(pairs));
    writer.U64(0);

    for(const SceneObjectDocument& object : document.objects)
    {
        writer.U32(strings.Intern(object.name));
    }

    writer.Align16();

    for(const SceneObjectDocument& object : document.objects)
    {
        writer.U32(object.parentID.empty() ? NoIndex : strings.Intern(object.parentID));
    }

    writer.Align16();

    for(const SceneObjectDocument& object : document.objects)
    {
        WriteTransformFloats(writer, object.transform.position);
        WriteTransformFloats(writer, object.transform.rotation);
        WriteTransformFloats(writer, object.transform.scale);
    }

    writer.Align16();

    for(const SceneObjectDocument& object : document.objects)
    {
        writer.U32(strings.Intern(object.meshReference));
    }

    writer.Align16();

    for(const SceneObjectDocument& object : document.objects)
    {
        writer.U32(strings.Intern(object.materialReference));
    }

    writer.Align16();
    std::uint32_t offset = 0;

    for(const SceneObjectDocument& object : document.objects)
    {
        writer.U32(offset);
        writer.U32(static_cast<std::uint32_t>(object.materialSlotBindings.size()));
        offset += static_cast<std::uint32_t>(object.materialSlotBindings.size());
    }

    writer.Align16();

    for(const SceneObjectDocument& object : document.objects)
    {
        for(const auto& [slot, reference] : object.materialSlotBindings)
        {
            writer.U32(strings.Intern(slot));
            writer.U32(strings.Intern(reference));
        }
    }

    return writer;
}

ByteWriter WriteComponents(StringTable& strings, const SceneDocument& document)
{
    ByteWriter writer;
    const std::size_t countOffset = writer.Size();
    writer.U32(0);
    writer.U32(0);
    writer.U64(0);
    std::uint32_t sections = 0;

    for(const SceneEcs::DocumentComponentSlot& slot : SceneEcs::DocumentComponentSlots())
    {
        std::vector<std::uint32_t> entities;
        std::vector<const void*> values;

        for(std::size_t index = 0; index < document.objects.size(); ++index)
        {
            if(const void* value = slot.get(document.objects[index]))
            {
                entities.push_back(static_cast<std::uint32_t>(index));
                values.push_back(value);
            }
        }

        if(!entities.empty())
        {
            DescriptorBinary::WriteSection(writer, strings, SceneEcs::DescriptorFor(slot.key), entities, values);
            ++sections;
        }
    }

    writer.PatchU32(countOffset, sections);
    return writer;
}

ByteWriter WriteSettings(const SceneDocument& document)
{
    SceneDocument settings = document;
    settings.objects.clear();
    std::string json;
    std::string error;
    // The call first: the message is built from the error it fills.
    const bool written = SerializeSceneDocument(settings, json, &error);
    Require(written, "the scene settings cannot be written: " + error);
    Require(json.size() <= NoIndex, "the scene settings exceed 4 GiB.");
    ByteWriter writer;
    writer.U32(SceneDocument::kSchemaVersion);
    writer.U32(static_cast<std::uint32_t>(json.size()));
    writer.U64(0);
    writer.Append(std::as_bytes(std::span(json.data(), json.size())));
    return writer;
}

ByteWriter WriteMeshes(StringTable& strings, const CookedScene::Metadata& metadata)
{
    // Distinct bindings in first-use order; objects name theirs by index.
    std::vector<const CookedScene::MeshBinding*> distinct;
    std::vector<std::uint32_t> objectIndices;
    std::map<std::string, std::vector<std::uint32_t>> byReference;

    for(std::size_t index = 0; index < metadata.meshes.size(); ++index)
    {
        const auto& binding = metadata.meshes[index];

        if(!binding)
        {
            objectIndices.push_back(NoIndex);
            continue;
        }

        std::vector<std::uint32_t>& candidates = byReference[metadata.document.objects[index].meshReference];
        std::uint32_t found = NoIndex;

        for(const std::uint32_t candidate : candidates)
        {
            if(*distinct[candidate] == *binding)
            {
                found = candidate;
                break;
            }
        }

        if(found == NoIndex)
        {
            found = static_cast<std::uint32_t>(distinct.size());
            distinct.push_back(&*binding);
            candidates.push_back(found);
        }

        objectIndices.push_back(found);
    }

    std::size_t slots = 0;

    for(const auto* binding : distinct)
    {
        slots += binding->slots.size();
    }

    ByteWriter writer;
    writer.U32(static_cast<std::uint32_t>(distinct.size()));
    writer.U32(static_cast<std::uint32_t>(slots));
    writer.U32(static_cast<std::uint32_t>(objectIndices.size()));
    writer.U32(0);
    std::uint32_t slotOffset = 0;

    for(const auto* binding : distinct)
    {
        writer.U64(binding->generation);
        writer.U64(binding->payload.payloadBytes);
        writer.U32(binding->payload.cookCompatibility);
        writer.U32(binding->payload.formatVersion);
        writer.U32(slotOffset);
        writer.U32(static_cast<std::uint32_t>(binding->slots.size()));

        for(const std::uint8_t byte : binding->payload.payloadSHA256)
        {
            writer.U8(byte);
        }

        slotOffset += static_cast<std::uint32_t>(binding->slots.size());
    }

    writer.Align16();

    for(const auto* binding : distinct)
    {
        for(const MeshMaterialSlot& slot : binding->slots)
        {
            writer.U32(strings.Intern(slot.id));
            writer.U32(strings.Intern(slot.name));
            writer.U32(slot.sourceMaterialIndex);
        }
    }

    writer.Align16();

    for(const std::uint32_t index : objectIndices)
    {
        writer.U32(index);
    }

    return writer;
}

ByteWriter WriteEnvironment(const CookedScene::Metadata& metadata)
{
    ByteWriter writer;
    writer.U32(metadata.environment ? 1 : 0);
    writer.U32(0);
    writer.U64(metadata.environment ? metadata.environment->generation : 0);

    for(std::size_t index = 0; index < 32; ++index)
    {
        writer.U8(metadata.environment ? std::to_integer<std::uint8_t>(metadata.environment->sha256[index]) : 0);
    }

    return writer;
}

ByteWriter WriteLevels(StringTable& strings, std::span<const LevelEntry> levels)
{
    ByteWriter writer;
    writer.U32(static_cast<std::uint32_t>(levels.size()));
    writer.U32(0);
    writer.U64(0);

    for(const LevelEntry& level : levels)
    {
        const auto path = level.relativePath.generic_u8string();
        writer.U32(strings.Intern(std::string_view(reinterpret_cast<const char*>(path.data()), path.size())));
        writer.U32(0);
        writer.U64(0);
        WriteManifest(writer, strings, level.manifest);
    }

    return writer;
}

ByteWriter WriteStrings(const StringTable& strings)
{
    ByteWriter writer;
    std::uint64_t total = 0;

    for(const std::string& text : strings.Strings())
    {
        total += text.size();
    }

    Require(total <= NoIndex && strings.Strings().size() < NoIndex, "the string table exceeds 4 GiB.");
    writer.U32(static_cast<std::uint32_t>(strings.Strings().size()));
    writer.U32(0);
    writer.U64(total);
    std::uint32_t offset = 0;

    for(const std::string& text : strings.Strings())
    {
        writer.U32(offset);
        offset += static_cast<std::uint32_t>(text.size());
    }

    writer.U32(offset);
    writer.Align16();

    for(const std::string& text : strings.Strings())
    {
        writer.Append(std::as_bytes(std::span(text.data(), text.size())));
    }

    return writer;
}

// ---- Reading ----

std::vector<std::string> ReadStrings(ByteReader& reader, const CookedScene::Policy& policy)
{
    const std::uint32_t count = reader.U32();
    Require(reader.U32() == 0, "the string table's reserved bytes are not zero.");
    const std::uint64_t total = reader.U64();
    Require(count < NoIndex && std::uint64_t(count + 1) * 4 <= reader.Remaining(), "the string table count does not fit.");
    std::vector<std::uint32_t> offsets(count + 1);

    for(std::uint32_t& offset : offsets)
    {
        offset = reader.U32();
    }

    reader.Align16();
    Require(offsets.front() == 0 && offsets.back() == total && total == reader.Remaining(), "the string table's offsets do not match its bytes.");
    const std::span<const std::byte> bytes = reader.Take(static_cast<std::size_t>(total));
    std::vector<std::string> strings;
    strings.reserve(count);

    for(std::uint32_t index = 0; index < count; ++index)
    {
        Require(offsets[index] <= offsets[index + 1], "the string table's offsets decrease.");
        const std::size_t length = offsets[index + 1] - offsets[index];
        Require(length <= policy.maxStringBytes, "a string is " + std::to_string(length) + " bytes (at most " +
            std::to_string(policy.maxStringBytes) + ").");
        strings.emplace_back(reinterpret_cast<const char*>(bytes.data()) + offsets[index], length);
    }

    return strings;
}

const std::string& StringAt(std::span<const std::string> strings, std::uint32_t index)
{
    Require(index < strings.size(), "string index " + std::to_string(index) + " of " + std::to_string(strings.size()) + ".");
    return strings[index];
}

float ReadFinite(ByteReader& reader)
{
    const float value = reader.F32();
    Require(std::isfinite(value), "a transform value is not finite.");
    return value;
}

Vector3 ReadVector(ByteReader& reader)
{
    const float x = ReadFinite(reader);
    const float y = ReadFinite(reader);
    const float z = ReadFinite(reader);
    return {x, y, z};
}

LevelManifest ReadManifest(ByteReader& reader, std::span<const std::string> strings)
{
    const std::uint32_t counts[3] = {reader.U32(), reader.U32(), reader.U32()};
    Require(reader.U32() == 0, "a manifest's reserved bytes are not zero.");
    Require((std::uint64_t(counts[0]) + counts[1] + counts[2]) * 8 <= reader.Remaining(), "a manifest does not fit.");
    LevelManifest manifest;
    std::map<std::string, std::uint32_t>* maps[3] = {&manifest.meshes, &manifest.materials, &manifest.scripts};

    for(int kind = 0; kind < 3; ++kind)
    {
        for(std::uint32_t index = 0; index < counts[kind]; ++index)
        {
            const std::string& reference = StringAt(strings, reader.U32());
            const std::uint32_t count = reader.U32();
            Require(count != 0 && maps[kind]->emplace(reference, count).second, "a manifest entry is zero or repeated.");
        }
    }

    return manifest;
}

void ReadObjects(ByteReader& guids, ByteReader& objects, std::span<const std::string> strings, SceneDocument& document,
    const CookedScene::Policy& policy)
{
    const std::uint32_t count = guids.U32();
    Require(guids.U32() == 0 && guids.U64() == 0, "the GUID table's reserved bytes are not zero.");
    Require(count <= policy.maxObjects && std::uint64_t(count) * 4 == guids.Remaining(), "the GUID table does not match its size.");
    document.objects.assign(count, SceneObjectDocument{});

    for(SceneObjectDocument& object : document.objects)
    {
        object.id = StringAt(strings, guids.U32());
    }

    Require(objects.U32() == count, "the object columns and the GUID table differ in count.");
    const std::uint32_t pairs = objects.U32();
    Require(objects.U64() == 0, "the object columns' reserved bytes are not zero.");
    Require(std::uint64_t(count) * (4 * 6 + 36) + std::uint64_t(pairs) * 8 <= objects.Remaining(), "the object columns do not fit.");

    for(SceneObjectDocument& object : document.objects)
    {
        object.name = StringAt(strings, objects.U32());
    }

    objects.Align16();

    for(SceneObjectDocument& object : document.objects)
    {
        const std::uint32_t parent = objects.U32();
        object.parentID = parent == NoIndex ? std::string{} : StringAt(strings, parent);
        Require(parent == NoIndex || !object.parentID.empty(), "object " + object.id + " names an empty parent.");
    }

    objects.Align16();

    for(SceneObjectDocument& object : document.objects)
    {
        object.transform.position = ReadVector(objects);
        object.transform.rotation = ReadVector(objects);
        object.transform.scale = ReadVector(objects);
    }

    objects.Align16();

    for(SceneObjectDocument& object : document.objects)
    {
        object.meshReference = StringAt(strings, objects.U32());
    }

    objects.Align16();

    for(SceneObjectDocument& object : document.objects)
    {
        object.materialReference = StringAt(strings, objects.U32());
    }

    objects.Align16();
    std::vector<std::pair<std::uint32_t, std::uint32_t>> ranges(count);
    std::uint64_t expected = 0;

    for(auto& [offset, length] : ranges)
    {
        offset = objects.U32();
        length = objects.U32();
        Require(offset == expected, "the slot binding ranges are not contiguous.");
        expected += length;
    }

    Require(expected == pairs, "the slot binding ranges do not cover the pairs.");
    objects.Align16();

    for(std::size_t index = 0; index < count; ++index)
    {
        for(std::uint32_t pair = 0; pair < ranges[index].second; ++pair)
        {
            const std::string& slot = StringAt(strings, objects.U32());
            const std::string& reference = StringAt(strings, objects.U32());
            Require(document.objects[index].materialSlotBindings.emplace(slot, reference).second,
                "object " + document.objects[index].id + " binds slot " + slot + " twice.");
        }
    }
}

void ReadComponents(ByteReader& reader, std::span<const std::string> strings, SceneDocument& document)
{
    const std::uint32_t sections = reader.U32();
    Require(reader.U32() == 0 && reader.U64() == 0, "the component table's reserved bytes are not zero.");
    const auto slots = SceneEcs::DocumentComponentSlots();
    std::size_t next = 0;

    for(std::uint32_t section = 0; section < sections; ++section)
    {
        const std::string key(DescriptorBinary::PeekSectionKey(reader, strings));
        std::size_t slotIndex = next;

        while(slotIndex < slots.size() && slots[slotIndex].key != key)
        {
            ++slotIndex;
        }

        Require(slotIndex < slots.size(), SceneEcs::FindDocumentComponentSlot(key) != nullptr ?
            "component '" + key + "' is repeated or out of order." :
            "component '" + key + "' is not known to this Engine (newer data).");
        const SceneEcs::DocumentComponentSlot& slot = slots[slotIndex];
        next = slotIndex + 1;
        DescriptorBinary::ReadSection(reader, strings, SceneEcs::DescriptorFor(slot.key), [&](std::uint32_t entity) -> void*
        {
            return entity < document.objects.size() ? slot.emplace(document.objects[entity]) : nullptr;
        });
    }
}

SceneDocument ReadSettings(ByteReader& reader)
{
    const std::uint32_t schemaVersion = reader.U32();
    const std::uint32_t bytes = reader.U32();
    Require(reader.U64() == 0, "the settings' reserved bytes are not zero.");
    Require(schemaVersion <= SceneDocument::kSchemaVersion, "the scene settings use schema " + std::to_string(schemaVersion) +
        ", newer than this Engine's " + std::to_string(SceneDocument::kSchemaVersion) + ".");
    const std::span<const std::byte> json = reader.Take(bytes);
    SceneDocument header;
    std::string error;
    const bool parsed = ParseSceneHeader(std::string_view(reinterpret_cast<const char*>(json.data()), json.size()), header, &error);
    Require(parsed, "the scene settings are invalid: " + error);
    return header;
}

void ReadMeshes(ByteReader& reader, std::span<const std::string> strings, CookedScene::Metadata& metadata)
{
    const std::uint32_t distinctCount = reader.U32();
    const std::uint32_t slotCount = reader.U32();
    const std::uint32_t objectCount = reader.U32();
    Require(reader.U32() == 0, "the mesh bindings' reserved bytes are not zero.");
    Require(objectCount == metadata.document.objects.size(), "the mesh bindings and the objects differ in count.");
    Require(std::uint64_t(distinctCount) * 64 + std::uint64_t(slotCount) * 12 + std::uint64_t(objectCount) * 4 <= reader.Remaining(),
        "the mesh bindings do not fit.");
    struct Range
    {
        std::uint32_t offset = 0;
        std::uint32_t count = 0;
    };
    std::vector<CookedScene::MeshBinding> distinct(distinctCount);
    std::vector<Range> ranges(distinctCount);
    std::uint64_t expected = 0;

    for(std::uint32_t index = 0; index < distinctCount; ++index)
    {
        CookedScene::MeshBinding& binding = distinct[index];
        binding.generation = reader.U64();
        binding.payload.payloadBytes = reader.U64();
        binding.payload.cookCompatibility = reader.U32();
        const std::uint32_t format = reader.U32();
        Require(format <= 0xFFFF, "a mesh binding's format version is out of range.");
        binding.payload.formatVersion = static_cast<std::uint16_t>(format);
        ranges[index] = {reader.U32(), reader.U32()};
        Require(ranges[index].offset == expected, "the mesh slot ranges are not contiguous.");
        expected += ranges[index].count;

        for(std::uint8_t& byte : binding.payload.payloadSHA256)
        {
            byte = reader.U8();
        }
    }

    Require(expected == slotCount, "the mesh slot ranges do not cover the slots.");
    reader.Align16();

    for(std::uint32_t index = 0; index < distinctCount; ++index)
    {
        for(std::uint32_t slot = 0; slot < ranges[index].count; ++slot)
        {
            MeshMaterialSlot value;
            value.id = StringAt(strings, reader.U32());
            value.name = StringAt(strings, reader.U32());
            value.sourceMaterialIndex = reader.U32();
            distinct[index].slots.push_back(std::move(value));
        }
    }

    reader.Align16();
    metadata.meshes.assign(objectCount, std::nullopt);

    for(std::uint32_t index = 0; index < objectCount; ++index)
    {
        const std::uint32_t binding = reader.U32();
        Require(binding == NoIndex || binding < distinctCount, "an object names mesh binding " + std::to_string(binding) + ".");

        if(binding != NoIndex)
        {
            metadata.meshes[index] = distinct[binding];
        }
    }
}

void ReadEnvironment(ByteReader& reader, CookedScene::Metadata& metadata)
{
    const std::uint32_t present = reader.U32();
    Require(present <= 1 && reader.U32() == 0, "the environment binding's flags are invalid.");
    const std::uint64_t generation = reader.U64();
    EngineAssetPak::Digest digest{};

    for(std::byte& byte : digest)
    {
        byte = std::byte(reader.U8());
    }

    if(present == 1)
    {
        metadata.environment = CookedScene::EnvironmentBinding{generation, digest};
    }
    else
    {
        Require(generation == 0 && digest == EngineAssetPak::Digest{}, "an absent environment binding has values.");
    }
}

std::vector<LevelEntry> ReadLevels(ByteReader& reader, std::span<const std::string> strings)
{
    const std::uint32_t count = reader.U32();
    Require(reader.U32() == 0 && reader.U64() == 0, "the level list's reserved bytes are not zero.");
    Require(std::uint64_t(count) * 32 <= reader.Remaining(), "the level list does not fit.");
    std::vector<LevelEntry> levels(count);

    for(LevelEntry& level : levels)
    {
        const std::string& path = StringAt(strings, reader.U32());
        Require(reader.U32() == 0 && reader.U64() == 0, "a level entry's reserved bytes are not zero.");
        level.relativePath = std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(path.data()), path.size()));
        level.manifest = ReadManifest(reader, strings);
    }

    return levels;
}

void RequireConsumed(const ByteReader& reader, std::uint32_t id)
{
    Require(reader.Remaining() == 0, "section " + SectionName(id) + " has " + std::to_string(reader.Remaining()) + " unread bytes.");
}
} // namespace

bool IsCookedLevel(std::span<const std::byte> bytes) noexcept
{
    return bytes.size() >= sizeof(Magic) && std::memcmp(bytes.data(), Magic, sizeof(Magic)) == 0;
}

std::vector<std::byte> Encode(const Payload& payload, const CookedScene::Policy& policy)
{
    const CookedScene::Metadata& metadata = payload.metadata;
    const SceneDocument& document = metadata.document;
    std::string persistenceError;
    Require(ValidateSceneDocumentPersistence(document, &persistenceError), persistenceError);
    CookedValidation::ValidateMetadata(metadata, policy);
    Require(payload.manifest == LevelManifest::FromObjects(document.objects), "the manifest is not the document's objects'.");
    const bool world = document.kind == SceneKind::World;
    Require(world ? payload.levels.size() == document.members.size() : payload.levels.empty(),
        "the level list does not match the World's members.");

    StringTable strings;
    std::vector<std::pair<std::uint32_t, ByteWriter>> sections;
    sections.emplace_back(Guids, WriteGuids(strings, document));
    sections.emplace_back(Objects, WriteObjects(strings, document));
    sections.emplace_back(Components, WriteComponents(strings, document));
    sections.emplace_back(Settings, WriteSettings(document));
    sections.emplace_back(Meshes, WriteMeshes(strings, metadata));
    sections.emplace_back(Environment, WriteEnvironment(metadata));
    ByteWriter manifest;
    WriteManifest(manifest, strings, payload.manifest);
    sections.emplace_back(Manifest, std::move(manifest));

    if(world)
    {
        sections.emplace_back(Levels, WriteLevels(strings, payload.levels));
    }

    // The string table is complete only now; it is the first section.
    sections.insert(sections.begin(), {Strings, WriteStrings(strings)});

    ByteWriter writer;
    writer.Append(std::as_bytes(std::span(Magic)));
    writer.U32(PayloadVersion);
    writer.U32(HeaderBytes);
    writer.U64(0);
    writer.U32(world ? 1 : 0);
    writer.U32(static_cast<std::uint32_t>(sections.size()));
    writer.U32(0);
    writer.U32(0);
    writer.U64(0);
    writer.U64(0);
    writer.U64(0);
    // The section table: each section starts at the next 16-byte boundary after the previous one.
    std::uint64_t offset = HeaderBytes + std::uint64_t(sections.size()) * SectionEntryBytes;

    for(const auto& [id, section] : sections)
    {
        offset = (offset + 15) & ~std::uint64_t(15);
        writer.U32(id);
        writer.U32(SectionVersion);
        writer.U64(offset);
        writer.U64(section.Size());
        writer.U64(0);
        offset += section.Size();
    }

    for(const auto& [id, section] : sections)
    {
        writer.Align16();
        writer.Append(section.Bytes());
    }

    writer.Align16();
    std::vector<std::byte> bytes = writer.Take();
    Require(bytes.size() <= policy.maxBytes, "the payload is " + std::to_string(bytes.size()) + " bytes (at most " +
        std::to_string(policy.maxBytes) + ").");

    for(int index = 0; index < 8; ++index)
    {
        bytes[16 + index] = std::byte((std::uint64_t(bytes.size()) >> (8 * index)) & 0xFF);
    }

    return bytes;
}

std::vector<std::byte> Cook(const SceneDocument& document, std::span<const CookedScene::MeshInput> meshes,
    const ProjectAssetRegistry& registry, const CookedScene::Policy& policy, const CookedScene::EnvironmentInput* environment,
    std::span<const LevelEntry> levels)
{
    Payload payload;
    payload.metadata = CookedValidation::BuildMetadata(document, meshes, registry, policy, environment);
    payload.metadata.payloadVersion = PayloadVersion;
    payload.manifest = LevelManifest::FromObjects(document.objects);
    payload.levels.assign(levels.begin(), levels.end());
    return Encode(payload, policy);
}

Payload Decode(std::span<const std::byte> bytes, const CookedScene::Policy& policy)
{
    Require(bytes.size() >= HeaderBytes && bytes.size() <= policy.maxBytes, "the payload size is outside the admitted range.");
    Require(IsCookedLevel(bytes), "the magic is not ENGCLV01.");
    ByteReader header(bytes, sizeof(Magic));
    const std::uint32_t version = header.U32();
    Require(version == PayloadVersion, version > PayloadVersion ? "container version " + std::to_string(version) +
        " is newer than this Engine's " + std::to_string(PayloadVersion) + "." : "container version " + std::to_string(version) +
        " is not supported.");
    Require(header.U32() == HeaderBytes, "the header size is not 64.");
    Require(header.U64() == bytes.size(), "the total size does not match the payload.");
    const std::uint32_t kind = header.U32();
    Require(kind <= 1, "the level kind is invalid.");
    const std::uint32_t sectionCount = header.U32();
    const std::uint32_t codec = header.U32();
    Require(codec == 0, "codec " + std::to_string(codec) + " is not supported (payloads are stored).");
    Require(header.U32() == 0 && header.U64() == 0 && header.U64() == 0 && header.U64() == 0, "the header's reserved bytes are not zero.");
    const std::span<const std::uint32_t> expected = kind == 1 ? std::span<const std::uint32_t>(WorldSections) :
        std::span<const std::uint32_t>(LocalSections);
    Require(sectionCount == expected.size(), "the payload has " + std::to_string(sectionCount) + " sections (expected " +
        std::to_string(expected.size()) + ").");
    Require(std::uint64_t(HeaderBytes) + std::uint64_t(sectionCount) * SectionEntryBytes <= bytes.size(), "the section table is truncated.");

    std::vector<std::span<const std::byte>> spans;
    std::uint64_t end = HeaderBytes + std::uint64_t(sectionCount) * SectionEntryBytes;

    for(std::uint32_t index = 0; index < sectionCount; ++index)
    {
        const std::uint32_t id = header.U32();
        Require(id == expected[index], "section " + std::to_string(index) + " is " + SectionName(id) + " (expected " +
            SectionName(expected[index]) + ": sections are unknown, missing, repeated or out of order).");
        Require(header.U32() == SectionVersion, "section " + SectionName(id) + " has an unsupported version.");
        const std::uint64_t offset = header.U64();
        const std::uint64_t size = header.U64();
        Require(header.U64() == 0, "section " + SectionName(id) + "'s reserved bytes are not zero.");
        const std::uint64_t aligned = (end + 15) & ~std::uint64_t(15);
        Require(offset == aligned && offset % 16 == 0 && size <= bytes.size() - offset, "section " + SectionName(id) +
            " is misplaced or truncated.");

        for(std::uint64_t padding = end; padding < offset; ++padding)
        {
            Require(bytes[padding] == std::byte{0}, "non-zero padding before section " + SectionName(id) + ".");
        }

        spans.push_back(bytes.subspan(static_cast<std::size_t>(offset), static_cast<std::size_t>(size)));
        end = offset + size;
    }

    const std::uint64_t tail = (end + 15) & ~std::uint64_t(15);
    Require(tail == bytes.size(), "the payload does not end after its last section.");

    for(std::uint64_t padding = end; padding < tail; ++padding)
    {
        Require(bytes[padding] == std::byte{0}, "non-zero padding after the last section.");
    }

    ByteReader stringReader(spans[0]);
    const std::vector<std::string> strings = ReadStrings(stringReader, policy);
    RequireConsumed(stringReader, Strings);

    ByteReader settingsReader(spans[4]);
    Payload payload;
    CookedScene::Metadata& metadata = payload.metadata;
    metadata.document = ReadSettings(settingsReader);
    RequireConsumed(settingsReader, Settings);
    Require((metadata.document.kind == SceneKind::World) == (kind == 1), "the header's kind and the settings' differ.");

    ByteReader guidReader(spans[1]);
    ByteReader objectReader(spans[2]);
    ReadObjects(guidReader, objectReader, strings, metadata.document, policy);
    RequireConsumed(guidReader, Guids);
    RequireConsumed(objectReader, Objects);

    ByteReader componentReader(spans[3]);
    ReadComponents(componentReader, strings, metadata.document);
    RequireConsumed(componentReader, Components);

    ByteReader meshReader(spans[5]);
    ReadMeshes(meshReader, strings, metadata);
    RequireConsumed(meshReader, Meshes);

    ByteReader environmentReader(spans[6]);
    ReadEnvironment(environmentReader, metadata);
    RequireConsumed(environmentReader, Environment);

    ByteReader manifestReader(spans[7]);
    payload.manifest = ReadManifest(manifestReader, strings);
    RequireConsumed(manifestReader, Manifest);

    if(kind == 1)
    {
        ByteReader levelReader(spans[8]);
        payload.levels = ReadLevels(levelReader, strings);
        RequireConsumed(levelReader, Levels);
        Require(payload.levels.size() == metadata.document.members.size(), "the level list does not match the World's members.");
    }

    metadata.payloadVersion = PayloadVersion;
    CookedValidation::ValidateMetadata(metadata, policy);
    Require(payload.manifest == LevelManifest::FromObjects(metadata.document.objects), "the manifest is not the objects'.");
    return payload;
}
}

namespace CookedLevel
{
ArchiveWorld ComposeArchiveWorld(const CookedMeshSource::ArchiveProvider& provider, Payload world, const CookedScene::Policy& policy,
    CookedScene::WorldContent content)
{
    const bool worldOnly = content == CookedScene::WorldContent::WorldOnly;
    const SceneDocument& worldDocument = world.metadata.document;
    Require(worldDocument.kind == SceneKind::World && world.levels.size() == worldDocument.members.size(),
        "the startup payload is not a World with a level list.");

    const auto serialize = [](const SceneDocument& document)
    {
        std::string bytes;
        std::string error;
        const bool written = SerializeSceneDocument(document, bytes, &error);
        Require(written, "a decoded document cannot be serialized: " + error);
        return bytes;
    };

    CompositeWorldSource worldSource{worldDocument, {}, serialize(worldDocument)};
    const bool worldHasCamera = !worldSource.Summarize().mainCameras.empty();
    std::vector<CompositeWorldSource> locals(worldDocument.members.size());
    std::vector<CookedScene::Metadata> localMetadata(worldDocument.members.size());

    // One independent entry per level, so they decode side by side.
    JobPool::Pool::Shared().ParallelFor(locals.size(), 1, [&](std::size_t begin, std::size_t end)
    {
        for(std::size_t index = begin; index < end; ++index)
        {
            const SceneMembership& member = worldDocument.members[index];
            const auto id = AssetID::Parse(member.level);
            const auto* entry = id ? provider.ArchiveEntry(*id) : nullptr;
            Require(entry && entry->type == EngineAssetPak::Type::Scene && entry->payloadVersion == PayloadVersion,
                "the World's Local Level " + member.level + " is not a cooked level in the archive.");
            Payload local = CookedLevel::Decode(provider.ReadEntry(*id, EngineAssetPak::Type::Scene, PayloadVersion, policy.maxBytes), policy);
            Require(local.metadata.document.kind == SceneKind::Local && local.metadata.document.id == member.level,
                "the archive entry of Local Level " + member.level + " holds another document.");
            Require(local.manifest == world.levels[index].manifest, "Local Level " + member.level +
                "'s manifest differs from the World's level list.");
            CompositeWorldSource source{local.metadata.document, world.levels[index].relativePath, {}};

            if(worldOnly && (worldHasCamera || source.Summarize().mainCameras.empty()))
            {
                source.Release();
                local.metadata = {};
            }
            else
            {
                source.bytes = serialize(source.document);
            }

            locals[index] = std::move(source);
            localMetadata[index] = std::move(local.metadata);
        }
    });

    if(worldOnly)
    {
        bool cameraLevel = false;

        for(std::size_t index = 0; index < locals.size(); ++index)
        {
            if(!locals[index].released && std::exchange(cameraLevel, true))
            {
                locals[index].Release();
                localMetadata[index] = {};
            }
        }
    }

    auto composite = std::make_shared<CompositeWorld>();
    std::string error;
    const bool composed = BuildCompositeWorld(worldSource, locals, *composite, error, !worldOnly);
    Require(composed, "the packaged World does not compose: " + error);

    // Each composite object's mesh binding: from its level's payload, by its id there.
    const auto bindingsByID = [](const CookedScene::Metadata& metadata)
    {
        std::map<std::string, const std::optional<CookedScene::MeshBinding>*> bindings;

        for(std::size_t index = 0; index < metadata.document.objects.size(); ++index)
        {
            bindings.emplace(metadata.document.objects[index].id, &metadata.meshes[index]);
        }

        return bindings;
    };
    std::map<std::string, std::map<std::string, const std::optional<CookedScene::MeshBinding>*>> levels;
    levels.emplace(worldDocument.id, bindingsByID(world.metadata));

    for(std::size_t index = 0; index < locals.size(); ++index)
    {
        if(!locals[index].released)
        {
            levels.emplace(localMetadata[index].document.id, bindingsByID(localMetadata[index]));
        }
    }

    ArchiveWorld result;
    result.metadata.document = composite->LoadedDocument();
    result.metadata.environment = world.metadata.environment;
    result.metadata.payloadVersion = PayloadVersion;
    Require(composite->entities.size() == composite->document.objects.size(), "the composite's entity table does not match its objects.");

    for(const CompositeWorld::Entity& entity : composite->entities)
    {
        const auto level = levels.find(entity.levelID);

        // A level that is not loaded has no objects in the document, not even its root.
        if(level == levels.end())
        {
            Require(worldOnly, "a composite entity names an unknown level " + entity.levelID + ".");
            continue;
        }

        if(entity.kind == CompositeWorld::EntityKind::LevelRoot)
        {
            result.metadata.meshes.emplace_back();
            continue;
        }

        const auto binding = level->second.find(entity.originalID);
        Require(binding != level->second.end(), "a composite entity names an unknown object " + entity.originalID + ".");
        result.metadata.meshes.push_back(*binding->second);
    }

    Require(result.metadata.meshes.size() == result.metadata.document.objects.size(),
        "the loaded document does not match its mesh bindings.");
    result.composite = std::move(composite);
    return result;
}
}
