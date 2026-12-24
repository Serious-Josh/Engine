#pragma once

#include "assets/MaterialAssetData.h"
#include <filesystem>
#include <map>
#include <optional>
#include <chrono>
#include <fstream>
#include <Windows.h>
#include <bcrypt.h>

// CPU-only, bounded memoization. Callers resolve/validate project paths before access.
class MaterialThumbnailValidation
{
public:
    MaterialThumbnailValidation() = default;
    MaterialThumbnailValidation(const MaterialThumbnailValidation&) = delete;
    MaterialThumbnailValidation& operator=(const MaterialThumbnailValidation&) = delete;
    // A fresh SHA-256 of the whole file, remembered by this object for an unchanged size and timestamp. Cooking and preparation
    // services rely on it reading the bytes at least once per object; it never consults ContentDigestCache.
    std::string Digest(const std::filesystem::path& path);
    struct Snapshot
    {
        MaterialAssetData material;
        std::string digest;
    };
    // Editor speed P1/P2: the saved material and its digest from ContentDigestCache (stat-trusted, T1). Runs on the material
    // thumbnail worker; the parsed material is remembered for an unchanged digest.
    Snapshot LoadMaterial(const std::filesystem::path& path);
    void Invalidate(const std::filesystem::path& path);
    void Clear();

private:
    struct Metadata
    {
        std::uintmax_t size = 0;
        std::filesystem::file_time_type modified;
        bool operator==(const Metadata&) const = default;
    };
    struct Entry
    {
        Metadata metadata;
        std::string digest;
        std::optional<MaterialAssetData> material;
        std::uint64_t lastUse = 0;
    };
    static Metadata Inspect(const std::filesystem::path& path);
    Entry& Remember(const std::filesystem::path& path, const Metadata& metadata, std::string digest);
    static constexpr size_t kCapacity = 256;
    std::map<std::filesystem::path, Entry> m_entries;
    std::uint64_t m_useSerial = 0;
};
