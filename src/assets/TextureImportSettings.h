#pragma once

#include "Renderer/ProjectTextureLoader.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

// M-13 texture import settings (design texture-import/Texture_Import_Compression_Design.md, decisions T1-T10).
// Stored per texture in a hidden JSON sidecar "<file>.meta" beside the source (T2); the registry is unchanged. A missing
// sidecar means the defaults below. The source file is never modified: compressed results live in the project's
// disposable cache, Cache/Textures (T1).
enum class TextureCompression : std::uint8_t
{
    Uncompressed, // RGBA8 with mips, as before M-13.
    BC1,
    BC4,
    BC5,
    BC7,
    // Close-range displacement (design D6): a "16-bit height" import, stored as R16 with mips, for height maps whose relief
    // needs more than 256 levels. Only single-channel data slots use it; any other slot treats it as its automatic choice.
    R16,
};

enum class TextureSRGBMode : std::uint8_t
{
    Auto, // From the material slot: base colour is sRGB, everything else linear.
    On,
    Off,
};

enum class TextureEncodeEffort : std::uint8_t
{
    Fast, // Editor (bc7e veryfast).
    Best, // Build Game (bc7e slow).
};

struct TextureImportSettings
{
    TextureCompression compression = TextureCompression::Uncompressed;
    // T3: false until the texture's first use in a material slot (or a choice in the Inspector). While false the
    // texture compresses with AutoTextureCompression(slot interpretation), and that choice is then written here.
    bool compressionAssigned = false;
    TextureSRGBMode srgb = TextureSRGBMode::Auto;
    unsigned maxSize = 0; // 0 = full size; otherwise the largest side kept (top mips dropped).
    bool mipmaps = true;
    bool flipGreen = false; // OpenGL-convention normal maps (for example Poly Haven _nor_gl).
    bool operator==(const TextureImportSettings&) const = default;
};

namespace TextureImport
{
    inline constexpr std::string_view MetaExtension = ".meta";
    inline constexpr unsigned SchemaVersion = 1;
    // Bumped whenever encoder output for the same inputs changes, so stale cache entries are never reused.
    inline constexpr unsigned EncoderVersion = 1;

    std::filesystem::path MetaPath(const std::filesystem::path& texture);
    bool IsMetaFile(const std::filesystem::path& path);

    // Formats Engine decodes and can compress: PNG, JPG/JPEG, TGA, BMP, PSD, GIF (stb_image). DDS and HDR are passed
    // through as authored and have no compression settings.
    bool IsCompressibleSource(const std::filesystem::path& path);

    // A missing sidecar yields the defaults and returns true. A malformed one returns false with an error and leaves
    // `settings` at the defaults.
    bool Load(const std::filesystem::path& texture, TextureImportSettings& settings, std::string* error = nullptr);
    // Atomic replace (temporary file + rename). Writes the sidecar as a hidden file on Windows.
    bool Save(const std::filesystem::path& texture, const TextureImportSettings& settings, std::string* error = nullptr);
    // T3 first use: writes the sidecar only if none exists yet (never overwrites a user's choice). Returns true if it
    // wrote one.
    bool SaveIfAbsent(const std::filesystem::path& texture, const TextureImportSettings& settings);

    // T3 automatic choice for a slot: BC1 base colour and ARM, BC5 normal, BC4 single-channel maps and opacity, BC7
    // layer maps (alpha kept).
    TextureCompression AutoCompression(ProjectTextureInterpretation interpretation);

    // The settings a prepare actually uses for one slot interpretation: compression resolved (T3), sRGB resolved.
    struct Effective
    {
        TextureCompression compression = TextureCompression::Uncompressed;
        bool srgb = false;
        unsigned maxSize = 0;
        bool mipmaps = true;
        bool flipGreen = false;
        bool operator==(const Effective&) const = default;
    };
    Effective Resolve(const TextureImportSettings& settings, ProjectTextureInterpretation interpretation);
    // Stable 64-bit key of the effective settings (part of the cache key and of live-texture reuse checks).
    std::uint64_t Key(const Effective& effective);
    // Key for a texture file and slot: reads the sidecar. 0 for non-compressible sources and opacity.
    std::uint64_t KeyFor(const std::filesystem::path& texture, ProjectTextureInterpretation interpretation);

    const char* Name(TextureCompression compression);
    std::optional<TextureCompression> ParseCompression(std::string_view name);

    // Cache/Textures under the project root.
    std::filesystem::path CacheDirectory(const std::filesystem::path& projectRoot);
    std::filesystem::path CacheFile(const std::filesystem::path& projectRoot, std::string_view sourceDigestHex,
        const Effective& effective, ProjectTextureInterpretation interpretation, TextureEncodeEffort effort);
}
