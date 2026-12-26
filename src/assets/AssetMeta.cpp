#include "assets/AssetMeta.h"

#include "assets/AssetRegistrySerializer.h"
#include "assets/MeshImportUnitsJson.h"
#include "assets/MeshSlotUVJson.h"
#include "assets/ProjectAssetRegistry.h"
#include "assets/SupportedAssetImportFormats.h"

#include <Windows.h>

#include <nlohmann/json.hpp>

#include <fstream>
#include <mutex>
#include <sstream>
#include <unordered_map>

namespace
{
    namespace fs = std::filesystem;
    using Json = nlohmann::ordered_json;

    constexpr std::uintmax_t MaximumMetaBytes = 1024 * 1024;

    std::mutex g_observerMutex;
    std::function<void(const fs::path&)> g_observer;

    void NotifyWrite(const fs::path& meta)
    {
        std::function<void(const fs::path&)> observer;

        {
            const std::scoped_lock lock(g_observerMutex);
            observer = g_observer;
        }

        if(observer)
        {
            observer(meta);
        }
    }

    bool ExtensionIs(const fs::path& path, const wchar_t* extension)
    {
        return _wcsicmp(path.extension().c_str(), extension) == 0;
    }

    // The existing sidecar as a JSON object, or nothing when there is none or it is not a JSON object.
    std::optional<Json> ReadObject(const fs::path& meta, bool& exists, std::string* error)
    {
        std::error_code statusError;
        const auto status = fs::status(meta, statusError);
        exists = !statusError && fs::is_regular_file(status);

        if(!exists)
        {
            return std::nullopt;
        }

        try
        {
            if(fs::file_size(meta) > MaximumMetaBytes)
            {
                throw std::runtime_error("larger than 1 MiB");
            }

            std::ifstream stream(meta, std::ios::binary);
            std::ostringstream bytes;
            bytes << stream.rdbuf();
            Json json = Json::parse(bytes.str());

            if(!json.is_object())
            {
                throw std::runtime_error("not a JSON object");
            }

            return json;
        }
        catch(const std::exception& exception)
        {
            if(error)
            {
                *error = "Asset meta " + meta.string() + ": " + exception.what();
            }

            return std::nullopt;
        }
    }

    bool WriteAtomically(const fs::path& meta, const std::string& bytes, std::string* error)
    {
        NotifyWrite(meta);
        auto temporary = meta;
        temporary += L".tmp";
        const HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);

        if(file == INVALID_HANDLE_VALUE)
        {
            if(error)
            {
                *error = "Cannot create " + temporary.string();
            }

            return false;
        }

        DWORD written = 0;
        const bool complete = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) &&
            written == bytes.size() && FlushFileBuffers(file);
        CloseHandle(file);

        // M-13 texture sidecars were hidden files; a hidden destination can refuse replacement. .meta files are ordinary now.
        SetFileAttributesW(meta.c_str(), FILE_ATTRIBUTE_NORMAL);

        if(!complete || !MoveFileExW(temporary.c_str(), meta.c_str(), MOVEFILE_REPLACE_EXISTING))
        {
            DeleteFileW(temporary.c_str());

            if(error)
            {
                *error = "Cannot write " + meta.string();
            }

            return false;
        }

        return true;
    }

    // What SyncAfterRegistrySave compares per record: everything the .meta holds.
    std::string MetaKey(const AssetRecord& record)
    {
        const auto path = record.relativePath.generic_u8string();
        std::string key(path.begin(), path.end());
        key += '|';
        key += std::to_string(static_cast<int>(record.type));

        if(record.type == AssetType::Mesh)
        {
            if(record.meshImportUnits != MeshImportUnits{})
            {
                key += '|' + SerializeMeshImportUnits(record.meshImportUnits).dump();
            }

            for(const auto& binding : record.defaultMaterials)
            {
                key += '|' + binding.slot + '=' + binding.material;
            }

            key += '|' + record.defaultMaterialsSource;

            if(!record.defaultUVTransforms.empty())
            {
                key += '|' + SerializeMeshSlotUVTransforms(record.defaultUVTransforms).dump();
            }
        }

        return key;
    }

    using RegistrySnapshot = std::unordered_map<std::string, std::string>;
    std::mutex g_snapshotMutex;
    std::unordered_map<std::wstring, RegistrySnapshot> g_snapshots;

    std::wstring SnapshotKey(const fs::path& registryPath)
    {
        std::wstring key = fs::absolute(registryPath).lexically_normal().wstring();

        for(auto& character : key)
        {
            character = towlower(character);
        }

        return key;
    }

    RegistrySnapshot Snapshot(const ProjectAssetRegistry& registry)
    {
        RegistrySnapshot snapshot;
        snapshot.reserve(registry.GetRecords().size());

        for(const auto& record : registry.GetRecords())
        {
            if(AssetMeta::HasMeta(record.type))
            {
                snapshot.emplace(record.id.ToString(), MetaKey(record));
            }
        }

        return snapshot;
    }
}

