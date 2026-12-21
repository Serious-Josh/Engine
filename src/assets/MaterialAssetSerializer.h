#pragma once

#include "assets/MaterialAssetData.h"

#include <nlohmann/json.hpp>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>

class MaterialAssetSerializer
{
    public:
        static nlohmann::json Serialize(const MaterialAssetData& material);

        // Schema 1 is still read (migrated to OpenPBR's schema 2 on load) but never written, so a schema 1 document cannot
        // be compared with its re-serialization. These are exactly the top-level keys and "textures" keys Deserialize reads
        // from a schema 1 document; Build Game's cooker rejects a schema 1 source with any other key, which the migration
        // would silently drop (CookedSurface::CookDependencies).
        static std::span<const std::string_view> SchemaOneDocumentKeys();
        static std::span<const std::string_view> SchemaOneTextureKeys();

        static bool Deserialize(
            const nlohmann::json& document,
            MaterialAssetData& material,
            std::string* errorMessage = nullptr);

        static bool SaveToFile(
            const MaterialAssetData& material,
            const std::filesystem::path& path,
            std::string* errorMessage = nullptr);

        static bool LoadFromFile(
            const std::filesystem::path& path,
            MaterialAssetData& material,
            std::string* errorMessage = nullptr);

        // C9 (W-20b): a level's material files are read and parsed on a worker before its commit admits them, so the main thread
        // does not wait on the disk. Any thread: LoadFromFile into a cache, keyed by the path and the file's write time and size
        // (read before and after; a file that changed meanwhile is not kept). TakePreloaded (any thread) hands over and removes
        // an entry whose write time and size match the caller's, the same result LoadFromFile would give for those bytes.
        // ENGINE_LEVEL_MATERIAL_PRELOAD=0: Preload does nothing, every admission reads on the main thread (before C9).
        static bool PreloadEnabled();
        static void Preload(const std::filesystem::path& path);
        static bool TakePreloaded(const std::filesystem::path& path, std::filesystem::file_time_type modified,
            std::uintmax_t size, MaterialAssetData& material);
};