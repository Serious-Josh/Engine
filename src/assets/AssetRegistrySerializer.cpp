#include "assets/AssetRegistrySerializer.h"
#include "assets/AssetMeta.h"
#include "assets/MeshImportUnitsJson.h"
#include "assets/MeshSlotUVJson.h"

#include <Windows.h>

#include <fstream>
#include <stdexcept>
#include <system_error>
#include <exception>
#include <filesystem>
#include <string>
#include <utility>
#include <algorithm>

namespace
{
    // Each version adds what older executables must reject rather than silently drop: 2 mesh import units,
    // 3 script assets, 4 audio bank assets. Output uses the lowest version that can hold the registry.
    constexpr int kScriptSchemaVersion = 3;
    constexpr int kAudioBankSchemaVersion = 4;
    constexpr int kAcousticMaterialSchemaVersion = 5;
    constexpr int kProbeBatchSchemaVersion = 6;
    constexpr int kBakedReflectionsSchemaVersion = 7;
    constexpr int kBakedPathingSchemaVersion = 8;
    constexpr int kVoxelSchemaVersion = 9;
    // W1.2: scene assets.
    constexpr int kSceneSchemaVersion = 10;
    // Decal phase P0: decal material assets.
    constexpr int kDecalMaterialSchemaVersion = 11;
    // Assets in any folder: materials, meshes and scripts may be registered in any folder. Every registry is written as schema
    // 12 so that an older Engine.exe refuses it instead of misreading it (its folder rules would fail it, or later its
    // reconciliation would clear references to missing assets that this Engine keeps). Schemas 1-11 are still read.
    constexpr int kAnyFolderSchemaVersion = 12;
    // Matter MP0: substance assets. A registry is written as 13 only when it holds a substance, so registries without one
    // stay readable by an Engine.exe from before Matter.
    constexpr int kSubstanceSchemaVersion = 13;
    constexpr int kSchemaVersion = kSubstanceSchemaVersion;

    const char* AssetTypeToString(AssetType type)
    {
        switch (type){
            case AssetType::Material:
                return "material";
            case AssetType::Mesh:
                return "mesh";
            case AssetType::Texture:
                return "texture";
            case AssetType::Script:
                return "script";
            case AssetType::AudioBank:
                return "audioBank";
            case AssetType::AcousticMaterial:
                return "acousticMaterial";
            case AssetType::ProbeBatch:
                return "probeBatch";
            case AssetType::BakedReflections:
                return "bakedReflections";
            case AssetType::BakedPathing:
                return "bakedPathing";
            case AssetType::VoxelRegion:
                return "voxelRegion";
            case AssetType::VoxelManifest:
                return "voxelManifest";
            case AssetType::Scene:
                return "scene";
            case AssetType::DecalMaterial:
                return "decalMaterial";
            case AssetType::Substance:
                return "substance";
            default:
                return nullptr;
        }
    }

    bool ParseAssetType(
        const std::string& value,
        AssetType& type)
    {
        if (value == "material")
        {
            type = AssetType::Material;
            return true;
        }

        if (value == "mesh")
        {
            type = AssetType::Mesh;
            return true;
        }

        if (value == "texture")
        {
            type = AssetType::Texture;
            return true;
        }

        if(value == "script")
        {
            type = AssetType::Script;
            return true;
        }

        if(value == "audioBank")
        {
            type = AssetType::AudioBank;
            return true;
        }

        if(value == "probeBatch")
        {
            type = AssetType::ProbeBatch;
            return true;
        }

        if(value == "bakedReflections")
        {
            type = AssetType::BakedReflections;
            return true;
        }

        if(value == "bakedPathing")
        {
            type = AssetType::BakedPathing;
            return true;
        }

        if(value == "voxelRegion")
        {
            type = AssetType::VoxelRegion;
            return true;
        }

        if(value == "voxelManifest")
        {
            type = AssetType::VoxelManifest;
            return true;
        }

        if(value == "acousticMaterial")
        {
            type = AssetType::AcousticMaterial;
            return true;
        }

        if(value == "decalMaterial")
        {
            type = AssetType::DecalMaterial;
            return true;
        }

        if(value == "substance")
        {
            type = AssetType::Substance;
            return true;
        }

        if(value == "scene")
        {
            type = AssetType::Scene;
            return true;
        }

        return false;
    }

    bool Fail(
        std::string* errorMessage,
        const std::string& message)
    {
        if (errorMessage)
        {
            *errorMessage = message;
        }

        return false;
    }
}

const char* AssetRegistrySerializer::TypeName(AssetType type)
{
    return AssetTypeToString(type);
}

bool AssetRegistrySerializer::ParseTypeName(const std::string& name, AssetType& type)
{
    return ParseAssetType(name, type);
}

