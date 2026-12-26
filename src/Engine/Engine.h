#pragma once

#include "Scene/LevelStaging.h"
#include "Scene/LevelEnvironment.h"
#include "Scene/LevelStreaming.h"
#include "Scene/StreamingCrossings.h"
#include "Editor/LevelStreamingControls.h"
#include <deque>
#include "Core/Time.h"
#include "Core/Input.h"

#include "DemoContent/DemoSceneManager.h"

#include "Platform/Windows/WindowsWindow.h"
#include "Platform/Windows/EditorFileDialogs.h"
#include "Platform/WindowProperties.h"

#include "Renderer/Renderer.h"
#include "Weather/WeatherSystem.h"
#include "Engine/GameSaves.h"
#include "Engine/LevelScripting.h"
#include "Engine/MatterScripting.h"
#include "Engine/WeatherScripting.h"

#include "Editor/Editor.h"
#include "Engine/DxrPreparationTasks.h"

#include "Engine/WorldBakes.h"
#include "Scene/LevelProxyPresenter.h"
#include "assets/ProjectAssetRegistry.h"
#include "assets/ProjectCompositeWorld.h"
#include "assets/ProjectTexturePreparationService.h"
#include "assets/ProjectMeshPreparationService.h"
#include "Scene/FileSceneRuntime.h"

#include <future>
#include "Scene/FileSceneAssetCatalog.h"
#include "Scene/MeshResidencyPublication.h"
#include "Scene/ResidencyOrder.h"
#include "Scene/ResidencyPacing.h"
#include "Scene/SceneMembershipPublication.h"
#include "Scene/SceneMaterialBindingPublication.h"
#include "Scene/ThreadCellPresenter.h"
#include "Scene/SurfaceUVPresenter.h"
#include "Engine/PhysicsSimulationController.h"
#include "Audio/AudioSystem.h"
#include "Engine/GameRuntime.h"
#include "Engine/VoxelResidencyController.h"
#include "Project/ProjectContext.h"
#include "Project/ProjectLoader.h"
#include "Project/ProjectWorkspace.h"
#include "Editor/EditorPreferences.h"
#include "Editor/ProjectBrowser.h"
#include "Editor/ScriptSourceWatcher.h"
#include "Engine/ProjectAssetWatcher.h"
#include <array>
#include <map>
#include <set>
#include <unordered_set>
#include <chrono>

#include <cstdint>
#include <filesystem>
#include <limits>
#include <functional>

// Uninitialized -> ProjectIndependent -> ProjectReady -> Running -> Stopped.
// Packaged runtime goes from ProjectIndependent straight to Running with its archive scene.
struct SceneDocument;

enum class EngineState
{
    Uninitialized,
    ProjectIndependent, // Window, renderer and UI exist; no project or scene.
    ProjectReady,       // Active project initialized; no scene yet.
    Running,            // A scene owns Renderer scene resources; the frame loop may run.
    Stopped
};

class FileBackedDemoScene;

struct EngineStartup
{
    enum class Mode { Editor, ArchiveDiagnostic, PackagedRuntime };
    Mode mode = Mode::Editor;
    std::filesystem::path toc, pak;
    std::optional<AssetID> sceneID;
    std::string gameTitle; // UTF-8; empty selects the diagnostic caption.
    unsigned int width=1280, height=720;

    // Ordinary interactive Editor launches only: load/save global preferences, the per-project
    // workspace and the relocated ImGui layout. Diagnostics leave it off so user settings never
    // change their behavior and they never write personal state.
    bool persistPersonalSettings = false;
    // Interactive startup only. Diagnostic callers retain the legacy DefaultProject/demo path.
    bool projectBrowserWorkflow = false;

    // Overrides the Editor settings directory (tests); empty selects EditorSettingsDirectory().
    std::filesystem::path personalSettingsDirectory;
};

// Asset editor stage 2 (AssetPreviewStage.h): kept out of this header, which the packaged runtime includes too.
class AssetPreviewStage;

class Engine
{
    public:
    // Archive diagnostics skip loose-project registry, reconciliation and scans.
    bool Initialize(bool archiveDiagnostic = false);

    // Interactive Editor: browser or explicit project + workspace scene. Diagnostic callers
    // retain the DefaultProject/Sphere Grid path. Packaged runtime: archive scene only.
    bool Initialize(const EngineStartup& startup);

    enum class InitialScene
    {
        SphereGridDemo,
        CleanUnsaved
    };

    // Individual phases, in order. Each returns false on failure; as with Initialize, the
    // caller then runs Shutdown. Packaged runtime uses only Initialize.
    bool InitializeProjectIndependent(const EngineStartup& startup);
    bool InitializeProject();
    bool InitializeInitialScene(InitialScene scene);

    EngineState GetState() const noexcept
    {
        return m_state;
    }

    bool HasActiveProject() const noexcept
    {
        return m_activeProject.has_value();
    }

    // No-project/no-scene message dispatch; interactive startup also draws the browser.
    void ProcessProjectIndependentFrame();

    // Replaces the active scene with a clean, never-saved scene through the normal scene
    // switch on a later frame. Rejected while operations are pending, physics is playing or
    // the active scene has unsaved changes (no prompt exists yet). Writes nothing.
    bool RequestCleanScene(std::string& errorMessage);

    // Recorded last edited scene of the active project, if it still exists inside the project.
    std::optional<std::filesystem::path> ResolveLastEditedScene(std::string& errorMessage) const;

    // The authoritative project for Editor and archive-diagnostic modes. Packaged runtime has
    // no loose project; calling this there is a logic error.
    const ProjectContext& GetActiveProject() const;

    // Editor mode only, before InitializeProject (before Initialize, or in the no-project
    // state): work in this validated, locked project instead of the default project. Engine
    // owns the lock until Shutdown or destruction.
    void SetStartupProject(OpenedProject project);
#if !defined(NDEBUG) && defined(ENGINE_HAS_VERIFICATION)
    friend class ProjectIndependentStartupVerification;
    friend class EditorPreferencesVerification;
    friend class ProjectBrowserVerification;
    friend class SceneLifecycleVerification;
    friend class AssetBrowserSceneVerification;
    friend class StartupSceneVerification;
    friend class SceneMembershipEditorVerification;
    friend class CompositeWorldEditorVerification;
    friend class DemoWorldEditorVerification;
    friend class CompositePlacementStress;
    friend class CookedLevelVerification;
    friend class EditorCpuVerification;
    friend class EditorSpeedVerification;
    friend class RenderingVerification;
    friend class GamePlayGPUVerification;
    friend class AirPackagedParityVerification;
    friend class MemoryRegistryVerification;
    friend class ScriptWorkflowVerification;
    friend class VoxelEditorVerification;
    friend class VoxelOverlayVerification;
    friend class VoxelStreamingVerification;
    friend class AirMotorEditorVerification;
    friend class AirFieldVerification;
    friend class VoxelResidencyVerification;
    friend class VoxelQueryVerification;
    friend class VoxelResidencyParityVerification;
    friend class ProjectSystemWorkflowVerification;
    friend class ProjectRelaunchVerification;
    void VerifyPackagedBootstrap();
    // R1.4b: after VerifyPackagedBootstrap, with ENGINE_DIAG_PACKAGED_VOXEL_RESIDENCY naming the Editor run's digest file.
    void VerifyPackagedVoxelResidency();
    // R1.5b: with ENGINE_DIAG_PACKAGED_AIR naming the Editor run's AIR parity digest, before VerifyPackagedBootstrap.
    void VerifyPackagedAirParity();
    void VerifyPackagedReflections();
    void VerifyPackagedProbes();
    void VerifyPackagedPathing();
    // Preparation checkpoint only. Never enters the publication coordinator.
    bool VerifyCookedMeshGPUPreparation(const std::filesystem::path& scenePath,
        std::shared_ptr<const CookedMeshSource::Provider> source = {});
    bool VerifyCookedMeshPublication(const std::filesystem::path& scenePath, bool visualReview = false,
        std::shared_ptr<const CookedMeshSource::Provider> source = {});
    bool VerifyMaterialLocate();
    bool VerifyAssetEditorTabs();
    // Asset editor stage 2: the Level and AssetPreview renderer scene slots (SceneSlotVerification.cpp).
    bool VerifySceneSlots();
    bool VerifyViewportPan();
    bool VerifyViewportGridSnap();
    bool VerifyEditorGrid();
    bool VerifyVoxelResidency();
    bool VerifyBackgroundTasks();
    bool VerifyDxrBackgroundTasks();
    bool VerifyDxrBackgroundTaskFailure();
    // Interactive: runs the Editor with representative fake tasks for manual UI review.
    bool RunBackgroundTasksDemo();
    bool VerifySceneDuplication(const std::filesystem::path& scene);
    bool VerifySceneMembership(const std::filesystem::path& scene);
    // Phase 2 multi-object residency transactions over a self-created fixture project.
    bool VerifyResidencyBatches();
    // H.4 real-device hierarchy rendering diagnostic over a schema-9 project scene.
    bool VerifySceneHierarchyGPU(const std::filesystem::path& scene);
    // B.1 real-device descriptor exhaustion, reclaim, cancellation and recovery diagnostic.
    bool VerifyDescriptorRecovery(const std::filesystem::path& project);
    // B.2 real-device Asset Browser thumbnail scheduling, invalidation and pressure diagnostic.
    bool VerifyThumbnailScheduling(const std::filesystem::path& project);
    bool VerifyMeshImportUnitsGPU(const std::filesystem::path& scene);
    bool VerifyNormalMaps();
    bool VerifySceneHDRI(const std::filesystem::path& scene, const std::filesystem::path& output);
    bool VerifyBuildGame(const std::filesystem::path& scene, const std::filesystem::path& output);
    bool VerifyArchiveMaterials(const std::filesystem::path& sourceScene);
    bool VerifyCookedSceneArchive(const std::filesystem::path& sourceScene);
    bool ActivateCookedSceneArchive(const std::filesystem::path& toc, const std::filesystem::path& pak, const AssetID& sceneID);
    bool VerifyArchiveCookedMeshPublication(const std::filesystem::path& scenePath);
    bool VerifyMaterialBindingPublication();
#endif
    // Explicit main-thread capability; publishes at the next ready pre-Render boundary.
    bool PrepareMeshResidencyAcceptance(const MeshResidencyToken& token, std::string& error);
    // Main-thread only; drops coordination ownership, preserving GPU manager pins.
    void CancelMeshResidencyAcceptance() noexcept;
    // Last boundary outcome, including whether publication completed.
    const std::optional<MeshResidencyPublication::AcceptanceResult>& GetMeshResidencyAcceptance() const noexcept
    {
        return m_meshResidencyAcceptance;
    }

    void Run();
    void Shutdown();
    // Main-thread runtime command seam. Callers name the current session and exact
    // fixed step; input bindings and gameplay policy are outside Engine scheduling.
    const PhysicsSimulationController& GetPhysicsSimulation() const noexcept
    {
        return m_physicsSimulation;
    }

    bool SubmitCharacterMovement(std::uint64_t sessionGeneration, std::string_view objectID,
        std::uint64_t fixedStep, Vector3 velocity, std::string& error);
    bool SubmitCharacterJump(std::uint64_t sessionGeneration, std::string_view objectID,
        std::uint64_t fixedStep, std::string& error);
    // Main-thread texture preparation integration.
    ProjectTexturePreparationService& GetTexturePreparationService() noexcept
    {
        return m_texturePreparation;
    }
    // Main-thread mesh preparation and shared CPU cache integration.
    ProjectMeshPreparationService& GetMeshPreparationService() noexcept { return m_meshPreparation; }
    ProjectMeshCPUCache& GetMeshCPUCache() noexcept { return m_meshCPUCache; }
    // Main-thread, non-UI seam. Queues copied identity; executes at the next safe frame boundary.
    bool RequestMaterialAssignment(const SceneObjectMetadata& selection, std::string reference, std::string& error);
    bool RequestMaterialAssignment(RenderObjectID index, std::string reference, std::string& error);
    // Absent material removes only this slot's explicit override. Captures current object/mesh identity.
    bool RequestMaterialSlotAssignment(std::string_view objectID, std::string slotID,
        std::optional<AssetID> materialID, std::string& error);
    bool RequestMaterialSlotAssignment(const SceneObjectMetadata& selection, std::string slotID,
        std::optional<AssetID> materialID, std::string& error);

