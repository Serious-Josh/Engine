#pragma once

#include "assets/ImportedMesh.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

namespace CookedMesh
{
    // Wire values, never C++ object layouts or AssetType enum ordinals.
    namespace V1
    {
        inline constexpr std::array<std::uint8_t, 8> Magic{'E', 'N', 'G', 'M', 'E', 'S', 'H', 0};
        inline constexpr std::uint16_t Version = 1;
        inline constexpr std::uint16_t HeaderBytes = 128;
        inline constexpr std::uint32_t MeshType = 1;

        inline constexpr std::uint32_t VertexLayout = 1;
        inline constexpr std::uint32_t VertexBytes = 48;
        inline constexpr std::uint32_t IndexBytes = 4;
        inline constexpr std::uint32_t SubmeshBytes = 24;

        inline constexpr std::uint32_t MaterialSlotBytes = 24;
        inline constexpr std::uint32_t SectionAlignment = 8;
        inline constexpr std::uint32_t VertexAlignment = 16;
        // Header flags. HasVertexColors: one RGBA8 value per vertex (R first) follows the indices, section-aligned; a mesh
        // without colours has neither the flag nor the section.
        inline constexpr std::uint32_t HasVertexColors = 1;
        inline constexpr std::uint32_t VertexColorBytes = 4;
        // HasLevels: coarser levels of detail follow everything above (a mesh with only level 0 has neither the flag nor the
        // sections, so its bytes are as before levels existed). Header::LevelCount levels: a table of LevelBytes records,
        // then per level its submeshes, vertices, indices and colours. See the Level offsets.
        inline constexpr std::uint32_t HasLevels = 2;
        inline constexpr std::uint32_t MaximumCoarserLevels = 7;
        inline constexpr std::uint32_t LevelBytes = 64;
        // First index, index count, material slot, reserved. The name is the material slot's.
        inline constexpr std::uint32_t LevelSubmeshBytes = 16;
        // HasLevelMorph: one MeshLevelMorph (four floats) per vertex follows the vertex colours.
        inline constexpr std::uint32_t HasLevelMorph = 4;
        inline constexpr std::uint32_t LevelMorphBytes = 16;
        // HasDisplacementAdjacency: level 0's MeshDisplacementAdjacency follows everything above (the levels included), as
        // three sections: the welded vertex (four bytes per vertex), the direction and flags (three floats and a uint per
        // vertex), the opposite half-edge (four bytes per index). Like HasLevels it is a feature flag rather than a format
        // version: decoders that predate it reject it as an unsupported feature.
        inline constexpr std::uint32_t HasDisplacementAdjacency = 8;
        inline constexpr std::uint32_t WeldedVertexBytes = 4;
        inline constexpr std::uint32_t DirectionBytes = 16;
        inline constexpr std::uint32_t OppositeHalfEdgeBytes = 4;
        // Foliage wind. HasWindParameters: the mesh's MeshWindParameters as a WindParameterBytes record (profile, anchor, flags
        // and kind bytes, the stiffness float, the span count, the bend, branch and flutter strengths in steps of
        // 1/StrengthSteps as bytes, a zero byte) follows the level morph. HasWindStream: one RGBA8 wind
        // value per vertex (MeshWind.h) follows that; in a level record's flags, the level's own stream after its morph. A
        // stream needs the parameters. Feature flags like HasLevels: meshes without wind keep their bytes.
        inline constexpr std::uint32_t HasWindParameters = 16;
        inline constexpr std::uint32_t WindParameterBytes = 16;
        inline constexpr std::uint32_t HasWindStream = 32;
        inline constexpr std::uint32_t WindStreamBytes = 4;
        // Bit 0 of the parameter record's flags byte: MeshWindParameters::fromVertexColors.
        inline constexpr std::uint32_t WindFromVertexColors = 1;
        // A Thread profile mesh (a baked Thread Set cell): the parameter record's bytes 8 to 11 count its spans, whose
        // records (Threads::WindSpan, WindSpanBytes each) follow the wind stream. Zero for every other profile.
        inline constexpr std::uint32_t WindSpanBytes = 64;
        inline constexpr std::uint32_t SupportedFlags = HasVertexColors | HasLevels | HasLevelMorph | HasDisplacementAdjacency |
            HasWindParameters | HasWindStream;

