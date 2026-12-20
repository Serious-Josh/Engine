#pragma once

#include "assets/AssetID.h"
#include "assets/ArchiveCookedMeshProvider.h"
#include "Weather/WeatherPlanet.h"
#include "Weather/WeatherSimulated.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>

// Atmosphere and weather A5: the weather's data files in a packaged game. Build Game cooks the planet and climate bakes it finds in
// the runtime's assets (assets/Weather/Planet) into fixed-ID Resource entries when a cooked scene has a Weather block (a script can
// switch any weather to Simulated), and the packaged runtime reads them from the archive through Weather::FileReader. An archive
// without them runs the procedural planet stand-in, spun up from rest on the worker (slower to start, the same weather).
namespace PackagedWeather
{
    struct File
    {
        std::string_view relativePath;
        std::string_view id;
    };

    inline constexpr std::array<File, 4> Files{{
        {"Weather/Planet/Earth.planet", "00000000-0000-0000-0000-00000000003d"},
        {"Weather/Planet/Earth.global", "00000000-0000-0000-0000-00000000003e"},
        {"Weather/Planet/Procedural.global", "00000000-0000-0000-0000-00000000003f"},
        // Not a project file: Build Game makes it, so the game's weather does not have to settle first.
        {Weather::PackagedStartPath, "00000000-0000-0000-0000-000000000040"},
    }};

    inline constexpr std::uint32_t PayloadVersion = 1;
    inline constexpr std::size_t MaximumBytes = std::size_t(64) * 1024 * 1024;

    AssetID ID(const File& file);

    // The archive's weather files by path (absent entries: nullopt), read now (the reader is then safe on any thread).
    Weather::FileReader ArchiveFiles(const CookedMeshSource::ArchiveProvider& provider);
}