nlohmann::json AssetRegistrySerializer::Serialize(const ProjectAssetRegistry& registry)
{
    nlohmann::json document = {
        {"schemaVersion", kAnyFolderSchemaVersion},
        {"assets", nlohmann::json::array()}
    };

    for(const AssetRecord& record : registry.GetAssets())
    {
        const char* typeName = AssetTypeToString(record.type);

        if(!typeName || !ValidateAssetRecord(record))
        {
            throw std::runtime_error("Registry contains an invalid asset record.");
        }

        const auto utf8Path = record.relativePath.generic_u8string();
        document["assets"].push_back({
            {"id", record.id.ToString()},
            {"type", typeName},
            {"path", std::string(utf8Path.begin(), utf8Path.end())}
        });

        if(record.type == AssetType::Mesh && record.meshImportUnits != MeshImportUnits{})
        {
            // Older executables must reject policy-bearing registries rather than silently
            // ignoring units. All-Legacy projects retain their historical schema-1 output.
            document["schemaVersion"] = (std::max)(document["schemaVersion"].get<int>(), 2);
            document["assets"].back()["importUnits"] = SerializeMeshImportUnits(record.meshImportUnits);
        }

        // Asset editor tabs AE6: optional, so no schema change (older executables ignore the member).
        if(record.type == AssetType::Mesh && !record.defaultMaterials.empty())
        {
            nlohmann::json defaults = nlohmann::json::array();

            for(const auto& entry : record.defaultMaterials)
            {
                defaults.push_back({{"slot", entry.slot}, {"material", entry.material}});
            }

            document["assets"].back()["defaultMaterials"] = std::move(defaults);
            document["assets"].back()["defaultMaterialsSource"] = record.defaultMaterialsSource;
        }

        // UV tiling per mesh (U2): optional, so no schema change.
        if(record.type == AssetType::Mesh)
        {
            if(auto uv = SerializeMeshSlotUVTransforms(record.defaultUVTransforms); !uv.empty())
            {
                document["assets"].back()["defaultUVTransforms"] = std::move(uv);
            }
        }

        // Assets in any folder (schema 12): optional cache members.
        if(record.missing)
        {
            document["assets"].back()["missing"] = true;
        }

        if(!record.digest.empty())
        {
            document["assets"].back()["digest"] = record.digest;
        }

        if(record.type == AssetType::Script)
        {
            document["schemaVersion"] = (std::max)(document["schemaVersion"].get<int>(), kScriptSchemaVersion);
        }

        if(record.type == AssetType::AudioBank)
        {
            document["schemaVersion"] = (std::max)(document["schemaVersion"].get<int>(), kAudioBankSchemaVersion);
        }

        if(record.type == AssetType::ProbeBatch)
        {
            document["schemaVersion"] = (std::max)(document["schemaVersion"].get<int>(), kProbeBatchSchemaVersion);
        }

        if(record.type == AssetType::BakedReflections)
        {
            document["schemaVersion"] = (std::max)(document["schemaVersion"].get<int>(), kBakedReflectionsSchemaVersion);
        }

        if(record.type == AssetType::BakedPathing)
        {
            document["schemaVersion"] = (std::max)(document["schemaVersion"].get<int>(), kBakedPathingSchemaVersion);
        }

        if(record.type == AssetType::VoxelRegion || record.type == AssetType::VoxelManifest)
        {
            document["schemaVersion"] = (std::max)(document["schemaVersion"].get<int>(), kVoxelSchemaVersion);
        }

        if(record.type == AssetType::AcousticMaterial)
        {
            document["schemaVersion"] = (std::max)(document["schemaVersion"].get<int>(), kAcousticMaterialSchemaVersion);
        }

        if(record.type == AssetType::Scene)
        {
            document["schemaVersion"] = (std::max)(document["schemaVersion"].get<int>(), kSceneSchemaVersion);
        }

        if(record.type == AssetType::DecalMaterial)
        {
            document["schemaVersion"] = (std::max)(document["schemaVersion"].get<int>(), kDecalMaterialSchemaVersion);
        }

        if(record.type == AssetType::Substance)
        {
            document["schemaVersion"] = (std::max)(document["schemaVersion"].get<int>(), kSubstanceSchemaVersion);
        }
    }

    return document;
}

std::string AssetRegistrySerializer::ToBytes(const ProjectAssetRegistry& registry)
{
    return Serialize(registry).dump(4) + '\n';
}