    // Main-thread API; queues for the next pre-recording frame boundary.
    // Default material is the catalog's builtin:default. Creation remains unsaved.
    bool RequestSceneObjectCreation(std::string meshReference, const Transform& transform,
        std::string& error, std::string materialReference = "builtin:default", std::string name = "Object",
        std::map<std::string, std::string> defaultSlotMaterials = {});
    // Asset editor tabs AE6: a mesh's default materials whose materials are still registered (slot id -> reference).
    std::map<std::string, std::string> GetMeshDefaultMaterials(const std::string& meshReference) const;
    void ProcessAssetEditorRequests(const ProjectPaths& paths);
    struct SceneObjectCreationResult
    {
        std::string objectID;
        std::string error;

        bool succeeded = false;
    };
    const std::optional<SceneObjectCreationResult>& GetLastSceneObjectCreationResult() const noexcept
    {
        return m_lastSceneObjectCreation;
    }

    // Main-thread API; captures current scene identity and executes at a safe frame boundary.
    // Deletes only an instance. Asset files/catalog allocations are never removed.
    bool RequestSceneObjectDeletion(std::string_view objectID, std::string& error);
    bool RequestSceneObjectDeletion(const SceneObjectMetadata& selection, std::string& error,
        std::optional<Editor::HistoryReplayIdentity> replay = std::nullopt);
    struct SceneObjectDeletionResult
    {
        std::uint64_t operationID = 0;
        std::uint64_t historyEpoch = 0;
        std::string objectID;
        std::string error;

        bool succeeded = false;
    };
    const std::optional<SceneObjectDeletionResult>& GetLastSceneObjectDeletionResult() const noexcept
    {
        return m_lastSceneObjectDeletion;
    }

    struct SceneObjectRestorationIdentity
    {
        std::filesystem::path projectIdentity;
        std::filesystem::path scenePath;
        std::string sceneID;

        std::uint64_t runtimeIdentity = 0;
        std::uint64_t structureRevision = 0;
        std::uint64_t historyEpoch = 0;
        bool operator==(const SceneObjectRestorationIdentity&) const = default;
    };
    // Capture at the call site; requests revalidate this identity at queue and execution time.
    std::optional<SceneObjectRestorationIdentity> GetSceneObjectRestorationIdentity() const;
    bool RequestSceneObjectRestoration(const SceneObjectDocument& object, size_t insertionIndex,
        const SceneObjectRestorationIdentity& identity, std::string& error, bool selectRestored = false,
        std::optional<Editor::HistoryReplayIdentity> replay = std::nullopt);
    struct SceneObjectRestorationResult
    {
        std::optional<Editor::HistoryReplayIdentity> historyReplay;
        std::string objectID;
        std::string error;
        std::optional<SceneObjectMetadata> restoredObject;
        std::optional<SceneObjectRestorationIdentity> publishedIdentity;

        size_t documentIndex = 0;
        bool succeeded = false;
    };
    const std::optional<SceneObjectRestorationResult>& GetLastSceneObjectRestorationResult() const noexcept
    {
        return m_lastSceneObjectRestoration;
    }

    private:
#if defined(ENGINE_HAS_VERIFICATION)
    friend class PresentationTransformVerification;
#endif
    // Holds plain data only. Declared ahead of every system that uses it, so it is destroyed after all of them.
    BackgroundTaskManager m_backgroundTasks;
    // BT.3: Editor frames only. The activity structs are reused so polling the workers does not allocate.
    DxrPreparationTasks m_dxrPreparationTasks;
    // M0c.4 Stage 4.3: the pending rendering configuration as one Background Task (its DXR jobs are DxrPreparationTasks').
    BackgroundTaskHandle m_configurationPreparationTask;
    std::uint64_t m_configurationPreparationTaskGeneration = 0;
    std::uint64_t m_configurationPreparationTaskSwitches = 0;
    void UpdateConfigurationPreparationPresentation();
    AsyncWorkerActivity m_dxrLibraryActivity;
    AsyncWorkerActivity m_dxrPipelineActivity;
    PhysicsSimulationController m_physicsSimulation;
    // Before a simulation starts: where its Mesh and Convex Hull colliders find their meshes.
    void ConnectCollisionMeshes(const FileSceneRuntime& runtime);
    // The collision data of a mesh of the open scene, for the Inspector and the viewport; the first request prepares it.
    MeshCollisionLibrary::Result FindCollisionData(const std::string& meshReference, Physics::ColliderType type, std::int32_t level);
    // Each frame of a simulation; true while it must not step yet.
    bool PrepareCollisions(const FileSceneRuntime& runtime);
    // AIR.4F.3 (diagnostic overlay): the physics session whose movable bodies were opted in as moving solids.
    std::uint64_t m_movingSolidOptInGeneration = 0;
    // Shared by Editor Play and the packaged runtime; borrows m_physicsSimulation.
    GameRuntime m_gameRuntime{m_physicsSimulation};
    // The process's only FMOD Studio system (Audio.1A): started with the project-independent services, updated once
    // per frame, released in Shutdown after gameplay stops.
    Audio::AudioSystem m_audio;
    // Audio.1B: discovers the project's FMOD Studio banks and loads every available one for the project's (= the
    // process's) lifetime; AudioSystem::Shutdown unloads them. Failures are logged and never block project opening.
    void LoadProjectAudioBanks(const ProjectPaths& paths);
    // Audio.1D: packaged games load every bank the archive lists from Game.eap through FMOD's copying memory path,
    // before gameplay starts. A missing list means no banks; a damaged list or bank is logged and skipped (nonfatal).
    void LoadPackagedAudioBanks();
    bool StartPackagedGame(FileSceneRuntime& runtime, std::string& error);
    // What a built game brings in while it runs: a World's levels, and what scripts spawn. Once before the game starts, then per frame.
    void PreparePackagedStreaming(FileBackedDemoScene& scene);
    void StreamPackagedScene(FileBackedDemoScene& scene);
    // Free render slots a game starts with: for what it spawns, and for the stand-ins of a World's levels.
    static std::size_t PlaySlotReserve(const FileSceneRuntime& runtime);
    bool AdvancePackagedGame(FileSceneRuntime& runtime, double elapsedSeconds, std::string& error);
    // AS.6B cursor lock policy shared by both hosts. A script's lock request is granted over
    // `area` (client pixels; nullopt while gameplay lacks focus) unless Home or window focus
    // loss released it; only a click on the game view (`areaClicked`) clears that release, so
    // repeated script requests cannot. Returns whether the cursor is captured this frame.
    // Without an active session it releases everything.
    bool UpdateGameCursor(const std::optional<WindowsWindow::CursorRectangle>& area, bool areaClicked);
    bool m_gameCursorReleased = false;
    // Editor Play host: toolbar requests, edit locks and the viewport's gameplay view.
    std::string m_gameMessage;
    bool m_gameStopping = false;
    // ECS phase 8 (8j): a Play request waits a frame (or until the scene settles again) after the scene grew its free render
    // slots for slot-holding spawns; the growth is an edit-mode structural change, never one inside a Play session.
    bool m_playAfterSlotGrowth = false;
    // Hot reload: saved .as files of the active project (Content/Scripts), and Reload Scripts (Ctrl+R). In Edit mode the
    // Inspector's class list revalidates; during Play the Editor preference decides (reload and continue by default).
    // Editor speed P4: the open project's file watcher, declared before its subscribers (destroyed after them), the
    // thumbnails' subscription and the registry revision the thumbnails last saw.
    ProjectFileWatcher m_projectFileWatcher;
    ScriptSourceWatcher m_scriptWatcher;
    bool m_scriptWatcherFailed = false;
    ProjectFileWatcher::SubscriptionID m_thumbnailWatch = 0;
    std::uint64_t m_thumbnailRegistryRevision = 0;
    // Assets in any folder (D3): live registry updates from the project file watcher (a subscriber, declared after it).
    ProjectAssetWatcher m_projectAssetWatcher;
    void UpdateProjectFileWatcher();
    // Assets in any folder: the open scan (.meta migration, registration of new files, moves, Missing, D7 relinks).
    void DiscoverProjectAssets(const ProjectPaths& paths, std::optional<std::vector<std::filesystem::path>> files);
    void ProcessScriptHotReload(FileSceneRuntime* runtime);
    bool IsEditorGameOwningSimulation() const noexcept;
    bool IsEditorSceneStreamingSettled() const;
    // ECS phase 9: the Editor's Play gate (meshes settled only; Josh's decision).
    bool IsEditorScenePlayable() const;
    void RefreshEditorGameStatus(bool compatibleScene);
    void ProcessEditorGamePlay(FileSceneRuntime* runtime, double elapsedSeconds, bool compatibleScene,
        std::uint32_t viewWidth, std::uint32_t viewHeight);
    std::string m_physicsMessage;
    bool CanStartEditorPhysics() const;
    void RefreshEditorPhysicsStatus(bool compatibleScene);
    void ProcessEditorPhysicsSimulation(FileSceneRuntime* runtime, double elapsedSeconds, bool compatibleScene);
    bool StopEditorPhysicsSimulation(FileSceneRuntime& runtime);
    bool DrainAndResolveEditorScene(IDemoScene& scene);
    bool PhysicsBlocksSceneEdits() const noexcept;
#if defined(ENGINE_HAS_VERIFICATION)
    friend class MaterialLocateVerification;
    friend class AssetEditorTabsVerification;
    friend class ViewportPanVerification;
    friend class ViewportGridSnapVerification;
    friend class EditorGridVerification;
    friend class BackgroundTasksVerification;
#endif
    struct EditorMembershipOperation
    {
        Editor::HistoryReplayRequest request;
        SceneObjectRestorationIdentity identity;
        bool replay=false, prepared=false;
        std::optional<SceneObjectMetadata> deletion;
        std::optional<SceneObjectMetadata> selection;
        std::string sceneName;

