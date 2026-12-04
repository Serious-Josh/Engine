#pragma once

#include "assets/AssetID.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

// M5: baked opacity micromaps in packaged games. The cooker ships the .omm files of the project's micromap cache
// (Cache/OpacityMicromaps, written by the Editor's baker) in one Game.eap Resource entry at a reserved identity, and the
// packaged runtime hands them to the renderer, which looks them up by content key (mesh UVs and indices, opacity texture
// mip 0, cutoffs, bake settings) when a masked instance first needs its micromaps. A mesh without a matching blob keeps
// the exact alpha test; packaged games never bake. Archives without the entry have no shipped micromaps.
//
// Payload: "EOML", a u32 count, then per blob a u64 size and the file's bytes unchanged (little endian).
namespace PackagedOpacityMicromaps
{
    // Reserved like PackagedBootstrap's ...035/...036/...039-...03b and PackagedAudioBanks' ...038.
    inline AssetID ID()
    {
        return *AssetID::Parse("00000000-0000-0000-0000-00000000003c");
    }

    // Every non-scene archive payload is written as version 1.
    constexpr std::uint32_t PayloadVersion = 1;
    // EngineAssetPak's per-entry payload and read limit (Architecture §7.5).
    constexpr std::size_t MaximumPayloadBytes = 256u * 1024u * 1024u;

    // Throws std::runtime_error when the blobs exceed MaximumPayloadBytes.
    std::vector<std::byte> Encode(const std::vector<std::vector<std::byte>>& blobs);
    // Throws std::runtime_error for a malformed payload (the blobs themselves are checked by the renderer).
    std::vector<std::vector<std::byte>> Decode(std::span<const std::byte> bytes);
}
