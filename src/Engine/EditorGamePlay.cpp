#include "Engine/Engine.h"
#include "DemoContent/FileBackedDemoScene.h"
#include "assets/ProjectScriptAssets.h"
#include "Core/Log.h"
#include "assets/ContentDigestCache.h"
#include "assets/AssetMeta.h"
#include "assets/ProjectAssetDiscovery.h"
#include "assets/AssetRegistrySerializer.h"
#include "Debug/TransitionTiming.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <ctime>
#include <fstream>

std::size_t Engine::PlaySlotReserve(const FileSceneRuntime& runtime)
{
    constexpr std::size_t mostStandIns = 256;
    // Row 0 is the World itself.
    const std::size_t levels = (std::max)(runtime.GetLevelTable().Size(), std::size_t{1}) - 1;
    return GameRuntime::RuntimeSlotReserve + (std::min)(levels, mostStandIns);
}

bool Engine::IsEditorGameOwningSimulation() const noexcept
{
    // A Stop whose presentation cleanup is still retrying keeps the simulation in Game Play's name.
    return m_gameRuntime.IsActive() ||
        (m_gameStopping && m_physicsSimulation.GetState() != PhysicsSimulationController::State::Inactive);
}

bool Engine::IsEditorScenePlayable() const
{
    // ECS phase 9 (Josh's decision, 2026-11-28): Play waits only for the scene's meshes to finish streaming. Publications during
    // Play keep the session (9c-1), so textures keep sharpening and a pending environment publishes during Play, as in edit
    // mode.
    const bool meshesSettled = !m_automaticMeshResidency.enabled || m_automaticMeshResidency.settled;
    // ECS phase 9 (9e-7): nor while a Local Level is committing in batches.
    const auto* scene = dynamic_cast<const FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
    const bool levelCommitting = scene && scene->m_runtime && scene->m_runtime->IsLevelStreaming();
    return meshesSettled && !levelCommitting && !m_residencyRequestSelection && !m_meshResidencyPublication.HasCandidate();
}

bool Engine::IsEditorSceneStreamingSettled() const
{
    // Everything resident: meshes, textures and the environment (harnesses wait for this; the Play gate is
    // IsEditorScenePlayable).
    const auto* scene = dynamic_cast<const FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
    const bool meshesSettled = !m_automaticMeshResidency.enabled || m_automaticMeshResidency.settled;
    // S0.5: the scene's environment is part of its residency.
    return meshesSettled && !m_residencyRequestSelection && !m_meshResidencyPublication.HasCandidate() &&
        (!scene || scene->IsTextureStreamingSettled()) && !m_renderer.IsEnvironmentPreparationPending();
}

namespace
{
    std::string DiscoveryCounts(const ProjectAssetDiscovery::Report& report)
    {
        return std::to_string(report.registered) + " registered, " + std::to_string(report.moved) + " moved, " +
            std::to_string(report.reconnected) + " reconnected, " + std::to_string(report.relinked) + " relinked, " +
            std::to_string(report.newlyMissing) + " newly missing (" + std::to_string(report.missing) + " missing), " +
            std::to_string(report.duplicates) + " duplicate copies; " + std::to_string(report.metaWritten) + " .meta written, " +
            std::to_string(report.metaRepaired) + " repaired";
    }

    void LogDiscoveryLines(const ProjectAssetDiscovery::Report& report)
    {
        for(const auto& line : report.lines)
        {
            Log::Info("  " + line);
        }
    }

    // A migration's record: every .meta file written, one per line, so it can be undone (delete them, restore the registry).
    void WriteMetaList(const std::filesystem::path& root, const ProjectAssetDiscovery::Report& report)
    {
        if(report.writtenMeta.empty())
        {
            return;
        }

        const std::time_t now = std::time(nullptr);
        std::tm local{};
        localtime_s(&local, &now);
        char stamp[32]{};
        std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &local);
        const auto directory = root / "Cache" / "AssetMeta";
        std::error_code error;
        std::filesystem::create_directories(directory, error);
        const auto listPath = directory / (std::string("written-") + stamp + ".txt");
        std::ofstream list(listPath, std::ios::binary | std::ios::app);