        // Descriptor exhaustion gets one reclaim-and-retry per operation, then cancels.
        bool descriptorReclaimAttempted = false;
    };
    SceneMembershipPublication m_editorMembership;
    std::optional<EditorMembershipOperation> m_pendingEditorMembership;
    std::optional<EditorColliderOverlay> CaptureEditorColliderOverlayForFrame(const FileSceneRuntime*, bool editableScene) const;
    void ReportCameraFrustumOmissions(const std::vector<std::string>& rejected) const;
    // Last logged set of omitted Camera frusta; display bookkeeping only.
    mutable std::string m_cameraFrustumOmissions;
    // LIGHT.1: this frame's lighting snapshot for any file-backed scene (Editor or packaged).
    // A failed capture yields a dark, component-free snapshot rather than the legacy sun.
    SceneLightingSnapshot CaptureSceneLightingForFrame(const FileSceneRuntime& runtime) const;
    // M3.5: the frame's snapshot, shared and reused while unchanged (FileSceneRuntime::CaptureSceneLightingShared).
    std::shared_ptr<const SceneLightingSnapshot> CaptureSharedSceneLightingForFrame(const FileSceneRuntime& runtime) const;
    // Decal phase P0: the frame's decal change into the renderer (none for a scene without a document).
    void PublishSceneDecals(FileBackedDemoScene* scene);
    // Matter MP0: the scene's particle volumes and emitters for the renderer, with the frame's ambient wind (`wind`, as the foliage
    // takes it) and the air's temperature; `paused` stops the particles' time (they still follow the camera). Does nothing with
    // ENGINE_MATTER=0.
    void PublishSceneMatter(FileBackedDemoScene* scene, const std::optional<WindFrameRequest>& wind, bool paused);
    // Decal phase P4: the frame's accumulation change into the renderer; a different scene starts from its own files.
    void PublishSceneAccumulation(FileBackedDemoScene* scene);
    // Decal phase P4: runtime decals appended on the GPU (DecalSpawnQueue.hlsli), spawned in the level holding each position.
    void SpawnQueuedDecals(FileBackedDemoScene* scene);
    std::vector<FileSceneRuntime::RuntimeDecalSpawn> m_decalSpawnTemplates;
    std::vector<GPUDecalSpawnRequest> m_decalSpawnRequests;
public:
    // A GPU-appended spawn's template (its material, opacity, priority, receivers, lifetime and fade; the box comes from the
    // request): the templateID a pass passes to DecalSpawnAppend. Templates last until ClearDecalSpawnTemplates.
    std::uint32_t RegisterDecalSpawnTemplate(const FileSceneRuntime::RuntimeDecalSpawn& base);
    void ClearDecalSpawnTemplates();
    struct DecalSpawnStatistics
    {
        std::uint64_t spawned = 0;
        // Appends past the queue's 256 a frame; requests naming no template or landing where no level is loaded.
        std::uint64_t overflowed = 0;
        std::uint64_t refused = 0;
    };
    const DecalSpawnStatistics& GetDecalSpawnStatistics() const
    {
        return m_decalSpawnStatistics;
    }
private:
    DecalSpawnStatistics m_decalSpawnStatistics;
    // The level a new accumulation brick at `centre` belongs to: the loaded level holding it, none (dropped) where only an
    // unloaded level holds it, else the scene's own row.
    std::optional<std::uint32_t> AccumulationOwnerAt(const FileSceneRuntime& runtime, const std::array<float, 3>& centre) const;
    std::uint64_t m_accumulationRuntime = 0;
    mutable std::string m_decalCaptureError;
    // Matter MP4 (EngineMatterSurfaces.cpp): the frame's surface writes are live (an accumulation session: Play or a packaged game),
    // the impact marks' decal templates (by material and lifetime), and the surface records read back, applied to the store: splats
    // to the volume, dabs to canvases (MatterReference::CanvasTilesPerFrame new tiles a frame, CanvasTilesOwned owned at most: the
    // oldest is merged into the volume and removed).
    void RegisterMatterMarks(MatterFrameInput& frame);
    void ApplyMatterSurfaces(FileSceneRuntime& runtime);
    void EvictMatterCanvasTile(FileSceneRuntime& runtime, std::vector<Accumulation::Splat>& splats);
    std::map<std::pair<std::string, float>, std::uint32_t> m_matterMarkTemplates;
    struct MatterCanvasState
    {
        std::deque<std::uint64_t> owned;
        std::unordered_set<std::uint64_t> known;
        std::uint64_t canvasToVolume = 0;
        bool session = false;
    };
    MatterCanvasState m_matterCanvases;
    std::vector<MatterSurfaceRecordGpu> m_matterSurfaceRecords;
    // Matter MP5 (EngineMatterAudio.cpp): the impact audio frames read back become looping FMOD events per busy 2 m cell and kind and
    // hero one-shots, while `live` (a game session with audio running); otherwise every loop stops.
    void UpdateMatterAudio(bool live);
    // Matter MP6 (design §11, EngineMatterWeather.cpp): the weather volume's precipitation and rows, and the automatic weather volume
    // (in a scene) while the Weather Field precipitates at the camera.
    // `sceneRows`: the scene's own substance rows (Engine's sit above them, EngineSubstanceRows).
    void ApplyMatterWeather(bool inScene, MatterFrameInput& frame, std::size_t sceneRows);
    // Matter MP6 (design 12.4, MatterScripting.cpp): the scripts' requests applied to the frame (volume switches, emitter rates,
    // bursts, impact spray).
    void ApplyMatterScripts(FileBackedDemoScene* scene, MatterFrameInput& frame, std::size_t sceneRows);
    struct MatterAudioLoop
    {
        Audio::EventHandle handle;
        bool started = false;
        std::uint32_t kind = 0;
        std::uint32_t surface = 0;
        float rate = 0.0f;
        float energy = 0.0f;
        float quiet = 0.0f;
        std::array<float, 3> position{};
    };
    struct MatterAudioState
    {
        std::map<std::uint64_t, MatterAudioLoop> loops;
        std::map<std::string, std::optional<Audio::Guid>> events;
        struct
        {
            std::uint64_t frames = 0;
            std::uint64_t impacts = 0;
            std::uint64_t heroes = 0;
            std::uint32_t loops = 0;
        } statistics;
    };
    MatterAudioState m_matterAudio;
    // Matter MP6 (design 12.2, Save State; EngineMatterSave.cpp): the keys of the last published frame's volumes whose Save option is
    // on; a saved game's particles waiting for their substances to load (by reference) before they go back.
    std::vector<std::uint64_t> m_matterSaveKeys;
    struct MatterRestoreState
    {
        std::vector<std::string> references;
        std::vector<MatterSavedVolume> volumes;
        std::uint32_t frames = 0;
    };
    std::optional<MatterRestoreState> m_matterRestore;
    // Asks the renderer for the saved volumes' particles (false: none to save).
    bool BeginMatterSave();
    // The particles read back, encoded into `bytes`; false while the readback is still on its way.
    bool TakeMatterSave(const FileSceneRuntime& runtime, std::vector<std::byte>& bytes);
    // A loaded game's particles, put back once their volumes run (ApplyMatterRestore, each published frame).
    void LoadMatterSave(const std::vector<std::byte>& bytes);
    void ApplyMatterRestore(const FileSceneRuntime* runtime);
    // ECS phase 6 (6b): an Editor deletion committed in place on the stable slots (true), or false when the membership path must
    // run (nothing staged or changed). The commit's duration is kept for the harness.
    bool DeleteObjectInPlace(FileBackedDemoScene& owner, const SceneObjectMetadata& target);
    // ECS phase 6 (6c): an undo or redo whose recorded delta only removes objects (undo of a creation or duplication, redo of a
    // deletion), committed in place when the objects are exactly as recorded; false (nothing changed) otherwise.
    bool ReplayRemovalInPlace(IDemoScene& scene, const Editor::HistoryReplayRequest& request);
    // ECS phase 6 (6f): ... and one whose delta only inserts root objects (undo of a deletion, redo of a creation).
    bool ReplayInsertionInPlace(IDemoScene& scene, const Editor::HistoryReplayRequest& request);
    // The insertion itself (replays and duplication): the runtime commits in place and the mesh residency path is handed the
    // pending meshes. False (counted and logged as a fallback to the membership path, nothing changed) when not possible.
    bool CommitInsertionInPlace(FileBackedDemoScene& owner, std::span<const SceneStructureDelta::PlacedObject> arriving,
        const char* action);
    // `level` is the World's Local Level they came with, if any.
    void ScheduleInsertedMeshes(FileBackedDemoScene& owner, const std::vector<RenderObjectID>& slots,
        std::size_t level = ResidencyOrder::NoLevel);
    // Keeps the mesh import queue and the residency scan current across a streamed level's batch.
    void AcceptStreamedMeshChange(FileBackedDemoScene& owner, std::uint64_t previousRevision,
        std::span<const SceneStructureDelta::PlacedObject> inserted, std::span<const std::string> removed);
    // ECS phase 9 (9d-3): a Local Level of the open World loaded or unloaded at an idle boundary (no pending operation, residency
    // canceled first); the Engine adopts the new structure and schedules the level's meshes; the scene history clears itself (the structure revision moved outside it; its
    // entries may name the level's objects). Refused during Play. `source` as FileBackedDemoScene::LoadCompositeLevel.
    bool LoadCompositeLevel(std::size_t levelIndex, const CompositeWorldSource* source, std::string& error);
    bool UnloadCompositeLevel(std::size_t levelIndex, std::string& error);
    // ECS phase 9 (9d-4, 9d-5): staged level loads. A request reads and composes the member on the loader (worker threads, or the
    // owner thread in the deterministic mode); completions commit in request order at an idle editing boundary
    // (AdvanceLevelLoads, each frame), each commit recorded in the commit log with a digest of the resulting state.
    bool RequestCompositeLevelLoad(std::size_t levelIndex, std::string& error);
    // ECS phase 9 (9e-8): an unload in frame-budgeted batches, in request order with the loads (the dirty pin checked now and at
    // its start).
    bool RequestCompositeLevelUnload(std::size_t levelIndex, std::string& error);
    // Looks a staged level's files up on a worker, by its sequence, before its commit asks for them.
    void WarmLevelAssets(const StagedLevel& staged);
    std::map<std::uint64_t, JobPool::Handle> m_levelAssetWarming;
    void AdvanceLevelLoads();
    // Level streaming (LevelStreamingControl.cpp): decides once a frame which Local Levels of the open World load and unload.
    void AdvanceLevelStreaming(float deltaTime);
    void ApplyLevelStreamingDecisions(FileBackedDemoScene& owner, float deltaTime);
    void RefreshStreamedLevels(FileBackedDemoScene& owner);
    // Chooses whose sky, fog and exposure this frame shows and starts the sky's change. Before the frame reads its sky.
    void ChooseLevelEnvironment(FileBackedDemoScene* owner, const RendererOptions& options);
    // Blends the World's fog and exposure with the chosen level's.
    void ApplyLevelEnvironment(const FileBackedDemoScene* owner, EnvironmentalHazeSettings& haze, MistRenderSettings& mist,
        RendererOptions& options);
    void ProcessLevelStreamingRequests(FileBackedDemoScene& owner);
    LevelStreaming::Level DescribeStreamedLevel(FileBackedDemoScene& owner, std::size_t levelIndex) const;
    // Takes one level's placement, settings, state and unsaved edits over into the controller.
    void RefreshStreamedLevel(FileBackedDemoScene& owner, std::size_t levelIndex);
    // The levels this person had loaded in the World, from their personal workspace file.
    ProjectCompositeWorld::LevelChoice EditorLevelChoice() const;
    void RecordEditorLevelSet(const CompositeWorld& world);
    void KeepLevelLoaded(std::size_t levelIndex, bool keep);
    SceneLevels::LevelState StreamedLevelState(const FileBackedDemoScene& owner, std::size_t levelIndex) const;
    bool SubmitLevelLoad(FileBackedDemoScene& owner, std::size_t levelIndex, std::string& error);
    bool QueueLevelUnload(FileBackedDemoScene& owner, std::size_t levelIndex, std::string& error);
    void CancelRequestedLevelLoad(std::size_t levelIndex);
    // Tells the running game's scripts.
    void DeliverLevelEvents(FileBackedDemoScene& owner, std::size_t first);
    std::string FindLevelByName(std::string_view name) const;
    // Play in a World: the game's sources choose the levels, not what the Editor had loaded, and Stop returns to the Editor's.
    void BeginWorldPlay(FileBackedDemoScene& owner);
    void EndWorldPlay(FileBackedDemoScene& owner);
    void RestartLevelStreaming(FileBackedDemoScene& owner);
    std::vector<LevelStreaming::Source> PlaySources(FileBackedDemoScene& owner, float deltaTime);
    void SetPlayLevelActive(FileBackedDemoScene& owner, std::size_t levelIndex, bool active);
    std::optional<std::map<std::string, bool>> HeldLevels() const;
    void FreezeBodiesOverInactiveLevels(FileBackedDemoScene& owner);
    bool m_worldPlay = false;
    std::vector<bool> m_keptBeforePlay;
    struct PlaySourceMotion
    {
        Vector3 position;
        Vector3 velocity;
    };
    std::map<std::string, PlaySourceMotion> m_playSourceMotion;
    double m_nextBodyFreezeCheck = 0.0;
    // A loading screen waits: streaming may take long frames.
    bool IsLoadingScreenShown() const;
    LevelStreaming::Controller m_levelStreaming;
    LevelScriptService m_levelScripts{m_levelStreaming, [this](std::string_view name) { return FindLevelByName(name); }};
    LevelStreamingView m_levelStreamingView;
    GameSaveService m_gameSaves{m_gameRuntime, [this] { return PlayedScene(); },
        [this](std::string_view level) { return m_levelScripts.FindLevelID(level); }};
    // The weather is a loaded game's.
    bool m_weatherLoaded = false;
    FileSceneRuntime* PlayedScene();
    // The loading screen also waits for a loaded game's first sky.
    bool IsLoadedWeatherPending() const
    {
        return m_weatherLoaded && m_weather.IsWaitingForFirstState();
    }
    // Before every start of the game.
    void BeginGameSession(FileSceneRuntime& runtime);
    // Once per frame, before the game's update. `start` starts the game again after it stopped, which a load does; false when that fails.
    bool AdvanceGameSaves(FileSceneRuntime& runtime, const std::function<bool(std::string&)>& start, std::string& error);
    void CancelGameRestart();
    // Shutdown: a save under way is completed.
    void FinishGameSaves();
    bool StartEditorGame(FileSceneRuntime& runtime, std::uint32_t viewWidth, std::uint32_t viewHeight, std::string& error);
    // After every start. `world`: null in a plain scene.
    void FinishGameStart(FileSceneRuntime& runtime, FileBackedDemoScene* world);
    std::uint64_t m_levelStreamingRuntime = 0;
    double m_levelStreamingSeconds = 0.0;
    // All levels are taken over on the next frame; otherwise a few each frame, from the cursor.
    bool m_levelStreamingRefresh = true;
    std::size_t m_levelStreamingCursor = 0;
    LevelStreaming::Crossings m_levelCrossings;
    // Per level, whether it streams by distance, and the loaded Streaming Crossings' lists that came from, of which one is compared
    // each frame.
    std::vector<bool> m_levelsByDistance;
    struct CrossingLists
    {
        std::string objectID;
        std::vector<std::string> load;
        std::vector<std::string> unload;
    };
    std::vector<CrossingLists> m_crossingLists;
    std::size_t m_crossingListCursor = 0;
    void RefreshCrossingLists(FileBackedDemoScene& owner,
        const std::vector<StreamingInstance<const StreamingCrossingComponent*>>& crossings, bool all);
    // A loaded game's, until its World starts.
    std::optional<std::map<std::string, bool>> m_savedHeldLevels;
    LevelStreaming::EnvironmentChooser m_environmentChooser;
    LevelStreaming::EnvironmentBlend m_environmentBlend;
    std::optional<std::size_t> m_environmentLevel;
    // How long the change to or from the chosen level takes: the level's own blend time, kept for the way out.
    float m_environmentBlendSeconds = 0.0f;
    bool m_anyOwnEnvironment = false;
    bool m_anyOwnSky = false;
    bool m_streamAroundCamera = false;
    // The World that opened around the camera because its saved set of levels would not fit.
    std::string m_openedAroundCamera;
    std::optional<Vector3> m_levelStreamingCamera;
    // Where this frame's sources are.
    std::vector<PlacementTranslation> m_levelViewers;
    // The running World bake, the scene session it belongs to, and what is known of each level's bakes (by level index).
    std::unique_ptr<WorldBakes::Job> m_worldBake;
    std::uint64_t m_worldBakeRuntime = 0;
    std::vector<WorldBakes::LevelStatus> m_levelBakes;
    // `level`: only that one.
    void StartWorldBake(FileBackedDemoScene& owner, WorldBakes::Mode mode, std::optional<std::size_t> level = std::nullopt);
    void AdvanceWorldBake(FileBackedDemoScene* owner);
    // Levels the person keeps loaded, and those whose unsaved edits they chose to drop.
    std::vector<bool> m_keptLevels;
    std::set<std::size_t> m_discardedLevels;
    // Why each level's unload was last refused.
    std::map<std::size_t, std::string> m_levelUnloadRefusals;
    // Loads submitted and not committing yet: level index to loader sequence.
    std::map<std::size_t, std::uint64_t> m_requestedLevels;
    double m_lastLevelWorkMilliseconds = 0.0;
    // Frames in a row in which mesh residency waited because a level's batch took the frame's streaming time.
    int m_residencyYieldedFrames = 0;
    // Mesh batches' pacing: the main-thread time this frame's batch may take, what batches cost, how many the GPU may hold, and
    // the frame the current batch was submitted in.
    double m_residencyBudgetMilliseconds = ResidencyPacing::FrameBudgetMilliseconds;
    ResidencyPacing::BatchCost m_residencyCost;
    ResidencyPacing::Depth m_residencyDepth;
    ResidencyPacing::TriangleBudget m_residencyTriangles;
    ResidencyPacing::SpareGpuTime m_residencySpareGpu;
    std::uint64_t m_residencySubmittedFrame = 0;
    // C9 (W-20b): a streamed mesh batch is staged in one frame and its candidate prepared in the next
    // (ResidencyPreparationSplitEnabled). The frame whose preparation moved, whether it still waits, and what staging cost there.
    std::uint64_t m_residencyPreparationDeferredFrame = 0;
    bool m_residencyPreparationWaiting = false;
    double m_residencySplitStageMilliseconds = 0.0;
    // Everything streaming did on the main thread last frame: decisions, level work and mesh publication.
    double m_lastStreamingMilliseconds = 0.0;
    double m_lastLevelControlMilliseconds = 0.0;
    void SetLevelLoaderMode(LevelLoader::Mode mode, std::size_t workers = 1);
    std::uint64_t LevelStateDigest(const FileBackedDemoScene& owner, std::size_t levelIndex) const;
    std::unique_ptr<LevelLoader> m_levelLoader;
    // ECS phase 9 (9d-4): a session (runtime identity) whose Local Levels are loaded at run time gets automatic mesh residency
    // even when it was activated synchronously: a committed level's meshes arrive pending and need the residency path.
    std::uint64_t m_levelResidencyRuntime = 0;
    void EnsureLevelMeshResidency(FileBackedDemoScene& owner);
    std::deque<StagedLevel> m_stagedLevels;
    // ECS phase 9 (9e-7): the staged level committing in batches (its record for the commit log) and the frames it waited for an
    // outstanding residency candidate.
    std::optional<LevelCommitRecord> m_committingLevelRecord;
    std::deque<std::size_t> m_pendingLevelUnloads;
    std::optional<LevelCommitRecord> m_unloadingLevelRecord;
    // ECS phase 9 (9e-9, P9): each loaded level's manifest (by level index) and the World's aggregate reference counts; the
    // committed levels waiting for their reveal gate (every mesh resident, or the wait budget spent); the lifecycle events,
    // queued as they happen and delivered at the start of the next frame (the availability queue's position).
    // ECS phase 9 (final review, streaming design 19.9): Activated and Deactivating when a streamed level joins and leaves the
    // simulation during Play; Failed when a staged load, commit or unload is refused. The queue is Engine-side (delivered at
    // the start of the next frame, at the availability queue's position) rather than in the ECS structural event queue.
    enum class LevelEventType
    {
        Loading,
        Committed,
        Revealed,
        Hidden,
        Unloading,
        Unloaded,
        Activated,
        Deactivating,
        Failed
    };
    struct LevelEvent
    {
        LevelEventType type = LevelEventType::Loading;
        std::string levelID;
        std::uint64_t frame = 0;
    };
    std::map<std::size_t, LevelManifest> m_levelManifests;
    std::map<std::string, std::uint32_t> m_levelAssetReferences;
    struct RevealWait
    {
        std::size_t levelIndex = 0;
        int frames = 0;
        std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
        // The residency's published count when `since` was last set: a level whose meshes are still landing goes on waiting.
        std::size_t published = 0;
    };
    std::vector<RevealWait> m_levelRevealWaits;
    // How long a level waits without any mesh landing before it shows without the missing ones (a mesh that cannot load).
    static constexpr std::chrono::seconds LevelRevealWait{15};
    std::vector<LevelEvent> m_queuedLevelEvents;
    std::vector<LevelEvent> m_deliveredLevelEvents;
    std::uint64_t m_levelEventFrame = 0;
    std::optional<std::pair<std::size_t, LevelManifest>> m_committingManifest;
    // ECS phase 9 (9f): Local Level loads and unloads during Game Play (runtime and harness code; Editor World Play stays refused,
    // W-07). Off by default. A requested load commits no earlier than PlayCommitDelayFrames after its request (the commit frame
    // does not follow worker timing) and activates PlayActivationDelayFrames after its last batch; on Stop the World returns to
    // the level set loaded before Play (D1).
public:
    void SetPlayLevelStreaming(bool enabled) noexcept
    {
        m_playLevelStreaming = enabled;
    }
private:
    bool m_playLevelStreaming = false;
    // Warnings about references resolving empty after a Play-time unload (one per unload).
    int m_playLevelUnloadWarnings = 0;
    // The last level load or unload failure (harnesses print it; the Editor log has it too).
    std::string m_lastLevelStreamError;
    static constexpr std::uint64_t PlayCommitDelayFrames = 30;
    static constexpr int PlayActivationDelayFrames = 30;
    std::map<std::size_t, std::uint64_t> m_levelRequestFrames;
    std::optional<std::vector<bool>> m_prePlayLoadedLevels;
    bool PlayStreamingActive() const noexcept;
    void RestorePrePlayLevels(FileBackedDemoScene& owner);
    void QueueLevelEvent(LevelEventType type, const std::string& levelID, const std::string& error = {});
    // Whether every material of the level draws with its own textures, so its reveal shows no plain white surface.
    bool AreLevelTexturesReady(const FileBackedDemoScene& owner, std::size_t levelIndex) const;
    void AdvanceLevelReveals(FileBackedDemoScene& owner);
    // Debug: the aggregate equals the loaded levels' registry recount.
    void AuditLevelReferences(const FileBackedDemoScene& owner) const;
    // Memory expansion phase C: keeps the active World catalog's per-level asset references in step with the loaded levels and
    // advances its warm cache (FileSceneAssetCatalog::AdvanceWarmCache).
    void AdvanceAssetWarmCache();
    int m_levelCommitWaitFrames = 0;
    // The commit's frame budget (ENGINE_LEVEL_COMMIT_BUDGET_MS, default 2 ms).
    std::uint64_t LevelCommitBudgetNs() const;
    // Stops the batched commit under way (what it inserted is removed; the level stays unloaded).
    bool CancelLevelCommit(std::string& error);
    // During Play, after a load that was canceled or failed part-way: the session forgets the objects it had taken (or stops).
    void FinishCanceledLevelSession(FileBackedDemoScene& owner, std::string sessionError);
    LevelCommitLog m_levelCommitLog;
    std::uint64_t m_inPlaceStructureFallbacks = 0;
    // The first renderer frame serial at which a residency publication may happen (the frame after an insertion lands).
    std::uint64_t m_residencyPublicationHoldUntil = 0;
    double m_lastInPlaceStructureEditMilliseconds = 0.0;
    // M3.5 ENGINE_DIAG_LIGHT_PUBLICATION_VERIFY (Debug): cached-snapshot checks made and differences found.
    mutable std::uint64_t m_lightPublicationVerifications = 0;
    mutable std::uint64_t m_lightPublicationMismatches = 0;
    // Bounded diagnostics, logged only when the named set changes, never once per frame.
    void ReportLightOmissions(const std::vector<std::string>& rejected, const char* context,
        std::string& lastReported) const;
    mutable std::string m_lightingOmissions;
    mutable std::string m_lightWireframeOmissions;
    mutable std::string m_lightingCaptureError;
    bool BeginPrimitiveCreation(const Editor::PrimitiveCreationRequest&, std::string& error);
    bool BeginEmptyObjectCreation(const Editor::EmptyObjectCreationRequest&, std::string& error);
    bool BeginCameraObjectCreation(const Editor::CameraObjectCreationRequest&, std::string& error);
    bool BeginLightObjectCreation(const Editor::LightObjectCreationRequest&, std::string& error);
    bool BeginProbeVolumeObjectCreation(const Editor::ProbeVolumeObjectCreationRequest&, std::string& error);
    bool BeginDecalObjectCreation(const Editor::DecalObjectCreationRequest&, std::string& error);
    // CAM.4 packaged camera policy: whether StartPackagedGame requires a Main Camera.
    bool AdmitPackagedMainCamera(const FileSceneRuntime& runtime, std::uint32_t payloadVersion, std::string& error);
    bool m_packagedMainCamera = false;

