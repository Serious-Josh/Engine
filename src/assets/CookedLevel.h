#pragma once
#include "assets/CookedScene.h"
#include "Scene/LevelStaging.h"

#include <filesystem>
#include <memory>
#include <span>
#include <vector>

// ECS phase 9 (9g-2, P10): cooked v2, one columnar payload per level (F1-F11, Josh 2026-11-28).
//
// A level payload is a `Scene` pak entry with payload version 1000 (F1): a World payload (its own entities and settings, and a
// level list) or a Local payload, keyed by the level's asset ID (F2); a standalone scene is a single Local payload. Layout
// (little-endian; every section and column starts on 16 bytes, F7; padding and reserved bytes are zero; no compression, F6):
//   header (64 bytes): magic ENGCLV01, u32 container version 1000, u32 header bytes 64, u64 total bytes, u32 kind (0 Local,
//     1 World), u32 section count, u32 codec flags (0: stored; reserved for a later codec), u32 reserved, 24 reserved bytes
//   section table: per section u32 id (four characters), u32 section version (1), u64 offset, u64 bytes, u64 reserved
//   sections, in this order and no other:
//     STRS string table (u32 offsets, then the UTF-8 bytes)
//     GUID object ids in document order (string indices)
//     OBJS object core columns: name, parent (0xFFFFFFFF: none), local transform (9 floats), mesh and material references,
//          material slot binding ranges and their (slot, reference) pairs
//     CMPS one DescriptorBinary section per component type present, in DocumentComponentSlots order (F3/F4: each carries its
//          descriptor version and field schema)
//     SETT the scene-level fields (identity, kind, owning World, members, overrides, environment, sky, haze, AIR, mist, voxel
//          bake, lighting, viewport camera) as the scene JSON codec writes them with no objects, after its schema version
//          (G1); read back through ParseSceneHeader
//     MESH the distinct mesh bindings (generation, evidence, slots) and each object's binding index (0xFFFFFFFF: no mesh)
//     ENVB the environment binding (present flag, generation, SHA-256)
//     RESM the level's residency manifest (F9: meshes, materials and scripts with reference counts, LevelManifest)
//     LEVL World payloads only: per member (the World's members order) its relative path and manifest
//
// Integrity is the pak entry's SHA-256 (F8). Determinism: the same payload gives the same bytes (strings in first-use order).
namespace CookedLevel
{
    inline constexpr std::uint32_t PayloadVersion = CookedScene::LevelPayloadVersion;

    struct LevelEntry
    {
        std::filesystem::path relativePath;
        LevelManifest manifest;

        bool operator==(const LevelEntry&) const = default;
    };

    struct Payload
    {
        // payloadVersion is PayloadVersion.
        CookedScene::Metadata metadata;
        // The manifest of the document's own objects (LevelManifest::FromObjects).
        LevelManifest manifest;
        // World payloads: one per member, in members order. Local payloads: empty.
        std::vector<LevelEntry> levels;
    };

    // Whether the bytes start with the v2 magic (the archive opener picks the decoder by it).
    bool IsCookedLevel(std::span<const std::byte> bytes) noexcept;

    // Throws std::runtime_error on invalid input (the CookedValidation rules, a manifest that is not the objects', a level list
    // that does not match the members).
    std::vector<std::byte> Encode(const Payload& payload, const CookedScene::Policy& policy = {});

    // Authoring: the metadata as CookedScene::Cook builds it (CookedValidation::BuildMetadata), the document's manifest, and
    // for a World its level list.
    std::vector<std::byte> Cook(const SceneDocument& document, std::span<const CookedScene::MeshInput> meshes,
        const ProjectAssetRegistry& registry, const CookedScene::Policy& policy = {},
        const CookedScene::EnvironmentInput* environment = nullptr, std::span<const LevelEntry> levels = {});

    // Throws std::runtime_error on any malformed, newer or invalid payload.
    Payload Decode(std::span<const std::byte> bytes, const CookedScene::Policy& policy = {});

    // ECS phase 9 (9g-5): a packaged World. The decoded World payload's members are read from the archive (each a Local payload
    // under its asset ID, whose manifest must equal the World's level entry) and composed as the Editor composes a World from its
    // files (BuildCompositeWorld; source bytes are the documents' canonical serialization, since a packaged game never saves).
    // `metadata` describes the composite document: every object's mesh binding comes from its level's payload (level roots have
    // none), the environment binding is the World's (A1). Throws std::runtime_error.
    // WorldOnly: every level is still read and checked, but only its summary is kept, and `metadata` describes what is loaded.
    struct ArchiveWorld
    {
        CookedScene::Metadata metadata;
        std::shared_ptr<const CompositeWorld> composite;
    };

    ArchiveWorld ComposeArchiveWorld(const CookedMeshSource::ArchiveProvider& provider, Payload world,
        const CookedScene::Policy& policy = {}, CookedScene::WorldContent content = CookedScene::WorldContent::AllLevels);
}
