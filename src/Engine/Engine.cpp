#include "Renderer/RayTracing/RayClusters.h"
#include "Scene/SceneSwitchTiming.h"
#include "Debug/StreamingTelemetry.h"
#include "Debug/MeshLoadTiming.h"
#include "Debug/MemoryRegistry.h"
#include "assets/ProjectCompositeWorld.h"
#include "assets/ContentDigestCache.h"
#if defined(ENGINE_HAS_S0_RELEASE_DRIVER)
#include <dxgi1_4.h>
#include <malloc.h>
#include <psapi.h>
#include <wrl/client.h>
#include "Renderer/FrameLighting.h"
#include "Renderer/MemoryBudget.h"
#include "Renderer/ImageLoader.h"
#include "Renderer/TextureMemoryAllocator.h"
#include "Scene/CloudPresets.h"
#include <sstream>
// H0 load-hitch stack sampler (local only; inert unless ENGINE_HITCH_SAMPLER_MS is set).
#include "Engine/tests/HitchSampler.h"
#include "Engine/tests/StackSampler.h"
#include "Engine/tests/EcsRegistryDigest.h"
#endif
#if defined(ENGINE_HAS_S0_RELEASE_DRIVER)
// S-17 measurement driver (local only): the packaged Main Camera's sideways offset in metres (S17PackagedDriver.inl).
static float g_s17CameraStrafe = 0.0f;
// S-17 step 4 views: yaw / pitch (radians, about the camera's own axes) and a view-space offset (right, up, forward metres).
static float g_s17ViewYaw = 0.0f;
static float g_s17ViewPitch = 0.0f;
static float g_s17ViewOffset[3] = {0.0f, 0.0f, 0.0f};
#endif
#include "Engine/Engine.h"
#include "Engine/FrameOrder.h"
#include "Debug/MemoryMonitor.h"
#include "Ecs/EcsMemory.h"
#include "Debug/TransitionTiming.h"
#include "assets/ProjectScriptAssets.h"
#include "assets/DecalMaterialAsset.h"
#include "assets/ProjectAudioBankAssets.h"
#include "Engine/PackagedAudioBanks.h"
#include "assets/ProjectMeshImportService.h"
#include "Engine/PackagedBootstrap.h"
#include "assets/ArchiveCookedMeshProvider.h"
#include "Engine/PackagedOpacityMicromaps.h"
#include "Engine/VoxelArchiveStore.h"
#include "Scene/MovingSolidParticipants.h"
#include "Engine/VoxelProjectStore.h"
#include "Engine/PackagedRenderingSettings.h"
#include "Engine/PackagedWeather.h"
#include "Engine/RenderingConfigurationResolver.h"
#include "Renderer/MaterialTables/MaterialTableFile.h"
#include "Platform/Windows/EditorDistributionPaths.h"
#include "assets/CookedScene.h"
#include "assets/BakedReflectionsAsset.h"
#include "assets/BakedPathingAsset.h"
#include "assets/CookedEnvironment.h"

#include "Core/Log.h"
#include "Core/Assert.h"
#include "Core/Time.h"

#include "Debug/CpuFrameTiming.h"

#include "Scene/Scene.h"
#include "Scene/SceneFileCreation.h"
#include "Scene/SceneDocumentCache.h"
#include "Scene/SceneSerializer.h"
#include "Scene/SceneEnvironmentResolution.h"
#include "Project/ProjectCreation.h"

#include "Project/ProjectLocator.h"
#include "Project/ProjectPaths.h"
#include "assets/ProjectMaterialAssetService.h"
#include "assets/MaterialAssetSerializer.h"

#include "DemoContent/FileBackedDemoScene.h"

#include "assets/AssetRegistrySerializer.h"
#include "assets/AssetReconciliationTransaction.h"
#include "assets/ProjectAssetReconciliation.h"
#include "assets/ProjectAssetDiscovery.h"
#include "assets/AssetMeta.h"
#include "assets/ProjectSceneAssets.h"
#include "assets/ProjectSceneMigration.h"
#include "Platform/Windows/WindowsText.h"
#include "assets/ProjectAssetResolver.h"
#include "assets/ModelImporter.h"
#include "Scene/MaterialParameterPropagation.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "Engine/AssetPreviewStage.h"

#include <filesystem>
#include <fstream>
#include <algorithm>
#include <ranges>
#include <array>
#include <system_error>
#include <cstdlib>
#include <chrono>
#include <ctime>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <string>

namespace
{
    // S0.0 diagnostics: ends the streaming telemetry frame when Engine::Frame returns.
    // F-08 HDR display output: the saved rendering.display settings as the renderer's request.
    Renderer::DisplayOutputRequest ToDisplayOutputRequest(const DisplayRenderingSettings& display)
    {
        Renderer::DisplayOutputRequest request;
        request.hdr = display.hdrOutput;
        request.autoBrightness = display.brightness == ProjectDisplayBrightness::Auto;
        request.paperWhiteNits = display.paperWhiteNits;
        request.peakNits = display.peakNits;
        // CS11: the gamut choice applies with Manual brightness; Auto reads the display.
        request.gamut = request.autoBrightness ? 0 : static_cast<int>(display.gamut);
        // Verification only: ENGINE_HDR_OUTPUT=1 at start requests HDR output without editing the project (GPU checks).
        static const bool forceHdr = [] { const char* value = std::getenv("ENGINE_HDR_OUTPUT"); return value && *value == '1'; }();
        request.hdr = request.hdr || forceHdr;
        return request;
    }

    struct StreamingFrameScope
    {
        StreamingTelemetry::Clock::time_point start = StreamingTelemetry::Clock::now();

        StreamingFrameScope() = default;
        StreamingFrameScope(const StreamingFrameScope&) = delete;
        StreamingFrameScope& operator=(const StreamingFrameScope&) = delete;

        ~StreamingFrameScope()
        {
            StreamingTelemetry::EndFrame(start);
        }
    };

    // Diagnostics: ENGINE_REFLEX_MODE=off|on|onBoost replaces the saved NVIDIA Reflex mode for this session, for an Off/On
    // comparison without editing ProjectSettings.json. Frame Generation's lock still applies over it.
    std::optional<ProjectReflexMode> GetReflexModeOverrideForTesting()
    {
        static const std::optional<ProjectReflexMode> requested = []() -> std::optional<ProjectReflexMode>
        {
            const char* value = std::getenv("ENGINE_REFLEX_MODE");

            if(!value)
            {
                return std::nullopt;
            }

            const std::string name(value);

            if(name == "off")
            {
                return ProjectReflexMode::Off;
            }

            if(name == "on")
            {
                return ProjectReflexMode::On;
            }

            if(name == "onBoost")
            {
                return ProjectReflexMode::OnBoost;
            }

            Log::Warning("ENGINE_REFLEX_MODE must be off, on or onBoost; ignoring '" + name + "'.");
            return std::nullopt;
        }();

        return requested;
    }

    std::string ProjectPathText(const std::filesystem::path& path)
    {
        const auto text = path.u8string();
        return {text.begin(), text.end()};
    }

    // Project-facing lighting mode names, as the Project Settings window shows them.
    const char* DescribeLightingMode(RendererLightingMode mode)
    {
        switch(mode)
        {
        case RendererLightingMode::PathTracedReference:
            return "Reference Path Tracer";
        case RendererLightingMode::PathTracedRasterPrimaryReSTIRPT:
            return "Path Tracing";
        case RendererLightingMode::Legacy:
        default:
            // D9 (Josh, 2026-12-11): the Legacy mode is shown as Ray Tracing.
            return "Ray Tracing";
        }
    }

    const char* DescribeDenoiser(PathTraceDenoiserMode denoiser)
    {
        switch(denoiser)
        {
        case PathTraceDenoiserMode::Engine:
            return "Engine";
        case PathTraceDenoiserMode::RayReconstruction:
            return "DLSS Ray Reconstruction";
        case PathTraceDenoiserMode::Off:
        default:
            return "Off";
        }
    }

    // PS.5E: requested versus effective DLSS. "on" only on frames DLSS reconstructed, with the preset and extents;
    // otherwise the reason the renderer holds (failure, backend availability, eligibility, or evaluation).
    void AppendPackagedDlssStatus(const Renderer& renderer, const RenderingConfiguration& configuration,
        std::string& report)
    {
        const auto requestedScale = static_cast<Renderer::RenderScale>(configuration.renderScaleIndex);
        const std::optional<DlssQualityPreset> requestedPreset = Renderer::GetDlssPreset(requestedScale);

        if(!configuration.dlssRequested || !requestedPreset)
        {
            return;
        }

        const Renderer::SceneResolution resolution = renderer.GetSceneResolution();

        if(renderer.IsDlssActiveLastFrame())
        {
            report += std::string(" | DLSS: on (") + DlssQualityPresetName(*requestedPreset) + ", " +
                std::to_string(resolution.renderWidth) + "x" + std::to_string(resolution.renderHeight) + " to " +
                std::to_string(resolution.outputWidth) + "x" + std::to_string(resolution.outputHeight) + ")";
            return;
        }

        // Ray Reconstruction replaces Super Resolution on its frames and upscales from the same render extent itself, so
        // the saved quality preset is in effect even though Super Resolution did not run.
        if(renderer.IsRayReconstructionActiveLastFrame())
        {
            report += std::string(" | DLSS: upscaled by Ray Reconstruction (") + DlssQualityPresetName(*requestedPreset) +
                ", " + std::to_string(resolution.renderWidth) + "x" + std::to_string(resolution.renderHeight) + " to " +
                std::to_string(resolution.outputWidth) + "x" + std::to_string(resolution.outputHeight) + ")";
            return;
        }

        const DlssStatus& backend = renderer.GetDlssStatus();
        std::string reason;

        // Without a denoiser DLSS is never eligible, and Build Game ships no runtime for it: that is the reason.
        if(configuration.denoiser == PathTraceDenoiserMode::Off)
        {
            reason = "DLSS needs a path-tracing denoiser";
        }
        else if(!renderer.GetDlssFailure().empty())
        {
            reason = renderer.GetDlssFailure();
        }
        else if(backend.availability != DlssAvailability::Available)
        {
            reason = std::string(DlssAvailabilityName(backend.availability)) + ": " + backend.detail;
        }
        else if(renderer.GetDlssInactiveReason()[0] != '\0')
        {
            reason = renderer.GetDlssInactiveReason();
        }
        else
        {
            reason = "waiting for an eligible frame";
        }

        report += std::string(" | DLSS: off (requested ") + DlssQualityPresetName(*requestedPreset) + "; " + reason +
            ")";
    }


    bool DrainSceneAndClearPresentation(
        Renderer& renderer,
        IDemoScene& activeDemo)
    {
        if (!renderer.DrainSceneGPU(activeDemo.GetScene()))
        {
            return false;
        }

        // The existing release/switch/shutdown boundary also invalidates temporary
        // presentation. Clearing only copies CPU values; it adds no GPU wait.
        if (activeDemo.GetScene().HasPhysicsPresentation())
        {
            auto* fileScene = dynamic_cast<FileBackedDemoScene*>(&activeDemo);
            std::string error;
            if (!fileScene || !fileScene->ClearPhysicsPresentation(renderer, error))
            {
                Log::Error("Cannot clear physics presentation before scene release: " + error);
                return false;
            }
        }

        return true;
    }
}

bool Engine::DrainAndResolveEditorScene(IDemoScene& scene)
{
    auto* fileScene = dynamic_cast<FileBackedDemoScene*>(&scene);
    if (PhysicsBlocksSceneEdits() && fileScene)
    {
        // Stop advancement before teardown. If cleanup is pending, the existing
        // checked teardown below explicitly invalidates copied presentation.
        StopEditorPhysicsSimulation(*fileScene->m_runtime);
    }
    if (!DrainSceneAndClearPresentation(m_renderer, scene))
    {
        return false;
    }
    if (PhysicsBlocksSceneEdits())
    {
        if (!fileScene || !StopEditorPhysicsSimulation(*fileScene->m_runtime))
        {
            return false;
        }
    }
    if(m_startup.mode != EngineStartup::Mode::PackagedRuntime)
    {
        RefreshEditorPhysicsStatus(false);
        RefreshEditorGameStatus(false);
    }
    return true;
}

bool Engine::RequestMaterialAssignment(
    const SceneObjectMetadata& selection, std::string reference, std::string& error)
{
    return QueueMaterialAssignment({selection, std::move(reference)}, error);
}

bool Engine::QueueMaterialAssignment(MaterialAssignmentRequest request, std::string& error)
{
    if (PhysicsBlocksSceneEdits())
    {
        error = "Stop physics before editing scene objects or bindings.";
        return false;
    }

    error.clear();
    const auto& selection = request.selection;

    if(m_state != EngineState::Running || m_pendingSceneObjectCreation || m_pendingSceneObjectRestoration ||
        m_pendingSceneObjectDeletion || m_pendingMaterialAssignment || m_pendingEditorSceneOperation ||
        m_demoSceneManager.HasPendingSceneChange() || m_editor.HasBlockingMaterialOperation() ||
        m_editor.HasPendingSceneHistoryOperation())
    {
        error = "Material assignment rejected: Engine is unavailable or an editor/scene operation is pending.";
        return false;
    }

    const auto* scene = dynamic_cast<const FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
    const auto current = scene ? scene->GetObjectMetadata(selection.objectID, &error) : std::nullopt;

    if(!current || current->runtimeIndex != selection.runtimeIndex || current->sceneID != selection.sceneID ||
       current->objectID != selection.objectID ||
       current->runtimeIdentity != selection.runtimeIdentity || current->structureRevision != selection.structureRevision)
    {
        error = "Material assignment requires a current file-backed scene-object selection.";
        return false;
    }

    if(request.slotID)
    {
        if(current->meshReference != selection.meshReference || current->materialReference != selection.materialReference ||
            current->materialSlotBindings != selection.materialSlotBindings)
        {
            error = "Material slot assignment rejected: the object's mesh or bindings changed.";
            return false;
        }

        const auto* mesh = scene->GetScene().GetSlots().GetMesh(current->runtimeIndex);

        if(!mesh || std::none_of(mesh->GetMetadata().materialSlots.begin(), mesh->GetMetadata().materialSlots.end(),
            [&](const auto& slot) { return slot.id == *request.slotID; }))
        {
            error = "Material slot assignment rejected: slot does not exist on the current mesh.";
            return false;
        }

        if(request.slotMaterial)
        {
            const auto* material = m_projectAssetRegistry.Find(*request.slotMaterial);
            const ProjectPaths& paths = GetActiveProject().GetPaths();

            if(!material || material->type != AssetType::Material ||
                ProjectAssetResolver::Resolve(paths, m_projectAssetRegistry, *request.slotMaterial).status != AssetAvailability::Available)
            {
                error = "Material slot assignment requires an available registered material AssetID.";
                return false;
            }
        }
    }

    m_pendingMaterialAssignment = std::move(request);
    return true;
}

bool Engine::RequestMaterialAssignment(RenderObjectID index, std::string reference, std::string& error)
{
    const auto* scene = dynamic_cast<const FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
    const auto selection = scene ? scene->GetObjectMetadata(index, &error) : std::nullopt;

    if(!selection)
    {
        error = "Material assignment requires a valid file-backed object.";
        return false;
    }

    return RequestMaterialAssignment(*selection, std::move(reference), error);
}

bool Engine::RequestMaterialSlotAssignment(std::string_view objectID, std::string slotID,
    std::optional<AssetID> materialID, std::string& error)
{
    const auto* scene = dynamic_cast<const FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
    const auto selection = scene ? scene->GetObjectMetadata(objectID, &error) : std::nullopt;

    if(!selection)
    {
        error = "Material slot assignment requires a persistent object ID in the active file-backed scene.";
        return false;
    }

    return RequestMaterialSlotAssignment(*selection, std::move(slotID), std::move(materialID), error);
}

bool Engine::RequestMaterialSlotAssignment(const SceneObjectMetadata& selection, std::string slotID,
    std::optional<AssetID> materialID, std::string& error)
{
    MaterialAssignmentRequest request{selection, materialID ? materialID->ToReference() : std::string{}};
    request.slotID = std::move(slotID);
    request.slotMaterial = std::move(materialID);
    return QueueMaterialAssignment(std::move(request), error);
}

bool Engine::ExecuteMaterialAssignment()
{
    if(!m_pendingMaterialAssignment)
    {
        return true;
    }

    const auto request = std::move(*m_pendingMaterialAssignment);
    m_pendingMaterialAssignment.reset();

    // W6 finalization: a resident object's assignment publishes incrementally; the pending flow reports completion, or
    // returns the request here with `reconstruct` set when the incremental path cannot take it.
    if(!request.reconstruct && BeginIncrementalMaterialAssignment(request))
    {
        return true;
    }

    // Report every exit, including exceptions, without changing execution/rollback semantics.
    struct AssignmentFeedback
    {
        Editor& editor;
        const SceneObjectMetadata& selection;
        bool succeeded = false;
        std::string message = "Scene changed or another operation is active. Try again.";
        ~AssignmentFeedback()
        {
            editor.OnMaterialAssignmentCompleted(selection, succeeded, std::move(message));
        }
    } feedback{m_editor, request.selection};
    auto* owner = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

    if(!owner || m_pendingEditorSceneOperation || m_demoSceneManager.HasPendingSceneChange() ||
       m_editor.HasBlockingMaterialOperation())
    {
        Log::Warning("Material assignment cancelled: scene/editor operation conflicts with execution.");
        return true;
    }

    if(request.requireEditorSelection && m_editor.GetSelectedObject() != request.selection.runtimeIndex)
    {
        feedback.message = "Material slot assignment cancelled because the selected scene object changed.";
        Log::Warning(feedback.message);
        return true;
    }

    std::string error;
    feedback.message = "Selection or assignment validation failed. See the log for details.";
    std::optional<MaterialAssignmentToken> token;

    try
    {
        token = request.slotID ?
            owner->PrepareMaterialSlotAssignment(request.selection, *request.slotID, request.slotMaterial, &error) :
            owner->PrepareMaterialAssignment(request.selection, request.reference, &error);
    }
    catch(const std::exception& exception)
    {
        error = exception.what();
    }
    catch(...)
    {
        error = "Unknown failure while preparing the material assignment; published scene retained.";
    }

    if(!token)
    {
        feedback.message = error;
        Log::Warning("Material assignment preparation rejected: " + error);
        return true;
    }

    const auto cancel = [&]()
    {
        if(!owner->CancelMaterialAssignment(*token, &error))
        {
            Log::Error("Material assignment cancellation failed: " + error);
            return false;
        }

        return true;
    };

    if(token->noOp)
    {
        Log::Info("Material assignment unchanged; no Renderer rebuild required.");
        feedback.succeeded = cancel();
        feedback.message = "Material is already assigned.";
        return feedback.succeeded;
    }

    const auto target = owner->GetObjectMetadata(request.selection.objectID, &error);
    const bool pendingObject = target && target->GetMeshResidency(
        owner->GetScene().GetSlots()[target->runtimeIndex]) == SceneMeshResidency::Pending;

    feedback.message = "Saved material could not be loaded. See the log for details.";
    Material* replacement = nullptr;
    std::vector<Material*> materials;

    try
    {
        replacement = request.slotID ? owner->GetPreparedMaterialAssignmentMaterial(*token) :
            pendingObject ? owner->ResolvePendingAssignmentMaterial(request.reference, &error) :
                owner->ResolveAssignmentMaterial(request.reference, &error);

        if(replacement && !pendingObject)
        {
            // Allocate the full table snapshot before releasing any Renderer resources.
            materials = owner->GetMaterials();
        }
    }
    catch(const std::exception& exception)
    {
        error = exception.what();
    }

    if(!replacement || (!pendingObject && materials.empty()))
    {
        if(!error.empty())
        {
            feedback.message = error;
        }

        Log::Warning("Material assignment load failed; previous assignment retained: " + error);
        return cancel();
    }

    if (pendingObject)
    {
        if (!m_renderer.CanEditPendingMaterialBindings(owner->GetScene()))
        {
            feedback.message = "Pending material assignment requires a valid pre-recording renderer boundary; retry later.";
            return cancel();
        }

        if (!m_renderer.HasPublishedMaterial(*replacement))
        {
            feedback.message = "Unsupported pending assignment: material requires deferred renderer material-table growth.";
            Log::Warning(feedback.message);
            return cancel();
        }

        bool committed = false;

        try
        {
            committed = owner->CommitMaterialAssignment(*token, *replacement, &error);

            if (committed && !owner->FinishMaterialAssignment(*token, &error))
            {
                if (!owner->RollbackMaterialAssignment(*token, &error))
                {
                    Log::Error("Pending material assignment rollback failed: " + error);
                    return false;
                }

                committed = false;
            }
        }
        catch (const std::exception& exception)
        {
            error = exception.what();

            if (committed)
            {
                if (!owner->RollbackMaterialAssignment(*token, &error))
                {
                    return false;
                }

                committed = false;
            }
        }

        if (!committed)
        {
            feedback.message = error;
            Log::Warning("Pending material assignment rejected: " + error);

            if (owner->m_runtime->HasMaterialAssignment())
            {
                return cancel();
            }

            return true;
        }

        m_editor.InvalidateSceneHistoryRedoAfterEdit();
        feedback.succeeded = true;
        feedback.message = "Authored pending material updated; save the scene to persist it.";
        Log::Info("Pending object material assignment completed without geometry residency or renderer table mutation.");
        return true;
    }

    feedback.message = "Renderer update failed. See the log for recovery details.";

    if(!DrainAndResolveEditorScene(*owner))
    {
        Log::Error("Material assignment drain failed; retaining assets and stopping.");
        cancel();
        return false;
    }

    if(!m_renderer.ReleaseSceneResources())
    {
        Log::Error("Material assignment scene release rejected; retaining assets and stopping.");
        cancel();
        return false;
    }

    m_sceneResourcesReleasedForSwitch = true;
    const auto initialize = [&]()
    {
        try
        {
            return m_renderer.InitializeSceneResources(owner->GetScene(), materials);
        }
        catch(const std::exception& exception)
        {
            Log::Error(std::string("Material assignment Renderer initialization threw: ") + exception.what());
            return false;
        }
        catch(...)
        {
            Log::Error("Material assignment Renderer initialization threw an unknown exception.");
            return false;
        }
    };

    bool committed = false;

    try
    {
        bool materialAvailable = true;

        if(request.slotID && request.slotMaterial)
        {
            const auto* record = m_projectAssetRegistry.Find(*request.slotMaterial);
            const ProjectPaths& paths = GetActiveProject().GetPaths();
            materialAvailable = record && record->type == AssetType::Material &&
                ProjectAssetResolver::Resolve(paths, m_projectAssetRegistry, *request.slotMaterial).status == AssetAvailability::Available;

            if(!materialAvailable)
            {
                error = "Slot material disappeared or is no longer registered before commit.";
            }
        }

        committed = materialAvailable && owner->CommitMaterialAssignment(*token, *replacement, &error);
    }
    catch(const std::exception& exception)
    {
        error = exception.what();
    }
    catch(...)
    {
        error = "Unknown material assignment commit failure; restoring the previous Renderer state.";
    }

    if(!committed)
    {
        feedback.message = error;
        Log::Warning("Material assignment CPU commit rejected after release: " + error);

        if(!cancel() || !initialize())
        {
            Log::Error("Material assignment pre-commit restoration failed; retaining ownership and stopping.");
            return false;
        }

        m_sceneResourcesReleasedForSwitch = false;
        Log::Warning("Material assignment cancelled; previous Renderer state successfully restored.");
        return true;
    }

    if(initialize())
    {
        bool finalized = false;

        try
        {
            finalized = owner->FinishMaterialAssignment(*token, &error);
        }
        catch(const std::exception& exception)
        {
            error = exception.what();
        }
        catch(...)
        {
            error = "Unknown material assignment finalization failure.";
        }

        if(!finalized)
        {
            Log::Error("Material assignment finalization failed; retaining ownership and stopping: " + error);
            return false;
        }

        m_sceneResourcesReleasedForSwitch = false;
        m_renderedSceneStructureRevision = owner->GetScene().GetStructureRevision();
        m_editor.InvalidateSceneHistoryRedoAfterEdit();
        feedback.succeeded = true;
        feedback.message = "Material updated; save the scene to persist it.";
        Log::Info("Scene object material assignment completed; scene remains unsaved.");
        return true;
    }

    if(!m_renderer.CleanupFailedSceneInitialization(owner->GetScene()))
    {
        Log::Error("Material assignment cleanup could not prove GPU safety; retaining CPU assignment and assets.");
        return false;
    }

    bool restored = false;

    try
    {
        restored = owner->RollbackMaterialAssignment(*token, &error);
    }
    catch(const std::exception& exception)
    {
        error = exception.what();
    }
    catch(...)
    {
        error = "Unknown material assignment rollback failure.";
    }

    if(!restored)
    {
        Log::Error("Material assignment CPU rollback rejected; retaining assets and stopping: " + error);
        return false;
    }

    if(!initialize())
    {
        Log::Error("Material assignment Renderer restoration failed; retaining assets and stopping.");
        return false;
    }

    m_sceneResourcesReleasedForSwitch = false;
    feedback.message = "Renderer initialization failed; previous assignment restored. See the log for details.";
    Log::Warning("Material assignment failed; original CPU and Renderer state successfully restored.");
    return true;
}

bool Engine::ActivateRequestedFileScene()
{
    CancelViewportMaterialAssignment("Scene activation canceled the material assignment.");
    const auto started = std::chrono::steady_clock::now();
    SceneSwitchTiming::Session timing(m_meshCPUCache);
    const StreamingTelemetry::Scope streamingSwitchTiming(StreamingTelemetry::Metric::SceneSwitchNs,
        StreamingTelemetry::Metric::SceneSwitches);
    IDemoScene* previous = m_demoSceneManager.TryGetActiveScene();

    if (!previous)
    {
        Log::Error("File scene activation requires an active scene owner.");
        return false;
    }

    std::string error;

    SceneSwitchTiming::Measure stagingTiming(SceneSwitchTiming::Stage::Staging);

    if (!m_demoSceneManager.GetStagedFileScene() &&
        !m_demoSceneManager.StageRequestedFileScene(
            m_renderer.GetDevice(), m_renderer.GetResourceUploader(), m_renderer.GetResourceDescriptorHeap(),
            m_demoVertexShader, m_demoPixelShader, &error))
    {
        Log::Error("File scene staging failed; keeping the current scene: " + error);
        m_editor.ReportLifecycleMessage("Cannot open scene; current scene preserved. " + error);
        m_demoSceneManager.CancelFileSceneRequest();
        return true;
    }

    stagingTiming.Stop();
    IDemoScene* candidate = m_demoSceneManager.GetStagedFileScene();

    if (!candidate)
    {
        Log::Error("File scene staging did not produce a candidate.");
        return false;
    }

    SceneSwitchTiming::Measure drainTiming(SceneSwitchTiming::Stage::DrainRelease);
    std::optional<StreamingTelemetry::Scope> streamingDrainTiming;
    streamingDrainTiming.emplace(StreamingTelemetry::Metric::SceneDrainReleaseNs);

    if (!DrainAndResolveEditorScene(*previous))
    {
        Log::Error("GPU drain failed before file scene activation; retaining both scene owners.");
        return false;
    }

    if (!m_renderer.ReleaseSceneResources())
    {
        Log::Error("Scene resource release rejected before file scene activation.");
        return false;
    }

    m_sceneResourcesReleasedForSwitch = true;

    drainTiming.Stop();
    streamingDrainTiming.reset();
    const bool initialized = SceneSwitchTiming::MeasureCall(SceneSwitchTiming::Stage::Renderer, [&]()
    {
        return m_renderer.InitializeSceneResources(candidate->GetScene(), candidate->GetMaterials());
    });

    if (initialized)
    {
        const bool published = SceneSwitchTiming::MeasureCall(SceneSwitchTiming::Stage::Publication, [&]()
        {
            return m_demoSceneManager.CommitStagedFileScene(&error);
        });

        if (!published)
        {
            Log::Error("File scene commit failed; retaining candidate Renderer ownership: " + error);
            return false;
        }

        m_sceneResourcesReleasedForSwitch = false;

        {
            const StreamingTelemetry::Scope activatedTiming(StreamingTelemetry::Metric::SceneActivatedCallbackNs);
            OnFileSceneActivated(started);
        }

        {
            const StreamingTelemetry::Scope editorTiming(StreamingTelemetry::Metric::SceneEditorActivatedNs);
            m_editor.OnSceneActivated();
        }

        RecordLastEditedScene();
        m_renderedSceneStructureRevision = m_demoSceneManager.GetActiveScene().GetScene().GetStructureRevision();
        timing.outcome = "published";
        return true;
    }

    Log::Error("Candidate Renderer initialization failed for " +
               ProjectPathText(m_demoSceneManager.GetRequestedFileScenePath()) +
               "; file preserved; attempting checked cleanup.");

    if (!m_renderer.CleanupFailedSceneInitialization(candidate->GetScene()))
    {
        Log::Error("Candidate cleanup could not prove GPU safety; retaining both scene owners.");
        return false;
    }

    // The manager still owns the old scene. Only now may candidate assets die.
    m_demoSceneManager.CancelFileSceneRequest();

    if (!m_renderer.InitializeSceneResources(previous->GetScene(), previous->GetMaterials()))
    {
        Log::Error("Failed to restore previous scene Renderer resources; requesting fail-closed shutdown.");
        return false;
    }

    m_sceneResourcesReleasedForSwitch = false;
    Log::Info("Previous scene Renderer resources restored after failed file scene activation.");
    return true;
}

bool Engine::ChangeMeshImportUnits(const ProjectPaths& paths, const AssetBrowser::MeshImportUnitsRequest& request,
    const FileBackedDemoScene* activeScene, std::string& error)
{
    bool referenced = false;

    if(activeScene)
    {
        std::vector<FileSceneRuntime::MeshObject> meshes;
        activeScene->m_runtime->CollectMeshObjects(meshes);

        for(const auto& object : meshes)
        {
            referenced = referenced || object.meshReference == request.expected.id.ToReference();
        }
    }

    const bool pending = m_pendingSceneObjectCreation || m_pendingSceneObjectRestoration ||
        m_pendingSceneObjectDeletion || m_pendingEditorSceneOperation || m_pendingMaterialAssignment ||
        m_pendingEditorMembership || m_demoSceneManager.HasPendingSceneChange() ||
        m_editor.HasPendingSceneHistoryOperation() || m_buildGame.Poll().busy;

    if(PhysicsBlocksSceneEdits() || pending || referenced ||
        request.project.lexically_normal() != paths.GetRoot().lexically_normal())
    {
        error = "Import-unit change rejected: the asset is referenced by the active scene, "
            "the project changed, or another Editor operation is pending. Open an unreferencing scene first.";
        return false;
    }

    return ProjectMeshImportService::ChangeImportUnits(paths, m_projectAssetRegistry, request.expected, request.units, error);
}

void Engine::ProcessEditorMaterialRequests()
{
    // M8.3: before the physics gate, so Play or a physics simulation stops a running bake or generation at once. Nothing is
    // published from here while edits are blocked: the stores below wait behind the gate, and the Editor refuses edits.
    m_editor.PollAcousticJobs(m_demoSceneManager.GetActiveScene(), GetActiveProject().GetPaths(), m_projectAssetRegistry);

    if (PhysicsBlocksSceneEdits())
    {
        return;
    }

    // VX.4C.1: after the gate, so a finished voxel bake is published (registry, then the scene's manifest) only in an editable scene.
    m_editor.PollVoxelBake(m_demoSceneManager.GetActiveScene(), GetActiveProject().GetPaths(), m_projectAssetRegistry);

    if(const auto request = m_editor.TakeAcousticMaterialCreationRequest())
    {
        std::string error;

        if(!AcousticMaterials::CreateAsset(GetActiveProject().GetPaths(), m_projectAssetRegistry, request->relativePath,
            request->material, &error) && error.empty())
        {
            error = "Failed to create the acoustic material.";
        }

        m_editor.OnMaterialCreationCompleted(request->relativePath, error);
    }

    // Decal phase P0: a new decal material; the decal that asked for it gets the reference.
    if(const auto request = m_editor.TakeDecalMaterialCreationRequest())
    {
        std::string error;
        const auto reference = DecalMaterials::CreateAsset(GetActiveProject().GetPaths(), m_projectAssetRegistry,
            request->relativePath, request->material, &error);
        m_editor.OnDecalMaterialCreated(m_demoSceneManager.GetActiveScene(), *request, reference.value_or(std::string()), error);
    }

    if(auto request = m_editor.TakeProbeBatchRequest())
    {
        std::string error;
        std::string reference;

        if(const auto stored = ProbeBatchAssets::Store(GetActiveProject().GetPaths(), m_projectAssetRegistry, request->encoded, &error))
        {
            reference = *stored;
        }

        m_editor.OnProbeBatchRequestCompleted(m_demoSceneManager.GetActiveScene(), request->objectID, reference, error);
    }

    // M8.3: a new immutable asset; the Editor commits the reference, and the previous asset stays for undo and cleanup.
    if(auto request = m_editor.TakeReflectionBakeStoreRequest())
    {
        std::string error;
        std::string reference;

        if(const auto stored = BakedReflectionsAssets::Store(GetActiveProject().GetPaths(), m_projectAssetRegistry, request->encoded, &error))
        {
            reference = *stored;
        }
        else if(error.empty())
        {
            error = "the asset could not be written";
        }

        m_editor.OnReflectionBakeStoreCompleted(m_demoSceneManager.GetActiveScene(), request->objectID, reference, error);
    }

    // M9.6: the same for baked pathing.
    if(auto request = m_editor.TakePathingStoreRequest())
    {
        std::string error;
        std::string reference;

        if(const auto stored = BakedPathingAssets::Store(GetActiveProject().GetPaths(), m_projectAssetRegistry, request->encoded, &error))
        {
            reference = *stored;
        }
        else if(error.empty())
        {
            error = "the asset could not be written";
        }

        m_editor.OnPathingStoreCompleted(m_demoSceneManager.GetActiveScene(), request->objectID, reference, error);
    }

    if(const auto request = m_editor.TakeProbeCleanupRequest())
    {
        std::string error;
        const std::size_t removed = ProbeAssetCleanup::RemoveConfirmed(GetActiveProject().GetPaths(), m_projectAssetRegistry, request->liveReferences, request->confirmed, error);
        m_editor.OnProbeCleanupCompleted(removed, error);
    }

    if(const auto request = m_editor.TakeMaterialCreationRequest())
    {
        const ProjectPaths& projectPaths = GetActiveProject().GetPaths();
        auto createdID = AssetID::Generate();
        std::string error;

        if(!createdID)
        {
            error = "Failed to initialize material asset ID.";
        }
        else if(!ProjectMaterialAssetService::Create(projectPaths, m_projectAssetRegistry,
            request->relativePath, MaterialAssetData{}, *createdID, &error) && error.empty())
        {
            error = "Failed to create material.";
        }

        m_editor.OnMaterialCreationCompleted(request->relativePath, error);
    }
}

void Engine::SetStartupProject(OpenedProject project)
{
    // Before InitializeProject only: from the command line before startup, or in the
    // no-project state. The context is never replaced once installed.
    ENGINE_ASSERT(m_state == EngineState::Uninitialized || m_state == EngineState::ProjectIndependent);
    ENGINE_ASSERT(!m_activeProject);

    m_activeProject.emplace(std::move(project.context));
    m_projectLock = std::move(project.lock);
    // PS.2C: session overrides never carry over to another project.
    m_renderer.GetDebugUI().ClearRenderingOverrides();
}

const ProjectContext& Engine::GetActiveProject() const
{
    if(!m_activeProject)
    {
        throw std::logic_error("No active project: packaged runtime has no loose project.");
    }

    return *m_activeProject;
}

bool Engine::Initialize(bool archiveDiagnostic)
{
    EngineStartup startup; startup.mode=archiveDiagnostic ? EngineStartup::Mode::ArchiveDiagnostic : EngineStartup::Mode::Editor;
    return Initialize(startup);
}
// Startup runs as three phases so each owner is initialized at exactly one boundary:
// project-independent platform/GPU infrastructure, then the active project, then the scene.
bool Engine::Initialize(const EngineStartup& startup)
{
    // M0c.5 diagnostics (ENGINE_STARTUP_TIMING): the startup timeline; this thread is the main thread.
    TransitionTiming::StartupMilestone("Engine::Initialize begins (main thread)");
    StreamingTelemetry::SetMainThread();
    const TransitionTiming::Scope initializeTiming("Engine::Initialize", 0.0, TransitionTiming::Startup);

    if(!InitializeProjectIndependent(startup))
    {
        return false;
    }

    if(startup.mode == EngineStartup::Mode::PackagedRuntime)
    {
        Log::Info("Packaged runtime startup: loose project registry, reconciliation and asset scans disabled.");
#if !defined(NDEBUG) && defined(ENGINE_HAS_VERIFICATION)
        // R1.4b diagnostics: keep a baked scene resident without the AIR request, for the packaged bootstrap verification. AIR
        // execution stays disabled either way. Never compiled into shipping or Release runtimes.
        m_packagedVoxelResidencyForced = std::getenv("ENGINE_DIAG_PACKAGED_VOXEL_RESIDENCY") != nullptr;
#endif
        return InitializeScene(SceneSource::Archive);
    }

    if(startup.projectBrowserWorkflow && !m_activeProject)
    {
        return true;
    }

    if(!InitializeProject())
    {
        return false;
    }

    return startup.projectBrowserWorkflow ? InitializeProjectScene() : InitializeScene(SceneSource::SphereGridDemo);
}

void Engine::ProcessProjectIndependentFrame()
{
    ENGINE_ASSERT(m_state == EngineState::ProjectIndependent || m_state == EngineState::ProjectReady);

    // Exactly one audio update when this frame ends, whichever return it takes.
    const Audio::FrameUpdateScope audioUpdate(m_audio);

    m_time.Update();
    m_input.Update();
    m_window.ProcessMessages();

    if(!m_startup.projectBrowserWorkflow || m_window.ShouldClose())
    {
        return;
    }

    if(m_window.GetWidth() == 0 || m_window.GetHeight() == 0)
    {
        m_window.WaitForMessage();
        return;
    }

    // F-08: no project is open, so output is SDR (a project closed while HDR ran switches back here).
    m_renderer.SetDisplayOutputRequest({});
    m_renderer.ApplyDisplayOutput();
    m_renderer.GetDebugUI().BeginFrame();
    const auto request = m_projectBrowser.Draw(m_editorPreferences, m_window.GetNativeHandle());

    if(!m_renderer.RenderUIOnly())
    {
        Log::Error("Project Browser rendering failed; GPU completion may be uncertain.");
        std::abort();
    }

    if(!m_startupBrowserFrameNoted)
    {
        m_startupBrowserFrameNoted = true;
        TransitionTiming::StartupMilestone("first Project Browser frame presented");
    }

    // Initialization runs between submissions, never inside ImGui or renderer recording.
    if(request)
    {
        ProcessProjectBrowserRequest(*request);
    }
}

// M0c.5 diagnostics (ENGINE_STARTUP_TIMING): the first scene frame after startup or a project selection, and the first lit
// one (the requested configuration presented; M0c.4 preparing frames are unlit). One flag test each when disabled.
void Engine::NoteStartupFrame(Renderer::FrameRenderResult result)
{
    if(!TransitionTiming::StartupEnabled() || result != Renderer::FrameRenderResult::Rendered)
    {
        return;
    }

    if(m_startupLitFrameNoted)
    {
        NoteStartupTiers();
        return;
    }

    if(!m_startupSceneFrameNoted)
    {
        m_startupSceneFrameNoted = true;
        TransitionTiming::StartupMilestone("first scene frame rendered (Editor usable)");
    }

    if(m_renderer.GetRenderedConfiguration().lit)
    {
        m_startupLitFrameNoted = true;
        TransitionTiming::StartupMilestone("first lit frame (requested configuration presented)");

        // Startup diagnostics: ENGINE_STARTUP_EXIT_AT_LIT ends a timed start cleanly at the lit milestone, so the
        // redirected log is flushed at exit.
        static const bool exitAtLit = GetEnvironmentVariableA("ENGINE_STARTUP_EXIT_AT_LIT", nullptr, 0) != 0;

        if(exitAtLit)
        {
            m_window.Close();
        }
    }
}

// Layered prep (F5): the ReSTIR PT material tier the active scene's materials need by their definitions
// (Renderer::SetSceneMaterialTierHint): layered lobes from the parameters, relief from the parallax mode with an assigned
// height texture, resident or not. One pass over the render objects, only when the scene or the renderer's material table
// changed, or while the scene's textures stream (their definitions arrive with them).
void Engine::UpdateSceneMaterialTierHint()
{
    const IDemoScene* demo = m_demoSceneManager.TryGetActiveScene();
    const auto* scene = dynamic_cast<const FileBackedDemoScene*>(demo);
    const std::uint64_t revision = m_renderer.GetMaterialTableRevision();
    const bool streaming = scene && !scene->IsTextureStreamingSettled();

    if(!streaming && demo == m_sceneTierHintScene && revision == m_sceneTierHintRevision)
    {
        return;
    }

    m_sceneTierHintScene = demo;
    m_sceneTierHintRevision = revision;
    bool displacement = false;
    bool forward = false;
    m_renderer.SetSceneMaterialTierHint(SceneMaterialTier(scene, &displacement, &forward), revision);
    // H1 (load hitches): the passes the materials will need, prepared on the pipeline worker from now on.
    m_renderer.RequestFirstUsePipelines(displacement, forward);
}

ReSTIRPTMaterialTier Engine::SceneMaterialTier(const FileBackedDemoScene* scene, bool* displacement, bool* forward)
{
    if(!scene)
    {
        return ReSTIRPTMaterialTier::Base;
    }

    bool displaced = false;
    bool transparent = false;

    constexpr unsigned int layeredFlags = GpuMaterialLobeFlags::Coat | GpuMaterialLobeFlags::Fuzz |
        GpuMaterialLobeFlags::ThinFilm | GpuMaterialLobeFlags::Anisotropy;
    bool layered = false;
    bool parallax = false;
    const auto note = [&](const Material* material)
    {
        if(!material)
        {
            return;
        }

        layered = layered || (material->LobeFlags() & layeredFlags) != 0u;
        parallax = parallax || ((material->surfaceDetailMode == SurfaceDetailMode::ParallaxOcclusion ||
            material->surfaceDetailMode == SurfaceDetailMode::GeometryWithParallaxFallback) &&
            (material->heightTexture || material->heightTextureAssigned) && std::abs(material->heightScale) > 1.0e-6f);
        // As GpuMaterialDisplaced and GpuMaterialRendersForward, from the definition.
        displaced = displaced || (material->surfaceDetailMode == SurfaceDetailMode::GeometryWithParallaxFallback &&
            (material->heightTexture || material->heightTextureAssigned) && std::abs(material->heightScale) > 1.0e-6f);
        transparent = transparent || material->IsForward();
    };

    for(const RenderSlotRow object : scene->GetScene().GetSlots())
    {
        note(object.GetMaterial());

        for(const auto& [slot, material] : object.GetSlotMaterials())
        {
            note(material);
        }

        if(layered && parallax && (!displacement || displaced) && (!forward || transparent))
        {
            break;
        }
    }

    if(displacement)
    {
        *displacement = displaced;
    }

    if(forward)
    {
        *forward = transparent;
    }

    return ReSTIRPTMaterialTierFor(layered, parallax);
}

void Engine::NoteStartupTiers()
{
    const std::optional<ReSTIRPTMaterialTier> tier = m_renderer.GetSettledReSTIRPTMaterialTier();

    if(!tier)
    {
        m_startupTierSettled = {};
        return;
    }

    const auto now = std::chrono::steady_clock::now();

    if(static_cast<int>(*tier) != m_startupTierNoted)
    {
        m_startupTierNoted = static_cast<int>(*tier);
        m_startupTierSettled = now;
        TransitionTiming::StartupMilestone(std::string("ReSTIR PT material tier settled: ") +
            ReSTIRPTMaterialTierDescription(*tier));
    }
    else if(m_startupTierSettled == std::chrono::steady_clock::time_point{})
    {
        m_startupTierSettled = now;
    }

    static const bool exitAtTiers = GetEnvironmentVariableA("ENGINE_STARTUP_EXIT_AT_TIERS", nullptr, 0) != 0;

    if(exitAtTiers && now - m_startupTierSettled >= std::chrono::seconds(4))
    {
        m_window.Close();
    }
}

// Startup diagnostics: ENGINE_STARTUP_SWITCH_TEST=<seconds>[,rayqueryoff] (ReSTIR PT Enhanced projects). <seconds> after the
// first lit frame the request becomes ReSTIR DI until it is presented lit; with rayqueryoff, RayQuery secondary shadows are
// then turned off until the TraceRay visibility fallback renders; then ReSTIR PT is requested again until it is presented
// lit, and the window closes. Each step is a startup milestone, so a log shows how long each waited (the presented
// configuration keeps rendering). One flag test when unset.
RenderingConfiguration Engine::ApplyStartupSwitchTest(RenderingConfiguration requested)
{
    static const std::string setting = []()
    {
        char value[64]{};
        const DWORD length = GetEnvironmentVariableA("ENGINE_STARTUP_SWITCH_TEST", value, sizeof(value));
        return length > 0 && length < sizeof(value) ? std::string(value, length) : std::string();
    }();

    if(setting.empty() || !m_startupLitFrameNoted || m_startupSwitchTestStage >= 4)
    {
        return requested;
    }

    static const double delaySeconds = std::atof(setting.c_str());
    static const bool rayQueryOff = setting.find("rayqueryoff") != std::string::npos;
    const auto now = std::chrono::steady_clock::now();
    const RenderedConfiguration rendered = m_renderer.GetRenderedConfiguration();
    const auto presented = [&](RendererLightingMode mode)
    {
        return rendered.lit && rendered.lightingMode == mode;
    };

    if(m_startupSwitchTestStage == 0)
    {
        if(m_startupSwitchTestLit == std::chrono::steady_clock::time_point{})
        {
            m_startupSwitchTestLit = now;
        }

        if(std::chrono::duration<double>(now - m_startupSwitchTestLit).count() < delaySeconds)
        {
            return requested;
        }

        m_startupSwitchTestStage = 1;
        TransitionTiming::StartupMilestone("switch test: Reference requested");
    }

    if(m_startupSwitchTestStage == 1 && presented(RendererLightingMode::PathTracedReference))
    {
        m_startupSwitchTestStage = rayQueryOff ? 2 : 3;
        m_startupSwitchTestRayQueryOff = rayQueryOff;
        TransitionTiming::StartupMilestone(rayQueryOff ? "switch test: Reference presented; RayQuery turned off" :
            "switch test: Reference presented; Path Tracing requested");
    }
    else if(m_startupSwitchTestStage == 2 && !m_renderer.GetPathTraceReferenceStatus().secondaryShadowRayQueryActive)
    {
        m_startupSwitchTestStage = 3;
        TransitionTiming::StartupMilestone("switch test: TraceRay fallback rendering; Path Tracing requested");
    }
    else if(m_startupSwitchTestStage == 3 && presented(RendererLightingMode::PathTracedRasterPrimaryReSTIRPT))
    {
        m_startupSwitchTestStage = 4;
        TransitionTiming::StartupMilestone("switch test: Path Tracing presented again");
        m_window.Close();
        return requested;
    }

    return StartupSwitchTestRequest(requested);
}

// The request the switch test's current stage makes (no stage change), for both reads of the configuration in a frame.
RenderingConfiguration Engine::StartupSwitchTestRequest(RenderingConfiguration requested) const
{
    if(m_startupSwitchTestStage == 1 || m_startupSwitchTestStage == 2)
    {
        requested.lightingMode = RendererLightingMode::PathTracedReference;
    }

    // Stage 2 is reached only with rayqueryoff; RayQuery stays off from then on.
    if(m_startupSwitchTestStage >= 2 && m_startupSwitchTestRayQueryOff)
    {
        requested.pathTrace.secondaryShadowRayQuery = false;
    }

    return requested;
}

void Engine::ProcessProjectBrowserRequest(const ProjectBrowser::Request& request)
{
    if(m_state == EngineState::Running && m_projectCreationPending)
    {
        if(request.action == ProjectBrowser::Action::Cancel)
        {
            m_projectCreationPending = false;
            m_pendingEditorSceneOperation.reset();
        }
        else if(request.action == ProjectBrowser::Action::Create)
        {
            if(!CanPerformSceneLifecycle(m_projectBrowser.message))
            {
                return;
            }

            auto created = ProjectCreation::Create(request.name, request.path, m_projectBrowser.message);

            if(created)
            {
                const auto manifest = created->context.GetManifestPath();
                created.reset(); // The child acquires destination ownership; current ownership stays held.
                m_projectCreationPending = false;
                m_pendingEditorSceneOperation.reset();
                RelaunchEditorProject(manifest, true);
            }
        }

        return;
    }

    if(m_state != EngineState::ProjectIndependent || m_activeProject)
    {
        return;
    }

    if(request.action == ProjectBrowser::Action::Remove)
    {
        m_editorPreferences.RemoveRecentProject(request.path);
        SaveEditorPreferences();
        return;
    }

    // M0c.5 diagnostics (ENGINE_STARTUP_TIMING): the selection, from here to the first frames, on the startup timeline.
    TransitionTiming::StartupMilestone("project selected in the Project Browser");
    const TransitionTiming::Scope selectionTiming("Project selection (open, InitializeProject, InitializeProjectScene)", 0.0,
        TransitionTiming::Startup);
    std::string error;
    auto opened = request.action == ProjectBrowser::Action::Create ?
        ProjectCreation::Create(request.name, request.path, error) : ProjectLoader::Open(request.path, error);

    if(!opened)
    {
        m_projectBrowser.message = error;
        return;
    }

    if(!request.expectedProjectID.empty() &&
        opened->context.GetManifest()->GetProjectID().ToString() != request.expectedProjectID)
    {
        m_projectBrowser.message = "This manifest belongs to a different project. Use Open Project to open it separately.";
        return;
    }

    if(request.action == ProjectBrowser::Action::Locate)
    {
        // Locate repairs the reference without claiming the project was successfully opened.
        auto recents = m_editorPreferences.GetRecentProjects();

        for(auto recent : recents)
        {
            if(EditorPreferences::SameManifest(recent.manifestPath, request.previousPath))
            {
                m_editorPreferences.RemoveRecentProject(request.previousPath);
                recent.manifestPath = opened->context.GetManifestPath();
                recent.displayName = opened->context.GetManifest()->GetDisplayName();
                m_editorPreferences.RecordRecentProject(std::move(recent));
                SaveEditorPreferences();
                m_projectBrowser.message = "Project location updated.";
                break;
            }
        }

        return;
    }

    SetStartupProject(std::move(*opened));

    try
    {
        if(InitializeProject() && InitializeProjectScene())
        {
            return;
        }
    }
    catch(const std::exception& exception)
    {
        Log::Error(std::string("Project initialization failed: ") + exception.what());
    }

    // Phase 2/3 mutate services that have no verified reset protocol. Fail closed and run
    // normal checked shutdown; never draw a partially initialized project or offer retry.
    Log::Error("Project initialization failed after validation. Closing the Editor; see the log for details.");
    MessageBoxW(static_cast<HWND>(m_window.GetNativeHandle()),
        L"Project initialization failed after validation. The Editor will close safely. See the log for details.",
        L"Cannot initialize project", MB_OK | MB_ICONERROR);
    m_window.Close();
}

bool Engine::InitializeProjectScene()
{
    const TransitionTiming::Scope sceneTiming("Engine::InitializeProjectScene", 0.0, TransitionTiming::Startup);
    SceneSource source = SceneSource::CleanUnsaved;

    if(m_projectWorkspace && !m_projectWorkspace->GetLastScene().empty())
    {
        std::string error;
        const auto scenePath = ResolveLastEditedScene(error);
        SceneDocumentCache::Parsed document;

        if(scenePath && SceneDocumentCache::Load(*scenePath, document, &error, "Engine last edited scene") &&
            ValidateSceneKindOpenable(*document.document, &error))
        {
            m_initialScenePath = *scenePath;
            source = SceneSource::SavedFile;
        }
        else
        {
            m_projectNotice = "The last edited scene could not be restored. Opened a clean unsaved scene. " + error;
            Log::Warning(m_projectNotice);
        }
    }

    // Once validated scene data starts allocating resources, failure is fatal to this open;
    // it must not be disguised as a missing-file fallback.
    const bool initialized = InitializeScene(source);
    // M0c.5 Stage 5.5: the last poll before the first frame (the scene's activation took its time too).
    // Layered prep (F5): the scene's ReSTIR PT material tier before its configuration's preparation is polled.
    UpdateSceneMaterialTierHint();
    m_renderer.AdvanceConfigurationPreparation();
    return initialized;
}

bool Engine::RequestCleanScene(std::string& errorMessage)
{
    errorMessage.clear();

    if(m_state != EngineState::Running || m_startup.mode != EngineStartup::Mode::Editor || !m_activeProject)
    {
        errorMessage = "A clean scene requires a running Editor with an active project.";
        return false;
    }

    const bool operationPending = m_pendingSceneObjectCreation || m_pendingSceneObjectRestoration ||
        m_pendingSceneObjectDeletion || m_pendingEditorSceneOperation || m_pendingMaterialAssignment ||
        m_pendingEditorMembership || m_demoSceneManager.HasPendingSceneChange() ||
        m_editor.HasPendingSceneHistoryOperation() || m_editor.HasBlockingMaterialOperation();

    if(operationPending || PhysicsBlocksSceneEdits())
    {
        errorMessage = "Finish pending scene operations and stop physics before creating a clean scene.";
        return false;
    }

    // There is no Save / Don't Save prompt yet, so unsaved work is never discarded silently.
    if(const auto* fileScene = dynamic_cast<const FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene()))
    {
        bool dirty = false;

        if(!fileScene->CheckUnsavedChanges(dirty, &errorMessage))
        {
            errorMessage = "Cannot check the active scene for unsaved changes: " + errorMessage;
            return false;
        }

        if(dirty)
        {
            errorMessage = "The active scene has unsaved changes; save it before creating a clean scene.";
            return false;
        }
    }

    SceneDocument document;

    if(!CreateCleanSceneDocument(document, &errorMessage))
    {
        return false;
    }

    return m_demoSceneManager.RequestUnsavedScene(std::move(document), &errorMessage);
}

bool Engine::AdmitPackagedMainCamera(const FileSceneRuntime& runtime, std::uint32_t payloadVersion, std::string& error)
{
    // Payloads before Camera components cannot designate a Main Camera. They keep their saved
    // view only so historical archives still decode and boot; current payloads must have Main.
    m_packagedMainCamera = payloadVersion >= CookedScene::CameraVersion;

    if(!m_packagedMainCamera)
    {
        Log::Warning("Cooked scene payload " + std::to_string(payloadVersion) +
            " predates Camera components; rendering its saved view for compatibility.");
        return true;
    }

    RenderView view;

    if(!ResolveMainCameraView(runtime, m_window.GetWidth(), m_window.GetHeight(), view, &error))
    {
        error = "Packaged game has no usable Main Camera: " + error;
        return false;
    }

    Log::Info("Packaged runtime renders Main Camera " + view.identity.objectID + ".");
    return true;
}

// PS.4: what the saved settings ask for against what the last recorded frame rendered, logged only on change. PS.5B adds
// the effective denoiser and RayQuery visibility of a Path Tracing frame, and when each report happened.
namespace
{
    // The weather's 10 m wind as AIR's ambient wind (world m/s), inside the range AIR accepts (a stronger gale is drawn at its limit).
    Vector3 WeatherAmbientVelocity(const Weather::GroundSample& ground)
    {
        const float limit = AirSimulationSettings::MaximumAmbientSpeed;
        return {std::clamp(ground.windX, -limit, limit), 0.0f, std::clamp(ground.windZ, -limit, limit)};
    }
}

// A5 (DESIGN.md §6): simulated weather drives the environmental haze. Aerosols swell with relative humidity, so the dry-air visibility
// (40 km) falls steeply above ~80% (visibility ~ (1 - RH)^0.6, after Hänel's growth law); the weather's fog adds its own extinction.
// The haze fills the boundary layer (its top the mixed layer's height, fading over 200 m), or the lowest 150 m when fog dominates. The
// scene's haze keeps its color, ambient and near clearance; without a haze block the defaults are used.
// Josh's decision (2026-12-14): the weather turns a disabled haze on only while the air is visibly hazy (below HazeOnVisibilityMeters,
// off again above HazeOffVisibilityMeters), fading over HazeFadeSeconds; dry clear air leaves the haze pass off. A scene whose own haze
// is enabled keeps the weather's haze at full weight, as before.
namespace
{
    constexpr double DryVisibilityMeters = 40000.0;
    constexpr double HazeOnVisibilityMeters = 10000.0;
    constexpr double HazeOffVisibilityMeters = 12000.0;
    constexpr double HazeFadeSeconds = 2.0;

    // The humid aerosol's extinction (per metre).
    double WeatherHazeExtinction(const Weather::GroundSample& ground)
    {
        const double humidity = std::clamp(double(ground.relativeHumidity), 0.0, 0.995);
        const double visibility = DryVisibilityMeters * std::pow((1.0 - humidity) / (1.0 - 0.5), 0.6);
        return 3.912 / (std::max)(visibility, 50.0);
    }

    // The near-ground visibility (m): haze and fog together (Koschmieder, 2% contrast).
    double WeatherVisibilityMeters(const Weather::GroundSample& ground)
    {
        return 3.912 / (WeatherHazeExtinction(ground) + double(ground.fogExtinctionPerMeter));
    }
}

static EnvironmentalHazeSettings WeatherHaze(const Weather::GroundSample& ground, EnvironmentalHazeSettings haze, float weight)
{
    if(!haze.enabled && weight <= 0.0f)
    {
        return haze;
    }

    const double strength = haze.enabled ? 1.0 : double(weight);
    const double hazeExtinction = WeatherHazeExtinction(ground);
    const double extinction = (hazeExtinction + double(ground.fogExtinctionPerMeter)) * strength;
    haze.enabled = true;
    haze.attenuationDistance = float(std::clamp(1.0 / extinction, double(EnvironmentalHazeSettings::MinimumAttenuationDistance),
        double(EnvironmentalHazeSettings::MaximumAttenuationDistance)));
    const bool fog = double(ground.fogExtinctionPerMeter) > 2.0 * hazeExtinction;
    haze.heightBounds = true;
    haze.baseHeight = -1000.0f;
    haze.maxHeight = std::clamp(fog ? 150.0f : ground.boundaryLayerHeightMeters, 50.0f, EnvironmentalHazeSettings::MaximumHeight);
    haze.heightTransition = fog ? 50.0f : 200.0f;
    return haze;
}

std::optional<AirMistRenderRequest> Engine::BuildPackagedFogRequest(const FileBackedDemoScene& scene, RendererOptions& options)
{
    if(!scene.m_runtime)
    {
        return std::nullopt;
    }

    const auto settings = scene.m_runtime->GetSceneSettings();
    const SceneDocument& document = *settings;
    FogRenderInputs fog;
    fog.appearance = document.mistRendering.value_or(MistRenderSettings{});
    fog.haze = document.environmentalHaze.value_or(EnvironmentalHazeSettings{});

    if(m_weatherAmbient)
    {
        fog.haze = WeatherHaze(*m_weatherAmbient, fog.haze, m_weatherHazeWeight);
    }

    ApplyLevelEnvironment(&scene, fog.haze, fog.appearance, options);

    // R1.3: the cooked project's Volumetrics settings (Medium on the render extent for archives built before R1.3).
    fog.quality = m_packagedRenderingConfiguration.volumetricQuality;
    fog.resolutionBasis = m_packagedRenderingConfiguration.volumetricResolutionBasis;
    // R1.5b (decision D6): the AIR mist, through the Original Raymarch, whenever packaged AIR runs (its cooked request and an initialized
    // field); the haze is drawn as before either way.
    fog.mistVisible = m_airConfiguration.enabled && m_renderer.IsAirFieldInitialized();

    std::optional<AirMistRenderRequest> request = BuildFogRenderRequest(fog);

    if(request)
    {
        RestrictToPackagedVolumetrics(*request);
    }

    return request;
}

void Engine::ResolvePackagedAirConfiguration(const FileBackedDemoScene& scene)
{
    if(!scene.m_runtime)
    {
        return;
    }

    // ECS phase 8 (8i): the settings header (registry).
    m_airConfiguration = ResolveAirSimulation(scene.m_runtime->GetSceneSettings().get(), std::nullopt);
    const std::uint64_t runtimeIdentity = scene.GetRuntimeIdentity();

    // R1.5 request-level parity: the cooked moving-solid participants, by the rule the Editor's physics sessions apply. Resolved once
    // per scene runtime, for the log and the bootstrap check; R1.5b's frame request applies the policy itself (BuildAirMovingSolidRequest,
    // on the physics session the packaged game shares).
    if(m_packagedMovingSolidScene != runtimeIdentity)
    {
        m_packagedMovingSolidScene = runtimeIdentity;
        // 8i-1: once per scene runtime, from the live document (registry).
        m_packagedMovingSolidParticipants = ResolveMovingSolidParticipants(*scene.m_runtime->GetLiveDocument(), m_airConfiguration);

        if(m_airConfiguration.enabled && m_airConfiguration.movingSolids)
        {
            Log::Info("R1.5: the cooked scene enables moving-solid displacement; " + std::to_string(m_packagedMovingSolidParticipants.size()) +
                " bodies participate (Character Controllers always)" + (m_renderer.IsAirFieldInitialized() ? "." :
                "; AIR is not initialized, so nothing is displaced."));
        }
    }

    if(!m_airConfiguration.enabled || m_packagedAirRestrictionLoggedScene == runtimeIdentity)
    {
        return;
    }

    Log::Info("R1.1: the scene's AIR configuration requests simulation (pressure projection " +
        std::string(m_airConfiguration.pressureProjection ? "on" : "off") + ", " + std::to_string(m_airConfiguration.maximumStepsPerFrame) +
        " steps per frame); R1.5b: packaged AIR runs it.");
    m_packagedAirRestrictionLoggedScene = runtimeIdentity;
}

std::uint64_t Engine::UpdateVoxelResidency(const FileBackedDemoScene* scene, bool admitted, const Vector3& camera)
{
    std::uint64_t residencyScene = 0;
    std::string manifest;

    // The scene runtime's own identity (nonzero and unique per activation) keys everything the controller holds: a new
    // activation, archive or file, resets residency and drops the previous generation's worker results.
    if(admitted && scene && scene->m_runtime)
    {
        const auto settings = scene->m_runtime->GetSceneSettings();
        const SceneDocument& document = *settings;
        residencyScene = scene->GetRuntimeIdentity();
        manifest = document.voxelBake ? document.voxelBake->manifestReference : std::string{};
    }

    // Called only when the manifest changes. The archive store pins the activation's archive for as long as the controller holds
    // it; the project store reads registered assets only.
    const auto makeStore = [&]() -> std::shared_ptr<const Voxel::AssetStore>
    {
        if(scene->IsArchiveActivation())
        {
            return std::make_shared<const VoxelScene::ArchiveAssetStore>(scene->ArchiveSource()->provider, manifest);
        }

        return std::make_shared<const VoxelScene::ProjectAssetStore>(GetActiveProject().GetPaths(),
            static_cast<const ProjectAssetRegistry&>(m_projectAssetRegistry), manifest);
    };

    const Vector3 residencyCamera = m_voxelResidencyCameraOverride.value_or(camera);
    double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();

#if defined(ENGINE_HAS_VERIFICATION)
    // With a fixed frame time nothing the image shows may depend on wall-clock timing (S-15).
    const bool repeatable = m_time.HasFixedDeltaForVerification();
    m_renderer.SetRepeatableFrames(repeatable);
    m_voxelResidency.SetRepeatable(repeatable);

    if(repeatable)
    {
        m_repeatableSeconds += m_time.GetDeltaTime();
        now = m_repeatableSeconds;
    }
#endif

    m_voxelResidency.Update(residencyScene, manifest, makeStore, {residencyCamera.x, residencyCamera.y, residencyCamera.z}, now,
        m_renderer);
    return residencyScene;
}

bool Engine::AdmitPackagedVoxelResidency(const FileBackedDemoScene& scene)
{
    if(!scene.m_runtime)
    {
        return false;
    }

    const auto settings = scene.m_runtime->GetSceneSettings();
    const SceneDocument& document = *settings;
    const bool baked = document.voxelBake.has_value() && !document.voxelBake->manifestReference.empty();
    // m_airConfiguration is this frame's cooked configuration (ResolvePackagedAirConfiguration runs first).
    const bool admitted = baked && (m_airConfiguration.enabled || m_packagedVoxelResidencyForced);
    const std::uint64_t runtimeIdentity = scene.GetRuntimeIdentity();

    if(m_packagedVoxelResidencyLoggedScene != runtimeIdentity)
    {
        m_packagedVoxelResidencyLoggedScene = runtimeIdentity;

        if(!baked)
        {
            Log::Info("R1.4b: the packaged scene has no voxel bake; voxel residency stays idle.");
        }
        else if(admitted)
        {
            Log::Info("R1.4b: packaged voxel residency follows the cooked bake " + document.voxelBake->manifestReference + " (" +
                (m_airConfiguration.enabled ? "the scene requests AIR" : "forced by ENGINE_DIAG_PACKAGED_VOXEL_RESIDENCY") + ").");
        }
        else
        {
            Log::Info("R1.4b: the packaged scene's voxel bake stays unloaded: its AIR configuration does not request AIR.");
        }
    }

    return admitted;
}

namespace
{
    // W3: the active scene's environment fields: a file scene's resolved environment (World inheritance and Local overrides), or an
    // archive activation's own cooked values (packaged scenes are never resolved before W10). Objects are not copied.
    SceneDocument EnvironmentView(const FileBackedDemoScene& scene)
    {
        SceneDocument view;
        static const SceneDocument empty;
        const auto settings = scene.GetSceneSettings();
        const SceneDocument& document = settings ? *settings : empty;

        if(scene.IsArchiveActivation())
        {
            view.environmentalHaze = document.environmentalHaze;
            view.mistRendering = document.mistRendering;
            view.airEnvironment = document.airEnvironment;
            view.airSimulation = document.airSimulation;
            return view;
        }

        const auto& effective = scene.GetEffectiveEnvironment();
        view.id = document.id;
        view.environmentalHaze = effective.environmentalHaze;
        view.mistRendering = effective.mistRendering;
        view.airEnvironment = effective.airEnvironment;
        view.airSimulation = effective.airSimulation;
        return view;
    }
}

void Engine::ResolvePostProcess(RendererOptions& options, const RenderingSettings& settings, const FileBackedDemoScene* scene,
    const Vector3& camera, bool enabled)
{
    PostProcessFrame& frame = options.postProcess;
    frame = {};
    frame.enabled = enabled;
    frame.quality = settings.postProcessing.quality;

    if(!enabled)
    {
        return;
    }

    // The Editor's fly camera has no lens: camera effects show through a scene camera's view (Play, camera preview).
    if(options.view)
    {
        frame.lens = options.view->lens;
        frame.iso = options.view->exposure.iso;
        frame.aperture = options.view->exposure.aperture;
    }

    // Test harnesses (build/postfx): ENGINE_POST_TEST_LENS="name=value,..." replaces the lens of every view, so captures can use the
    // camera effects from the fly camera. Names: blades, rotation, dof, focus, artist, near0, near1, far0, far1,
    // autofocus, mb (shutter degrees), ca, vignette, distortion, grain, iso (grain ISO link), dirt (intensity), dirtfile.
    static float testAperture = 0.0f;
    static const std::optional<CameraLens> testLens = []() -> std::optional<CameraLens>
    {
        const char* text = std::getenv("ENGINE_POST_TEST_LENS");

        if(!text || !*text)
        {
            return std::nullopt;
        }

        CameraLens lens;
        std::string list = text;
        std::size_t start = 0;

        while(start < list.size())
        {
            const std::size_t end = (std::min)(list.find(',', start), list.size());
            const std::string item = list.substr(start, end - start);
            start = end + 1;
            const std::size_t equals = item.find('=');
            const std::string name = item.substr(0, equals);
            const std::string value = equals == std::string::npos ? std::string("1") : item.substr(equals + 1);
            const float number = static_cast<float>(std::atof(value.c_str()));

            if(name == "blades") lens.bladeCount = static_cast<std::uint32_t>(number);
            else if(name == "rotation") lens.bladeRotation = number;
            else if(name == "dof") lens.depthOfField = number != 0.0f;
            else if(name == "focus") lens.focusDistance = number;
            else if(name == "artist") lens.focusMode = number != 0.0f ? LensFocusMode::ArtistRanges : LensFocusMode::PhysicalLens;
            else if(name == "near0") lens.nearBlurEnd = number;
            else if(name == "near1") lens.nearSharpStart = number;
            else if(name == "far0") lens.farSharpEnd = number;
            else if(name == "far1") lens.farBlurStart = number;
            else if(name == "autofocus") lens.autofocus = number != 0.0f;
            else if(name == "maxblur") lens.maximumBlur = number;
            else if(name == "aperture") testAperture = number;
            else if(name == "mb") { lens.motionBlur = number > 0.0f; lens.shutterAngle = number > 0.0f ? number : lens.shutterAngle; }
            else if(name == "trail") lens.motionBlurStyle = number != 0.0f ? MotionBlurStyle::Trail : MotionBlurStyle::TrueShutter;
            else if(name == "ca") { lens.chromaticAberration = number > 0.0f; lens.chromaticAberrationAmount = number; }
            else if(name == "vignette") { lens.vignette = number > 0.0f; lens.vignetteAmount = number; }
            else if(name == "distortion") { lens.distortion = number != 0.0f; lens.distortionAmount = number; }
            else if(name == "grain") { lens.grain = number > 0.0f; lens.grainAmount = number; }
            else if(name == "iso") lens.grainIsoLink = number != 0.0f;
            else if(name == "dirt") { lens.lensDirt = number > 0.0f; lens.lensDirtIntensity = number; }
            else if(name == "dirtfile") lens.lensDirtTexture = value;
            else Log::Warning("ENGINE_POST_TEST_LENS: unknown name '" + name + "'.");
        }

        Log::Info(std::string("ENGINE_POST_TEST_LENS: ") + text);
        return lens;
    }();

    if(testLens)
    {
        frame.lens = *testLens;
        frame.aperture = testAperture > 0.0f ? testAperture : frame.aperture;
    }

    std::optional<PostLook> sceneLook = scene ? scene->GetEffectivePostLook() : std::nullopt;
    const PostLook& base = sceneLook ? *sceneLook : settings.postProcessing.look;
    m_postVolumes.clear();

    if(scene)
    {
        scene->CapturePostVolumes(m_postVolumes);
    }

    frame.look = m_postVolumes.empty() ? base :
        PostProcessSettings::BlendLook(base, m_postVolumes.data(), m_postVolumes.size(), camera);
    frame.motionBlurExclusions = scene && frame.lens.motionBlur ? &scene->CaptureMotionBlurExclusions() : nullptr;
}

// Whether the weather's haze is wanted (visibility with hysteresis) and its fade weight (0-1).
void Engine::UpdateWeatherHazeGate(double frameDeltaSeconds)
{
    if(!m_weatherAmbient)
    {
        m_weatherHazeWanted = false;
        m_weatherHazeWeight = 0.0f;
        return;
    }

    const double visibility = WeatherVisibilityMeters(*m_weatherAmbient);

    if(visibility < HazeOnVisibilityMeters)
    {
        m_weatherHazeWanted = true;
    }
    else if(visibility > HazeOffVisibilityMeters)
    {
        m_weatherHazeWanted = false;
    }

    const double step = (std::max)(frameDeltaSeconds, 0.0) / HazeFadeSeconds;
    const double target = m_weatherHazeWanted ? 1.0 : 0.0;
    const double weight = double(m_weatherHazeWeight);
    m_weatherHazeWeight = float(target > weight ? (std::min)(weight + step, target) : (std::max)(weight - step, target));
}

// Clouds pass 2 test starts (diagnostics only; nothing reads this unless ENGINE_WEATHER_TEST_START_HOURS is set): simulated weather
// starts from a fixed point well into its development instead of its first state, the same every run. The first run with a given
// scene and hour count runs the weather that far forward on the Local tier (CPU, blocking) and saves the state beside the exe
// (weather-test-starts/<scene>-<hours>h.ewsave); later runs load it. Delete the file to rebake (after a weather model change).
void Engine::ApplyWeatherTestStart(const FileBackedDemoScene* scene, bool sunKnown)
{
    static const double hours = []
    {
        const char* value = std::getenv("ENGINE_WEATHER_TEST_START_HOURS");
        return value != nullptr ? std::atof(value) : 0.0;
    }();

    // After the scene's sun has reached the Local tier (it lights the run forward).
    if(hours <= 0.0 || scene == nullptr || !sunKnown || !m_weather.Simulated() || !m_weather.NewestState())
    {
        return;
    }

    const std::string key = scene->GetScenePath().generic_string();

    if(key == m_weatherTestStartScene)
    {
        return;
    }

    m_weatherTestStartScene = key;
    std::ostringstream name;
    name << scene->GetScenePath().stem().string() << "-" << hours << "h.ewsave";
    const std::filesystem::path directory = WindowsWindow::GetExecutableDirectory() / "weather-test-starts";
    const std::filesystem::path file = directory / name.str();
    const auto start = std::chrono::steady_clock::now();
    std::string error;
    bool loaded = false;

    if(std::filesystem::exists(file))
    {
        std::ifstream stream(file, std::ios::binary);
        std::vector<std::byte> bytes(std::size_t(std::filesystem::file_size(file)));
        stream.read(reinterpret_cast<char*>(bytes.data()), std::streamsize(bytes.size()));
        loaded = stream.good() && m_weather.LoadState(bytes, &error);

        if(!loaded)
        {
            Log::Error("Weather test start: " + file.string() + " could not be loaded (" + error + "); baking it again.");
        }
        else
        {
            m_weather.Flush();
        }
    }

    if(!loaded)
    {
        m_weather.RunForward(hours * 3600.0);
        std::vector<std::byte> bytes;

        if(m_weather.SaveState(bytes, &error))
        {
            std::filesystem::create_directories(directory);
            std::ofstream stream(file, std::ios::binary);
            stream.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
        }
        else
        {
            Log::Error("Weather test start: the state could not be saved: " + error);
        }
    }

    // ENGINE_WEATHER_TEST_FREEZE=1 stops the weather clock at the start (the clouds still drift with the wind): captures of different
    // runs then show the same clouds (a live clock advanced by each run's shader compile time).
    if(std::getenv("ENGINE_WEATHER_TEST_FREEZE") != nullptr)
    {
        m_weather.SetTimeScale(0.0f);
    }

    const std::shared_ptr<const Weather::State> state = m_weather.NewestState();
    std::ostringstream line;
    line.setf(std::ios::fixed);
    line.precision(2);
    line << "WEATHERTESTSTART|" << scene->GetScenePath().stem().string() << "|" << (loaded ? "loaded" : "baked") << "|seconds=" <<
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() << "|weatherHours=" <<
        (state ? state->timeSeconds / 3600.0 : 0.0);

    for(std::size_t slot = 0; state && slot < 4; ++slot)
    {
        const Weather::SlotSample& sample = state->meanSlots[slot];
        line << "|S" << (slot + 1) << "=" << sample.cover << " " << Weather::CloudGenusName(sample.genus) << " " << sample.baseKm <<
            "+" << sample.depthKm << "km";
    }

    Log::Info(line.str());
}

void Engine::ApplyWeather(RendererOptions& options, const FileBackedDemoScene* scene)
{
    // The built-in profiles, once (the Editor's assets; a packaged game's blocks carry their own).
    if(!m_weatherLibraryLoaded)
    {
        m_weatherLibraryLoaded = true;
        const std::filesystem::path assets = WindowsWindow::GetExecutableDirectory() / "assets";
        m_weather.SetAssetsDirectory(assets);

        if(std::filesystem::exists(assets / "Weather" / "Profiles.json"))
        {
            auto library = std::make_shared<Weather::ProfileLibrary>();
            std::string error;

            if(Weather::LoadProfileLibrary(assets, *library, &error))
            {
                m_weather.SetLibrary(std::move(library));
            }
            else
            {
                Log::Error("Weather: the built-in profiles could not be loaded: " + error);
            }
        }
    }

    if(!m_weatherArchiveFiles && scene != nullptr && scene->IsArchiveActivation() && scene->ArchiveSource() &&
        scene->ArchiveSource()->provider)
    {
        m_weatherArchiveFiles = true;
        m_weather.SetFileReader(PackagedWeather::ArchiveFiles(*scene->ArchiveSource()->provider));
    }

    const std::optional<WeatherSettings> settings = scene != nullptr && options.physicalSky ? scene->GetEffectiveWeather() :
        std::nullopt;
    static const std::vector<CloudLayerSettings> noLayers;
    const std::vector<CloudLayerSettings>& skyLayers = options.physicalSky ? options.physicalSky->cloudLayers : noLayers;
    // The sky clock the renderer will draw this frame at (SelectFrameEnvironment adds the same clamped frame time).
    const double skyClock = m_renderer.GetSkyTimeSeconds() + std::clamp(double(options.frameDeltaSeconds), 0.0, 0.25);
    // The Local weather tier is lit by the scene's sun (the last frame's; the direction toward it).
    const Vector3 travel = m_renderer.GetLastSunTravelDirection();

    if(travel.x != 0.0f || travel.y != 0.0f || travel.z != 0.0f)
    {
        m_weather.SetSceneSun(std::array<double, 3>{-double(travel.x), -double(travel.y), -double(travel.z)});
    }

    // A level's own clouds blend with the World's, so a World whose sky has no weather draws its clouds as pinned weather.
    static const WeatherSettings pinned = []
    {
        WeatherSettings value;
        value.mode = WeatherMode::Pinned;
        return value;
    }();
    const bool blendsSkies = m_anyOwnSky && scene != nullptr && scene->GetCompositeWorld() && options.physicalSky && !settings;
    const std::string previousProblem = m_weather.Problem();
    m_weather.Update(settings ? &*settings : blendsSkies ? &pinned : nullptr, skyLayers, options.frameDeltaSeconds, skyClock);

    if(m_weather.Problem() != previousProblem && !m_weather.Problem().empty())
    {
        Log::Error("Weather: " + m_weather.Problem());
    }

    ApplyWeatherTestStart(scene, travel.x != 0.0f || travel.y != 0.0f || travel.z != 0.0f);

    const std::shared_ptr<const Weather::RenderFrame> frame = m_weather.Frame();
    // A5 (DESIGN.md §6): simulated weather sets AIR's ambient wind, gusts and temperature from the ground at the World's origin (the
    // scenes are far smaller than the Local tier's 2 km cells). Pinned weather has no ground physics: AIR keeps the scene's values.
    if(!m_weather.SimulatedOutOfSight())
    {
        m_weatherAmbient = m_weather.Simulated() ? std::optional<Weather::GroundSample>(m_weather.DrawnAt(0.0, 0.0).ground) : std::nullopt;
    }

    UpdateWeatherHazeGate(options.frameDeltaSeconds);

    if(!frame || !options.physicalSky)
    {
        return;
    }

    options.physicalSky->cloudLayers = frame->layers;
    options.weather = frame;
    // Weather-aware exposure: simulated weather's cover overhead (pinned stacks: the renderer reads the layers).
    options.overheadCloudCover = m_weatherAmbient && m_weather.Simulated() ? m_weatherAmbient->totalCover : -1.0f;

    // A5 (DESIGN.md §6): the sky's aerosols follow the weather's humidity (scattering x ((1 - RH) / 0.5)^-0.6, as the haze) and its
    // mixed layer (the aerosol scale height), but only in steps: a change past 15% (or 250 m) rebuilds the sky's tables in the
    // background, never per frame.
    if(m_weatherAmbient)
    {
        const double humidity = std::clamp(double(m_weatherAmbient->relativeHumidity), 0.0, 0.98);
        const double wantedScale = std::clamp(std::pow((1.0 - humidity) / 0.5, -0.6), 0.6, 6.0);
        const double wantedHeight = std::clamp(std::round(double(m_weatherAmbient->boundaryLayerHeightMeters) / 250.0) * 0.25, 0.5, 3.0);

        if(std::abs(std::log(wantedScale / m_weatherAerosolScale)) > std::log(1.15) || std::abs(wantedHeight - m_weatherAerosolHeightKm) > 0.2)
        {
            m_weatherAerosolScale = wantedScale;
            m_weatherAerosolHeightKm = wantedHeight;
            options.physicalSkyUpdateRequest = true;
        }

        for(float& channel : options.physicalSky->mieScattering)
        {
            channel = (std::min)(float(double(channel) * m_weatherAerosolScale), PhysicalSkySettings::MaximumCoefficientPerMeter);
        }

        options.physicalSky->mieScaleHeightKm = float(m_weatherAerosolHeightKm);
    }
    else if(m_weatherAerosolScale != 1.0)
    {
        m_weatherAerosolScale = 1.0;
        m_weatherAerosolHeightKm = 1.2;
        options.physicalSkyUpdateRequest = true;
    }

    // A new layer list must publish even when the sky rebuilds only on demand.
    if(m_weather.Statistics().layerChanges != m_weatherLayerChanges)
    {
        m_weatherLayerChanges = m_weather.Statistics().layerChanges;
        options.physicalSkyUpdateRequest = true;
    }
}

std::optional<WindFrameRequest> Engine::BuildWindFrameRequest(const AirSimulationSettings& simulation, const AirResetKey& clockKey,
    bool paused)
{
    // ENGINE_WIND=0: no wind anywhere (the renderer then does no wind work and draws every mesh at rest). Read once.
    static const bool windDisabled = []
    {
        const char* setting = std::getenv("ENGINE_WIND");
        return setting != nullptr && std::string_view(setting) == "0";
    }();

    if(windDisabled || m_windOffForTesting)
    {
        return std::nullopt;
    }

    // Another scene or physics session starts the wind from clock 0 (as AIR starts from a fresh field), so a benchmark sees the
    // same wind every run.
    if(!m_windClockKey || *m_windClockKey != clockKey)
    {
        m_windClockKey = clockKey;
        m_windSeconds = 0.0;
        ++m_windClockIdentity;
    }

    // Long frames (a hitch, a breakpoint) advance the wind by at most a tenth of a second, so the springs never jump.
    const double delta = paused ? 0.0 : std::clamp(m_windStepForTesting.value_or(m_time.GetDeltaTime()), 0.0, 0.1);
    m_windSeconds += delta;

    WindFrameRequest request;
    request.ambientVelocity = simulation.ambientVelocity;
    request.gustStrength = simulation.gustStrength;

    if(m_weatherAmbient)
    {
        // The weather's 10 m wind; gusts from its boundary-layer turbulence (peaks about two standard deviations above the mean).
        request.ambientVelocity = WeatherAmbientVelocity(*m_weatherAmbient);
        const float speed = std::hypot(request.ambientVelocity.x, request.ambientVelocity.z);
        request.gustStrength = (std::min)(2.0f * m_weatherAmbient->gustMetersPerSecond / (std::max)(speed, 0.5f),
            AirSimulationSettings::MaximumGustStrength);
    }

    request.gustSize = simulation.gustSize;
    request.canopyShelter = simulation.canopyShelter;
    request.seconds = m_windSeconds;
    request.deltaSeconds = static_cast<float>(delta);
    // Fixed: the gusts are part of the scene's look, the same in the Editor, in benchmarks and in a packaged game.
    request.seed = 0x57494E44u;
    request.clockIdentity = m_windClockIdentity;
    return request;
}

void Engine::BuildAirFrameRequest(AirFrameRequest& request, const AirSimulationSettings& simulation, FileBackedDemoScene* scene,
    const Vector3& camera, double deltaSeconds, const AirRequestControls& controls)
{
    const auto settings = scene && scene->m_runtime ? scene->m_runtime->GetSceneSettings() : nullptr;
    const SceneDocument* document = settings.get();

    request.enabled = simulation.enabled;
    request.paused = controls.paused;
    request.maximumStepsPerFrame = simulation.maximumStepsPerFrame == 1 ? 1u : 2u;
    request.settings.ambientVelocity = m_weatherAmbient ? WeatherAmbientVelocity(*m_weatherAmbient) : simulation.ambientVelocity;
    request.solver.dampingRate = simulation.dampingRate;
    request.solver.maximumMotorSpeed = simulation.maximumMotorSpeed;

    // AIR.4F F4.5.1b: the active scene's air environment (its defaults without a scene document or block). R1.1: cooked from payload
    // 34, so archive activations and packaged games read it too.
    const AirEnvironmentSettings environment = document != nullptr ? EnvironmentView(*scene).airEnvironment.value_or(AirEnvironmentSettings{}) :
        AirEnvironmentSettings{};
    request.solver.ambientTemperature = environment.ambientTemperature;
    // AIR humidity H2: the scene's relative humidity while its weather is not simulated (the weather's below otherwise).
    request.solver.ambientRelativeHumidity = environment.relativeHumidity;

    // A5: the weather's 2 m temperature (inside the range the air environment allows). Follow-up item 6: and its humidity and
    // surface pressure (one-way, like the wind).
    if(m_weatherAmbient)
    {
        request.solver.ambientTemperature = std::clamp(m_weatherAmbient->temperatureK, AirEnvironmentSettings::MinimumAmbientTemperature,
            AirEnvironmentSettings::MaximumAmbientTemperature);
        request.solver.ambientRelativeHumidity = std::clamp(m_weatherAmbient->relativeHumidity, 0.0f, 1.0f);
        request.solver.ambientPressure = m_weatherAmbient->pressurePa;
    }
    request.solver.temperatureRelaxationTime = environment.relaxationTime;

    // AIR.4E.4 (experimental): the pressure projection, scene configuration (R1.1); its diagnostics only when the Editor shows them.
    request.pressure.enabled = simulation.pressureProjection;
    request.pressure.diagnostics = simulation.pressureProjection && simulation.enabled && controls.pressureDiagnostics;
    // AIR.4F.1b: buoyancy acts through the projection; AirField applies it only to projected steps.
    request.pressure.buoyancyGravity = simulation.buoyancy ? std::clamp(simulation.buoyancyGravity, 0.0f,
        AirSimulationSettings::MaximumBuoyancyGravity) : 0.0f;
    // AIR optimization report items 2 and 4: dormant air and the adaptive recovery budget, on in the Editor and games;
    // ENGINE_AIR_IDLE_OPTIMIZATIONS=0 turns both off (A/B measurement).
    {
        const char* idle = std::getenv("ENGINE_AIR_IDLE_OPTIMIZATIONS");
        const bool idleOptimizations = idle == nullptr || std::string_view(idle) != "0";
        request.solver.dormancy = idleOptimizations;
        request.pressure.adaptiveRecovery = idleOptimizations;
        // AIR solver restructure: ENGINE_AIR_LOCAL_RECOVERY_TIER=0 keeps local moving-solid updates at the full recovery budget (A/B).
        const char* localTier = std::getenv("ENGINE_AIR_LOCAL_RECOVERY_TIER");
        request.pressure.localRecoveryTier = localTier == nullptr || std::string_view(localTier) != "0";
        // AIR solver restructure: ENGINE_AIR_ADAPTIVE_O21=1 restores the O2.1 adaptive solves (minimum 2 cycles, 2 sweeps; A/B).
        const char* adaptiveO21 = std::getenv("ENGINE_AIR_ADAPTIVE_O21");

        if(adaptiveO21 != nullptr && std::string_view(adaptiveO21) == "1")
        {
            request.pressure.adaptiveMinimumCycles = 2;
            request.pressure.adaptiveSmoothingSweeps = 2;
        }
    }

    request.cameraPosition = camera;
    request.deltaSeconds = deltaSeconds;

    // AIR.3: the scene's Air Motors from this frame's presented poses (after physics publication), only while air runs. AIR.4F F2: the
    // scene's Mist Emitters, likewise. File and archive runtimes capture the same way.
    if(request.enabled && scene && scene->m_runtime)
    {
        FrameOrder::Enter(FrameOrder::Phase::AirCapture);
        scene->m_runtime->CaptureAirMotors(deltaSeconds, request.motors, m_worldPlay);
        scene->m_runtime->CaptureMistEmitters(request.mistEmitters, m_worldPlay);
    }
    else
    {
        request.motors.clear();
        request.mistEmitters.clear();
    }

    // AIR.4F: the mist exists (and its 64 MiB is allocated) only while an enabled emitter feeds it. AIR.4F.2d.4 Stage 2c.4: the
    // conservative transport is the default for projected steps (AirField keeps the advective one without the projection). Matter
    // MP3a (MD21): a Matter emitter making aerosols feeds it too (last frame's Matter input: Matter is published after this).
    request.mist.enabled = request.enabled && (!request.mistEmitters.empty() || m_renderer.MatterUsesAirSources());
    request.mist.paused = controls.mistPaused;
    request.mist.dissipationRate = simulation.mistDissipationRate;
    request.mist.conservativeTransport = controls.conservativeMistTransport;
    request.mist.forcedSubsteps = controls.forcedMistSubsteps;
    // AIR humidity H2 (decision HD6 a): the air carries water wherever its mist is on, unless the scene turns it off;
    // ENGINE_AIR_HUMIDITY=0 allocates nothing (the field exactly as before H2).
    {
        static const bool humiditySwitch = []
        {
            const char* value = std::getenv("ENGINE_AIR_HUMIDITY");
            return value == nullptr || std::string_view(value) != "0";
        }();
        request.mist.humidity = humiditySwitch && environment.humidity;
        // AIR humidity H3 (RC_Brief_H3_H4.md): the surface skin with the humidity, unless ENGINE_AIR_SURFACE_SKIN=0;
        // ENGINE_MATTER_LEGACY_CONDENSE=1 keeps Matter's own condensation rule (the skin then exchanges heat only). The switches are
        // read in AirField.cpp: Engine.cpp is at the object format's section limit in Release.
        request.mist.surfaceSkin = request.mist.humidity && AirField::SurfaceSkinAllowedByEnvironment();
        request.mist.skinCondense = !AirField::LegacyCondenseByEnvironment();
        // AIR humidity H4: evaporation from the faces unless ENGINE_AIR_SURFACE_EVAP=0.
        request.mist.skinEvaporate = AirField::SurfaceEvaporationByEnvironment();
    }

    BuildAirMovingSolidRequest(request.movingSolids, simulation, controls.diagnosticMovingSolids);
}

void Engine::BuildAirMovingSolidRequest(AirMovingSolidRequest& request, const AirSimulationSettings& simulation, bool diagnosticOverlay)
{
    // AIR.4F.3 diagnostic, kept by R1.5 for the studies' baselines: `diagnosticOverlay` (the Editor's ENGINE_AIR_MOVING_SOLIDS=1, Debug
    // builds only) turns the overlay on whatever the scene says and opts in every Dynamic and Kinematic body. Packaged frames pass false.

    // R1.5: the scene's moving-solid displacement (its AIR configuration, or the Play/simulation session override). The overlay carves
    // the published moving solids (the physics snapshot presented this frame) out of the air's fluid pieces with the validated F1a.3
    // pressure path (obstacle bits, local hierarchy updates, topology check and relabel fallback, warm starts, GPU recovery), and the
    // F2b coupling. Warm pressure stays coupled to it (AirField: warmPressure = movingSolids.enabled).
    const bool authored = simulation.enabled && simulation.movingSolids;
    const bool overlay = authored || diagnosticOverlay;
    request.enabled = overlay;
    request.solids.clear();

    // Participation is applied once per physics session (Physics Simulation and Play share the controller): when a session starts
    // with the overlay on, or when the overlay turns on during one (a session override). Character Controllers always publish. The
    // authored policy admits bodies by MovingSolidParticipation.h; the diagnostic admits every movable body. Opting in starts a new
    // motion epoch (a discontinuity); the first publication is the next one. A new session (another scene, or Stop and Play) has a
    // new generation, so nothing of an earlier session's participation carries over.
    const std::uint64_t physicsGeneration = m_physicsSimulation.GetSessionGeneration();

    if(overlay && m_physicsSimulation.GetState() == PhysicsSimulationController::State::Active &&
        physicsGeneration != 0 && physicsGeneration != m_movingSolidOptInGeneration)
    {
        std::string participationError;
        std::vector<std::string> participants;
        const bool applied = diagnosticOverlay ?
            m_physicsSimulation.SetAllMovableBodiesParticipating(physicsGeneration, participationError) :
            m_physicsSimulation.ApplyMovingSolidParticipationPolicy(physicsGeneration, participants, participationError);

        if(!applied)
        {
            Log::Warning("AIR moving solids: bodies could not join the overlay: " + participationError);
        }
        else if(!diagnosticOverlay)
        {
            Log::Info("AIR moving solids: " + std::to_string(participants.size()) +
                " bodies participate by the scene's policy (Character Controllers always).");
        }

        m_movingSolidOptInGeneration = physicsGeneration;
    }

    const auto movingSolids = overlay ? m_physicsSimulation.GetPublishedMovingSolids() : nullptr;
    // AIR.4F.3 F2b.5: the snapshot's session and step, so AIR takes one physics step of motion per AIR step.
    request.physicsSession = movingSolids ? movingSolids->GetSessionGeneration() : 0;
    request.physicsStep = movingSolids ? movingSolids->GetCompletedSteps() : 0;

    if(!movingSolids)
    {
        return;
    }

    for(const Physics::MovingSolidEntry& entry : movingSolids->GetEntries())
    {
        AirMovingSolid solid;
        solid.objectID = entry.objectID;
        solid.motionEpoch = entry.motionEpoch;
        solid.shape = entry.shape.type == Physics::ColliderType::Sphere ? AirMovingSolidShape::Sphere :
            (entry.shape.type == Physics::ColliderType::Capsule ? AirMovingSolidShape::Capsule : AirMovingSolidShape::Box);
        solid.position = entry.pose.position;
        solid.orientation = {entry.pose.orientation.x, entry.pose.orientation.y, entry.pose.orientation.z, entry.pose.orientation.w};
        solid.center = entry.shape.center;
        solid.halfExtents = entry.shape.halfExtents;
        solid.lowerCenter = entry.shape.lowerCenter;
        solid.upperCenter = entry.shape.upperCenter;
        solid.radius = entry.shape.radius;
        // AIR.4F.3 F2b.2a: the pose at the start of the latest physics step, for frames with several AIR steps.
        solid.hasPrevious = !entry.discontinuous;
        solid.previousPosition = entry.previousPose.position;
        solid.previousOrientation = {entry.previousPose.orientation.x, entry.previousPose.orientation.y,
            entry.previousPose.orientation.z, entry.previousPose.orientation.w};
        request.solids.push_back(std::move(solid));
    }
}

void Engine::ReportPackagedVoxelResidency(std::uint64_t residencyScene)
{
    // A new admitted scene runtime starts a new report; identity 0 (not admitted, or no bake) is never reported.
    if(residencyScene != m_packagedResidencyReportScene)
    {
        m_packagedResidencyReportScene = residencyScene;
        m_packagedResidencySettledReported = false;
        m_packagedResidencyStarted = std::chrono::steady_clock::now();
    }

    const bool settled = m_voxelResidency.IsSettled() && m_renderer.GetVoxelWorldBinding().valid != 0;

    if(residencyScene == 0 || m_packagedResidencySettledReported || !settled)
    {
        return;
    }

    m_packagedResidencySettledReported = true;
    const double milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - m_packagedResidencyStarted).count();
    const VoxelResidencyController::Statistics& controller = m_voxelResidency.GetStatistics();
    const VoxelResidencyResources::Statistics storage = m_renderer.GetVoxelResidencyStatistics();
    Log::Info("R1.4c: packaged voxel residency settled " + std::to_string(milliseconds) + " ms after the scene's first residency frame: " +
        std::to_string(controller.regionsPublished) + " regions published (" + std::to_string(controller.regionsDecoded) + " decoded), " +
        std::to_string(storage.brickChunks) + " brick and " + std::to_string(storage.indexChunks) + " index chunks, " +
        std::to_string(storage.bytesUploaded) + " bytes uploaded, window " + std::to_string(m_renderer.GetVoxelWorldBinding().window) + ".");
}

void Engine::ReportPackagedVoxelResidencyTotals() const
{
    const VoxelResidencyController::Statistics& controller = m_voxelResidency.GetStatistics();
    const VoxelResidencyResources::Statistics storage = m_renderer.GetVoxelResidencyStatistics();
    Log::Info("R1.4c: packaged voxel residency totals: " + std::to_string(controller.manifestsDecoded) + " manifests and " +
        std::to_string(controller.regionsDecoded) + " regions decoded, " + std::to_string(controller.regionsPublished) + " published, " +
        std::to_string(controller.regionsEvicted) + " evicted, " + std::to_string(controller.resultsDropped) + " results dropped, " +
        std::to_string(controller.loadFailures) + " load failures, " + std::to_string(controller.tablesSet) + " tables; storage " +
        std::to_string(storage.brickChunks) + " brick and " + std::to_string(storage.indexChunks) + " index chunks, " +
        std::to_string(storage.bytesUploaded) + " bytes uploaded, " + std::to_string(storage.retiredBuffers) + " buffers awaiting retirement; " +
        "AIR steps in the latest frame " + std::to_string(m_renderer.GetAirStepCount()) + ", air binding " +
        (m_renderer.GetAirFieldBinding().valid != 0 ? "valid" : "invalid") + ".");
}

void Engine::PreparePackagedAir(const FileBackedDemoScene& scene)
{
    if(m_startup.mode != EngineStartup::Mode::PackagedRuntime || !scene.m_runtime || !scene.IsArchiveActivation() ||
        m_renderer.IsAirFieldInitialized())
    {
        return;
    }

    const std::uint64_t runtimeIdentity = scene.GetRuntimeIdentity();
    const AirSimulationSettings cooked = ResolveAirSimulation(scene.m_runtime->GetSceneSettings().get(), std::nullopt);

    if(!cooked.enabled || m_packagedAirPreparedScene == runtimeIdentity)
    {
        return;
    }

    m_packagedAirPreparedScene = runtimeIdentity;

    // Build Game archives the three noise volumes with AIR (decision D5). One that cannot be read is passed empty: the mist pass then
    // warns and draws without that detail, as the Editor does for a missing loose file.
    std::array<std::vector<std::byte>, 3> noise;

    for(std::size_t index = 0; index < noise.size(); ++index)
    {
        const PackagedBootstrap::MistNoise volume = PackagedBootstrap::MistNoiseVolumes[index];

        try
        {
            noise[index] = scene.ArchiveSource()->provider->ReadEntry(PackagedBootstrap::MistNoiseID(volume), EngineAssetPak::Type::Resource,
                PackagedBootstrap::MistNoisePayloadVersion, PackagedBootstrap::MaximumMistNoiseBytes);
        }
        catch(const std::exception& exception)
        {
            Log::Warning(std::string("Packaged AIR: the mist noise ") + PackagedBootstrap::MistNoiseFileName(volume) +
                " is unavailable: " + exception.what());
        }
    }

    if(!m_renderer.InitializePackagedAir(noise[0], noise[1], noise[2], &m_packagedAirInitialization))
    {
        Log::Error("Packaged AIR could not be initialized; the scene runs without AIR.");
    }
}

void Engine::FollowAirScene(const AirResetKey& key)
{
    if(key == m_airResetKey)
    {
        return;
    }

    m_renderer.ResetAirField();
    m_airResetKey = key;
    StreamingTelemetry::Add(StreamingTelemetry::Metric::AirResets, 1);
}

void Engine::ReportPackagedLightingMode(double renderMilliseconds)
{
    const LightingModeTransitionStatus& status = m_renderer.GetLightingModeTransitionStatus();
    const RendererLightingMode requested = m_packagedRenderingConfiguration.lightingMode;
    std::string report = std::string("Requested: ") + DescribeLightingMode(requested) +
        " | Effective: " + DescribeLightingMode(status.active);
    // The requested mode is not rendering yet only because it is still being prepared: reported, but not a warning.
    bool preparing = false;

    if(status.active != requested)
    {
        switch(status.stage)
        {
        // Not a failure: the requested mode is still being prepared, off the render thread until activation.
        case LightingModeTransitionStage::Queued:
        case LightingModeTransitionStage::Compiling:
            report += " | Preparing: shader libraries";
            preparing = true;
            break;
        case LightingModeTransitionStage::PreparingPipelines:
            report += " | Preparing: DXR pipelines (background)";
            preparing = true;
            break;
        case LightingModeTransitionStage::CreatingPipeline:
        case LightingModeTransitionStage::InitializingResources:
        case LightingModeTransitionStage::ReadyToActivate:
            report += " | Preparing: activating";
            preparing = true;
            break;
        default:
        {
            // The packaged runtime prepares its whole configuration before it switches (ConfigurationPreparation). Until
            // then the renderer is not asked for the mode at all, so its own transition is idle and holds no reason.
            const ConfigurationPreparationStatus& preparation = m_renderer.GetConfigurationPreparationStatus();

            if(preparation.pending && preparation.state == ConfigurationPreparationState::Preparing)
            {
                // The detail reads "<what> preparing"; the label already says that.
                std::string waitingFor = preparation.detail.empty() ? "the rendering configuration" : preparation.detail;
                const std::string suffix = " preparing";

                if(waitingFor.size() > suffix.size() &&
                    waitingFor.compare(waitingFor.size() - suffix.size(), suffix.size(), suffix) == 0)
                {
                    waitingFor.erase(waitingFor.size() - suffix.size());
                }

                report += " | Preparing: " + waitingFor;
                preparing = true;
            }
            else if(preparation.pending && preparation.state == ConfigurationPreparationState::Failed &&
                !preparation.detail.empty())
            {
                report += " | Reason: " + preparation.detail;
            }
            else
            {
                report += " | Reason: " + (status.diagnostic.empty() ?
                    std::string("the renderer reported no reason") : status.diagnostic);
            }

            break;
        }
        }
    }

    const PathTraceReferenceStatus& pathTrace = m_renderer.GetPathTraceReferenceStatus();

    if(IsRasterPrimaryReSTIRMode(status.active))
    {
        // PS.5F: the effective denoiser, and the requested one while it prepares or after it failed. R-45: the configuration's
        // denoiser is Ray Reconstruction; a frame it did not evaluate presented through the Engine stages.
        const std::string failure = m_renderer.GetPathTraceDenoiserFailure();
        const PathTraceDenoiserMode effectiveDenoiser = m_renderer.GetPathTraceDenoiserMode();
        const PathTraceDenoiserMode requestedDenoiser = m_packagedRenderingConfiguration.denoiser;
        const bool rayReconstructionActive = m_renderer.IsRayReconstructionActiveLastFrame();
        report += std::string(" | Denoiser: ") +
            (rayReconstructionActive ? "DLSS Ray Reconstruction" : effectiveDenoiser == PathTraceDenoiserMode::RayReconstruction ?
            "none this frame (Ray Reconstruction not evaluated)" : DescribeDenoiser(effectiveDenoiser));

        if(effectiveDenoiser != requestedDenoiser)
        {
            const std::string& preparation = m_renderer.GetDenoiserPreparation();
            const std::string reason = !failure.empty() ? "unavailable: " + failure :
                preparation.empty() ? std::string("preparing") : preparation;
            report += std::string(" (requested ") + DescribeDenoiser(requestedDenoiser) + "; " + reason + ")";
        }
        else if(!failure.empty())
        {
            report += " (unavailable: " + failure + ")";
        }
        // The ReSTIR DI direct pass is a compute shader with inline RayQuery visibility.
        report += std::string(" | Visibility: Compute (inline RayQuery) direct, ") +
            (pathTrace.secondaryShadowRayQueryActive ? "RayQuery" : "TraceRay") + " secondary";

        // PS.5C: the saved PSR mode against the replacement chain that actually ran.
        const PathTraceReferenceSettings& requestedPathTrace = m_packagedRenderingConfiguration.pathTrace;
        const Renderer::PsrStatus& psr = m_renderer.GetPsrStatus();
        const auto chainName = [](std::uint32_t chain)
        {
            return chain == 0 ? "Off" : chain == 1 ? "single-bounce" : "two-bounce";
        };
        report += std::string(" | PSR: ") + chainName(psr.activeChain);

        if(requestedPathTrace.primarySurfaceReplacementInPlace &&
            psr.activeChain != requestedPathTrace.primarySurfaceReplacementChain)
        {
            // The renderer renders two-bounce PSR as single-bounce below max path depth 3 without a status.
            const std::string reason = !psr.unavailable.empty() ? psr.unavailable :
                requestedPathTrace.primarySurfaceReplacementChain >= 2u && requestedPathTrace.maxPathDepth < 3u ?
                "two-bounce needs max path depth 3 or more" : "";
            report += std::string(" (requested ") + chainName(requestedPathTrace.primarySurfaceReplacementChain) +
                (reason.empty() ? std::string(")") : "; " + reason + ")");
        }

        // PS.5D: SHARC is on only while its cache exists and the last frame rendered with cached radiance.
        const SharcStatus& sharc = m_renderer.GetSharcStatus();
        report += std::string(" | SHARC: ") + (sharc.active ? "on" : "off");

        if(m_packagedRenderingConfiguration.sharc.enabled && !sharc.active)
        {
            report += " (requested; " + (sharc.preparation.empty() ? std::string("not rendering with the cache yet") :
                sharc.preparation) + ")";
        }

        AppendPackagedDlssStatus(m_renderer, m_packagedRenderingConfiguration, report);

        // Cooked-game port: a saved Ray Reconstruction request that did not denoise the last frame, and why.
        if(m_packagedRenderingConfiguration.rayReconstructionRequested && !rayReconstructionActive)
        {
            const DlssRayReconstructionStatus& rayReconstruction = m_renderer.GetDlssStatus().rayReconstruction;
            const std::string reason = !m_renderer.GetRayReconstructionFailure().empty() ?
                m_renderer.GetRayReconstructionFailure() :
                rayReconstruction.availability != DlssRayReconstructionAvailability::Available ?
                std::string(DlssRayReconstructionAvailabilityName(rayReconstruction.availability)) + ": " +
                rayReconstruction.detail : std::string("waiting for an eligible frame");
            report += " | Ray Reconstruction: off (requested; " + reason + ")";
        }
    }
    else if(status.active == RendererLightingMode::PathTracedReference)
    {
        report += std::string(" | Visibility: ") + (pathTrace.secondaryShadowRayQueryActive ? "RayQuery" : "TraceRay") +
            " secondary";
    }

    // PS.5F: every mode presents through the saved tone mapper.
    report += std::string(" | Tone map: ") +
        (m_packagedRenderingConfiguration.toneMapOperator == ToneMapOperator::GT7 ? "GT7" : "AgX");

    // Cooked-game port: DLSS Frame Generation when saved, with why the last frame had no generated frame.
    if(IsFrameGenerationRequested(m_packagedRenderingSettings))
    {
        const DlssFrameGenerationStatus& frameGeneration = m_renderer.GetDlssStatus().frameGeneration;
        std::string reason;

        if(m_renderer.IsFrameGenerationActiveLastFrame())
        {
            report += " | Frame Generation: on";
        }
        else
        {
            if(frameGeneration.availability != DlssFrameGenerationAvailability::Available)
            {
                reason = std::string(DlssFrameGenerationAvailabilityName(frameGeneration.availability)) + ": " +
                    frameGeneration.detail;
            }
            else if(!m_renderer.IsFrameGenerationPresentationActive())
            {
                reason = "its present path is not running";
            }
            else if(!m_renderer.GetFrameGenerationInactiveReason().empty())
            {
                reason = m_renderer.GetFrameGenerationInactiveReason();
            }
            else
            {
                reason = "waiting for a frame to generate from";
            }

            report += " | Frame Generation: off (requested; " + reason + ")";
        }
    }

    // NVIDIA Reflex when the cooked settings ask for it (Frame Generation turns it on).
    const ReflexStatus& reflex = m_renderer.GetReflexStatus();

    if(reflex.requested != ReflexMode::Off)
    {
        report += " | Reflex: " + DescribeReflexStatus(reflex);
    }

    const double sinceStart = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - m_initializationStarted).count();

    // Once: the first frame whose path-traced image holds a sample of the requested mode.
    if(!m_packagedFirstPathTraceImageLogged && status.active == requested && requested != RendererLightingMode::Legacy &&
        pathTrace.activeLastFrame && pathTrace.accumulatedSamples > 0)
    {
        m_packagedFirstPathTraceImageLogged = true;
        Log::Info("Packaged " + std::string(DescribeLightingMode(requested)) + ": first image after " +
            std::to_string(sinceStart) + " ms from startup.");
    }

    if(report == m_packagedLightingReport)
    {
        return;
    }

    m_packagedLightingReport = report;
    const std::string timing = " (" + std::to_string(sinceStart) + " ms from startup; this frame's Render " +
        std::to_string(renderMilliseconds) + " ms)";

    if((status.active == requested || preparing) && report.find("unavailable") == std::string::npos)
    {
        Log::Info("Packaged lighting mode: " + report + timing);
    }
    else
    {
        Log::Warning("Packaged lighting mode: " + report + timing);
    }
}

bool Engine::InitializeInitialScene(InitialScene scene)
{
    if(m_startup.mode == EngineStartup::Mode::PackagedRuntime)
    {
        Log::Error("Packaged runtime selects its scene from the archive.");
        return false;
    }

    const SceneSource source = scene == InitialScene::CleanUnsaved ? SceneSource::CleanUnsaved : SceneSource::SphereGridDemo;
    return InitializeScene(source);
}

// Phase 1: window, timing, renderer, shader library, demo shaders and window events. Nothing
// here reads a project, registry or scene; packaged preflight validates its archive first.
// On success the Engine is in the no-project, no-scene state.
bool Engine::InitializeProjectIndependent(const EngineStartup& startup)
{
    ENGINE_ASSERT(m_state == EngineState::Uninitialized);

    if(m_state != EngineState::Uninitialized)
    {
        Log::Error("Project-independent initialization requires an uninitialized Engine.");
        return false;
    }

    m_initializationStarted = std::chrono::steady_clock::now();
    const TransitionTiming::Scope phaseTiming("Engine::InitializeProjectIndependent", 0.0, TransitionTiming::Startup);
    m_startup=startup;
    const bool packaged=startup.mode==EngineStartup::Mode::PackagedRuntime;
    std::vector<std::byte> shaderBytes;
    std::vector<std::byte> materialTableBytes;
    std::optional<HDRImageData> environmentImage;
    std::string environmentIdentity;
    if(packaged)
    {
        const TransitionTiming::Scope preflightTiming("Packaged preflight (archive, shaders, environment, settings)", 0.0,
            TransitionTiming::Startup);

        try
        {
            if(!startup.sceneID || startup.width==0 || startup.height==0 || startup.width>8192 || startup.height>8192)
                throw std::runtime_error("Packaged startup requires a scene ID and dimensions in 1..8192.");
            m_startupArchive=CookedScene::OpenArchive(startup.toc,startup.pak,*startup.sceneID,{},CookedScene::WorldContent::WorldOnly);
            if(!m_startupArchive->provider->ArchiveEntry(PackagedBootstrap::ShaderID())) throw std::runtime_error("Missing required packaged shader bootstrap entry 00000000-0000-0000-0000-000000000035.");
            environmentImage=CookedEnvironment::ReadArchive(*m_startupArchive);
            environmentIdentity=CookedEnvironment::ArchiveIdentity(*m_startupArchive);
            shaderBytes=m_startupArchive->provider->ReadEntry(PackagedBootstrap::ShaderID(),EngineAssetPak::Type::Shader,1,ShaderLibrary::MaximumBootstrapBytes);
            ShaderLibrary validation;
            if(!validation.InitializePackaged(shaderBytes)) throw std::runtime_error("Invalid packaged shader bootstrap.");
            validation.Shutdown();

            // Optional: archives built before RTXPT.1A.2 have no material tables; the renderer then keeps
            // path tracing unavailable. A present entry is read strictly and validated by the renderer.
            if(m_startupArchive->provider->ArchiveEntry(PackagedBootstrap::MaterialTablesID()))
            {
                materialTableBytes = m_startupArchive->provider->ReadEntry(PackagedBootstrap::MaterialTablesID(),
                    EngineAssetPak::Type::Resource, PackagedBootstrap::MaterialTablesPayloadVersion,
                    MaterialTables::MaximumFileBytes);
            }

            // PS.4: the cooked Project Settings. Missing (an older archive) or invalid entries render the default
            // Legacy configuration; an entry from a newer Engine throws and fails preflight.
            const auto rendering = PackagedRenderingSettings::Admit(
                m_startupArchive->provider->ArchiveEntry(PackagedRenderingSettings::ID()), [&]()
                {
                    return m_startupArchive->provider->ReadEntry(PackagedRenderingSettings::ID(),
                        EngineAssetPak::Type::Resource, PackagedRenderingSettings::PayloadVersion,
                        PackagedRenderingSettings::MaximumPayloadBytes);
                });

            for(const auto& warning : rendering.warnings)
            {
                Log::Warning("Packaged rendering settings: " + warning);
            }

            m_packagedRequestedLightingMode = rendering.rendering.lightingMode;
            m_packagedRenderingSettings = rendering.rendering;
            m_packagedRenderingConfiguration = ResolveRenderingConfiguration(rendering.rendering);
            // The cooked shaders were compiled for the cooked working color space; the CPU conversions follow it.
            LatchWorkingColorSpace(rendering.rendering);
            Log::Info("Packaged rendering settings: " + std::string(PackagedRenderingSettings::Describe(rendering.source)) +
                "; requested " + std::string(ToSerializedName(rendering.rendering.lightingMode)) + " lighting, " +
                std::string(ToSerializedName(rendering.rendering.toneMapper)) + " tonemapper.");
        }
        catch(const std::exception& e) { Log::Error(std::string("Packaged preflight failed: ")+e.what()); return false; }
        m_windowProperties.width=startup.width; m_windowProperties.height=startup.height;
        m_windowProperties.title=startup.gameTitle.empty() ? "Engine Packaged Runtime" : startup.gameTitle;
        m_texturePreparation.RestrictToArchive(); m_meshPreparation.RestrictToArchive();
    }

    if(packaged && m_activeProject)
    {
        Log::Error("Packaged runtime cannot open a loose project.");
        return false;
    }

    bool windowCreated = false;

    {
        const TransitionTiming::Scope windowTiming("Window creation", 0.0, TransitionTiming::Startup);
        windowCreated = m_window.Initialize(m_windowProperties);
    }

    if (!windowCreated)
    {
        Log::Error("Failed to initialize window.");
        return false;
    }

    m_windowInitialized=true;
    m_time.Initialize();
    // Atmosphere S-20: gameplay scripts read and steer the weather.
    m_gameRuntime.SetWeatherService(&m_weatherScripts);
    m_gameRuntime.SetMatterService(&m_matterScripts);
    m_gameRuntime.SetLevelService(&m_levelScripts);
    m_gameRuntime.SetSaveService(&m_gameSaves);

    const std::filesystem::path executableDirectory = packaged ? std::filesystem::path{} : WindowsWindow::GetExecutableDirectory();

    const std::filesystem::path assetRoot = packaged ? std::filesystem::path{} : executableDirectory / "assets";

    // M0c.4 Stage 4.4: the configuration is already known for a packaged game (its cooked settings, from preflight) and for
    // a project opened from the command line (its saved settings); the renderer starts preparing it during initialization.
    // A Project Browser selection starts it in InitializeProject instead.
    std::optional<RenderingConfiguration> initialConfiguration;

    if(packaged)
    {
        initialConfiguration = m_packagedRenderingConfiguration;
    }
    else if(m_activeProject)
    {
        initialConfiguration = ResolveRenderingConfiguration(GetActiveProject().GetProjectSettings().settings.rendering);
    }

    // Physical sky S4: the HDRI sky quality (Project Settings, Rendering > Sky; cooked into packaged games) sizes its background
    // slot, allocated once when the scene renderer initializes. A Project Browser start sets it in InitializeProject.
    const auto applySkySizes = [&](const SkyRenderingSettings& sky)
    {
        m_renderer.SetSkyResourceSizes(SkyEnvironmentWidth(sky.environmentResolution), SkyCubeSize(sky.reflectionCubeSize),
            HdriSkyBackgroundWidth(sky.hdriQuality));
    };

    if(packaged)
    {
        applySkySizes(m_packagedRenderingSettings.sky);
    }
    else if(m_activeProject)
    {
        applySkySizes(GetActiveProject().GetProjectSettings().settings.rendering.sky);
        RayClusters::Request(GetActiveProject().GetProjectSettings().settings.rendering.levelsOfDetail.megaGeometry);
        // Before the scene renderer compiles a shader: the project's working color space holds for the run.
        LatchWorkingColorSpace(GetActiveProject().GetProjectSettings().settings.rendering);
    }

    m_rendererAttempted=true;
    const auto rendererStarted = std::chrono::steady_clock::now();
    bool rendererInitialized = false;

    {
        const TransitionTiming::Scope rendererTiming("Renderer::Initialize", 0.0, TransitionTiming::Startup);
        rendererInitialized = m_renderer.Initialize(m_window.GetNativeHandle(), m_window.GetWidth(), m_window.GetHeight(),
            assetRoot, shaderBytes, environmentImage ? &*environmentImage : nullptr, environmentIdentity,
            startup.projectBrowserWorkflow, materialTableBytes, initialConfiguration ? &*initialConfiguration : nullptr,
            // M0c.5 Stage 5.1: only the Project Browser starts without a project; InitializeProject completes the renderer.
            !packaged && startup.projectBrowserWorkflow && !m_activeProject,
            // M0c.5 Stages 5.2/5.3: a project workflow start (neutral bootstrap; AIR, volumetrics and Legacy on first use).
            !packaged && startup.projectBrowserWorkflow);
    }

    if(!rendererInitialized)
    {
        Log::Error("Failed to initialize renderer.");
        return false;
    }

    if(packaged)
    {
        Log::Info("Packaged renderer initialized in " + std::to_string(std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - rendererStarted).count()) + " ms.");
    }

    // M0c.4 Stage 4.0: readiness tracing is opt-in diagnostics.
    if(std::getenv("ENGINE_DIAG_READINESS"))
    {
        m_readinessTrace = std::make_unique<ConfigurationReadinessTrace>();
        Log::Info("Configuration readiness tracing enabled (ENGINE_DIAG_READINESS).");
    }

    // M0b.1 P2: Editor memory sampling, from the frame loop until Shutdown stops it before the device is released.
    if(!packaged)
    {
        const TransitionTiming::Scope monitorTiming("MemoryMonitor::Start", 0.0, TransitionTiming::Startup);
        MemoryMonitor::Start(m_renderer.GetDevice());
    }

    // Diagnostics only: the Editor records its phases when the frame-hitch report is enabled.
    m_editor.SetPhaseTimingEnabled(m_renderer.IsFrameHitchLoggingEnabled());

    // One-time descriptor budget baseline before any scene, mesh or thumbnail allocation: the UI, plus the scene renderer's
    // passes, targets, LUTs and environment except in the Project Browser (M0c.5 Stage 5.1: initialized at selection).
    const auto descriptors = m_renderer.GetResourceDescriptorStatistics();
    Log::Info("Descriptor heap baseline after renderer initialization: " + std::to_string(descriptors.allocated) +
        " of " + std::to_string(descriptors.capacity) + " CBV/SRV/UAV descriptors in use.");

    // Audio.1A: project-independent, and before any scene or gameplay. A failure is logged and reported by the
    // audio status; it never stops Engine from starting.
    if(startup.mode == EngineStartup::Mode::ArchiveDiagnostic)
    {
        m_audio.Disable("archive diagnostics do not start audio");
    }
    else
    {
        const TransitionTiming::Scope audioTiming("Audio initialization", 0.0, TransitionTiming::Startup);
        Audio::InitializeOptions audioOptions;
#if !defined(NDEBUG) && defined(ENGINE_HAS_VERIFICATION)
        // M10.6, verification builds only: FMOD's no-sound output, so measurements do not depend on the machine's audio device.
        audioOptions.noSoundOutput = std::getenv("ENGINE_DIAG_AUDIO_NOSOUND") != nullptr;
#endif
        m_audio.Initialize(audioOptions);
    }

    // Audio.1C: gameplay audio sessions borrow the process's AudioSystem. Shutdown stops gameplay (ending its
    // session) before m_audio shuts down, so no session outlives the system it uses.
    m_gameRuntime.SetAudioSystem(&m_audio);
    // Audio.2B: the Audio Source inspector lists and checks events of the project's loaded banks.
    m_editor.SetAudioSystem(&m_audio);
    m_editor.SetWeatherSystem(&m_weather);
    m_editor.SetBackgroundTasks(&m_backgroundTasks);
    m_editor.SetAcousticGeometryReadiness([this](const FileBackedDemoScene& scene)
    {
        return DescribeAcousticGeometryReadiness(scene);
    });
    m_editor.SetPathingStatusProvider([this](std::string_view objectID)
    {
        return m_gameRuntime.IsActive() ? m_gameRuntime.GetAudioSession().GetSourcePathingStatus(objectID) : std::nullopt;
    });
    m_editor.SetCollisionDataProvider([this](const std::string& meshReference, Physics::ColliderType type, std::int32_t level)
    {
        return FindCollisionData(meshReference, type, level);
    });
    // Threads: a click on a cable's cell selects its Thread Set.
    m_editor.SetRuntimeSlotOwner([this](size_t slot) -> size_t
    {
        const auto* scene = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
        const auto owner = scene && scene->m_runtime ? m_threadCells.OwnerRenderSlot(*scene->m_runtime, slot) : std::nullopt;
        return owner ? *owner : (std::numeric_limits<size_t>::max)();
    });
    m_editor.SetStandInLevel([this](size_t slot) -> std::optional<size_t>
    {
        const auto* scene = m_demoSceneManager.TryGetActiveScene();
        const bool shown = scene && slot < scene->GetScene().GetSlots().Count() && scene->GetScene().IsSlotRendered(slot);
        return shown ? m_levelProxies.LevelOfSlot(slot) : std::nullopt;
    });

    if(packaged)
    {
        const TransitionTiming::Scope banksTiming("Packaged audio banks", 0.0, TransitionTiming::Startup);
        LoadPackagedAudioBanks();
    }

    // M5: the cooked opacity micromaps, looked up by content key when masked instances first need them (the archive is
    // released once its scene is active, so they are read now). Without them masked meshes keep the exact alpha test.
    if(packaged && m_startupArchive && m_startupArchive->provider->ArchiveEntry(PackagedOpacityMicromaps::ID()))
    {
        try
        {
            m_renderer.AddShippedOpacityMicromaps(PackagedOpacityMicromaps::Decode(m_startupArchive->provider->ReadEntry(
                PackagedOpacityMicromaps::ID(), EngineAssetPak::Type::Resource, PackagedOpacityMicromaps::PayloadVersion,
                PackagedOpacityMicromaps::MaximumPayloadBytes)));
        }
        catch(const std::exception& exception)
        {
            Log::Warning(std::string("Packaged opacity micromaps not loaded: ") + exception.what());
        }
    }

    Log::Info(packaged ? "Initializing archived scene." : "Project-independent Editor services initialized.");

    {
        const TransitionTiming::Scope demoShaderTiming("Demo shaders (Triangle.hlsl)", 0.0, TransitionTiming::Startup);
        ShaderDescription vertexShaderDescription{};

        vertexShaderDescription.path = "Triangle.hlsl";
        vertexShaderDescription.entryPoint = "VSMain";
        vertexShaderDescription.stage = ShaderStage::Vertex;

        m_demoVertexShader = m_renderer.GetShaderLibrary().Load(vertexShaderDescription);

        if (!m_demoVertexShader)
        {
            Log::Error("Failed to load demo vertex shader.");

            return false;
        }

        ShaderDescription pixelShaderDescription{};
        pixelShaderDescription.path = "Triangle.hlsl";

        pixelShaderDescription.entryPoint = "PSMain";
        pixelShaderDescription.stage = ShaderStage::Pixel;

        m_demoPixelShader = m_renderer.GetShaderLibrary().Load(pixelShaderDescription);

        if(!m_demoPixelShader)
        {
            Log::Error("Failed to load demo pixel shader.");

            return false;
        }
    }

    m_window.SetEventCallback(
        [this](const Event& event)
        {
            if(m_window.ShouldClose())
            {
                return;
            }

            switch(event.type)
            {
            case EventType::WindowResized:
                m_window.SetSize(event.width, event.height);

                if(event.width > 0 && event.height > 0)
                {
                    m_demoSceneManager.SetAspectRatio(static_cast<float>(event.width) /

                                                      static_cast<float>(event.height));
                }

                if(!m_renderer.Resize(event.width, event.height) ||
                    (m_startup.mode==EngineStartup::Mode::PackagedRuntime &&
                        !m_renderer.ResizeScene(event.width, event.height)))
                {
                    Log::Error("Renderer resize failed; requesting application shutdown.");

                    m_window.Close();
                }

                break;
            case EventType::WindowClose:

                // Unverified ownership: close without the save gate, since no project write is allowed.
                if(m_state != EngineState::Running || m_startup.mode == EngineStartup::Mode::PackagedRuntime ||
                    m_projectOwnershipLost || m_editor.RequestApplicationClose())
                {
                    m_window.Close();
                }

                break;
            case EventType::FocusLost:
                // Held keys would otherwise stay down forever (gameplay movement included).
                m_input.Clear();
                // The window already freed the cursor; only a click on the game view takes it back.
                m_gameCursorReleased = m_gameRuntime.WantsCursorLock();
                break;
            case EventType::MouseRawMoved:
                m_input.AddRawMouseDelta(event.mouseX, event.mouseY);
                break;
            case EventType::KeyPressed:
                m_input.SetKeyState(event.code, true);

                break;
            case EventType::KeyReleased:
                m_input.SetKeyState(event.code, false);
                break;
            case EventType::MouseButtonPressed:
                m_input.SetMouseButtonState(event.code, true);
                break;
            case EventType::MouseButtonReleased:
                m_input.SetMouseButtonState(event.code, false);
                break;
            case EventType::MouseMoved:
                m_input.SetMousePosition(event.mouseX, event.mouseY);
                break;
            case EventType::MouseScrolled:
                m_input.SetScroll(event.scrollX, event.scrollY);
                break;
            }
        });

    // Global personal preferences need no project, so they apply before one is chosen.
    {
        const TransitionTiming::Scope preferencesTiming("Editor preferences and ImGui settings", 0.0, TransitionTiming::Startup);
        LoadEditorPreferences();
        ConfigureImGuiSettingsLocation();
    }

    m_state = EngineState::ProjectIndependent;
    return true;
}

// Phase 2: the authoritative project context, loose-project storage (recovery, registry,
// reconciliation) and project-bound Editor/scene-manager configuration. No scene exists yet.
bool Engine::InitializeProject()
{
    const TransitionTiming::Scope projectTiming("Engine::InitializeProject", 0.0, TransitionTiming::Startup);

    if(m_state != EngineState::ProjectIndependent || m_startup.mode == EngineStartup::Mode::PackagedRuntime)
    {
        Log::Error("Project initialization requires the project-independent Editor state.");
        return false;
    }

    const bool archiveDiagnostic = m_startup.mode != EngineStartup::Mode::Editor;

    // Parsed scene documents are reused only within one project (W6.0): a project change releases them.
    SceneDocumentCache::Clear();

    // An explicitly opened project arrives validated and locked through SetStartupProject.
    // Otherwise this is the single place the running Engine asks ProjectLocator for a root.
    // Every later project path comes from m_activeProject. Resolving the root performs no
    // project directory writes; archive diagnostics still skip the loose-project initialization.
    if(!m_activeProject)
    {
        try
        {
            m_activeProject.emplace(ProjectLocator::GetDefaultProjectRoot());
            m_activeProject->LoadProjectSettings();
        }
        catch(const std::exception& error)
        {
            Log::Error(std::string("Failed to resolve the default project root: ") + error.what());
            return false;
        }
    }

    // PS.1: settings are loaded (never written) when the context is installed; PS.2 applies them.
    for(const auto& warning : GetActiveProject().GetProjectSettings().warnings)
    {
        Log::Warning("Project settings: " + warning);
    }

    // Editor speed P1: the project's saved source digests load on their own thread while startup continues.
    if(!archiveDiagnostic)
    {
        std::error_code rootError;
        const auto canonicalRoot = std::filesystem::canonical(GetActiveProject().GetPaths().GetRoot(), rootError);

        if(!rootError)
        {
            ContentDigestCache::OpenProject(canonicalRoot);
        }
    }

    const RenderingConfiguration projectConfiguration =
        ResolveRenderingConfiguration(GetActiveProject().GetProjectSettings().settings.rendering);

    // M0c.5 Stages 5.1/5.5: NGX for a project that requests DLSS (others skip it), started first and on its own thread, so it
    // overlaps the scene renderer, the project and the scene. The first frame that sizes the scene completes it
    // (Renderer::EnsureDlssBackend), so the first render extent is NGX's.
    m_renderer.BeginDlssBackend(projectConfiguration.dlssRequested ||
        Renderer::IsDlssRenderScale(static_cast<Renderer::RenderScale>(projectConfiguration.renderScaleIndex)));

    // M0c.5 Stage 5.1: a Project Browser start completes the renderer here, once, before any preparation or scene. A failure
    // fails project initialization (closed, as before); other starts initialized it in Renderer::Initialize. Physical sky S4: with
    // the project's HDRI sky quality (ignored once the scene renderer exists).
    const SkyRenderingSettings& projectSky = GetActiveProject().GetProjectSettings().settings.rendering.sky;
    m_renderer.SetSkyResourceSizes(SkyEnvironmentWidth(projectSky.environmentResolution), SkyCubeSize(projectSky.reflectionCubeSize),
        HdriSkyBackgroundWidth(projectSky.hdriQuality));

    RayClusters::Request(GetActiveProject().GetProjectSettings().settings.rendering.levelsOfDetail.megaGeometry);
    // A Project Browser start: the selected project's working color space, before the scene renderer compiles a shader.
    LatchWorkingColorSpace(GetActiveProject().GetProjectSettings().settings.rendering);

    if(!m_renderer.EnsureSceneRenderer())
    {
        Log::Error("Failed to initialize the scene renderer.");
        return false;
    }

    // M0c.4 Stage 4.4: a project selected in the Project Browser (or the default project) starts preparing its saved
    // rendering configuration now, while the project and its scene initialize. A command-line project already started
    // in Renderer::Initialize.
    if(!m_renderer.HasPresentedConfiguration())
    {
        m_renderer.BeginConfigurationPreparation(projectConfiguration);
    }

    const auto initializeLooseProject = [&]() -> bool
    {
    // Recover and load persistent project storage before any scene exists. Window and Renderer
    // are already initialized but hold no project or scene resources.
    const ProjectPaths& projectPaths = GetActiveProject().GetPaths();

    std::string projectError;

    if(!projectPaths.EnsureDirectories(&projectError))
    {
        Log::Error("Failed to initialize default project directories: " + projectError);

        return false;
    }

    if(const auto* manifest = GetActiveProject().GetManifest())
    {
        const auto root = projectPaths.GetRoot().u8string();
        Log::Info("Opened project \"" + manifest->GetDisplayName() + "\" (" + manifest->GetProjectID().ToString() +
            ") from: " + std::string(root.begin(), root.end()));
    }
    else
    {
        Log::Info("Default project directory: " + ProjectPathText(projectPaths.GetRoot()));
    }

    // Initialize the project asset registry before runtime resources.
    std::error_code pendingError;
    const bool pendingTransaction = std::filesystem::exists(projectPaths.GetRoot() / ProjectSceneAssets::ReconciliationDirectory, pendingError);

    if(pendingTransaction)
    {
        Log::Warning("An interrupted project transaction was found; recovering it before the project loads.");
    }

    if(!AssetReconciliationTransaction::Recover(projectPaths, projectError))
    {
        Log::Error("Project reconciliation recovery failed: " + projectError);
        return false;
    }

    if(pendingTransaction)
    {
        Log::Info("Interrupted project transaction recovered.");
    }

    const std::filesystem::path registryPath = projectPaths.GetAssetRegistryPath();

    std::error_code registryError;
    const bool registryExists = std::filesystem::exists(registryPath, registryError);

    if(registryError)
    {
        Log::Error("Failed to inspect project asset registry: " + registryError.message());
        return false;
    }

    if(registryExists)
    {
        const TransitionTiming::Scope registryTiming("Project asset registry load", 0.0, TransitionTiming::Startup);

        // Never overwrite an existing malformed or unreadable manifest.
        if(!AssetRegistrySerializer::LoadFromFile(
                registryPath,
                m_projectAssetRegistry,
                &projectError))
        {
            Log::Error("Failed to load project asset registry: " + projectError);
            return false;
        }

        Log::Info("Loaded project asset registry: " + ProjectPathText(registryPath));
    }
    else
    {
        ProjectAssetRegistry emptyRegistry;

        if(!AssetRegistrySerializer::SaveToFile(
                emptyRegistry,
                registryPath,
                &projectError))
        {
            Log::Error("Failed to create project asset registry: " + projectError);
            return false;
        }

        m_projectAssetRegistry = std::move(emptyRegistry);

        Log::Info("Created empty project asset registry: " + ProjectPathText(registryPath));
    }

    // Open speed: the scene scan migration reads (every .scene read and hashed) is reused by scene discovery below while no
    // scene file has been rewritten since (no migration committed, reconciliation changed no scene); otherwise discovery
    // rescans once.
    std::optional<ProjectSceneAssets::Scan> sceneScan;

    // W1.4: every historical scene becomes a schema-28 Local Level before anything else reads scenes, as one project-wide
    // transaction (scenes and registry together). A blocked or failed migration leaves the project unchanged and stops here.
    {
        ProjectSceneMigration::Report migration;
        std::string migrationError;
        bool migrated = false;

        {
            const TransitionTiming::Scope migrationTiming("Scene migration", 0.0, TransitionTiming::Startup);
            migrated = ProjectSceneMigration::Run(projectPaths, m_projectAssetRegistry, migration, migrationError, &sceneScan);
        }

        if(sceneScan)
        {
            // Discovery (Apply) needs only paths, status and ids: release the scene bytes now.
            for(auto& file : sceneScan->files)
            {
                std::string().swap(file.bytes);
            }
        }

        for(const auto& resolution : migration.backupResolutions)
        {
            Log::Warning("Scene migration backup: " + resolution);
        }

        if(migration.required)
        {
            Log::Info("Scene migration required: this project has scenes from before scene schema " +
                std::to_string(SceneDocument::kSchemaVersion) + ".");
        }

        if(!migrated)
        {
            std::string summary = migration.blocking.empty() ?
                migrationError + " The project was not changed." :
                "Scene migration blocked; the project was not changed. Fix or remove these scenes, then reopen the project:";

            for(const auto& problem : migration.blocking)
            {
                Log::Error("Scene migration blocked: " + problem);
            }

            Log::Error(summary);

            for(std::size_t index = 0; index < migration.blocking.size() && index < 10; ++index)
            {
                summary += "\n- " + migration.blocking[index];
            }

            if(migration.blocking.size() > 10)
            {
                summary += "\n... and " + std::to_string(migration.blocking.size() - 10) + " more (see the log).";
            }

            if(!migration.backupDirectory.empty())
            {
                summary += "\nOriginal scenes are backed up in " + ProjectPathText(projectPaths.GetRoot() / migration.backupDirectory);
            }

            // As main's ReportStartupFailure: a shell launch keeps its console and reads the log; an Explorer launch (its own
            // console, which closes on exit) also gets a message box. Unattended runs never block on a dialog.
            DWORD consoleProcesses[2]{};

            if(GetConsoleProcessList(consoleProcesses, 2) == 1)
            {
                MessageBoxW(static_cast<HWND>(m_window.GetNativeHandle()), WindowsText::FromUTF8(summary).c_str(),
                    L"Cannot open project", MB_OK | MB_ICONERROR);
            }

            return false;
        }

        if(migration.completed)
        {
            Log::Info("Scene migration completed: " + std::to_string(migration.scenes.size()) +
                " scenes are now unassigned Local Levels; original files backed up in " +
                ProjectPathText(projectPaths.GetRoot() / migration.backupDirectory) + ".");

            for(const auto& scene : migration.scenes)
            {
                Log::Info("Migrated scene " + scene.relativePath.generic_string() + " (schema " + std::to_string(scene.fromSchema) +
                    (scene.oldID == scene.newID ? ", id unchanged)" : ", id " + scene.oldID + " -> " + scene.newID + ")"));
            }
        }
    }

    ProjectAssetReconciliation::Report reconciliation;
    bool reconciled = false;

    {
        const TransitionTiming::Scope reconciliationTiming("Project asset reconciliation", 0.0, TransitionTiming::Startup);
        reconciled = ProjectAssetReconciliation::Run(projectPaths, m_projectAssetRegistry, reconciliation, projectError);
    }

    // M0c.5 Stage 5.5: libraries finished meanwhile have their DXR pipelines queued now, not at the first frame.
    // Layered prep (F5): the scene's ReSTIR PT material tier before its configuration's preparation is polled.
    UpdateSceneMaterialTierHint();
    m_renderer.AdvanceConfigurationPreparation();

    if(!reconciled)
    {
        Log::Error("Project asset reconciliation failed: " + projectError);
        return false;
    }

    for(const auto& skipped : reconciliation.skipped)
    {
        Log::Warning("Asset reconciliation skipped " + skipped);
    }

    if(reconciliation.missingDetected)
    {
        // Assets in any folder (D4): missing files keep their registrations and every reference; asset discovery below flags
        // them Missing and reconnects them when their file (with its .meta) comes back.
        Log::Info("Project asset reconciliation: " + std::to_string(reconciliation.missingDetected) +
            " registered files not found (kept; see asset discovery).");
    }

    for(const auto& file : reconciliation.filesModified)
    {
        if(ProjectAssetRegistry::PathsEqual(std::filesystem::path(file).extension(), ".scene"))
        {
            // Reconciliation rewrote a scene (cleared missing references): discovery must read the scenes again.
            sceneScan.reset();
            break;
        }
    }

    // Assets in any folder: the walk of the project the scene scan made, reused by asset discovery.
    std::optional<std::vector<std::filesystem::path>> projectFiles;

    // W1.2: scene asset records follow the scene files (registration, external moves, deletions). Problems are reported and
    // leave the affected records and files unchanged; like script discovery, a failure keeps the loaded registry.
    {
        ProjectSceneAssets::Report scenes;
        std::string sceneError;
        bool discovered = false;

        {
            const TransitionTiming::Scope discoveryTiming("Scene asset discovery", 0.0, TransitionTiming::Startup);
            discovered = sceneScan ?
                ProjectSceneAssets::Reconcile(projectPaths, *sceneScan, m_projectAssetRegistry, scenes, sceneError) :
                ProjectSceneAssets::Reconcile(projectPaths, m_projectAssetRegistry, scenes, sceneError);

            if(sceneScan)
            {
                // Asset discovery below reuses the scan's walk of the project.
                projectFiles = std::move(sceneScan->allFiles);
            }

            sceneScan.reset();
        }

        if(!discovered)
        {
            Log::Warning("Scene asset discovery skipped; registry retained: " + sceneError);
        }
        else
        {
            if(scenes.registered || scenes.moved || scenes.removed)
            {
                Log::Info("Scene assets: " + std::to_string(scenes.registered) + " registered, " + std::to_string(scenes.moved) +
                    " moved, " + std::to_string(scenes.removed) + " removed.");
            }

            for(const auto& problem : scenes.invalid)
            {
                Log::Warning("Invalid scene: " + problem);
            }

            for(const auto& problem : scenes.unsupported)
            {
                Log::Warning("Unsupported scene schema: " + problem);
            }

            for(const auto& problem : scenes.duplicates)
            {
                Log::Warning("Duplicate scene ID: " + problem);
            }

            for(const auto& problem : scenes.conflicts)
            {
                Log::Warning("Scene asset conflict: " + problem);
            }
        }
    }

    DiscoverProjectAssets(projectPaths, std::move(projectFiles));

    bool scriptsReconciled = false;

    {
        const TransitionTiming::Scope scriptTiming("Script asset discovery", 0.0, TransitionTiming::Startup);
        scriptsReconciled = ProjectScriptAssets::Reconcile(projectPaths, m_projectAssetRegistry, projectError);
    }

    if(!scriptsReconciled)
    {
        // Script admission can be repaired independently of the authored scene.
        Log::Warning("Script discovery skipped; registry retained: " + projectError);
    }

    // SA.1: a project that uses Steam Audio starts it before its first bank loads (banks using Steam Audio effects
    // need the plugin registered). The project is fixed for the process, so this runs once; a failure leaves FMOD
    // running unchanged.
    if(GetActiveProject().GetProjectSettings().settings.audio.steamAudio)
    {
        Audio::SteamAudioOptions steamAudioOptions;
        steamAudioOptions.rayTracer =
            GetActiveProject().GetProjectSettings().settings.audio.steamAudioRayTracer == ProjectSteamAudioRayTracer::Embree ?
            Audio::SteamAudioRayTracer::Embree : Audio::SteamAudioRayTracer::Default;
        steamAudioOptions.reflectionBounces = static_cast<int>(GetActiveProject().GetProjectSettings().settings.audio.steamAudioReflectionBounces);
        steamAudioOptions.reflectionRouting = true;
#if defined(_DEBUG)
        // M6.5 listening diagnostic, in Debug builds only: no setting, UI or serialization. The plugin's simulation settings are
        // process-wide and fixed before any bank, so this is read once here; changing it means restarting Engine.
        steamAudioOptions.reflectionInfrastructureForTesting = std::getenv("ENGINE_DIAG_STEAM_AUDIO_REFLECTIONS") != nullptr;
        steamAudioOptions.environmentalReverbForTesting = std::getenv("ENGINE_DIAG_STEAM_AUDIO_REVERB") != nullptr;
        // The listening diagnostics choose their own route.
        steamAudioOptions.reflectionRouting = !steamAudioOptions.reflectionInfrastructureForTesting && !steamAudioOptions.environmentalReverbForTesting;

        // Reflection routing listening comparison: see tests/SteamAudioFixture/routing/Listen.bat.
        steamAudioOptions.holdReverbReturnForTesting = std::getenv("ENGINE_DIAG_STEAM_AUDIO_HOLD_RETURN") != nullptr;

        if(const char* const routing = std::getenv("ENGINE_DIAG_STEAM_AUDIO_ROUTING"))
        {
            const std::string_view name(routing);
            steamAudioOptions.reverbRoutingForTesting = name == "combined" ? Audio::SteamAudioReverbRoutingForTesting::Combined :
                name == "listener" ? Audio::SteamAudioReverbRoutingForTesting::ListenerOnly :
                name == "source" ? Audio::SteamAudioReverbRoutingForTesting::SourceOnly : Audio::SteamAudioReverbRoutingForTesting::Exclusive;
        }
#endif
        m_audio.EnableSteamAudio(steamAudioOptions);
    }

    {
        const TransitionTiming::Scope banksTiming("Project audio banks", 0.0, TransitionTiming::Startup);
        LoadProjectAudioBanks(projectPaths);
    }

    // Layered prep (F5): the scene's ReSTIR PT material tier before its configuration's preparation is polled.
    UpdateSceneMaterialTierHint();
    m_renderer.AdvanceConfigurationPreparation();

#if defined(_DEBUG)
    // M6.7 listening diagnostic: the authored return's fader, in dB, at each launch.
    if(const char* const wetDb = std::getenv("ENGINE_DIAG_STEAM_AUDIO_REVERB_WET_DB"))
    {
        std::string error;

        if(!m_audio.SetBusVolume("bus:/SteamAudioReverb", std::pow(10.0f, static_cast<float>(std::atof(wetDb)) / 20.0f), error))
        {
            Log::Warning("Audio: reverb wet level not applied: " + error);
        }
    }
#endif

    // Inspect the reconciled registry without modifying it further.
    const TransitionTiming::Scope scanTiming("Project asset scan", 0.0, TransitionTiming::Startup);
    std::size_t availableAssets = 0;
    std::size_t missingAssets = 0;
    std::size_t invalidAssets = 0;
    std::size_t unreadableAssets = 0;

    for(const AssetRecord& record : m_projectAssetRegistry.GetAssets())
    {
        const AssetResolution resolution =
            ProjectAssetResolver::Resolve(
                projectPaths,
                m_projectAssetRegistry,
                record.id);

        const std::string assetDescription =
            record.id.ToReference() + " (" +
            ProjectPathText(record.relativePath) + ")";

        switch (resolution.status){
            case AssetAvailability::Available:
                ++availableAssets;
                break;

            case AssetAvailability::Missing:
                ++missingAssets;
                Log::Error("Project asset missing: " + assetDescription);
                break;

            case AssetAvailability::InvalidPath:
                ++invalidAssets;
                Log::Error("Project asset has an invalid path: " + assetDescription);
                break;

            case AssetAvailability::Unreadable:
                ++unreadableAssets;
                Log::Error("Project asset cannot be inspected: " + assetDescription);
                break;

            case AssetAvailability::NotRegistered:
                ++invalidAssets;
                Log::Error("Registered asset lookup failed: " + assetDescription);
                break;
        }
    }

    Log::Info(
        "Project asset scan: " +
        std::to_string(availableAssets) + " available, " +
        std::to_string(missingAssets) + " missing, " +
        std::to_string(invalidAssets) + " invalid, " +
        std::to_string(unreadableAssets) + " unreadable.");

        return true;
    };
    if(archiveDiagnostic)
    {
        Log::Info("Archive diagnostic startup: loose project registry, reconciliation and asset scans disabled.");
    }
    else if(!initializeLooseProject())
    {
        return false;
    }

    {
        const TransitionTiming::Scope editorResourcesTiming("Editor preview resources and material thumbnails", 0.0,
            TransitionTiming::Startup);

        if(!m_renderer.InitializeEditorResources())
        {
            Log::Error("Failed to initialize project Editor preview resources.");
            return false;
        }

        m_editor.ConfigureMaterialThumbnails(m_renderer, GetActiveProject());
    }

    if(!archiveDiagnostic) m_demoSceneManager.SetProjectAssets(GetActiveProject().GetRoot(), m_projectAssetRegistry);

    // M5: baked opacity micromaps are cached with the project.
    if(!archiveDiagnostic) m_renderer.SetOpacityMicromapCacheDirectory(GetActiveProject().GetRoot() / "Cache" / "OpacityMicromaps");

    // Open speed: simulated weather starts are cached with the project (Weather::kStartCacheVersion; ENGINE_WEATHER_START_CACHE=0).
    if(!archiveDiagnostic) m_weather.SetStartCacheDirectory(GetActiveProject().GetRoot() / "Cache" / "Weather");

    // Personal workspace state only after the project context is validated and installed.
    {
        const TransitionTiming::Scope workspaceTiming("Project workspace", 0.0, TransitionTiming::Startup);
        LoadProjectWorkspace();
    }

    // Layered prep (F5): the scene's ReSTIR PT material tier before its configuration's preparation is polled.
    UpdateSceneMaterialTierHint();
    m_renderer.AdvanceConfigurationPreparation();
    m_state = EngineState::ProjectReady;
    return true;
}

// Phase 3: the initial scene, preparation workers, Renderer scene resources and the Running
// state. Packaged runtime enters from the project-independent state with its archive scene.
void Engine::LoadProjectAudioBanks(const ProjectPaths& paths)
{
    ProjectAudioBankAssets::ReconcileReport report;
    std::string error;

    if(!ProjectAudioBankAssets::Reconcile(paths, m_projectAssetRegistry, report, error))
    {
        Log::Warning("Audio bank discovery skipped; registry retained: " + error);
        return;
    }

    if(report.registered == 0)
    {
        return;
    }

    Log::Info("Audio bank discovery: " + std::to_string(report.registered) + " registered, " +
        std::to_string(report.available) + " available, " + std::to_string(report.missing) + " missing.");

    if(m_audio.GetStatus() != Audio::Status::Active && m_audio.GetStatus() != Audio::Status::NoOutput)
    {
        Log::Warning("Audio banks not loaded: audio is " + std::string(Audio::ToString(m_audio.GetStatus())) + ".");
        return;
    }

    // Master banks first: FMOD resolves buses and event paths through them. The rest in registry (path) order.
    std::vector<AssetRecord> banks = m_projectAssetRegistry.GetAssets(AssetType::AudioBank);
    std::stable_partition(banks.begin(), banks.end(), [](const AssetRecord& record)
    {
        return record.relativePath.filename().wstring().starts_with(L"Master.");
    });

    std::size_t loaded = 0;

    for(const AssetRecord& record : banks)
    {
        const AssetResolution resolution = ProjectAssetResolver::Resolve(paths, m_projectAssetRegistry, record.id);

        if(resolution.status != AssetAvailability::Available)
        {
            continue;
        }

        if(!m_audio.LoadBankFile(record.id.ToReference(), resolution.resolvedPath, error))
        {
            Log::Warning("Audio bank " + ProjectPathText(record.relativePath) + " not loaded: " + error);
            continue;
        }

        ++loaded;
    }

    Log::Info("Audio banks loaded: " + std::to_string(loaded) + " of " + std::to_string(report.available) + ".");
}

void Engine::LoadPackagedAudioBanks()
{
    if(!m_startupArchive || !m_startupArchive->provider->ArchiveEntry(PackagedAudioBanks::ListID()))
    {
        return;
    }

    std::vector<AssetRecord> banks;

    try
    {
        banks = PackagedAudioBanks::DecodeList(m_startupArchive->provider->ReadEntry(PackagedAudioBanks::ListID(),
            EngineAssetPak::Type::Resource, PackagedAudioBanks::PayloadVersion, PackagedAudioBanks::MaximumListBytes));
    }
    catch(const std::exception& exception)
    {
        Log::Warning(std::string("Packaged audio banks not loaded: ") + exception.what());
        return;
    }

    if(m_audio.GetStatus() != Audio::Status::Active && m_audio.GetStatus() != Audio::Status::NoOutput)
    {
        Log::Warning("Packaged audio banks not loaded: audio is " + std::string(Audio::ToString(m_audio.GetStatus())) + ".");
        return;
    }

    // Before any bank, as in the Editor. A failure leaves FMOD running; a bank that holds Steam Audio effects then fails to load, with its own warning.
    const auto packagedSettings = PackagedRenderingSettings::Admit(
        m_startupArchive->provider->ArchiveEntry(PackagedRenderingSettings::ID()), [&]()
        {
            return m_startupArchive->provider->ReadEntry(PackagedRenderingSettings::ID(),
                EngineAssetPak::Type::Resource, PackagedRenderingSettings::PayloadVersion,
                PackagedRenderingSettings::MaximumPayloadBytes);
        });

    if(packagedSettings.audio.steamAudio)
    {
        Audio::SteamAudioOptions steamAudioOptions;
        steamAudioOptions.rayTracer = packagedSettings.audio.steamAudioRayTracer == ProjectSteamAudioRayTracer::Embree ?
            Audio::SteamAudioRayTracer::Embree : Audio::SteamAudioRayTracer::Default;
        steamAudioOptions.reflectionBounces = static_cast<int>(packagedSettings.audio.steamAudioReflectionBounces);
        steamAudioOptions.reflectionRouting = true;

        if(m_audio.EnableSteamAudio(steamAudioOptions) != Audio::SteamAudioStatus::Active)
        {
            Log::Warning("Packaged Steam Audio is unavailable (" + std::string(Audio::ToString(m_audio.GetSteamAudioStatus())) +
                "). Banks that hold Steam Audio effects will not load; other FMOD audio continues.");
        }
    }

    std::size_t loaded = 0;

    for(const AssetRecord& bank : banks)
    {
        const std::string name = bank.relativePath.generic_string();

        try
        {
            // The archive read verifies the entry's integrity. FMOD copies the bytes (FMOD_STUDIO_LOAD_MEMORY), so the
            // buffer is released at the end of this iteration.
            const std::vector<std::byte> bytes = m_startupArchive->provider->ReadEntry(bank.id,
                EngineAssetPak::Type::Resource, PackagedAudioBanks::PayloadVersion, PackagedAudioBanks::MaximumBankBytes);
            std::string error;

            if(!PackagedAudioBanks::IsBank(bytes, error) || !m_audio.LoadBankMemory(bank.id.ToReference(), bytes, error))
            {
                Log::Warning("Packaged audio bank " + name + " not loaded: " + error);
                continue;
            }

            ++loaded;
        }
        catch(const std::exception& exception)
        {
            Log::Warning("Packaged audio bank " + name + " not loaded: " + exception.what());
        }
    }

    Log::Info("Packaged audio banks loaded: " + std::to_string(loaded) + " of " + std::to_string(banks.size()) + ".");
}

bool Engine::InitializeScene(SceneSource source)
{
    const bool packaged = source == SceneSource::Archive;
    const EngineState requiredState = packaged ? EngineState::ProjectIndependent : EngineState::ProjectReady;

    if(m_state != requiredState || m_demoSceneManager.TryGetActiveScene())
    {
        Log::Error("Scene initialization requires an initialized project (or packaged archive) and no active scene.");
        return false;
    }

    const float aspectRatio = static_cast<float>(m_window.GetWidth()) / static_cast<float>(m_window.GetHeight());

    m_demoSceneManager.SetTextureStreamingEnabled(true);
    m_demoSceneManager.SetMeshCPUCache(&m_meshCPUCache);

    bool sceneInitialized = false;

    switch(source)
    {
    case SceneSource::SavedFile:
    {
        std::string error;
        sceneInitialized = m_demoSceneManager.RequestFileScene(m_initialScenePath, &error) &&
            m_demoSceneManager.StageRequestedFileScene(m_renderer.GetDevice(), m_renderer.GetResourceUploader(),
                m_renderer.GetResourceDescriptorHeap(), m_demoVertexShader, m_demoPixelShader, &error) &&
            m_demoSceneManager.CommitStagedFileScene(&error);

        if(!sceneInitialized)
        {
            Log::Error("Failed to initialize restored scene: " + error);
        }
        else
        {
            m_demoSceneManager.SetAspectRatio(aspectRatio);
        }

        break;
    }
    case SceneSource::Archive:
        sceneInitialized = m_demoSceneManager.InitializeArchive(m_startupArchive, m_renderer.GetDevice(),
            m_renderer.GetResourceUploader(), m_renderer.GetResourceDescriptorHeap(), m_demoVertexShader,
            m_demoPixelShader, aspectRatio);
        break;

    case SceneSource::SphereGridDemo:
        sceneInitialized = m_demoSceneManager.Initialize(
            "Sphere Grid", m_renderer.GetDevice(), m_renderer.GetResourceUploader(),
            m_renderer.GetResourceDescriptorHeap(), m_demoVertexShader, m_demoPixelShader,
            aspectRatio);
        break;

    case SceneSource::CleanUnsaved:
    {
        SceneDocument document;
        std::string documentError;

        if(!CreateCleanSceneDocument(document, &documentError))
        {
            Log::Error("Failed to create a clean scene document: " + documentError);
            return false;
        }

        sceneInitialized = m_demoSceneManager.InitializeUnsaved(std::move(document), m_renderer.GetDevice(),
            m_renderer.GetResourceUploader(), m_renderer.GetResourceDescriptorHeap(), m_demoVertexShader,
            m_demoPixelShader, aspectRatio);
        break;
    }
    }

    if(!sceneInitialized)
    {
        Log::Error("Failed to initialize demo scene manager.");
        return false;
    }

    std::string texturePreparationError;

    if(!m_texturePreparation.Start({}, texturePreparationError))
    {
        Log::Error("Cannot start texture preparation service: " + texturePreparationError);
        return false;
    }

    std::string meshPreparationError;

    if (!m_meshPreparation.Start({}, meshPreparationError))
    {
        Log::Error("Cannot start mesh preparation service: " + meshPreparationError);
        return false;
    }

    Log::Info("Texture preparation limits: 16 requests, 4 completed jobs, 64 MiB source, "
        "256 MiB active reservation, 512 MiB total retained reservations.");

    Log::Info("Demo scene initialization complete.");

    IDemoScene& activeDemo = m_demoSceneManager.GetActiveScene();

    if(!m_renderer.InitializeSceneResources(activeDemo.GetScene(), activeDemo.GetMaterials()))
    {
        Log::Error("Failed to initialize demo renderer resources.");
        if(packaged && !m_renderer.CleanupFailedSceneInitialization(activeDemo.GetScene())) std::abort();
        return false;
    }

    // Initial BLAS/TLAS registration is complete before generation rebuilds it.

    m_renderedSceneStructureRevision = activeDemo.GetScene().GetStructureRevision();

    m_state = EngineState::Running;
    OnFileSceneActivated(m_initializationStarted);
    if(packaged)
    {
        try
        {
            PopulateArchiveScene(m_startupArchive);
            auto* owner = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
            std::string error;

            // ECS phase 9 (9g-5): a packaged World's Main Camera is read from the registry, whose transforms sync with the first
            // presented frame; sync them now so the camera is admitted before that frame.
            if(owner)
            {
                owner->m_runtime->SyncTransformRegistry();
            }

            if(!owner || !AdmitPackagedMainCamera(*owner->m_runtime, m_startupArchive->metadata.payloadVersion, error))
            {
                throw std::runtime_error(error);
            }

            PreparePackagedStreaming(*owner);

            if(!StartPackagedGame(*owner->m_runtime, error))
            {
                throw std::runtime_error("Packaged Game Play initialization failed: " + error);
            }

            FinishGameStart(*owner->m_runtime, owner->GetCompositeWorld() ? owner : nullptr);

            // R1.5b: AIR's pipelines and noise before the first frame, when the cooked scene requests AIR.
            PreparePackagedAir(*owner);

            // Archive cooking/upload/admission time is not simulated elapsed time.
            m_time.Update();
        }
        catch(const std::exception& e) { Log::Error(std::string("Packaged scene activation failed: ")+e.what()); return false; }
    }
    // The active scene owns the archive from here; the startup handle is no longer needed.
    m_startupArchive.reset();
    Log::Info("Engine initialized.");
    RecordRecentProject();
    return true;
}

void Engine::Run()
{
    ENGINE_ASSERT(m_state == EngineState::Running ||
        (m_state == EngineState::ProjectIndependent && m_startup.projectBrowserWorkflow));

    CpuTiming::Clock::time_point previousFrameStart;

    bool hasPreviousFrameStart = false;

    uint64_t lastRecordedFrame = 0;

    bool hasRecordedFrame = false;

    uint64_t lastPacingFrame = 0;

    bool hasPacingFrame = false;

    std::uint64_t diagnosticEngineSerial = 0;

#if defined(ENGINE_HAS_S0_RELEASE_DRIVER)
    HitchSampler::StartFromEnvironment();
    std::uint64_t hitchSamplerSerial = 0;
#endif

    while(!m_window.ShouldClose())
    {
        if(m_state == EngineState::ProjectIndependent)
        {
            ProcessProjectIndependentFrame();
            continue;
        }

        const auto frameStart = CpuTiming::Clock::now();
        const double frameInterval =
            hasPreviousFrameStart ? std::chrono::duration<double, std::milli>(frameStart - previousFrameStart).count()
                                  : 0.0;
        const bool intervalValid = hasPreviousFrameStart;
        previousFrameStart = frameStart;
        hasPreviousFrameStart = true;

        if constexpr (Renderer::IsFrameHitchDiagnosticsEnabled())
        {
            m_diagnosticRenderOutcome.reset();
            m_renderer.BeginFrameHitchDiagnostics(++diagnosticEngineSerial);
        }

#if defined(ENGINE_HAS_S0_RELEASE_DRIVER)
        HitchSampler::BeginFrame(++hitchSamplerSerial);
#endif
        Frame();
#if defined(ENGINE_HAS_S0_RELEASE_DRIVER)
        HitchSampler::EndFrame(hitchSamplerSerial);
#endif

        const double frameExecution = CpuTiming::MillisecondsSince(frameStart);

        if constexpr (Renderer::IsFrameHitchDiagnosticsEnabled())
        {
            m_renderer.RecordFrameHitchDiagnostics(frameStart, frameExecution, m_diagnosticRenderOutcome);
        }

        CpuTiming::FrameSample sample = m_renderer.GetCpuFrameTiming();
        // Frame() slept here before Render, so this frame's Reflex sleep belongs to its sample.
        sample.reflexSleep = m_renderer.GetReflexStatus().lastSleepMilliseconds;

        if(sample.submitted && (!hasPacingFrame || sample.frameSerial != lastPacingFrame))
        {
            sample.frameStart = frameStart;
            sample.frameExecution = frameExecution;

            m_renderer.GetDebugUI().RecordFramePacingCpuTiming(sample);
            lastPacingFrame = sample.frameSerial;
            hasPacingFrame = true;
        }

        // Skipped/minimized frames must not publish the previous Render sample again.

        if(sample.valid && (!hasRecordedFrame || sample.frameSerial != lastRecordedFrame))
        {
            sample.frameInterval = frameInterval;
            sample.frameIntervalValid = intervalValid;

            sample.frameExecution = frameExecution;
            m_renderer.GetDebugUI().RecordCpuFrameTiming(sample);
            lastRecordedFrame = sample.frameSerial;
            hasRecordedFrame = true;
        }
        else
        {
            m_renderer.ResetCpuSubmissionCadence();
        }
    }

#if defined(ENGINE_HAS_S0_RELEASE_DRIVER)
    HitchSampler::Stop();
#endif
    Log::Info("Engine loop ended.");
}

bool Engine::ExecutePendingEditorMutations()
{
    bool pendingMutationsSafe = false;

    try
    {
        const bool meshDropPending = m_pendingSceneObjectCreation.has_value();
        const bool restorationReplayPending = m_pendingSceneObjectRestoration &&
            m_pendingSceneObjectRestoration->historyReplay.has_value();
        const auto deletionSelection = m_pendingSceneObjectDeletion ?
            std::optional<SceneObjectMetadata>{m_pendingSceneObjectDeletion->selection} : std::nullopt;
        pendingMutationsSafe = ExecuteSceneObjectRestoration() && ExecuteSceneObjectDeletion() &&
            ExecuteSceneObjectCreation() && ExecuteMaterialAssignment();

        if (pendingMutationsSafe && restorationReplayPending && m_lastSceneObjectRestoration &&
            m_lastSceneObjectRestoration->historyReplay)
        {
            const auto& result = *m_lastSceneObjectRestoration;
            m_editor.CompleteSceneHistoryReplay(*result.historyReplay, result.succeeded, result.error);
        }

        if (pendingMutationsSafe && deletionSelection && GetLastSceneObjectDeletionResult())
        {
            const auto& completed = *GetLastSceneObjectDeletionResult();
            m_editor.CompleteObjectDeletionHistory(completed.operationID, completed.historyEpoch,
                completed.succeeded, completed.error);
        }

        if (deletionSelection && GetLastSceneObjectDeletionResult())
        {
            const auto& result = *GetLastSceneObjectDeletionResult();
            m_editor.OnSceneObjectDeletionCompleted(m_demoSceneManager.GetActiveScene(),
                *deletionSelection, result.succeeded, result.error);
        }

        if (meshDropPending && m_lastSceneObjectCreation)
        {
            m_editor.OnMeshCreationCompleted(m_lastSceneObjectCreation->succeeded, m_lastSceneObjectCreation->error);
        }
    }
    catch (const std::exception& exception)
    {
        Log::Error(std::string("Material assignment execution failed; retaining ownership: ") + exception.what());
    }
    catch (...)
    {
        Log::Error("Material assignment execution failed unexpectedly; retaining ownership.");
    }

    return pendingMutationsSafe;
}

void Engine::AcceptPreparedMeshResidencyForFrame(IDemoScene& activeDemo)
{
    m_meshResidencyAcceptance.reset();

    // ECS phase 6 (6f): an in-place insertion's mesh publishes after the frame the insertion lands in (its validation and
    // adoption stay off that frame). Overlapped batches share the frame with a commit instead, each within its budget.
    if (m_meshResidencyPublication.HasCandidate() && !ResidencyPacing::OverlapEnabled() &&
        m_renderer.GetFrameSerial() < m_residencyPublicationHoldUntil)
    {
        return;
    }

    if (m_meshResidencyPublication.HasCandidate())
    {
        if (auto* fileScene = dynamic_cast<FileBackedDemoScene*>(&activeDemo))
        {
            m_meshResidencyAcceptance = m_meshResidencyPublication.PublishAtBoundary(
                m_renderer, *fileScene->m_runtime, fileScene->m_assets);
            CountAutomaticPublicationAttempt(*m_meshResidencyAcceptance);
        }
        else
        {
            m_meshResidencyPublication.Cancel();
            m_meshResidencyAcceptance = MeshResidencyPublication::AcceptanceResult{
                MeshResidencyPublication::Status::Stale, "Active scene is no longer the prepared file scene."};
        }
    }

    if (m_diagnosticMeshToken && m_meshResidencyAcceptance)
    {
        LogMeshResidencyDiagnostic(*m_meshResidencyAcceptance);

        if (m_meshResidencyAcceptance->published)
        {
            if (m_cookedPublicationTicket)
            {
                m_meshPreparation.Cancel(m_cookedPublicationTicket);
                m_cookedPublicationTicket = 0;
            }
            FinishAutomaticMeshResidency(MeshResidencyPublication::Status::Ready);

            // ECS phase 9 (9c-4): a spawn batch's slots are drawn from this frame (counted now, before a destroy can drop them).
            if (auto* fileScene = dynamic_cast<FileBackedDemoScene*>(&activeDemo); m_spawnResidencyOutstanding && fileScene)
            {
                m_spawnResidencyPublished = true;
                PruneSpawnResidency(*fileScene->m_runtime);
            }

            m_residencyRequestSelection.reset();
            m_residencyRequestBatch.clear();
            m_residencyRequestSourceIdentity.clear();
            m_diagnosticMeshToken.reset();
            m_diagnosticMeshReadiness.reset();
            m_diagnosticRendererLifetime = 0;
        }
        else if (m_meshResidencyAcceptance->status != MeshResidencyPublication::Status::Retry)
        {
            FinishAutomaticMeshResidency(m_meshResidencyAcceptance->status, m_meshResidencyAcceptance->failedObjectID);
            CancelMeshResidencyAcceptance();
        }
    }
}

// M0c.4 Stage 4.3: a pending rendering configuration is one Background Task (fraction and current step), finished when it is
// presented, superseded, cancelled or failed; the viewport shows its status while nothing is lit at startup, and a failure.
void Engine::UpdateConfigurationPreparationPresentation()
{
    const ConfigurationPreparationStatus& status = m_renderer.GetConfigurationPreparationStatus();
    const bool preparing = status.pending.has_value() && status.state == ConfigurationPreparationState::Preparing;

    if(m_configurationPreparationTask.IsValid() && status.generation != m_configurationPreparationTaskGeneration)
    {
        m_configurationPreparationTask.MarkCancelled("superseded by a newer request");
        m_configurationPreparationTask = {};
    }

    if(preparing && !m_configurationPreparationTask.IsValid())
    {
        BackgroundTaskOptions options;
        options.name = "Preparing rendering configuration";
        m_configurationPreparationTask = m_backgroundTasks.Begin(options);
        m_configurationPreparationTask.Start();
        m_configurationPreparationTaskGeneration = status.generation;
        m_configurationPreparationTaskSwitches = status.switches;
    }

    if(m_configurationPreparationTask.IsValid())
    {
        if(!status.pending)
        {
            if(status.switches != m_configurationPreparationTaskSwitches)
            {
                m_configurationPreparationTask.Complete("presented");
            }
            else
            {
                m_configurationPreparationTask.MarkCancelled("the presented configuration was requested again");
            }

            m_configurationPreparationTask = {};
        }
        else if(status.state == ConfigurationPreparationState::Failed)
        {
            m_configurationPreparationTask.Fail(status.detail);
            m_configurationPreparationTask = {};
        }
        else
        {
            m_configurationPreparationTask.SetFraction(std::clamp(status.progress, 0.0f, 1.0f));
            m_configurationPreparationTask.SetStatus(DescribeConfigurationIdentity(*status.pending) +
                (status.detail.empty() ? "" : ": " + status.detail));
        }
    }

    std::string viewportStatus;
    float viewportProgress = -1.0f;

    if(status.startupPreparing && status.pending)
    {
        viewportProgress = std::clamp(status.progress, 0.0f, 1.0f);
        viewportStatus = "Preparing " + DescribeConfigurationIdentity(*status.pending) + " (" +
            std::to_string(static_cast<int>(status.progress * 100.0f)) + "%)";
    }
    else if(status.state == ConfigurationPreparationState::Failed && status.pending)
    {
        viewportStatus = "Rendering configuration unavailable: " + status.detail;
    }

    m_editor.SetViewportPreparationStatus(std::move(viewportStatus), viewportProgress);
}

void Engine::SampleMemoryMonitor()
{
    const auto now = std::chrono::steady_clock::now();

    if(!MemoryMonitor::IsSampleDue(now))
    {
        return;
    }

    // Main thread, between frames: the mesh cache's statistics are main-thread state; the texture service, the ECS
    // pools and FMOD report atomically maintained totals.
    CpuMemoryStatistics cpu{};
    const ProjectMeshCPUCache::Statistics mesh = m_meshCPUCache.GetStatistics();
    cpu[static_cast<std::size_t>(CpuMemoryStatistic::MeshCacheRetained)] = {true, mesh.retainedBytes};
    cpu[static_cast<std::size_t>(CpuMemoryStatistic::MeshLeasesOutsideCache)] = {true, mesh.pinnedOutsideCacheBytes};
    cpu[static_cast<std::size_t>(CpuMemoryStatistic::TexturePreparationRetained)] = {true, m_texturePreparation.RetainedBytes()};
    cpu[static_cast<std::size_t>(CpuMemoryStatistic::EcsPools)] = {true, Ecs::Memory::AccountedBytes()};

    const std::int64_t audioBytes = Audio::AudioSystem::GetBackendAllocatedBytes();

    if(audioBytes >= 0)
    {
        cpu[static_cast<std::size_t>(CpuMemoryStatistic::AudioBackend)] = {true, static_cast<std::uint64_t>(audioBytes)};
    }

    MemoryMonitor::Record(now, cpu);
}

ReflexMode Engine::GetRequestedReflexMode()
{
    // The packaged game's cooked settings, or the Editor's saved Project Settings, which Frame() refreshes every frame
    // (Reflex has no Debug panel override).
    const bool packaged = m_startup.mode == EngineStartup::Mode::PackagedRuntime;
    RenderingSettings settings = packaged ? m_packagedRenderingSettings : m_renderer.GetDebugUI().GetEffectiveRenderingSettings();

    // Cooked-game port: built games run Frame Generation too, so its saved toggle locks Reflex on there as in the Editor.
    if(const std::optional<ProjectReflexMode> modeOverride = GetReflexModeOverrideForTesting())
    {
        settings.latency.reflex = *modeOverride;
    }

    return ResolveReflexMode(settings);
}

void Engine::Frame()
{
    // ECS phase 7: the frame order (FrameOrder.h) is checked in Debug.
    FrameOrder::Enter(FrameOrder::Phase::FrameStart);
    // ER.1/M0c.4 diagnostics (ENGINE_ER1_TIMING only): the whole frame's CPU time, for hitches around configuration switches.
    const TransitionTiming::Scope frameTiming("EngineFrame", 0.0);
    // S0.0 diagnostics (ENGINE_STREAMING_TELEMETRY only): records this frame's unsmoothed time and metric changes on every
    // return path.
    const StreamingFrameScope streamingFrame;

    // Exactly one audio update when this frame ends, on every return path, after gameplay and presentation and
    // independent of whether the renderer submitted anything. It never waits on GPU work.
    const Audio::FrameUpdateScope audioUpdate(m_audio);

    // NVIDIA Reflex: the driver's sleep point comes first, before this frame samples input or time, so the input it reads
    // is as fresh as possible (no NVAPI call while Reflex is off). Outside the input hitch probe, which would count the sleep.
    m_renderer.BeginLatencyFrame(GetRequestedReflexMode());

    std::optional<Renderer::FrameHitchProbe> inputProbe;

    if constexpr (Renderer::IsFrameHitchDiagnosticsEnabled())
    {
        inputProbe.emplace(m_renderer, Renderer::FrameHitchRegion::EngineInput);
    }

    // Snapshot input before message dispatch so this frame retains input edges.
    m_frameStarted = std::chrono::steady_clock::now();
    m_time.Update();

    m_input.Update();
    m_window.ProcessMessages();
    m_renderer.MarkLatencyInputSampled();
    inputProbe.reset();

    if (m_window.ShouldClose())
    {
        return;
    }

#if defined(ENGINE_HAS_S0_RELEASE_DRIVER)
    // S0.1 local-only Release driver (Git-ignored; compiled only into diagnostics builds that contain the file).
#include "Engine/tests/S0ReleaseDriver.inl"
#endif

    if (m_window.GetWidth() == 0 || m_window.GetHeight() == 0)
    {
        if (m_startup.mode != EngineStartup::Mode::PackagedRuntime)
        {
            m_editor.SuspendViewportInteraction();
        }
        m_window.WaitForMessage();
        // Exclude the suspended interval from the next simulation update.
        m_time.Update();
        return;
    }

    SampleMemoryMonitor();

    // Packaged frames run the shared GameRuntime without entering Editor UI/input.
    if (m_startup.mode == EngineStartup::Mode::PackagedRuntime)
    {
        auto& demo = m_demoSceneManager.GetActiveScene();
        demo.Update(m_time.GetDeltaTime());
        auto* owner = dynamic_cast<FileBackedDemoScene*>(&demo);
        std::string physicsError;

        if(owner)
        {
            StreamPackagedScene(*owner);
        }

        if(!owner || !AdvancePackagedGame(*owner->m_runtime, m_time.GetDeltaTime(), physicsError))
        {
            throw std::runtime_error("Packaged game frame failed: " + physicsError);
        }

        // PS.4: the cooked configuration through the shared application path. DLSS eligibility comes from
        // the renderer's own state, never the Debug panel.
        // M0c.4: the presented configuration; a different cooked request is prepared while it renders.
        UpdateSceneMaterialTierHint();
        const RenderingConfiguration& configuration = m_renderer.SelectPresentedConfiguration(m_packagedRenderingConfiguration);
        ApplyRenderScale(configuration, m_renderer, m_renderer.IsPresentedDlssEligible(), false);

        // PS.5E: as in the Editor, every frame, so a DLSS scale applies once it becomes eligible and a DLSS failure
        // returns to Native. A no-op while neither the window nor the effective scale changed.
        if(m_window.GetWidth() > 0 && m_window.GetHeight() > 0 &&
            !m_renderer.ResizeScene(m_window.GetWidth(), m_window.GetHeight()))
        {
            Log::Error("Packaged scene resize failed; requesting shutdown.");
            m_window.Close();
            return;
        }

        RendererOptions options{};
        ApplyRenderingConfiguration(configuration, m_renderer, options);
        std::string cameraError;

        // Resolved every frame from the committed scene and accepted poses; nothing is retained.
        if(!m_gameRuntime.ResolveView(*owner->m_runtime, m_window.GetWidth(), m_window.GetHeight(), options.view, cameraError))
        {
            Log::Error("Packaged Main Camera became unusable; requesting shutdown: " + cameraError);
            m_window.Close();
            return;
        }

#if defined(ENGINE_HAS_S0_RELEASE_DRIVER)
        // S-17 measurement driver (S17PackagedDriver.inl): a sideways camera move (view-space translation, basis unchanged).
        // S-17 step 4: a different view from the same Main Camera (offset in its basis, then yaw and pitch about its own axes).
        if(options.view && (g_s17ViewYaw != 0.0f || g_s17ViewPitch != 0.0f || g_s17ViewOffset[0] != 0.0f || g_s17ViewOffset[1] != 0.0f || g_s17ViewOffset[2] != 0.0f))
        {
            auto& view = *options.view;
            view.position = view.position + view.right * g_s17ViewOffset[0] + view.up * g_s17ViewOffset[1] + view.forward * g_s17ViewOffset[2];
            view.view = Matrix4::RotationX(-g_s17ViewPitch) * Matrix4::RotationY(-g_s17ViewYaw) * Matrix4::Translation(Vector3{-g_s17ViewOffset[0], -g_s17ViewOffset[1], -g_s17ViewOffset[2]}) * view.view;
            view.right = Vector3{view.view.m[0][0], view.view.m[0][1], view.view.m[0][2]};
            view.up = Vector3{view.view.m[1][0], view.view.m[1][1], view.view.m[1][2]};
            view.forward = Vector3{view.view.m[2][0], view.view.m[2][1], view.view.m[2][2]};
        }

        if(options.view && g_s17CameraStrafe != 0.0f)
        {
            options.view->view = Matrix4::Translation(Vector3{-g_s17CameraStrafe, 0.0f, 0.0f}) * options.view->view;
            options.view->position = options.view->position + options.view->right * g_s17CameraStrafe;
        }
#endif

        if(owner->GetCompositeWorld())
        {
            ChooseLevelEnvironment(owner, options);
            std::string environmentError;

            if(owner->RefreshEnvironmentPreview(false) && !ApplySceneEnvironment(environmentError))
            {
                Log::Error("A Local Level's sky could not be shown: " + environmentError);
            }

            RefreshSceneEnvironmentCalibration();
        }

        // R1.1: the cooked AIR configuration resolves through the shared path (no session override exists here). R1.5b: packaged frames
        // request AIR below when it was initialized for the scene.
        ResolvePackagedAirConfiguration(*owner);

        // R1.4b: the same controller as the Editor, fed from the archive, admitted only for a bake whose scene requests AIR (or the
        // diagnostics override). Between frames, before Render, which records the uploads; decoding stays on the controller's worker.
        const Vector3 residencyCamera = options.view ? options.view->position : demo.GetViewSettings().GetCamera().GetPosition();
        ReportPackagedVoxelResidency(UpdateVoxelResidency(owner, AdmitPackagedVoxelResidency(*owner), residencyCamera));

        // R1.5b: packaged AIR, as the Editor runs it. A scene activated after startup prepares here (startup prepared before its first
        // frame). The air field follows the scene runtime's identity (decision D2), so an unbaked scene, which has no residency, still
        // starts from a fresh field. The request is the Editor's BuildAirFrameRequest with production controls (running, no diagnostics),
        // built after physics publication from this frame's presented poses; Render records it after the residency uploads.
        PreparePackagedAir(*owner);
        FollowAirScene({owner->GetRuntimeIdentity(), m_physicsSimulation.GetSessionGeneration()});

        if(m_airConfiguration.enabled && m_renderer.IsAirFieldInitialized())
        {
            BuildAirFrameRequest(m_airRequest, m_airConfiguration, owner, m_voxelResidencyCameraOverride.value_or(residencyCamera),
                m_airDeltaOverrideForVerification.value_or(m_time.GetDeltaTime()), AirRequestControls{});
            options.air = m_airRequest;
        }

        // Foliage wind: the cooked scene's ambient wind and gusts (ResolvePackagedAirConfiguration), with AIR on or off.
        options.wind = BuildWindFrameRequest(m_airConfiguration, {owner->GetRuntimeIdentity(),
            m_physicsSimulation.GetSessionGeneration()}, false);
        // Matter MP0: the particles take the same ambient wind outside AIR.
        PublishSceneMatter(owner, options.wind, m_editor.IsMatterPaused());

        // R1.2b/R1.3: the cooked environmental haze, built as the Editor builds its request: the cooked mist appearance (payload 35;
        // earlier archives use the defaults) and the cooked project's Volumetrics settings. Only the haze is ever drawn here.
        options.airMist = BuildPackagedFogRequest(*owner, options);

        // Archive-only lighting from the cooked document; payloads before 11 carry no Lights, so
        // they render with their legacy sun exactly as before.
        options.sharedLighting = CaptureSharedSceneLightingForFrame(*owner->m_runtime);

        // Custom sky SK-1: Directional Lights' surface and glow textures come from the archive (Build Game cooks the ones the scene
        // names); one it lacks draws the plain disk.
        if(owner->IsArchiveActivation() && owner->ArchiveSource() && owner->ArchiveSource()->provider)
        {
            options.celestialTextureReader = [provider = owner->ArchiveSource()->provider](const std::string& path,
                std::vector<std::uint8_t>& bytes)
            {
                try
                {
                    const std::vector<std::byte> entry = provider->ReadEntry(PackagedBootstrap::CelestialTextureID(path),
                        EngineAssetPak::Type::Resource, PackagedBootstrap::CelestialTexturePayloadVersion,
                        PackagedBootstrap::MaximumCelestialTextureBytes);
                    bytes.resize(entry.size());

                    if(!entry.empty())
                    {
                        std::memcpy(bytes.data(), entry.data(), entry.size());
                    }

                    return !bytes.empty();
                }
                catch(const std::exception& exception)
                {
                    Log::Warning("Packaged celestial texture " + path + " is unavailable: " + exception.what());
                    return false;
                }
            };
        }

        PublishSceneDecals(owner);
        PublishSceneAccumulation(owner);
        // Physical sky S1: the cooked sky (payload 38; earlier archives derive Hdri or Neutral and have none). S4: an HDRI sky.
        options.physicalSky = owner->GetEffectivePhysicalSky();
        options.hdriSky = ActiveSceneUsesSkyHdri();
        // Post processing: the cooked project's look and quality, the cooked scene's look and Post Volumes, the game camera's lens.
        ResolvePostProcess(options, m_packagedRenderingSettings, owner, residencyCamera, true);
        options.frameDeltaSeconds = m_time.GetDeltaTime();
        // Atmosphere S-20: the cooked Weather block drives the clouds.
        ApplyWeather(options, owner);
        // S0.5: as in the Editor frame, observe the scene environment request (failure handling).
        PollSceneEnvironment();
        options.exposureReset = TakeExposureReset();
        options.loadingScreen = m_levelStreamingView.loadingScreen;
        // Cooked-game port: the cooked DLSS Frame Generation toggle, as the Editor passes its saved one each frame (Render
        // switches the present path between frames while Frame Generation is available).
        m_renderer.SetFrameGenerationRequested(IsFrameGenerationRequested(m_packagedRenderingSettings));
        // F-08: the cooked HDR display output settings, applied between frames.
        m_renderer.SetDisplayOutputRequest(ToDisplayOutputRequest(m_packagedRenderingSettings.display));
        m_renderer.ApplyDisplayOutput();

        const auto renderStarted = std::chrono::steady_clock::now();
        m_renderer.MarkLatencyRenderSubmitStart();
        FrameOrder::Enter(FrameOrder::Phase::Render);
        // Foliage wind: the plants' sway for this frame, on the scene Render draws.
        m_renderer.UpdateWind(demo.GetScene(), options);
        const auto result = m_renderer.Render(demo.GetScene(), demo.GetViewSettings(), options);
        const double renderMilliseconds = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - renderStarted).count();


        NoteStartupFrame(result);

        // M0c.4 Stage 4.0 diagnostics: full readiness while the request settles or changes, what was rendered every frame.
        if(m_readinessTrace)
        {
            const bool rendered = result == Renderer::FrameRenderResult::Rendered;
            const auto now = ConfigurationReadinessTrace::Clock::now();

            // The cooked request, not the presented configuration.
            const RenderingConfiguration& requested = m_packagedRenderingConfiguration;

            if(m_readinessTrace->NeedsEvaluation(requested, m_window.GetWidth(), m_window.GetHeight()))
            {
                const ConfigurationReadiness readiness =
                    m_renderer.EvaluateConfigurationReadiness(requested, m_window.GetWidth(), m_window.GetHeight());
                m_readinessTrace->Observe(readiness, m_renderer.GetRenderedConfiguration(), rendered, now);
            }
            else
            {
                m_readinessTrace->ObserveRendered(m_renderer.GetRenderedConfiguration(), rendered, now);
            }
        }
        if (result == Renderer::FrameRenderResult::Error)
        {
            Log::Error("Packaged renderer frame failed; requesting shutdown.");
            m_window.Close();
        }
        ReportPackagedLightingMode(renderMilliseconds);
        if (result == Renderer::FrameRenderResult::Rendered)
        {
            demo.GetScene().ClearChangedTransforms();
        }

        FrameOrder::Enter(FrameOrder::Phase::FrameBoundary);
        return;
    }

    DebugUI& debugUI = m_renderer.GetDebugUI();
    // PS.2C: the project's saved rendering settings are the configuration; the panel adds session overrides.
    debugUI.SetSavedRenderingSettings(GetActiveProject().GetProjectSettings().settings.rendering);

    // Physical sky S4: the Sky window's HDRI Sky picker, applied as the Debug combo's choice is (a failure is reported, the scene
    // keeps its sky).
    if (const auto skyHdri = m_editor.TakeSkyHdriRequest())
    {
        std::string environmentError;

        if (!AssignSceneEnvironment(*skyHdri, environmentError))
        {
            Log::Error("Failed to choose the HDRI sky: " + environmentError);
        }
    }

    if (debugUI.TakeOpenSkyWindowRequest())
    {
        m_editor.OpenSkyWindow();
    }

    if (debugUI.HasEnvironmentChangeRequest())
    {
        Renderer::FrameHitchProbe environmentProbe(
            m_renderer,
            Renderer::FrameHitchRegion::EngineEnvironment);
        const size_t environmentIndex = debugUI.ConsumeEnvironmentChangeRequest();

        std::string environmentError;
        if (!AssignSceneEnvironment(environmentIndex, environmentError))
        {
            Log::Error("Failed to switch scene environment: " + environmentError);
            m_window.Close();
            return;
        }
    }

    // Pending Stop must keep its original runtime alive before incompatible publication.
    if (PhysicsBlocksSceneEdits() && (m_demoSceneManager.HasPendingSceneChange() || m_pendingEditorMembership))
    {
        auto* owner = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
        if (!owner || !StopEditorPhysicsSimulation(*owner->m_runtime))
        {
            RefreshEditorPhysicsStatus(owner && !owner->IsArchiveActivation());
            return; // Defer the incompatible publication; retain its original owner.
        }
    }

    // Resolve queued mutations before scene replacement and before borrowing activeDemo.
    if (!AdvanceEditorMembership())
    {
        m_window.Close();
        return;
    }

    if (!ExecutePendingEditorMutations())
    {
        m_window.Close();
        return;
    }

    // S0.7B: a requested file scene is staged in steps (open, catalog, preparation, commit) while the current scene keeps
    // rendering. Steps continue within a frame while that frame's staging stays under a small budget, so a small scene
    // still stages and switches in one frame and a large one spreads its steps over frames; the switch below runs in the
    // frame that completes staging. The pending request blocks edits and the current scene's streaming meanwhile, as any
    // pending scene change does.
    bool fileSceneStaging = false;

    if (m_demoSceneManager.HasPendingFileSceneRequest() && !m_demoSceneManager.GetStagedFileScene())
    {
        constexpr double stagingBudgetMilliseconds = 4.0;
        const auto stagingStarted = std::chrono::steady_clock::now();
        bool staged = false;

        do
        {
            const StreamingTelemetry::Scope stagingTiming(StreamingTelemetry::Metric::SceneStagingNs,
                StreamingTelemetry::Metric::SceneStagingSteps);
            std::string error;

            if (!m_demoSceneManager.AdvanceRequestedFileSceneStaging(m_renderer.GetDevice(), m_renderer.GetResourceUploader(),
                    m_renderer.GetResourceDescriptorHeap(), m_demoVertexShader, m_demoPixelShader, staged, &error))
            {
                // As when staging inside activation failed: the current scene is preserved.
                Log::Error("File scene staging failed; keeping the current scene: " + error);
                m_editor.ReportLifecycleMessage("Cannot open scene; current scene preserved. " + error);
                m_demoSceneManager.CancelFileSceneRequest();
                break;
            }
        }
        while (!staged && std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - stagingStarted).count() <
            stagingBudgetMilliseconds);

        // A frame whose staging already exceeded the budget switches in the next frame, so the last step and the switch
        // never share one frame.
        const bool overBudget = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - stagingStarted).count() >=
            stagingBudgetMilliseconds;
        fileSceneStaging = m_demoSceneManager.HasPendingFileSceneRequest() && (!staged || overBudget);
    }

    if (m_demoSceneManager.HasPendingSceneChange() && !fileSceneStaging)
    {
        CancelEditorMembership("Scene replacement canceled the pending membership edit.");
        const auto switchStarted = std::chrono::steady_clock::now();
        if (m_diagnosticMeshToken || m_diagnosticCPUPreparation)
        {
            Log::Info("Mesh residency request canceled before scene switch.");
        }

        CancelMeshResidencyAcceptance();
        CancelViewportMaterialAssignment("Scene switch canceled the material assignment.");
        m_texturePreparation.Invalidate();
        m_meshPreparation.Invalidate();
        Renderer::FrameHitchProbe switchProbe(
            m_renderer,
            Renderer::FrameHitchRegion::EngineSwitch);

        // ECS phase 9 (9h-6): every scene change is a file request (the procedural demo switch is gone).
        if (!ActivateRequestedFileScene())
        {
            m_window.Close();
            return;
        }
    }

    std::optional<Renderer::FrameHitchProbe> uiProbe;

    if constexpr (Renderer::IsFrameHitchDiagnosticsEnabled())
    {
        uiProbe.emplace(m_renderer, Renderer::FrameHitchRegion::EngineUI);
    }

    // W4: lock authored edits while a composite World preview is active (before any Editor drawing or request processing).
    const auto* compositeScene = dynamic_cast<const FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
    m_editor.SetCompositePreview(compositeScene && compositeScene->GetCompositeWorld());
    ReportCompositeWorldActivation(compositeScene);
    ProcessCompositeSaveRequest(dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene()));

    const std::vector<EnvironmentAsset>& environments = m_renderer.GetAvailableEnvironments();
    // W3: the World environment editor offers the same HDRIs; built-in files are imported from the deployed assets on Apply.
    static const std::filesystem::path builtinEnvironmentRoot = WindowsWindow::GetExecutableDirectory() / "assets";
    m_editor.SyncWorldEnvironmentChoices(environments, builtinEnvironmentRoot);

    std::vector<std::string> environmentNames;
    environmentNames.reserve(environments.size());

    for (const EnvironmentAsset& environment : environments)
    {
        environmentNames.push_back(environment.displayName);
    }

    if(m_editor.TakeScriptRefreshRequest() && !m_projectOwnershipLost && !PhysicsBlocksSceneEdits())
    {
        std::string scriptError;

        if(!ProjectScriptAssets::Reconcile(GetActiveProject().GetPaths(), m_projectAssetRegistry, scriptError))
        {
            Log::Warning("Script discovery: " + scriptError);
        }
    }

    if (m_editor.NeedsThumbnailReset())
    {
        m_editor.ResetThumbnailRequests();
    }

    // Integrate prior-frame revisions before streaming; current UI revisions are collected later.
    ProcessWorkingMaterialNotifications();
    ProcessSavedMaterialRevisions();
    PublishWorkingMaterialParameters();
    ProcessSceneTextureStreaming(false);

    m_editor.SetThumbnailCompletedFence(m_renderer.GetEditorCompletedFence());

    // F-08: HDR display output follows the saved settings and the display, switched before the UI frame begins and before the
    // final scene image is taken for the viewport (both may be recreated).
    m_renderer.SetDisplayOutputRequest(ToDisplayOutputRequest(debugUI.GetEffectiveRenderingSettings().display));
    m_renderer.ApplyDisplayOutput();

    // Workspace layout defines the image extent before resize and viewport input.
    debugUI.BeginFrame();

    IDemoScene& activeDemo = m_demoSceneManager.GetActiveScene();

    m_editor.SetSceneOperationPending(m_pendingEditorMembership.has_value() || m_pendingSceneObjectCreation.has_value() ||
                                      m_pendingSceneObjectRestoration.has_value() || m_pendingSceneObjectDeletion.has_value() ||
                                      m_pendingMaterialAssignment.has_value() || m_pendingEditorSceneOperation.has_value() ||
                                      m_pendingEditorOpen.has_value() || m_demoSceneManager.HasPendingSceneChange());
    const auto* physicsOwner = dynamic_cast<const FileBackedDemoScene*>(&activeDemo);
    RefreshEditorPhysicsStatus(physicsOwner && !physicsOwner->IsArchiveActivation());
    RefreshEditorGameStatus(physicsOwner && !physicsOwner->IsArchiveActivation());
    const auto& viewportRectangle = m_editor.PrepareWorkspace(activeDemo, m_demoSceneManager, debugUI);
    const ImVec2 framebufferScale = ImGui::GetIO().DisplayFramebufferScale;

    if (viewportRectangle.size.x <= 0.0f || viewportRectangle.size.y <= 0.0f)
    {
        // The menu remains usable with a hidden/empty viewport. Honor Stop and
        // cleanup retries without advancing time or successful-frame history.
        auto* owner = dynamic_cast<FileBackedDemoScene*>(&activeDemo);
        ProcessEditorGamePlay(owner ? owner->m_runtime.get() : nullptr, 0.0, owner && !owner->IsArchiveActivation(), 0, 0);
        ProcessEditorPhysicsSimulation(owner ? owner->m_runtime.get() : nullptr, 0.0,
            owner && !owner->IsArchiveActivation() && !owner->GetCompositeWorld());
        m_editor.SuspendViewportInteraction();
        m_editor.DrawMaterialLeaveConfirmation(activeDemo, GetActiveProject().GetPaths(), m_projectAssetRegistry);
        ProcessEditorSceneRequests(activeDemo);
        ImGui::EndFrame();
        return;
    }

    const auto renderPixels = [](float logical, float scale) -> unsigned int
    {
        const double pixels = static_cast<double>(logical) * static_cast<double>(scale);

        if (!std::isfinite(pixels) || pixels <= 0.0)
        {
            return 0;
        }

        return static_cast<unsigned int>((std::clamp)(std::floor(pixels), 1.0, 16384.0));
    };
    const unsigned int sceneWidth = renderPixels(viewportRectangle.size.x, framebufferScale.x);
    const unsigned int sceneHeight = renderPixels(viewportRectangle.size.y, framebufferScale.y);

    // Coalesce splitter movement without storing a potentially stale pending extent.
    // The release frame always uses the latest finalized layout.
    const bool resizeScene = !m_editor.IsWorkspaceSplitterDragging() || m_renderer.HasPendingDlssFallback();

    // UPSCALING.2C: applied by the ResizeScene below (and so also deferred while a splitter drags). It
    // uses the panel's state before this frame's settings window is drawn, as it always has.
    // M0c.4: the presented configuration. A request whose identity differs is prepared while this one keeps rendering,
    // and its render scale applies in the frame that first presents it.
    UpdateSceneMaterialTierHint();
    const RenderingConfiguration& presentedConfiguration =
        m_renderer.SelectPresentedConfiguration(ApplyStartupSwitchTest(debugUI.GetRenderingConfiguration()));
    ApplyRenderScale(presentedConfiguration, m_renderer, m_renderer.IsPresentedDlssEligible(), debugUI.ConsumeDlssRetry());

    if (sceneWidth == 0 || sceneHeight == 0 || (resizeScene && !m_renderer.ResizeScene(sceneWidth, sceneHeight)))
    {
        Log::Error("Scene viewport resize failed; requesting application shutdown.");
        ImGui::EndFrame();
        m_window.Close();
        return;
    }

    Renderer::FinalSceneImage finalSceneImage{};

    if (!m_renderer.TryGetFinalSceneImage(finalSceneImage))
    {
        Log::Error("Final scene image is unavailable; requesting application shutdown.");
        m_window.Close();
        return;
    }

    // During dragging the camera follows the retained texture extent, not the requested layout extent.
    m_demoSceneManager.SetAspectRatio(static_cast<float>(finalSceneImage.width) /
                                    static_cast<float>(finalSceneImage.height));

    const ProjectPaths& inspectorPaths = GetActiveProject().GetPaths();
    auto viewportPublication = m_renderer.GetSelectionPublicationIdentity(activeDemo.GetScene());
    m_editor.SetViewportPublicationIdentity(viewportPublication.rendererLifetime, viewportPublication.bindingEpoch);

    // UPSCALING.3B: the extents the renderer actually holds (after the ResizeScene above).
    const Renderer::SceneResolution resolution = m_renderer.GetSceneResolution();
    m_editor.SetViewportResolutionInfo({resolution.outputWidth, resolution.outputHeight, resolution.renderWidth,
        resolution.renderHeight, m_renderer.GetPresentationModeName()});
    ReportAssetPreviewStatus(finalSceneImage);
    const auto editorDrawStart = std::chrono::steady_clock::now();
    m_editor.Draw(activeDemo, m_demoSceneManager, debugUI, finalSceneImage.srv.ptr,
                  finalSceneImage.width, finalSceneImage.height, m_time.GetDeltaTime(),
                  inspectorPaths, m_projectAssetRegistry, m_renderer.GetMaterialPreviewImage());
    m_frameCpuTimings.editorDraw = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - editorDrawStart).count();

    if(const EditorPhaseTiming::Frame* editorPhases = m_editor.GetPhaseTiming())
    {
        // Editor speed P6: the Renderer's thumbnail work runs after Editor::Draw; the budget still holds the previous frame's
        // totals here (it restarts in PrepareMaterialPreviewTextures).
        EditorPhaseTiming::Frame phases = *editorPhases;
        const ThumbnailFrameBudget::State& thumbnails = ThumbnailFrameBudget::Current();

        if(thumbnails.frame != 0)
        {
            phases.durations[static_cast<size_t>(EditorPhaseTiming::Phase::RendererThumbnails)] = thumbnails.frameMilliseconds;
            phases.durations[static_cast<size_t>(EditorPhaseTiming::Phase::RendererThumbnailItems)] = thumbnails.spentMilliseconds;
        }

        m_renderer.RecordEditorPhaseTiming(phases);
    }

    if(!m_projectNotice.empty())
    {
        ImGui::SetNextWindowSize(ImVec2(520, 0), ImGuiCond_FirstUseEver);
        bool visible = true;
        ImGui::Begin("Project notification", &visible, ImGuiWindowFlags_AlwaysAutoResize);
        ImGui::PushTextWrapPos(500);
        ImGui::TextUnformatted(m_projectNotice.c_str());
        ImGui::PopTextWrapPos();

        if(ImGui::Button("Dismiss") || !visible)
        {
            m_projectNotice.clear();
        }

        ImGui::End();
    }

    const PathTraceReferenceStatus& pathTraceStatus = m_renderer.GetPathTraceReferenceStatus();
    debugUI.SetSecondaryShadowVisibilityStatus(pathTraceStatus.secondaryShadowRayQueryReady,
        pathTraceStatus.secondaryShadowRayQueryActive,
        pathTraceStatus.visibilityTimingEpoch + m_renderer.GetShaderLibrary().GetLibraryCompileCount());
    debugUI.SetGpuTimingRenderState(resolution.renderWidth, resolution.renderHeight, resolution.outputWidth,
        resolution.outputHeight, m_renderer.IsDlssActiveLastFrame());
    debugUI.SetPathTraceReferenceStatus(pathTraceStatus.availability, pathTraceStatus.unavailableReason,
        pathTraceStatus.activeLastFrame, pathTraceStatus.accumulatedSamples, pathTraceStatus.resourceBytes);
    debugUI.SetPathTracingAvailability(m_renderer.GetPathTracingAvailability());
    debugUI.SetSharcStatus(m_renderer.GetSharcStatus());
    // The snapshot of the last recording; this frame's request reaches the Renderer after the UI is drawn.
    debugUI.SetLightingModeTransitionStatus(m_renderer.GetLightingModeTransitionStatus());
    debugUI.SetSkyEditedInLevelSky(dynamic_cast<const FileBackedDemoScene*>(&activeDemo) != nullptr);
    // Pass Timings' Presented FPS counts the Frame Generation present path's presents, generated frames included.
    const FramePresenter::Statistics framePresentation = m_renderer.GetFramePresentationStatistics();
    debugUI.SetFramePresentationCounts(m_renderer.IsFrameGenerationPresentationActive(), framePresentation.presents,
        framePresentation.generatedPresents);
    debugUI.DrawPerformanceWindow(environmentNames, m_renderer.GetCurrentEnvironmentIndex(),
                                  m_renderer.GetStatistics());
    debugUI.DrawLightingModeTransitionIndicator(viewportRectangle.position.x, viewportRectangle.position.y,
        viewportRectangle.size.x, viewportRectangle.size.y);

    const auto* activeFileScene = dynamic_cast<const FileBackedDemoScene*>(&activeDemo);
    if(const auto request = m_editor.TakeMeshImportUnitsRequest())
    {
        std::string error;
        ChangeMeshImportUnits(inspectorPaths, *request, activeFileScene, error);
        m_editor.OnMeshImportUnitsCompleted(request->expected.id, error);
    }

    ProcessAssetEditorRequests(inspectorPaths);

    m_editor.ProcessAssetRename(inspectorPaths, m_projectAssetRegistry,
        activeFileScene ? activeFileScene->GetScenePath() : std::filesystem::path{});
    m_editor.ProcessAssetDeletion(inspectorPaths, m_projectAssetRegistry);
    m_editor.ProcessAssetMove(inspectorPaths, m_projectAssetRegistry);
    m_editor.ProcessMissingAssetCleanup(inspectorPaths, m_projectAssetRegistry, activeFileScene);
    m_editor.ProcessSceneMembership(inspectorPaths, m_projectAssetRegistry, activeFileScene);
    m_editor.ProcessLevelEditing(inspectorPaths, m_projectAssetRegistry, activeFileScene);

    // W3: after a membership or World environment change, the open Local Level re-reads its World (never shows stale inherited values).
    if(m_editor.TakeEnvironmentWorldChanged())
    {
        if(auto* owner = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene()); owner && !owner->IsArchiveActivation() &&
            owner->RefreshEnvironmentPreview(true))
        {
            std::string environmentError;

            if(!ApplySceneEnvironment(environmentError))
            {
                Log::Error("Scene environment preview update failed: " + environmentError);
            }
        }
    }

    for (const auto& drop : m_window.TakeFileDrops())
    {
        if (m_projectOwnershipLost)
        {
            continue; // Fail closed: no imports into a project whose ownership is unverified.
        }

        // Win32 drops are client-relative. ImGui's main viewport uses client
        // coordinates in this non-platform-viewport backend, not desktop pixels.
        const ImVec2 origin = ImGui::GetMainViewport()->Pos;
        m_editor.ImportFileDrop(drop.files, origin.x + static_cast<float>(drop.x),
            origin.y + static_cast<float>(drop.y), inspectorPaths, m_projectAssetRegistry);
    }

    if(m_editor.TakeApplicationCloseApproval())
    {
        m_editor.RequestApplicationClose();
    }

    // Queue current Editor intents; their mutation executors run at the next frame boundary.
    if (auto request = m_editor.TakeSceneHistoryReplayRequest())
    {
        std::string error;
        bool accepted = false;

        // ECS phase 6 (6c): a replay that only removes objects commits in place when it can.
        if (request->membership && request->delta && !request->hierarchy &&
            (ReplayRemovalInPlace(activeDemo, *request) || ReplayInsertionInPlace(activeDemo, *request)))
        {
            accepted = true;
        }
        else if (request->membership && request->delta && !request->hierarchy &&
            !m_editor.BuildHierarchyReplayEdit(activeDemo, *request, error))
        {
            m_editor.CompleteSceneHistoryReplay(request->identity, false, error);
            accepted = true;
        }
        else if (request->membership)
        {
            const auto operationID = request->identity.operationID, epoch = request->identity.epoch;
            if (!BeginEditorMembership(std::move(*request), true, error))
            {
                m_editor.CompleteObjectDeletionHistory(operationID, epoch, false, error);
            }
            accepted = true; // Membership path completed its own failure callback.
        }
        else if (request->identity.redo)
        {
            const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&activeDemo);
            const auto target = owner ? owner->GetObjectMetadata(request->object.id, &error) : std::nullopt;

            if (target)
            {
                accepted = RequestSceneObjectDeletion(*target, error, request->identity);
            }
            else
            {
                error = "Redo deletion target no longer exists in the active scene.";
            }
        }
        else
        {
            const auto identity = GetSceneObjectRestorationIdentity();

            if (identity)
            {
                accepted = RequestSceneObjectRestoration(request->object, request->insertionIndex,
                    *identity, error, false, request->identity);
            }
            else
            {
                error = "Undo restoration cannot establish the active scene/session identity.";
            }
        }

        if (!accepted)
        {
            m_editor.CompleteSceneHistoryReplay(request->identity, false, error);
        }
    }

    if (auto request = m_editor.TakeSceneObjectDeletionRequest())
    {
        std::string error;

        if (!BeginEditorMembershipDeletion(*request, error))
        {
            m_editor.OnSceneObjectDeletionCompleted(activeDemo, *request, false, error);
        }
    }

    if (auto request = m_editor.TakeSceneDuplicationRequest())
    {
        std::string error;
        const auto operationID = request->identity.operationID, epoch = request->identity.epoch;
        auto* duplicateOwner = dynamic_cast<FileBackedDemoScene*>(&activeDemo);

        // ECS phase 6 (6f): a duplication staged as a delta is inserted in place, or built into the whole edit for the membership
        // path.
        if (request->delta && !request->hierarchy && duplicateOwner && !m_pendingEditorMembership &&
            request->deltaStamp == Editor::CaptureDeltaStamp(activeDemo) &&
            !m_pendingSceneObjectCreation && !m_pendingSceneObjectDeletion && !m_pendingSceneObjectRestoration &&
            !m_pendingMaterialAssignment && !m_pendingEditorSceneOperation && !m_demoSceneManager.HasPendingSceneChange() &&
            CommitInsertionInPlace(*duplicateOwner, request->delta->added, "duplication"))
        {
            auto selection = request->identity.selectionID ? duplicateOwner->GetObjectMetadata(*request->identity.selectionID) :
                std::nullopt;
            m_editor.PublishRestoredObjectSelection(*duplicateOwner, std::move(selection),
                std::string(m_demoSceneManager.GetActiveSceneName()), false);
            m_editor.CompleteObjectDeletionHistory(operationID, epoch, true, {});
            m_editor.SetSceneOperationPending(false);
        }
        else if (request->delta && !request->hierarchy && !m_editor.BuildHierarchyReplayEdit(activeDemo, *request, error))
        {
            m_editor.CompleteObjectDeletionHistory(operationID, epoch, false, error);
        }
        else if (!BeginEditorMembership(std::move(*request), false, error))
        {
            m_editor.CompleteObjectDeletionHistory(operationID, epoch, false, error);
        }
    }

    if (auto request = m_editor.TakePrimitiveCreationRequest())
    {
        std::string error;
        if (!BeginPrimitiveCreation(*request, error))
        {
            m_editor.OnMeshCreationCompleted(false, error);
        }
    }

    if(auto request = m_editor.TakeEmptyObjectCreationRequest())
    {
        std::string error;

        if(!BeginEmptyObjectCreation(*request, error))
        {
            m_editor.OnEmptyObjectCreationFailed(error);
        }
    }

    if(auto request = m_editor.TakeCameraObjectCreationRequest())
    {
        std::string error;

        if(!BeginCameraObjectCreation(*request, error))
        {
            m_editor.OnCameraObjectCreationFailed(error);
        }
    }

    if(auto request = m_editor.TakeLightObjectCreationRequest())
    {
        std::string error;

        if(!BeginLightObjectCreation(*request, error))
        {
            m_editor.OnLightObjectCreationFailed(error);
        }
    }

    if(auto request = m_editor.TakeProbeVolumeObjectCreationRequest())
    {
        std::string error;

        if(!BeginProbeVolumeObjectCreation(*request, error))
        {
            m_editor.OnProbeVolumeObjectCreationFailed(error);
        }
    }

    if(auto request = m_editor.TakeDecalObjectCreationRequest())
    {
        std::string error;

        if(!BeginDecalObjectCreation(*request, error))
        {
            m_editor.OnDecalObjectCreationFailed(error);
        }
    }

    if (auto request = m_editor.TakeMeshCreationRequest())
    {
        const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&activeDemo);
        std::string error;

        if (!owner || owner->GetRuntimeIdentity() != request->runtimeIdentity)
        {
            m_editor.OnMeshCreationCompleted(false, "Scene changed before the drop could be queued.");
        }
        else if (!RequestSceneObjectCreation(request->meshReference, request->transform, error,
            "builtin:default", std::move(request->name), GetMeshDefaultMaterials(request->meshReference)))
        {
            m_editor.OnMeshCreationCompleted(false, error);
        }
    }

    if (auto request = m_editor.TakeMaterialAssignmentRequest())
    {
        std::string error;

        bool queued = false;

        if (request->slotID && m_editor.GetSelectedObject() != request->selection.runtimeIndex)
        {
            error = "Material slot assignment cancelled because the selected scene object changed.";
        }
        else
        {
            queued = request->slotID ?
                RequestMaterialSlotAssignment(request->selection, *request->slotID, request->slotMaterial, error) :
                RequestMaterialAssignment(request->selection, std::move(request->reference), error);
        }

        if (queued && request->slotID)
        {
            m_pendingMaterialAssignment->requireEditorSelection = true;
        }

        if (!queued)
        {
            Log::Warning("Inspector material assignment rejected: " + error);
            m_editor.OnMaterialAssignmentCompleted(request->selection, false,
                error);
        }
    }

    const auto buildStatus = m_buildGame.Poll();
    if (buildStatus.message != m_buildGameLastMessage)
    {
        m_buildGameLastMessage = buildStatus.message;
        m_editor.SetBuildGameStatus(buildStatus);
    }
    if (m_editor.TakeBuildGameCancel())
    {
        m_buildGame.Cancel();
    }
    if (const auto build = m_editor.TakeBuildGameRequest())
    {
        std::string error;
        bool startupSceneUnsaved = false;

        if (!StartBuildGame(build->settings, error, build->saveStartupScene, &startupSceneUnsaved))
        {
            m_editor.SetBuildGameStatus({false, false, 0, error});
        }
        else
        {
            m_editor.SetBuildGameStatus(m_buildGame.Poll());
        }

        m_editor.SetBuildStartupSceneUnsaved(startupSceneUnsaved);
    }

    ProcessProjectOwnership();
    ProcessPendingRelaunch();

    if (const auto startupScene = m_editor.TakeStartupSceneRequest())
    {
        std::string message;
        const bool changed = SetProjectStartupScene(*startupScene, message);
        m_editor.OnStartupSceneChanged(changed, std::move(message));
    }

    // PS.3: a Project Settings draft saved through the one save path; the next frame renders it.
    if(const auto projectSettings = m_editor.TakeProjectSettingsSaveRequest())
    {
        std::string message;
        const bool saved = SaveProjectSettings(*projectSettings, message);
        m_editor.OnProjectSettingsSaveCompleted(saved, std::move(message));
    }

    ProcessEditorSceneRequests(activeDemo);

    if(m_window.ShouldClose())
    {
        ImGui::EndFrame();
        return;
    }

    ProcessEditorMaterialRequests();
    m_pendingSavedMaterialRevisions = m_editor.TakeSavedMaterialRevisions();
    m_pendingWorkingMaterialRevisions = m_editor.TakeWorkingMaterialRevisions();

    // Demo changes precede the structural fallback rebuild.
    activeDemo.Update(m_time.GetDeltaTime());

    if constexpr (Renderer::IsFrameHitchDiagnosticsEnabled())
    {
    }

    uiProbe.reset();

    // p2b: a working color space change switches before the scene's resources are checked, so its material table is
    // rebuilt in this frame.
    SwitchRequestedWorkingColorSpace(activeDemo, debugUI);

    Scene& activeScene = activeDemo.GetScene();

    if (activeScene.GetStructureRevision() != m_renderedSceneStructureRevision)
    {
        Renderer::FrameHitchProbe rebuildProbe(
            m_renderer,
            Renderer::FrameHitchRegion::EngineRebuild);

        if (!DrainAndResolveEditorScene(activeDemo))
        {
            Log::Error("GPU drain failed before scene rebuild; requesting shutdown.");

            m_window.Close();
            return;
        }

        if (!m_renderer.ReleaseSceneResources())
        {
            Log::Error("Scene resource release rejected before scene rebuild; requesting shutdown.");

            m_window.Close();
            return;
        }

        if (!m_renderer.InitializeSceneResources(activeScene, activeDemo.GetMaterials()))
        {
            Log::Error("Failed to rebuild renderer resources after scene structure change.");
            m_window.Close();

            return;
        }

        m_renderedSceneStructureRevision = activeScene.GetStructureRevision();
        Log::Info("Scene resources rebuilt after a scene structure change.");
    }

    // Asset editor stage 2: a Full asset view in front renders its own scene instead of the level (DESIGN.md section 3.2). The
    // level is frozen meanwhile (D2): no residency acceptance, texture streaming, physics steps or AIR. During Game Play the tab
    // shows Fast. The preview is released in the background 5 s after the last Full frame (D6).
    const std::optional<AssetPreviewStageRequest> assetPreview = m_gameRuntime.IsActive() ? std::nullopt :
        m_editor.GetAssetPreviewStageRequest();

    if(!m_assetPreviewStage)
    {
        m_assetPreviewStage.reset(new AssetPreviewStage());
    }

    if(assetPreview)
    {
        m_assetPreviewLastWanted = std::chrono::steady_clock::now();
    }
    else if(m_assetPreviewStage->HasResources() &&
        std::chrono::steady_clock::now() - m_assetPreviewLastWanted >= std::chrono::seconds(5))
    {
        m_assetPreviewStage->Release(m_renderer);
    }

    m_assetPreviewStage->Collect(m_renderer);

    RendererOptions rendererOptions{};
    rendererOptions.materialPreview = m_editor.GetMaterialPreviewRequest();
    m_renderer.PrepareMaterialPreviewTextures(rendererOptions.materialPreview, m_projectAssetRegistry);
    // Poll even with the browser hidden, so cancelled CPU work and completed GPU resources retire.
    // This follows asset mutations and precedes frame recording.
    m_renderer.PollMeshThumbnails(inspectorPaths, m_projectAssetRegistry);

    // PS.2B: the resolved rendering configuration (the Debug panel through the shared resolver until PS.2C).
    // R1.3: resolved once per frame; the fog request below reads its Volumetrics settings too.
    // M0c.4: this frame's settings window may have changed the request; its per-frame values apply now, a new identity
    // from the next frame (the scale above was applied for the selected identity).
    const RenderingConfiguration frameRenderingConfiguration =
        m_renderer.PresentConfiguration(StartupSwitchTestRequest(debugUI.GetRenderingConfiguration()));
    ApplyRenderingConfiguration(frameRenderingConfiguration, m_renderer, rendererOptions);
#if defined(ENGINE_HAS_S0_RELEASE_DRIVER)
    // RT perf round 5 bias check (S0ReleaseDriver.inl, ENGINE_RTPERF_ACCUM): raw path-traced frames, no denoiser or jitter,
    // so the accumulation is their progressive mean.
    static const bool rtperfAccumulate = std::getenv("ENGINE_RTPERF_ACCUM") != nullptr;
    // ENGINE_RTPERF_ACCUM_KEEP_DENOISER=1: keep the project's denoiser, so signal extraction (and the extraction-only hybrid
    // firefly clamp) runs while the accumulation is measured.
    static const bool rtperfKeepDenoiser = [] {
        const char* value = std::getenv("ENGINE_RTPERF_ACCUM_KEEP_DENOISER");
        return value && std::string(value) == "1";
    }();

    if(rtperfAccumulate)
    {
        if(!rtperfKeepDenoiser)
        {
            rendererOptions.pathTraceDenoiserMode = PathTraceDenoiserMode::Off;
        }

        rendererOptions.pathTraceCameraJitter = false;
    }
#endif
    rendererOptions.frameDeltaSeconds = m_time.GetDeltaTime();
    // S0.5: observe the scene environment request (failure handling; the exposure snap is applied by the publication).
    PollSceneEnvironment();
    rendererOptions.exposureReset = TakeExposureReset();

    const size_t selectedObject = m_editor.GetSelectedObject();

    if (m_editor.GetSelectionStructureRevision() == activeScene.GetStructureRevision() &&
        selectedObject < activeScene.GetSlots().Count())
    {
        rendererOptions.selectedObject = selectedObject;
        rendererOptions.selectedObjects = m_editor.GetSelectedObjects();
    }
    if (const auto hover = m_editor.GetMaterialDropHighlight(activeDemo); hover &&
        std::find(rendererOptions.selectedObjects.begin(), rendererOptions.selectedObjects.end(), *hover) ==
            rendererOptions.selectedObjects.end())
    {
        rendererOptions.selectedObjects.push_back(*hover);
    }

    std::optional<Renderer::FrameHitchProbe> renderProbe;

    if constexpr (Renderer::IsFrameHitchDiagnosticsEnabled())
    {
        renderProbe.emplace(m_renderer, Renderer::FrameHitchRegion::EngineRender);
    }

    const auto residencyStart = std::chrono::steady_clock::now();
    ProcessMeshResidencyDiagnostics();
    const auto textureStart = std::chrono::steady_clock::now();

    if(!assetPreview)
    {
        ProcessSceneTextureStreaming(true);
    }

    m_frameCpuTimings.residency = std::chrono::duration<double, std::milli>(textureStart - residencyStart).count();
    m_frameCpuTimings.textureStreaming = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - textureStart).count();

    // Coordinated publication boundary: all editor/assets, scene update/rebuild
    // and thumbnail/preview preparation above are complete. Final validation
    // and the noexcept ownership/binding transfer finish before Render records.
    const auto acceptStart = std::chrono::steady_clock::now();

    if(!assetPreview)
    {
        AcceptPreparedMeshResidencyForFrame(activeDemo);
    }

    m_frameCpuTimings.acceptResidency = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - acceptStart).count();
    m_lastStreamingMilliseconds += m_frameCpuTimings.acceptResidency;
    ObserveAutomaticResidencyFrame();

    // Accept bindings before physics validates and publishes the current presentation.
    ProcessViewportMaterialAssignment(activeDemo);
    ProcessIncrementalMaterialAssignment(activeDemo);
    auto* physicsScene = dynamic_cast<FileBackedDemoScene*>(&activeDemo);
    // A World plays with its levels streaming; the Physics Simulation tool works on ordinary scenes only.
    const bool playableScene = physicsScene && !physicsScene->IsArchiveActivation();
    const bool editableFileScene = physicsScene && !physicsScene->IsArchiveActivation() && !physicsScene->GetCompositeWorld();
    // Game Play first: while it owns the shared simulation, the Physics Simulation tool steps aside.
    ProcessEditorGamePlay(physicsScene ? physicsScene->m_runtime.get() : nullptr, m_time.GetDeltaTime(),
        playableScene, finalSceneImage.width, finalSceneImage.height);
    ProcessEditorPhysicsSimulation(physicsScene ? physicsScene->m_runtime.get() : nullptr,
        assetPreview ? 0.0 : m_time.GetDeltaTime(), editableFileScene);
    const bool gamePlaying = m_gameRuntime.IsActive();

    if (gamePlaying)
    {
        // The viewport shows the running game: gameplay camera, no Editor selection or overlays.
        std::string cameraError;

        if (!m_gameRuntime.ResolveView(*physicsScene->m_runtime, finalSceneImage.width, finalSceneImage.height,
            rendererOptions.view, cameraError))
        {
            m_gameMessage = "Game Play stopped: " + cameraError;
            Log::Warning(m_gameMessage);
            m_gameStopping = !m_gameRuntime.Stop(*physicsScene->m_runtime, m_renderer);
            RefreshEditorGameStatus(playableScene);
        }

        rendererOptions.selectedObject = (std::numeric_limits<std::size_t>::max)();
        rendererOptions.selectedObjects.clear();
    }

    // Capture after physics publication so mesh and collider use the same accepted pose.
    // This stack-owned payload outlives the synchronous Render call; Renderer retains none of it.
    const auto overlayStart = std::chrono::steady_clock::now();
    const auto colliderOverlay = gamePlaying ? std::nullopt : CaptureEditorColliderOverlayForFrame(
        physicsScene ? physicsScene->m_runtime.get() : nullptr, playableScene);
    m_frameCpuTimings.overlays = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - overlayStart).count();
    if (colliderOverlay)
    {
        rendererOptions.editorColliderOverlay = &*colliderOverlay;
    }

    // Lighting uses the same accepted presentation as the meshes and overlays of this frame.
    if (physicsScene)
    {
        ChooseLevelEnvironment(physicsScene, rendererOptions);
        // W3: the standalone preview environment (World inheritance, Local overrides). A changed effective sky goes through the S0.5
        // asynchronous environment request; its intensity through the calibration check below.
        if(!physicsScene->IsArchiveActivation() && physicsScene->RefreshEnvironmentPreview(false))
        {
            std::string environmentError;

            if(!ApplySceneEnvironment(environmentError))
            {
                Log::Error("Scene environment preview update failed: " + environmentError);
            }
        }

        RefreshSceneEnvironmentCalibration();
        rendererOptions.sharedLighting = CaptureSharedSceneLightingForFrame(*physicsScene->m_runtime);
        PublishSceneDecals(physicsScene);
        PublishSceneAccumulation(physicsScene);
        // Physical sky S1: the effective physical sky (World inheritance, Local overrides), or the value being dragged in the Sky
        // window, which re-bakes live and commits as one edit on release.
        rendererOptions.physicalSky = m_editor.GetRenderedPhysicalSky(*physicsScene);
        rendererOptions.physicalSkyUpdateRequest = m_editor.ConsumeSkyUpdateRequest();
        // S4: the HDRI sky this scene requested (ApplySceneEnvironment).
        rendererOptions.hdriSky = ActiveSceneUsesSkyHdri();
    }

    // Post processing: the project's look (or the scene's), the Post Volumes around the camera, the viewing camera's lens. The
    // viewport's Post Processing toggle turns it off for lighting work, never during Play.
    ResolvePostProcess(rendererOptions, debugUI.GetEffectiveRenderingSettings(), physicsScene,
        rendererOptions.view ? rendererOptions.view->position : activeDemo.GetViewSettings().GetCamera().GetPosition(),
        gamePlaying || m_editor.IsViewportPostProcessingShown());

    // Area lights AL6: source textures are paths relative to the project.
    rendererOptions.areaLightTextureRoot = GetActiveProject().GetPaths().GetRoot();

    // The lens's dirt texture: a path relative to the project (packaged games use the built-in dirt until textures are cooked for it).
    if(rendererOptions.postProcess.lens.lensDirt && !rendererOptions.postProcess.lens.lensDirtTexture.empty())
    {
        rendererOptions.postProcess.lensDirtFile =
            GetActiveProject().GetPaths().GetRoot() / std::filesystem::path(rendererOptions.postProcess.lens.lensDirtTexture);
    }

    // The grade's .cube: a path relative to the project (packaged games: not cooked yet, the grade runs without it).
    if(rendererOptions.postProcess.look.grading && !rendererOptions.postProcess.look.grade.lut.empty())
    {
        rendererOptions.postProcess.gradeLutFile =
            GetActiveProject().GetPaths().GetRoot() / std::filesystem::path(rendererOptions.postProcess.look.grade.lut);
    }

    // Atmosphere S-20: the effective Weather block drives the clouds (none: the sky's own layers, as before).
    {
        const auto weatherStart = std::chrono::steady_clock::now();
        ApplyWeather(rendererOptions, physicsScene);
        m_weatherApplyMilliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - weatherStart).count();
    }

    // VX.5: static voxel residency follows the scene's published bake and the camera that renders this frame (the Game Play
    // camera while playing). Between frames; the Renderer records the uploads at the start of its next frame.
    {
        // R1.4b: file and archive activations alike (an archive activation reads its bake from its archive).
        const Vector3 camera = rendererOptions.view ? rendererOptions.view->position : activeDemo.GetViewSettings().GetCamera().GetPosition();
        UpdateVoxelResidency(physicsScene, true, camera);

        // AIR.1: the air field follows the same camera; a different scene starts from a fresh field. R1.5b: keyed by the scene runtime's
        // identity, which is the residency's whenever residency runs (in the Editor, always for a scene), so the two never disagree.
        // R1.6: and by the physics session, so each Play or Physics Simulation Start and each Stop starts from a fresh field.
        FollowAirScene({physicsScene && physicsScene->m_runtime ? physicsScene->GetRuntimeIdentity() : 0,
            m_physicsSimulation.GetSessionGeneration()});

        // R1.1: the simulation configuration comes from ResolveAirSimulation alone: the Editor's Play or Physics Simulation session
        // override, else the active scene's block (file or cooked), else the defaults. The Air window keeps pause, the views and Reset.
        const Editor::AirEditorSettings& air = m_editor.GetAirSettings();
        // W3: the active scene's resolved environment (a World's AIR simulation with the Local Level's wind override, or its own).
        const std::optional<SceneDocument> airView = physicsScene && physicsScene->m_runtime ?
            std::optional<SceneDocument>(EnvironmentView(*physicsScene)) : std::nullopt;
        const SceneDocument* airDocument = airView ? &*airView : nullptr;
        const std::optional<AirSimulationSettings> airOverride = physicsScene && physicsScene->m_runtime ?
            m_editor.GetAirSimulationOverride(physicsScene->GetRuntimeIdentity()) : std::nullopt;
        m_airConfiguration = ResolveAirSimulation(airDocument, airOverride);
        const AirSimulationSettings& simulation = m_airConfiguration;

        // R1.1: packaged frames never reach this block (they render from their own branch; ResolvePackagedAirConfiguration). The
        // gate stays as a backstop, so AIR could not run in a packaged runtime even if that changed.
        const bool airExecutionAllowed = m_startup.mode != EngineStartup::Mode::PackagedRuntime;
        const bool airEnabled = simulation.enabled && airExecutionAllowed;

        // R1.5b: the Editor's own inputs (the Air window's pause, mist pause and divergence view, and the diagnostic overrides); the
        // request itself is BuildAirFrameRequest's, shared with packaged frames.
        AirRequestControls controls;
        controls.paused = air.paused;
        controls.mistPaused = air.mistPaused;
        controls.pressureDiagnostics = air.showDivergence;

        // AIR.4F.2d.4 Stage 2c.4: the conservative mist transport is the default for projected steps (AirField keeps the advective one
        // without the projection). ENGINE_AIR_CONSERVATIVE_MIST (diagnostic A/B): "0" selects the advective transport everywhere; unset or
        // "1" keeps the default. Read once; never saved; not an Inspector setting.
        static const char* const conservativeMistSetting = std::getenv("ENGINE_AIR_CONSERVATIVE_MIST");
        static const bool conservativeMistDisabled = conservativeMistSetting != nullptr && std::string_view(conservativeMistSetting) == "0";
        static const bool conservativeMistRequested = conservativeMistSetting != nullptr && std::string_view(conservativeMistSetting) == "1";
        controls.conservativeMistTransport = !conservativeMistDisabled;

        // AIR.4F.2d.4 Stage 2b.1 (diagnostic): ENGINE_AIR_MIST_SUBSTEPS=1..4 forces the conservative transport's substep count; unset or
        // anything else keeps it adaptive. It never enables the conservative transport (ENGINE_AIR_CONSERVATIVE_MIST=0 still disables it).
        static const std::uint32_t forcedMistSubsteps = []
        {
            const char* setting = std::getenv("ENGINE_AIR_MIST_SUBSTEPS");
            const int value = setting != nullptr ? std::atoi(setting) : 0;
            return value >= 1 && value <= 4 ? static_cast<std::uint32_t>(value) : 0u;
        }();
        controls.forcedMistSubsteps = forcedMistSubsteps;

        // AIR.4F.3 diagnostic, kept by R1.5 for the studies' baselines: ENGINE_AIR_MOVING_SOLIDS=1 turns the overlay on whatever the scene
        // says, and opts in every Dynamic and Kinematic body. Debug builds only, so no Release Editor or packaged runtime can be forced.
#if !defined(NDEBUG)
        static const bool diagnosticMovingSolids = []
        {
            const char* setting = std::getenv("ENGINE_AIR_MOVING_SOLIDS");
            return setting != nullptr && std::string_view(setting) == "1";
        }();
        controls.diagnosticMovingSolids = diagnosticMovingSolids;
#endif

        // The packaged backstop (airExecutionAllowed) is part of the simulation the request is built from.
        AirSimulationSettings requested = simulation;
        requested.enabled = airEnabled;
        BuildAirFrameRequest(m_airRequest, requested, physicsScene, m_voxelResidencyCameraOverride.value_or(camera),
            m_airDeltaOverrideForVerification.value_or(m_time.GetDeltaTime()), controls);

        // Foliage wind: the same resolved ambient wind and gusts, with AIR on or off, on the AIR field's clock key; the viewport's
        // Wind button pauses it.
        rendererOptions.wind = BuildWindFrameRequest(simulation, {physicsScene && physicsScene->m_runtime ?
            physicsScene->GetRuntimeIdentity() : 0, m_physicsSimulation.GetSessionGeneration()}, m_editor.IsWindPaused());
        // Matter MP0: the particles run in Edit mode as AIR does, and pause with it.
        PublishSceneMatter(physicsScene, rendererOptions.wind, controls.paused || m_editor.IsMatterPaused());

        if (m_editor.TakeAirResetRequest())
        {
            m_renderer.ResetAirField();
        }


        // AIR.4F F4.5.1b.1: the temperature points, independent of the vectors.
        if (airEnabled && air.showTemperature)
        {
            AirTemperatureRequest temperature;
            temperature.spacingExponent = std::clamp(air.temperatureSpacingExponent, 0, 3);
            temperature.displayRange = std::clamp(air.temperatureDisplayRange, 1.0f, 1000.0f);
            temperature.quantity = static_cast<AirPointQuantity>(std::clamp(air.temperatureQuantity, 0, 5));
            rendererOptions.airTemperature = temperature;
        }

        // AIR.4E.2: the divergence points, independent of the other views; computed only while shown.
        if (airEnabled && air.showDivergence)
        {
            AirDivergenceRequest divergence;
            divergence.spacingExponent = std::clamp(air.divergenceSpacingExponent, 0, 3);
            divergence.displayRange = std::clamp(air.divergenceDisplayRange, 0.01f, 100.0f);
            divergence.measure = air.divergenceMeasure == 1 ? AirDivergenceMeasure::Collocated :
                (air.divergenceMeasure == 2 ? AirDivergenceMeasure::BeforeProjection : AirDivergenceMeasure::Face);
            divergence.ambientVelocity = simulation.ambientVelocity;
            rendererOptions.airDivergence = divergence;
        }

        if (airEnabled && air.showVectors)
        {
            AirVisualizationRequest vectors;
            vectors.spacingExponent = std::clamp(air.vectorSpacingExponent, -2, 3);
            vectors.maximumVectors = static_cast<std::uint32_t>(std::clamp(air.vectorBudget, 1'024, 4'194'304));
            vectors.focus = camera;
            vectors.lengthScale = air.vectorLengthScale;
            vectors.maximumLength = air.vectorMaximumLength;
            vectors.colorMaximumSpeed = air.colorMaximumSpeed;
            vectors.minimumSpeed = air.minimumSpeed;
            vectors.placement = air.vectorsAtPieceAnchors ? AirVectorPlacement::PieceAnchors : AirVectorPlacement::HashedPoints;
            vectors.ambientVelocity = simulation.ambientVelocity;
            rendererOptions.airVisualization = vectors;
        }

        // AIR.4F F3: the mist view; it draws only while the field holds mist (an enabled emitter feeds it). AIR.4F F4.4.1: its
        // appearance is the active scene's (or the value being dragged in the Air window).
        // AIR.4F.2d.3: the fog request also carries the scene's environmental haze, so it exists whenever the haze is enabled, with or
        // without AIR. R1.2b: built by BuildFogRenderRequest, as packaged frames build theirs, from the active scene's document whether
        // it is a file or an archive activation.
        // W3: the resolved haze and mist appearance (World inheritance, Local overrides).
        const SceneDocument* fogDocument = airDocument;
        FogRenderInputs fog;
        fog.appearance = m_editor.GetEffectiveMistRendering(fogDocument, fogDocument != nullptr ? physicsScene->GetRuntimeIdentity() : 0);
        fog.haze = fogDocument != nullptr ? fogDocument->environmentalHaze.value_or(EnvironmentalHazeSettings{}) : EnvironmentalHazeSettings{};

        if(m_weatherAmbient)
        {
            fog.haze = WeatherHaze(*m_weatherAmbient, fog.haze, m_weatherHazeWeight);
        }

        ApplyLevelEnvironment(physicsScene, fog.haze, fog.appearance, rendererOptions);
        // R1.3: the project's Volumetrics settings with any session override (the Air window's or the Debug panel's).
        fog.quality = frameRenderingConfiguration.volumetricQuality;
        fog.resolutionBasis = frameRenderingConfiguration.volumetricResolutionBasis;
        fog.mistVisible = airEnabled && air.showMist;
        rendererOptions.airMist = BuildFogRenderRequest(fog);

        // Fog step 1 (Editor A/B, session only): the mist render volume.
        if (rendererOptions.airMist)
        {
            rendererOptions.airMist->renderVolume = air.mistRenderVolume;
            rendererOptions.airMist->froxelLights = static_cast<AirMistFroxelLights>(std::clamp(air.mistFroxelLightsMode, 0, 2));
        }

        // V1d follow-up (Editor diagnostic): the experimental integrated froxel renderer.
        if (rendererOptions.airMist && air.volumetricRenderer == 1)
        {
            ApplyIntegratedFroxelRenderer(*rendererOptions.airMist, air.volumetricAdaptiveSamples, air.volumetricLateralMode,
                air.volumetricDoubleXY);
        }

        if (airEnabled && (air.showBlockedCells || air.showUnknownCells || air.showFluidPieces))
        {
            AirCellRequest cells;
            cells.blocked = air.showBlockedCells;
            cells.unknown = air.showUnknownCells;
            cells.pieces = air.showFluidPieces;
            cells.focus = camera;
            rendererOptions.airCells = cells;
        }

        // Said once per session whenever it cannot act: without the projection the advective transport stays.
        static bool conservativeMistWithoutProjectionReported = false;

        if (conservativeMistRequested && m_airRequest.mist.enabled && !m_airRequest.pressure.enabled &&
            !conservativeMistWithoutProjectionReported)
        {
            Log::Warning("ENGINE_AIR_CONSERVATIVE_MIST is set, but pressure projection is off: the mist keeps the advective transport "
                "until the projection is enabled (Air window, Pressure).");
            conservativeMistWithoutProjectionReported = true;
        }

        if (m_editor.TakeMistClearRequest())
        {
            m_renderer.ClearAirMist();
        }

        rendererOptions.air = m_airRequest;
        // AIR.4D D2: what the field found at each motor's emission points, for the Inspector.
        m_editor.SetAirMotorEmission(m_renderer.GetAirMotorEmission());
        // AIR.4E.5b.1: the steps the previous frame ran (0 while air is off or paused).
        m_editor.SetAirStepCount(m_renderer.GetAirStepCount());
        // AIR fix A (4): whether buoyancy actually acted, for the Air window's buoyancy line.
        m_editor.SetAirBuoyantLastStep(m_renderer.WasAirLastStepBuoyant());
        // AIR.4F F2: where each Mist Emitter's origin lies and how many pieces it reached. AIR.4F.2b: and whether a Point emitter's
        // jet (a motor tagged as its emitter) found a motor slot; a change in how many did not is logged once.
        std::map<std::uint64_t, MistEmitterStatus> mistEmitterStatus = m_renderer.GetMistEmitterStatus();
        const std::vector<std::uint64_t>& motorsWithoutCapacity = m_renderer.GetAirMotorsWithoutCapacity();
        std::size_t jetsWithoutCapacity = 0;

        for(const std::uint64_t tag : motorsWithoutCapacity)
        {
            const auto status = mistEmitterStatus.find(tag);

            if(status != mistEmitterStatus.end())
            {
                status->second.jetWithoutCapacity = true;
                ++jetsWithoutCapacity;
            }
        }

        if(motorsWithoutCapacity.size() != m_loggedMotorsWithoutCapacity)
        {
            m_loggedMotorsWithoutCapacity = motorsWithoutCapacity.size();

            if(m_loggedMotorsWithoutCapacity > 0)
            {
                Log::Warning("Air: " + std::to_string(m_loggedMotorsWithoutCapacity) + " motors reaching the air window found all " +
                    std::to_string(AirField::MaximumMotors) + " motor slots taken and move no air (" + std::to_string(jetsWithoutCapacity) +
                    " of them Mist Emitter jets).");
            }
        }

        m_editor.SetMistEmitterStatus(std::move(mistEmitterStatus));
    }

    // VX.4C.2: publish between frames, so the Renderer's buffer replacement never meets an open recording. The request is
    // stack-owned and outlives the synchronous Render call. Game Play shows the game, without Editor overlays.
    m_editor.PublishVoxelOverlay(
        [this](const EditorVoxelOverlay::Data& data, std::string* error) { return m_renderer.PublishEditorVoxelOverlay(data, error); },
        [this] { m_renderer.ClearEditorVoxelOverlay(); });
    const auto voxelOverlay = gamePlaying ? std::nullopt : m_editor.GetVoxelOverlayRequest();

    if (voxelOverlay)
    {
        rendererOptions.editorVoxelOverlay = &*voxelOverlay;
    }

    // The grid follows the authored-edit lock, so it is already hidden during Game Play.
    if (const auto gridSpacing = m_editor.GetViewportGridSpacing())
    {
        rendererOptions.editorGrid = EditorGridRequest{*gridSpacing};
    }

    // The scene view's Draw Mode (Lit during Game Play, as the grid is hidden).
    rendererOptions.viewMode = m_editor.GetViewportViewMode();
    // Triangle Density and LOD Colors drive the existing Debug UI views, OR'ed over the rendering configuration applied above
    // so either the checkbox or the Draw Mode shows them.
    rendererOptions.triangleDensity =
        rendererOptions.triangleDensity || rendererOptions.viewMode == EditorViewMode::TriangleDensity;
    rendererOptions.meshLevelColors =
        rendererOptions.meshLevelColors || rendererOptions.viewMode == EditorViewMode::LodColors;
    // Re-evaluate preview after accepted physics publication, at the normal selection submission seam.
    viewportPublication = m_renderer.GetSelectionPublicationIdentity(activeScene);
    m_editor.SetViewportPublicationIdentity(viewportPublication.rendererLifetime, viewportPublication.bindingEpoch);
    m_editor.RefreshViewportMarqueePreview(activeDemo);
    if (const auto* marqueePreview = gamePlaying ? nullptr : m_editor.GetViewportMarqueePreview(activeDemo))
    {
        rendererOptions.selectedObject = (std::numeric_limits<std::size_t>::max)();
        rendererOptions.selectedObjects = *marqueePreview;
    }

    // FG.3: the saved DLSS Frame Generation toggle; Render switches the present path between frames when it changes.
    m_renderer.SetFrameGenerationRequested(IsFrameGenerationRequested(debugUI.GetEffectiveRenderingSettings()));

    // NVIDIA Reflex: simulation and Editor work end here; Render records and submits the frame next.
    m_renderer.MarkLatencyRenderSubmitStart();
    FrameOrder::Enter(FrameOrder::Phase::Render);
    if(assetPreview && RenderAssetPreviewFrame(*assetPreview, rendererOptions) != AssetPreviewFrame::NotRendered)
    {
        return;
    }

    // Foliage wind: the plants' sway for this frame, on the scene Render draws.
    m_renderer.UpdateWind(activeScene, rendererOptions);
    // Post processing PP2: "Export grading frame" writes the frame the last Render tone mapped (between frames, GPU drained).
    if(m_editor.TakeGradingFrameExportRequest())
    {
        const std::time_t now = std::time(nullptr);
        std::tm local{};
        localtime_s(&local, &now);
        char name[64];
        std::strftime(name, sizeof(name), "GradingFrame-%Y%m%d-%H%M%S.tiff", &local);
        const std::filesystem::path path = GetActiveProject().GetPaths().GetRoot() / "Grading" / name;
        std::string error;
        m_editor.SetGradingFrameExportStatus(m_renderer.ExportGradingFrame(path, error) ?
            "Written: Grading/" + std::string(name) + " (+ .cube)" : "Export failed: " + error);
    }

    const Renderer::FrameRenderResult renderResult = m_renderer.Render(activeScene, activeDemo.GetViewSettings(), rendererOptions);
    renderProbe.reset();
    NoteStartupFrame(renderResult);

    // M0c.4 Stage 4.0 diagnostics: full readiness while the request settles or changes, what was rendered every frame.
    if(m_readinessTrace)
    {
        const bool rendered = renderResult == Renderer::FrameRenderResult::Rendered;
        const auto now = ConfigurationReadinessTrace::Clock::now();

        // The request, not the presented configuration: the trace checks independently what was rendered until it matched.
        const RenderingConfiguration& requested = debugUI.GetRenderingConfiguration();

        if(m_readinessTrace->NeedsEvaluation(requested, sceneWidth, sceneHeight))
        {
            m_readinessTrace->Observe(m_renderer.EvaluateConfigurationReadiness(requested, sceneWidth, sceneHeight),
                m_renderer.GetRenderedConfiguration(), rendered, now);
        }
        else
        {
            m_readinessTrace->ObserveRendered(m_renderer.GetRenderedConfiguration(), rendered, now);
        }
    }

    // BT.3: after Render, whose gates take worker results; only a rendered frame's report can end a batch.
    m_renderer.GetDxrWorkerActivity(m_dxrLibraryActivity, m_dxrPipelineActivity);
    m_dxrPreparationTasks.Update(m_backgroundTasks, m_dxrLibraryActivity, m_dxrPipelineActivity,
        renderResult == Renderer::FrameRenderResult::Rendered ? &m_renderer.GetDxrPreparationFrameReport() : nullptr);
    UpdateConfigurationPreparationPresentation();

    if constexpr (Renderer::IsFrameHitchDiagnosticsEnabled())
    {
        m_diagnosticRenderOutcome = renderResult;
    }

    if (renderResult == Renderer::FrameRenderResult::Error)
    {

        Log::Error("Frame rendering failed; requesting application shutdown.");
        m_window.Close();
        return;
    }

    if (renderResult == Renderer::FrameRenderResult::Deferred)
    {
        // DebugUI::BeginFrame already started this CPU UI frame. Finish it
        // without recording GPU UI commands or presenting a new frame.
        ImGui::EndFrame();
        // Preserve transform dirtiness until a frame actually records it.
        // The next update can poll completion without submitting another frame.
        return;
    }

    // Only a successfully rendered frame advances authored/presentation history.
    activeScene.ClearChangedTransforms();
    FrameOrder::Enter(FrameOrder::Phase::FrameBoundary);
}

void Engine::Shutdown()
{
    // Before any teardown: no memory sample may query a device or subsystem that is being released.
    MemoryMonitor::Stop();

    // PS.5B.2: a packaged game leaves the screen as soon as shutdown begins. No frame presents after this, and the
    // teardown below may wait for an in-flight DXR pipeline creation (it cannot be cancelled), during which the window
    // is no longer pumped; hidden, it is not shown as Not Responding. It is destroyed last, as before.
    if(m_startup.mode == EngineStartup::Mode::PackagedRuntime && m_windowInitialized)
    {
        m_window.Hide();
        Log::Info("Packaged shutdown: window hidden.");
        ReportPackagedVoxelResidencyTotals();
    }

    // Editor speed P4: subscribers first, then the project watcher's thread.
    m_scriptWatcher.Stop();

    if(m_thumbnailWatch != 0)
    {
        m_projectFileWatcher.Unsubscribe(m_thumbnailWatch);
        m_thumbnailWatch = 0;
    }

    m_projectAssetWatcher.Stop();
    AssetMeta::SetWriteObserver(nullptr);
    m_projectFileWatcher.Stop();

    FinishGameSaves();

    // Gameplay ends before any scene teardown, so every started script receives OnStop.
    if(m_gameRuntime.IsRunning())
    {
        if(auto* owner = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene()))
        {
            m_gameRuntime.Stop(*owner->m_runtime, m_renderer);
        }
    }

    // Audio ends with gameplay, before scene and renderer teardown, so no GPU drain waits behind FMOD's thread joins.
    m_audio.Shutdown();
    // M8.3: the acoustic job has stopped and been joined; only now may its tasks report cancellation.
    m_editor.StopAcousticWork("The Editor shut down");
    // VX.4C.1: joined while the project, its paths and registry still exist; anything staged is removed, nothing is published.
    m_editor.StopVoxelWork();
    // VX.5: the residency worker is joined before the project and the Renderer go.
    m_voxelResidency.Stop();

    CancelEditorMembership("Shutdown canceled the pending membership edit.");
    CancelViewportMaterialAssignment("Engine shutdown canceled the material assignment.");
    if (m_diagnosticMeshToken || m_diagnosticCPUPreparation)
    {
        Log::Info("Mesh residency request canceled for Engine shutdown.");
    }

    CancelMeshResidencyAcceptance();
    CancelMeshImportPrefetch(); // Waits for running mesh builds: they use the Renderer's descriptor heap.
    m_automaticMeshResidency = {};
    m_automaticResidencyIntent = 0;

    // Before Running no scene was ever published to the Renderer (failed startup, or the
    // no-project/project-ready states), so there is no scene to drain.
    const bool partial = m_state != EngineState::Running;
    m_buildGame.Cancel();
    Log::Info("Engine shutdown: starting.");
    if(m_materialPreparation) m_materialPreparation->Shutdown();
    m_texturePreparation.Shutdown();
    m_meshPreparation.Shutdown();
    m_pendingWorkingMaterialRevisions.clear();
    m_workingMaterialRestores.clear();
    m_workingMaterialOverride.reset();
    m_pendingSavedMaterialRevisions.clear();
    m_savedMaterialRevisionQueue.clear();
    m_savedMaterialObservations.clear();

    m_state = EngineState::Stopped;

    IDemoScene* activeDemo = m_demoSceneManager.TryGetActiveScene();

    if (!activeDemo)
    {
        // Only the successfully released scene-switch path may
        // reach shutdown without an active scene owner.
        if (!partial && !m_sceneResourcesReleasedForSwitch)
        {
            Log::Error(
                "Engine shutdown: no active scene without confirmed "
                "scene-resource release; aborting without teardown.");
            std::abort();
        }

        Log::Info(partial ? "Engine shutdown: partial startup has no active scene." :
            "Engine shutdown: scene switch failed after prior scene resources were released.");
    }
    else
    {
        if (!DrainAndResolveEditorScene(*activeDemo))
        {
            Log::Error(
                "Engine shutdown: GPU drain failed; aborting without teardown.");
            std::abort();
        }

        if (!m_renderer.ReleaseSceneResources())
        {
            Log::Error(
                "Engine shutdown: scene resource release rejected; "
                "aborting without teardown.");
            std::abort();
        }
    }

    // T-15: a workspace write still on a worker is finished (and its result taken) first.
    FinishProjectWorkspaceWrite();

    // Personal state is written once here (and at its own change points), never per frame. Safe
    // after partial startup: each save is a no-op unless its state was loaded.
    if(!m_editorRelaunchStarted)
    {
        SaveEditorPreferences();

        // The workspace lives inside the project; skip it when ownership could not be verified.
        if(!m_projectOwnershipLost)
        {
            SaveProjectWorkspace();
        }
    }

    m_editor.ResetThumbnailRequests();

    // Asset editor stage 2: the preview's slot, scenes and catalog, before the level and the renderer.
    if(m_rendererAttempted && m_assetPreviewStage)
    {
        m_assetPreviewStage->Shutdown(m_renderer);
    }

    m_demoSceneManager.Shutdown();
    m_meshCPUCache.Clear();
    // The Renderer's shutdown drops queued DXR work; the open batch says so instead of waiting for it.
    m_dxrPreparationTasks.Stop();
    if(m_rendererAttempted) m_renderer.Shutdown();
    if(m_windowInitialized) m_window.Shutdown();

    // Editor speed P1: thumbnail workers have stopped with the renderer; the last digests are written now.
    ContentDigestCache::Close();

    if(m_pendingRelaunch)
    {
        EditorFileDialogs::CloseChild(m_pendingRelaunch->child); // The child keeps running on its own.
        m_pendingRelaunch.reset();
    }

    // Released last: every project write (registry, scenes, materials) has finished above.
    m_projectLock.Release();

    Log::Info("Engine shutdown: finished.");
}

void Engine::ProcessSceneTextureStreaming(bool expensivePass)
{
    const StreamingTelemetry::Scope streamingTiming(StreamingTelemetry::Metric::TextureStreamingNs);
    auto* scene = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

    if(!scene || m_demoSceneManager.HasPendingSceneChange())
    {
        return;
    }

    const auto mayPublish = [&](const AssetID& material, const MaterialAssetData& baseline)
    {
        const auto runtime = scene->GetRuntimeIdentity();

        for(const auto& queued : m_savedMaterialRevisionQueue)
        {
            if(queued.runtimeIdentity == runtime && queued.saved.assetID == material)
            {
                return false;
            }
        }

        if(m_workingMaterialOverride && m_workingMaterialOverride->parameters &&
            m_workingMaterialOverride->selection.runtime.runtimeIdentity == runtime &&
            m_workingMaterialOverride->selection.runtime.assetID == material)
        {
            return MaterialParameterPropagation::SameTextures(baseline, *m_workingMaterialOverride->parameters);
        }

        return true;
    };

    if(!expensivePass)
    {
        scene->AdvanceTextureStreaming(FileSceneAssetCatalog::TextureStreamingPass::Cheap, 0.0, false, m_texturePreparation,
            m_renderer, mayPublish);
        return;
    }

    // S0.8A: upload queueing and publication yield to a frame that already spent its streaming time (a mesh batch
    // publication, staging), so texture and mesh work do not stack in one frame; a texture is still advanced at least
    // every few frames.
    constexpr double frameStreamingBudget = 9.0;
    constexpr double expensiveBudget = 2.0;
    constexpr int maximumSkippedFrames = 3;
    const double elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - m_frameStarted).count();
    const double budget = elapsed < frameStreamingBudget ? (std::min)(expensiveBudget, frameStreamingBudget - elapsed) : 0.0;
    const bool force = m_textureExpensiveSkippedFrames >= maximumSkippedFrames;
    scene->AdvanceTextureStreaming(FileSceneAssetCatalog::TextureStreamingPass::Expensive, budget, force, m_texturePreparation,
        m_renderer, mayPublish);
    m_textureExpensiveSkippedFrames = scene->m_assets.TextureStreamingExpensiveAdvanced() || budget > 0.0 ? 0 :
        m_textureExpensiveSkippedFrames + 1;
}

void Engine::ProcessSavedMaterialRevisions()
{
    auto pending = std::move(m_pendingSavedMaterialRevisions);
    m_pendingSavedMaterialRevisions.clear();

    // Nothing received, queued or observed: no revision can be in flight, and the reset below would clear empty state, so the
    // per-frame canonicalization of the project root is skipped.
    if(pending.empty() && m_savedMaterialRevisionQueue.empty() && m_savedMaterialObservations.empty())
    {
        return;
    }

    auto* scene = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
    std::error_code pathError;
    const auto project = GetActiveProject().ResolveCanonicalRoot(pathError);

    if(!scene || pathError)
    {
        if(scene)
        {
            scene->CancelSavedMaterialRevision();
        }

        m_savedMaterialRevisionQueue.clear();
        m_savedMaterialObservations.clear();
        return;
    }

    const auto runtimeIdentity = scene->GetRuntimeIdentity();
    const auto structureRevision = scene->GetScene().GetStructureRevision();
    std::erase_if(m_savedMaterialObservations, [&](const SavedMaterialObservation& observation)
    {
        const auto current = scene->GetMaterialVersions(project, observation.saved.assetID);
        const auto* record = m_projectAssetRegistry.Find(observation.saved.assetID);
        return !current || !observation.runtime.Matches(*current) || observation.saved.projectIdentity != project ||
            !record || record->relativePath != observation.saved.relativePath;
    });
    // Keep only the newest receipt per asset, in stable FIFO order, with bounded admission. M-13: 64 rather than 8, because
    // one texture import-settings Save re-publishes every material that uses the texture (or textures, multi-select).
    for(auto& notification : pending)
    {
        auto found = std::find_if(m_savedMaterialRevisionQueue.begin(), m_savedMaterialRevisionQueue.end(),
            [&](const auto& queued) { return queued.saved.projectIdentity == notification.saved.projectIdentity &&
                queued.saved.assetID == notification.saved.assetID; });

        if(found != m_savedMaterialRevisionQueue.end())
        {
            if(notification.saved.sequence > found->saved.sequence)
            {
                *found = std::move(notification);
            }
        }
        else if(m_savedMaterialRevisionQueue.size() < 64)
        {
            m_savedMaterialRevisionQueue.push_back(std::move(notification));
        }
        else
        {
            Log::Warning("Saved material revision queue is full; previous live appearance retained. Save again to retry.");
        }
    }

    if(m_savedMaterialRevisionQueue.empty())
    {
        return;
    }

    const auto abandon = [&]()
    {
        scene->CancelSavedMaterialRevision();
        m_savedMaterialRevisionQueue.erase(m_savedMaterialRevisionQueue.begin());
    };

    try
    {
        const auto& notification = m_savedMaterialRevisionQueue.front();
        const auto& saved = notification.saved;
        const auto* record = m_projectAssetRegistry.Find(saved.assetID);

        if(notification.runtimeIdentity != runtimeIdentity || notification.structureRevision != structureRevision ||
           saved.projectIdentity != project || !record || record->type != AssetType::Material || record->relativePath != saved.relativePath)
        {
            Log::Warning("Saved material revision rejected: project, scene, or registration changed.");
            abandon();
            return;
        }

        const auto versions = scene->GetMaterialVersions(project, saved.assetID);

        if(!versions || versions->catalogIdentity != notification.catalogIdentity || versions->versions.empty())
        {
            abandon();
            return;
        }

        const auto existing = std::find_if(m_savedMaterialObservations.begin(), m_savedMaterialObservations.end(),
            [&](const auto& observation) { return observation.saved.assetID == saved.assetID; });

        if(existing != m_savedMaterialObservations.end() && existing->saved.sequence >= saved.sequence)
        {
            abandon();
            return;
        }

        const auto sourceStillCurrent = [&]()
        {
            const auto* current = m_projectAssetRegistry.Find(saved.assetID);
            const auto resolved = ProjectAssetResolver::Resolve(ProjectPaths(project), m_projectAssetRegistry, saved.assetID);
            std::error_code error;

            if(!current || current->type != AssetType::Material || current->relativePath != saved.relativePath ||
               resolved.status != AssetAvailability::Available ||
               std::filesystem::file_size(resolved.resolvedPath, error) != saved.savedBytes.size() || error)
            {
                return false;
            }

            std::ifstream file(resolved.resolvedPath, std::ios::binary);
            std::string bytes(saved.savedBytes.size(), '\0');
            file.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            return file && bytes == saved.savedBytes && file.peek() == std::char_traits<char>::eof();
        };

        if(!sourceStillCurrent())
        {
            Log::Warning("Saved material revision rejected: saved source changed or became unavailable.");
            abandon();
            return;
        }

        MaterialAssetData data;
        std::string error;

        if(!MaterialAssetSerializer::Deserialize(nlohmann::json::parse(saved.savedBytes), data, &error))
        {
            Log::Warning("Saved material revision rejected: " + error);
            abandon();
            return;
        }

        // All fallible bookkeeping is prepared before the catalog can accept publication.
        SavedMaterialObservation observation{saved, *versions};
        const bool hadObservation = existing != m_savedMaterialObservations.end();
        const auto index = hadObservation ? static_cast<size_t>(existing - m_savedMaterialObservations.begin()) : 0;

        if(!hadObservation)
        {
            m_savedMaterialObservations.reserve(m_savedMaterialObservations.size() + 1);
        }

        const auto result = scene->AdvanceSavedMaterialRevision(*versions, data, saved.savedBytes, m_renderer, sourceStillCurrent, error);

        if(result == SavedMaterialRevisionResult::Pending)
        {
            return;
        }

        if(result == SavedMaterialRevisionResult::Rejected)
        {
            Log::Warning("Saved material revision retained the previous live appearance: " + error);
            abandon();
            return;
        }

        if(hadObservation)
        {
            m_savedMaterialObservations[index] = std::move(observation);
        }
        else
        {
            m_savedMaterialObservations.push_back(std::move(observation));
        }

        if(m_workingMaterialOverride && m_workingMaterialOverride->selection.working.assetID == saved.assetID &&
           m_workingMaterialOverride->selection.runtime.runtimeIdentity == versions->runtimeIdentity &&
           m_workingMaterialOverride->promotionSequence == saved.sequence)
        {
            m_workingMaterialOverride->parameters.reset();
            m_workingMaterialOverride->lastPublished.reset();
            m_workingMaterialOverride->promotionSequence = 0;
            m_workingMaterialOverride->lastTableRevision = m_renderer.GetMaterialTableRevision();
        }

        m_savedMaterialRevisionQueue.erase(m_savedMaterialRevisionQueue.begin());
        Log::Info("Saved material revision propagated to all matching runtime versions.");
    }
    catch(const std::exception& error)
    {
        Log::Warning(std::string("Saved material revision rejected: ") + error.what());
        abandon();
    }
}

void Engine::ProcessWorkingMaterialNotifications()
{
    auto notifications = std::move(m_pendingWorkingMaterialRevisions);
    m_pendingWorkingMaterialRevisions.clear();

    // No notification and no override or restore to reset: nothing below would change, so the per-frame canonicalization of
    // the project root is skipped.
    if(notifications.empty() && !m_workingMaterialOverride && m_workingMaterialRestores.empty())
    {
        return;
    }

    auto* scene = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
    std::error_code error;
    const auto root = GetActiveProject().ResolveCanonicalRoot(error);

    if(!scene || error)
    {
        m_workingMaterialOverride.reset();
        m_workingMaterialRestores.clear();
        return;
    }

    for(auto& notification : notifications)
    {
        const auto& revision = notification.working;
        const auto& identity = notification.runtime;

        if(revision.sequence <= m_lastWorkingMaterialSequence || revision.projectIdentity != root ||
           identity.runtimeIdentity != scene->GetRuntimeIdentity() || identity.structureRevision != scene->GetScene().GetStructureRevision())
        {
            continue;
        }

        const bool leaving = revision.action == MaterialWorkingRevision::Action::Leave;
        const auto* record = m_projectAssetRegistry.Find(revision.assetID);

        if(!leaving && (!record || record->type != AssetType::Material || record->relativePath != revision.relativePath))
        {
            continue;
        }

        m_lastWorkingMaterialSequence = revision.sequence;
        const bool same = m_workingMaterialOverride &&
            m_workingMaterialOverride->selection.runtime.assetID == identity.assetID &&
            m_workingMaterialOverride->selection.runtime.runtimeIdentity == identity.runtimeIdentity &&
            m_workingMaterialOverride->selection.runtime.catalogIdentity == identity.catalogIdentity;

        if(leaving)
        {
            m_workingMaterialRestores.push_back(identity);

            if(same)
            {
                m_workingMaterialOverride.reset();
            }

            continue;
        }

        if(!same)
        {
            if(m_workingMaterialOverride)
            {
                m_workingMaterialRestores.push_back(m_workingMaterialOverride->selection.runtime);
            }

            m_workingMaterialOverride = WorkingMaterialOverride{notification};
        }

        auto& active = *m_workingMaterialOverride;
        active.selection = std::move(notification);
        active.promotionSequence = 0;
        active.lastTableRevision = 0;

        switch(active.selection.working.action)
        {
        case MaterialWorkingRevision::Action::Draft:
        case MaterialWorkingRevision::Action::Saved:
            active.parameters = active.selection.working.parameters;

            if(active.selection.working.action == MaterialWorkingRevision::Action::Saved)
            {
                active.promotionSequence = active.selection.working.saveSequence;
            }

            break;
        case MaterialWorkingRevision::Action::Restore:
            active.parameters.reset();
            active.lastPublished.reset();
            break;
        case MaterialWorkingRevision::Action::Invalid:
            active.parameters = active.lastPublished;
            break;
        default:
            break;
        }
    }
}

void Engine::PublishWorkingMaterialParameters()
{
    auto* scene = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

    if(!scene)
    {
        m_workingMaterialOverride.reset();
        m_workingMaterialRestores.clear();
        return;
    }

    for(const auto& identity : m_workingMaterialRestores)
    {
        std::string error;

        if(!scene->PublishWorkingMaterialParameters(identity, std::nullopt, m_renderer, error))
        {
            Log::Warning("Working material restoration rejected: " + error);
        }
    }

    m_workingMaterialRestores.clear();

    if(!m_workingMaterialOverride)
    {
        return;
    }

    auto& active = *m_workingMaterialOverride;
    auto& identity = active.selection.runtime;
    const auto current = scene->GetMaterialVersions(identity.projectIdentity, identity.assetID);

    if(current && identity.projectIdentity == current->projectIdentity && identity.assetID == current->assetID &&
       identity.catalogIdentity == current->catalogIdentity && identity.runtimeIdentity == current->runtimeIdentity &&
       identity.structureRevision == current->structureRevision && identity.versions != current->versions)
    {
        // An approved assignment may add a fresh version to the same live catalog.
        // Requery ownership before including it in the active parameter override.
        identity = *current;
        active.lastTableRevision = 0;
    }

    if(!current || !identity.Matches(*current))
    {
        // Restoration is restricted to the exact retained catalog/scene identities.
        std::string error;
        scene->PublishWorkingMaterialParameters(identity, std::nullopt, m_renderer, error);
        m_workingMaterialOverride.reset();
        return;
    }

    if(active.lastTableRevision == m_renderer.GetMaterialTableRevision())
    {
        return;
    }

    std::string error;

    if(scene->PublishWorkingMaterialParameters(identity, active.parameters, m_renderer, error))
    {
        active.lastPublished = active.parameters;
        active.lastTableRevision = m_renderer.GetMaterialTableRevision();
    }
    else
    {
        Log::Warning("Working material parameters retained their previous live appearance: " + error);
        active.parameters = active.lastPublished;
        active.lastTableRevision = 0; // Retry the last valid appearance on the next safe boundary.
    }
}

namespace
{
    // Asset editor tabs AE6: the mesh source as its default materials' slots were read from it (each level file's size and
    // write time). Cheap enough for every placement; empty when the source cannot be read.
    std::string MeshSourceStamp(const ProjectPaths& paths, const ProjectAssetRegistry& registry, const AssetID& mesh)
    {
        try
        {
            const auto resolved = ProjectAssetResolver::Resolve(paths, registry, mesh);
            std::string stamp;
            // The source and its separate level files (LevelFiles lists only the latter).
            auto files = ModelImporter::LevelFiles(resolved.resolvedPath);
            files.insert(files.begin(), resolved.resolvedPath);

            for(const auto& file : files)
            {
                const auto size = std::filesystem::file_size(file);
                const auto written = std::filesystem::last_write_time(file).time_since_epoch().count();
                stamp += std::to_string(size) + ":" + std::to_string(written) + ";";
            }

            return stamp;
        }
        catch(const std::exception&)
        {
            return {};
        }
    }
}

// Asset editor tabs AE6: a mesh tab's edited default materials, written to the registry (and its file) at once.
void Engine::ProcessAssetEditorRequests(const ProjectPaths& paths)
{
    // UV tiling per mesh (U2): a mesh tab's per-slot default UV transforms, saved the same way.
    if(const auto uv = m_editor.TakeMeshDefaultUVTransformsRequest())
    {
        std::string error;
        auto staged = m_projectAssetRegistry;

        if(uv->project.lexically_normal() != paths.GetRoot().lexically_normal())
        {
            error = "The project changed before the default UV tiling was saved.";
        }
        else if(!staged.UpdateMeshDefaultUVTransforms(uv->mesh, uv->defaults))
        {
            error = "The mesh is no longer registered, or a UV tiling value is invalid.";
        }
        else if(AssetRegistrySerializer::SaveToFile(staged, paths.GetAssetRegistryPath(), &error))
        {
            m_projectAssetRegistry = std::move(staged);
        }
        else if(error.empty())
        {
            error = "The asset registry could not be written.";
        }

        m_editor.OnMeshDefaultUVTransformsCompleted(uv->mesh, error);
    }

    const auto request = m_editor.TakeMeshDefaultMaterialsRequest();

    if(!request)
    {
        return;
    }

    std::string error;
    auto staged = m_projectAssetRegistry;

    if(request->project.lexically_normal() != paths.GetRoot().lexically_normal())
    {
        error = "The project changed before the default materials were saved.";
    }
    else if(!staged.UpdateMeshDefaultMaterials(request->mesh, request->defaults,
        MeshSourceStamp(paths, m_projectAssetRegistry, request->mesh)))
    {
        error = "The mesh is no longer registered, or a default material reference is invalid.";
    }
    else if(AssetRegistrySerializer::SaveToFile(staged, paths.GetAssetRegistryPath(), &error))
    {
        m_projectAssetRegistry = std::move(staged);
    }
    else if(error.empty())
    {
        error = "The asset registry could not be written.";
    }

    m_editor.OnMeshDefaultMaterialsCompleted(request->mesh, error);
}

std::map<std::string, std::string> Engine::GetMeshDefaultMaterials(const std::string& meshReference) const
{
    std::map<std::string, std::string> defaults;
    const auto id = AssetID::ParseReference(meshReference);
    const AssetRecord* mesh = id ? m_projectAssetRegistry.Find(*id) : nullptr;

    if(!mesh || mesh->type != AssetType::Mesh || mesh->defaultMaterials.empty())
    {
        return defaults;
    }

    // The slots a placement may bind: the level's loaded copy of the mesh knows them; otherwise the slots the defaults were
    // saved against stand while the source is unchanged. A changed source places with the engine default (and says so),
    // as a binding to a slot the arriving mesh lacks would keep the new object from ever loading its mesh.
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
    const MeshMetadata* loaded = owner ? owner->m_assets.FindRetainedSlotMetadata(meshReference) : nullptr;

    if(!loaded && (mesh->defaultMaterialsSource.empty() ||
        mesh->defaultMaterialsSource != MeshSourceStamp(GetActiveProject().GetPaths(), m_projectAssetRegistry, *id)))
    {
        Log::Warning("Default materials of " + mesh->relativePath.generic_string() + " skipped: the mesh source changed "
            "since they were set. Open the mesh's tab to check its material slots.");
        return defaults;
    }

    for(const MeshDefaultMaterial& entry : mesh->defaultMaterials)
    {
        // A deleted (unregistered) material is skipped: the slot keeps the engine default, as other references do.
        const auto material = AssetID::ParseReference(entry.material);
        const AssetRecord* record = material ? m_projectAssetRegistry.Find(*material) : nullptr;

        const bool slotExists = !loaded || std::any_of(loaded->materialSlots.begin(), loaded->materialSlots.end(),
            [&entry](const MeshMaterialSlot& slot) { return slot.id == entry.slot; });

        if(record && record->type == AssetType::Material && slotExists)
        {
            defaults.emplace(entry.slot, entry.material);
        }
    }

    return defaults;
}

bool Engine::RequestSceneObjectCreation(
    std::string meshReference, const Transform& transform, std::string& error,
    std::string materialReference, std::string name, std::map<std::string, std::string> defaultSlotMaterials)
{
    if (PhysicsBlocksSceneEdits())
    {
        error = "Stop physics before editing scene objects or bindings.";
        return false;
    }

    error.clear();
    auto* owner = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

    if(m_state != EngineState::Running || !owner || m_pendingSceneObjectCreation ||
        m_pendingSceneObjectRestoration || m_pendingSceneObjectDeletion ||
        m_pendingMaterialAssignment || m_pendingEditorSceneOperation ||
        m_demoSceneManager.HasPendingSceneChange() || m_editor.HasBlockingObjectCreation() || m_editor.HasPendingSceneHistoryOperation())
    {
        error = "Object creation requires an active file-backed scene without pending editor/scene operations.";
        return false;
    }

    if(!AssetID::ParseReference(meshReference) ||
        (materialReference != "builtin:default" && !AssetID::ParseReference(materialReference)))
    {
        error = "Object creation requires canonical mesh and material asset references (or builtin:default material).";
        return false;
    }

    std::error_code pathError;
    const auto project = std::filesystem::canonical(owner->m_projectRoot, pathError);

    if(pathError)
    {
        error = "Object creation project identity is unavailable: " + pathError.message();
        return false;
    }

    m_pendingSceneObjectCreation = SceneObjectCreationRequest{project, std::move(meshReference),
        std::move(materialReference), std::move(name), transform, owner->GetRuntimeIdentity(),
        owner->GetScene().GetStructureRevision(), std::move(defaultSlotMaterials)};
    m_lastSceneObjectCreation.reset();
    return true;
}

bool Engine::ExecuteSceneObjectCreation()
{
    if(!m_pendingSceneObjectCreation)
    {
        return true;
    }

    auto request = std::move(*m_pendingSceneObjectCreation);
    m_pendingSceneObjectCreation.reset();
    m_lastSceneObjectCreation.emplace();
    auto& result = *m_lastSceneObjectCreation;
    auto* owner = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
    std::error_code pathError;
    const auto project = owner ? std::filesystem::canonical(owner->m_projectRoot, pathError) :
        std::filesystem::path{};

    if(!owner || pathError || project != request.projectIdentity ||
        owner->GetRuntimeIdentity() != request.runtimeIdentity ||
        owner->GetScene().GetStructureRevision() != request.structureRevision ||
        m_pendingMaterialAssignment || m_pendingEditorSceneOperation || m_demoSceneManager.HasPendingSceneChange() ||
        m_editor.HasBlockingObjectCreation() || owner->m_objectMutationCandidate)
    {
        result.error = "Object creation cancelled: scene/project identity changed or another operation is active.";
        Log::Warning(result.error);
        return true;
    }

    std::vector<Material*> materials;
    std::optional<SceneObjectMetadata> selection;
    std::string activeName(m_demoSceneManager.GetActiveSceneName());

    try
    {
        owner->m_objectMutationCandidate = owner->m_runtime->PrepareObjectCreation(owner->m_assets,
            std::move(request.meshReference), request.transform, std::move(request.materialReference),
            std::move(request.name), result.objectID, &result.error, request.defaultSlotMaterials);

        if(owner->m_objectMutationCandidate)
        {
            const auto& mapping = owner->m_objectMutationCandidate->GetObjectMapping();
            const auto index = mapping.idToRuntimeIndex.at(result.objectID);
            selection = owner->m_objectMutationCandidate->GetObjectMetadata(index, &result.error);
            materials = owner->GetMaterials();
        }
    }
    catch(const std::exception& error)
    {
        result.error = error.what();
    }

    if(!owner->m_objectMutationCandidate || !selection || materials.empty())
    {
        result.error += " " + owner->m_assets.GetLastMeshError() + " " + owner->m_assets.GetLastMaterialError();
        owner->m_objectMutationCandidate.reset();
        result.objectID.clear();
        Log::Warning("Object creation preparation rejected: " + result.error);
        return true;
    }

    // Both runtime addresses and all catalog assets remain owned throughout
    // initialization, cleanup, and restoration. No active CPU state changes yet.
    // Capture intent identity before cancellation. Never transfer old request
    // handles/epochs; restart discovery only after the checked runtime swap.
    const auto previousRuntimeIdentity = owner->GetRuntimeIdentity();

    // Invalidate old-session CPU subscribers and residency candidates before the
    // checked renderer replacement. Manager pins survive until GPU-safe release.
    CancelMeshResidencyAcceptance();
    m_meshPreparation.Invalidate();

    if(!DrainAndResolveEditorScene(*owner) || !m_renderer.ReleaseSceneResources())
    {
        result.error = "Object creation could not prove renderer release safety; retaining both runtimes and stopping.";
        Log::Error(result.error);
        return false;
    }

    m_sceneResourcesReleasedForSwitch = true;
    const auto initialize = [&](Scene& scene)
    {
        try
        {
            return m_renderer.InitializeSceneResources(scene, materials);
        }
        catch(const std::exception& error)
        {
            result.error = error.what();
            return false;
        }
        catch(...)
        {
            result.error = "Unknown renderer initialization exception.";
            return false;
        }
    };

    Scene& candidateScene = owner->m_objectMutationCandidate->GetScene();

    if(initialize(candidateScene))
    {
        // Swapping owners preserves the exact Scene address initialized by Renderer.
        // The prior runtime contains only asset borrows and can now be discarded.
        owner->m_runtime.swap(owner->m_objectMutationCandidate);
        owner->m_objectMutationCandidate.reset();
        owner->CancelSavedMaterialRevision();

        m_renderedSceneStructureRevision = owner->GetScene().GetStructureRevision();
        m_sceneResourcesReleasedForSwitch = false;
        result.succeeded = true;
        result.error.clear();

        m_editor.PublishCreatedObjectSelection(owner->GetScene(), std::move(*selection), std::move(activeName));
        Log::Info("Created scene object " + result.objectID + "; save the scene to persist it.");
        ContinueAutomaticMeshResidencyAfterReplacement(previousRuntimeIdentity);
        return true;
    }

    if(!m_renderer.CleanupFailedSceneInitialization(candidateScene))
    {
        result.error = "Object creation cleanup could not prove GPU safety; retaining both runtimes and stopping.";
        Log::Error(result.error);
        return false;
    }

    // Original runtime/document/selection/history have never been changed.
    owner->m_objectMutationCandidate.reset();
    result.objectID.clear();

    if(!initialize(owner->GetScene()))
    {
        // Retain the original runtime and all assets for checked shutdown.
        result.error = "Object creation renderer restoration failed; retaining ownership and stopping.";
        Log::Error(result.error);
        return false;
    }

    m_sceneResourcesReleasedForSwitch = false;
    result.error = "Candidate renderer initialization failed; previous scene restored.";
    Log::Warning(result.error);
    ContinueAutomaticMeshResidencyAfterReplacement(previousRuntimeIdentity);
    return true;
}

bool Engine::RequestSceneObjectDeletion(std::string_view objectID, std::string& error)
{
    error.clear();
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
    const auto selection = owner ? owner->GetObjectMetadata(objectID, &error) : std::nullopt;

    if(!selection)
    {
        error = "Object deletion requires an existing persistent object ID in the active file-backed scene.";
        return false;
    }

    return RequestSceneObjectDeletion(*selection, error);
}

bool Engine::RequestSceneObjectDeletion(const SceneObjectMetadata& selection, std::string& error,
    std::optional<Editor::HistoryReplayIdentity> replay)
{
    if (PhysicsBlocksSceneEdits())
    {
        error = "Stop physics before editing scene objects or bindings.";
        return false;
    }

    error.clear();
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

    if(m_state != EngineState::Running || !owner || m_pendingSceneObjectDeletion ||
        m_pendingSceneObjectCreation || m_pendingSceneObjectRestoration || m_pendingMaterialAssignment || m_pendingEditorSceneOperation ||
        m_demoSceneManager.HasPendingSceneChange() || m_editor.HasBlockingObjectCreation())
    {
        error = "Object deletion requires an active file-backed scene without pending editor/scene operations.";
        return false;
    }

    if((replay && (!replay->redo || !m_editor.MatchesPendingHistoryReplay(*replay))) ||
        (!replay && m_editor.HasPendingSceneHistoryOperation()))
    {
        error = "Deletion rejected: a different history operation is pending.";
        return false;
    }

    const auto current = owner->GetObjectMetadata(selection.objectID, &error);

    if(!current || current->runtimeIdentity != selection.runtimeIdentity || current->sceneID != selection.sceneID ||
        current->structureRevision != selection.structureRevision || current->runtimeIndex != selection.runtimeIndex)
    {
        error = "Object deletion rejected: the persistent object selection is missing or stale.";
        return false;
    }

    std::error_code pathError;
    const auto project = std::filesystem::canonical(owner->m_projectRoot, pathError);

    if(pathError)
    {
        error = "Object deletion project identity is unavailable: " + pathError.message();
        return false;
    }

    if(!m_editor.CanPreserveSceneHistory(*owner, project, m_editor.GetSceneHistoryEpoch()))
    {
        error = "Deletion rejected: scene history session bindings are stale.";
        return false;
    }

    const auto operationID = replay ? replay->operationID : m_editor.AllocateSceneHistoryOperationID();
    m_pendingSceneObjectDeletion = SceneObjectDeletionRequest{project, *current, operationID,
        m_editor.GetSceneHistoryEpoch(), std::move(replay)};
    m_lastSceneObjectDeletion.reset();
    return true;
}

bool Engine::ExecuteSceneObjectDeletion()
{
    if(!m_pendingSceneObjectDeletion)
    {
        return true;
    }

    auto request = std::move(*m_pendingSceneObjectDeletion);
    m_pendingSceneObjectDeletion.reset();
    m_lastSceneObjectDeletion.emplace();
    auto& result = *m_lastSceneObjectDeletion;
    result.operationID = request.operationID;
    result.historyEpoch = request.historyEpoch;
    result.objectID = request.selection.objectID;
    auto* owner = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
    std::error_code pathError;
    const auto project = owner ? std::filesystem::canonical(owner->m_projectRoot, pathError) :
        std::filesystem::path{};
    const auto current = owner ? owner->GetObjectMetadata(request.selection.objectID, &result.error) : std::nullopt;

    if(!owner || pathError || project != request.projectIdentity || !current ||
        current->runtimeIdentity != request.selection.runtimeIdentity || current->sceneID != request.selection.sceneID ||
        current->structureRevision != request.selection.structureRevision ||
        m_pendingSceneObjectCreation || m_pendingSceneObjectRestoration || m_pendingMaterialAssignment || m_pendingEditorSceneOperation ||
        m_demoSceneManager.HasPendingSceneChange() || m_editor.HasBlockingObjectCreation() || owner->m_objectMutationCandidate)
    {
        result.error = "Object deletion cancelled: scene/project/object identity changed or another operation is active.";
        Log::Warning(result.error);
        return true;
    }

    if(request.historyEpoch != m_editor.GetSceneHistoryEpoch() ||
        !m_editor.CanPreserveSceneHistory(*owner, project, request.historyEpoch) ||
        (request.historyReplay && !m_editor.MatchesPendingHistoryReplay(*request.historyReplay)))
    {
        result.error = "Deletion cancelled: history operation/session identity changed.";
        return true;
    }

    SceneObjectDocument deletedSnapshot;
    size_t deletedDocumentIndex = 0;
    std::optional<std::string> selectionBefore;

    std::vector<Material*> materials;
    std::optional<SceneObjectMetadata> survivingSelection;
    std::string activeName(m_demoSceneManager.GetActiveSceneName());

    try
    {
        if(!owner->m_runtime->CaptureObjectDeletionSnapshot(current->objectID,
            deletedSnapshot, deletedDocumentIndex, &result.error))
        {
            return true;
        }

        owner->m_objectMutationCandidate = owner->m_runtime->PrepareObjectDeletion(current->objectID, &result.error, &owner->m_assets);

        if(owner->m_objectMutationCandidate)
        {
            const auto selectedIndex = m_editor.GetSelectedObject();

            if(selectedIndex < owner->GetScene().GetSlots().Count() &&
                m_editor.GetSelectionStructureRevision() == owner->GetScene().GetStructureRevision())
            {
                const auto selected = owner->GetObjectMetadata(selectedIndex, &result.error);

                if(!selected)
                {
                    owner->m_objectMutationCandidate.reset();
                    Log::Warning("Object deletion could not validate the editor selection: " + result.error);
                    return true;
                }

                selectionBefore = selected->objectID;

                if(selected->objectID != current->objectID)
                {
                    survivingSelection = owner->m_objectMutationCandidate->GetObjectMetadata(selected->objectID, &result.error);

                    if(!survivingSelection)
                    {
                        owner->m_objectMutationCandidate.reset();
                        Log::Warning("Object deletion could not remap the surviving selection: " + result.error);
                        return true;
                    }
                }
            }

            materials = owner->GetMaterials();
        }
    }
    catch(const std::exception& error)
    {
        result.error = error.what();
    }

    if(!owner->m_objectMutationCandidate || materials.empty())
    {
        owner->m_objectMutationCandidate.reset();
        Log::Warning("Object deletion preparation rejected: " + result.error);
        return true;
    }

    std::optional<std::string> selectionAfter;

    if(survivingSelection)
    {
        selectionAfter = survivingSelection->objectID;
    }

    if(!m_editor.StageObjectDeletionHistory(std::move(deletedSnapshot), deletedDocumentIndex,
        std::move(selectionBefore), std::move(selectionAfter), request.operationID,
        request.historyEpoch, request.historyReplay.has_value(), result.error))
    {
        owner->m_objectMutationCandidate.reset();
        Log::Warning(result.error);
        return true;
    }

    // Original document, runtime mappings, selection and undo history remain untouched.
    // The catalog owns shared meshes/materials through candidate cleanup and restoration.
    // Capture intent identity before cancellation. Never transfer old request
    // handles/epochs; restart discovery only after the checked runtime swap.
    const auto previousRuntimeIdentity = owner->GetRuntimeIdentity();

    // Invalidate old-session CPU subscribers and residency candidates before the
    // checked renderer replacement. Manager pins survive until GPU-safe release.
    CancelMeshResidencyAcceptance();
    m_meshPreparation.Invalidate();

    if(!DrainAndResolveEditorScene(*owner) || !m_renderer.ReleaseSceneResources())
    {
        result.error = "Object deletion could not prove renderer release safety; retaining both runtimes and stopping.";
        Log::Error(result.error);
        return false;
    }

    m_sceneResourcesReleasedForSwitch = true;
    const auto initialize = [&](Scene& scene)
    {
        try
        {
            return m_renderer.InitializeSceneResources(scene, materials);
        }
        catch(const std::exception& error)
        {
            result.error = error.what();
            return false;
        }
        catch(...)
        {
            result.error = "Unknown renderer initialization exception.";
            return false;
        }
    };
    Scene& candidateScene = owner->m_objectMutationCandidate->GetScene();

    if(initialize(candidateScene))
    {
        owner->m_runtime.swap(owner->m_objectMutationCandidate);
        owner->m_objectMutationCandidate.reset();
        owner->CancelSavedMaterialRevision();

        m_renderedSceneStructureRevision = owner->GetScene().GetStructureRevision();
        m_sceneResourcesReleasedForSwitch = false;
        result.succeeded = true;
        result.error.clear();

        m_editor.PublishRestoredObjectSelection(*owner, std::move(survivingSelection), std::move(activeName));
        Log::Info("Deleted scene object " + result.objectID + "; save the scene to persist it.");
        ContinueAutomaticMeshResidencyAfterReplacement(previousRuntimeIdentity);
        return true;
    }

    if(!m_renderer.CleanupFailedSceneInitialization(candidateScene))
    {
        result.error = "Object deletion cleanup could not prove GPU safety; retaining both runtimes and stopping.";
        Log::Error(result.error);
        return false;
    }

    owner->m_objectMutationCandidate.reset();

    if(!initialize(owner->GetScene()))
    {
        result.error = "Object deletion renderer restoration failed; retaining ownership and stopping.";
        Log::Error(result.error);
        return false;
    }

    m_sceneResourcesReleasedForSwitch = false;
    result.error = "Deletion renderer initialization failed; previous scene restored.";
    Log::Warning(result.error);
    ContinueAutomaticMeshResidencyAfterReplacement(previousRuntimeIdentity);
    return true;
}

std::optional<Engine::SceneObjectRestorationIdentity> Engine::GetSceneObjectRestorationIdentity() const
{
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

    if(m_state != EngineState::Running || !owner || owner->GetPersistentSceneID().empty() ||
        m_editor.GetSceneHistoryEpoch() == 0)
    {
        return std::nullopt;
    }

    std::error_code error;
    const auto project = std::filesystem::canonical(owner->GetProjectRoot(), error);

    if(error)
    {
        return std::nullopt;
    }

    return SceneObjectRestorationIdentity{project, owner->GetScenePath().lexically_normal(),
        std::string(owner->GetPersistentSceneID()), owner->GetRuntimeIdentity(),
        owner->GetScene().GetStructureRevision(), m_editor.GetSceneHistoryEpoch()};
}

bool Engine::RequestSceneObjectRestoration(const SceneObjectDocument& object, size_t insertionIndex,
    const SceneObjectRestorationIdentity& identity, std::string& error, bool selectRestored,
    std::optional<Editor::HistoryReplayIdentity> replay)
{
    if (PhysicsBlocksSceneEdits())
    {
        error = "Stop physics before editing scene objects or bindings.";
        return false;
    }

    error.clear();
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
    const auto current = GetSceneObjectRestorationIdentity();

    if(!owner || !current || *current != identity || m_pendingSceneObjectRestoration ||
        m_pendingSceneObjectCreation || m_pendingSceneObjectDeletion || m_pendingMaterialAssignment ||
        m_pendingEditorSceneOperation || m_demoSceneManager.HasPendingSceneChange() ||
        m_editor.HasBlockingObjectCreation() || owner->m_objectMutationCandidate)
    {
        error = "Object restoration rejected: scene/session identity is stale or another operation is active.";
        return false;
    }

    if((replay && (replay->redo || !m_editor.MatchesPendingHistoryReplay(*replay))) ||
        (!replay && m_editor.HasPendingSceneHistoryOperation()))
    {
        error = "Restoration rejected: a different history operation is pending.";
        return false;
    }

    if(!m_editor.CanPreserveSceneHistory(*owner, identity.projectIdentity, identity.historyEpoch))
    {
        error = "Object restoration cannot preserve the current editing session history.";
        return false;
    }

    if(insertionIndex > owner->GetScene().GetSlots().Count() ||
        owner->m_runtime->GetObjectMapping().idToRuntimeIndex.contains(object.id))
    {
        error = "Object restoration requires an unused persistent ID and a valid document insertion index.";
        return false;
    }

    // 8i: the settings header and the one object (no copy of the scene's objects).
    SceneDocument validation = *owner->m_runtime->GetSceneSettings();
    validation.objects = {object};

    if(!ValidateSceneDocument(validation, &error))
    {
        return false;
    }

    m_pendingSceneObjectRestoration = SceneObjectRestorationRequest{object, identity, insertionIndex, selectRestored, std::move(replay)};
    m_lastSceneObjectRestoration.reset();
    return true;
}

bool Engine::ExecuteSceneObjectRestoration()
{
    if(!m_pendingSceneObjectRestoration)
    {
        return true;
    }

    auto request = std::move(*m_pendingSceneObjectRestoration);
    m_pendingSceneObjectRestoration.reset();
    m_lastSceneObjectRestoration.emplace();
    auto& result = *m_lastSceneObjectRestoration;
    result.historyReplay = request.historyReplay;
    result.objectID = request.object.id;
    result.documentIndex = request.insertionIndex;

    auto* owner = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
    const auto identity = GetSceneObjectRestorationIdentity();

    if(!owner || !identity || *identity != request.identity || m_pendingSceneObjectCreation ||
        m_pendingSceneObjectDeletion || m_pendingMaterialAssignment || m_pendingEditorSceneOperation ||
        m_demoSceneManager.HasPendingSceneChange() || m_editor.HasBlockingObjectCreation() ||
        owner->m_objectMutationCandidate ||
        !m_editor.CanPreserveSceneHistory(*owner, identity->projectIdentity, identity->historyEpoch))
    {
        result.error = "Object restoration cancelled: scene/session identity changed or another operation is active.";
        Log::Warning(result.error);
        return true;
    }

    if(request.historyReplay && !m_editor.MatchesPendingHistoryReplay(*request.historyReplay))
    {
        result.error = "Restoration cancelled: history replay identity changed.";
        return true;
    }

    std::vector<Material*> materials;
    std::optional<SceneObjectMetadata> restored;
    std::optional<SceneObjectMetadata> selection;
    auto publishedIdentity = request.identity;
    std::string activeName(m_demoSceneManager.GetActiveSceneName());

    const auto prepareSelection = [&]() -> bool
    {
        if(request.historyReplay)
        {
            if(!request.historyReplay->selectionID)
            {
                return true;
            }

            selection = owner->m_objectMutationCandidate->GetObjectMetadata(
                *request.historyReplay->selectionID, &result.error);
            return selection.has_value();
        }

        if(request.selectRestored)
        {
            selection = restored;
            return true;
        }

        const auto index = m_editor.GetSelectedObject();

        if(index >= owner->GetScene().GetSlots().Count())
        {
            return true;
        }

        if(m_editor.GetSelectionStructureRevision() != owner->GetScene().GetStructureRevision())
        {
            result.error = "Object restoration cannot validate the surviving editor selection.";
            return false;
        }

        const auto selected = owner->GetObjectMetadata(index, &result.error);

        if(!selected)
        {
            return false;
        }

        selection = owner->m_objectMutationCandidate->GetObjectMetadata(selected->objectID, &result.error);
        return selection.has_value();
    };

    try
    {
        owner->m_objectMutationCandidate = owner->PrepareObjectRestoration(request.object,
            request.insertionIndex, &result.error);

        if(owner->m_objectMutationCandidate)
        {
            restored = owner->m_objectMutationCandidate->GetObjectMetadata(request.object.id, &result.error);

            if(restored && prepareSelection())
            {
                materials = owner->GetMaterials();
                publishedIdentity.runtimeIdentity = owner->m_objectMutationCandidate->GetRuntimeIdentity();
                publishedIdentity.structureRevision = owner->m_objectMutationCandidate->GetScene().GetStructureRevision();
            }
        }
    }
    catch(const std::exception& error)
    {
        result.error = error.what();
    }

    if(!owner->m_objectMutationCandidate || !restored || materials.empty())
    {
        owner->m_objectMutationCandidate.reset();

        if(result.error.empty())
        {
            result.error = "Restoration preparation failed or the scene material catalog is unavailable.";
        }

        result.error += " " + owner->m_assets.GetLastMeshError() + " " + owner->m_assets.GetLastMaterialError();
        Log::Warning("Object restoration preparation rejected: " + result.error);
        return true;
    }

    // Catalog assets and both Scene addresses remain owned until checked cleanup.
    // No document, selection, or history publication has occurred at this point.
    // Capture intent identity before cancellation. Never transfer old request
    // handles/epochs; restart discovery only after the checked runtime swap.
    const auto previousRuntimeIdentity = owner->GetRuntimeIdentity();

    // Invalidate old-session CPU subscribers and residency candidates before the
    // checked renderer replacement. Manager pins survive until GPU-safe release.
    CancelMeshResidencyAcceptance();
    m_meshPreparation.Invalidate();

    if(!DrainAndResolveEditorScene(*owner) || !m_renderer.ReleaseSceneResources())
    {
        result.error = "Object restoration could not prove renderer release safety; retaining both runtimes and stopping.";
        Log::Error(result.error);
        return false;
    }

    m_sceneResourcesReleasedForSwitch = true;
    const auto initialize = [&](Scene& scene)
    {
        try
        {
            return m_renderer.InitializeSceneResources(scene, materials);
        }
        catch(const std::exception& error)
        {
            result.error = error.what();
            return false;
        }
        catch(...)
        {
            result.error = "Unknown renderer initialization exception.";
            return false;
        }
    };
    Scene& candidateScene = owner->m_objectMutationCandidate->GetScene();

    if(initialize(candidateScene))
    {
        // All selection/result payloads were prepared before the Renderer transition.
        // Publication preserves the initialized Scene address and performs no fallible lookup.
        owner->m_runtime.swap(owner->m_objectMutationCandidate);
        owner->m_objectMutationCandidate.reset();
        owner->CancelSavedMaterialRevision();

        m_renderedSceneStructureRevision = owner->GetScene().GetStructureRevision();
        m_sceneResourcesReleasedForSwitch = false;
        m_editor.PublishRestoredObjectSelection(*owner, std::move(selection), std::move(activeName));

        if(!request.historyReplay)
        {
            m_editor.InvalidateSceneHistoryRedoAfterEdit();
        }

        result.restoredObject = std::move(restored);
        result.publishedIdentity = std::move(publishedIdentity);
        result.succeeded = true;
        result.error.clear();

        Log::Info("Restored scene object " + result.objectID + "; save the scene to persist it.");
        ContinueAutomaticMeshResidencyAfterReplacement(previousRuntimeIdentity);
        return true;
    }

    if(!m_renderer.CleanupFailedSceneInitialization(candidateScene))
    {
        result.error = "Object restoration cleanup could not prove GPU safety; retaining both runtimes and stopping.";
        Log::Error(result.error);
        return false;
    }

    owner->m_objectMutationCandidate.reset();

    if(!initialize(owner->GetScene()))
    {
        result.error = "Object restoration renderer rollback failed; retaining ownership and stopping.";
        Log::Error(result.error);
        return false;
    }

    m_sceneResourcesReleasedForSwitch = false;
    result.error = "Restored candidate renderer initialization failed; previous scene restored.";
    Log::Warning(result.error);
    ContinueAutomaticMeshResidencyAfterReplacement(previousRuntimeIdentity);
    return true;
}

bool Engine::PrepareMeshResidencyAcceptance(const MeshResidencyToken& token, std::string& error)
{
    auto* scene = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

    if (!scene || m_demoSceneManager.HasPendingSceneChange() || m_pendingEditorSceneOperation ||
        m_pendingMaterialAssignment)
    {
        error = "Mesh acceptance preparation requires an active file scene without a pending scene/material operation.";
        return false;
    }

    if (!m_meshResidencyPublication.Prepare(m_renderer, *scene->m_runtime, scene->m_assets, token, error))
    {
        return false;
    }

    m_meshResidencyAcceptance.reset();
    return true;
}

void Engine::CancelMeshResidencyAcceptance() noexcept
{
    FinishAutomaticMeshResidency(MeshResidencyPublication::Status::Stale);
    m_residencyRequestSelection.reset();
    m_residencyRequestBatch.clear();
    m_residencyRequestSourceIdentity.clear();
    if (m_diagnosticCPUPreparation)
    {
        m_meshPreparation.Cancel(m_diagnosticCPUPreparation->ticket);
        m_diagnosticCPUPreparation.reset();
    }

    if(m_cookedPublicationTicket)
    {
        m_meshPreparation.Cancel(m_cookedPublicationTicket);
        m_cookedPublicationTicket = 0;
    }

    m_meshResidencyPublication.Cancel();
    m_meshResidencyAcceptance.reset();

    auto* scene = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

    if (m_diagnosticMeshToken && scene && scene->GetRuntimeIdentity() == m_diagnosticMeshToken->runtimeIdentity)
    {
        scene->m_runtime->CancelMeshResidency();
    }

    m_diagnosticMeshToken.reset();
    m_diagnosticMeshReadiness.reset();
    m_diagnosticRendererLifetime = 0;
}

void Engine::RequestDiagnosticMeshResidency()
{
    auto* scene = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
    std::string error;

    if (!scene || scene->IsArchiveActivation() || !scene->IsMetadataOnlyActivation())
    {
        Log::Warning("Mesh residency diagnostic blocked: active scene is not a metadata-only file scene.");
        return;
    }

    if (m_diagnosticCPUPreparation || m_diagnosticMeshToken || m_meshResidencyPublication.HasCandidate())
    {
        if (m_residencyRequestAutomatic && m_residencyRequestSelection &&
            m_residencyRequestSelection->runtimeIndex == m_editor.GetSelectedObject())
        {
            Log::Info("F10: selected object is already pending automatic residency; reusing the existing request.");
        }
        else
        {
            Log::Warning("F10 busy/retry: another manual or automatic residency request owns the single publication slot.");
        }
        return;
    }

    if (m_demoSceneManager.HasPendingSceneChange() || m_pendingEditorSceneOperation || m_pendingMaterialAssignment ||
        m_editor.HasBlockingMaterialOperation() || m_editor.HasBlockingObjectCreation() ||
        m_editor.HasPendingSceneHistoryOperation())
    {
        Log::Warning("Mesh residency diagnostic blocked: a scene, material, or editor operation is pending.");
        return;
    }

    if (!MeshResidencyPublication::CanPrepareGeometry(m_renderer, *scene->m_runtime))
    {
        Log::Warning("Mesh residency diagnostic blocked: renderer scene/session or recording state is not ready.");
        return;
    }

    try
    {
        const auto selectedIndex = m_editor.GetSelectedObject();
        const auto& objects = scene->GetScene().GetSlots();

        if (selectedIndex >= objects.size())
        {
            Log::Warning("Mesh residency diagnostic rejected: no selected hierarchy object.");
            return;
        }

        if (m_editor.GetSelectionStructureRevision() != scene->GetScene().GetStructureRevision())
        {
            Log::Warning("Mesh residency diagnostic rejected: hierarchy selection belongs to an obsolete scene revision.");
            return;
        }

        const auto selection = scene->GetObjectMetadata(selectedIndex, &error);

        if (!selection || selection->runtimeIdentity != scene->GetRuntimeIdentity())
        {
            Log::Warning("Mesh residency diagnostic selection validation failed: " + error);
            return;
        }

        const auto& object = objects[selection->runtimeIndex];
        const auto residency = selection->GetMeshResidency(object);

        if (residency == SceneMeshResidency::Empty)
        {
            Log::Warning("Mesh residency diagnostic rejected: selected object has no authored mesh.");
            return;
        }

        if (residency == SceneMeshResidency::Resident)
        {
            Log::Warning("Mesh residency diagnostic rejected: selected object is already resident.");
            return;
        }

        if (residency != SceneMeshResidency::Pending)
        {
            Log::Warning("Mesh residency diagnostic rejected: selected object's authored/runtime bindings are inconsistent.");
            return;
        }

        BeginMeshResidencyRequest(*selection, false);
    }
    catch (const std::exception& exception)
    {
        CancelMeshResidencyAcceptance();
        Log::Warning("Mesh residency diagnostic preparation failed: " + std::string(exception.what()));
    }
}

void Engine::ProcessMeshResidencyDiagnostics()
{
    if(m_pendingEditorMembership) return;
#ifdef _DEBUG
    // Deliberate developer chords, ignored while typing into an editor field.
    if (m_startup.mode == EngineStartup::Mode::Editor && !ImGui::GetIO().WantTextInput && m_input.IsKeyDown(VK_CONTROL) && m_input.IsKeyDown(VK_SHIFT))
    {
        if (m_input.WasKeyPressed(VK_F11))
        {
            if (m_residencyRequestAutomatic)
            {
                Log::Info("F11: automatic mesh residency remains active; no manual request to cancel.");
            }
            else
            {
                Log::Info("Mesh residency manual diagnostic cancellation requested.");
                CancelMeshResidencyAcceptance();
            }
        }
        else if (m_input.WasKeyPressed(VK_F9) || m_input.WasKeyPressed(VK_F8))
        {
            const bool synchronous = m_input.WasKeyPressed(VK_F8);
            auto* scene = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
            bool dirty = true;
            std::string error;

            if (!scene || m_demoSceneManager.HasPendingSceneChange() || m_pendingEditorSceneOperation ||
                m_pendingMaterialAssignment || m_editor.HasBlockingMaterialOperation() ||
                m_editor.HasBlockingObjectCreation() || m_editor.HasPendingSceneHistoryOperation() ||
                !scene->CheckUnsavedChanges(dirty, &error) || dirty)
            {
                Log::Warning("Diagnostic scene reload requires a saved file scene and no pending edits: " + error);
            }
            else
            {
                const auto path = scene->GetScenePath();
                CancelMeshResidencyAcceptance();

                const bool requested = synchronous ?
                    m_demoSceneManager.RequestSynchronousFileSceneDiagnostic(path, &error) :
                    m_demoSceneManager.RequestMetadataOnlyFileScene(path, &error);

                if (!requested)
                {
                    Log::Warning("Diagnostic scene reload rejected: " + error);
                }
                else
                {
                    Log::Info(std::string(synchronous ? "Synchronous full-residency Debug reload requested: " :
                        "Metadata-first diagnostic reload requested with automatic residency: ") + path.string());
                }
            }
        }
        else if (m_input.WasKeyPressed(VK_F10))
        {
            Log::Info("Mesh residency diagnostic: Ctrl+Shift+F10 detected.");
            RequestDiagnosticMeshResidency();
        }
    }
#endif

    // Mesh loading P5 diagnostics: a frame whose residency work exceeds 8 ms logs its parts.
    struct ResidencyFrameSplit
    {
        MeshLoadTiming::Clock::time_point start = MeshLoadTiming::Clock::now();
        double automatic = 0.0, preparation = 0.0, candidate = 0.0;
        ~ResidencyFrameSplit()
        {
            const double total = std::chrono::duration<double, std::milli>(MeshLoadTiming::Clock::now() - start).count();

            if (MeshLoadTiming::Enabled() && total > 5.0)
            {
                MeshLoadTiming::Log("residencyframe|t=" + std::to_string(MeshLoadTiming::Since()) + "|totalMs=" +
                    std::to_string(total) + "|automaticMs=" + std::to_string(automatic) + "|preparationMs=" +
                    std::to_string(preparation) + "|candidateMs=" + std::to_string(candidate));
            }
        }
    } split;

    struct StreamingTime
    {
        double& milliseconds;
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        ~StreamingTime()
        {
            milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();

            if (StreamingTelemetry::Enabled() && milliseconds > 2.0)
            {
                Log::Info("Streaming frame over 2 ms: " + std::to_string(milliseconds) + " ms; us: " +
                    StreamingTelemetry::DescribeFrameSamples());
            }
        }
    } streamingTime{m_lastStreamingMilliseconds};
    StreamingTelemetry::BeginFrameSamples();

    const auto streamingStart = std::chrono::steady_clock::now();
    AdvanceLevelStreaming(m_time.GetDeltaTime());
    const auto levelWorkStart = std::chrono::steady_clock::now();
    m_lastLevelControlMilliseconds = std::chrono::duration<double, std::milli>(levelWorkStart - streamingStart).count();
    // A level batch and a residency batch share the frame's streaming budget, or take turns when they do not fit together; in
    // Play only residency waits then (a level's batches run in a fixed number of frames there).
    const bool overlapped = ResidencyPacing::OverlapEnabled();
    const bool playing = IsEditorGameOwningSimulation() || m_gameRuntime.IsActive();

    if(playing || m_residencyYieldedFrames == 0)
    {
        AdvanceLevelLoads();
    }

    m_lastLevelWorkMilliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - levelWorkStart).count();
    AdvanceLevelProxies();
    AdvanceThreadCells();
    AdvanceSpawnResidency();
    AdvanceSurfaceUV();
    const double streamingSpent = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - streamingStart).count();
    m_residencyBudgetMilliseconds = (std::max)(ResidencyPacing::FrameBudgetMilliseconds - streamingSpent,
        ResidencyPacing::GuaranteedMilliseconds);

    {
        const GpuTimestampProfiler::Results& gpu = m_renderer.GetStatistics().gpuTimings;
        m_residencySpareGpu.Observe(m_time.GetDeltaTime() * 1000.0, (gpu.validRegions & 1) != 0 ? gpu.milliseconds[0] : 0.0,
            m_residencyTriangles.SpentMilliseconds());
        m_residencyTriangles.BeginFrame(m_residencySpareGpu.Milliseconds(), ResidencyPacing::MaximumTrianglesPerFrame());
    }

    {
        const MeshLoadTiming::AddScope timing(split.automatic);
        constexpr double levelBatchMilliseconds = 0.4;
        constexpr int playYieldLimit = 8;
        const bool fits = overlapped ? IsLoadingScreenShown() || streamingSpent +
            m_residencyCost.Estimate(ResidencyPacing::BatchCost::MinimumBatch) <= ResidencyPacing::SharedFrameMilliseconds() :
            m_lastLevelWorkMilliseconds <= levelBatchMilliseconds;
        const bool yields = !fits && m_lastLevelWorkMilliseconds > levelBatchMilliseconds && !m_automaticMeshResidency.settled &&
            m_residencyYieldedFrames < (playing ? playYieldLimit : 1);
        m_residencyYieldedFrames = yields ? m_residencyYieldedFrames + 1 : 0;

        if(!yields)
        {
            AdvanceAutomaticMeshResidency();
        }
    }

    AdvanceAssetWarmCache();

    {
        const MeshLoadTiming::AddScope timing(split.preparation);
        AdvanceDiagnosticMeshPreparation();
    }

    if (!m_diagnosticMeshToken || m_meshResidencyPublication.HasCandidate())
    {
        return;
    }

    // C9: a batch staged in this frame prepares its candidate in the next.
    if (ResidencyPacing::PreparationSplitEnabled() && m_residencyRequestAutomatic &&
        m_residencySubmittedFrame == m_renderer.GetFrameSerial() && !m_automaticMeshResidency.opening && !IsLoadingScreenShown())
    {
        m_residencyPreparationDeferredFrame = m_residencySubmittedFrame;
        m_residencyPreparationWaiting = true;
        return;
    }

    m_residencyPreparationWaiting = false;

    auto* scene = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

    if (!scene || scene->GetRuntimeIdentity() != m_diagnosticMeshToken->runtimeIdentity ||
        m_renderer.GetMaterialTableIdentity() != m_diagnosticRendererLifetime || m_demoSceneManager.HasPendingSceneChange())
    {
        Log::Warning("Mesh residency request canceled: scene session or renderer lifetime changed.");
        CancelMeshResidencyAcceptance();
        return;
    }

    std::string error;
    std::optional<MeshLoadTiming::AddScope> candidateTiming(std::in_place, split.candidate);

    if (PrepareMeshResidencyAcceptance(*m_diagnosticMeshToken, error))
    {
        Log::Info("Mesh residency: renderer membership candidate created; awaiting final publication boundary.");
        return;
    }

    if (error.starts_with("Deferred:"))
    {
        CountAutomaticRetry("candidate preparation: " + error);
        LogMeshResidencyDiagnostic({MeshResidencyPublication::Status::Retry, std::move(error)});
        return;
    }

    RejectMeshResidencyRequest("Mesh residency renderer preparation rejected: " + error);
}

void Engine::LogMeshResidencyDiagnostic(const MeshResidencyPublication::AcceptanceResult& result)
{
    if (m_diagnosticMeshReadiness && m_diagnosticMeshReadiness->status == result.status &&
        m_diagnosticMeshReadiness->message == result.message && m_diagnosticMeshReadiness->published == result.published)
    {
        return;
    }

    m_diagnosticMeshReadiness = result;
    const char* status = "Failed";

    switch (result.status)
    {
    case MeshResidencyPublication::Status::Ready: status = "Ready"; break;
    case MeshResidencyPublication::Status::Retry: status = "Retry"; break;
    case MeshResidencyPublication::Status::Stale: status = "Stale"; break;
    case MeshResidencyPublication::Status::Unsupported: status = "Unsupported"; break;
    case MeshResidencyPublication::Status::Failed: break;
    }

    if (result.published)
    {
        Log::Info("Mesh residency: residency published successfully.");
        return;
    }

    Log::Info("Mesh residency readiness " + std::string(status) + ": " + result.message);
}

void Engine::AdvanceDiagnosticMeshPreparation()
{
    if (!m_diagnosticCPUPreparation)
    {
        return;
    }

    try
    {
        auto* scene = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
        const auto& request = *m_diagnosticCPUPreparation;
        const auto& saved = request.selection;
        std::string error;

        if (!scene || scene->GetRuntimeIdentity() != saved.runtimeIdentity ||
            m_renderer.GetMaterialTableIdentity() != m_diagnosticRendererLifetime ||
            m_demoSceneManager.HasPendingSceneChange() || request.generation != m_meshPreparation.Generation())
        {
            RejectMeshResidencyRequest("Asynchronous mesh preparation canceled: scene/subscriber or renderer lifetime is stale.",
                MeshResidencyPublication::Status::Stale);
            return;
        }

        const auto current = scene->GetObjectMetadata(saved.objectID, &error);

        if (!current || current->runtimeIdentity != saved.runtimeIdentity || current->sceneID != saved.sceneID ||
            current->runtimeIndex != saved.runtimeIndex || current->structureRevision != saved.structureRevision ||
            current->meshReference != saved.meshReference || current->bindingRevision != saved.bindingRevision ||
            current->materialReference != saved.materialReference || current->materialSlotBindings != saved.materialSlotBindings ||
            current->GetMeshResidency(scene->GetScene().GetSlots()[current->runtimeIndex]) != SceneMeshResidency::Pending)
        {
            RejectMeshResidencyRequest("Asynchronous mesh preparation canceled: object identity or authored bindings changed. " + error,
                MeshResidencyPublication::Status::Stale);
            return;
        }

        if (!request.completion)
        {
            auto completion = request.cooked ? m_meshPreparation.PollCooked(request.ticket) :
                m_meshPreparation.Poll(request.ticket, ProjectPaths(scene->GetProjectRoot()),
                    m_projectAssetRegistry, m_meshCPUCache);

            if (completion.status == ProjectMeshPreparationService::Status::Pending ||
                completion.status == ProjectMeshPreparationService::Status::Retry)
            {
                if (m_residencyRequestAutomatic && !m_automaticMeshResidency.settled)
                {
                    ++m_automaticMeshResidency.workerPendingFrames;
                }

                if (!completion.error.empty())
                {
                    LogMeshResidencyDiagnostic({MeshResidencyPublication::Status::Retry, completion.error});
                }

                return;
            }

            if (completion.status != ProjectMeshPreparationService::Status::Available ||
                !m_meshPreparation.IsCurrent(completion))
            {
                const char* outcome = completion.status == ProjectMeshPreparationService::Status::Canceled ? "canceled" :
                    completion.status == ProjectMeshPreparationService::Status::Stale || !m_meshPreparation.IsCurrent(completion) ?
                        "stale" : "failed";
                RejectMeshResidencyRequest("Asynchronous mesh preparation " + std::string(outcome) + ": " + completion.error,
                    completion.status == ProjectMeshPreparationService::Status::Stale ||
                    completion.status == ProjectMeshPreparationService::Status::Canceled ?
                        MeshResidencyPublication::Status::Stale : MeshResidencyPublication::Status::Failed);
                return;
            }

            Log::Info(completion.cacheHit ? "Asynchronous mesh preparation: verified CPU cache hit." :
                request.cooked ? "Asynchronous mesh preparation: cooked decode completed." :
                    "Asynchronous mesh preparation: background FBX import completed.");
            m_diagnosticCPUPreparation->completion.emplace(std::move(completion));
        }

        // Keep one immutable completion while the renderer boundary is busy;
        // never poll an already-delivered ticket or upload the same result twice.
        if (!MeshResidencyPublication::CanPrepareGeometry(m_renderer, *scene->m_runtime) ||
            m_pendingMaterialAssignment || m_pendingEditorSceneOperation)
        {
            LogMeshResidencyDiagnostic({MeshResidencyPublication::Status::Retry,
                "Prepared CPU geometry awaits a safe main-thread GPU preparation boundary."});
            return;
        }

        auto& completion = *m_diagnosticCPUPreparation->completion;

        if (!m_meshPreparation.IsCurrent(completion) ||
            completion.identity.assetID != AssetID::ParseReference(saved.meshReference)->ToString())
        {
            RejectMeshResidencyRequest("Asynchronous mesh preparation completion became stale before consumption.",
                MeshResidencyPublication::Status::Stale);
            return;
        }

        if (!m_meshPreparation.IntegrateCache(completion, m_meshCPUCache, error))
        {
            RejectMeshResidencyRequest("Asynchronous mesh preparation cache integration failed: " + error);
            return;
        }

        Log::Info("Active scene bindings match CPU completion; starting synchronous source validation/GPU geometry preparation.");
        const auto uploadStart = std::chrono::steady_clock::now();
        Mesh* mesh = nullptr;
        if(request.cooked)
        {
            auto prepared = scene->m_assets.ResolvePreparedCookedMesh(saved.meshReference, completion,
                m_meshPreparation, m_renderer, *scene->m_runtime);
            if(prepared.status == ProjectMeshPreparationService::Status::Retry) { return; }
            mesh = prepared.mesh;
            error = std::move(prepared.error);
        }
        else { mesh = scene->m_assets.ResolvePreparedMesh(saved.meshReference, completion, &error); }

        if (!mesh)
        {
            RejectMeshResidencyRequest("Prepared geometry source validation/GPU preparation failed: " + error);
            return;
        }

        const auto milliseconds = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - uploadStart).count();
        Log::Info("Synchronous GPU geometry preparation/source validation completed in " +
            std::to_string(milliseconds) + " ms.");
        const auto candidate = scene->m_assets.DescribeMeshResidencyCandidate(saved.meshReference, *mesh, &error);

        if (!candidate)
        {
            RejectMeshResidencyRequest("Asynchronous residency geometry validation failed: " + error);
            return;
        }

        m_diagnosticMeshToken = scene->m_runtime->PrepareMeshResidency(*current, scene->m_assets, *candidate, &error);

        if (!m_diagnosticMeshToken)
        {
            RejectMeshResidencyRequest("Asynchronous residency scene preparation rejected: " + error);
            return;
        }

        // Catalog/cache retain geometry. Cooked cancellation evidence must stay
        // live until the coordinator commits or cancels the existing scene token.
        if(request.cooked) { m_cookedPublicationTicket = request.ticket; }
        else { m_meshPreparation.Cancel(request.ticket); }
        m_diagnosticCPUPreparation.reset();
        m_diagnosticMeshReadiness.reset();
        Log::Info("Prepared geometry accepted by active scene: residency token ready for existing renderer coordinator.");
    }
    catch (const std::exception& exception)
    {
        RejectMeshResidencyRequest("Asynchronous residency completion processing failed: " + std::string(exception.what()),
            MeshResidencyPublication::Status::Retry);
    }
}

bool Engine::BeginMeshResidencyRequest(const SceneObjectMetadata& selection, bool automatic)
{
    auto* scene = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

    if (!scene || m_diagnosticCPUPreparation || m_diagnosticMeshToken || m_meshResidencyPublication.HasCandidate())
    {
        return false;
    }

    try
    {
        m_residencyRequestSelection = selection;
        m_residencyRequestBatch.clear();
        m_residencyRequestAutomatic = automatic;
        m_residencyRequestSourceIdentity = GetMeshSourceIdentity(selection);

        const auto kind = FileSceneAssetCatalog::ClassifyMeshReference(selection.meshReference);

        if (kind == FileSceneAssetCatalog::MeshReferenceKind::UnknownBuiltin ||
            kind == FileSceneAssetCatalog::MeshReferenceKind::Invalid)
        {
            RejectMeshResidencyRequest((kind == FileSceneAssetCatalog::MeshReferenceKind::UnknownBuiltin ?
                "Unsupported primitive reference: " : "Invalid authored mesh reference: ") + selection.meshReference,
                MeshResidencyPublication::Status::Unsupported);
            return false;
        }

        if (kind == FileSceneAssetCatalog::MeshReferenceKind::Builtin)
        {
            if (!MeshResidencyPublication::CanPrepareGeometry(m_renderer, *scene->m_runtime))
            {
                RejectMeshResidencyRequest("Built-in geometry preparation requires an idle renderer boundary.",
                    MeshResidencyPublication::Status::Retry);
                return false;
            }

            Log::Info("Built-in primitive residency requested: " + selection.meshReference);
            Mesh* mesh = scene->m_assets.ResolveMesh(selection.meshReference);
            std::string error;
            const auto candidate = mesh ? scene->m_assets.DescribeMeshResidencyCandidate(
                selection.meshReference, *mesh, &error) : std::nullopt;

            if (!candidate)
            {
                RejectMeshResidencyRequest("Built-in geometry validation failed: " + error);
                return false;
            }

            Log::Info("Built-in geometry prepared: existing catalog primitive GPU geometry reused.");
            m_diagnosticMeshToken = scene->m_runtime->PrepareMeshResidency(selection, scene->m_assets, *candidate, &error);

            if (!m_diagnosticMeshToken)
            {
                RejectMeshResidencyRequest("Built-in scene residency preparation failed: " + error);
                return false;
            }

            m_diagnosticRendererLifetime = m_renderer.GetMaterialTableIdentity();
            m_diagnosticMeshReadiness.reset();
            Log::Info("Built-in residency token accepted; handing off to existing renderer coordinator.");
            return true;
        }

        if (TryPrepareRetainedMeshResidency(*scene, selection))
        {
            return true;
        }

        const auto asset = AssetID::ParseReference(selection.meshReference);
        m_diagnosticCPUPreparation.emplace();
        m_diagnosticCPUPreparation->selection = selection;
        m_diagnosticCPUPreparation->generation = m_meshPreparation.Generation();
        m_diagnosticRendererLifetime = m_renderer.GetMaterialTableIdentity();
        m_diagnosticMeshReadiness.reset();

        m_diagnosticCPUPreparation->cooked = scene->IsArchiveActivation();
        const auto request = scene->IsArchiveActivation() ? m_meshPreparation.RequestCooked({scene->ArchiveSource()->provider, *asset,
                m_diagnosticCPUPreparation->generation, ProjectMeshPreparationService::PreparationMode::Geometry}, m_meshCPUCache) :
            m_meshPreparation.Request(ProjectPaths(scene->GetProjectRoot()), m_projectAssetRegistry, *asset,
                m_diagnosticCPUPreparation->generation, &m_meshCPUCache);
        m_diagnosticCPUPreparation->ticket = request.ticket;

        if (request.status != ProjectMeshPreparationService::Status::Accepted &&
            request.status != ProjectMeshPreparationService::Status::Available)
        {
            const auto status = request.status == ProjectMeshPreparationService::Status::Retry ||
                request.error.find("Cannot pin") != std::string::npos ? MeshResidencyPublication::Status::Retry :
                    MeshResidencyPublication::Status::Unsupported;
            RejectMeshResidencyRequest("Asynchronous mesh preparation request rejected: " + request.error, status);
            return false;
        }

        Log::Info("Asynchronous mesh preparation requested: object " + selection.objectID + ", mesh " +
            selection.meshReference + "; worker source validation/cache lookup scheduled.");
        return true;
    }
    catch (const std::exception& exception)
    {
        RejectMeshResidencyRequest("Mesh residency request allocation/preparation failed: " + std::string(exception.what()),
            MeshResidencyPublication::Status::Retry);
        return false;
    }
}

bool Engine::TryPrepareRetainedMeshResidency(FileBackedDemoScene& scene, const SceneObjectMetadata& selection)
{
    // Shared-asset preparation: once one instance has imported and uploaded a
    // mesh, later instances reuse the catalog's geometry instead of a worker
    // round trip. Describe re-verifies the source digest under a pin, and final
    // acceptance verifies it again. Any failure falls back to the worker path,
    // which reports exactly as before.
    Mesh* retained = scene.m_assets.FindRetainedMesh(selection.meshReference);

    if (!retained || !MeshResidencyPublication::CanPrepareGeometry(m_renderer, *scene.m_runtime))
    {
        return false;
    }

    const FileSceneAssetCatalog::ValidationPass validationPass(scene.m_assets);
    std::string error;
    const auto candidate = scene.m_assets.DescribeMeshResidencyCandidate(selection.meshReference, *retained, &error);

    if (!candidate)
    {
        return false;
    }

    m_diagnosticMeshToken = scene.m_runtime->PrepareMeshResidency(selection, scene.m_assets, *candidate, &error);

    if (!m_diagnosticMeshToken)
    {
        return false;
    }

    m_diagnosticRendererLifetime = m_renderer.GetMaterialTableIdentity();
    m_diagnosticMeshReadiness.reset();
    Log::Info("Retained mesh geometry reused for object " + selection.objectID + "; source digest verified under pin.");
    return true;
}

std::string Engine::GetMeshSourceIdentity(const SceneObjectMetadata& selection) const
{
    const auto* scene = dynamic_cast<const FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

    if (!scene)
    {
        return {};
    }

    try
    {
        const auto asset = AssetID::ParseReference(selection.meshReference);

        if (!asset)
        {
            return {};
        }

        if (scene->IsArchiveActivation())
        {
            return selection.meshReference; // An archive's content never changes.
        }

        const auto resolved = ProjectAssetResolver::Resolve(ProjectPaths(scene->GetProjectRoot()), m_projectAssetRegistry, *asset);

        if (resolved.status != AssetAvailability::Available)
        {
            return {};
        }

        return ProjectMeshPreparationService::InspectSourceIdentity(resolved.resolvedPath);
    }
    catch (const std::exception&)
    {
        return {};
    }
}

bool Engine::TakeExposureReset()
{
    // Behind the loading screen the levels are still hidden and the meter sees little but sky (EV 15 over a street that needs 11).
    // Adapting from there once the screen lifts showed a dark first second. ENGINE_EXPOSURE_START_SNAP=0: as before.
    static const bool snapBehindLoadingScreen = []
    {
        const char* value = std::getenv("ENGINE_EXPOSURE_START_SNAP");
        return !(value && std::strcmp(value, "0") == 0);
    }();
    // Without an open World the view keeps its last value.
    const bool covered = snapBehindLoadingScreen && m_levelStreamingRuntime != 0 && m_levelStreamingView.loadingScreen.has_value();
    const bool uncovered = std::exchange(m_exposureCovered, covered);
    return std::exchange(m_exposureResetPending, false) || covered || uncovered;
}

void Engine::OnFileSceneActivated(std::chrono::steady_clock::time_point started)
{
    // S0.5: every activation (file-backed or not) supersedes an environment request of the scene it replaces, so a late
    // preparation can never publish into the new scene.
    m_renderer.CancelEnvironmentPreparation();
    m_sceneEnvironmentTicket = 0;
    m_sceneEnvironmentActivation = false;
    auto* scene = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

    if (!scene)
    {
        return;
    }

    std::string environmentError;
    std::optional<StreamingTelemetry::Scope> environmentTiming(std::in_place, StreamingTelemetry::Metric::SceneEnvironmentNs);
    if(!ApplySceneEnvironment(environmentError, true)) { Log::Error("Scene environment restore failed: "+environmentError); m_window.Close(); return; }
    environmentTiming.reset();
    // A new scene's HDR is unrelated to the adapted exposure: snap automatic exposure on its first frame (and again when
    // its environment is published, PollSceneEnvironment).
    m_exposureResetPending = true;
    if (m_automaticResidencyIntent)
    {
        Log::Info("Automatic mesh residency session " + std::to_string(m_automaticResidencyIntent) +
            " superseded by scene activation; old requests canceled, session counters discarded.");
    }

    m_automaticMeshResidency = {};
    m_automaticResidencyIntent = 0;
    CancelMeshImportPrefetch();
    if(scene->IsArchiveActivation())
    {
        Log::Info("Archive-only metadata scene activated; explicit cooked mesh requests only; packaged materials remain deferred.");
        return;
    }
    scene->m_assets.BeginTextureStreaming();

    // ECS phase 7 (7g): the MeshRenderer entities.
    const std::vector<FileSceneRuntime::MeshObject>& meshes = CollectFrameMeshObjects(*scene);
    const size_t authored = meshes.size();

    const auto& objects = scene->GetScene().GetSlots();
    const auto resident = static_cast<size_t>(std::count_if(objects.begin(), objects.end(), [](const auto& object)
    {
        return object.GetMesh() != nullptr;
    }));

    const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    Log::Info(std::string("File scene activation: mode=") +
        (scene->IsMetadataOnlyActivation() ? "metadata-first" : "synchronous-full Debug diagnostic") +
        ", session=" + std::to_string(scene->GetRuntimeIdentity()) + ", activation elapsed=" +
        std::to_string(elapsed) + " ms, authored mesh objects=" + std::to_string(authored) +
        ", initially resident=" + std::to_string(resident) + ", pending=" + std::to_string(authored - resident) +
        "; mesh and texture settlement reported separately.");

    if (scene->IsMetadataOnlyActivation())
    {
        StartAutomaticMeshResidency();
    }
}

void Engine::StartAutomaticMeshResidency()
{
    const auto* scene = dynamic_cast<const FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

    // ECS phase 9 (9d-4): or a session whose Local Levels load at run time (EnsureLevelMeshResidency).
    if (!scene || (scene->IsArchiveActivation() && !scene->m_assets.IsArchiveStreaming()) ||
        (!scene->IsMetadataOnlyActivation() && scene->GetRuntimeIdentity() != m_levelResidencyRuntime))
    {
        return;
    }

    m_automaticMeshResidency = {};
    auto& scheduler = m_automaticMeshResidency;
    scheduler.enabled = true;
    scheduler.runtimeIdentity = scene->GetRuntimeIdentity();
    scheduler.structureRevision = scene->GetScene().GetStructureRevision();

    scheduler.activated = std::chrono::steady_clock::now();
    scheduler.retryAfter = scheduler.activated;
    const auto& runtime = scene->GetScene().GetSlots();
    // ECS phase 7 (7g): the MeshRenderer entities.
    const std::vector<FileSceneRuntime::MeshObject>& meshes = CollectFrameMeshObjects(*scene);

    for (const auto& object : meshes)
    {
        if (!object.slot || *object.slot >= runtime.size())
        {
            scheduler.enabled = false;
            Log::Warning("Automatic mesh residency discovery rejected an inconsistent committed object mapping.");
            return;
        }

        if (runtime[*object.slot].GetMesh())
        {
            ++scheduler.initiallyResident;
        }
        else
        {
            ++scheduler.eligible;
        }
    }

    // Set intent only for this explicitly enabled and committed session.
    m_automaticResidencyIntent = scheduler.runtimeIdentity;
    MeshLoadTiming::MarkActivation(scheduler.runtimeIdentity, scheduler.eligible);
    Log::Info("Automatic mesh residency enabled: session=" + std::to_string(scheduler.runtimeIdentity) +
        ", eligible pending=" + std::to_string(scheduler.eligible) + ", already resident=" +
        std::to_string(scheduler.initiallyResident) + "; one outstanding CPU/publication request.");
}

void Engine::ContinueAutomaticMeshResidencyAfterReplacement(std::uint64_t previousRuntimeIdentity) noexcept
{
    if (!previousRuntimeIdentity || m_automaticResidencyIntent != previousRuntimeIdentity)
    {
        return; // A synchronous/manual scene never gains automatic intent from pending objects.
    }

    auto* scene = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

    if (!scene || m_state != EngineState::Running || m_demoSceneManager.HasPendingSceneChange() ||
        !scene->IsMetadataOnlyActivation() || !m_renderer.CanEditPendingMaterialBindings(scene->GetScene()))
    {
        return; // Never schedule against an uncommitted/failed renderer or during shutdown.
    }

    try
    {
        if (scene->GetRuntimeIdentity() == previousRuntimeIdentity)
        {
            Log::Info("Automatic mesh residency: editor replacement failed; old session " +
                std::to_string(previousRuntimeIdentity) + " restored with fresh-request retry state retained.");
            return;
        }

        Log::Info("Automatic mesh residency session " + std::to_string(previousRuntimeIdentity) +
            " superseded by editor replacement; old requests canceled, counters/failure generations discarded.");
        const bool hadFailures = !m_automaticMeshResidency.failures.empty();
        StartAutomaticMeshResidency();
        // Rebuild bounded failure state rather than reconciling old epochs. A
        // conservative cooldown prevents immediate repeated imports after edits.
        // W6.3: only a session with recorded failures can repeat an import; otherwise an edit's new object is scheduled at once.
        if (hadFailures)
        {
            m_automaticMeshResidency.retryAfter = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        }
    }
    catch (const std::exception&)
    {
        // Scheduler bookkeeping must not turn a committed editor transaction
        // into a reported scene-replacement failure. The active scene stays valid.
        m_automaticMeshResidency.enabled = false;
        m_automaticResidencyIntent = scene->GetRuntimeIdentity();
    }
}

void Engine::FinishAutomaticMeshResidency(MeshResidencyPublication::Status status, std::string_view failedObjectID)
{
    auto& scheduler = m_automaticMeshResidency;

    // The outstanding request's entries: the gathered batch, or the single selection.
    std::span<const SceneObjectMetadata> entries = m_residencyRequestBatch;

    if (entries.empty() && m_residencyRequestSelection)
    {
        entries = std::span<const SceneObjectMetadata>(&*m_residencyRequestSelection, 1);
    }

    if (status == MeshResidencyPublication::Status::Ready && scheduler.enabled && !entries.empty() &&
        entries.front().runtimeIdentity == scheduler.runtimeIdentity)
    {
        scheduler.published += entries.size();
        ++scheduler.batchesPublished;
        scheduler.lastPublished = std::chrono::steady_clock::now();

        for (const auto& entry : entries)
        {
            std::erase_if(scheduler.failures, [&](const auto& failure)
            {
                return failure.selection.objectID == entry.objectID;
            });
        }

        scheduler.backpressure.clear();
        MeshLoadTiming::BatchPublished(entries.size());
        // W6.4: adapted at this frame's end, once the publication stage's cost is known (ObserveAutomaticResidencyFrame).
        scheduler.batchLimit = scheduler.adaptiveLimit;
        scheduler.completedBatch = entries.size();
        scheduler.adaptationPending = true;
        m_residencyRequestAutomatic = false;
        return;
    }

    if (!m_residencyRequestAutomatic)
    {
        return;
    }

    m_residencyRequestAutomatic = false;
    MeshLoadTiming::BatchDropped();

    if (status == MeshResidencyPublication::Status::Ready)
    {
        return;
    }

    // Unaffected entries return to the scan; terminal state belongs only to the
    // responsible entry, or to the request itself when it holds one object.
    const SceneObjectMetadata* responsible = nullptr;

    for (const auto& entry : entries)
    {
        scheduler.pending.AddFirst(entry.runtimeIndex);

        if (!failedObjectID.empty() && entry.objectID == failedObjectID)
        {
            responsible = &entry;
        }
    }

    if (!responsible && entries.size() == 1)
    {
        responsible = &entries.front();
    }

    if (status == MeshResidencyPublication::Status::Failed || status == MeshResidencyPublication::Status::Unsupported)
    {
        if (!responsible)
        {
            // An unattributed batch failure is retried in halves: each step
            // publishes the unaffected half and narrows the cause until a
            // single-object request attributes it.
            scheduler.batchLimit = (std::max)(std::size_t{1}, entries.size() / 2);
            return;
        }

        try
        {
            const auto sourceIdentity = m_residencyRequestBatch.empty() ? m_residencyRequestSourceIdentity :
                GetMeshSourceIdentity(*responsible);
            std::erase_if(scheduler.failures, [&](const auto& failure)
            {
                return failure.selection.objectID == responsible->objectID;
            });

            if (scheduler.failures.size() < RayTracingSceneResources::MaxCandidateObjects)
            {
                scheduler.failures.push_back({*responsible, sourceIdentity});
            }
            else
            {
                scheduler.enabled = false;
            }
        }
        catch (const std::exception&)
        {
            scheduler.enabled = false; // Cannot track failures safely; never spin/reimport.
        }

        return;
    }

    if (status == MeshResidencyPublication::Status::Stale)
    {
        ++scheduler.stale;
    }

    if (responsible && entries.size() > 1)
    {
        scheduler.isolate = responsible->objectID;
    }

    scheduler.retryAfter = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
}

void Engine::RejectMeshResidencyRequest(const std::string& message, MeshResidencyPublication::Status status,
    std::string_view failedObjectID)
{
    // Existing low-level APIs report certain temporary failures through strings.
    // Keep these retryable rather than poisoning this object's binding generation.
    if (message.find("Cannot pin") != std::string::npos || message.find("Cannot lock") != std::string::npos ||
        message.find("cannot lock") != std::string::npos || message.find("allocation") != std::string::npos ||
        message.find("capacity") != std::string::npos || message.find("Deferred:") != std::string::npos ||
        message.find("outstanding candidate") != std::string::npos)
    {
        status = MeshResidencyPublication::Status::Retry;
    }

    auto& scheduler = m_automaticMeshResidency;

    // A spawn batch over the BLAS work budget is split by AdvanceSpawnResidency rather than failed slot by slot.
    if (m_spawnResidencyOutstanding && message.find("exceeds its work budget") != std::string::npos)
    {
        m_spawnResidencyOverBudget = true;
    }

    if (!m_residencyRequestAutomatic || status != MeshResidencyPublication::Status::Retry || scheduler.backpressure != message)
    {
        Log::Warning((status == MeshResidencyPublication::Status::Retry ? "Mesh residency retryable backpressure: " :
            status == MeshResidencyPublication::Status::Stale ? "Mesh residency stale invalidation: " :
                "Mesh residency terminal failure: ") + message);
    }

    if (m_residencyRequestAutomatic && status == MeshResidencyPublication::Status::Retry)
    {
        scheduler.backpressure = message;
    }

    FinishAutomaticMeshResidency(status, failedObjectID);
    CancelMeshResidencyAcceptance();
}

bool Engine::IsTerminalAutomaticFailure(const SceneObjectMetadata& selection) const
{
    const auto& failures = m_automaticMeshResidency.failures;
    const auto failure = std::find_if(failures.begin(), failures.end(), [&](const auto& saved)
    {
        const auto& binding = saved.selection;
        return binding.objectID == selection.objectID && binding.runtimeIndex == selection.runtimeIndex &&
            binding.bindingRevision == selection.bindingRevision && binding.meshReference == selection.meshReference &&
            binding.materialReference == selection.materialReference && binding.materialSlotBindings == selection.materialSlotBindings;
    });

    // Terminal only while the recorded source is unchanged.
    return failure != failures.end() && failure->sourceIdentity == GetMeshSourceIdentity(selection);
}

std::optional<std::string> Engine::DescribeAcousticGeometryReadiness(const FileBackedDemoScene& scene) const
{
    if(!scene.m_runtime || !scene.m_runtime->GetFileScene().HasDocument())
    {
        return std::nullopt;
    }

    const FileSceneRuntime& runtime = *scene.m_runtime;
    const auto& mapping = runtime.GetObjectMapping().idToRuntimeIndex;
    const auto& renderObjects = runtime.GetScene().GetSlots();
    // Residency for this scene, not one left over from a replaced runtime.
    const bool residencyRunning = m_automaticMeshResidency.enabled && m_automaticMeshResidency.runtimeIdentity == scene.GetRuntimeIdentity();
    std::size_t required = 0;
    std::size_t loading = 0;
    std::optional<std::string> failure;

    // ECS phase 7 (7g): the MeshRenderer entities with Acoustics.
    std::vector<FileSceneRuntime::MeshObject> meshes;
    runtime.CollectMeshObjects(meshes);

    for(const FileSceneRuntime::MeshObject& object : meshes)
    {
        // Objects without Acoustics, or with no mesh, contribute no geometry and need none.
        if(!object.acoustics || !object.acoustics->enabled)
        {
            continue;
        }

        ++required;
        const std::string name = "'" + (object.name.empty() ? object.id : object.name) + "'";

        if(!object.slot || *object.slot >= renderObjects.size())
        {
            failure = failure.value_or("The acoustic mesh of " + name + " is not part of the loaded scene.");
            continue;
        }

        const RenderSlotRow renderObject = renderObjects[*object.slot];

        if(renderObject.GetMesh())
        {
            if(!scene.GetMeshGeometry(*renderObject.GetMesh()))
            {
                failure = failure.value_or("The acoustic mesh of " + name + " has no geometry to bake from.");
            }

            continue;
        }

        const auto metadata = scene.GetObjectMetadata(object.id);

        if(metadata && IsTerminalAutomaticFailure(*metadata))
        {
            // Why it failed, as far as the project can tell: a file that is not there, or one that is there but did not load.
            const auto id = AssetID::ParseReference(object.meshReference);
            const bool missing = id && ProjectAssetResolver::Resolve(GetActiveProject().GetPaths(), m_projectAssetRegistry, *id).status ==
                AssetAvailability::Missing;
            failure = failure.value_or("The acoustic mesh of " + name + (missing ? " is missing (" + object.meshReference + ")." :
                " could not be loaded (" + object.meshReference + ")."));
            continue;
        }

        if(!residencyRunning)
        {
            failure = failure.value_or("The acoustic mesh of " + name + " is not loaded, and nothing is loading it. Reopen the scene.");
            continue;
        }

        ++loading;
    }

    if(failure)
    {
        return *failure + " Fix it, or turn off that object's Acoustics.";
    }

    if(loading > 0)
    {
        return "Acoustic meshes are still loading (" + std::to_string(required - loading) + " of " + std::to_string(required) +
            " ready). Wait for them to load.";
    }

    return std::nullopt;
}

std::optional<MeshResidencyCandidate> Engine::DescribeSynchronousMeshCandidate(FileBackedDemoScene& scene,
    const SceneObjectMetadata& selection)
{
    // Built-in or catalog-retained geometry only; never imports or uploads.
    // Describe validates catalog ownership and, for FBX, the source digest under a pin.
    const StreamingTelemetry::Scope describeTiming(StreamingTelemetry::Metric::ResidencyDescribeNs,
        StreamingTelemetry::Metric::ResidencyDescribeCalls);
    const auto kind = FileSceneAssetCatalog::ClassifyMeshReference(selection.meshReference);
    Mesh* mesh = nullptr;

    if (kind == FileSceneAssetCatalog::MeshReferenceKind::Builtin)
    {
        mesh = scene.m_assets.ResolveMesh(selection.meshReference);
    }
    else if (kind == FileSceneAssetCatalog::MeshReferenceKind::RegisteredAsset)
    {
        mesh = scene.m_assets.FindRetainedMesh(selection.meshReference);
    }

    if (!mesh)
    {
        return std::nullopt;
    }

    std::string error;
    return scene.m_assets.DescribeMeshResidencyCandidate(selection.meshReference, *mesh, &error);
}

void Engine::CancelMeshImportPrefetch() noexcept
{
    for (const auto& prefetch : m_meshImportPrefetch)
    {
        m_meshPreparation.Cancel(prefetch.ticket);
    }

    m_meshImportPrefetch.clear();
    m_meshImportPrefetchFailed.clear();
    m_meshImportPrefetchOrder.clear();
    m_meshImportPrefetchNext = 0;
    m_meshImportPrefetchOrderRevision = 0;
    m_meshImportPrefetchRuntime = 0;
    m_meshImportPrefetchGeneration = 0;
}

void Engine::PollMeshImportPrefetch(FileBackedDemoScene& scene)
{
    // A prefetch belongs to one runtime session and preparation generation.
    if (m_meshImportPrefetchRuntime != scene.GetRuntimeIdentity() ||
        m_meshImportPrefetchGeneration != m_meshPreparation.Generation())
    {
        CancelMeshImportPrefetch();
        m_meshImportPrefetchRuntime = scene.GetRuntimeIdentity();
        m_meshImportPrefetchGeneration = m_meshPreparation.Generation();
        return;
    }

    // Every frame, even while a residency transaction is outstanding: Poll collects finished results, which frees the service's
    // completed-job capacity so further jobs start. It touches neither the catalog nor the scene.
    const StreamingTelemetry::Scope pollTiming(StreamingTelemetry::Metric::MeshPrefetchPollNs);
    const ProjectPaths paths(scene.GetProjectRoot());

    for (auto& prefetch : m_meshImportPrefetch)
    {
        if (prefetch.completion)
        {
            continue;
        }

        auto completion = scene.IsArchiveActivation() ? m_meshPreparation.PollCooked(prefetch.ticket) :
            m_meshPreparation.Poll(prefetch.ticket, paths, m_projectAssetRegistry, m_meshCPUCache);

        if (completion.status != ProjectMeshPreparationService::Status::Pending &&
            completion.status != ProjectMeshPreparationService::Status::Retry)
        {
            prefetch.completion.emplace(std::move(completion));
        }
    }
}

void Engine::IntegrateMeshImportPrefetch(FileBackedDemoScene& scene)
{
    // Bounded main-thread work per frame: each integration validates the source and uploads the geometry. At least one
    // completion is integrated per idle boundary, so progress never stalls on the budget.
    const double IntegrationBudgetMilliseconds = m_automaticMeshResidency.opening ? 3.0 : 0.5;
    const auto started = std::chrono::steady_clock::now();
    bool integrated = false;

    for (auto prefetch = m_meshImportPrefetch.begin(); prefetch != m_meshImportPrefetch.end();)
    {
        const double elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();

        if (integrated && elapsed >= IntegrationBudgetMilliseconds)
        {
            break;
        }

        if (!prefetch->completion)
        {
            ++prefetch;
            continue;
        }

        // H1: geometry the upload queue cannot take yet waits for a later frame (the queue drains every frame) instead of
        // being uploaded synchronously with a main-thread GPU wait. The mesh and what it draws are the same, only later.
        const std::size_t uploadBytes = prefetch->completion->geometry ?
            scene.m_assets.EstimateGeometryUploadBytes(*prefetch->completion->geometry) : 0;

        if (uploadBytes != 0 && m_renderer.IsGeometryUploadQueueFull(uploadBytes))
        {
            break;
        }

        // The mesh is created on a worker; the completion waits until it exists.
        if (uploadBytes != 0 && m_renderer.CanQueueGeometryUploads(uploadBytes) &&
            prefetch->completion->status == ProjectMeshPreparationService::Status::Available)
        {
            if (!prefetch->build)
            {
                prefetch->build = scene.m_assets.StartMeshBuild(prefetch->completion->geometry, JobPool::Priority::Load);
            }

            if (!prefetch->build->Finished())
            {
                ++prefetch;
                continue;
            }
        }

        integrated = true;

        // The same checks and steps as the single-request path (AdvanceDiagnosticMeshPreparation).
        auto& completion = *prefetch->completion;
        const auto asset = AssetID::ParseReference(prefetch->meshReference);
        std::string error;
        Mesh* mesh = nullptr;
        const bool usable = completion.status == ProjectMeshPreparationService::Status::Available &&
            m_meshPreparation.IsCurrent(completion) && asset && completion.identity.assetID == asset->ToString();

        StreamingTelemetry::Add(StreamingTelemetry::Metric::MeshPrefetchIntegrations, 1);
        std::optional<StreamingTelemetry::Scope> stepTiming(std::in_place, StreamingTelemetry::Metric::MeshPrefetchCacheNs);
        const bool cached = usable && m_meshPreparation.IntegrateCache(completion, m_meshCPUCache, error);
        stepTiming.emplace(StreamingTelemetry::Metric::MeshPrefetchResolveNs);

        if (cached)
        {
            // S0.8B: prefetched geometry uploads without a main-thread GPU wait; the batch scan waits for its publication.
            if (scene.IsArchiveActivation())
            {
                auto prepared = scene.m_assets.ResolvePreparedCookedMesh(prefetch->meshReference, completion, m_meshPreparation,
                    m_renderer, *scene.m_runtime, &m_renderer, prefetch->build.get());
                mesh = prepared.mesh;
                error = std::move(prepared.error);
            }
            else
            {
                mesh = scene.m_assets.ResolvePreparedMesh(prefetch->meshReference, completion, &error, &m_renderer,
                    prefetch->build.get());
            }
        }

        stepTiming.reset();

        if (!mesh)
        {
            // Its objects fall back to the single-request path, which reports and records the failure as before.
            Log::Info("Mesh import prefetch not used for " + prefetch->meshReference + ": " +
                (error.empty() ? completion.error : error));
            m_meshImportPrefetchFailed.push_back(prefetch->meshReference);
        }

        m_meshPreparation.Cancel(prefetch->ticket);
        prefetch = m_meshImportPrefetch.erase(prefetch);
    }
}

const std::vector<FileSceneRuntime::MeshObject>& Engine::CollectFrameMeshObjects(const FileBackedDemoScene& scene)
{
    FrameMeshObjects& cached = m_frameMeshObjects;
    const std::uint64_t runtime = scene.GetRuntimeIdentity();
    const std::uint64_t structureRevision = scene.GetScene().GetStructureRevision();

    if(!cached.valid || cached.runtime != runtime || cached.structureRevision != structureRevision || cached.frame != m_frameStarted)
    {
        cached.valid = false;
        scene.m_runtime->CollectMeshObjects(cached.meshes);
        cached.runtime = runtime;
        cached.structureRevision = structureRevision;
        cached.frame = m_frameStarted;
        cached.valid = true;
    }

    return cached.meshes;
}

bool Engine::PrefetchMeshImports(FileBackedDemoScene& scene, const SceneObjectMetadata* selection)
{
    const auto prefetchable = [&](const std::string& reference)
    {
        return FileSceneAssetCatalog::ClassifyMeshReference(reference) == FileSceneAssetCatalog::MeshReferenceKind::RegisteredAsset &&
            !scene.m_assets.FindRetainedMesh(reference) &&
            std::find(m_meshImportPrefetchFailed.begin(), m_meshImportPrefetchFailed.end(), reference) ==
                m_meshImportPrefetchFailed.end();
    };
    const auto requested = [&](const std::string& reference)
    {
        return std::any_of(m_meshImportPrefetch.begin(), m_meshImportPrefetch.end(), [&](const auto& prefetch)
        {
            return prefetch.meshReference == reference;
        });
    };
    // Mesh loading P2: Request only reads the registry and one file attribute on this thread (resolution, pinning and digests
    // run in the job), so many requests per frame are cheap.
    size_t newRequests = 0;
    // Set when the last refusal was capacity (ours or the service's), so the order walk retries the reference later; any other
    // refusal leaves the reference to the single-request path.
    bool transientRefusal = false;
    const auto request = [&](const std::string& reference)
    {
        const auto asset = AssetID::ParseReference(reference);
        transientRefusal = asset && (m_meshImportPrefetch.size() >= MaxMeshImportPrefetch ||
            newRequests >= MaxMeshImportRequestsPerFrame);

        if (!asset || m_meshImportPrefetch.size() >= MaxMeshImportPrefetch || newRequests >= MaxMeshImportRequestsPerFrame)
        {
            return false;
        }

        ++newRequests;

        const StreamingTelemetry::Scope requestTiming(StreamingTelemetry::Metric::MeshPrefetchRequestNs);
        const auto result = scene.IsArchiveActivation() ? m_meshPreparation.RequestCooked({scene.ArchiveSource()->provider, *asset,
                m_meshImportPrefetchGeneration, ProjectMeshPreparationService::PreparationMode::Geometry}, m_meshCPUCache) :
            m_meshPreparation.Request(ProjectPaths(scene.GetProjectRoot()), m_projectAssetRegistry, *asset,
                m_meshImportPrefetchGeneration, &m_meshCPUCache);

        if (result.status != ProjectMeshPreparationService::Status::Accepted &&
            result.status != ProjectMeshPreparationService::Status::Available)
        {
            transientRefusal = result.status == ProjectMeshPreparationService::Status::Retry;
            return false;
        }

        m_meshImportPrefetch.push_back({reference, result.ticket, std::nullopt, nullptr});
        return true;
    };

    if (selection && !prefetchable(selection->meshReference))
    {
        return false;
    }

    if (selection && !requested(selection->meshReference) && !request(selection->meshReference))
    {
        // Out of prefetch capacity: wait for the queued imports rather than requesting this one alone.
        return !m_meshImportPrefetch.empty();
    }

    // Keep the pool busy: request the scene's further distinct meshes in object order. The list is collected once per runtime
    // structure revision; a reference that is retained, requested or failed is skipped, and a refused request (capacity)
    // stops here until a later frame.
    const auto revision = scene.GetScene().GetStructureRevision();

    if (m_meshImportPrefetchOrderRevision != revision)
    {
        const std::vector<FileSceneRuntime::MeshObject>& meshes = CollectFrameMeshObjects(scene);
        std::set<std::string> seen;
        m_meshImportPrefetchOrder.clear();

        // T-15: each distinct reference is classified once (the same answer for every object that names it; classifying all
        // of a large scene's objects was a long step of its first frames).
        for (const auto& object : meshes)
        {
            if (seen.insert(object.meshReference).second && prefetchable(object.meshReference))
            {
                m_meshImportPrefetchOrder.push_back(object.meshReference);
            }
        }

        m_meshImportPrefetchNext = 0;
        m_meshImportPrefetchOrderRevision = revision;
    }

    while (m_meshImportPrefetchNext < m_meshImportPrefetchOrder.size() && m_meshImportPrefetch.size() < MaxMeshImportPrefetch &&
        newRequests < MaxMeshImportRequestsPerFrame)
    {
        const auto& reference = m_meshImportPrefetchOrder[m_meshImportPrefetchNext];

        if (prefetchable(reference) && !requested(reference) && !request(reference) && transientRefusal)
        {
            break;
        }

        ++m_meshImportPrefetchNext;
    }

    StreamingTelemetry::Raise(StreamingTelemetry::Gauge::MeshQueueDepth, m_meshImportPrefetch.size());
    return true;
}

namespace
{
    // W6.4 residency batching controls, read once:
    //   ENGINE_RESIDENCY_BUDGET_MS=<ms>           main-thread budget of one residency stage (default 1)
    //   ENGINE_RESIDENCY_BULK_BUDGET_MS=<ms>      the budget while a scene opens (default 60; mesh loading P5)
    //   ENGINE_RESIDENCY_BATCH=<n>                fixed batch size instead of the adaptive one (32 = the pre-W6.4 behaviour)
    //   ENGINE_RESIDENCY_NEW_GEOMETRY_INDICES=<n> index count of new BLAS geometry one batch may add (default 3,000,000)
    double ResidencyStageBudgetMilliseconds()
    {
        static const double budget = []
        {
            const char* text = std::getenv("ENGINE_RESIDENCY_BUDGET_MS");
            const double value = text ? std::atof(text) : 0.0;
            return value > 0.0 ? value : 1.0;
        }();

        return budget;
    }

    // Mesh loading P5 (T-07 bulk mode): until a scene's automatic residency first settles, the stage budget is this larger
    // one, so batches grow to a few hundred objects. A stage's cost is mostly per object (selection mask and source
    // validation about 0.05 ms each, staging about 0.12 ms) plus a fixed membership part, so few large batches publish a
    // scene in a fraction of the frames 32-object batches need, at the price of slower frames while it opens.
    double ResidencyBulkStageBudgetMilliseconds()
    {
        static const double budget = []
        {
            const char* text = std::getenv("ENGINE_RESIDENCY_BULK_BUDGET_MS");
            const double value = text ? std::atof(text) : 0.0;
            return value > 0.0 ? value : 60.0;
        }();

        return budget;
    }

    std::size_t FixedResidencyBatch()
    {
        static const std::size_t fixed = []
        {
            const char* text = std::getenv("ENGINE_RESIDENCY_BATCH");
            const long long value = text ? std::atoll(text) : 0;
            return value > 0 ? (std::min)(static_cast<std::size_t>(value), FileSceneRuntime::MaxMeshResidencyBatch) : std::size_t{0};
        }();

        return fixed;
    }
}

std::size_t Engine::ResidencyNewGeometryBudget()
{
    static const std::size_t budget = []
    {
        const char* text = std::getenv("ENGINE_RESIDENCY_NEW_GEOMETRY_INDICES");
        const long long value = text ? std::atoll(text) : 0;
        return value > 0 ? static_cast<std::size_t>(value) : std::size_t{3000000};
    }();

    return budget;
}

void Engine::ObserveAutomaticResidencyFrame()
{
    auto& scheduler = m_automaticMeshResidency;
    const double stage = (std::max)(m_frameCpuTimings.residency, m_frameCpuTimings.acceptResidency);
    MeshLoadTiming::BatchFrame(m_frameCpuTimings.residency, m_frameCpuTimings.acceptResidency);
    const std::uint64_t frameSerial = m_renderer.GetFrameSerial();
    const double batchMilliseconds = m_frameCpuTimings.residency + m_frameCpuTimings.acceptResidency -
        m_lastLevelControlMilliseconds - m_lastLevelWorkMilliseconds;

    // C9: the staging half of a split batch, for its preparation frame.
    if (m_residencyPreparationDeferredFrame == frameSerial)
    {
        m_residencySplitStageMilliseconds = batchMilliseconds;
    }

    if (scheduler.adaptationPending && ResidencyPacing::OverlapEnabled())
    {
        // The whole batch ran in this frame, unless its publication had to wait; a split batch (C9) in this frame and the one
        // before it, measured by its larger half.
        if (m_residencySubmittedFrame == frameSerial)
        {
            m_residencyCost.Observe(scheduler.completedBatch, batchMilliseconds);
        }
        else if (m_residencyPreparationDeferredFrame == m_residencySubmittedFrame && m_residencySubmittedFrame + 1 == frameSerial)
        {
            m_residencyCost.Observe(scheduler.completedBatch, (std::max)(m_residencySplitStageMilliseconds, batchMilliseconds));
        }

        // The batch's own budget sizes it (AdvanceAutomaticMeshResidency).
        scheduler.adaptiveLimit = FixedResidencyBatch() ? FixedResidencyBatch() : FileSceneRuntime::MaxMeshResidencyBatch;
        scheduler.batchLimit = scheduler.adaptiveLimit;
        scheduler.adaptationPending = false;
        return;
    }

    if (scheduler.adaptationPending)
    {
        // The published batch's last stage was this frame's publication.
        scheduler.batchWorstStageMilliseconds = (std::max)(scheduler.batchWorstStageMilliseconds, stage);
        const double budget = scheduler.opening || IsLoadingScreenShown() ?
            (std::max)(ResidencyStageBudgetMilliseconds(), ResidencyBulkStageBudgetMilliseconds()) :
            ResidencyStageBudgetMilliseconds();

        if (const auto fixed = FixedResidencyBatch())
        {
            scheduler.adaptiveLimit = fixed;
        }
        else if (scheduler.batchWorstStageMilliseconds > budget)
        {
            scheduler.adaptiveLimit = (std::max)(scheduler.opening ? MinimumResidencyBatch : MinimumStreamingBatch,
                scheduler.adaptiveLimit / 2);
        }
        else if (scheduler.batchWorstStageMilliseconds < budget / 2 && scheduler.completedBatch >= scheduler.adaptiveLimit)
        {
            scheduler.adaptiveLimit = (std::min)(FileSceneRuntime::MaxMeshResidencyBatch, scheduler.adaptiveLimit * 2);
        }

        scheduler.batchLimit = scheduler.adaptiveLimit;
        scheduler.adaptationPending = false;
        scheduler.batchWorstStageMilliseconds = 0.0;
        return;
    }

    if (m_residencyRequestAutomatic && !m_residencyRequestBatch.empty())
    {
        scheduler.batchWorstStageMilliseconds = (std::max)(scheduler.batchWorstStageMilliseconds, stage);
    }
}

void Engine::SubmitAutomaticResidencyBatch(FileBackedDemoScene& scene,
    const std::vector<FileSceneRuntime::MeshResidencyRequest>& batch)
{
    StreamingTelemetry::Add(StreamingTelemetry::Metric::ResidencyBatchesSubmitted, 1);
    StreamingTelemetry::Add(StreamingTelemetry::Metric::ResidencyBatchEntries, batch.size());

    try
    {
        m_residencyRequestBatch.clear();
        m_residencyRequestBatch.reserve(batch.size());

        for (const auto& request : batch)
        {
            m_residencyRequestBatch.push_back(request.selection);
        }

        m_residencyRequestSelection = batch.front().selection;
        m_residencyRequestSourceIdentity.clear();
        m_residencyRequestAutomatic = true;
        m_residencySubmittedFrame = m_renderer.GetFrameSerial();

        std::string error;
        std::string failedObjectID;
        double stageMilliseconds = 0.0;

        {
            const MeshLoadTiming::AddScope stageTiming(stageMilliseconds);
            const StreamingTelemetry::SampleScope stageSample(StreamingTelemetry::Sample::ResidencyStage);
            MeshResidencySourcePins pins;
            m_diagnosticMeshToken = scene.m_runtime->PrepareMeshResidencyBatch(batch, scene.m_assets, &error, &failedObjectID,
                ResidencyPacing::ReuseStagedChecksEnabled() ? &pins : nullptr);

            if (m_diagnosticMeshToken)
            {
                m_meshResidencyPublication.KeepStagedChecks(m_renderer, *scene.m_runtime, *m_diagnosticMeshToken, std::move(pins));
            }
        }

        if (!m_diagnosticMeshToken)
        {
            RejectMeshResidencyRequest("Automatic residency batch preparation rejected: " + error,
                MeshResidencyPublication::Status::Failed, failedObjectID);
            return;
        }

        MeshLoadTiming::BatchStaged(batch.size(), stageMilliseconds);

        m_diagnosticRendererLifetime = m_renderer.GetMaterialTableIdentity();
        m_diagnosticMeshReadiness.reset();
        Log::Info("Automatic residency batch staged: " + std::to_string(batch.size()) + " objects.");
    }
    catch (const std::exception& exception)
    {
        RejectMeshResidencyRequest("Automatic residency batch allocation failed: " + std::string(exception.what()),
            MeshResidencyPublication::Status::Retry);
    }
}

void Engine::CountAutomaticPublicationAttempt(const MeshResidencyPublication::AcceptanceResult& result)
{
    auto& scheduler = m_automaticMeshResidency;

    if (!m_residencyRequestAutomatic || !scheduler.enabled || scheduler.settled)
    {
        return;
    }

    ++scheduler.publicationAttempts;

    if (result.status == MeshResidencyPublication::Status::Retry)
    {
        CountAutomaticRetry("publication: " + result.message);
    }
}

void Engine::CountAutomaticRetry(const std::string& reason)
{
    auto& scheduler = m_automaticMeshResidency;

    if (!m_residencyRequestAutomatic || !scheduler.enabled || scheduler.settled)
    {
        return;
    }

    const auto found = std::find_if(scheduler.retries.begin(), scheduler.retries.end(),
        [&](const auto& entry) { return entry.first == reason; });

    if (found != scheduler.retries.end())
    {
        ++found->second;
    }
    else if (scheduler.retries.size() < 32)
    {
        scheduler.retries.emplace_back(reason, 1);
    }
}

// Diagnostic only: names the first scheduler gate that would return early, in
// the same order AdvanceAutomaticMeshResidency checks them.
const char* Engine::GetAutomaticResidencyGate(const FileSceneRuntime& runtime) const
{
    if (m_diagnosticCPUPreparation)
    {
        return "CPU mesh preparation outstanding";
    }

    if (m_meshResidencyPublication.HasCandidate())
    {
        return "renderer candidate awaiting publication";
    }

    if (m_diagnosticMeshToken)
    {
        return "scene token awaiting renderer candidate preparation";
    }

    if (m_pendingEditorSceneOperation)
    {
        return "pending editor scene operation";
    }

    if (m_pendingMaterialAssignment)
    {
        return "pending material assignment";
    }

    if (m_demoSceneManager.HasPendingSceneChange())
    {
        return "pending scene change";
    }

    if (!MeshResidencyPublication::CanPrepareGeometry(m_renderer, runtime))
    {
        return "renderer geometry boundary unavailable (CanPrepareGeometry)";
    }

    return nullptr;
}

void Engine::ReportAutomaticResidencyGate(const char* reason)
{
    // Diagnostic only. Per-object gates clear within frames; report a reason
    // once it persists, and again when it clears, never every frame.
    auto& scheduler = m_automaticMeshResidency;
    const auto now = std::chrono::steady_clock::now();

    if (reason != scheduler.blockedReason)
    {
        if (scheduler.blockedReported)
        {
            Log::Info("Automatic mesh residency gate cleared after " + std::to_string(
                std::chrono::duration<double, std::milli>(now - scheduler.blockedSince).count()) + " ms, " +
                std::to_string(scheduler.frames - scheduler.blockedSinceFrame) + " frames: " + scheduler.blockedReason);
        }

        scheduler.blockedReason = reason;
        scheduler.blockedSince = now;
        scheduler.blockedSinceFrame = scheduler.frames;
        scheduler.blockedReported = false;
        return;
    }

    if (reason && !scheduler.blockedReported && now - scheduler.blockedSince > std::chrono::seconds(2))
    {
        scheduler.blockedReported = true;
        const auto& last = m_diagnosticMeshReadiness;
        Log::Warning("Automatic mesh residency blocked > 2 s (" + std::to_string(scheduler.frames -
            scheduler.blockedSinceFrame) + " frames) at gate: " + reason +
            (last ? "; last readiness: " + last->message : std::string{}));
    }
}

void Engine::PruneSpawnResidency(FileSceneRuntime& runtime)
{
    // Drawn spawns leave the list (and are counted); released or reused slots too.
    const auto now = std::chrono::steady_clock::now();
    const std::uint64_t frame = m_renderer.GetFrameSerial();
    runtime.PruneRuntimeSlotsAwaitingMesh([&](const FileSceneRuntime::RuntimeSlotAwaitingMesh& entry)
    {
        StreamingTelemetry::Add(StreamingTelemetry::Metric::SpawnsDrawn, 1);
        StreamingTelemetry::Add(StreamingTelemetry::Metric::SpawnToDrawnNs, static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(now - entry.since).count()));
        StreamingTelemetry::Add(StreamingTelemetry::Metric::SpawnToDrawnFrames, frame - entry.sinceFrame);
    });
}

void Engine::AdvanceSpawnPrerequisites(FileBackedDemoScene& scene, bool idle)
{
    FileSceneRuntime& runtime = *scene.m_runtime;
    auto& awaiting = runtime.GetRuntimeSlotsAwaitingMesh();
    const auto unavailable = [&](const std::string& reference)
    {
        return std::ranges::find(m_spawnUnavailableReferences, reference) != m_spawnUnavailableReferences.end();
    };
    const auto giveUp = [&](const std::string& reference, const std::string& why)
    {
        if(!unavailable(reference))
        {
            Log::Warning("Spawned entities using " + reference + " stay undrawn: " + why);
            m_spawnUnavailableReferences.push_back(reference);
        }
    };

    // 1. Mesh imports: the prefetch polls every frame and integrates at the idle boundary only (no candidate sees the catalog
    // change); a reference the prefetch could not import is given up.
    PollMeshImportPrefetch(scene);

    if(idle)
    {
        IntegrateMeshImportPrefetch(scene);
    }

    for(const std::string& failed : m_meshImportPrefetchFailed)
    {
        for(const auto& entry : awaiting)
        {
            if(const auto metadata = runtime.GetRuntimeSlotMetadata(entry.slot); metadata && metadata->meshReference == failed)
            {
                giveUp(failed, "the mesh import failed");
            }
        }
    }

    std::string nextMaterial;

    for(auto& entry : awaiting)
    {
        const auto metadata = runtime.GetRuntimeSlotMetadata(entry.slot);

        if(!metadata || metadata->entity != entry.entity)
        {
            continue;
        }

        if(unavailable(metadata->meshReference))
        {
            entry.attempts = 3;
            continue;
        }

        if(!scene.m_assets.FindRetainedMesh(metadata->meshReference) &&
            FileSceneAssetCatalog::ClassifyMeshReference(metadata->meshReference) ==
                FileSceneAssetCatalog::MeshReferenceKind::RegisteredAsset)
        {
            PrefetchMeshImports(scene, &*metadata);
        }

        if(entry.bound)
        {
            continue;
        }

        // 2. Materials: the first one not admitted yet is the next admission; with every one admitted the slot is bound.
        std::vector<std::string> references{metadata->materialReference};

        for(const auto& [slotID, reference] : metadata->materialSlotBindings)
        {
            references.push_back(reference);
        }

        std::string missing;

        for(const std::string& reference : references)
        {
            if(!reference.empty() && !scene.m_assets.FindPublishedMaterial(reference, m_renderer) && missing.empty())
            {
                missing = reference;
            }
        }

        if(!missing.empty() && unavailable(missing))
        {
            entry.attempts = 3;
        }
        else if(!missing.empty())
        {
            nextMaterial = nextMaterial.empty() ? missing : nextMaterial;
        }
        else
        {
            std::string error;

            if(!runtime.PresentRuntimeSlotPending(entry.slot, scene.m_assets, error) && ++entry.attempts == 3)
            {
                Log::Warning("Spawned entity in render slot " + std::to_string(entry.slot) + " could not be bound: " + error);
            }
        }
    }

    // A built game's materials decode from its archive and join the material table as a streamed level's do.
    if(scene.IsArchiveActivation())
    {
        std::string error;

        if(idle && !nextMaterial.empty() && scene.m_assets.AdmitLevelMaterials(m_renderer, {{nextMaterial, 1}}, 0, error) !=
            FileSceneAssetCatalog::MaterialAdmissionStep::Wait && !scene.m_assets.FindPublishedMaterial(nextMaterial, m_renderer))
        {
            giveUp(nextMaterial, error.empty() ? scene.m_assets.GetLastMaterialError() : error);
        }

        return;
    }

    // 3. One material admission at a time, through the incremental admission path (not while an Editor material operation owns
    // the preparation service).
    if(!m_spawnMaterialAdmission && !nextMaterial.empty() && !m_pendingViewportMaterialBinding && !m_pendingIncrementalMaterial &&
        !m_pendingMaterialAssignment)
    {
        const auto asset = AssetID::ParseReference(nextMaterial);

        if(!asset)
        {
            giveUp(nextMaterial, "not a registered material");
            return;
        }

        m_spawnMaterialAdmission = SpawnMaterialAdmission{nextMaterial, *asset};
    }

    if(!m_spawnMaterialAdmission)
    {
        return;
    }

    using Preparation = ProjectMaterialPreparationService::Status;
    using Admission = MaterialAdmissionStatus;
    auto& admission = *m_spawnMaterialAdmission;
    const ProjectPaths& paths = GetActiveProject().GetPaths();
    std::string error;
    const auto finish = [&](bool failed, const std::string& why)
    {
        if(admission.admissionStarted)
        {
            m_renderer.CancelMaterialAdmission();
        }

        if(m_materialPreparation && admission.ticket)
        {
            m_materialPreparation->Cancel(admission.ticket);
        }

        if(failed)
        {
            giveUp(admission.reference, why);
        }

        m_spawnMaterialAdmission.reset();
    };

    if(++admission.frames > 1200)
    {
        finish(true, "the material admission did not finish");
        return;
    }

    if(!m_materialPreparation)
    {
        m_materialPreparation = std::make_unique<ProjectMaterialPreparationService>(m_texturePreparation);
    }

    if(!admission.ticket)
    {
        const auto status = m_materialPreparation->Request(paths, m_projectAssetRegistry, admission.material,
            scene.GetRuntimeIdentity(), admission.ticket, error);

        if(status != Preparation::Pending && status != Preparation::Retry)
        {
            finish(true, error);
        }

        return;
    }

    if(!admission.candidate)
    {
        auto result = m_materialPreparation->Poll(admission.ticket, paths, m_projectAssetRegistry, scene.GetRuntimeIdentity());

        if(result.status == Preparation::Ready)
        {
            admission.candidate = std::move(result.candidate);
        }
        else if(result.status != Preparation::Pending && result.status != Preparation::Retry)
        {
            finish(true, result.message);
        }

        return;
    }

    admission.admissionStarted = true;
    const auto result = m_renderer.AdvanceMaterialAdmission(*m_materialPreparation, admission.candidate, scene.m_assets, paths,
        m_projectAssetRegistry, runtime);

    if(result.status == Admission::Ready)
    {
        finish(false, {});
    }
    else if(result.status == Admission::Stale)
    {
        // Another table publication superseded this one's table generation: stage it again.
        m_renderer.CancelMaterialAdmission();
        admission.admissionStarted = false;
    }
    else if(result.status != Admission::Pending && result.status != Admission::Retry)
    {
        finish(true, result.message);
    }
}

void Engine::AdvanceThreadCells()
{
    auto* scene = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

    if(!scene || !scene->m_runtime)
    {
        m_threadCells.Reset(nullptr, nullptr);
        return;
    }

    FileSceneRuntime& runtime = *scene->m_runtime;
    // Cells are made and released only at a quiet boundary, as the spawn residency publishes (never while Game Play runs: the
    // scene cannot grow its slots then, and nothing edits a Thread Set).
    const bool mayRestructure = !m_gameRuntime.IsRunning() && !m_spawnResidencyOutstanding && !m_pendingEditorMembership &&
        !m_diagnosticCPUPreparation && !m_diagnosticMeshToken && !m_meshResidencyPublication.HasCandidate() &&
        !m_pendingEditorSceneOperation && !m_pendingMaterialAssignment && !m_pendingIncrementalMaterial &&
        !m_demoSceneManager.HasPendingSceneChange() && !runtime.HasStagedMeshResidency() &&
        MeshResidencyPublication::CanPrepareGeometry(m_renderer, runtime);
    const std::uint64_t structureBefore = runtime.GetScene().GetStructureRevision();
    const std::uint64_t growthsBefore = runtime.GetSlotGrowthCount();
    m_threadCells.Advance(runtime, scene->m_assets, m_renderer, mayRestructure);

    // T-15: the first full dirty check is prepared at the same quiet boundary (extraction here, the compare on a worker), so
    // leaving a large scene does not serialize it on that frame.
    if(mayRestructure)
    {
        runtime.PrepareDirtyCheck();
    }

    if(runtime.GetSlotGrowthCount() != growthsBefore)
    {
        AdoptSlotGrowth(runtime.GetScene(), structureBefore);
        m_editor.AcceptSlotGrowth(*scene, structureBefore);
    }

    const ThreadCellPresenter::Statistics& statistics = m_threadCells.GetStatistics();
    m_editor.SetThreadsStatistics({statistics.sets, statistics.cells, statistics.threads, statistics.triangles,
        statistics.lastGenerationMs});
}

void Engine::AdoptSlotGrowth(const Scene& scene, std::uint64_t structureBefore)
{
    if(structureBefore == m_renderedSceneStructureRevision)
    {
        m_renderedSceneStructureRevision = scene.GetStructureRevision();
    }
}

void Engine::AdvanceSurfaceUV()
{
    auto* scene = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

    if(!scene || !scene->m_runtime)
    {
        m_surfaceUV.Reset();
        m_surfaceUVOutstanding = false;
        return;
    }

    FileSceneRuntime& runtime = *scene->m_runtime;

    // The previous swap batch has finished (published, or rejected and canceled): the presenter sees which objects swapped.
    if(m_surfaceUVOutstanding && !m_diagnosticMeshToken && !m_meshResidencyPublication.HasCandidate())
    {
        m_surfaceUVOutstanding = false;
    }

    // The publication slot is shared with the spawn residency and diagnostics; swaps take it only when both leave it idle.
    bool idle = !m_surfaceUVOutstanding && !m_spawnResidencyOutstanding && !m_pendingEditorMembership &&
        !m_diagnosticCPUPreparation && !m_diagnosticMeshToken && !m_meshResidencyPublication.HasCandidate() &&
        !m_pendingEditorSceneOperation && !m_pendingMaterialAssignment && !m_pendingIncrementalMaterial &&
        !m_demoSceneManager.HasPendingSceneChange() && !runtime.HasStagedMeshResidency() &&
        MeshResidencyPublication::CanPrepareGeometry(m_renderer, runtime);

    // Fairness: with authored residency waiting (a scene still loading its meshes), swaps take every other publication.
    const bool authoredWaiting = m_automaticMeshResidency.enabled && !m_automaticMeshResidency.settled;

    if(idle && authoredWaiting && m_surfaceUVTookLast)
    {
        m_surfaceUVTookLast = false;
        idle = false;
    }

    constexpr std::size_t SwapBatchLimit = 64;
    auto swaps = m_surfaceUV.Advance(runtime, scene->m_assets, &m_projectAssetRegistry, m_renderer, idle, SwapBatchLimit);

    if(swaps.empty())
    {
        return;
    }

    // A swap away from a derived copy leaves the copy to be freed. An incremental candidate would keep the copy's BLAS in the
    // registry and its geometry in the membership, so such a batch builds the membership whole and compacts the registry: the copy
    // then retires with the replaced membership and the catalog frees it once nothing in flight uses it.
    for(const auto& swap : swaps)
    {
        const auto& slots = runtime.GetScene().GetSlots();

        const Mesh* const leaving = swap.selection.runtimeIndex < slots.Count() ?
            slots.GetBinding(swap.selection.runtimeIndex).mesh : nullptr;

        // IsMeshInUse requests the registry compaction for a mesh ray tracing still references (the copy being left is).
        if(leaving && scene->m_assets.FindDerivedMeshBase(leaving) && m_renderer.IsMeshInUse(*leaving))
        {
            break;
        }
    }

    std::string error;
    std::string failedObjectID;
    m_diagnosticMeshToken = runtime.PrepareMeshResidencyBatch(swaps, scene->m_assets, &error, &failedObjectID);

    if(!m_diagnosticMeshToken)
    {
        m_surfaceUV.NoteRefused(failedObjectID);
        Log::Warning("UV tiling swap batch refused: " + error);
        return;
    }

    m_diagnosticRendererLifetime = m_renderer.GetMaterialTableIdentity();
    m_diagnosticMeshReadiness.reset();
    m_surfaceUVOutstanding = true;
    m_surfaceUVTookLast = true;
}

void Engine::AdvanceSpawnResidency()
{
    auto* scene = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

    if(!scene || !scene->m_runtime)
    {
        m_spawnResidencyOutstanding = false;
        m_spawnResidencyPublished = false;
        m_spawnResidencyOverBudget = false;
        m_spawnResidencyBatch.clear();
        return;
    }

    FileSceneRuntime& runtime = *scene->m_runtime;
    runtime.m_runtimeSlotFrame = m_renderer.GetFrameSerial();

    // A new scene session starts with no given-up references and no admission of the previous session's.
    if(scene->GetRuntimeIdentity() != m_spawnResidencyRuntime)
    {
        m_spawnResidencyRuntime = scene->GetRuntimeIdentity();
        m_spawnUnavailableReferences.clear();
        m_spawnResidencyBatchLimit = FileSceneRuntime::MaxMeshResidencyBatch;

        if(m_spawnMaterialAdmission)
        {
            if(m_spawnMaterialAdmission->admissionStarted)
            {
                m_renderer.CancelMaterialAdmission();
            }

            if(m_materialPreparation && m_spawnMaterialAdmission->ticket)
            {
                m_materialPreparation->Cancel(m_spawnMaterialAdmission->ticket);
            }

            m_spawnMaterialAdmission.reset();
        }
    }

    PruneSpawnResidency(runtime);
    auto& awaiting = runtime.GetRuntimeSlotsAwaitingMesh();

    // The previous spawn batch has finished (published, or rejected and canceled): the slots it did not draw count an attempt.
    if(m_spawnResidencyOutstanding && !m_diagnosticMeshToken && !m_meshResidencyPublication.HasCandidate())
    {
        m_spawnResidencyOutstanding = false;
        const std::size_t previousLimit = m_spawnResidencyBatchLimit;
        // An over-budget batch of several slots is retried in halves; only a single slot that cannot fit counts attempts.
        const bool split = m_spawnResidencyOverBudget && m_spawnResidencyBatch.size() > 1;

        if(split)
        {
            m_spawnResidencyBatchLimit = (std::max<std::size_t>)(m_spawnResidencyBatch.size() / 2, 1);
        }
        else if(m_spawnResidencyPublished)
        {
            m_spawnResidencyBatchLimit = (std::min)(m_spawnResidencyBatchLimit * 2, FileSceneRuntime::MaxMeshResidencyBatch);
        }

        if(m_spawnResidencyBatchLimit != previousLimit)
        {
            Log::Info("Spawn residency: batch limit " + std::to_string(previousLimit) + " -> " +
                std::to_string(m_spawnResidencyBatchLimit) + (split ? " (BLAS work budget)." : " (published)."));
        }

        m_spawnResidencyOverBudget = false;

        for(auto& entry : awaiting)
        {
            const bool inBatch = std::ranges::find(m_spawnResidencyBatch, std::make_pair(entry.slot, entry.entity)) !=
                m_spawnResidencyBatch.end();

            if(inBatch && !split && !m_spawnResidencyDisplaced && ++entry.attempts == 3)
            {
                Log::Warning("Spawned entity in render slot " + std::to_string(entry.slot) +
                    " was not drawn after three residency publications; it stays undrawn.");
            }
        }

        m_spawnResidencyPublished = false;
        m_spawnResidencyDisplaced = false;
        m_spawnResidencyBatch.clear();
    }

    const bool idle = !m_spawnResidencyOutstanding && !m_pendingEditorMembership && !m_diagnosticCPUPreparation &&
        !m_diagnosticMeshToken && !m_meshResidencyPublication.HasCandidate() && !m_pendingEditorSceneOperation &&
        !m_pendingMaterialAssignment && !m_pendingIncrementalMaterial && !m_demoSceneManager.HasPendingSceneChange() &&
        !runtime.HasStagedMeshResidency() && MeshResidencyPublication::CanPrepareGeometry(m_renderer, runtime);

    if(!awaiting.empty())
    {
        AdvanceSpawnPrerequisites(*scene, idle);
    }

    if(awaiting.empty() || !idle)
    {
        return;
    }

    // Fairness (coordinator): with authored residency waiting, spawns take at most every other publication.
    const bool authoredWaiting = m_automaticMeshResidency.enabled && !m_automaticMeshResidency.settled;

    if(authoredWaiting && m_spawnResidencyTookLast)
    {
        m_spawnResidencyTookLast = false;
        ++m_spawnResidencyYields;
        return;
    }

    std::vector<FileSceneRuntime::MeshResidencyRequest> batch;
    std::vector<std::pair<RenderObjectID, Ecs::Entity>> members;
    {
        const FileSceneAssetCatalog::ValidationPass validationPass(scene->m_assets);

        for(const auto& entry : awaiting)
        {
            if(!entry.bound || entry.attempts >= 3 || batch.size() >= m_spawnResidencyBatchLimit)
            {
                continue;
            }

            std::string error;
            const auto selection = runtime.GetRuntimeSlotMetadata(entry.slot, &error);

            if(!selection || selection->entity != entry.entity)
            {
                continue;
            }

            // 9c-4: resident meshes only (9c-5 brings the others in).
            Mesh* retained = scene->m_assets.FindRetainedMesh(selection->meshReference);
            const auto candidate = retained ?
                scene->m_assets.DescribeMeshResidencyCandidate(selection->meshReference, *retained, &error) : std::nullopt;

            if(!candidate)
            {
                continue;
            }

            batch.push_back({*selection, *candidate});
            members.emplace_back(entry.slot, entry.entity);
        }
    }

    if(batch.empty())
    {
        return;
    }

    std::string error;
    std::string failedObjectID;
    m_diagnosticMeshToken = runtime.PrepareMeshResidencyBatch(batch, scene->m_assets, &error, &failedObjectID);

    if(!m_diagnosticMeshToken)
    {
        // A batch entry is refused (its slot counts an attempt); the rest retry next frame.
        for(auto& entry : awaiting)
        {
            const auto metadata = runtime.GetRuntimeSlotMetadata(entry.slot);

            if(metadata && metadata->entity == entry.entity && metadata->objectID == failedObjectID)
            {
                ++entry.attempts;
            }
        }

        Log::Warning("Spawn residency batch refused: " + error);
        return;
    }

    m_diagnosticRendererLifetime = m_renderer.GetMaterialTableIdentity();
    m_diagnosticMeshReadiness.reset();
    m_spawnResidencyOutstanding = true;
    m_spawnResidencyTookLast = true;
    m_spawnResidencyBatch = std::move(members);
    StreamingTelemetry::Add(StreamingTelemetry::Metric::SpawnResidencyBatches, 1);
}

void Engine::AdvanceAutomaticMeshResidency()
{
    const StreamingTelemetry::Scope streamingTiming(StreamingTelemetry::Metric::ResidencyAdvanceNs);
    if(m_pendingEditorMembership) return;
    auto& scheduler = m_automaticMeshResidency;

    if (!scheduler.enabled)
    {
        return;
    }

    auto* scene = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

    if (!scene || (!scene->IsMetadataOnlyActivation() && scene->GetRuntimeIdentity() != m_levelResidencyRuntime) ||
        scene->GetRuntimeIdentity() != scheduler.runtimeIdentity)
    {
        scheduler = {};
        return;
    }

    // Mesh loading P0 diagnostics: a frame whose advance exceeds 30 ms logs its parts.
    struct SlowAdvance
    {
        MeshLoadTiming::Clock::time_point start = MeshLoadTiming::Clock::now();
        double uploads = 0.0, poll = 0.0, integrate = 0.0;
        ~SlowAdvance()
        {
            const double total = std::chrono::duration<double, std::milli>(MeshLoadTiming::Clock::now() - start).count();

            if (MeshLoadTiming::Enabled() && total > 30.0)
            {
                MeshLoadTiming::Log("slowadvance|totalMs=" + std::to_string(total) + "|uploadsMs=" + std::to_string(uploads) +
                    "|pollMs=" + std::to_string(poll) + "|integrateMs=" + std::to_string(integrate));
            }
        }
    } slowAdvance;

    // S0.8B: publish geometry whose deferred copies were submitted by an earlier frame.
    {
        const MeshLoadTiming::AddScope timing(slowAdvance.uploads);
        scene->m_assets.PollMeshUploads(m_renderer);
        scene->m_assets.HoldMeshSources(m_streamAroundCamera || m_worldPlay);
    }
    // S0.4: keep prefetched imports moving every frame (integration itself waits for the idle boundary below).
    {
        const MeshLoadTiming::AddScope timing(slowAdvance.poll);
        PollMeshImportPrefetch(*scene);
    }

    // Mesh loading P2: keep the scene's imports requested ahead of the scheduler every frame, not only when it waits on one,
    // so the pool never idles while batches publish.
    if (!scheduler.settled && m_meshImportPrefetchRuntime == scene->GetRuntimeIdentity())
    {
        PrefetchMeshImports(*scene, nullptr);
    }

    const bool outstanding = m_diagnosticCPUPreparation || m_diagnosticMeshToken ||
        m_meshResidencyPublication.HasCandidate();

    if (!scheduler.settled)
    {
        ++scheduler.frames;

        if (!outstanding)
        {
            ++scheduler.idleFrames;
        }
    }

    ReportAutomaticResidencyGate(scheduler.settled ? nullptr : GetAutomaticResidencyGate(*scene->m_runtime));

    if (m_diagnosticCPUPreparation || m_diagnosticMeshToken || m_meshResidencyPublication.HasCandidate() ||
        m_pendingEditorSceneOperation || m_pendingMaterialAssignment || m_pendingIncrementalMaterial ||
        m_demoSceneManager.HasPendingSceneChange() ||
        !MeshResidencyPublication::CanPrepareGeometry(m_renderer, *scene->m_runtime))
    {
        return;
    }

    const auto now = std::chrono::steady_clock::now();

    if (now < scheduler.retryAfter)
    {
        return;
    }

    // S0.4: completed import prefetches become catalog-retained here, while no residency transaction is outstanding.
    {
        const MeshLoadTiming::AddScope timing(slowAdvance.integrate);
        IntegrateMeshImportPrefetch(*scene);
    }

    const auto& objects = scene->GetScene().GetSlots();
    const auto revision = scene->GetScene().GetStructureRevision();

    if (revision != scheduler.structureRevision)
    {
        scheduler.cursor = 0;
        scheduler.pending.Clear();
        scheduler.slotsScanned = false;
        scheduler.settled = false;
        scheduler.structureRevision = revision;
        scheduler.failures.clear();
        std::vector<FileSceneRuntime::MeshObject> meshes;
        scene->m_runtime->CollectMeshObjects(meshes);
        scheduler.eligible = meshes.size();
    }

    // Settled with no recorded failure, every object with a mesh reference is resident. Only a structure change (handled above),
    // a document edit, a binding change or a residency change can create new work, so an unchanged state skips the rescan and
    // its validation passes. Recorded failures keep the periodic rescan, which notices a changed source.
    const std::array<std::uint64_t, 3> runtimeState{scene->m_runtime->GetFileScene().GetEditRevision(),
        scene->m_runtime->GetValidityEpoch(), scene->m_runtime->GetResidencyRevision()};

    if (scheduler.cursor == 0 && scheduler.pending.Empty())
    {
        if (scheduler.settled && scheduler.failures.empty() && runtimeState == scheduler.scannedState)
        {
            return;
        }

        if (scheduler.settled || !scheduler.slotsScanned)
        {
            scheduler.scanStartState = runtimeState;
            scheduler.slotsScanned = false;
        }
    }

    // Unreachable for an admitted scene: document validation enforces MaximumSceneObjects for flat and hierarchical scenes alike
    // (M3.5), and the candidate bound equals it (asserted in SceneMembershipPublication). Kept so a larger runtime can never
    // reach the renderer's candidate bound unreported.
    if (objects.size() > RayTracingSceneResources::MaxCandidateObjects)
    {
        Log::Error("Automatic mesh residency stopped: the scene has " + std::to_string(objects.size()) +
            " objects, above the renderer candidate bound of " + std::to_string(RayTracingSceneResources::MaxCandidateObjects) + ".");
        scheduler.enabled = false;
        return;
    }

    StreamingTelemetry::PhaseClock gatherClock;

    // Scan cheap resident indices in bounded batches, gathering pending objects
    // whose geometry is built-in or already catalog-retained (verified under a
    // pin). The first object that needs a worker import is requested alone
    // through the existing path; once imported, its later instances batch.
    size_t limit = (std::min)(scheduler.batchLimit, FileSceneRuntime::MaxMeshResidencyBatch);

    if (ResidencyPacing::OverlapEnabled())
    {
        if (!m_residencyDepth.Admit(m_renderer.GetMembershipCandidatesInFlight()))
        {
            return; // The GPU is behind: this frame adds nothing.
        }

        if (!FixedResidencyBatch())
        {
            const double budget = scheduler.opening || IsLoadingScreenShown() ?
                (std::max)(m_residencyBudgetMilliseconds, ResidencyBulkStageBudgetMilliseconds()) : m_residencyBudgetMilliseconds;
            limit = (std::min)(limit, m_residencyCost.BatchFor(budget, FileSceneRuntime::MaxMeshResidencyBatch));
        }
    }

    // Bounded per-frame scan, wide enough that resident objects interleaved in
    // the scene do not cut a full batch short.
    const size_t scanBudget = (std::max)(std::size_t{32}, 4 * limit);
    // W6.4: the geometry a batch adds to the BLAS registry (index count of meshes it is the first to make resident) is bounded,
    // so many or unusually large unique meshes spread over batches. A batch always takes its first object (no starvation).
    std::set<const Mesh*> newGeometry;
    std::size_t newGeometryIndices = 0;
    std::vector<FileSceneRuntime::MeshResidencyRequest> batch;
    const FileSceneAssetCatalog::ValidationPass validationPass(scene->m_assets);
    // S0.3: the scan's per-object metadata lookups share one whole-scene validation. The scan reads the runtime only (catalog
    // lookups touch assets, not the document); the pass ends before any request or batch is submitted.
    std::optional<FileSceneRuntime::MetadataValidationPass> metadataPass(std::in_place, std::as_const(*scene->m_runtime));
    // S0.7A: one catalog validation pass for the scan's describes, so each source is resolved and hashed once per scan
    // instead of once per object. Describe is read-only; the pass ends with the metadata pass, before any request, prefetch
    // or batch can change the catalog.
    std::optional<FileSceneAssetCatalog::ValidationPass> catalogPass(std::in_place, scene->m_assets);

    // Objects whose new acceleration structure does not fit into this frame; they go back in front of their level.
    struct Deferred
    {
        ResidencyOrder& pending;
        std::vector<std::pair<std::size_t, RenderObjectID>> objects;

        void Return()
        {
            for (const auto& [level, slot] : objects | std::views::reverse)
            {
                pending.Return(level, slot);
            }

            objects.clear();
        }

        ~Deferred()
        {
            Return();
        }
    } deferred{scheduler.pending, {}};
    constexpr std::size_t MaximumDeferred = 4;
    const bool bulk = scheduler.opening || IsLoadingScreenShown();
    const bool budgetsTriangles = !bulk && ResidencyPacing::OverlapEnabled() && ResidencyPacing::MaximumTrianglesPerFrame() > 0;

    if (!scheduler.pending.Empty())
    {
        scheduler.pending.Choose([&](std::size_t level)
        {
            const auto& reports = m_levelStreaming.Reports();
            return level < reports.size() ? reports[level].distance : -1.0f;
        });
    }

    const auto scanLeft = [&]
    {
        return !scheduler.pending.Empty() || (!scheduler.slotsScanned && scheduler.cursor < objects.size());
    };
    const auto advance = [&]
    {
        if (scheduler.pending.Empty())
        {
            ++scheduler.cursor;
        }
        else
        {
            scheduler.pending.PopFront();
        }
    };

    for (size_t scanned = 0; scanned < scanBudget && scanLeft() && batch.size() < limit; ++scanned)
    {
        const auto index = scheduler.pending.Empty() ? scheduler.cursor : scheduler.pending.Front();

        // ECS phase 6: a deleted object's slot (tombstoned or free) presents nothing to make resident. ECS phase 9 (9c-3): nor
        // does a runtime slot for this scan (it has no authored metadata; a spawn requests its own residency, keyed by its slot):
        // without the skip, a mesh-less runtime slot in the scan window would stall the scan as "metadata unavailable".
        // An object can be both listed and met by the scan over all slots.
        const bool gathered = std::ranges::any_of(batch, [index](const FileSceneRuntime::MeshResidencyRequest& request)
        {
            return request.selection.runtimeIndex == index;
        });

        if (gathered || index >= objects.size() || objects[index].GetMesh() || !scene->GetScene().IsSlotLive(index) ||
            scene->GetScene().IsRuntimeSlot(index))
        {
            advance();
            continue;
        }

        std::string error;
        const auto selection = scene->GetObjectMetadata(index, &error);

        if (!selection)
        {
            if (!batch.empty())
            {
                break; // Submit what was gathered; this object is rescanned next.
            }

            const auto message = "Automatic discovery metadata is unavailable: " + error;

            if (scheduler.backpressure != message)
            {
                Log::Warning(message);
                scheduler.backpressure = message;
            }

            scheduler.retryAfter = now + std::chrono::seconds(1);
            return;
        }

        if (selection->meshReference.empty() || IsTerminalAutomaticFailure(*selection))
        {
            advance();
            continue;
        }

        // S0.8B: geometry whose copies are not yet submitted joins a later batch; the scan resumes here next frame.
        if (scene->m_assets.IsMeshUploadPending(selection->meshReference))
        {
            break;
        }

        // An object attributed in a rejected batch is retried alone, so the
        // objects gathered with it are not held back by it again.
        const bool isolated = selection->objectID == scheduler.isolate;

        if (isolated && !batch.empty())
        {
            break;
        }

        const auto candidate = DescribeSynchronousMeshCandidate(*scene, *selection);

        if (!candidate)
        {
            if (!batch.empty())
            {
                break;
            }

            // S0.4: an FBX import that can be prefetched is waited for here (with further imports queued behind it); once
            // retained it publishes in a batch. Anything else keeps the single-request path below.
            catalogPass.reset();

            if (PrefetchMeshImports(*scene, &*selection))
            {
                scheduler.settled = false;
                return;
            }

            advance();
            scheduler.isolate.clear();
            std::erase_if(scheduler.failures, [&](const auto& saved)
            {
                return saved.selection.objectID == selection->objectID;
            });
            scheduler.settled = false;
            ++scheduler.requests;
            StreamingTelemetry::Add(StreamingTelemetry::Metric::ResidencySingleRequests, 1);
            catalogPass.reset();
            metadataPass.reset();
            BeginMeshResidencyRequest(*selection, true);
            return;
        }

        if (candidate->mesh && !newGeometry.contains(candidate->mesh) && !m_renderer.HasStableBLAS(candidate->mesh))
        {
            const std::size_t indices = candidate->mesh->GetIndexCount();

            if (budgetsTriangles && !m_residencyTriangles.Allows(indices / 3))
            {
                // Objects behind it that only need meshes already built still go out in this frame.
                deferred.objects.emplace_back(scheduler.pending.Empty() ? ResidencyOrder::NoLevel : scheduler.pending.FrontLevel(), index);
                advance();

                if (isolated || deferred.objects.size() >= MaximumDeferred)
                {
                    break;
                }

                continue;
            }

            newGeometryIndices += indices;

            if (!budgetsTriangles && !batch.empty() && newGeometryIndices > ResidencyNewGeometryBudget() / (bulk ? 1 : 30))
            {
                break; // This object starts the next batch.
            }

            newGeometry.insert(candidate->mesh);

            if (budgetsTriangles)
            {
                m_residencyTriangles.Spend(indices / 3);
            }
        }

        std::erase_if(scheduler.failures, [&](const auto& saved)
        {
            return saved.selection.objectID == selection->objectID;
        });
        batch.push_back({*selection, *candidate});
        advance();

        if (isolated)
        {
            scheduler.isolate.clear();
            break;
        }
    }

    deferred.Return();
    catalogPass.reset();
    metadataPass.reset(); // Before staging mutates the runtime.

    if (!batch.empty())
    {
        gatherClock.Total(StreamingTelemetry::Sample::ResidencyGather);
        scheduler.settled = false;
        ++scheduler.requests;
        SubmitAutomaticResidencyBatch(*scene, batch);
        return;
    }

    if (scanLeft())
    {
        return;
    }

    if (!scheduler.settled)
    {
        const auto elapsed = std::chrono::duration<double, std::milli>(now - scheduler.activated).count();
        Log::Info("Automatic mesh residency settled: session=" + std::to_string(scheduler.runtimeIdentity) +
            ", eligible=" + std::to_string(scheduler.eligible) +
            ", published=" + std::to_string(scheduler.published) + ", already-resident=" + std::to_string(scheduler.initiallyResident) +
            ", terminal failures=" + std::to_string(scheduler.failures.size()) + ", canceled/stale=" +
            std::to_string(scheduler.stale) + ", outstanding=0, elapsed=" + std::to_string(elapsed) + " ms.");

        const auto toLast = scheduler.published ? std::chrono::duration<double, std::milli>(
            scheduler.lastPublished - scheduler.activated).count() : 0.0;
        const auto perObject = scheduler.published ?
            static_cast<double>(scheduler.frames) / static_cast<double>(scheduler.published) : 0.0;
        const auto frameTime = scheduler.frames ? elapsed / static_cast<double>(scheduler.frames) : 0.0;
        Log::Info("Automatic mesh residency streaming stats: frames=" + std::to_string(scheduler.frames) +
            ", idle frames=" + std::to_string(scheduler.idleFrames) + ", requests=" + std::to_string(scheduler.requests) +
            ", worker-pending frames=" + std::to_string(scheduler.workerPendingFrames) +
            ", publication attempts=" + std::to_string(scheduler.publicationAttempts) +
            ", batches published=" + std::to_string(scheduler.batchesPublished) +
            ", frames/published=" + std::to_string(perObject) + ", mean frame=" + std::to_string(frameTime) +
            " ms, last publication at=" + std::to_string(toLast) + " ms.");

        for (const auto& [reason, count] : scheduler.retries)
        {
            Log::Info("  publication retry x" + std::to_string(count) + ": " + reason);
        }

        MeshLoadTiming::ReportHashedBytes("settled");

        scheduler.settled = true;

        if (std::exchange(scheduler.opening, false))
        {
            // The opening's large batches say nothing about what fits beside a running game.
            scheduler.adaptiveLimit = scheduler.batchLimit = MinimumStreamingBatch;
        }
    }

    // Low-frequency discovery resumes to notice binding/source changes after
    // settlement. No import retry occurs for an unchanged recorded failure.
    scheduler.scannedState = scheduler.scanStartState;
    scheduler.cursor = 0;
    scheduler.slotsScanned = true;
    scheduler.retryAfter = now + std::chrono::seconds(1);
}

void Engine::CookEffectiveEnvironment(SceneDocument& document) const
{
    if(document.kind != SceneKind::Local || document.owningWorld.empty())
    {
        return;
    }

    // The World is read as a document only, as FileBackedDemoScene::ReadEnvironmentWorld reads it for the Editor preview.
    std::optional<SceneDocument> world;
    std::string worldProblem;
    const std::optional<AssetID> worldID = AssetID::Parse(document.owningWorld);
    const AssetRecord* record = worldID ? m_projectAssetRegistry.Find(*worldID) : nullptr;

    if(!record || record->type != AssetType::Scene)
    {
        worldProblem = "The owning World " + document.owningWorld + " is not a registered scene.";
    }
    else
    {
        SceneDocument loaded;
        std::string error;

        if(LoadSceneDocument(GetActiveProject().GetRoot() / record->relativePath, loaded, &error))
        {
            world = std::move(loaded);
        }
        else
        {
            worldProblem = "The owning World " + record->relativePath.generic_string() + " is not a valid scene: " + error;
        }
    }

    // The scene's own stored values, to name the groups the World changes in the log.
    EffectiveSceneEnvironment stored;
    stored.skyType = document.skyType;
    stored.physicalSky = document.physicalSky;
    stored.environmentReference = document.environmentReference;
    stored.lightingSettings = document.lightingSettings;
    stored.environmentalHaze = document.environmentalHaze;
    stored.mistRendering = document.mistRendering;
    stored.airEnvironment = document.airEnvironment;
    stored.airSimulation = document.airSimulation;
    stored.weather = document.weather;

    const EffectiveSceneEnvironment effective = ResolveSceneEnvironment(document, world ? &*world : nullptr,
        worldProblem);
    const SceneEnvironmentOverrides overrides = document.environmentOverrides;
    StoreEnvironment(document, effective);
    document.environmentOverrides = SceneEnvironmentOverrides{};

    if(effective.source == EffectiveSceneEnvironment::Source::InvalidWorld)
    {
        Log::Warning("Build Game: " + effective.worldProblem + " The startup scene's inherited environment groups are "
            "cooked with the Engine defaults, as the Editor shows them.");
    }
    else if(!(overrides == SceneEnvironmentOverrides{}))
    {
        Log::Info("Build Game: the startup scene inherits environment groups from World '" + effective.worldName +
            "'; the game is cooked with the effective environment the Editor shows" +
            (DescribeEnvironmentDifferences(stored, effective).empty() ? std::string(".") : " (" +
            DescribeEnvironmentDifferences(stored, effective) + " differ from the scene's own values)."));
    }
}

bool Engine::StartBuildGame(BuildGame::Settings settings, std::string& error, bool saveStartupScene,
    bool* startupSceneUnsaved)
{
    if(startupSceneUnsaved)
    {
        *startupSceneUnsaved = false;
    }

    if(m_startup.mode != EngineStartup::Mode::Editor || !m_activeProject)
    {
        error = "Build Game is an editor-only authoring operation.";
        return false;
    }

    if(m_buildGame.Poll().busy)
    {
        error = "A game build is already running.";
        return false;
    }

    if(m_projectOwnershipLost)
    {
        error = "Project ownership could not be verified; Build Game is disabled. Retry or close the Editor.";
        return false;
    }

    // PS.4: the last successfully saved Project Settings; a draft is never saved or packaged here.
    ProjectSettings projectSettings;

    if(!PackagedRenderingSettings::SelectBuildSource(GetActiveProject().GetProjectSettings(), projectSettings, error))
    {
        return false;
    }

    if(m_editor.HasUnsavedProjectSettings())
    {
        Log::Info("Build Game packages the saved Project Settings; unsaved Project Settings changes are not included.");
    }

    const bool sceneOperationPending = m_demoSceneManager.HasPendingSceneChange() || m_pendingMaterialAssignment ||
        m_pendingSceneObjectCreation || m_pendingSceneObjectDeletion || m_pendingSceneObjectRestoration ||
        m_pendingEditorSceneOperation || m_editor.HasBlockingMaterialOperation() ||
        m_editor.HasBlockingObjectCreation() || m_editor.HasPendingSceneHistoryOperation();

    if(sceneOperationPending)
    {
        error = "Finish pending scene operations and save/discard working material edits before building.";
        return false;
    }

    if(!BuildGame::ValidateTitle(settings.title, error))
    {
        return false;
    }

    BuildStartupScene startup;

    if(!ResolveBuildStartupScene(startup, error))
    {
        return false;
    }

    const auto startupText = startup.path.u8string();
    const std::string startupName(startupText.begin(), startupText.end());

    // The build reads the saved file. Unsaved edits of the active startup scene are refused unless
    // the user chose to save them first; an unrelated active scene's dirty state does not matter.
    if(startup.activeOwner)
    {
        bool dirty = false;

        if(!startup.activeOwner->CheckUnsavedChanges(dirty, &error))
        {
            return false;
        }

        if(dirty && !saveStartupScene)
        {
            if(startupSceneUnsaved)
            {
                *startupSceneUnsaved = true;
            }

            error = "The startup scene " + startupName + " has unsaved changes. Save it, or choose Save Scene and "
                "Build; unsaved edits are never packaged.";
            return false;
        }

        if(dirty && SaveEditorScene(*startup.activeOwner, false) != SceneSaveResult::Saved)
        {
            error = m_sceneOperationError.empty() ?
                "Saving the startup scene was canceled; the build did not start." :
                "Saving the startup scene failed; the build did not start: " + m_sceneOperationError;
            return false;
        }
    }

    SceneDocument document;

    if(!LoadSceneDocument(startup.path, document, &error))
    {
        error = "Cannot read the startup scene " + startupName + ": " + error;
        return false;
    }

    if(document.id.empty())
    {
        error = "The startup scene " + startupName + " has no persistent identity.";
        return false;
    }

    // ECS phase 9 (9g-4): a World startup scene packages the World and every Local Level, from their saved files. A member Local
    // Level open on its own with unsaved edits is saved first when the user chose to save (as the startup scene itself is above),
    // otherwise the build is refused; an open World's own documents were handled above (Save = Save All).
    std::vector<BuildGame::LevelSource> locals;
    std::optional<SceneDocument> composite;

    if(document.kind == SceneKind::World)
    {
        auto* active = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

        if(active && active != startup.activeOwner && !active->IsArchiveActivation() && !active->GetCompositeWorld() &&
            !active->IsUnsaved())
        {
            const auto member = std::ranges::find_if(document.members, [&](const SceneMembership& candidate)
            {
                const auto id = AssetID::Parse(candidate.level);
                const auto* record = id ? m_projectAssetRegistry.Find(*id) : nullptr;
                return record && ProjectAssetRegistry::PathsEqual(GetActiveProject().GetRoot() / record->relativePath,
                    active->GetScenePath());
            });
            bool dirty = false;

            if(member != document.members.end())
            {
                if(!active->CheckUnsavedChanges(dirty, &error))
                {
                    return false;
                }

                if(dirty && !saveStartupScene)
                {
                    if(startupSceneUnsaved)
                    {
                        *startupSceneUnsaved = true;
                    }

                    error = "The open Local Level " + ProjectPathText(active->GetScenePath()) + " of the startup World " + startupName +
                        " has unsaved changes. Save it, or choose Save Scene and Build; unsaved edits are never packaged.";
                    return false;
                }

                if(dirty && SaveEditorScene(*active, false) != SceneSaveResult::Saved)
                {
                    error = m_sceneOperationError.empty() ? "Saving the open Local Level was canceled; the build did not start." :
                        "Saving the open Local Level failed; the build did not start: " + m_sceneOperationError;
                    return false;
                }
            }
        }

        CompositeWorld world;

        if(!ProjectCompositeWorld::Load(GetActiveProject().GetPaths(), m_projectAssetRegistry, startup.path, world, error))
        {
            error = "The startup World " + startupName + " cannot be packaged: " + error;
            return false;
        }

        for(std::size_t index = 0; index < world.localSources.size(); ++index)
        {
            const CompositeWorldSource& source = world.localSources[index];
            locals.push_back({*AssetID::Parse(document.members[index].level), source.document, source.relativePath});
        }

        document = world.worldSource.document;
        composite = std::move(world.document);
        Log::Info("Build Game startup World: " + startupName + " with " + std::to_string(locals.size()) + " Local Level(s)" +
            (startup.configured ? " (configured in the project manifest)." : " (active saved scene fallback)."));
    }
    else
    {
        if(!ValidateSceneKindOpenable(document, &error))
        {
            error = "Cannot read the startup scene " + startupName + ": " + error;
            return false;
        }

        Log::Info("Build Game startup scene: " + startupName +
            (startup.configured ? " (configured in the project manifest)." : " (active saved scene fallback)."));
        CookEffectiveEnvironment(document);
    }

    BuildGame::Request request{std::move(settings), std::move(document), m_projectAssetRegistry,
        GetActiveProject().GetRoot(), WindowsWindow::GetExecutableDirectory() / "assets" / "Shaders",
        EditorDistributionPaths::RuntimeDirectory(), std::move(projectSettings), std::move(locals), std::move(composite)};
    Log::Info("Build Game rendering settings: " +
        std::string(ToSerializedName(request.projectSettings.rendering.lightingMode)) + " lighting, " +
        std::string(ToSerializedName(request.projectSettings.rendering.toneMapper)) + " tonemapper (saved Project Settings).");
    return m_buildGame.Start(std::move(request), error);
}


std::optional<EditorColliderOverlay> Engine::CaptureEditorColliderOverlayForFrame(const FileSceneRuntime* runtime, bool editableScene) const
{
    // Skip construction and capture entirely when hidden. Simulation/presentation still run normally.
    // Only the Editor frame of an editable scene or World captures; packaged and archive frames never do.
    const bool collidersVisible = m_editor.ArePhysicsCollidersVisible();
    const bool frustaVisible = m_editor.AreCameraFrustaVisible();
    const bool lightWireframesVisible = m_editor.AreLightWireframesVisible();
    const bool airMotorWireframesVisible = m_editor.AreAirMotorWireframesVisible();

    if((!collidersVisible && !frustaVisible && !lightWireframesVisible && !airMotorWireframesVisible) || !runtime || !editableScene)
    {
        return std::nullopt;
    }
    EditorColliderOverlay capturedOverlay;
    std::string captureError;

    if(collidersVisible)
    {
        // Controller markers use only diagnostics published with the presented poses.
        const auto* characterDiagnostics = m_physicsSimulation.GetPublishedCharacterDiagnostics();
        std::span<const Physics::CharacterControllerDiagnostics> controllers;
        if(characterDiagnostics)
        {
            controllers = characterDiagnostics->controllers;
        }
        if(!runtime->CaptureEditorColliderOverlay(m_renderer, capturedOverlay, captureError, controllers))
        {
            // Colliders and frusta are independent: a collider failure never hides valid frusta.
            capturedOverlay = {};
        }
    }

    if(frustaVisible)
    {
        Renderer::FinalSceneImage image{};
        const auto& selected = m_editor.GetSelectedObjects();
        const bool selectionCurrent = m_editor.GetSelectionStructureRevision() == runtime->GetScene().GetStructureRevision();
        std::vector<std::string> rejected;

        if(m_renderer.TryGetFinalSceneImage(image) &&
            runtime->CaptureEditorCameraFrusta(m_renderer, capturedOverlay, image.width, image.height,
                selectionCurrent ? std::span<const size_t>(selected) : std::span<const size_t>{}, rejected, captureError))
        {
            ReportCameraFrustumOmissions(rejected);
        }
    }

    if(lightWireframesVisible)
    {
        const auto& selected = m_editor.GetSelectedObjects();
        const bool selectionCurrent = m_editor.GetSelectionStructureRevision() == runtime->GetScene().GetStructureRevision();
        std::vector<std::string> rejected;

        // Independent of colliders and frusta: a failure here never hides them.
        if(runtime->CaptureEditorLightWireframes(m_renderer, capturedOverlay,
            selectionCurrent ? std::span<const size_t>(selected) : std::span<const size_t>{}, rejected, captureError))
        {
            ReportLightOmissions(rejected, "Light wireframe omitted", m_lightWireframeOmissions);
        }
    }

    // AIR.3: independent of the other overlays; an omitted motor is named once in the log. AIR.4F: with the Mist Emitters too.
    if(airMotorWireframesVisible)
    {
        const auto& selected = m_editor.GetSelectedObjects();
        const bool selectionCurrent = m_editor.GetSelectionStructureRevision() == runtime->GetScene().GetStructureRevision();
        std::vector<std::string> rejected;

        if(!runtime->CaptureEditorAirMotorWireframes(m_renderer, capturedOverlay,
            selectionCurrent ? std::span<const size_t>(selected) : std::span<const size_t>{}, rejected, captureError))
        {
            rejected.clear();
        }
    }

    if(capturedOverlay.scene == 0)
    {
        return std::nullopt;
    }

    return capturedOverlay;
}

SceneLightingSnapshot Engine::CaptureSceneLightingForFrame(const FileSceneRuntime& runtime) const
{
    // A by-value copy (verification harnesses edit theirs): revision 0, so a modified copy is never mistaken for the
    // shared snapshot it came from.
    SceneLightingSnapshot snapshot = *CaptureSharedSceneLightingForFrame(runtime);
    snapshot.revision = 0;
    return snapshot;
}

std::uint32_t Engine::RegisterDecalSpawnTemplate(const FileSceneRuntime::RuntimeDecalSpawn& base)
{
    m_decalSpawnTemplates.push_back(base);
    return static_cast<std::uint32_t>(m_decalSpawnTemplates.size() - 1);
}

void Engine::ClearDecalSpawnTemplates()
{
    m_decalSpawnTemplates.clear();
}

void Engine::SpawnQueuedDecals(FileBackedDemoScene* scene)
{
    std::uint32_t overflowed = 0;
    m_renderer.TakeDecalSpawnRequests(m_decalSpawnRequests, overflowed);
    m_decalSpawnStatistics.overflowed += overflowed;

    if(m_decalSpawnRequests.empty() || !scene || !scene->m_runtime)
    {
        m_decalSpawnStatistics.refused += m_decalSpawnRequests.size();
        return;
    }

    FileSceneRuntime& runtime = *scene->m_runtime;

    for(const GPUDecalSpawnRequest& request : m_decalSpawnRequests)
    {
        // Each request: its template, its box, and the level holding its position (none loaded there: refused).
        const Vector3 position(request.position[0], request.position[1], request.position[2]);
        const Vector3 normal(request.normal[0], request.normal[1], request.normal[2]);
        const std::optional<std::uint32_t> owner = AccumulationOwnerAt(runtime, {position.x, position.y, position.z});

        if(request.templateID >= m_decalSpawnTemplates.size() || !owner)
        {
            ++m_decalSpawnStatistics.refused;
            continue;
        }

        FileSceneRuntime::RuntimeDecalSpawn spawn = m_decalSpawnTemplates[request.templateID];
        spawn.owner = *owner;
        spawn.lifetime *= std::isfinite(request.lifetimeScale) ? (std::max)(request.lifetimeScale, 0.0f) : 1.0f;

        if(!FileSceneRuntime::RuntimeDecalWorld(position, normal, request.size, request.rotation, spawn.world) ||
            runtime.SpawnRuntimeDecal(spawn) == 0)
        {
            ++m_decalSpawnStatistics.refused;
            continue;
        }

        ++m_decalSpawnStatistics.spawned;
    }
}

void Engine::PublishSceneMatter(FileBackedDemoScene* scene, const std::optional<WindFrameRequest>& wind, bool paused)
{
    if(!MatterSystem::EnabledByEnvironment())
    {
        return;
    }

    MatterFrameInput frame;

    if(scene)
    {
        scene->CaptureSceneMatter(frame);
    }

    // At most a tenth of a second a frame (a hitch must not throw the particles through walls).
    frame.deltaSeconds = paused ? 0.0f : static_cast<float>((std::min)(m_time.GetDeltaTime(), 0.1));
    frame.ambientWind = wind ? wind->ambientVelocity : Vector3{0.0f, 0.0f, 0.0f};
    frame.ambientTemperature = m_airRequest.solver.ambientTemperature;
    // MP1: the gusts drive the sub-grid turbulence; the Weather's surface humidity the droplets' evaporation (else a mild 0.6).
    frame.gustStrength = wind ? wind->gustStrength : 0.0f;
    frame.humidity = m_weatherAmbient ? std::clamp(m_weatherAmbient->relativeHumidity, 0.0f, 1.0f) : 0.6f;
    // MP4: surfaces change only in an accumulation session (Play, a packaged game); impact marks need their decal templates.
    // Test hook (verification runs only; read once): ENGINE_MATTER_TEST_SESSION=1 starts a session in the Editor so a run without
    // Play exercises the surface writes (the run never saves; its end discards them).
    static const bool testSession = []
    {
        const char* value = std::getenv("ENGINE_MATTER_TEST_SESSION");
        return value && value[0] == '1';
    }();

    if(testSession && scene && scene->m_runtime && !scene->m_runtime->HasAccumulationSession())
    {
        scene->m_runtime->BeginAccumulationSession();
    }

    // ENGINE_MATTER_TEST_DUST=x,y,z,r[;...] (with the test session): dust spheres splatted once per scene activation, once its bricks
    // are in, for lifts.
    static std::uint64_t testDustScene = 0;

    if(testSession && scene && scene->m_runtime && testDustScene != scene->GetRuntimeIdentity() &&
        scene->m_runtime->IsAccumulationLoaded(0u))
    {
        testDustScene = scene->GetRuntimeIdentity();
        std::vector<Accumulation::Splat> splats;

        if(const char* value = std::getenv("ENGINE_MATTER_TEST_DUST"))
        {
            std::string list(value);
            std::size_t start = 0;

            while(start < list.size())
            {
                const std::size_t end = (std::min)(list.find(';', start), list.size());
                Accumulation::Splat splat;
                float r = 0.0f;

                if(std::sscanf(list.substr(start, end - start).c_str(), "%f,%f,%f,%f", &splat.position[0], &splat.position[1],
                    &splat.position[2], &r) == 4)
                {
                    splat.radius = r;
                    splat.amounts[static_cast<std::size_t>(Accumulation::Channel::Dust)] = 200;
                    splat.hardness = 255;
                    splat.mode = Accumulation::SplatMode::Add;
                    splats.push_back(splat);
                }

                start = end + 1;
            }
        }

        // AIR humidity H4: ENGINE_MATTER_TEST_WET=x,y,z,r,bytes[;...] (with the test session): wet spheres, for the surface skin's drying.
        if(const char* value = std::getenv("ENGINE_MATTER_TEST_WET"))
        {
            std::string list(value);
            std::size_t start = 0;

            while(start < list.size())
            {
                const std::size_t end = (std::min)(list.find(';', start), list.size());
                Accumulation::Splat splat;
                float r = 0.0f;
                int bytes = 0;

                if(std::sscanf(list.substr(start, end - start).c_str(), "%f,%f,%f,%f,%d", &splat.position[0], &splat.position[1],
                    &splat.position[2], &r, &bytes) == 5)
                {
                    splat.radius = r;
                    splat.amounts[static_cast<std::size_t>(Accumulation::Channel::Wet)] = static_cast<std::uint8_t>(std::clamp(bytes, 0, 255));
                    splat.hardness = 255;
                    splat.mode = Accumulation::SplatMode::Add;
                    splats.push_back(splat);
                }

                start = end + 1;
            }
        }

        scene->m_runtime->SplatAccumulation(splats);
        Log::Info("Matter test: " + std::to_string(splats.size()) + " dust/wet splat(s).");
    }

    frame.surfacesLive = scene && scene->m_runtime && scene->m_runtime->HasAccumulationSession();
    // MP6: the weather volume (it may add the automatic one, so before the audio's volume test). Save State: the volumes a saved
    // game keeps, and a loaded game's particles waiting for their substances.
    const std::size_t sceneSubstanceRows = frame.substances.size();
    ApplyMatterWeather(scene != nullptr, frame, sceneSubstanceRows);
    ApplyMatterScripts(scene, frame, sceneSubstanceRows);
    m_matterSaveKeys.clear();

    for(const MatterVolumeInput& volume : frame.volumes)
    {
        if(volume.save && !volume.weather)
        {
            m_matterSaveKeys.push_back(volume.key);
        }
    }

    ApplyMatterRestore(scene && scene->m_runtime ? &*scene->m_runtime : nullptr);
    // Matter MP5 (MD12): impacts are heard in a game session while audio runs (none in the Editor: no GPU cost there).
    const Audio::Status audioStatus = m_audio.GetStatus();
    frame.audioLive = frame.surfacesLive && !frame.volumes.empty() &&
        (audioStatus == Audio::Status::Active || audioStatus == Audio::Status::NoOutput);
    const bool audioLive = frame.audioLive;
    RegisterMatterMarks(frame);
    m_renderer.SetSceneMatter(std::move(frame));
    UpdateMatterAudio(audioLive);
    // The Matter Inspector's counters (the renderer's, a frame or two late, with the canvas bookkeeping) and orphan warnings.
    static const std::vector<std::string> noOrphans;
    MatterStatistics status = m_renderer.GetMatterStatistics();
    status.surfaces.canvasTilesOwned = static_cast<std::uint32_t>(m_matterCanvases.owned.size());
    status.surfaces.canvasToVolume = m_matterCanvases.canvasToVolume;
    status.audioLoops = m_matterAudio.statistics.loops;
    status.paused = paused;
    m_editor.SetMatterStatus(status, scene ? scene->GetMatterOrphanEmitters() : noOrphans);
}

void Engine::PublishSceneDecals(FileBackedDemoScene* scene)
{
    DecalFrameInput frame;
    std::string error;
    // GPU-appended spawns join this frame's runtime decals first.
    SpawnQueuedDecals(scene);

    if(!scene || !scene->CaptureSceneDecals(frame, error))
    {
        // No partial set: a failed capture removes every decal rather than leave stale ones.
        frame = DecalFrameInput{};
        frame.kind = DecalFrameInput::Kind::Full;

        if(!error.empty() && error != m_decalCaptureError)
        {
            Log::Error("Scene decal capture failed; rendering without decals: " + error);
        }
    }

    m_decalCaptureError = error;
    m_renderer.SetSceneDecals(frame);
    m_editor.SetDecalCellStatistics(m_renderer.GetDecalScene().Cells().GetStatistics());
    m_editor.SetDecalResidentCount(m_renderer.GetDecalScene().Count() - m_renderer.GetDecalScene().CanvasCount());
}

std::optional<std::uint32_t> Engine::AccumulationOwnerAt(const FileSceneRuntime& runtime, const std::array<float, 3>& centre)
    const
{
    const float position[3] = {centre[0], centre[1], centre[2]};
    const std::string level = m_levelScripts.FindLevelAt(position);

    if(!level.empty())
    {
        const std::optional<std::size_t> row = runtime.GetLevelTable().IndexOf(level);
        return row ? std::optional<std::uint32_t>(static_cast<std::uint32_t>(*row)) : std::nullopt;
    }

    return m_levelScripts.IsUnloadedLevelAt(position) ? std::nullopt : std::optional<std::uint32_t>(0u);
}

void Engine::PublishSceneAccumulation(FileBackedDemoScene* scene)
{
    Accumulation::FrameInput frame;

    if(!scene)
    {
        return;
    }

    FileSceneRuntime& runtime = *scene->m_runtime;

    // A different scene (or runtime) starts over from its files.
    if(runtime.GetRuntimeIdentity() != m_accumulationRuntime)
    {
        m_accumulationRuntime = runtime.GetRuntimeIdentity();
        runtime.ReloadAccumulation();
        runtime.SetAccumulationOwnerLookup([this, &runtime](const std::array<float, 3>& centre)
        {
            return AccumulationOwnerAt(runtime, centre);
        });
    }

    // Matter MP4: the particles' deposits, erasures and canvas paint read back since the last frame join this frame's changes.
    ApplyMatterSurfaces(runtime);
    scene->CaptureSceneAccumulation(frame);
    m_renderer.SetSceneAccumulation(frame, runtime.GetAccumulation());
}

std::shared_ptr<const SceneLightingSnapshot> Engine::CaptureSharedSceneLightingForFrame(const FileSceneRuntime& runtime) const
{
    // M3.5: the runtime reuses an unchanged snapshot (same revision), so an unchanged scene does no per-frame light rebuild.
    std::string error;
    std::shared_ptr<const SceneLightingSnapshot> snapshot = runtime.CaptureSceneLightingShared(error);

    if(!snapshot)
    {
        // No partial list: publish no component Lights and no legacy sun, so a rejected capture
        // can never double-illuminate or silently fall back. Revision 0: never reused.
        auto empty = std::make_shared<SceneLightingSnapshot>();
        empty->lightingSettings = runtime.GetViewSettings().GetLightingSettings();
        snapshot = std::move(empty);

        if(error != m_lightingCaptureError)
        {
            Log::Error("Scene lighting capture failed; rendering without scene lights: " + error);
        }
    }

#ifndef NDEBUG
    // M3.5 diagnostic (ENGINE_DIAG_LIGHT_PUBLICATION_VERIFY): every frame also rebuilds the snapshot uncached and requires the
    // shared one to be identical; a difference means an input change the cache key missed.
    static const bool verify = std::getenv("ENGINE_DIAG_LIGHT_PUBLICATION_VERIFY") != nullptr;

    if(verify && snapshot->revision != 0)
    {
        SceneLightingSnapshot fresh;
        std::string freshError;
        const bool same = runtime.CaptureSceneLighting(fresh, freshError) &&
            SameSceneLightingContent(fresh, *snapshot);
        ++m_lightPublicationVerifications;

        if(!same)
        {
            ++m_lightPublicationMismatches;
            Log::Error("Light publication verification: the cached lighting snapshot (revision " +
                std::to_string(snapshot->revision) + ") differs from a fresh capture.");
        }
    }
#endif

    m_lightingCaptureError = error;
    ReportLightOmissions(snapshot->rejectedNames, "Light skipped (transform cannot place or orient it)",
        m_lightingOmissions);
    return snapshot;
}

void Engine::ReportLightOmissions(const std::vector<std::string>& rejected, const char* context,
    std::string& lastReported) const
{
    std::string message;

    for(const auto& name : rejected)
    {
        message += (message.empty() ? "" : ", ") + name;
    }

    if(message == lastReported)
    {
        return;
    }

    lastReported = message;

    if(!message.empty())
    {
        Log::Warning(std::string(context) + ": " + message);
    }
}

void Engine::ReportCameraFrustumOmissions(const std::vector<std::string>& rejected) const
{
    // Bounded: logged only when the omitted set changes, never once per frame.
    std::string message;

    for(const auto& name : rejected)
    {
        message += (message.empty() ? "" : ", ") + name;
    }

    if(message == m_cameraFrustumOmissions)
    {
        return;
    }

    m_cameraFrustumOmissions = message;

    if(!message.empty())
    {
        Log::Warning("Camera frustum omitted (transform cannot form a camera view basis): " + message);
    }
}

// p2b: the Editor's live working color space switch. The project's saved setting (or the Debug panel's session override)
// becomes ColorSpace::Requested() at every configuration resolve; when it differs from the run's space the renderer rebuilds
// its shaders and pipelines for it (Renderer::SwitchWorkingColorSpace) and this republishes the scene's data.
void Engine::SwitchRequestedWorkingColorSpace(IDemoScene& activeDemo, DebugUI& debugUI)
{
    // ENGINE_WORKING_COLOR_SPACE fixes the run's space; no switch.
    if(std::getenv("ENGINE_WORKING_COLOR_SPACE"))
    {
        return;
    }

    // Round-trip verification: Debug overrides one after another, 60 frames apart after 120 frames.
    if(!m_colorSpaceSwitchTestParsed)
    {
        m_colorSpaceSwitchTestParsed = true;

        if(const char* sequence = std::getenv("ENGINE_COLOR_SPACE_SWITCH_TEST"))
        {
            std::string_view text(sequence);

            while(!text.empty())
            {
                const std::size_t comma = text.find(',');
                WorkingColorSpace space{};

                if(ColorSpace::Parse(text.substr(0, comma), space))
                {
                    m_colorSpaceSwitchTest.push_back(space);
                }

                text = comma == std::string_view::npos ? std::string_view() : text.substr(comma + 1);
            }

            const auto number = [](const char* name, std::uint64_t fallback)
            {
                const char* value = std::getenv(name);
                return value && *value ? std::strtoull(value, nullptr, 10) : fallback;
            };
            m_colorSpaceSwitchTestFirst = number("ENGINE_COLOR_SPACE_SWITCH_TEST_FIRST", 60);
            m_colorSpaceSwitchTestInterval = std::max<std::uint64_t>(1, number("ENGINE_COLOR_SPACE_SWITCH_TEST_INTERVAL", 30));
            m_colorSpaceSwitchTestScene = static_cast<int>(number("ENGINE_COLOR_SPACE_SWITCH_TEST_SCENE", 1));
            Log::Info("ENGINE_COLOR_SPACE_SWITCH_TEST: " + std::to_string(m_colorSpaceSwitchTest.size()) + " switches.");
        }
    }

    if(!m_colorSpaceSwitchTest.empty())
    {
        if(&activeDemo != m_colorSpaceSwitchTestActive)
        {
            m_colorSpaceSwitchTestActive = &activeDemo;
            ++m_colorSpaceSwitchTestScenes;
            m_colorSpaceSwitchTestFrames = 0;
        }

        const std::uint64_t frame = m_colorSpaceSwitchTestFrames++;
        const std::uint64_t first = m_colorSpaceSwitchTestFirst;

        if(m_colorSpaceSwitchTestScenes >= m_colorSpaceSwitchTestScene && frame >= first &&
            (frame - first) % m_colorSpaceSwitchTestInterval == 0)
        {
            const WorkingColorSpace space = m_colorSpaceSwitchTest.front();
            m_colorSpaceSwitchTest.erase(m_colorSpaceSwitchTest.begin());
            debugUI.GetRenderingOverrides().workingColorSpace = space == WorkingColorSpace::Rec2020 ?
                ProjectWorkingColorSpace::Rec2020 : ProjectWorkingColorSpace::Rec709;
            // This frame's resolve already ran: the request follows the override now.
            ColorSpace::Request(space);
        }
    }

    const WorkingColorSpace requested = ColorSpace::Requested();

    if(requested == ColorSpace::Working())
    {
        m_failedWorkingColorSpace = -1;
        return;
    }

    if(m_failedWorkingColorSpace == static_cast<int>(requested))
    {
        return;
    }

    const auto started = std::chrono::steady_clock::now();
    Renderer::WorkingColorSpaceSwitchReport report;

    if(!m_renderer.SwitchWorkingColorSpace(requested, report))
    {
        m_failedWorkingColorSpace = static_cast<int>(requested);
        Log::Warning(std::string("Working color space: cannot switch to ") + ColorSpace::DisplayName(requested) + " live (" +
            report.problem + "); this session keeps " + ColorSpace::DisplayName(ColorSpace::Working()) + ".");
        debugUI.SetWorkingColorSpaceStatus(std::string("Cannot switch live: ") + report.problem + ".");
        return;
    }

    // What the renderer cannot republish itself: the material table (the scene's resources are rebuilt below, in this frame,
    // as after a structure change), the decal rows, the environment and HDRI sky, and the Editor's thumbnails.
    m_renderedSceneStructureRevision = activeDemo.GetScene().GetStructureRevision() + 1;

    if(auto* fileScene = dynamic_cast<FileBackedDemoScene*>(&activeDemo))
    {
        fileScene->InvalidateDecalMaterials();
        fileScene->InvalidateSubstances();
        std::string environmentError;

        if(!ApplySceneEnvironment(environmentError))
        {
            Log::Error("Working color space switch: the scene environment request failed: " + environmentError);
        }
    }

    m_editor.InvalidateRenderedThumbnails();
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    char status[256];
    std::snprintf(status, sizeof(status), "Switched live to %s in %.1f s (%zu shaders, %zu DXR libraries, %zu pipelines)%s.",
        ColorSpace::DisplayName(requested), seconds, report.shaders, report.libraries,
        report.pipelines.graphics + report.pipelines.compute + report.pipelines.rayTracing,
        report.problem.empty() ? "" : "; some failed, see the log");
    debugUI.SetWorkingColorSpaceStatus(status);
}

// Asset editor stage 2 (DESIGN.md section 3.2): one frame of the Full asset view. Runs where the level frame would call
// UpdateWind and Render, with the level's resolved options as the base (lighting mode, quality, upscaler, post processing).
Engine::AssetPreviewFrame Engine::RenderAssetPreviewFrame(const AssetPreviewStageRequest& request,
    const RendererOptions& levelOptions)
{
    const AssetPreviewStage::Services services{&m_renderer, &m_projectAssetRegistry, m_demoVertexShader, m_demoPixelShader};
    // Mesh tabs: the slot defaults as a placement of the mesh would get them.
    AssetPreviewStageRequest stageRequest = request;

    if(stageRequest.meshTab)
    {
        for(const auto& [slot, material] : GetMeshDefaultMaterials(stageRequest.assetReference))
        {
            stageRequest.slotDefaults[slot] = material;
        }
    }
    // The first frames after each scene build are logged step by step (with ENGINE_DIAG_DRED's breadcrumbs, the last step
    // before a device removal), and every step of every frame with ENGINE_ASSET_PREVIEW_TRACE=1.
    static const bool traceAll = []
    {
        const char* setting = std::getenv("ENGINE_ASSET_PREVIEW_TRACE");
        return setting != nullptr && std::string_view(setting) == "1";
    }();

    if(m_assetPreviewStage->GetBuildCount() != m_assetPreviewTracedBuild)
    {
        m_assetPreviewTracedBuild = m_assetPreviewStage->GetBuildCount();
        m_assetPreviewTracedFrames = 0;
    }

    const unsigned int frameNumber = ++m_assetPreviewTracedFrames;
    const auto diag = [&](const char* step)
    {
        if(traceAll || frameNumber <= 4)
        {
            Log::Info("Asset preview (Full): frame " + std::to_string(frameNumber) + " of build " +
                std::to_string(m_assetPreviewTracedBuild) + ": " + step);
        }
    };
    diag("update");

    if(!m_assetPreviewStage->Update(stageRequest, services))
    {
        return AssetPreviewFrame::NotRendered;
    }

    RendererOptions options = levelOptions;

    if(!m_assetPreviewStage->ConfigureFrame(options, m_renderer))
    {
        m_assetPreviewStage->Fail(m_assetPreviewStage->GetMessage(), m_renderer);
        return AssetPreviewFrame::NotRendered;
    }

    // Each scene slot keeps its own exposure (Renderer exposure memory): the first preview frame snaps, a return carries on.

    if(!m_renderer.SelectSceneSlot(SceneSlot::AssetPreview))
    {
        return AssetPreviewFrame::NotRendered;
    }

    diag("wind");
    m_renderer.UpdateWind(m_assetPreviewStage->GetScene(), options);

    // Matter MP3b (Josh's feedback #1): a Substance tab's particles; none for other tabs (the level's are not drawn in the preview).
    if(MatterSystem::EnabledByEnvironment())
    {
        MatterFrameInput matter;
        m_assetPreviewStage->CaptureMatter(matter, (std::min)(m_time.GetDeltaTime(), 0.1), m_projectAssetRegistry);
        m_renderer.SetSceneMatter(std::move(matter));
    }
    diag("render");
    const Renderer::FrameRenderResult result =
        m_renderer.Render(m_assetPreviewStage->GetScene(), m_assetPreviewStage->GetViewSettings(), options);
    diag(result == Renderer::FrameRenderResult::Rendered ? "rendered" : result == Renderer::FrameRenderResult::Deferred ? "deferred" : "error");
    m_renderer.SelectSceneSlot(SceneSlot::Level);

    // BT.3: background preparation tasks advance on preview frames too.
    m_renderer.GetDxrWorkerActivity(m_dxrLibraryActivity, m_dxrPipelineActivity);
    m_dxrPreparationTasks.Update(m_backgroundTasks, m_dxrLibraryActivity, m_dxrPipelineActivity,
        result == Renderer::FrameRenderResult::Rendered ? &m_renderer.GetDxrPreparationFrameReport() : nullptr);
    UpdateConfigurationPreparationPresentation();

    if(result == Renderer::FrameRenderResult::Error)
    {
        // Never the application's shutdown path: the tab falls back to Fast and says why.
        Log::Error("Asset preview (Full): a preview frame failed; the tab shows the Fast view.");
        m_assetPreviewStage->Fail("The full view failed to render (see the log).", m_renderer);

        if(ImGui::GetCurrentContext()->WithinFrameScope)
        {
            ImGui::EndFrame();
        }

        return AssetPreviewFrame::Ended;
    }

    if(result == Renderer::FrameRenderResult::Deferred)
    {
        ImGui::EndFrame();
        return AssetPreviewFrame::Ended;
    }

    m_assetPreviewStage->SetRenderedSubject(AssetPreviewStageSubject::Of(stageRequest));
    m_assetPreviewStage->GetScene().ClearChangedTransforms();
    FrameOrder::Enter(FrameOrder::Phase::FrameBoundary);
    return AssetPreviewFrame::Rendered;
}

// Asset editor stage 2: what the front tab's Full view shows this frame (the image the last frame rendered, when that frame was
// the preview's).
void Engine::AssetPreviewStageDeleter::operator()(AssetPreviewStage* stage) const noexcept
{
    delete stage;
}

void Engine::ReportAssetPreviewStatus(const Renderer::FinalSceneImage& image)
{
    if(!m_assetPreviewStage)
    {
        return;
    }

    AssetPreviewStageStatus status;
    status.state = m_assetPreviewStage->GetState();
    status.message = m_assetPreviewStage->GetMessage();

    if(status.state == AssetPreviewStageStatus::State::Ready)
    {
        if(m_renderer.GetRenderedSceneSlot() == SceneSlot::AssetPreview)
        {
            status.imageHandle = image.srv.ptr;
            status.imageWidth = image.width;
            status.imageHeight = image.height;
            status.subject = m_assetPreviewStage->GetRenderedSubject();
            status.message = m_assetPreviewStage->GetNotice();
        }
        else
        {
            status.state = AssetPreviewStageStatus::State::Preparing;
            status.message = "Preparing full view...";
        }
    }

    m_editor.SetAssetPreviewStageStatus(std::move(status));
}
