#include "assets/ProjectAssetDiscovery.h"

#include "Project/ProjectPaths.h"
#include "assets/AssetMeta.h"
#include "assets/AssetRegistrySerializer.h"
#include "assets/ContentDigestCache.h"
#include "assets/ProjectAssetRegistry.h"
#include "assets/ProjectSceneAssets.h"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <optional>
#include <set>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace
{
    namespace fs = std::filesystem;

    std::string UTF8(const fs::path& path)
    {
        const auto text = path.generic_u8string();
        return {text.begin(), text.end()};
    }

    // Case-insensitive lookup key of a project-relative path (Windows file names).
    std::wstring PathKey(const fs::path& path)
    {
        std::wstring key = path.lexically_normal().generic_wstring();
        CharLowerBuffW(key.data(), static_cast<DWORD>(key.size()));
        return key;
    }

    bool IsTransactionFolder(const fs::path& relative)
    {
        return std::distance(relative.begin(), relative.end()) == 1 &&
            (ProjectAssetRegistry::PathsEqual(relative, ProjectSceneAssets::ReconciliationDirectory) ||
                ProjectAssetRegistry::PathsEqual(relative, ProjectSceneAssets::MigrationDirectory));
    }

    struct AssetFile
    {
        fs::path relativePath;
        AssetType type = AssetType::Texture;
        AssetMeta::ReadStatus status = AssetMeta::ReadStatus::Absent;
        AssetMeta::Identity identity;
        // The GUID this file ends up with.
        std::optional<AssetID> assigned;
        bool duplicateCopy = false;
    };

    // Reads every file's .meta, spread over a few threads (small files; the cost is opening them).
    void ReadMetas(const fs::path& root, std::vector<AssetFile>& files)
    {
        const std::size_t threads = (std::min<std::size_t>)(8, (std::max<std::size_t>)(1, std::thread::hardware_concurrency()));
        std::atomic<std::size_t> next = 0;
        const auto work = [&]
        {
            for(std::size_t index = next++; index < files.size(); index = next++)
            {
                files[index].status = AssetMeta::Read(root / files[index].relativePath, files[index].identity);
            }
        };

        if(files.size() < 64 || threads == 1)
        {
            work();
            return;
        }

        std::vector<std::thread> workers;

        for(std::size_t index = 1; index < threads; ++index)
        {
            workers.emplace_back(work);
        }

        work();

        for(auto& worker : workers)
        {
            worker.join();
        }
    }

    MeshImportUnits NewMeshUnits()
    {
        // The Editor's import default (ProjectMeshImportService::Import).
        return {MeshImportUnitMode::FileUnits, 1.0};
    }

    class Discovery
    {
        public:
            Discovery(const ProjectPaths& paths, ProjectAssetRegistry& registry, ProjectAssetDiscovery::Report& report, bool dryRun)
                : m_root(paths.GetRoot()), m_registry(registry), m_report(report), m_dryRun(dryRun)
            {
            }

            void Run(const std::vector<fs::path>& allFiles)
            {
                BuildPathIndex();
                CollectFiles(allFiles);
                ReadMetas(m_root, m_files);
                m_report.metaRead = std::count_if(m_files.begin(), m_files.end(), [](const AssetFile& file)
                {
                    return file.status == AssetMeta::ReadStatus::Read;
                });

                RepairSceneMetas();
                ClaimByMeta();
                ClaimByPath();
                MarkMissing();
                RelinkByDigest();
                RegisterNew();
            }

        private:
            void CollectFiles(const std::vector<fs::path>& allFiles)
            {
                m_report.scannedFiles = allFiles.size();

                for(const auto& relative : allFiles)
                {
                    m_present.insert(PathKey(relative));
                }

                const auto exists = [this](const fs::path& path)
                {
                    return m_present.contains(PathKey(path));
                };

                for(const auto& relative : allFiles)
                {
                    if(AssetMeta::IsMetaFile(relative) || IsReservedAssetFolder(relative))
                    {
                        continue;
                    }

                    const auto type = AssetMeta::TypeForFile(relative);

                    if(!type || (*type == AssetType::Mesh && AssetMeta::IsMeshLevelFile(relative, exists)))
                    {
                        continue;
                    }

                    // The same canonical-path rules every record must meet (device names, traversal, extensions).
                    if(!ValidateAssetRecord(AssetRecord{m_probeID, *type, relative}))
                    {
                        continue;
                    }

                    AssetFile file;
                    // Generic separators, as registry records spell paths (spelling comparisons below are exact).
                    file.relativePath = fs::path(relative.generic_wstring());
                    file.type = *type;
                    m_files.push_back(std::move(file));
                }

                std::sort(m_files.begin(), m_files.end(), [](const AssetFile& left, const AssetFile& right)
                {
                    return UTF8(left.relativePath) < UTF8(right.relativePath);
                });
                m_report.assetFiles = m_files.size();
            }

            void WriteMeta(const AssetFile& file, const AssetRecord& record, bool repair)
            {
                (repair ? m_report.metaRepaired : m_report.metaWritten)++;
                m_report.writtenMeta.push_back(AssetMeta::PathFor(file.relativePath));

                if(m_dryRun)
                {
                    return;
                }

                if(file.status == AssetMeta::ReadStatus::NoIdentity)
                {
                    BackUpMeta(file.relativePath);
                }

                std::string error;

                if(!AssetMeta::Write(m_root / file.relativePath, record, &error))
                {
                    m_report.lines.push_back("Cannot write the .meta of " + UTF8(file.relativePath) + ": " + error);
                }
            }

            // A texture's import-settings sidecar from before .meta identities: kept once, so the migration stays reversible.
            void BackUpMeta(const fs::path& asset)
            {
                const fs::path meta = AssetMeta::PathFor(asset);
                const fs::path backup = m_root / fs::path(ProjectAssetDiscovery::BeforeMetaDirectory) / meta;
                std::error_code error;

                if(fs::exists(backup, error))
                {
                    return;
                }

                fs::create_directories(backup.parent_path(), error);

                if(fs::copy_file(m_root / meta, backup, error))
                {
                    m_report.backedUpMeta.push_back(meta);
                }
                else
                {
                    m_report.lines.push_back("Cannot back up " + UTF8(meta) + " before rewriting it: " + error.message());
                }
            }

            void Changed()
            {
                m_report.changed = true;
            }

            // The registry's own path lookup normalizes every record's path per call (O(records)); discovery looks up every file,
            // so it keeps a case-insensitive path index of its own, updated with each change it makes.
            void BuildPathIndex()
            {
                m_byPath.clear();

                for(const auto& record : m_registry.GetRecords())
                {
                    m_byPath.insert_or_assign(PathKey(record.relativePath), record.id);
                }
            }

            const AssetRecord* FindPath(const fs::path& relativePath) const
            {
                const auto found = m_byPath.find(PathKey(relativePath));
                return found == m_byPath.end() ? nullptr : m_registry.Find(found->second);
            }

            bool RegisterRecord(const AssetRecord& record)
            {
                if(!m_registry.Register(record))
                {
                    return false;
                }

                m_byPath.insert_or_assign(PathKey(record.relativePath), record.id);
                return true;
            }

            bool MovePath(const AssetID& id, const fs::path& relativePath)
            {
                const AssetRecord* record = m_registry.Find(id);
                const auto previous = record ? PathKey(record->relativePath) : std::wstring();

                if(!m_registry.UpdatePath(id, relativePath))
                {
                    return false;
                }

                m_byPath.erase(previous);
                m_byPath.insert_or_assign(PathKey(relativePath), id);
                return true;
            }

            bool RemoveRecord(const AssetID& id)
            {
                const AssetRecord* record = m_registry.Find(id);

                if(record)
                {
                    m_byPath.erase(PathKey(record->relativePath));
                }

                return m_registry.Unregister(id);
            }

            // Scenes: scene discovery owns their records (in-file id); the .meta must name that id (in-file id wins).
            void RepairSceneMetas()
            {
                for(auto& file : m_files)
                {
                    if(file.type != AssetType::Scene)
                    {
                        continue;
                    }

                    const AssetRecord* record = FindPath(file.relativePath);

                    if(!record || record->type != AssetType::Scene)
                    {
                        continue;
                    }

                    m_claimed.insert(record->id.ToString());

                    if(file.status == AssetMeta::ReadStatus::Read && file.identity.guid == record->id &&
                        file.identity.type == AssetType::Scene)
                    {
                        continue;
                    }

                    WriteMeta(file, *record, file.status == AssetMeta::ReadStatus::Read);
                }
            }

            // A record at `relativePath` that is not `id` is in the way of `id`'s file: its own file is not there (the file is
            // `id`'s), so it is unregistered and reported.
            void ClearPathFor(const fs::path& relativePath, const AssetID& id)
            {
                const AssetRecord* occupant = FindPath(relativePath);

                if(occupant && occupant->id != id)
                {
                    m_report.lines.push_back("Replaced " + occupant->id.ToReference() + " at " + UTF8(relativePath) +
                        ": the file there belongs to " + id.ToReference() + " (its .meta).");
                    RemoveRecord(occupant->id);
                    Changed();
                }
            }

            void AdoptMeshSettings(const AssetFile& file)
            {
                const AssetRecord* record = m_registry.Find(*file.assigned);

                if(!record || record->type != AssetType::Mesh)
                {
                    return;
                }

                // The .meta is the source of truth for a mesh's import units and default materials; the registry keeps a copy.
                const MeshImportUnits units = file.identity.hasImportUnits ? file.identity.importUnits : MeshImportUnits{};

                if(units.IsValid() && record->meshImportUnits != units)
                {
                    m_registry.UpdateMeshImportUnits(record->id, units);
                    Changed();
                }

                if(record->defaultMaterials != file.identity.defaultMaterials ||
                    record->defaultMaterialsSource != file.identity.defaultMaterialsSource)
                {
                    m_registry.UpdateMeshDefaultMaterials(record->id, file.identity.defaultMaterials, file.identity.defaultMaterialsSource);
                    Changed();
                }

                if(record->defaultUVTransforms != file.identity.defaultUVTransforms)
                {
                    m_registry.UpdateMeshDefaultUVTransforms(record->id, file.identity.defaultUVTransforms);
                    Changed();
                }
            }

            void ClaimByMeta()
            {
                std::map<std::string, std::vector<AssetFile*>> claims;

                for(auto& file : m_files)
                {
                    if(file.type == AssetType::Scene || file.status != AssetMeta::ReadStatus::Read)
                    {
                        continue;
                    }

                    if(file.identity.type != file.type)
                    {
                        m_report.lines.push_back(UTF8(file.relativePath) + ": its .meta names another asset type; it is treated as "
                            "a file without .meta.");
                        continue;
                    }

                    claims[file.identity.guid->ToString()].push_back(&file);
                }

                for(auto& [guid, files] : claims)
                {
                    const AssetID id = *files.front()->identity.guid;
                    const AssetRecord* record = m_registry.Find(id);
                    AssetFile* winner = files.front();

                    if(record)
                    {
                        for(AssetFile* file : files)
                        {
                            if(ProjectAssetRegistry::PathsEqual(file->relativePath, record->relativePath))
                            {
                                winner = file;
                            }
                        }
                    }

                    for(AssetFile* file : files)
                    {
                        if(file != winner)
                        {
                            file->duplicateCopy = true;
                        }
                    }

                    if(record && record->type != winner->type)
                    {
                        m_report.lines.push_back(UTF8(winner->relativePath) + ": its .meta GUID " + id.ToReference() +
                            " belongs to an asset of another type; the file gets a new GUID.");
                        winner->duplicateCopy = true;
                        continue;
                    }

                    winner->assigned = id;
                    m_claimed.insert(guid);

                    if(!record)
                    {
                        ClearPathFor(winner->relativePath, id);
                        AssetRecord added{id, winner->type, winner->relativePath};

                        if(winner->type == AssetType::Mesh)
                        {
                            added.meshImportUnits = winner->identity.hasImportUnits ? winner->identity.importUnits : MeshImportUnits{};
                            added.defaultMaterials = winner->identity.defaultMaterials;
                            added.defaultMaterialsSource = winner->identity.defaultMaterialsSource;
                            added.defaultUVTransforms = winner->identity.defaultUVTransforms;
                        }

                        if(RegisterRecord(added))
                        {
                            ++m_report.registered;
                            Changed();
                        }
                        else
                        {
                            m_report.lines.push_back("Cannot register " + UTF8(winner->relativePath) + " from its .meta.");
                            winner->assigned.reset();
                        }

                        continue;
                    }

                    const bool wasMissing = record->missing;

                    if(record->relativePath.native() != winner->relativePath.native())
                    {
                        const fs::path previous = record->relativePath;
                        ClearPathFor(winner->relativePath, id);

                        if(MovePath(id, winner->relativePath))
                        {
                            ++m_report.moved;
                            Changed();

                            if(!wasMissing)
                            {
                                // A move outside the Editor: the remembered digest follows (the content is the same file).
                                ContentDigestCache::Move(m_root / previous, m_root / winner->relativePath);
                            }
                        }
                    }

                    if(wasMissing)
                    {
                        m_registry.UpdateState(id, false, {});
                        ++m_report.reconnected;
                        m_report.lines.push_back("Reconnected " + id.ToReference() + " to " + UTF8(winner->relativePath) + ".");
                        Changed();
                    }

                    AdoptMeshSettings(*winner);
                }
            }

            // Files without a usable .meta whose path a record holds keep that record's GUID (the first-open migration).
            void ClaimByPath()
            {
                for(auto& file : m_files)
                {
                    if(file.type == AssetType::Scene || file.assigned || file.duplicateCopy)
                    {
                        continue;
                    }

                    const AssetRecord* record = FindPath(file.relativePath);

                    if(!record || record->type != file.type || m_claimed.contains(record->id.ToString()))
                    {
                        continue;
                    }

                    file.assigned = record->id;
                    m_claimed.insert(record->id.ToString());

                    if(record->relativePath.native() != file.relativePath.native())
                    {
                        // Only the spelling differs (case): the file's spelling wins.
                        MovePath(record->id, file.relativePath);
                        Changed();
                    }

                    if(record->missing)
                    {
                        m_registry.UpdateState(record->id, false, {});
                        ++m_report.reconnected;
                        Changed();
                    }

                    WriteMeta(file, *m_registry.Find(record->id), file.status != AssetMeta::ReadStatus::Absent);
                }
            }

            void MarkMissing()
            {
                for(const auto& record : m_registry.GetRecords())
                {
                    if(!AssetMeta::HasMeta(record.type) || record.type == AssetType::Scene ||
                        m_claimed.contains(record.id.ToString()))
                    {
                        continue;
                    }

                    ++m_report.missing;

                    if(record.missing)
                    {
                        continue;
                    }

                    m_newlyMissing.push_back(record.id);
                }

                for(const auto& id : m_newlyMissing)
                {
                    const AssetRecord* record = m_registry.Find(id);
                    const std::string digest = record->digest.empty() ?
                        ContentDigestCache::FindLatest(m_root / record->relativePath) : record->digest;
                    m_report.lines.push_back("Missing: " + UTF8(record->relativePath) + " (" + id.ToReference() + ")" +
                        " - references kept.");
                    m_registry.UpdateState(id, true, digest);
                    ++m_report.newlyMissing;
                    Changed();
                }
            }

            // D7: a Missing asset relinks to the one new file whose content matches its last-known digest exactly.
            void RelinkByDigest()
            {
                std::map<std::pair<int, std::string>, std::vector<AssetID>> missingByDigest;

                for(const auto& record : m_registry.GetRecords())
                {
                    if(record.missing && !record.digest.empty() && record.type != AssetType::Scene)
                    {
                        missingByDigest[{static_cast<int>(record.type), record.digest}].push_back(record.id);
                    }
                }

                if(missingByDigest.empty())
                {
                    return;
                }

                std::set<int> wantedTypes;

                for(const auto& [key, ids] : missingByDigest)
                {
                    wantedTypes.insert(key.first);
                }

                std::map<std::pair<int, std::string>, std::vector<AssetFile*>> filesByDigest;

                for(auto& file : m_files)
                {
                    if(file.assigned || file.type == AssetType::Scene || !wantedTypes.contains(static_cast<int>(file.type)))
                    {
                        continue;
                    }

                    try
                    {
                        // Hashes only new, unclaimed files of a type with a Missing candidate (usually none or a few).
                        const std::string digest = ContentDigestCache::Digest(m_root / file.relativePath);
                        filesByDigest[{static_cast<int>(file.type), digest}].push_back(&file);
                    }
                    catch(const std::exception&)
                    {
                    }
                }

                for(const auto& [key, ids] : missingByDigest)
                {
                    const auto found = filesByDigest.find(key);
                    const std::size_t matches = found == filesByDigest.end() ? 0 : found->second.size();

                    if(ids.size() != 1 || matches != 1)
                    {
                        if(matches != 0)
                        {
                            m_report.lines.push_back("Not relinked (ambiguous content match: " + std::to_string(ids.size()) +
                                " missing, " + std::to_string(matches) + " files): " + ids.front().ToReference());
                        }

                        continue;
                    }

                    AssetFile* file = found->second.front();
                    const AssetID id = ids.front();
                    const fs::path previous = m_registry.Find(id)->relativePath;
                    ClearPathFor(file->relativePath, id);

                    if(!MovePath(id, file->relativePath))
                    {
                        continue;
                    }

                    m_registry.UpdateState(id, false, {});
                    file->assigned = id;
                    m_claimed.insert(id.ToString());
                    ++m_report.relinked;
                    --m_report.missing;
                    m_report.lines.push_back("Relinked " + id.ToReference() + " " + UTF8(previous) + " -> " +
                        UTF8(file->relativePath) + " (moved without its .meta; exact content match).");
                    WriteMeta(*file, *m_registry.Find(id), false);
                    Changed();
                }
            }

            void RegisterNew()
            {
                for(auto& file : m_files)
                {
                    if(file.type == AssetType::Scene || file.assigned)
                    {
                        continue;
                    }

                    const AssetRecord* occupant = FindPath(file.relativePath);

                    if(occupant)
                    {
                        // Another type registered at this path (a stale record): leave both alone, report.
                        m_report.lines.push_back(UTF8(file.relativePath) + ": the path is registered to " +
                            occupant->id.ToReference() + " of another type; not registered.");
                        continue;
                    }

                    const auto id = AssetID::Generate();

                    if(!id)
                    {
                        continue;
                    }

                    AssetRecord added{*id, file.type, file.relativePath};

                    if(file.type == AssetType::Mesh)
                    {
                        added.meshImportUnits = NewMeshUnits();
                    }

                    if(!RegisterRecord(added))
                    {
                        m_report.lines.push_back("Cannot register " + UTF8(file.relativePath) + ".");
                        continue;
                    }

                    file.assigned = *id;
                    ++m_report.registered;
                    Changed();

                    if(!file.duplicateCopy)
                    {
                        m_report.registeredIDs.push_back(*id);
                    }

                    if(!file.duplicateCopy)
                    {
                        m_report.lines.push_back("Registered " + UTF8(file.relativePath) + " (" +
                            AssetRegistrySerializer::TypeName(file.type) + ", new GUID " + id->ToReference() + ").");
                    }

                    if(file.duplicateCopy)
                    {
                        ++m_report.duplicates;
                        m_report.lines.push_back("Copy with a duplicate GUID: " + UTF8(file.relativePath) + " gets a new GUID " +
                            id->ToReference() + ".");
                    }

                    WriteMeta(file, added, file.status != AssetMeta::ReadStatus::Absent);
                }
            }

            fs::path m_root;
            ProjectAssetRegistry& m_registry;
            ProjectAssetDiscovery::Report& m_report;
            bool m_dryRun = false;
            std::vector<AssetFile> m_files;
            std::unordered_set<std::wstring> m_present;
            std::unordered_map<std::wstring, AssetID> m_byPath;
            std::unordered_set<std::string> m_claimed;
            std::vector<AssetID> m_newlyMissing;
            // Any GUID: CollectFiles checks only a candidate's path and type.
            AssetID m_probeID = *AssetID::Generate();
    };
}