        const auto writeLine = [&list](const std::string& prefix, const std::filesystem::path& path)
        {
            const auto text = path.generic_u8string();
            list.write(prefix.data(), static_cast<std::streamsize>(prefix.size()));
            list.write(reinterpret_cast<const char*>(text.data()), static_cast<std::streamsize>(text.size()));
            list.write("\r\n", 2);
        };

        for(const auto& path : report.writtenMeta)
        {
            writeLine("wrote ", path);
        }

        // Undo for these: copy the original back from Cache/AssetMeta/before-meta (deleting it would lose texture settings).
        for(const auto& path : report.backedUpMeta)
        {
            writeLine("rewrote existing (original in " + std::string(ProjectAssetDiscovery::BeforeMetaDirectory) + "/) ", path);
        }

        if(list)
        {
            Log::Info("Asset discovery wrote " + std::to_string(report.writtenMeta.size()) + " .meta files; list: " +
                listPath.generic_string());
        }
    }
}

void Engine::DiscoverProjectAssets(const ProjectPaths& paths, std::optional<std::vector<std::filesystem::path>> files)
{
    const auto start = std::chrono::steady_clock::now();
    const auto root = paths.GetRoot();
    ProjectAssetDiscovery::Report report;
    std::string error;
    bool discovered = false;

    {
        const TransitionTiming::Scope timing("Asset discovery (.meta files)", 0.0, TransitionTiming::Startup);

        if(!files)
        {
            files = ProjectAssetDiscovery::WalkProject(root);
        }

        // The registry as it was before .meta files existed, kept once, so the migration can be undone.
        const auto registryBackup = root / "Cache" / "AssetMeta" / "Assets.registry.before-meta.json";
        std::error_code backupError;

        if(!std::filesystem::exists(registryBackup, backupError) &&
            std::filesystem::exists(paths.GetAssetRegistryPath(), backupError))
        {
            std::filesystem::create_directories(registryBackup.parent_path(), backupError);
            std::filesystem::copy_file(paths.GetAssetRegistryPath(), registryBackup, backupError);
        }

        discovered = ProjectAssetDiscovery::Run(paths, *files, m_projectAssetRegistry, report, error);
    }

    const double milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();

    if(!discovered)
    {
        Log::Warning("Asset discovery skipped; registry retained: " + error);
        return;
    }

    char duration[32]{};
    std::snprintf(duration, sizeof(duration), "%.1f", milliseconds);
    Log::Info("Asset discovery (" + std::to_string(report.scannedFiles) + " files, " + std::to_string(report.assetFiles) +
        " assets, " + duration + " ms): " + DiscoveryCounts(report) + ".");
    LogDiscoveryLines(report);
    WriteMetaList(root, report);
}

