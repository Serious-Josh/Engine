#include "Engine/ProjectAssetWatcher.h"

#include "assets/AssetMeta.h"
#include "assets/AssetRegistrySerializer.h"
#include "assets/ContentDigestCache.h"

#include <Windows.h>

#include <algorithm>
#include <utility>

namespace
{
    namespace fs = std::filesystem;

    double Milliseconds(LARGE_INTEGER start, LARGE_INTEGER end)
    {
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        return static_cast<double>(end.QuadPart - start.QuadPart) * 1000.0 / static_cast<double>(frequency.QuadPart);
    }

    LARGE_INTEGER Now()
    {
        LARGE_INTEGER value{};
        QueryPerformanceCounter(&value);
        return value;
    }

    // Changes that can matter to the registry: asset files, their .meta files, and folders (no extension: a folder renamed or
    // removed carries its assets). Everything else (temporary files, logs, the registry itself) is ignored.
    bool Relevant(const std::string& relative)
    {
        if(relative.empty())
        {
            return false;
        }

        const fs::path path = fs::u8path(relative);

        if(IsReservedAssetFolder(path) || ProjectAssetRegistry::PathsEqual(path, "Assets.registry.json"))
        {
            return false;
        }

        return AssetMeta::IsMetaFile(path) || AssetMeta::TypeForFile(path).has_value() || !path.has_extension();
    }

    std::wstring Lower(std::wstring text)
    {
        CharLowerBuffW(text.data(), static_cast<DWORD>(text.size()));
        return text;
    }
}

ProjectAssetWatcher::~ProjectAssetWatcher()
{
    Stop();
}

void ProjectAssetWatcher::Start(ProjectFileWatcher& watcher, const ProjectPaths& paths)
{
    Stop();
    m_watcher = &watcher;
    m_paths = std::make_unique<ProjectPaths>(paths.GetRoot());
    m_stop = false;
    m_thread = std::thread([this]
    {
        WorkerLoop();
    });
    m_subscription = watcher.Subscribe([this](std::span<const ProjectFileWatcher::Change> changes)
    {
        OnChanges(changes);
    }, std::chrono::milliseconds(1000));
}

void ProjectAssetWatcher::Stop() noexcept
{
    if(m_watcher && m_subscription != 0)
    {
        m_watcher->Unsubscribe(m_subscription);
    }

    m_watcher = nullptr;
    m_subscription = 0;

    {
        const std::scoped_lock lock(m_mutex);
        m_stop = true;
    }

    m_wake.notify_all();

    if(m_thread.joinable())
    {
        m_thread.join();
    }

    m_job.reset();
    m_result.reset();
    m_retired.reset();
    m_pending = false;
    m_running = false;
    m_forceSave = false;
    m_listingChanged = false;
    m_renames.clear();
    m_fresh.clear();
    m_pendingSince = {};
}

void ProjectAssetWatcher::OnChanges(std::span<const ProjectFileWatcher::Change> changes)
{
    for(const auto& change : changes)
    {
        if(change.kind != ProjectFileWatcher::ChangeKind::Modified)
        {
            m_listingChanged = true;
        }

        if(change.kind == ProjectFileWatcher::ChangeKind::Rescan)
        {
            m_pending = true;
            continue;
        }

        const bool relevant = Relevant(change.relativePath) || Relevant(change.oldRelativePath);

        if(!relevant)
        {
            continue;
        }

        m_pending = true;

        if(change.kind == ProjectFileWatcher::ChangeKind::Renamed && !change.oldRelativePath.empty() &&
            !change.relativePath.empty())
        {
            m_renames.push_back({fs::u8path(change.oldRelativePath), fs::u8path(change.relativePath)});
        }
    }
}

