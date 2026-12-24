#include "MaterialThumbnailValidation.h"
#include "assets/MaterialAssetSerializer.h"
#include "Debug/MeshLoadTiming.h"
#include "assets/ContentDigestCache.h"
#include <algorithm>
#include <array>
#include <stdexcept>

#pragma comment(lib, "bcrypt.lib")

namespace
{
    void CreateHash(BCRYPT_HASH_HANDLE& hash)
    {
        if(BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &hash, nullptr, 0, nullptr, 0, 0) < 0)
        {
            throw std::runtime_error("Cannot create thumbnail validation hash.");
        }
    }

    std::string FinishHash(BCRYPT_HASH_HANDLE hash)
    {
        std::array<unsigned char, 32> bytes{};

        if(BCryptFinishHash(hash, bytes.data(), static_cast<ULONG>(bytes.size()), 0) < 0)
        {
            throw std::runtime_error("Cannot finish thumbnail validation hash.");
        }

        std::string digest;
        constexpr char hex[] = "0123456789abcdef";

        for(auto value : bytes)
        {
            digest += hex[value >> 4];
            digest += hex[value & 15];
        }

        return digest;
    }

    void ReadChunk(std::ifstream& file, BCRYPT_HASH_HANDLE hash)
    {
        std::array<char, 256 * 1024> bytes{};
        file.read(bytes.data(), bytes.size());

        if(file.bad() || (file.fail() && !file.eof()) ||
           BCryptHashData(hash, reinterpret_cast<PUCHAR>(bytes.data()), static_cast<ULONG>(file.gcount()), 0) < 0)
        {
            throw std::runtime_error("Cannot read/hash thumbnail source.");
        }

        MeshLoadTiming::AddHashedBytes(static_cast<std::uint64_t>(file.gcount()));
    }
}

MaterialThumbnailValidation::Metadata MaterialThumbnailValidation::Inspect(const std::filesystem::path& path)
{
    return {std::filesystem::file_size(path), std::filesystem::last_write_time(path)};
}

void MaterialThumbnailValidation::Invalidate(const std::filesystem::path& path)
{
    m_entries.erase(path);
}

void MaterialThumbnailValidation::Clear()
{
    m_entries.clear();
    m_useSerial = 0;
}

MaterialThumbnailValidation::Entry& MaterialThumbnailValidation::Remember(
    const std::filesystem::path& path, const Metadata& metadata, std::string digest)
{
    auto found = m_entries.find(path);

    if(found == m_entries.end() && m_entries.size() >= kCapacity)
    {
        auto victim = std::min_element(m_entries.begin(), m_entries.end(), [](const auto& left, const auto& right)
        {
            return left.second.lastUse < right.second.lastUse;
        });

        m_entries.erase(victim);
    }

    auto& entry = m_entries[path];

    if(entry.metadata != metadata || entry.digest != digest)
    {
        entry.material.reset();
    }

    entry.metadata = metadata;
    entry.digest = std::move(digest);
    entry.lastUse = ++m_useSerial;
    return entry;
}

std::string MaterialThumbnailValidation::Digest(const std::filesystem::path& path)
{
    const auto metadata = Inspect(path);
    auto found = m_entries.find(path);

    if(found != m_entries.end() && found->second.metadata == metadata)
    {
        found->second.lastUse = ++m_useSerial;
        return found->second.digest;
    }

    // Cold/changed sources require a complete digest once. Never cache an unstable read.
    BCRYPT_HASH_HANDLE hash = nullptr;
    CreateHash(hash);
    std::string digest;

    try
    {
        std::ifstream file(path, std::ios::binary);

        if(!file)
        {
            throw std::runtime_error("Cannot open thumbnail source: " + path.string());
        }

        while(!file.eof())
        {
            ReadChunk(file, hash);
        }

        digest = FinishHash(hash);
    }
    catch(...)
    {
        BCryptDestroyHash(hash);
        throw;
    }

    BCryptDestroyHash(hash);

    if(Inspect(path) != metadata)
    {
        throw std::runtime_error("Thumbnail source changed during validation; retry.");
    }

    Remember(path, metadata, digest);
    return digest;
}

MaterialThumbnailValidation::Snapshot MaterialThumbnailValidation::LoadMaterial(const std::filesystem::path& path)
{
    // Editor speed P1: the material's digest comes from the persistent, stat-trusted store (hashed there on a miss).
    const auto metadata = Inspect(path);
    auto digest = ContentDigestCache::Digest(path);
    auto& entry = Remember(path, metadata, digest);

    if(entry.material)
    {
        return {*entry.material, digest};
    }

    MaterialAssetData material;
    std::string error;

    if(!MaterialAssetSerializer::LoadFromFile(path, material, &error))
    {
        throw std::runtime_error("Cannot load saved thumbnail material: " + error);
    }

    if(Inspect(path) != metadata)
    {
        m_entries.erase(path);
        throw std::runtime_error("Material changed during parsing; retry.");
    }

    entry.material = material;
    return {material, digest};
}
