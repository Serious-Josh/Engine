#include "assets/ProjectAssetRegistry.h"
#include <atomic>

#include <algorithm>
#include <Windows.h>

bool ProjectAssetRegistry::PathsEqual(
    const std::filesystem::path& left,
    const std::filesystem::path& right)
{
    const auto a = left.lexically_normal().native();
    const auto b = right.lexically_normal().native();
    return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_EQUAL;
}

const AssetRecord* ProjectAssetRegistry::FindByPath(const std::filesystem::path& relativePath) const
{
    const auto found = std::find_if(m_records.begin(), m_records.end(), [&](const AssetRecord& record)
    {
        return PathsEqual(record.relativePath, relativePath);
    });
    return found == m_records.end() ? nullptr : &*found;
}

bool ProjectAssetRegistry::Register(const AssetRecord& record)
{
    if(!ValidateAssetRecord(record)){
        return false;
    }

    for(const AssetRecord& existing : m_records){
        if(existing.id == record.id ||
           PathsEqual(existing.relativePath, record.relativePath)){
            return false;
           }
    }

    m_records.push_back(record);
    Stamp();
    return true;
}

void ProjectAssetRegistry::Stamp() noexcept
{
    static std::atomic<std::uint64_t> next{0};
    m_revision = ++next;
}

const AssetRecord* ProjectAssetRegistry::Find(const AssetID& id) const noexcept
{
    const auto it = std::find_if(m_records.begin(), m_records.end(), [&id](const AssetRecord& record)
    {
       return record.id == id; 
    });

    return it == m_records.end() ? nullptr : &*it;
}

std::vector<AssetRecord> ProjectAssetRegistry::GetAssets() const
{
    return m_records;
}

std::vector<AssetRecord> ProjectAssetRegistry::GetAssets(AssetType type) const
{
    std::vector<AssetRecord> result;

    for(const AssetRecord& record : m_records){
        if(record.type == type){
            result.push_back(record);
        }
    }

    return result;
}

bool ProjectAssetRegistry::UpdatePath(const AssetID& id, const std::filesystem::path& newRelativePath)
{
    auto it = std::find_if(m_records.begin(), m_records.end(), [&id](const AssetRecord& record)
    {
        return record.id == id;
    });

    if(it == m_records.end()){
        return false;
    }

    AssetRecord updated = *it;
    updated.relativePath = newRelativePath;

    if(!ValidateAssetRecord(updated)){
        return false;
    }

    for(const AssetRecord& existing : m_records){
        if(existing.id != id && PathsEqual(existing.relativePath, newRelativePath)){
            return false;
        }
    }

    it->relativePath = newRelativePath;
    Stamp();
    return true;
}

bool ProjectAssetRegistry::Unregister(const AssetID& id)
{
    const auto oldSize = m_records.size();

    std::erase_if(m_records, [&id](const AssetRecord& record)
    {
       return record.id == id; 
    });

    Stamp();
    return m_records.size() != oldSize;
}

bool ProjectAssetRegistry::UpdateMeshImportUnits(const AssetID& id, const MeshImportUnits& units)
{
    if(!units.IsValid())
    {
        return false;
    }

    for(auto& record : m_records)
    {
        if(record.id == id && record.type == AssetType::Mesh)
        {
            record.meshImportUnits = units;
            Stamp();
            return true;
        }
    }

    return false;
}

void ProjectAssetRegistry::Clear() noexcept
{
    m_records.clear();
    Stamp();
}