namespace ProjectAssetDiscovery
{
    std::vector<fs::path> WalkProject(const fs::path& root)
    {
        std::vector<fs::path> files;
        std::error_code error;
        fs::recursive_directory_iterator iterator(root, error);

        for(const fs::recursive_directory_iterator end; !error && iterator != end; iterator.increment(error))
        {
            const auto relative = iterator->path().lexically_relative(root);
            const DWORD attributes = GetFileAttributesW(iterator->path().c_str());

            if(attributes == INVALID_FILE_ATTRIBUTES)
            {
                continue;
            }

            if(attributes & FILE_ATTRIBUTE_REPARSE_POINT)
            {
                iterator.disable_recursion_pending();
                continue;
            }

            if(attributes & FILE_ATTRIBUTE_DIRECTORY)
            {
                if(IsReservedAssetFolder(relative) || IsTransactionFolder(relative))
                {
                    iterator.disable_recursion_pending();
                }

                continue;
            }

            files.push_back(relative);
        }

        return files;
    }

    bool Compute(const ProjectPaths& paths, const std::vector<fs::path>& files, ProjectAssetRegistry& registry, Report& report,
        std::string& error, bool dryRun)
    {
        report = {};
        error.clear();

        try
        {
            std::vector<fs::path> usable;
            usable.reserve(files.size());

            for(const auto& file : files)
            {
                const auto first = file.begin();

                if(first != file.end() && !IsTransactionFolder(*first))
                {
                    usable.push_back(file);
                }
            }

            Discovery(paths, registry, report, dryRun).Run(usable);
            return true;
        }
        catch(const std::exception& exception)
        {
            error = exception.what();
            return false;
        }
    }

    bool Run(const ProjectPaths& paths, const std::vector<fs::path>& files, ProjectAssetRegistry& registry, Report& report,
        std::string& error)
    {
        ProjectAssetRegistry candidate = registry;

        if(!Compute(paths, files, candidate, report, error))
        {
            return false;
        }

        if(!report.changed)
        {
            return true;
        }

        // The .meta files are written already: tell the registry hook so the save does not write them again.
        AssetMeta::NoteRegistryLoaded(paths.GetAssetRegistryPath(), candidate);

        if(!AssetRegistrySerializer::SaveToFile(candidate, paths.GetAssetRegistryPath(), &error))
        {
            error = "Cannot save the asset registry: " + error;
            return false;
        }

        registry = std::move(candidate);
        return true;
    }
}