std::optional<ProjectAssetWatcher::Applied> ProjectAssetWatcher::Update(ProjectAssetRegistry& registry)
{
    if(!m_watcher)
    {
        return std::nullopt;
    }

    std::optional<Applied> applied;
    std::optional<Result> result;

    {
        const std::scoped_lock lock(m_mutex);
        result = std::exchange(m_result, std::nullopt);
    }

    if(result)
    {
        m_running = false;

        if(result->ok && result->report.changed && registry.GetRevision() == result->baseRevision)
        {
            // The only main-thread work of a run: swap the finished registry in; the old one is destroyed on the worker.
            const LARGE_INTEGER start = Now();
            ProjectAssetRegistry retired = std::move(registry);
            registry = std::move(result->registry);
            const LARGE_INTEGER end = Now();

            {
                const std::scoped_lock lock(m_mutex);
                m_retired = std::move(retired);
            }

            m_wake.notify_all();
            applied = Applied{std::move(result->report), Milliseconds(start, end), result->snapshotMilliseconds};
        }
        else if(result->ok && result->report.changed)
        {
            // The registry changed meanwhile (an Editor operation): run again from the live registry, and save that run's
            // registry even if it finds nothing new (the file now holds this discarded run).
            m_pending = true;
            m_forceSave = true;
        }
    }

    const auto now = std::chrono::steady_clock::now();

    if(m_pending && m_pendingSince == std::chrono::steady_clock::time_point{})
    {
        m_pendingSince = now;
    }

    const bool settled = !m_watcher->HasPendingChanges(m_subscription) || now - m_pendingSince >= MaxSettleWait;

    if(m_pending && !m_running && settled)
    {
        m_pendingSince = {};
        Job job;
        const LARGE_INTEGER start = Now();
        job.registry = registry;
        job.snapshotMilliseconds = Milliseconds(start, Now());
        job.baseRevision = registry.GetRevision();
        job.renames = std::move(m_renames);
        job.forceSave = std::exchange(m_forceSave, false);
        m_renames.clear();
        m_pending = false;
        m_running = true;

        {
            const std::scoped_lock lock(m_mutex);
            m_job = std::move(job);
        }

        m_wake.notify_all();
    }

    return applied;
}

void ProjectAssetWatcher::WorkerLoop()
{
    for(;;)
    {
        std::optional<Job> job;
        std::optional<ProjectAssetRegistry> retired;

        {
            std::unique_lock lock(m_mutex);
            m_wake.wait(lock, [this]
            {
                return m_stop || m_job.has_value() || m_retired.has_value();
            });

            if(m_stop)
            {
                return;
            }

            job = std::exchange(m_job, std::nullopt);
            retired = std::exchange(m_retired, std::nullopt);
        }

        retired.reset();

        if(!job)
        {
            continue;
        }

        Result result = Process(std::move(*job));

        {
            const std::scoped_lock lock(m_mutex);

            if(m_stop)
            {
                return;
            }

            m_result = std::move(result);
        }
    }
}

void ProjectAssetWatcher::ReclaimLateRename(ProjectAssetRegistry& registry, const AssetRecord& record,
    const fs::path& destination, ProjectAssetDiscovery::Report& report)
{
    const AssetRecord* occupant = registry.FindByPath(destination);

    if(!occupant || occupant->id == record.id || occupant->type != record.type)
    {
        return;
    }

    const auto fresh = m_fresh.find(occupant->id.ToString());

    if(fresh == m_fresh.end() || std::chrono::steady_clock::now() - fresh->second > FreshWindow)
    {
        return;
    }

    const fs::path root = m_paths->GetRoot();
    std::error_code error;

    if(fs::exists(root / record.relativePath, error))
    {
        return;
    }

    // The .meta at the destination is the one written for the just-made record: the old record's follows below.
    const AssetID freshID = occupant->id;
    const fs::path meta = AssetMeta::PathFor(root / destination);
    AssetMeta::Identity identity;

    if(AssetMeta::Read(root / destination, identity) == AssetMeta::ReadStatus::Read && identity.guid == freshID)
    {
        fs::remove(meta, error);
    }

    registry.Unregister(freshID);
    m_fresh.erase(fresh);
    const auto text = [](const fs::path& path)
    {
        const auto utf8 = path.generic_u8string();
        return std::string(utf8.begin(), utf8.end());
    };
    report.lines.push_back("Followed the rename " + text(record.relativePath) + " -> " + text(destination) +
        " after the new file was seen first: " + record.id.ToReference() + " keeps the file, " + freshID.ToReference() +
        " (registered moments ago) is removed.");
}