    // PS.4: the packaged game's rendering configuration, resolved once in preflight from its cooked Project
    // Settings (no session overrides), and the last requested/effective lighting report logged.
    RenderingConfiguration m_packagedRenderingConfiguration;
    ProjectLightingMode m_packagedRequestedLightingMode = ProjectLightingMode::Legacy;
    // The cooked settings themselves, for what is applied outside the rendering configuration (NVIDIA Reflex: Off for an
    // archive cooked before Reflex existed).
    RenderingSettings m_packagedRenderingSettings;
    std::string m_packagedLightingReport;
    bool m_packagedFirstPathTraceImageLogged = false;
    void ReportPackagedLightingMode(double renderMilliseconds);
    // R1.1: resolves the active archive scene's cooked AIR configuration into m_airConfiguration and reports, once per scene, that it
    // requests simulation. R1.5b: the packaged frame then requests AIR when PreparePackagedAir initialized it.
    void ResolvePackagedAirConfiguration(const FileBackedDemoScene& scene);
    // R1.2b/R1.5b: the packaged frame's fog request: the haze, and the AIR mist while packaged AIR runs, both through the Original
    // Raymarch (RestrictToPackagedVolumetrics); nullopt with neither.
    std::optional<AirMistRenderRequest> BuildPackagedFogRequest(const FileBackedDemoScene& scene, RendererOptions& options);

