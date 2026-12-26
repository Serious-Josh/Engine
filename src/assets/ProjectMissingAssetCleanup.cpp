#include "assets/ProjectMissingAssetCleanup.h"
#include "assets/AssetMeta.h"
#include "assets/AssetReconciliationTransaction.h"
#include "assets/AssetRegistrySerializer.h"
#include "assets/MaterialAssetSerializer.h"
#include "assets/ProjectAssetDiscovery.h"
#include "assets/ProjectAssetRegistry.h"
#include "Project/ProjectPaths.h"
#include "Scene/SceneSerializer.h"

#include <nlohmann/json.hpp>

#include <Windows.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <set>
#include <stdexcept>

namespace
{
    namespace fs = std::filesystem;
    using Json = nlohmann::json;
    namespace Transaction = AssetReconciliationTransaction;

    bool Absent(const fs::path& path)
    {
        if(GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES)
        {
            return false;
        }

        const DWORD code = GetLastError();
        return code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND;
    }

    bool RegularFile(const fs::path& path)
    {
        const DWORD attributes = GetFileAttributesW(path.c_str());
        return attributes != INVALID_FILE_ATTRIBUTES &&
            !(attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
    }

    // A project-relative path with no traversal, root or stream syntax.
    bool PlainRelative(const fs::path& relative)
    {
        if(relative.empty() || relative.is_absolute() || relative.has_root_name() || relative.has_root_directory())
        {
            return false;
        }

        for(const auto& part : relative)
        {
            if(part == ".." || part == "." || part.native().find(L':') != std::wstring::npos)
            {
                return false;
            }
        }

        return true;
    }

    // The asset a .meta belongs to: the same path without ".meta".
    fs::path AssetOf(const fs::path& meta)
    {
        auto asset = meta;
        asset.replace_extension();
        return asset;
    }

    bool IsStrayMeta(const fs::path& root, const fs::path& relative)
    {
        return PlainRelative(relative) && AssetMeta::IsMetaFile(relative) && !IsReservedAssetFolder(relative) &&
            RegularFile(root / relative) && Absent(root / AssetOf(relative));
    }

    // Every string equal to a removed reference becomes `replacement`; returns how many.
    std::size_t ReplaceReferences(Json& value, const std::set<std::string>& removed, const Json& replacement)
    {
        if(value.is_string())
        {
            if(removed.contains(value.get_ref<const std::string&>()))
            {
                value = replacement;
                return 1;
            }

            return 0;
        }

        std::size_t changed = 0;

        if(value.is_object() || value.is_array())
        {
            for(auto& child : value)
            {
                changed += ReplaceReferences(child, removed, replacement);
            }
        }

        return changed;
    }

    bool Mentions(const std::string& bytes, const std::set<std::string>& removed)
    {
        return std::any_of(removed.begin(), removed.end(), [&bytes](const std::string& reference)
        {
            return bytes.find(reference) != std::string::npos;
        });
    }

    // Texture slots (and any other reference) to a removed asset become empty (null). Empty result: not changed.
    std::string CleanMaterial(const std::string& bytes, const std::set<std::string>& removed, std::size_t& changed)
    {
        Json document = Json::parse(bytes);
        changed = ReplaceReferences(document, removed, nullptr);

        if(!changed)
        {
            return {};
        }

        MaterialAssetData material;
        std::string error;

        if(!MaterialAssetSerializer::Deserialize(document, material, &error))
        {
            throw std::runtime_error("the cleaned material does not validate (" + error + ")");
        }

        return MaterialAssetSerializer::Serialize(material).dump(4) + '\n';
    }

    // As project-load reconciliation did before D4: a removed mesh drops the object's slot bindings, a removed material drops
    // its binding, and every other reference to a removed asset becomes "".
    std::string CleanScene(const std::string& bytes, const std::set<std::string>& removed, std::size_t& changed)
    {
        Json document = Json::parse(bytes);
        changed = 0;

        if(document.contains("objects") && document.at("objects").is_array())
        {
            for(auto& object : document.at("objects"))
            {
                if(!object.is_object() || !object.contains("materialSlotBindings") ||
                    !object.at("materialSlotBindings").is_array())
                {
                    continue;
                }

                const bool meshRemoved = object.contains("meshReference") && object.at("meshReference").is_string() &&
                    removed.contains(object.at("meshReference").get<std::string>());
                auto& bindings = object.at("materialSlotBindings");

                for(auto binding = bindings.begin(); binding != bindings.end();)
                {
                    const bool materialRemoved = binding->is_object() && binding->contains("materialReference") &&
                        binding->at("materialReference").is_string() &&
                        removed.contains(binding->at("materialReference").get<std::string>());

                    if(meshRemoved || materialRemoved)
                    {
                        binding = bindings.erase(binding);
                        ++changed;
                    }
                    else
                    {
                        ++binding;
                    }
                }
            }
        }

        changed += ReplaceReferences(document, removed, "");

        if(!changed)
        {
            return {};
        }

        SceneDocument scene;
        std::string error;
        std::string cleaned;

        if(!ParseSceneDocument(document.dump(), scene, &error))
        {
            throw std::runtime_error("the cleaned scene does not validate (" + error + ")");
        }

        if(!SerializeSceneDocument(scene, cleaned, &error))
        {
            throw std::runtime_error("the cleaned scene cannot be written (" + error + ")");
        }

        return cleaned;
    }

    bool WriteBytes(const fs::path& path, const std::string& bytes)
    {
        std::error_code error;
        fs::create_directories(path.parent_path(), error);
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        file.close();
        return static_cast<bool>(file);
    }

    fs::path NewBackupDirectory(const fs::path& root)
    {
        SYSTEMTIME now{};
        GetLocalTime(&now);
        char stamp[64]{};
        std::snprintf(stamp, sizeof(stamp), "cleanup-%04u%02u%02u-%02u%02u%02u", now.wYear, now.wMonth, now.wDay, now.wHour,
            now.wMinute, now.wSecond);
        const fs::path base = root / "Cache" / "AssetMeta" / stamp;
        fs::path directory = base;

        for(int suffix = 2; !Absent(directory); ++suffix)
        {
            directory = base;
            directory += "-" + std::to_string(suffix);
        }

        return directory;
    }

    std::string Generic(const fs::path& path)
    {
        const auto text = path.generic_u8string();
        return std::string(text.begin(), text.end());
    }
}

ProjectMissingAssetCleanup::Candidates ProjectMissingAssetCleanup::Find(const ProjectPaths& paths,
    const ProjectAssetRegistry& registry)
{
    Candidates candidates;
    const fs::path& root = paths.GetRoot();

    for(const auto& record : registry.GetRecords())
    {
        if(record.missing && record.type != AssetType::Scene && Absent(root / record.relativePath))
        {
            candidates.missing.push_back(record);
        }
    }

    for(const auto& file : ProjectAssetDiscovery::WalkProject(root))
    {
        if(AssetMeta::IsMetaFile(file) && Absent(root / AssetOf(file)))
        {
            candidates.strayMeta.push_back(file);
        }
    }

    std::sort(candidates.missing.begin(), candidates.missing.end(), [](const AssetRecord& left, const AssetRecord& right)
    {
        return left.relativePath < right.relativePath;
    });
    std::sort(candidates.strayMeta.begin(), candidates.strayMeta.end());
    return candidates;
}

bool ProjectMissingAssetCleanup::Run(const ProjectPaths& paths, ProjectAssetRegistry& registry, const Request& request,
    const std::vector<fs::path>& skipDocuments, Report& report, std::string& error)
{
    report = {};
    error.clear();
    const fs::path& root = paths.GetRoot();

    try
    {
        // Check the request again: the dialog's list may be stale.
        std::set<std::string> removed;
        std::vector<AssetRecord> records;
        ProjectAssetRegistry candidate = registry;

        for(const auto& id : request.records)
        {
            const AssetRecord* record = registry.Find(id);

            if(!record || record->type == AssetType::Scene || !PlainRelative(record->relativePath) ||
                !Absent(root / record->relativePath))
            {
                report.skipped.push_back(id.ToReference() + (record ? " (" + Generic(record->relativePath) + ")" : "") +
                    ": no longer a Missing asset (its file is back, or it was removed); kept.");
                continue;
            }

            if(removed.insert(id.ToReference()).second)
            {
                records.push_back(*record);
                candidate.Unregister(id);
            }
        }

        std::vector<fs::path> metas;

        for(const auto& meta : request.strayMeta)
        {
            if(IsStrayMeta(root, meta))
            {
                metas.push_back(meta);
            }
            else
            {
                report.skipped.push_back(Generic(meta) + ": not a stray .meta any more (its asset is back, or it is gone); kept.");
            }
        }

        if(records.empty() && metas.empty())
        {
            error = "Nothing to clean up: every chosen entry changed since the list was made.";
            return false;
        }

        // References in .material and .scene files to the removed assets.
        std::vector<Transaction::Replacement> replacements;

        if(!removed.empty())
        {
            const auto skipped = [&](const fs::path& file)
            {
                return std::any_of(skipDocuments.begin(), skipDocuments.end(), [&](const fs::path& open)
                {
                    return !open.empty() && ProjectAssetRegistry::PathsEqual(fs::absolute(open).lexically_normal(),
                        fs::absolute(root / file).lexically_normal());
                });
            };

            for(const auto& file : ProjectAssetDiscovery::WalkProject(root))
            {
                const auto extension = file.extension().wstring();
                const bool material = _wcsicmp(extension.c_str(), L".material") == 0;
                const bool scene = _wcsicmp(extension.c_str(), L".scene") == 0;

                if(!material && !scene)
                {
                    continue;
                }

                std::string bytes;

                if(!Transaction::ReadExisting(paths, file, bytes, error))
                {
                    report.skipped.push_back(Generic(file) + ": cannot be read (" + error + "); its references are kept.");
                    error.clear();
                    continue;
                }

                if(!Mentions(bytes, removed))
                {
                    continue;
                }

                if(skipped(file))
                {
                    report.skipped.push_back(Generic(file) + ": open in the Editor, not changed; its references to removed "
                        "assets stay (they resolve as unavailable). Run the clean-up again with another scene open to clear them.");
                    continue;
                }

                try
                {
                    std::size_t changed = 0;
                    std::string cleaned = material ? CleanMaterial(bytes, removed, changed) : CleanScene(bytes, removed, changed);

                    if(!cleaned.empty())
                    {
                        (material ? report.materialReferencesCleared : report.sceneReferencesCleared) += changed;
                        replacements.push_back({file, std::move(cleaned), bytes});
                    }
                }
                catch(const std::exception& exception)
                {
                    report.skipped.push_back(Generic(file) + ": " + exception.what() + "; not changed, its references are kept.");
                }
            }

            std::string registryBytes;
            const fs::path registryFile = paths.GetAssetRegistryPath().lexically_relative(root);

            if(!Transaction::ReadExisting(paths, registryFile, registryBytes, error))
            {
                throw std::runtime_error("Cannot read the asset registry: " + error);
            }

            replacements.push_back({registryFile, AssetRegistrySerializer::ToBytes(candidate), registryBytes});
        }

        // Back up everything that changes or goes, and write the log, before touching the project.
        report.backupDirectory = NewBackupDirectory(root);
        std::string log = "Clean up missing assets\r\nUndo: close the project, then copy every file in this folder except "
            "cleanup.log back into the project folder (same relative paths), replacing the files there.\r\n\r\n";

        for(const auto& replacement : replacements)
        {
            if(!WriteBytes(report.backupDirectory / replacement.relativePath, *replacement.expectedOriginal))
            {
                throw std::runtime_error("Cannot write the backup of " + Generic(replacement.relativePath) + ".");
            }
        }

        for(const auto& meta : metas)
        {
            std::error_code copyError;
            fs::create_directories((report.backupDirectory / meta).parent_path(), copyError);

            if(!CopyFileW((root / meta).c_str(), (report.backupDirectory / meta).c_str(), TRUE))
            {
                throw std::runtime_error("Cannot write the backup of " + Generic(meta) + ".");
            }
        }

        for(const auto& record : records)
        {
            const char* type = AssetRegistrySerializer::TypeName(record.type);
            log += "Unregistered " + record.id.ToReference() + " (" + (type ? type : "asset") + ") " +
                Generic(record.relativePath) + "\r\n";
        }

        for(const auto& replacement : replacements)
        {
            log += "Rewrote " + Generic(replacement.relativePath) + "\r\n";
        }

        for(const auto& meta : metas)
        {
            log += "Deleted " + Generic(meta) + "\r\n";
        }

        for(const auto& line : report.skipped)
        {
            log += "Kept: " + line + "\r\n";
        }

        if(!WriteBytes(report.backupDirectory / "cleanup.log", log))
        {
            throw std::runtime_error("Cannot write cleanup.log.");
        }

        if(!replacements.empty())
        {
            if(!Transaction::Commit(paths, replacements, error))
            {
                throw std::runtime_error("The clean-up transaction failed (nothing changed): " + error);
            }

            std::string recoveryError;

            if(!Transaction::Recover(paths, recoveryError))
            {
                throw std::runtime_error("The committed clean-up still requires recovery: " + recoveryError);
            }

            registry = std::move(candidate);
            report.registrationsRemoved = records.size();

            for(const auto& replacement : replacements)
            {
                report.filesModified.push_back(Generic(replacement.relativePath));
            }
        }

        for(const auto& meta : metas)
        {
            AssetMeta::Remove(root / AssetOf(meta));

            if(Absent(root / meta))
            {
                ++report.metaDeleted;
            }
            else
            {
                report.skipped.push_back(Generic(meta) + ": could not be deleted.");
            }
        }

        return true;
    }
    catch(const std::exception& exception)
    {
        error = exception.what();
        return false;
    }
}
