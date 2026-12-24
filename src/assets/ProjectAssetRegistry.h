#pragma once

#include "assets/AssetRecord.h"

#include <cstddef>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

class ProjectAssetRegistry
{
    public:
        // Windows project paths: lexical normalization and ordinal case-insensitive comparison.
        static bool PathsEqual(const std::filesystem::path& left, const std::filesystem::path& right);
        const AssetRecord* FindByPath(const std::filesystem::path& relativePath) const;

        bool Register(const AssetRecord& record);

        const AssetRecord* Find(const AssetID& id) const noexcept;

        std::vector<AssetRecord> GetAssets() const;
        std::vector<AssetRecord> GetAssets(AssetType type) const;

        // Every record in registration order, without a copy. Invalidated by any registry change.
        const std::vector<AssetRecord>& GetRecords() const noexcept
        {
            return m_records;
        }

        bool UpdatePath(const AssetID& id, const std::filesystem::path& newRelativePath);
        bool UpdateMeshImportUnits(const AssetID& id, const MeshImportUnits& units);
        // Asset editor tabs AE6: replaces a mesh's default materials (empty removes them).
        bool UpdateMeshDefaultMaterials(const AssetID& id, const std::vector<MeshDefaultMaterial>& defaults,
            const std::string& source);
        bool Unregister(const AssetID& id);

        void Clear() noexcept;

        // ECS phase 9 (9e-0): a stamp that changes with every change of the records (unique across registries, so a copy carries
        // its source's): caches of what the registry resolved compare it.
        std::uint64_t GetRevision() const noexcept
        {
            return m_revision;
        }

    private:
        void Stamp() noexcept;
        void RebuildIndex();
        std::vector<AssetRecord> m_records;
        // H1: AssetID string -> position in m_records, kept in step by every change (Find runs per object during residency
        // publication; a linear scan of every record there showed up in load hitches).
        std::unordered_map<std::string, std::size_t> m_index;
        std::uint64_t m_revision = 0;
};