    // Checked insertion of one new authored object at the end of the scene, selected after
    // creation, as one history entry. prepareObject builds it from the captured document.
    using PrepareCreatedObject = std::function<bool(const std::filesystem::path& project, const SceneDocument& document,
        SceneObjectDocument& object, std::string& error)>;
    bool BeginObjectCreation(std::uint64_t runtimeIdentity, std::uint64_t historyEpoch, const char* operationName,
        const PrepareCreatedObject& prepareObject, std::string& error);
    // ... and a mesh-less root object created in place into a retired slot (same contract).
    bool CreateObjectInPlace(FileBackedDemoScene& owner, const std::filesystem::path& project, std::uint64_t historyEpoch,
        const PrepareCreatedObject& prepareObject);
    bool BeginEditorMembership(Editor::HistoryReplayRequest,bool replay,std::string& error,
        std::optional<SceneObjectMetadata> deletion = {});
    bool BeginEditorMembershipDeletion(const SceneObjectMetadata&,std::string&);
    bool AdvanceEditorMembership();
    void CancelEditorMembership(const std::string&);
    void PopulateArchiveScene(std::shared_ptr<const CookedScene::ArchiveScene>);
    // S0.5: requests the active scene's environment asynchronously (see SceneEnvironment.cpp); PollSceneEnvironment
    // observes the request once per frame. m_sceneEnvironmentTicket is 0 when no request is observed.
    bool ApplySceneEnvironment(std::string& error, bool activation = false);
    void PollSceneEnvironment();
    std::uint64_t m_sceneEnvironmentTicket = 0;
    bool m_sceneEnvironmentActivation = false;
    // Physical sky S4, HDRI option A: the observed ticket is the renderer's HDRI sky request (QuerySkyHdri), and the runtime
    // identity of the scene whose HDRI sky was requested (0: none; that scene's frames set RendererOptions::hdriSky).
    bool m_sceneEnvironmentTicketIsSky = false;
    std::uint64_t m_skyHdriRuntimeIdentity = 0;
    float ActiveEnvironmentRadianceScale() const;
    float ActiveEnvironmentRotationDegrees() const;
    void RefreshSceneEnvironmentCalibration();
    // Whether this frame's active scene renders the HDRI sky it requested.
    bool ActiveSceneUsesSkyHdri() const;
    // The HDRI calibration ApplySceneEnvironment last applied (NaN before the first), and the rotation.
    float m_appliedEnvironmentRadianceScale = std::numeric_limits<float>::quiet_NaN();
    float m_appliedEnvironmentRotationDegrees = std::numeric_limits<float>::quiet_NaN();
    // Set on scene activation; the next frame's automatic exposure snaps to its target.
    bool m_exposureResetPending = true;
    // Whether the last frame was drawn behind the loading screen (TakeExposureReset).
    bool m_exposureCovered = false;
    // Whether this frame's automatic exposure snaps to its target: after a scene activation, behind a World's loading screen and
    // on the first frame after it.
    bool TakeExposureReset();
    bool AssignSceneEnvironment(size_t index, std::string& error);
    // Builds the game startup scene from its saved file (see ResolveBuildStartupScene). A dirty
    // active startup scene is refused, setting *startupSceneUnsaved, unless saveStartupScene asks
    // to save it first through the File > Save service; unsaved edits are never packaged.
    // Cooked-game port (audit G9): a Local Level's startup scene copy gets the environment the Editor shows it with
    // (ResolveSceneEnvironment with its owning World), every group stored and overridden, because a packaged game reads
    // only the cooked scene's own values and never its World. The saved scene file is not changed.
    void CookEffectiveEnvironment(SceneDocument& document) const;
    bool StartBuildGame(BuildGame::Settings, std::string&, bool saveStartupScene = false,
        bool* startupSceneUnsaved = nullptr);

    // The scene Build Game packages: the manifest's settings.startupScene when configured (an
    // invalid configured scene fails; there is no fallback), otherwise the active saved scene.
    struct BuildStartupScene
    {
        std::filesystem::path path;
        bool configured = false;

        // Set when the startup scene is the active editable scene, whose edits may be unsaved.
        FileBackedDemoScene* activeOwner = nullptr;
    };

    bool ResolveBuildStartupScene(BuildStartupScene& startup, std::string& error);

    // Validates scene as the active project's game startup scene (an empty path clears the
    // setting) and persists it to the locked manifest; the context changes only after success.
    bool SetProjectStartupScene(const std::filesystem::path& scene, std::string& message);

    // PS.1 explicit save of the active project's ProjectSettings.json, under the same Editor, lock
    // and ownership rules as the startup scene. Nothing else writes the file.
    bool SaveProjectSettings(const ProjectSettings& settings, std::string& message);

    // Fail-closed state after full manifest ownership (lock + verified pin) could not be confirmed.
    // Project writes, scene lifecycle, builds and file-drop imports are refused; the Editor shows a
    // blocking prompt offering only Retry (re-verify ownership) or Close (controlled shutdown that
    // skips project writes). Other Editors stay excluded by the byte-range lock throughout.
    bool m_projectOwnershipLost = false;
    void FailClosedProjectOwnership(const std::string& reason);
    void ProcessProjectOwnership();

    // Project containment and existence rules shared with File > Open/Save Scene.
    bool ResolveEditorSceneLocation(const std::filesystem::path& requested, bool mustExist,
        std::filesystem::path& resolved, std::string& error) const;
    BuildGame::Service m_buildGame;
    std::string m_buildGameLastMessage="Ready.";
    EngineStartup m_startup;

    enum class SceneSource
    {
        Archive,
        SphereGridDemo,
        CleanUnsaved,
        SavedFile
    };

    bool InitializeScene(SceneSource source);
    bool InitializeProjectScene();
    void ProcessProjectBrowserRequest(const ProjectBrowser::Request& request);
    ProjectBrowser m_projectBrowser;
    std::filesystem::path m_initialScenePath;
    std::string m_projectNotice;

    // PR.5 personal state. Inactive unless m_startup.persistPersonalSettings. The *Saved strings
    // hold the last loaded or written serialization so unchanged state is never rewritten.
    void LoadEditorPreferences();
    void ConfigureImGuiSettingsLocation();
    void LoadProjectWorkspace();
    void RecordRecentProject();
    void RecordLastEditedScene();
    void SaveEditorPreferences();
    void SaveProjectWorkspace();
    // T-15: the same save with the file write (a flushed atomic replace, 20-60 ms) on a worker; used when a scene activation
    // records the last edited scene. ENGINE_WORKSPACE_ASYNC_SAVE=0: written here, as before.
    void SaveProjectWorkspaceOnWorker();
    // Waits for a worker write and takes its result (every other save, load and shutdown goes through here first).
    void FinishProjectWorkspaceWrite();

    bool m_personalSettingsActive = false;
    std::filesystem::path m_personalSettingsDirectory;
    EditorPreferences m_editorPreferences;
    PersonalSettingsFile::Status m_editorPreferencesStatus = PersonalSettingsFile::Status::Missing;
    std::string m_editorPreferencesSaved;
    std::optional<ProjectWorkspace> m_projectWorkspace;
    PersonalSettingsFile::Status m_projectWorkspaceStatus = PersonalSettingsFile::Status::Missing;
    std::string m_projectWorkspaceSaved;
    struct ProjectWorkspaceWrite
    {
        std::string contents;
        bool succeeded = false;
        std::string error;
    };
    std::shared_ptr<ProjectWorkspaceWrite> m_projectWorkspaceWrite;
    JobPool::Handle m_projectWorkspaceWriteJob;

    // ImGui keeps this pointer until its context is destroyed in Renderer shutdown.
    std::string m_imguiSettingsPath;

    // Startup data carried between phases. The archive is released once its scene is active.
    std::chrono::steady_clock::time_point m_initializationStarted;
    std::shared_ptr<const CookedScene::ArchiveScene> m_startupArchive;
    bool m_rendererAttempted = false;
    bool m_windowInitialized = false;
#if !defined(NDEBUG) && defined(ENGINE_HAS_VERIFICATION)
    bool VerifyCookedMeshLifecycle(const std::filesystem::path& scenePath);
#endif
    void ProcessMeshResidencyDiagnostics();
    void RequestDiagnosticMeshResidency();
    void AdvanceDiagnosticMeshPreparation();
    bool BeginMeshResidencyRequest(const SceneObjectMetadata& selection, bool automatic);
    void StartAutomaticMeshResidency();
    void OnFileSceneActivated(std::chrono::steady_clock::time_point started);
    void ContinueAutomaticMeshResidencyAfterReplacement(std::uint64_t previousRuntimeIdentity) noexcept;
    void AdvanceAutomaticMeshResidency();
    // ECS phase 9 (9c-4): drawn spawns. Stages the runtime slots awaiting a resident (catalog-retained) mesh as one slot-keyed
    // batch on the single publication slot, ahead of the authored scan but never twice in a row while the authored scan has work
    // waiting (they alternate). A slot a publication did not draw is retried; after three such attempts it is left pending.
    void AdvanceSpawnResidency();
    // Threads: every Thread Set's cells as runtime render slots (ThreadCellPresenter), before the spawn residency draws them.
    void AdvanceThreadCells();
    // UV tiling per mesh and object (U1-U3): swaps authored objects between their mesh and its derived copies with baked UVs
    // (SurfaceUVPresenter), as one batch on the single residency publication slot when the spawn residency leaves it idle.
    void AdvanceSurfaceUV();
    SurfaceUVPresenter m_surfaceUV;
    bool m_surfaceUVOutstanding = false;
    bool m_surfaceUVTookLast = false;
    // The stand-ins of Local Levels that are not loaded. After the levels' own changes, so a reveal swaps the two in one frame.
    void AdvanceLevelProxies();
    // Streaming phase 1 (p1-02): FileSceneRuntime::ReserveRuntimeSlots grew the active scene's render slots in place (the
    // renderer's membership with them), so the frame needs no rebuild of the scene's GPU resources. Only when the renderer had
    // the structure from before the growth.
    void AdoptSlotGrowth(const Scene& scene, std::uint64_t structureBefore);
    ThreadCellPresenter m_threadCells;
    LevelProxyPresenter m_levelProxies;
    void PruneSpawnResidency(FileSceneRuntime& runtime);
    // ECS phase 9 (9c-5): awaiting slots' prerequisites. Imports of meshes that are not resident go to the S0.4 import prefetch
    // (integrated only at the spawn residency's idle boundary); a material not admitted is admitted during Play through the
    // incremental admission path (one at a time; 9c-1 keeps the session), and its slots are then presented pending.
    void AdvanceSpawnPrerequisites(FileBackedDemoScene& scene, bool idle);
    struct SpawnMaterialAdmission
    {
        std::string reference;
        AssetID material;
        std::uint64_t ticket = 0;
        std::shared_ptr<const ProjectMaterialPreparationService::Candidate> candidate;
        bool admissionStarted = false;
        int frames = 0;
    };
    std::optional<SpawnMaterialAdmission> m_spawnMaterialAdmission;
    // References a spawn could not get (a failed import or admission): their slots stay undrawn.
    std::vector<std::string> m_spawnUnavailableReferences;
    std::uint64_t m_spawnResidencyRuntime = 0;
#if defined(ENGINE_HAS_VERIFICATION)
    // ECS phase 9 (9c-4): the spawn-fairness harness starts Play while authored meshes still stream.
    bool m_playBeforeStreamingSettledForTesting = false;
#endif
    bool m_spawnResidencyOutstanding = false;
    bool m_spawnResidencyTookLast = false;
    // Publications the spawn residency left to waiting authored residency (the fairness rule; diagnostics).
    std::uint64_t m_spawnResidencyYields = 0;
    std::vector<std::pair<RenderObjectID, Ecs::Entity>> m_spawnResidencyBatch;
    // Slots a spawn batch takes: halved when a batch exceeds the BLAS work budget, doubled again after a publication.
    std::size_t m_spawnResidencyBatchLimit = FileSceneRuntime::MaxMeshResidencyBatch;
    // How the outstanding spawn batch ended (set by the publication and rejection paths).
    bool m_spawnResidencyPublished = false;
    bool m_spawnResidencyDisplaced = false;
    bool m_spawnResidencyOverBudget = false;
    // failedObjectID names the batch entry responsible for a rejection, when known.
    void FinishAutomaticMeshResidency(MeshResidencyPublication::Status status, std::string_view failedObjectID = {});
    void RejectMeshResidencyRequest(const std::string& message,
        MeshResidencyPublication::Status status = MeshResidencyPublication::Status::Failed,
        std::string_view failedObjectID = {});
    std::optional<MeshResidencyCandidate> DescribeSynchronousMeshCandidate(FileBackedDemoScene& scene,
        const SceneObjectMetadata& selection);
    void SubmitAutomaticResidencyBatch(FileBackedDemoScene& scene,
        const std::vector<FileSceneRuntime::MeshResidencyRequest>& batch);
    bool IsTerminalAutomaticFailure(const SceneObjectMetadata& selection) const;
    // Whether every acoustic mesh of the scene has geometry to bake from: nullopt when ready (including when nothing is acoustic),
    // otherwise why not. Read-only, from the automatic residency state: loading, a recorded terminal failure (missing file or
    // unloadable source), or nothing loading it.
    std::optional<std::string> DescribeAcousticGeometryReadiness(const FileBackedDemoScene& scene) const;
    std::string GetMeshSourceIdentity(const SceneObjectMetadata& selection) const;