        // Flattened static triangles, baked transforms/winding, normalized normals,
        // UV0 with scene FlipV policy already applied, generated tangent xyz/sign.
        // Independent of ModelImporter and its revision numbering.
        inline constexpr std::uint32_t CookCompatibility = 1;
        inline constexpr double UnitLengthSquaredTolerance = 0.001;

        namespace Header
        {
            inline constexpr size_t Magic = 0, Version = 8, HeaderBytes = 10, AssetType = 12;
            inline constexpr size_t PayloadBytes = 16, Flags = 24, VertexLayout = 28;
            inline constexpr size_t VertexCount = 32, IndexCount = 36, SubmeshCount = 40, MaterialSlotCount = 44;
            inline constexpr size_t IndexBytes = 48, CookCompatibility = 52, BoundsMin = 56, BoundsMax = 68;
            inline constexpr size_t Submeshes = 80, MaterialSlots = 88, Strings = 96, Vertices = 104;
            // LevelCount: coarser levels (0 without HasLevels).
            inline constexpr size_t Indices = 112, StringBytes = 120, LevelCount = 124;
        }

        // Offsets in a level record. Flags: HasVertexColors, HasLevelMorph, HasWindStream. Reserved is zero.
        namespace Level
        {
            inline constexpr size_t VertexCount = 0, IndexCount = 4, SubmeshCount = 8, Flags = 12, Error = 16;
            inline constexpr size_t BoundsMin = 20, BoundsMax = 32, Reserved = 44, ReservedBytes = 20;
        }
    }

    struct Policy
    {
        size_t maxPayloadBytes = 160 * 1024 * 1024;
        size_t maxDecodedBytes = 128 * 1024 * 1024;
        size_t maxSubmeshes = 65'536;
        size_t maxMaterialSlots = 4'096;

        size_t maxStringTableBytes = 4 * 1024 * 1024;
        size_t maxStringBytes = 4'096;
    };

    enum class Status
    {
        Success,
        Corrupt,
        Unsupported,
        IncompatibleCook,
        AdmissionLimit,
        AllocationFailure,
        IdentityFailure
    };

    struct Evidence
    {
        std::array<std::uint8_t, 32> payloadSHA256{};
        std::uint64_t payloadBytes = 0;
        std::uint32_t cookCompatibility = 0;
        std::uint16_t formatVersion = 0;

        bool operator==(const Evidence&) const = default;
    };

    struct MetadataSnapshot
    {
        MeshMetadata metadata;
        Vector3 boundsMin{};
        Vector3 boundsMax{};

        std::uint32_t vertexCount = 0;
        std::uint32_t indexCount = 0;
        Evidence evidence;
    };

    struct DecodeResult
    {
        Status status = Status::Corrupt;
        std::string_view message; // Static diagnostic; no allocation on error paths.
        std::shared_ptr<const ImportedMesh> geometry;
        Evidence evidence;
    };

    struct MetadataResult
    {
        Status status = Status::Corrupt;
        std::string_view message;
        std::shared_ptr<const MetadataSnapshot> snapshot;
    };

    struct EncodeResult
    {
        Status status = Status::Corrupt;
        std::string_view message;
        std::vector<std::byte> payload;
        Evidence evidence;
    };

    // Deterministic v1 encoding. Input is unchanged; output owns its bytes.
    // The caller supplies geometry already prepared for CookCompatibility 1.
    EncodeResult Encode(const ImportedMesh& geometry, const Policy& policy);

    // Input must remain stable for the call. Successful outputs own all memory.
    // No filesystem, provider, importer, cache, scene or GPU work occurs here.
    DecodeResult Decode(std::span<const std::byte> payload, const Policy& policy);

    // Validates structure, metadata and bounds, not vertex/index contents. Hashes
    // the complete bounded input for later equality with DecodeResult::evidence.
    MetadataResult DecodeMetadata(std::span<const std::byte> payload, const Policy& policy);
}
