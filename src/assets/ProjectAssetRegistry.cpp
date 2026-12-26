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
    m_index.emplace(record.id.ToString(), m_records.size() - 1);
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
    const auto it = m_index.find(id.ToString());
    return it == m_index.end() ? nullptr : &m_records[it->second];
}

void ProjectAssetRegistry::RebuildIndex()
{
    m_index.clear();

    for(std::size_t position = 0; position < m_records.size(); ++position)
    {
        m_index.emplace(m_records[position].id.ToString(), position);
    }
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

bool ProjectAssetRegistry::UpdateState(const AssetID& id, bool missing, const std::string& digest)
{
    const auto found = m_index.find(id.ToString());

    if(found == m_index.end())
    {
        return false;
    }

    AssetRecord& record = m_records[found->second];

    if(record.missing == missing && record.digest == digest)
    {
        return true;
    }

    record.missing = missing;
    record.digest = digest;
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

    RebuildIndex();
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

bool ProjectAssetRegistry::UpdateMeshDefaultMaterials(const AssetID& id, const std::vector<MeshDefaultMaterial>& defaults,
    const std::string& source)
{
    for(const auto& entry : defaults)
    {
        if(entry.slot.empty() || !AssetID::ParseReference(entry.material))
        {
            return false;
        }
    }

    for(auto& record : m_records)
    {
        if(record.id == id && record.type == AssetType::Mesh)
        {
            record.defaultMaterials = defaults;
            record.defaultMaterialsSource = defaults.empty() ? std::string() : source;
            Stamp();
            return true;
        }
    }

    return false;
}

bool ProjectAssetRegistry::UpdateMeshDefaultUVTransforms(const AssetID& id, const std::vector<MeshSlotUVTransform>& defaults)
{
    for(std::size_t index = 0; index < defaults.size(); ++index)
    {
        if(defaults[index].slot.empty() || !SurfaceUV::IsValid(defaults[index].transform))
        {
            return false;
        }

        for(std::size_t other = 0; other < index; ++other)
        {
            if(defaults[other].slot == defaults[index].slot)
            {
                return false;
            }
        }
    }

    for(auto& record : m_records)
    {
        if(record.id == id && record.type == AssetType::Mesh)
        {
            record.defaultUVTransforms.clear();

            for(const auto& entry : defaults)
            {
                if(!entry.transform.IsIdentity())
                {
                    record.defaultUVTransforms.push_back(entry);
                }
            }

            Stamp();
            return true;
        }
    }

    return false;
}

void ProjectAssetRegistry::Clear() noexcept
{
    m_records.clear();
    m_index.clear();
    Stamp();
}