    struct AutomaticMeshResidency
    {
        struct Failure
        {
            SceneObjectMetadata selection;
            std::string sourceIdentity;
        };

        std::vector<Failure> failures; // At most one current failure per runtime object (RayTracingSceneResources::MaxCandidateObjects).
        std::uint64_t runtimeIdentity = 0;
        std::uint64_t structureRevision = 0;
        size_t cursor = 0;
        // Slots a streamed level filled, or a canceled batch gave back: looked at before the scan over every slot goes on. Once
        // that scan has covered the scene, only these need a look.
        ResidencyOrder pending;
        bool slotsScanned = false;
        size_t eligible = 0;
        size_t published = 0;
        size_t initiallyResident = 0;
        size_t stale = 0;
        bool enabled = false;
        bool settled = false;
        // Mesh loading P5: true until the session's residency first settles (the scene is opening); batches use the bulk
        // stage budget meanwhile.
        bool opening = true;
        // The runtime state (document edit revision, validity epoch, residency revision) when the current scan started, and
        // when the last complete scan started. While settled with no recorded failure, an unchanged state cannot hold new
        // work, so the periodic rescan is skipped.
        std::array<std::uint64_t, 3> scanStartState{};
        std::array<std::uint64_t, 3> scannedState{};
        std::chrono::steady_clock::time_point activated;
        std::chrono::steady_clock::time_point retryAfter;
        std::string backpressure;

        // Bounded batching. An unattributed multi-object failure halves the limit
        // until a publication succeeds; an attributed object is retried alone.
        size_t batchLimit = MinimumResidencyBatch;

        // W6.4: frame-budgeted batch size, between MinimumResidencyBatch (the former fixed size) and the renderer bound. After
        // each published batch: doubled when the batch was full and its worst main-thread residency stage (scan, staging and
        // candidate preparation, or publication) stayed under half the budget; halved when it exceeded the budget.
        size_t adaptiveLimit = MinimumResidencyBatch;
        double batchWorstStageMilliseconds = 0.0;
        size_t completedBatch = 0;
        bool adaptationPending = false;
        std::string isolate;
        size_t batchesPublished = 0;

        // Observation-only streaming counters, reported once at settlement.
        size_t frames = 0;
        size_t idleFrames = 0; // No request outstanding; scanning or cooling down.
        size_t requests = 0;
        size_t workerPendingFrames = 0;
        size_t publicationAttempts = 0;
        std::vector<std::pair<std::string, size_t>> retries; // By readiness message.
        std::chrono::steady_clock::time_point lastPublished;
        const char* blockedReason = nullptr; // Current scheduler gate; reported only once persistent.
        std::chrono::steady_clock::time_point blockedSince;
        size_t blockedSinceFrame = 0;
        bool blockedReported = false;
    };

    AutomaticMeshResidency m_automaticMeshResidency;

    // W6.4: the smallest adaptive residency batch (the pre-W6.4 fixed size), so no scene batches less than before.
    static constexpr size_t MinimumResidencyBatch = 32;
    // The same once a scene has opened, where an even frame time counts for more than how soon a level appears.
    static constexpr size_t MinimumStreamingBatch = 12;
    // Called once per frame after the publication boundary: records the outstanding batch's stage costs and applies a
    // published batch's adaptation.
    void ObserveAutomaticResidencyFrame();
    static std::size_t ResidencyNewGeometryBudget();

    // S0.4: bounded import prefetch for automatic residency. While the scheduler waits on an object whose FBX mesh is not yet
    // catalog-retained, the preparation service is given up to MaxMeshImportPrefetch distinct imports at once instead of one
    // (mesh loading P2: every unique mesh of the scene, in scene order, since Request is cheap and jobs run on the JobPool). A completed
    // import is turned into catalog-retained GPU geometry by exactly the single-request path's steps (currentness, cache
    // integration, source-validated ResolvePreparedMesh), only at the scheduler's own idle boundary (no residency token, CPU
    // request or candidate outstanding), so no in-flight candidate sees the catalog change. Retained meshes then publish through
    // the existing batch path. Tickets belong to one runtime session and generation; anything stale is canceled and dropped, and
    // a failed prefetch only sends its object back to the single-request path, which records failures as before.
    struct MeshImportPrefetch
    {
        std::string meshReference;
        std::uint64_t ticket = 0;
        std::optional<ProjectMeshPreparationService::Completion> completion;
        // Its GPU mesh, created on a worker once the completion arrived.
        std::unique_ptr<FileSceneAssetCatalog::MeshBuild> build;
    };

    static constexpr size_t MaxMeshImportPrefetch = 64;
    static constexpr size_t MaxMeshImportRequestsPerFrame = 64;
    std::vector<MeshImportPrefetch> m_meshImportPrefetch;
    // The scene's distinct registered mesh references in object order, collected once per runtime structure revision; the
    // prefetch requests them front to back as capacity allows.
    std::vector<std::string> m_meshImportPrefetchOrder;
    size_t m_meshImportPrefetchNext = 0;
    std::uint64_t m_meshImportPrefetchOrderRevision = 0;
    std::vector<std::string> m_meshImportPrefetchFailed; // References that fall back to the single-request path.
    std::uint64_t m_meshImportPrefetchRuntime = 0;
    std::uint64_t m_meshImportPrefetchGeneration = 0;
    void CancelMeshImportPrefetch() noexcept;
    void PollMeshImportPrefetch(FileBackedDemoScene& scene);
    void IntegrateMeshImportPrefetch(FileBackedDemoScene& scene);
    // True when `selection`'s mesh is (now) being prefetched, so the scheduler waits instead of requesting it alone. Without a
    // selection it only tops up the scene-order requests (every frame while residency is unsettled, mesh loading P2).
    bool PrefetchMeshImports(FileBackedDemoScene& scene, const SceneObjectMetadata* selection);
    // H1: the scene's mesh objects (FileSceneRuntime::CollectMeshObjects), collected once per frame and runtime structure:
    // activation, automatic residency start and prefetch ordering ask for them in the same frame. Nothing outlives the frame.
    const std::vector<FileSceneRuntime::MeshObject>& CollectFrameMeshObjects(const FileBackedDemoScene& scene);
    struct FrameMeshObjects
    {
        std::uint64_t runtime = 0;
        std::uint64_t structureRevision = 0;
        std::chrono::steady_clock::time_point frame{};
        bool valid = false;
        std::vector<FileSceneRuntime::MeshObject> meshes;
    } m_frameMeshObjects;
    void CountAutomaticPublicationAttempt(const MeshResidencyPublication::AcceptanceResult& result);
    void CountAutomaticRetry(const std::string& reason);
    const char* GetAutomaticResidencyGate(const FileSceneRuntime& runtime) const;
    bool TryPrepareRetainedMeshResidency(FileBackedDemoScene& scene, const SceneObjectMetadata& selection);
    void ReportAutomaticResidencyGate(const char* reason);
    // Automatic scheduling intent is scoped to a successfully activated runtime,
    // independent of its cursor, cooldowns and transient request handles.
    std::uint64_t m_automaticResidencyIntent = 0;
    std::optional<SceneObjectMetadata> m_residencyRequestSelection;
    // Every entry of an outstanding automatic batch; empty for single-object requests.
    std::vector<SceneObjectMetadata> m_residencyRequestBatch;
    std::string m_residencyRequestSourceIdentity;
    bool m_residencyRequestAutomatic = false;
    struct DiagnosticMeshPreparation
    {
        SceneObjectMetadata selection;
        std::uint64_t ticket = 0;
        std::uint64_t generation = 0;
        std::optional<ProjectMeshPreparationService::Completion> completion;
        bool cooked = false;
    };

    std::optional<DiagnosticMeshPreparation> m_diagnosticCPUPreparation;
    std::uint64_t m_cookedPublicationTicket = 0;
    void LogMeshResidencyDiagnostic(const MeshResidencyPublication::AcceptanceResult& result);

    std::optional<MeshResidencyToken> m_diagnosticMeshToken;
    std::optional<MeshResidencyPublication::AcceptanceResult> m_diagnosticMeshReadiness;
    std::uint64_t m_diagnosticRendererLifetime = 0;

    MeshResidencyPublication m_meshResidencyPublication;
    std::optional<MeshResidencyPublication::AcceptanceResult> m_meshResidencyAcceptance;

    bool ExecuteSceneObjectCreation();
    bool ExecuteSceneObjectDeletion();
    bool ExecuteSceneObjectRestoration();
    struct SceneObjectRestorationRequest
    {
        SceneObjectDocument object;
        SceneObjectRestorationIdentity identity;
        size_t insertionIndex = 0;
        bool selectRestored = false;
        std::optional<Editor::HistoryReplayIdentity> historyReplay;
    };
    std::optional<SceneObjectRestorationRequest> m_pendingSceneObjectRestoration;
    std::optional<SceneObjectRestorationResult> m_lastSceneObjectRestoration;

    struct SceneObjectDeletionRequest
    {
        std::filesystem::path projectIdentity;
        SceneObjectMetadata selection;
        std::uint64_t operationID = 0;
        std::uint64_t historyEpoch = 0;
        std::optional<Editor::HistoryReplayIdentity> historyReplay;
    };
    std::optional<SceneObjectDeletionRequest> m_pendingSceneObjectDeletion;
    std::optional<SceneObjectDeletionResult> m_lastSceneObjectDeletion;

    struct SceneObjectCreationRequest
    {
        std::filesystem::path projectIdentity;

        std::string meshReference;
        std::string materialReference;
        std::string name;

        Transform transform;

        std::uint64_t runtimeIdentity = 0;
        std::uint64_t structureRevision = 0;

        // Asset editor tabs AE6: the mesh's default materials (slot id -> material reference), copied at placement.
        std::map<std::string, std::string> defaultSlotMaterials;
    };
    std::optional<SceneObjectCreationRequest> m_pendingSceneObjectCreation;
    std::optional<SceneObjectCreationResult> m_lastSceneObjectCreation;

    void Frame();
    // The NVIDIA Reflex mode this frame runs: the packaged game's cooked mode, or the Editor's saved Project Settings.
    ReflexMode GetRequestedReflexMode();
    // Continuation gates preserve the existing fatal-return boundaries in Frame.
    bool ExecutePendingEditorMutations();
    // Immediate pre-recording acceptance; request outcomes do not decide frame continuation.
    void AcceptPreparedMeshResidencyForFrame(IDemoScene& activeDemo);
    bool ActivateRequestedFileScene();
    bool ExecuteMaterialAssignment();
    struct MaterialAssignmentRequest
    {
        SceneObjectMetadata selection;

        std::string reference;
        std::optional<std::string> slotID;
        std::optional<AssetID> slotMaterial;
        bool requireEditorSelection = false;
        // W6 finalization: the incremental path refused or timed out; rebuild scene resources as before.
        bool reconstruct = false;
    };
    bool QueueMaterialAssignment(MaterialAssignmentRequest request, std::string& error);
    std::optional<MaterialAssignmentRequest> m_pendingMaterialAssignment;
    void ProcessEditorSceneRequests(IDemoScene& activeScene);
    void ProcessEditorMaterialRequests();
    bool ChangeMeshImportUnits(const ProjectPaths& paths, const AssetBrowser::MeshImportUnitsRequest& request,
        const FileBackedDemoScene* activeScene, std::string& error);
    void ProcessSavedMaterialRevisions();
    // S0.8A: the cheap pass runs early in the frame; the expensive pass runs after mesh residency, within the frame's
    // remaining streaming budget (see Engine.cpp).
    void ProcessSceneTextureStreaming(bool expensivePass);
    // Both passes as one complete update (diagnostics that drive frames by hand).
    void ProcessSceneTextureStreaming()
    {
        ProcessSceneTextureStreaming(false);
        m_frameStarted = std::chrono::steady_clock::now();
        ProcessSceneTextureStreaming(true);
    }
    std::chrono::steady_clock::time_point m_frameStarted;
    int m_textureExpensiveSkippedFrames = 0;
    void ProcessWorkingMaterialNotifications();
    // Asset editor stage 2: renders the Full asset view's scene instead of the level (frame routing, DESIGN.md section 3.2).
    // NotRendered: the stage is not ready, so the frame continues with the level (the tab shows Fast).
    enum class AssetPreviewFrame
    {
        NotRendered,
        Rendered,
        Ended
    };
    AssetPreviewFrame RenderAssetPreviewFrame(const AssetPreviewStageRequest& request, const RendererOptions& levelOptions);
    void ReportAssetPreviewStatus(const Renderer::FinalSceneImage& image);
    void PublishWorkingMaterialParameters();
    struct WorkingMaterialOverride
    {
        Editor::SceneMaterialWorkingRevision selection;