void Engine::UpdateProjectFileWatcher()
{
    if(!HasActiveProject())
    {
        return;
    }

    const auto& root = GetActiveProject().GetPaths().GetRoot();

    if(!m_projectFileWatcher.IsWatching(root) && !m_projectFileWatcher.HasFailed(root))
    {
        std::string error;

        if(m_projectFileWatcher.Start(root, error))
        {
            // Changes now arrive as they happen: displayed thumbnails need no periodic revalidation (a slow backstop only).
            m_renderer.SetSavedMaterialThumbnailValidationInterval(std::chrono::minutes(10));
        }
        else
        {
            Log::Warning("Project file watcher cannot watch the project folder (" + error +
                "); thumbnails fall back to a 30 s check of visible tiles.");
            m_renderer.SetSavedMaterialThumbnailValidationInterval(std::chrono::seconds(30));
        }

        if(m_projectFileWatcher.IsWatching(root))
        {
            // The Engine's own .meta writes (services, discovery) are not reported back as changes.
            AssetMeta::SetWriteObserver([this](const std::filesystem::path& path)
            {
                m_projectFileWatcher.Suppress(path);
            });
            m_projectAssetWatcher.Start(m_projectFileWatcher, GetActiveProject().GetPaths());
        }

        if(m_thumbnailWatch == 0)
        {
            m_thumbnailWatch = m_projectFileWatcher.Subscribe([this](std::span<const ProjectFileWatcher::Change> changes)
            {
                // A changed file's persisted digest is dropped (it is re-hashed on next use) and every displayed material
                // thumbnail revalidates (stat-only on the worker: unaffected materials keep their images). A renamed or moved
                // file keeps its content, size and last-write time: its digest follows it (Asset Browser and Explorer
                // renames alike). The entry stays keyed by its stat, so a file also written since is hashed again anyway.
                for(const auto& change : changes)
                {
                    if(change.kind == ProjectFileWatcher::ChangeKind::Renamed && !change.oldPath.empty())
                    {
                        ContentDigestCache::Move(change.oldPath, change.path);
                        continue;
                    }

                    for(const auto* path : {&change.path, &change.oldPath})
                    {
                        if(!path->empty())
                        {
                            ContentDigestCache::Invalidate(*path);
                        }
                    }
                }

                m_renderer.RevalidateSavedMaterialThumbnails();
            });
        }
    }

    // Registration changes (texture assignments, renames) change thumbnail fingerprints without touching a material file.
    if(m_projectAssetRegistry.GetRevision() != m_thumbnailRegistryRevision)
    {
        m_thumbnailRegistryRevision = m_projectAssetRegistry.GetRevision();
        m_renderer.RevalidateSavedMaterialThumbnails();
    }

    m_projectFileWatcher.Dispatch();

    if(m_projectAssetWatcher.TakeListingChange())
    {
        m_editor.InvalidateAssetBrowserListings();
    }

    if(const auto applied = m_projectAssetWatcher.Update(m_projectAssetRegistry))
    {
        char timing[96]{};
        std::snprintf(timing, sizeof(timing), "apply %.3f ms, snapshot %.3f ms", applied->applyMilliseconds,
            applied->snapshotMilliseconds);
        Log::Info("Asset watcher: " + DiscoveryCounts(applied->report) + " (" + timing + ").");
        LogDiscoveryLines(applied->report);
        WriteMetaList(GetActiveProject().GetPaths().GetRoot(), applied->report);
        m_editor.InvalidateAssetBrowserListings();
    }
}

void Engine::ProcessScriptHotReload(FileSceneRuntime* runtime)
{
    const bool manual = m_editor.TakeScriptReloadRequest();
    bool everything = manual;
    std::vector<std::string> changes;

    if(HasActiveProject())
    {
        const auto& root = GetActiveProject().GetPaths().GetRoot();

        if(!m_scriptWatcherFailed && !m_scriptWatcher.IsWatching(root))
        {
            std::string error;

            // Editors save in several writes; a file reloads once it has been quiet for 200 ms.
            if(!m_scriptWatcher.Start(m_projectFileWatcher, root, std::chrono::milliseconds(200), error))
            {
                m_scriptWatcherFailed = true;
                Log::Warning("Script hot reload cannot watch the project's scripts (" + error +
                    "); use Reload Scripts (Ctrl+R) after saving.");
            }
        }

        bool overflow = false;
        changes = m_scriptWatcher.TakeSettledChanges(overflow);
        everything = everything || overflow;
    }

    if(!everything && changes.empty())
    {
        return;
    }

    m_editor.NotifyScriptSourcesChanged();

    if(!runtime || !m_gameRuntime.IsActive())
    {
        return;
    }

    if(everything)
    {
        changes.clear();
    }

    // Reload Scripts always reloads; a saved change follows the Editor preference.
    switch(manual ? ScriptChangesWhilePlaying::ReloadAndContinue : m_editor.GetScriptChangesWhilePlaying())
    {
    case ScriptChangesWhilePlaying::ApplyAfterStop:
        m_gameMessage = "Script changes saved; they apply at the next Play (or press Reload Scripts).";
        Log::Info(m_gameMessage);
        return;
    case ScriptChangesWhilePlaying::StopPlaying:
        m_gameMessage = "Script changes saved; Game Play stopped.";
        Log::Info(m_gameMessage);
        m_gameStopping = !m_gameRuntime.Stop(*runtime, m_renderer);
        return;
    default:
        break;
    }

    const auto outcome = m_gameRuntime.ReloadScripts(*runtime, changes);

    // The Play message shows the first failure, else the first reload line; the log has every line.
    const auto& lines = outcome.failures.empty() ? outcome.messages : outcome.failures;

    if(lines.empty())
    {
        if(manual)
        {
            m_gameMessage = "Scripts unchanged; nothing to reload.";
        }

        return;
    }

    const std::size_t more = outcome.messages.size() + outcome.failures.size() - 1;
    m_gameMessage = lines.front() + (more ? " (+" + std::to_string(more) + " more in the log)" : "");
}