bool AssetRegistrySerializer::Deserialize(
    const nlohmann::json& document,
    ProjectAssetRegistry& registry,
    std::string* errorMessage)
{
    if (errorMessage)
    {
        errorMessage->clear();
    }

    try
    {
        if (!document.is_object() ||
            !document.contains("schemaVersion") ||
            !document["schemaVersion"].is_number_integer() ||
            document["schemaVersion"].get<int>() < 1 || document["schemaVersion"].get<int>() > kSchemaVersion)
        {
            return Fail(errorMessage, "Unsupported or missing asset registry schema version.");
        }

        if (!document.contains("assets") ||
            !document["assets"].is_array())
        {
            return Fail(errorMessage, "Asset registry must contain an assets array.");
        }

        ProjectAssetRegistry stagedRegistry;

        for (const auto& entry : document["assets"])
        {
            if (!entry.is_object() ||
                !entry.contains("id") ||
                !entry["id"].is_string() ||
                !entry.contains("type") ||
                !entry["type"].is_string() ||
                !entry.contains("path") ||
                !entry["path"].is_string())
            {
                return Fail(errorMessage, "Asset registry contains a malformed entry.");
            }

            const std::string idText = entry["id"].get<std::string>();

            const auto id = AssetID::Parse(idText);

            if (!id)
            {
                return Fail(errorMessage, "Asset registry contains an invalid asset ID.");
            }

            AssetType type;

            if (!ParseAssetType(entry["type"].get<std::string>(), type))
            {
                return Fail(errorMessage, "Asset registry contains an unsupported asset type.");
            }

            const std::string pathText = entry["path"].get<std::string>();

            // Manifest paths use forward slashes.
            // Reject native Windows separators in JSON.
            if (pathText.find('\\') != std::string::npos)
            {
                return Fail(errorMessage, "Asset registry paths must use forward slashes.");
            }

            AssetRecord record{*id, type, std::filesystem::u8path(pathText)};

            if(type == AssetType::Script && document["schemaVersion"].get<int>() < kScriptSchemaVersion)
            {
                return Fail(errorMessage, "Script assets require registry schema 3.");
            }

            if(type == AssetType::DecalMaterial && document["schemaVersion"].get<int>() < kDecalMaterialSchemaVersion)
            {
                return Fail(errorMessage, "Decal material assets require registry schema 11.");
            }

            if(type == AssetType::Substance && document["schemaVersion"].get<int>() < kSubstanceSchemaVersion)
            {
                return Fail(errorMessage, "Substance assets require registry schema 13.");
            }

            if(type == AssetType::AcousticMaterial && document["schemaVersion"].get<int>() < kAcousticMaterialSchemaVersion)
            {
                return Fail(errorMessage, "Acoustic material assets require registry schema 5.");
            }

            if(type == AssetType::ProbeBatch && document["schemaVersion"].get<int>() < kProbeBatchSchemaVersion)
            {
                return Fail(errorMessage, "Probe batch assets require registry schema 6.");
            }

            if(type == AssetType::BakedReflections && document["schemaVersion"].get<int>() < kBakedReflectionsSchemaVersion)
            {
                return Fail(errorMessage, "Baked reflections assets require registry schema 7.");
            }

            if(type == AssetType::BakedPathing && document["schemaVersion"].get<int>() < kBakedPathingSchemaVersion)
            {
                return Fail(errorMessage, "Baked pathing assets require registry schema 8.");
            }

            if((type == AssetType::VoxelRegion || type == AssetType::VoxelManifest) && document["schemaVersion"].get<int>() < kVoxelSchemaVersion)
            {
                return Fail(errorMessage, "Voxel assets require registry schema 9.");
            }

            if(type == AssetType::AudioBank && document["schemaVersion"].get<int>() < kAudioBankSchemaVersion)
            {
                return Fail(errorMessage, "Audio bank assets require registry schema 4.");
            }

            if(type == AssetType::Scene && document["schemaVersion"].get<int>() < kSceneSchemaVersion)
            {
                return Fail(errorMessage, "Scene assets require registry schema 10.");
            }

            const auto canonicalPath = record.relativePath.generic_u8string();
            const bool discoveredType = type == AssetType::Script || type == AssetType::AudioBank || type == AssetType::Scene;

            if(discoveredType && pathText != std::string(canonicalPath.begin(), canonicalPath.end()))
            {
                return Fail(errorMessage, "Script, audio bank and scene registry paths must use canonical spelling.");
            }

            if(entry.contains("missing") && entry.at("missing").is_boolean())
            {
                record.missing = entry.at("missing").get<bool>();
            }

            if(entry.contains("digest") && entry.at("digest").is_string())
            {
                record.digest = entry.at("digest").get<std::string>();
            }

            if(entry.contains("importUnits"))
            {
                if(type != AssetType::Mesh || document["schemaVersion"].get<int>() < 2)
                {
                    return Fail(errorMessage, "Import units require a mesh asset and registry schema 2.");
                }

                record.meshImportUnits = DeserializeMeshImportUnits(entry.at("importUnits"));
            }

            if(entry.contains("defaultMaterials"))
            {
                const auto& defaults = entry.at("defaultMaterials");

                if(type != AssetType::Mesh || !defaults.is_array())
                {
                    return Fail(errorMessage, "Default materials require a mesh asset and an array.");
                }

                for(const auto& binding : defaults)
                {
                    if(!binding.is_object() || !binding.contains("slot") || !binding.contains("material") ||
                        !binding.at("slot").is_string() || !binding.at("material").is_string() ||
                        binding.at("slot").get<std::string>().empty() ||
                        !AssetID::ParseReference(binding.at("material").get<std::string>()))
                    {
                        return Fail(errorMessage, "A mesh default material needs a slot and a material asset reference.");
                    }

                    record.defaultMaterials.push_back({binding.at("slot").get<std::string>(),
                        binding.at("material").get<std::string>()});
                }

                // Optional: without it, placements of an unloaded mesh skip the defaults.
                if(entry.contains("defaultMaterialsSource") && entry.at("defaultMaterialsSource").is_string())
                {
                    record.defaultMaterialsSource = entry.at("defaultMaterialsSource").get<std::string>();
                }
            }

            if(entry.contains("defaultUVTransforms"))
            {
                if(type != AssetType::Mesh)
                {
                    return Fail(errorMessage, "Default UV transforms require a mesh asset.");
                }

                try
                {
                    record.defaultUVTransforms = DeserializeMeshSlotUVTransforms(entry.at("defaultUVTransforms"));
                }
                catch(const std::exception& exception)
                {
                    return Fail(errorMessage, exception.what());
                }
            }

            if (!ValidateAssetRecord(record))
            {
                return Fail(errorMessage, "Asset registry contains an invalid relative path.");
            }

            if (!stagedRegistry.Register(record))
            {
                return Fail(errorMessage, "Asset registry contains duplicate IDs or paths.");
            }
        }

        // Commit only after every entry has passed validation.
        registry = std::move(stagedRegistry);
        return true;
    }
    catch (const std::exception& exception)
    {
        return Fail(errorMessage, std::string("Failed to deserialize asset registry: ") + exception.what());
    }
}