        std::optional<MaterialAssetData> parameters;
        std::optional<MaterialAssetData> lastPublished;

        std::uint64_t promotionSequence = 0;
        std::uint64_t lastTableRevision = 0;
    };
    std::optional<WorkingMaterialOverride> m_workingMaterialOverride;

    std::vector<Editor::SceneMaterialWorkingRevision> m_pendingWorkingMaterialRevisions;

    std::vector<RuntimeMaterialVersions> m_workingMaterialRestores;

    std::uint64_t m_lastWorkingMaterialSequence = 0;

    std::vector<Editor::SceneMaterialSavedRevision> m_pendingSavedMaterialRevisions;
    std::vector<Editor::SceneMaterialSavedRevision> m_savedMaterialRevisionQueue;
    // Successfully propagated saved revisions, scoped to this runtime/catalog instance.
    struct SavedMaterialObservation
    {
        MaterialSavedRevision saved;

        RuntimeMaterialVersions runtime;
    };
    std::vector<SavedMaterialObservation> m_savedMaterialObservations;

    void QueueEditorSceneOperation();

    WindowProperties m_windowProperties;

    WindowsWindow m_window;

    Time m_time;

    Input m_input;

    Renderer m_renderer;
    // M0c.4 Stage 4.0 diagnostics: the configuration readiness trace, only when ENGINE_DIAG_READINESS is set (Editor and
    // packaged). Observes after each Render; never changes rendering.
    std::unique_ptr<ConfigurationReadinessTrace> m_readinessTrace;
    // M0c.5 Stage 5.0 diagnostics (ENGINE_STARTUP_TIMING): one-shot startup milestones, logged by TransitionTiming.
    bool m_startupBrowserFrameNoted = false;
    bool m_startupSceneFrameNoted = false;
    bool m_startupLitFrameNoted = false;
    void NoteStartupFrame(Renderer::FrameRenderResult result);
    // Layered prep diagnostics (ENGINE_STARTUP_TIMING): after the lit frame, a milestone when the ReSTIR PT material tier
    // the scene needs is adopted; with ENGINE_STARTUP_EXIT_AT_TIERS the window closes once that tier has stayed settled
    // for a few seconds (a later texture can still raise the needed tier).
    void NoteStartupTiers();
    // Layered prep (F5): the ReSTIR PT tier the active scene's materials need by their definitions, given to the renderer
    // before each SelectPresentedConfiguration (recomputed only when the scene or its material table changed, or while its
    // textures stream).
    void UpdateSceneMaterialTierHint();
    // H1: displacement / forward, when given, also report whether any material needs close-range displacement or the forward
    // transparency pass (Renderer::RequestFirstUsePipelines).
    static ReSTIRPTMaterialTier SceneMaterialTier(const FileBackedDemoScene* scene, bool* displacement = nullptr,
        bool* forward = nullptr);
    const IDemoScene* m_sceneTierHintScene = nullptr;
    std::uint64_t m_sceneTierHintRevision = ~std::uint64_t{0};
    int m_startupTierNoted = -1;
    std::chrono::steady_clock::time_point m_startupTierSettled{};
    // Startup diagnostics (ENGINE_STARTUP_SWITCH_TEST): the scripted ReSTIR PT -> ReSTIR DI -> ReSTIR PT switch.
    RenderingConfiguration ApplyStartupSwitchTest(RenderingConfiguration requested);
    int m_startupSwitchTestStage = 0;
    std::chrono::steady_clock::time_point m_startupSwitchTestLit{};
    bool m_startupSwitchTestRayQueryOff = false;
    RenderingConfiguration StartupSwitchTestRequest(RenderingConfiguration requested) const;

#if defined(ENGINE_HAS_VERIFICATION)
    friend class SceneDuplicationVerification;
    friend class SceneMembershipVerification;
    friend class ResidencyBatchVerification;
    friend class SceneHierarchyVerification;
    friend class DescriptorRecoveryVerification;
    friend class ThumbnailSchedulingVerification;
    friend class ViewportMaterialDropVerification;
#endif
    struct PendingViewportMaterialBinding
    {
        Editor::MaterialBindingRequest request;
        std::chrono::steady_clock::time_point started;
        bool prepared = false;
        const ProjectAssetRegistry* registry = nullptr;
        std::filesystem::path project;
        std::uint64_t rendererIdentity = 0;
        std::uint64_t preparationTicket = 0;
        std::shared_ptr<const ProjectMaterialPreparationService::Candidate> candidate;
        bool admissionStarted = false;
        bool materialReady = false;
        std::chrono::steady_clock::time_point retryAfter{}, progressAfter{};
    };
    SceneMaterialBindingPublication m_viewportMaterialPublication;

    // W6 finalization: a resident object's material assignment published incrementally: material-table admission when the
    // material is new, then SceneMaterialBindingPublication at the frame boundary. No scene resources, BLAS, geometry or
    // membership are released. A refusal or a ten-second stall returns the request to the reconstruction path.
    struct PendingIncrementalMaterial
    {
        MaterialAssignmentRequest request;
        std::chrono::steady_clock::time_point started;
        std::optional<AssetID> material; // Admitted first when not yet in the renderer's table; empty for a built-in reference.
        std::uint64_t preparationTicket = 0;
        std::shared_ptr<const ProjectMaterialPreparationService::Candidate> candidate;
        bool admissionStarted = false;
        bool prepared = false;
        std::chrono::steady_clock::time_point retryAfter{};
        double prepareMilliseconds = 0.0;
        std::size_t frames = 0;
    };
    std::optional<PendingIncrementalMaterial> m_pendingIncrementalMaterial;
    SceneMaterialBindingPublication m_incrementalMaterialPublication;
    bool BeginIncrementalMaterialAssignment(const MaterialAssignmentRequest& request);
    void ProcessIncrementalMaterialAssignment(IDemoScene& scene);
    void ReleaseIncrementalMaterialPreparation() noexcept;
    void FallBackFromIncrementalMaterial(std::string_view reason);
    std::optional<PendingViewportMaterialBinding> m_pendingViewportMaterialBinding;
    void ProcessViewportMaterialAssignment(IDemoScene& scene);
    void CancelViewportMaterialAssignment(std::string_view reason) noexcept;
    void ReleaseViewportMaterialPreparation() noexcept;
    bool PrepareViewportDropMaterial(FileBackedDemoScene& owner);

    std::optional<Renderer::FrameRenderResult> m_diagnosticRenderOutcome;

    // Declared before scene owners so cache lifetime includes catalog teardown.
    ProjectMeshCPUCache m_meshCPUCache;

    // Asset editor stage 2: the Full asset view's scene (AssetPreviewStage.h), and when a Full view was last in front (it is
    // released 5 s after, in the background).
    struct AssetPreviewStageDeleter
    {
        void operator()(AssetPreviewStage* stage) const noexcept;
    };
    std::unique_ptr<AssetPreviewStage, AssetPreviewStageDeleter> m_assetPreviewStage;
    std::chrono::steady_clock::time_point m_assetPreviewLastWanted{};
    // The preview frames logged after each scene build (RenderAssetPreviewFrame).
    unsigned int m_assetPreviewTracedBuild = 0;
    unsigned int m_assetPreviewTracedFrames = 0;

    DemoSceneManager m_demoSceneManager;

    uint64_t m_renderedSceneStructureRevision = 0;
    // p2b: switches the working color space live when the project's setting (or the Debug override) asks for another one,
    // then republishes what the renderer cannot: the scene's materials, decals, environment and the Editor's thumbnails.
    void SwitchRequestedWorkingColorSpace(IDemoScene& activeDemo, DebugUI& debugUI);
    // The request a switch failed for (-1 none): not retried until the request changes.
    int m_failedWorkingColorSpace = -1;
    // ENGINE_COLOR_SPACE_SWITCH_TEST="rec2020,rec709,...": Debug overrides applied one after another (round-trip
    // verification), the first ENGINE_COLOR_SPACE_SWITCH_TEST_FIRST frames (default 60) after the active scene changed for the
    // ENGINE_COLOR_SPACE_SWITCH_TEST_SCENE-th time (default 1), then every ..._INTERVAL frames (default 30).
    std::vector<WorkingColorSpace> m_colorSpaceSwitchTest;
    bool m_colorSpaceSwitchTestParsed = false;
    std::uint64_t m_colorSpaceSwitchTestFrames = 0;
    std::uint64_t m_colorSpaceSwitchTestFirst = 60;
    std::uint64_t m_colorSpaceSwitchTestInterval = 30;
    int m_colorSpaceSwitchTestScene = 1;
    int m_colorSpaceSwitchTestScenes = 0;
    const IDemoScene* m_colorSpaceSwitchTestActive = nullptr;

    Shader* m_demoVertexShader = nullptr;
    Shader* m_demoPixelShader = nullptr;

    Editor m_editor;
    // VX.5: keeps the active scene's baked voxel regions near the camera resident on the GPU, for obstacle queries.
    VoxelResidencyController m_voxelResidency;

#if defined(ENGINE_HAS_VERIFICATION)
    // The residency's clock while frames have a fixed delta.
    double m_repeatableSeconds = 0.0;
#endif

    // R1.4b: feeds the controller for `scene` (or none): its runtime identity, its bake's manifest, and a store for the scene's
    // source (the project's registered assets for a file scene, the activation's archive for an archive scene). Not admitted, or
    // without a bake, the controller is told there is nothing (identity 0), which retires any residency and does no work.
    // Returns the residency scene identity this frame used. Main thread, between frames, before Render.
    std::uint64_t UpdateVoxelResidency(const FileBackedDemoScene* scene, bool admitted, const Vector3& camera);
    // R1.4b: whether a packaged frame keeps `scene`'s bake resident: it has one and its cooked AIR configuration requests AIR (the
    // only consumer), or the diagnostics override forces it. Logged once per scene runtime.
    bool AdmitPackagedVoxelResidency(const FileBackedDemoScene& scene);
    // R1.4b: the single AIR reset decision: a different scene starts from a fresh air field. R1.5b (decision D2): keyed by the active
    // scene runtime's identity (0 for none), in the Editor and in packaged frames, so an unbaked scene (no residency) still resets.
    // World-owned AIR will change this one place (reset on a world identity instead). R1.6: also keyed by the physics session generation
    // (0 outside a session), which Editor Play and Physics Simulation share, so every Start and Stop begins from a fresh field too: a
    // session never inherits the previous session's or the editing field's state, and editing never inherits a session's.
    // ECS phase 7 (decision 3): the key is explicit. The World session is the active scene runtime's identity (a World's composite
    // runtime keeps it while its Local Levels are enabled and disabled, so those never reset the field); the Play session is the
    // physics session generation. Changing the Play-start reset is W-09.
    struct AirResetKey
    {
        std::uint64_t worldSession = 0;
        std::uint64_t playSession = 0;