void Engine::RefreshEditorGameStatus(bool compatibleScene)
{
    if(m_physicsSimulation.GetState() == PhysicsSimulationController::State::Inactive)
    {
        m_gameStopping = false;
    }

    const auto state = m_gameRuntime.IsActive() ? Editor::GameState::Playing :
        IsEditorGameOwningSimulation() ? Editor::GameState::Stopping : Editor::GameState::Editing;
    m_editor.SetGameStatus(state, compatibleScene && CanStartEditorPhysics() && IsEditorScenePlayable(),
        m_gameMessage);
}

bool Engine::StartEditorGame(FileSceneRuntime& runtime, std::uint32_t viewWidth, std::uint32_t viewHeight, std::string& error)
{
    // M8.3: a probe generation or bake must have stopped before gameplay simulation touches Steam Audio. The Editor sees the
    // cancelled job on its next poll and reports it; nothing it produced is published into a playing scene.
    const auto waited = m_audio.StopAcousticJob();
    const double waitedMs = std::chrono::duration<double, std::milli>(waited).count();

    if(waitedMs >= 1.0)
    {
        Log::Info("Play: waited " + std::to_string(waitedMs) + " ms for the acoustic job to stop.");
    }

    // Editor Play compiles scripts from the project's saved source files.
    const auto scripts = [this](Scripting::ScriptHost& host, const AssetID& asset, Scripting::ModuleID& module)
    {
        return ProjectScriptAssets::Build(host, GetActiveProject().GetPaths(), m_projectAssetRegistry, asset, module);
    };

    // M4: the acoustic scene is built from the meshes the scene already holds, once, at Play.
    GameRuntime::AcousticAssets acousticAssets;
    acousticAssets.meshGeometry = [this](const Mesh& mesh) -> const ImportedMesh*
    {
        return m_demoSceneManager.GetActiveScene().GetMeshGeometry(mesh);
    };
    acousticAssets.material = [this](const std::string& reference, std::string* materialError)
    {
        return AcousticMaterials::Resolve(reference, &GetActiveProject().GetPaths(), &m_projectAssetRegistry, materialError);
    };
    acousticAssets.probeBatch = [this](const std::string& reference, std::string* probeError)
    {
        return ProbeBatchAssets::Resolve(reference, GetActiveProject().GetPaths(), m_projectAssetRegistry, probeError);
    };
    acousticAssets.bakedReflections = [this](const std::string& reference)
    {
        return BakedReflectionsAssets::Resolve(reference, GetActiveProject().GetPaths(), m_projectAssetRegistry);
    };
    acousticAssets.bakedPathing = [this](const std::string& reference)
    {
        return BakedPathingAssets::Resolve(reference, GetActiveProject().GetPaths(), m_projectAssetRegistry);
    };
    m_gameRuntime.SetAcousticAssets(std::move(acousticAssets));
    // Saved settings apply from each Play: bounces are an input to each simulation run, so no reload or rebuild is needed. Without an
    // open project the audio keeps its default.
    if(HasActiveProject())
    {
        m_audio.SetSteamAudioReflectionBounces(static_cast<int>(GetActiveProject().GetProjectSettings().settings.audio.steamAudioReflectionBounces));
    }

    auto* world = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
    world = world && world->GetCompositeWorld() ? world : nullptr;

    if(world)
    {
        std::set<std::uint32_t> levels;

        for(std::uint32_t row = 1; row <= world->GetCompositeWorld()->levels.size(); ++row)
        {
            levels.insert(row);
        }

        m_gameRuntime.SetInitiallyDisabledLevels(std::move(levels));
    }

    ConnectCollisionMeshes(runtime);

    BeginGameSession(runtime);

    if(!m_gameRuntime.Start(runtime, m_renderer, true, viewWidth, viewHeight, error, scripts))
    {
        return false;
    }

    m_gameStopping = false;
    m_gameMessage = m_gameRuntime.GetScriptFault();
    Log::Info("Game Play started.");
    FinishGameStart(runtime, world);
    return true;
}

