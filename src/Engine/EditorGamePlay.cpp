#include "Engine/Engine.h"
#include "DemoContent/FileBackedDemoScene.h"
#include "assets/ProjectScriptAssets.h"
#include "Core/Log.h"

#include <chrono>
#include <cmath>
#include <cstdlib>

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

            if(!m_scriptWatcher.Start(root, error))
            {
                m_scriptWatcherFailed = true;
                Log::Warning("Script hot reload cannot watch Content/Scripts (" + error +
                    "); use Reload Scripts (Ctrl+R) after saving.");
            }
        }

        bool overflow = false;
        // Editors save in several writes; a file reloads once it has been quiet for 200 ms.
        changes = m_scriptWatcher.TakeSettledChanges(std::chrono::milliseconds(200), overflow);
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

void Engine::ProcessEditorGamePlay(FileSceneRuntime* runtime, double elapsedSeconds, bool compatibleScene,
    std::uint32_t viewWidth, std::uint32_t viewHeight)
{
    // Between frames: no script code runs here, so modules can be rebuilt.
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

            if(!m_gameRuntime.Update(*runtime, m_renderer,
                {elapsedSeconds, area && !suppressed && !noOsInput ? &m_input : nullptr, captured}, error))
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
            m_gameMessage = !compatibleScene ? "Game Play requires an editable file-backed scene; a World preview cannot be played yet." :
                !CanStartEditorPhysics() ? "Finish the current editor operation before playing." :
                "Wait for the scene's meshes to finish streaming before playing.";
            // 8j: a Play deferred by the slot growth waits for the scene to settle again.
            m_playAfterSlotGrowth = deferredPlay && compatibleScene && CanStartEditorPhysics();
        }
        else if(runtime->RuntimeSlotCapacity(m_renderer) < GameRuntime::RuntimeSlotReserve && [&]
            {
                // 8j: free render slots for slot-holding spawns first (slots never grow during Play); Play starts on a later
                // frame, once the scene has settled again. When the scene cannot grow, Play starts now without them.
                std::string slotError;

                if(runtime->ReserveRuntimeSlots(m_renderer, GameRuntime::RuntimeSlotReserve, slotError))
                {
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
            // Saved settings apply from each Play: bounces are an input to each simulation run, so no reload or rebuild is needed.
            m_audio.SetSteamAudioReflectionBounces(static_cast<int>(GetActiveProject().GetProjectSettings().settings.audio.steamAudioReflectionBounces));

            if(!m_gameRuntime.Start(*runtime, m_renderer, true, viewWidth, viewHeight, error, scripts))
            {
                m_gameMessage = "Cannot play: " + error;
                Log::Warning(m_gameMessage);
            }
            else
            {
                m_gameStopping = false;
                m_gameMessage = m_gameRuntime.GetScriptFault();
                Log::Info("Game Play started.");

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