        bool operator==(const AirResetKey&) const = default;
    };
    void FollowAirScene(const AirResetKey& key);
    // R1.5b (verification only, never set otherwise): a fixed AIR frame delta for both the Editor's and packaged frames, so a parity run
    // takes the same AIR steps in both. The AIR camera follows m_voxelResidencyCameraOverride as residency does.
    std::optional<double> m_airDeltaOverrideForVerification;
    // R1.5b (decision D4): when the packaged scene's cooked AIR configuration requests AIR, initializes it (Renderer::
    // InitializePackagedAir, with the mist noise read from the archive) before the scene's first AIR frame. Once per scene runtime; a
    // scene that does not request AIR initializes nothing.
    void PreparePackagedAir(const FileBackedDemoScene& scene);
    std::uint64_t m_packagedAirPreparedScene = 0;
    Renderer::PackagedAirInitialization m_packagedAirInitialization;
    // R1.5: the packaged scene runtime's cooked moving-solid participants (ResolveMovingSolidParticipants), for request-level parity.
    std::uint64_t m_packagedMovingSolidScene = 0;
    std::vector<std::string> m_packagedMovingSolidParticipants;
    // R1.5b: the inputs of an AIR frame request that only the Editor provides. A packaged runtime passes the defaults: running, the mist
    // running, no diagnostics, the production transport, and no diagnostic overrides.
    struct AirRequestControls
    {
        bool paused = false;
        bool mistPaused = false;
        // The pressure solver's diagnostics (the Air window's divergence view).
        bool pressureDiagnostics = false;
        // AIR.4F.2d.4 diagnostics (ENGINE_AIR_CONSERVATIVE_MIST=0, ENGINE_AIR_MIST_SUBSTEPS): the Editor reads them; production keeps
        // the conservative transport with adaptive substeps.
        bool conservativeMistTransport = true;
        std::uint32_t forcedMistSubsteps = 0;
        // AIR.4F.3 diagnostic (ENGINE_AIR_MOVING_SOLIDS=1, Debug builds): overlay on and every movable body participating.
        bool diagnosticMovingSolids = false;
    };
    // R1.5b: the one construction of an AIR frame request, shared by the Editor and packaged frames: the simulation and environment
    // settings, the pressure projection and buoyancy, the mist and its transport, the scene's motors and emitters (captured from this
    // frame's presented poses) and its moving solids. `scene` may be null (no motors, emitters or environment). Main thread, after
    // physics publication, before Render.
    void BuildAirFrameRequest(AirFrameRequest& request, const AirSimulationSettings& simulation, FileBackedDemoScene* scene,
        const Vector3& camera, double deltaSeconds, const AirRequestControls& controls);
    // Foliage wind (build/wind/RC_Brief.md step 1): the frame's wind from `simulation` (the ambient wind and gusts as resolved for
    // the active scene) and the wind clock, which restarts at 0 whenever `clockKey` (the scene runtime and physics session) changes
    // and stands still while `paused`. Absent with ENGINE_WIND=0. Advances the clock: once per frame.
    // Atmosphere S-20: runs the weather for this frame (the active scene's effective Weather block) and hands the renderer its
    // frame: the sky's cloud layers become the weather's, and the field reaches the clouds. No block: nothing changes.
    void ApplyWeather(RendererOptions& options, const FileBackedDemoScene* scene);
    void ApplyWeatherTestStart(const FileBackedDemoScene* scene, bool sunKnown);
    void UpdateWeatherHazeGate(double frameDeltaSeconds);
    // Post processing (build/postfx): the frame's post settings into options.postProcess: the project's look (or the scene's own,
    // or its World's), blended with the scene's Post Volumes around the camera; the viewing camera's lens (none for the Editor's fly
    // camera); the project's quality. `enabled` false (the Editor viewport's Post Processing toggle) turns every effect off.
    void ResolvePostProcess(RendererOptions& options, const RenderingSettings& settings, const FileBackedDemoScene* scene,
        const Vector3& camera, bool enabled);
    // The weather service (the Editor's Weather views and the scripts read it).
    Weather::WeatherSystem& GetWeather()
    {
        return m_weather;
    }

    std::optional<WindFrameRequest> BuildWindFrameRequest(const AirSimulationSettings& simulation, const AirResetKey& clockKey,
        bool paused);
    // R1.5: the frame's moving-solid overlay request (enable, participants and their poses) from `simulation` (this frame's resolved
    // AIR configuration) and the physics snapshot presented this frame. Applies the participation policy once per physics session.
    // Main thread, Editor frames, before Render.
    void BuildAirMovingSolidRequest(AirMovingSolidRequest& request, const AirSimulationSettings& simulation, bool diagnosticOverlay);
    // R1.4c: logs, once per admitted packaged scene runtime, how long its residency took to settle and what it holds; and at
    // packaged shutdown, the totals with the AIR step count. Observation only: nothing here changes what residency does.
    void ReportPackagedVoxelResidency(std::uint64_t residencyScene);
    void ReportPackagedVoxelResidencyTotals() const;
    // M0b.1 P2: gathers existing subsystem CPU statistics for the Editor-only memory monitor when a sample is due.
    // The disabled monitor (packaged games) is never due, so nothing is gathered there.
    void SampleMemoryMonitor();
    std::uint64_t m_packagedResidencyReportScene = 0;
    bool m_packagedResidencySettledReported = false;
    std::chrono::steady_clock::time_point m_packagedResidencyStarted;
    // R1.4b (diagnostics only, verification builds): ENGINE_DIAG_PACKAGED_VOXEL_RESIDENCY forces packaged residency without AIR.
    bool m_packagedVoxelResidencyForced = false;
    std::optional<std::uint64_t> m_packagedVoxelResidencyLoggedScene;
    // R1.4b (verification only): a fixed residency camera, so Editor and packaged runs settle the same window. Never set otherwise.
    std::optional<Vector3> m_voxelResidencyCameraOverride;
    // AIR.1: the air field request (disabled until the Editor's air controls exist) and the scene it belongs to.
    AirFrameRequest m_airRequest;
    // R1.1: the AIR simulation configuration ResolveAirSimulation gave the latest frame, before the packaged restriction (a packaged
    // runtime resolves its cooked settings but m_airRequest stays disabled).
    AirSimulationSettings m_airConfiguration;
    // Atmosphere S-20: the weather service, its built-in profiles (loaded once from the executable's assets; a packaged game has
    // none: its cooked blocks carry the profiles they use) and the layer changes the sky was last asked to publish.
    Weather::WeatherSystem m_weather;
    // ResolvePostProcess's Post Volumes, kept between frames so the capture does not allocate.
    std::vector<PostProcessSettings::VolumeInstance> m_postVolumes;
    WeatherScriptService m_weatherScripts{m_weather};
    // Matter MP6 (design 12.4, MatterScripting.cpp): namespace Matter for scripts, and the bursts' one-shot emitters kept a few frames.
    MatterScriptService m_matterScripts{m_renderer};
    struct ActiveMatterBurst
    {
        MatterEmitterInput emitter;
        std::uint32_t framesLeft = 0;
        bool spray = false;
    };
    std::vector<ActiveMatterBurst> m_matterBursts;
    std::uint64_t m_matterBurstSerial = 0;
    std::uint64_t m_matterScriptScene = 0;
    std::unordered_map<std::string, std::uint32_t> m_matterBurstWaits;
    bool m_weatherLibraryLoaded = false;
    // A5 packaged runtime: the archive's planet and climate bake were handed to the weather (once, at the packaged scene's first frame).
    bool m_weatherArchiveFiles = false;
    std::uint64_t m_weatherLayerChanges = 0;
    // Clouds pass 2: the scene the weather test start was applied to (ApplyWeatherTestStart).
    std::string m_weatherTestStartScene;
    // A5: simulated weather's ground at the World's origin, this frame (AIR's ambient wind, gusts and temperature follow it).
    std::optional<Weather::GroundSample> m_weatherAmbient;
    // The weather's haze on a scene without its own: wanted below ~10 km visibility (off above ~12 km) and faded in/out over 2 s.
    bool m_weatherHazeWanted = false;
    // The Editor frame's ApplyWeather time on the main thread (ms; the S0 driver's per-frame weather cost).
    double m_weatherApplyMilliseconds = 0.0;
    float m_weatherHazeWeight = 0.0f;
    // The sky aerosol scale and height in use (stepped; PhysicalSkySettings' Earth values without simulated weather).
    double m_weatherAerosolScale = 1.0;
    double m_weatherAerosolHeightKm = 1.2;
    // R1.1: the scene runtime whose cooked AIR request the packaged restriction last reported (logged once per scene).
    std::optional<std::uint64_t> m_packagedAirRestrictionLoggedScene;
    // AIR.4F.2b: how many motors lacked a slot when that count was last logged.
    std::size_t m_loggedMotorsWithoutCapacity = 0;
    AirResetKey m_airResetKey;
    // Foliage wind: the wind clock (BuildWindFrameRequest) and what it last restarted for.
    double m_windSeconds = 0.0;
    std::optional<AirResetKey> m_windClockKey;
    std::uint64_t m_windClockIdentity = 0;
    // Verification: no wind at all (as ENGINE_WIND=0), and a fixed wind step per frame (0 = paused) instead of the frame time.
    bool m_windOffForTesting = false;
    std::optional<double> m_windStepForTesting;

    std::optional<Editor::FileRequest> m_pendingEditorSceneOperation;
    // H2 (load hitches): an Editor open request whose scene document is parsed on a worker (a large scene's parse took a
    // ~0.5 s frame). The request continues on the frame the parse finishes (ProcessEditorSceneRequests); until then no other
    // lifecycle request is taken.
    struct PendingEditorOpen
    {
        struct Result
        {
            bool readable = false;
            std::shared_ptr<const SceneDocument> document;
            std::string error;
            // A World, composed; null with the reason in `error` when it could not be.
            std::shared_ptr<CompositeWorld> composite;
            double composeMilliseconds = 0.0;
        };

        Editor::FileRequest operation;
        std::filesystem::path resolved;
        std::future<Result> parse;
    };
    std::optional<PendingEditorOpen> m_pendingEditorOpen;
    // W4: the World composed and validated when its open was queued; staged once the scene change is confirmed.
    std::shared_ptr<CompositeWorld> m_pendingCompositeWorld;

    // W4: World-open timings, logged once the composite scene is active (composition, then request to activation).
    struct CompositeWorldTiming
    {
        double composeMilliseconds = 0.0;
        std::chrono::steady_clock::time_point requested;
        bool reported = true;
    };

    CompositeWorldTiming m_compositeWorldTiming;

    // CPU time of the last frame's Editor drawing and its viewport overlay capture (colliders, camera frusta, light and AIR motor
    // wireframes), for diagnostics: two clock reads per region, no synchronisation.
    struct FrameCpuTimings
    {
        double editorDraw = 0.0;
        double overlays = 0.0;
        double residency = 0.0;
        double textureStreaming = 0.0;
        double acceptResidency = 0.0;
    };

    FrameCpuTimings m_frameCpuTimings;
    void ReportCompositeWorldActivation(const FileBackedDemoScene* scene);
    void ProcessCompositeSaveRequest(FileBackedDemoScene* scene);

    std::string m_sceneOperationError;
    bool m_sceneDecisionPending = false;
    bool m_projectCreationPending = false;
    bool m_editorRelaunchStarted = false;
    bool CanPerformSceneLifecycle(std::string& error) const;
    enum class SceneSaveResult { Saved, Canceled, Failed };
    SceneSaveResult SaveCompositeWorld(FileBackedDemoScene& scene, std::optional<std::size_t> onlyDocument);
    SceneSaveResult SaveEditorScene(FileBackedDemoScene& scene, bool saveAs,
        const std::filesystem::path& selectedPath = {}, bool overwriteConfirmed = false);
    void ResolveSceneChangeDecision(Editor::SceneChangeDecision decision);
    void ContinueEditorSceneOperation();
    // H2: the rest of an Editor file request once its document (Load) is known: World composition, the openable check, the
    // unsaved-changes check, then ContinueEditorSceneOperation. `readable`/`document`/`resolved` are for Load only.
    // `open` is an open request's finished read; null when there was nothing to read.
    void FinishEditorFileRequest(Editor::FileRequest operation, IDemoScene& activeScene, const PendingEditorOpen::Result* open,
        const std::filesystem::path& resolved);
    void RelaunchEditorProject(const std::filesystem::path& manifest, bool created = false);

    // A replacement Editor that was created but has not yet shown that it opened its project. This
    // Editor stays open (lifecycle commands refused) until the child shows its window (then this
    // Editor closes), exits (failure reported, this Editor stays usable) or the wait times out.
    struct PendingRelaunch
    {
        EditorFileDialogs::ChildEditor child;
        std::string prefix;
        std::chrono::steady_clock::time_point started;
    };

    std::optional<PendingRelaunch> m_pendingRelaunch;
    void ProcessPendingRelaunch();
    void CompleteRelaunch();
#if defined(ENGINE_HAS_VERIFICATION)
    std::function<std::optional<std::filesystem::path>(bool)> m_sceneDialogForVerification;
    std::function<bool(const std::filesystem::path&)> m_overwriteForVerification;
    std::function<bool(const std::filesystem::path&, std::string&)> m_relaunchForVerification;
    // Runs after the target preflight lock is released and before the real or injected launch.
    std::function<void(const std::filesystem::path&)> m_beforeRelaunchForVerification;
#endif

    EngineState m_state = EngineState::Uninitialized;

    bool m_sceneResourcesReleasedForSwitch = false;

    // Set once during Initialize and never replaced: Editor and scene owners keep references to
    // it, and project switching is not supported yet. Empty in packaged runtime.
    std::optional<ProjectContext> m_activeProject;

    // Held for explicitly opened projects; empty for the legacy DefaultProject (see PR.3 report).
    ProjectLock m_projectLock;

    ProjectAssetRegistry m_projectAssetRegistry;

    ProjectTexturePreparationService m_texturePreparation;
    std::unique_ptr<ProjectMaterialPreparationService> m_materialPreparation;
    ProjectMeshPreparationService m_meshPreparation;
};