void Engine::FinishGameStart(FileSceneRuntime& runtime, FileBackedDemoScene* world)
{
    if(auto* owner = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene()))
    {
        // What a saved game had spawned into the World itself; levels bring theirs with them.
        while(m_gameRuntime.RestoreLevelSpawns(runtime, m_renderer, &owner->m_assets, 0))
        {
        }
    }

    if(world)
    {
        BeginWorldPlay(*world);
    }
}

void Engine::ProcessEditorGamePlay(FileSceneRuntime* runtime, double elapsedSeconds, bool compatibleScene,
    std::uint32_t viewWidth, std::uint32_t viewHeight)
{
    // Between frames: no script code runs here, so modules can be rebuilt.
    UpdateProjectFileWatcher();
    ProcessScriptHotReload(runtime);
    auto request = m_editor.TakeGameRequest();
    const bool deferredPlay = !request && m_playAfterSlotGrowth && !m_gameRuntime.IsActive();

    if(deferredPlay)
    {
        request = Editor::GameRequest::Play;
    }

    m_playAfterSlotGrowth = false;

    // Losing the runtime owner is handled by the shared simulation path, which shuts down safely.
    if(!runtime)
    {
        UpdateGameCursor(std::nullopt, false);
        RefreshEditorGameStatus(false);
        return;
    }

    if(m_gameSaves.IsRestarting() && (request == Editor::GameRequest::Stop || m_pendingEditorSceneOperation ||
        m_demoSceneManager.HasPendingSceneChange() || m_window.ShouldClose()))
    {
        CancelGameRestart();
    }

    if(std::string loadError; !AdvanceGameSaves(*runtime,
        [&](std::string& startError) { return StartEditorGame(*runtime, viewWidth, viewHeight, startError); }, loadError))
    {
        m_gameMessage = "Game Play stopped: " + loadError;
    }

    if(m_gameSaves.IsRestarting())
    {
        RefreshEditorGameStatus(compatibleScene);
        return;
    }

    // The Editor's sky is the scene's again, not the loaded game's.
    if(m_weatherLoaded && !m_gameRuntime.IsActive())
    {
        m_weatherLoaded = false;
        m_weather.Update(nullptr, {}, 0.0, 0.0);
    }

    if(m_gameRuntime.IsActive())
    {
        const bool leavingScene = m_pendingEditorSceneOperation.has_value() || m_demoSceneManager.HasPendingSceneChange();
        std::string error;

        if(request == Editor::GameRequest::Stop || leavingScene || m_window.ShouldClose())
        {
            if(request == Editor::GameRequest::Stop)
            {
                m_gameMessage.clear();
            }

            // A pending presentation clear is retried by ProcessEditorPhysicsSimulation.
            m_gameStopping = !m_gameRuntime.Stop(*runtime, m_renderer);

            if(!m_gameRuntime.GetScriptFault().empty())
            {
                m_gameMessage = m_gameRuntime.GetScriptFault();
            }
        }
        else
        {
            // The cursor lock covers only the game view image; ImGui coordinates are client pixels.
            std::optional<WindowsWindow::CursorRectangle> area;

            if(const auto image = m_editor.GetGameplayCursorArea())
            {
                area = WindowsWindow::CursorRectangle{static_cast<int>(std::ceil(image->position.x)),
                    static_cast<int>(std::ceil(image->position.y)),
                    static_cast<int>(std::floor(image->position.x + image->size.x)),
                    static_cast<int>(std::floor(image->position.y + image->size.y))};
            }

            const bool captured = UpdateGameCursor(area, m_editor.WasGameViewClicked());
            // A released lock suppresses gameplay input until the game view is clicked again.
            const bool suppressed = m_gameRuntime.WantsCursorLock() && !captured;

            if(captured)
            {
                Editor::HideGameplayCursor();
            }

            // Verification determinism (ENGINE_VERIFICATION_NO_OS_INPUT=1): scripted Play runs never read the machine's live
            // mouse and keyboard, which would make a fixed-clock run depend on whoever uses the PC meanwhile.
#if defined(ENGINE_HAS_VERIFICATION)
            static const bool noOsInput = std::getenv("ENGINE_VERIFICATION_NO_OS_INPUT") != nullptr;
#else
            constexpr bool noOsInput = false;
#endif

            // The game waits behind the loading screen until the levels around its start are there, and until what its first step
            // can touch has its collision.
            const bool preparing = PrepareCollisions(*runtime);

            if(preparing || m_levelScripts.IsHoldingStart() || IsLoadedWeatherPending())
            {
            }
            else if(!m_gameRuntime.Update(*runtime, m_renderer,
                {elapsedSeconds, area && !suppressed && !noOsInput ? &m_input : nullptr, captured,
                    &static_cast<FileBackedDemoScene&>(m_demoSceneManager.GetActiveScene()).m_assets}, error))
            {
                m_gameMessage = "Game Play stopped: " + error;
                Log::Warning(m_gameMessage);
                m_gameStopping = !m_gameRuntime.Stop(*runtime, m_renderer);
            }
        }
    }
    else if(request == Editor::GameRequest::Play)
    {
        m_gameMessage.clear();
        std::string error;

        bool streamingSettled = IsEditorScenePlayable();
#if defined(ENGINE_HAS_VERIFICATION)
        streamingSettled = streamingSettled || m_playBeforeStreamingSettledForTesting;
#endif

        if(!compatibleScene || !CanStartEditorPhysics() || !streamingSettled)
        {
            m_gameMessage = !compatibleScene ? "Game Play requires an editable scene or World." :
                !CanStartEditorPhysics() ? "Finish the current editor operation before playing." :
                "Wait for the scene's meshes to finish streaming before playing.";
            // 8j: a Play deferred by the slot growth waits for the scene to settle again.
            m_playAfterSlotGrowth = deferredPlay && compatibleScene && CanStartEditorPhysics();
        }
        else if(runtime->RuntimeSlotCapacity(m_renderer) < PlaySlotReserve(*runtime) && [&]
            {
                // 8j: free render slots for slot-holding spawns first (slots never grow during Play); Play starts on a later
                // frame, once the scene has settled again. When the scene cannot grow, Play starts now without them.
                std::string slotError;
                const std::uint64_t structureBefore = runtime->GetScene().GetStructureRevision();

                if(runtime->ReserveRuntimeSlots(m_renderer, PlaySlotReserve(*runtime), slotError))
                {
                    AdoptSlotGrowth(runtime->GetScene(), structureBefore);

                    // Free slots are no edit: the undo history outlives Play.
                    if(const auto* owner = dynamic_cast<const FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene()))
                    {
                        m_editor.AcceptSlotGrowth(*owner, structureBefore);
                    }

                    return true;
                }

                Log::Warning("Game Play starts without free render slots for spawned entities: " + slotError);
                return false;
            }())
        {
            m_playAfterSlotGrowth = true;
        }
        else
        {
            if(!StartEditorGame(*runtime, viewWidth, viewHeight, error))
            {
                m_gameMessage = "Cannot play: " + error;
                Log::Warning(m_gameMessage);
            }
        }
        // As in the packaged runtime, the first elapsed interval is the next frame's.
    }

    // Stop, a failed frame or a replaced scene leaves no confined or hidden cursor behind.
    if(!m_gameRuntime.IsActive())
    {
        UpdateGameCursor(std::nullopt, false);
    }

    RefreshEditorGameStatus(compatibleScene);
}