ProjectAssetWatcher::Result ProjectAssetWatcher::Process(Job job)
{
    Result result;
    result.baseRevision = job.baseRevision;
    result.snapshotMilliseconds = job.snapshotMilliseconds;
    const fs::path root = m_paths->GetRoot();
    bool renamed = false;
    // Compute starts a fresh report: what the renames did is added to it afterwards.
    ProjectAssetDiscovery::Report renames;

    // Renames first: the record, its .meta (when only the file was renamed) and its remembered digest follow without a rehash.
    for(const auto& rename : job.renames)
    {
        const std::wstring prefix = Lower(rename.from.generic_wstring()) + L"/";
        std::vector<std::pair<AssetID, fs::path>> moves;

        for(const auto& record : job.registry.GetRecords())
        {
            const std::wstring path = Lower(record.relativePath.generic_wstring());

            if(ProjectAssetRegistry::PathsEqual(record.relativePath, rename.from))
            {
                moves.emplace_back(record.id, rename.to);
            }
            else if(path.starts_with(prefix))
            {
                // A renamed folder: every record inside follows.
                const fs::path inside = rename.to / record.relativePath.lexically_relative(rename.from);
                moves.emplace_back(record.id, fs::path(inside.generic_wstring()));
            }
        }

        for(const auto& [id, destination] : moves)
        {
            const AssetRecord* record = job.registry.Find(id);
            const fs::path previous = record->relativePath;
            ReclaimLateRename(job.registry, *record, destination, renames);

            if(!job.registry.UpdatePath(id, destination))
            {
                continue;
            }

            renamed = true;
            ++renames.moved;
            const fs::path oldMeta = AssetMeta::PathFor(root / previous);
            const fs::path newMeta = AssetMeta::PathFor(root / destination);
            std::error_code error;

            if(fs::exists(oldMeta, error) && !fs::exists(newMeta, error))
            {
                MoveFileExW(oldMeta.c_str(), newMeta.c_str(), 0);
            }

            const std::string digest = ContentDigestCache::FindLatest(root / previous);

            if(!digest.empty())
            {
                try
                {
                    ContentDigestCache::Store(root / destination, ContentDigestCache::Inspect(root / destination), digest);
                }
                catch(const std::exception&)
                {
                }
            }
        }
    }

    const auto files = ProjectAssetDiscovery::WalkProject(root);

    if(!ProjectAssetDiscovery::Compute(*m_paths, files, job.registry, result.report, result.error))
    {
        return result;
    }

    const auto now = std::chrono::steady_clock::now();
    std::erase_if(m_fresh, [now](const auto& entry)
    {
        return now - entry.second > FreshWindow;
    });

    for(const auto& id : result.report.registeredIDs)
    {
        m_fresh[id.ToString()] = now;
    }

    result.report.changed = result.report.changed || renamed;
    result.report.moved += renames.moved;
    result.report.lines.insert(result.report.lines.begin(), renames.lines.begin(), renames.lines.end());
    result.ok = true;

    if(result.report.changed || job.forceSave)
    {
        // The .meta files are written already; the registry cache is saved here, off the main thread.
        AssetMeta::NoteRegistryLoaded(m_paths->GetAssetRegistryPath(), job.registry);

        if(!AssetRegistrySerializer::SaveToFile(job.registry, m_paths->GetAssetRegistryPath(), &result.error))
        {
            result.report.lines.push_back("Cannot save the asset registry: " + result.error);
        }
    }

    result.registry = std::move(job.registry);
    return result;
}