namespace AssetMeta
{
    fs::path PathFor(const fs::path& asset)
    {
        auto meta = asset;
        meta += L".meta";
        return meta;
    }

    bool IsMetaFile(const fs::path& path)
    {
        return ExtensionIs(path, L".meta");
    }

    bool HasMeta(AssetType type)
    {
        switch(type)
        {
            case AssetType::Material:
            case AssetType::Mesh:
            case AssetType::Texture:
            case AssetType::Script:
            case AssetType::AcousticMaterial:
            case AssetType::Scene:
            case AssetType::DecalMaterial:
            case AssetType::Substance:
                return true;
            default:
                return false;
        }
    }

    std::optional<AssetType> TypeForFile(const fs::path& path)
    {
        if(ExtensionIs(path, L".material"))
        {
            return AssetType::Material;
        }

        if(ExtensionIs(path, L".decalmaterial"))
        {
            return AssetType::DecalMaterial;
        }

        if(ExtensionIs(path, L".substance"))
        {
            return AssetType::Substance;
        }

        if(ExtensionIs(path, L".acousticmaterial"))
        {
            return AssetType::AcousticMaterial;
        }

        if(ExtensionIs(path, L".scene"))
        {
            return AssetType::Scene;
        }

        if(ExtensionIs(path, L".as"))
        {
            return AssetType::Script;
        }

        return SupportedAssetImportFormats::Lookup(path);
    }

    bool IsMeshLevelFile(const fs::path& path, const std::function<bool(const fs::path&)>& exists)
    {
        const std::wstring stem = path.stem().wstring();
        const auto marker = stem.rfind(L"_LOD");

        if(marker == std::wstring::npos || marker == 0 || marker + 4 >= stem.size())
        {
            return false;
        }

        const std::wstring digits = stem.substr(marker + 4);

        if(digits.find_first_not_of(L"0123456789") != std::wstring::npos || digits == L"0" || digits.front() == L'0')
        {
            return false;
        }

        const std::wstring base = stem.substr(0, marker);
        const auto extension = path.extension().wstring();
        return exists(path.parent_path() / (base + extension)) || exists(path.parent_path() / (base + L"_LOD0" + extension));
    }

    ReadStatus Read(const fs::path& asset, Identity& identity, std::string* error)
    {
        identity = {};
        bool exists = false;
        const auto json = ReadObject(PathFor(asset), exists, error);

        if(!exists)
        {
            return ReadStatus::Absent;
        }

        if(!json)
        {
            return ReadStatus::Malformed;
        }

        if(!json->contains("guid"))
        {
            return ReadStatus::NoIdentity;
        }

        try
        {
            const auto guid = AssetID::Parse(json->at("guid").get<std::string>());
            AssetType type;

            if(!guid || !json->contains("type") || !AssetRegistrySerializer::ParseTypeName(json->at("type").get<std::string>(), type))
            {
                throw std::runtime_error("invalid guid or type");
            }

            identity.guid = *guid;
            identity.type = type;

            if(type == AssetType::Mesh && json->contains("importUnits"))
            {
                identity.importUnits = DeserializeMeshImportUnits(nlohmann::json::parse(json->at("importUnits").dump()));
                identity.hasImportUnits = true;
            }

            if(type == AssetType::Mesh && json->contains("defaultMaterials"))
            {
                for(const auto& binding : json->at("defaultMaterials"))
                {
                    const std::string material = binding.at("material").get<std::string>();

                    if(binding.at("slot").get<std::string>().empty() || !AssetID::ParseReference(material))
                    {
                        throw std::runtime_error("invalid default material");
                    }

                    identity.defaultMaterials.push_back({binding.at("slot").get<std::string>(), material});
                }

                identity.hasDefaultMaterials = true;
                identity.defaultMaterialsSource = json->value("defaultMaterialsSource", std::string());
            }

            // UV tiling per mesh (U2): optional, so no format change.
            if(type == AssetType::Mesh && json->contains("defaultUVTransforms"))
            {
                identity.defaultUVTransforms = DeserializeMeshSlotUVTransforms(json->at("defaultUVTransforms"));
            }

            return ReadStatus::Read;
        }
        catch(const std::exception& exception)
        {
            if(error)
            {
                *error = "Asset meta " + PathFor(asset).string() + ": " + exception.what();
            }

            identity = {};
            return ReadStatus::Malformed;
        }
    }

