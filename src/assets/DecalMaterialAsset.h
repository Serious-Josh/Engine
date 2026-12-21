#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

class ProjectPaths;
class ProjectAssetRegistry;

// Decal design DC8 (build/decals/Decal_System_Design.md §5.2): how a decal changes the surface under it. Paint replaces the
// surface's values by the decal's; Multiply darkens and roughens (grime, stains); NormalOnly changes only the shading normal
// (cracks, seams); Emissive adds light only; Accumulation adds grime, soot, dust and wetness amounts
// instead of values (stored; applied from phase P4). The values are stored in assets and on the GPU: never renumber them.
enum class DecalBlendMode : std::uint8_t
{
    Paint = 0,
    Multiply = 1,
    NormalOnly = 2,
    Emissive = 3,
    Accumulation = 4
};

// A decal material: a channel-masked partial material. Every channel has its own opacity, so a decal can change roughness
// without touching colour. Textures are optional "asset:<uuid>" Texture references:
//   colour   sRGB RGBA; A is the decal's coverage
//   normal   tangent-space normal map (BC5), in the decal's frame (U along the box's +X, V down its +Y)
//   mask     ARM, as regular materials' ARM texture (MaterialTextureInterpretations.h): linear R ambient occlusion,
//            G roughness and B metallic, scaling the roughness and metalness constants (keep them 1 to use the texture as is)
//   emission sRGB colour, times emissionLuminance nits (any blend mode adds it; Emissive adds nothing else)
// Without a texture a channel uses its constant (colour, roughness, metalness, emission). The textures load as the regular
// material slots do (colour keeps its alpha).
struct DecalMaterialData
{
    DecalBlendMode blendMode = DecalBlendMode::Paint;

    // Colour tint, multiplying the colour texture (or the colour itself without one).
    std::array<float, 3> color = {1.0f, 1.0f, 1.0f};
    float roughness = 0.6f;
    float metalness = 0.0f;
    float emissionLuminance = 0.0f;
    std::array<float, 3> emissionColor = {1.0f, 1.0f, 1.0f};
    // How strongly the normal map bends the receiver's normal before the normal opacity (1: as authored).
    float normalStrength = 1.0f;

    // Per-channel opacity, each times the decal's coverage.
    float colorOpacity = 1.0f;
    float normalOpacity = 1.0f;
    float roughnessOpacity = 1.0f;
    float metalnessOpacity = 1.0f;
    float aoOpacity = 1.0f;
    float emissionOpacity = 1.0f;
    // Phase P2: the specular weight the decal leaves (a multiplier, 1 = unchanged; dust and soot dull a surface), applied at
    // specularOpacity times the coverage. Off (0) by default.
    float specular = 1.0f;
    float specularOpacity = 0.0f;

    // Accumulation mode: the amounts the decal adds (0-1 each; wetness may reach 2, standing water). Applied from phase P4.
    float grime = 0.0f;
    float soot = 0.0f;
    float dust = 0.0f;
    float wet = 0.0f;

    // Height-aware blending (DC8): coverage stays where the receiver's own height map is below threshold and fades out above it
    // over softness, so grime sits in crevices and mortar lines and paint chips off the peaks first.
    bool heightBlend = false;
    float heightBlendThreshold = 0.5f;
    float heightBlendSoftness = 0.1f;

    // Decal phase P3 (DC9): runtime decals of this material (spawned by scripts) are kept in saved games. Off by default:
    // impacts and splats are usually transient.
    bool saveRuntimeDecals = false;

    // p5-emissive-lights: an emissive decal of this material may become a light the path tracer samples (up to the frame's
    // cap of decal lights, the brightest and nearest first); off, or beyond the cap, its glow reaches surfaces only through
    // bounce rays. On by default.
    bool castsLight = true;

    std::optional<std::string> colorTexture;
    std::optional<std::string> normalTexture;
    std::optional<std::string> maskTexture;
    std::optional<std::string> emissionTexture;

    bool operator==(const DecalMaterialData&) const = default;
};

namespace DecalMaterials
{
inline constexpr std::wstring_view FileExtension = L".decalmaterial";
inline constexpr int SchemaVersion = 1;

const char* BlendModeName(DecalBlendMode mode);
std::optional<DecalBlendMode> ParseBlendMode(std::string_view name);

// Every value finite and in range, and every texture a canonical asset reference.
bool Validate(const DecalMaterialData& material, std::string* error = nullptr);

// Keys at their default value are omitted, so a file holds only what it sets.
nlohmann::json Serialize(const DecalMaterialData& material);
bool Deserialize(const nlohmann::json& document, DecalMaterialData& material, std::string* error = nullptr);
// Written beside the file and renamed over it.
bool SaveToFile(const DecalMaterialData& material, const std::filesystem::path& path, std::string* error = nullptr);
bool LoadFromFile(const std::filesystem::path& path, DecalMaterialData& material, std::string* error = nullptr);

// Phase P3: a packaged game's decal material is an archive Resource entry holding the material's JSON (the same keys as the
// file). Its textures are cooked texture entries, as a surface material's are.
inline constexpr std::uint32_t PackagedPayloadVersion = 1;
inline constexpr std::size_t PackagedLimit = 64 * 1024;
std::vector<std::byte> EncodePackaged(const DecalMaterialData& material);
bool DecodePackaged(std::span<const std::byte> bytes, DecalMaterialData& material, std::string* error = nullptr);

// Creates the file at a project-relative path, registers it and persists the registry; returns its "asset:<uuid>" reference.
// Nothing changes on failure, and an existing file is never replaced.
std::optional<std::string> CreateAsset(const ProjectPaths& paths, ProjectAssetRegistry& registry,
    const std::filesystem::path& relativePath, const DecalMaterialData& material, std::string* error = nullptr);
}
