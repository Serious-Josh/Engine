#pragma once

// Decal phase P4: where a level's accumulation bricks are kept. In a project, beside the level's scene file
// (Scenes/Alley.scene -> Scenes/Alley.accumulation, Accumulation::Store::Encode); in a packaged game, a Resource entry of the
// archive under an id derived from the scene's (CookedSurface::CookDependencies cooks it, FileBackedDemoScene reads it).

#include "assets/AssetID.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace Accumulation
{
inline constexpr const char* FileExtension = ".accumulation";
inline constexpr std::uint32_t PackagedPayloadVersion = 1;
// A level's bricks in the archive: at most the whole pool, uncompressed, and its paint canvases (2026-12-23: zstd-compressed
// tiles; 1,024 tiles of paint compress to far below the 128 MB added for them).
inline constexpr std::uint64_t PackagedLimit = (72ull + 128ull) * 1024ull * 1024ull;

inline std::filesystem::path SidecarPath(const std::filesystem::path& scenePath)
{
    std::filesystem::path path = scenePath;
    path.replace_extension(FileExtension);
    return path;
}

// The scene's id with each hex digit of its last group XORed with 0xA: a valid id no asset is given (ids are random).
inline std::optional<AssetID> PackagedID(const AssetID& scene)
{
    std::string text = scene.ToString();

    for(std::size_t index = 24; index < text.size(); ++index)
    {
        const char digit = text[index];
        const int value = digit >= 'a' ? digit - 'a' + 10 : digit - '0';
        const int flipped = value ^ 0xA;
        text[index] = static_cast<char>(flipped < 10 ? '0' + flipped : 'a' + flipped - 10);
    }

    return AssetID::Parse(text);
}
}