    bool Write(const fs::path& asset, const AssetRecord& record, std::string* error)
    {
        const char* typeName = AssetRegistrySerializer::TypeName(record.type);

        if(!typeName || !HasMeta(record.type))
        {
            if(error)
            {
                *error = "This asset type has no .meta.";
            }

            return false;
        }

        const fs::path meta = PathFor(asset);
        bool exists = false;
        Json json = ReadObject(meta, exists, nullptr).value_or(Json::object());

        // Identity first, then the members other writers own keep their order.
        Json updated = Json::object();
        updated["format"] = std::string(FormatName);
        updated["formatVersion"] = FormatVersion;
        updated["guid"] = record.id.ToString();
        updated["type"] = typeName;

        for(auto member = json.begin(); member != json.end(); ++member)
        {
            if(!updated.contains(member.key()))
            {
                updated[member.key()] = member.value();
            }
        }

        if(record.type == AssetType::Mesh)
        {
            updated.erase("importUnits");
            updated.erase("defaultMaterials");
            updated.erase("defaultMaterialsSource");
            updated.erase("defaultUVTransforms");

            if(record.meshImportUnits != MeshImportUnits{})
            {
                updated["importUnits"] = Json::parse(SerializeMeshImportUnits(record.meshImportUnits).dump());
            }

            if(!record.defaultMaterials.empty())
            {
                Json defaults = Json::array();

                for(const auto& binding : record.defaultMaterials)
                {
                    defaults.push_back({{"slot", binding.slot}, {"material", binding.material}});
                }

                updated["defaultMaterials"] = std::move(defaults);
                updated["defaultMaterialsSource"] = record.defaultMaterialsSource;
            }

            if(const auto uv = SerializeMeshSlotUVTransforms(record.defaultUVTransforms); !uv.empty())
            {
                updated["defaultUVTransforms"] = Json::parse(uv.dump());
            }
        }

        if(record.type == AssetType::Texture && !updated.contains("schemaVersion"))
        {
            // TextureImport::Load refuses a sidecar without its schema; the defaults stay in effect.
            updated["schemaVersion"] = 1;
        }

        const std::string bytes = updated.dump(2) + "\n";
        return WriteAtomically(meta, bytes, error);
    }

    void Remove(const fs::path& asset)
    {
        const auto meta = PathFor(asset);
        NotifyWrite(meta);
        SetFileAttributesW(meta.c_str(), FILE_ATTRIBUTE_NORMAL);
        DeleteFileW(meta.c_str());
    }

    void SetWriteObserver(std::function<void(const fs::path&)> observer)
    {
        const std::scoped_lock lock(g_observerMutex);
        g_observer = std::move(observer);
    }

    void NoteRegistryLoaded(const fs::path& registryPath, const ProjectAssetRegistry& registry)
    {
        auto snapshot = Snapshot(registry);
        const std::scoped_lock lock(g_snapshotMutex);
        g_snapshots.insert_or_assign(SnapshotKey(registryPath), std::move(snapshot));
    }

    void SyncAfterRegistrySave(const fs::path& registryPath, const ProjectAssetRegistry& registry)
    {
        auto current = Snapshot(registry);
        std::vector<const AssetRecord*> changed;

        {
            const std::scoped_lock lock(g_snapshotMutex);
            const auto key = SnapshotKey(registryPath);
            const auto previous = g_snapshots.find(key);

            if(previous != g_snapshots.end())
            {
                for(const auto& record : registry.GetRecords())
                {
                    if(!HasMeta(record.type) || record.missing)
                    {
                        continue;
                    }

                    const auto before = previous->second.find(record.id.ToString());

                    if(before == previous->second.end() || before->second != current.at(record.id.ToString()))
                    {
                        changed.push_back(&record);
                    }
                }
            }

            g_snapshots.insert_or_assign(key, std::move(current));
        }

        const fs::path root = registryPath.parent_path();

        for(const AssetRecord* record : changed)
        {
            const fs::path asset = root / record->relativePath;
            std::error_code statusError;

            if(fs::is_regular_file(asset, statusError))
            {
                Write(asset, *record);
            }
        }
    }
}