bool AssetRegistrySerializer::SaveToFile(
    const ProjectAssetRegistry& registry,
    const std::filesystem::path& path,
    std::string* errorMessage)
{
    std::filesystem::path temporaryPath;

    try
    {
        // Complete serialization must succeed before file creation.
        const std::string serialized = ToBytes(registry);

        if (path.empty() || !path.has_filename())
        {
            return Fail(errorMessage, "Invalid asset registry path.");
        }

        const std::filesystem::path directory = path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");

        wchar_t temporaryName[MAX_PATH + 1]{};

        if (GetTempFileNameW(directory.c_str(), L"AST", 0, temporaryName) == 0)
        {
            return Fail(errorMessage, "Failed to create temporary asset registry file.");
        }

        temporaryPath = temporaryName;

        {
            std::ofstream file(temporaryPath, std::ios::binary | std::ios::trunc);

            if (!file)
            {
                throw std::runtime_error("Failed to open temporary asset registry file.");
            }

            file.write(serialized.data(), static_cast<std::streamsize>(serialized.size()));

            file.flush();

            if (!file)
            {
                throw std::runtime_error("Failed to write temporary asset registry file.");
            }

            file.close();

            if (!file)
            {
                throw std::runtime_error("Failed to close temporary asset registry file.");
            }
        }

        if (!MoveFileExW(temporaryPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        {
            const DWORD error = GetLastError();

            throw std::runtime_error("Failed to publish asset registry (Windows error " + std::to_string(error) + ").");
        }

        temporaryPath.clear();

        // Assets in any folder (D2): every record this save added or moved (or whose mesh settings changed) gets its .meta.
        AssetMeta::SyncAfterRegistrySave(path, registry);

        if (errorMessage)
        {
            errorMessage->clear();
        }

        return true;
    }
    catch (const std::exception& exception)
    {
        if (!temporaryPath.empty())
        {
            std::error_code cleanupError;
            std::filesystem::remove(temporaryPath, cleanupError);
        }

        return Fail(errorMessage, exception.what());
    }
}

bool AssetRegistrySerializer::LoadFromFile(
    const std::filesystem::path& path,
    ProjectAssetRegistry& registry,
    std::string* errorMessage)
{
    try
    {
        std::ifstream file(path, std::ios::binary);

        if (!file)
        {
            return Fail(errorMessage, "Failed to open asset registry file.");
        }

        const nlohmann::json document = nlohmann::json::parse(file);

        if(!Deserialize(document, registry, errorMessage))
        {
            return false;
        }

        AssetMeta::NoteRegistryLoaded(path, registry);
        return true;
    }
    catch (const std::exception& exception)
    {
        return Fail(errorMessage, exception.what());
    }
}
