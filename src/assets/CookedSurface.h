#pragma once
#include "assets/CookedScene.h"
#include "assets/MaterialAssetData.h"
#include "Renderer/ProjectTextureLoader.h"
#include <functional>
#include <optional>

class ProjectPaths;
namespace JobPool { class Pool; }

namespace CookedSurface
{
    // 2: M-13 ScalarData texture variants and BC7. Older archives are rejected; Build Game re-cooks them.
    inline constexpr std::uint32_t Version = 2;
    // M-14 (decision C4): a cooked texture, all its variants together, holds at most 256 MiB (was 128 MiB). This is the
    // texture loader's budget; the archive itself has no entry cap.
    inline constexpr size_t MaterialLimit = 1024 * 1024, TextureLimit = 256 * 1024 * 1024;
    // A material's texture slots: base color, normal, roughness, metallic, ARM, AO, height, (masked materials) the
    // opacity texture (MaterialOpacityTexture) and (forward transparency F0) the emission texture. A cooked material
    // stores an optional slot's dependency (opacity, emission) only when the material has one, so materials cooked
    // before them still decode and keep their bytes.
    // (P-13) The subsurface color texture is a tenth optional slot, stored the same way.
    // The three layer maps (layers, specular, anisotropy) are optional slots too.
    inline constexpr size_t TextureSlotCount = 13;
    inline constexpr size_t OpacityTextureSlot = 7;
    inline constexpr size_t EmissionTextureSlot = 8;
    inline constexpr size_t SubsurfaceTextureSlot = 9;
    inline constexpr size_t LayersTextureSlot = 10;
    inline constexpr size_t SpecularTextureSlot = 11;
    inline constexpr size_t AnisotropyTextureSlot = 12;

    inline constexpr bool OptionalTextureSlot(size_t slot)
    {
        return slot >= OpacityTextureSlot && slot < TextureSlotCount;
    }
    struct Dependency { std::uint64_t generation; EngineAssetPak::Digest sha256; bool operator==(const Dependency&) const = default; };
    struct Material
    {
        AssetID id;
        std::uint64_t generation;
        MaterialAssetData parameters;
        std::array<std::optional<Dependency>,TextureSlotCount> dependencies;
    };
    struct Asset
    {
        AssetID id;
        EngineAssetPak::Type type;
        std::uint64_t generation;
        std::vector<std::byte> bytes;
        // ECS phase 9 (9g-4, F11): the pak entry's payload version (the entry's format version, not its generation).
        std::uint32_t payloadVersion = 1;
        // M-14: the archive entry, when it was already encoded off the appending thread (CookOptions::encode).
        std::optional<EngineAssetPak::EncodedEntry> encoded;
    };
    std::array<std::optional<std::string>,TextureSlotCount> References(const MaterialAssetData&);
    ProjectTextureInterpretation Interpretation(size_t slot);
    EngineAssetPak::Digest Hash(std::span<const std::byte>);
    std::string Identity(const CookedMeshSource::ArchiveProvider&, const AssetID&);
    bool Matches(const CookedMeshSource::ArchiveProvider&, const AssetID&, EngineAssetPak::Type, std::uint64_t generation, std::string_view identity);
    // Development only. A source .material (its JSON text) as the cook reads it. Throws when it is invalid or holds a field
    // the cooker would silently drop (named with `sourceName`). A schema 2 source must match its re-serialization, except
    // that a field the serializer omits at its default may be stored at that default (M-14: opacityCutoff 0.5, twoSided
    // false); a schema 1 source is held to the keys the schema 1 reader consumes.
    MaterialAssetData ReadSourceMaterial(std::string_view text, const std::string& sourceName);
    std::vector<std::byte> EncodeMaterial(const Material&);
    Material DecodeMaterial(std::span<const std::byte>);
    std::vector<std::byte> EncodeTexture(const AssetID&, std::uint64_t, std::span<const PreparedProjectTexture> variants);
    PreparedProjectTexture DecodeTexture(std::span<const std::byte>, const AssetID&, std::uint64_t, ProjectTextureInterpretation);
    // Streaming phase 1 (p1-04): one variant's levels in `range`, reading only the archive blocks they and the headers before
    // them touch. Checks everything DecodeTexture checks on what it reads; the entry's SHA-256 needs every byte, so it is
    // checked by whole reads only.
    PreparedProjectTexture ReadTextureRange(const CookedMeshSource::ArchiveProvider&, const AssetID&, std::uint64_t generation,
        ProjectTextureInterpretation, const TextureMipRange& range, TextureReadReport* report = nullptr);
    // Development only. Each texture AssetID appears once, with required interpretation variants. M-14: every cooked
    // texture, then every material, is handed to `sink` as soon as it is encoded, so a scene's surfaces are never all in
    // memory at once (Build Game appends them straight to the archive). Textures before the materials that hash them.
    using AssetSink = std::function<void(Asset&&)>;
    // M-14 (decision C6): with a pool, textures are prepared and encoded as pool jobs, each admitted by its estimated peak,
    // with at most inFlightBytes of them cooked or cooking and not yet handed to the sink; the sink still runs on the calling
    // thread in AssetID order, so the output does not depend on the pool. With `encode`, each texture's archive entry is
    // encoded in its job too (Asset::encoded). The calling thread must not be a pool job.
    struct CookOptions
    {
        JobPool::Pool* pool = nullptr;
        std::uint64_t inFlightBytes = 1024ull * 1024 * 1024;
        const EngineAssetPak::WriteOptions* encode = nullptr;
        // Texture source digests (the compressed texture cache key): reuse a saved digest when the file ID and the NTFS change
        // journal, or else the NTFS change time, match (SourceDigestMemo::Reuse::Saved), or hash every texture in full (Build
        // Game "Check every file").
        bool reuseSavedDigests = true;
    };
    void CookDependencies(const CookedScene::Metadata&, const ProjectPaths&, const ProjectAssetRegistry&, const AssetSink& sink,
        std::uint64_t generation = 1, const CookOptions& options = {});
    // The same, collected into a vector (tests and small tools).
    std::vector<Asset> CookDependencies(const CookedScene::Metadata&, const ProjectPaths&, const ProjectAssetRegistry&, std::uint64_t generation = 1);
}
