#pragma once
#include "Renderer/Passes/EditorColliderPass.h"
#include "Renderer/EditorViewMode.h"
#include "Renderer/Passes/EditorGridPass.h"
#include "Renderer/Passes/EditorMeshLevelPass.h"
#include "Renderer/Passes/EditorVoxelPass.h"
#include "Renderer/Passes/EditorAirPass.h"
#include "Renderer/Passes/EditorMistPass.h"
#include "Renderer/Passes/ForwardTransparencyPass.h"
#include "Renderer/VoxelResidencyResources.h"
#include "Renderer/AirField.h"
#include "Renderer/Wind/WindField.h"
#include "Renderer/Wind/WindAirSampler.h"
#include "Renderer/Wind/WindPass.h"
#include "Renderer/Wind/WindSway.h"
#include "Renderer/Passes/PsrInPlaceReplacePass.h"
#include "Renderer/Passes/DecalResolvePass.h"
#include "Renderer/Decals/DecalLights.h"
#include "Renderer/Decals/DecalScene.h"
#include "Renderer/Decals/DecalSpawnQueue.h"
#include "Renderer/PsrPipelinePreparation.h"
#include "Renderer/ColorSpace.h"
#include "Renderer/PipelineRegistry.h"
#include "Renderer/PostProcess/PostProcessing.h"
#include "Debug/CpuFrameTiming.h"
#include "Editor/TextureThumbnailCache.h"
#include "Diagnostics/FrameHitchDiagnostics.h"

#include "GBuffer.h"
#include "Preview/MaterialPreviewRenderer.h"
#include "Preview/ThumbnailFrameBudget.h"
#include "UploadBuffer.h"
#include "StructuredBuffer.h"
#include "MaterialTablePublication.h"
#include "MaterialDependencyRetention.h"
#include "MaterialSlotTable.h"
#include "MaterialAdmission.h"
#include "ProjectTextureLoader.h"
#include "CommandContext.h"
#include "CopyUploadRing.h"
#include "MipFeedback.h"
#include "ReferenceRayCounts.h"
#include "SceneLightBuffer.h"
#include "SceneSlotResources.h"
#include "AreaLightTextures.h"
#include "CelestialDisk.h"
#include "MeshLights.h"
#include "LightSampling/LightSamplingBuffer.h"
#include "LightSampling/LightSamplingData.h"
#include "LightSampling/ReGIRPresampling.h"
#include "ComputePipeline.h"
#include "DescriptorHeap.h"
#include "GraphicsDevice.h"
#include "GpuTimestampProfiler.h"
#include "GeometryCulling.h"
#include "Displacement/DisplacementPass.h"
#include "Scene/RenderSlotTable.h"
#include "RendererStatistics.h"
#include "SceneLightingEpoch.h"
#include "Sharc/SharcCache.h"
#include "ResourceUploader.h"
#include "SwapChain.h"
#include "EnvironmentMap.h"
#include "EnvironmentPreparation.h"
#include "SkyAtmosphere.h"
#include "SkyHdriPreparation.h"
#include "SunAtmosphere.h"
#include "RenderTarget.h"

#include "Debug/DebugUI.h"
#include "RenderingConfiguration.h"
#include "ConfigurationPreparation.h"
#include "Diagnostics/ConfigurationReadiness.h"

#include "Math/Vector3.h"
#include "Math/Matrix4.h"
#include "Scene/RenderView.h"
#include "Scene/SceneLighting.h"

#include "Shader/ShaderLibrary.h"

#include "RayTracing/BLASMemoryPool.h"
#include "RayTracing/OpacityMicromapCache.h"
#include "RayTracing/RayTracingSceneResources.h"

#include "Passes/ToneMapPass.h"
#include "Passes/PresentEncodePass.h"
#include "Passes/UiSwatchPass.h"
#include "Passes/FrameGenerationHdrPass.h"
#include "DisplayInfo.h"
#include "Passes/PresentationResolvePass.h"
#include "Passes/DlssInputPreparationPass.h"
#include "Passes/RrInputPreparationPass.h"
#include "Passes/ReSTIRPTPass.h"
#include "Passes/AutoExposurePass.h"
#include "Passes/HazeVisibilityPass.h"
#include "Upscaling/DlssBackend.h"
#include "Latency/ReflexLatency.h"
#include "Presentation/FramePresenter.h"
#include "Passes/DeferredLightingPass.h"
#include "Passes/BRDFIntegrationPass.h"
#include "Passes/GGXAverageAlbedoPass.h"
#include "Passes/RayTracedShadowPass.h"
#include "LegacyLightingResources.h"
#include "Passes/RayTracedReflectionPass.h"
#include "Passes/ShadowDenoisePass.h"
#include "Passes/ReflectionContributionLimitPass.h"
#include "Passes/NrdDenoiser.h"
#include "Passes/NrdPreparePass.h"
#include "Passes/NrdReflectionResolvePass.h"
#include "Passes/SelectionMaskPass.h"
#include "Passes/RayTracedGIPass.h"
#include "Passes/RayTracedAOPass.h"
#include "Passes/AOTemporalPass.h"
#include "Passes/AODenoisePass.h"
#include "Passes/AOResolvePass.h"
#include "Passes/NrdDiffuseResolvePass.h"
#include "Passes/PathTraceReferencePass.h"
#include "Passes/PathTraceSpatialPass.h"
#include "Passes/PathTraceTemporalPass.h"
#include "PreviousGBufferHistory.h"
#include "Rtxdi/RtxdiResources.h"
#include "MaterialTables/MaterialTableResources.h"
#include "RendererLightingMode.h"
#include "LightingModeTransition.h"
#include "Passes/GISpatialDenoisePass.h"

#include <d3d12.h>
#include <cstring>
#include <filesystem>
#include <functional>
#include <future>
#include <span>
#include <string>
#include <vector>
#include <array>
#include <optional>
#include <memory>
#include <cstddef>
#include <limits>
#include <map>

struct IDXGIAdapter3;
#include <climits>
#include "Debug/MeshThumbnailDiagnostics.h"
#include "Renderer/GeometryPipelineCounters.h"
#include "Renderer/SlotTransformCache.h"
#include "Renderer/Matter/MatterSystem.h"

struct EnvironmentAsset
{
    std::string displayName;

    std::filesystem::path relativePath;
    std::string reference;
};

class SceneViewSettings;

struct RendererOptions
{
    const EditorColliderOverlay* editorColliderOverlay = nullptr; // Borrowed for this Render call only.
    // VX.4C.2 voxel debug overlay; drawn only while its generation names the published data. Borrowed for this call.
    const EditorVoxelOverlay::Request* editorVoxelOverlay = nullptr;
    // AIR.1: the camera-centred air field; absent or disabled means no air work (the air binding is then invalid).
    std::optional<AirFrameRequest> air;
    // Foliage wind (build/wind/RC_Brief.md): the frame's wind; absent (ENGINE_WIND=0) means no wind work and nothing sways.
    std::optional<WindFrameRequest> wind;
    // AIR.4A: the Editor's velocity vectors, drawn in Editor and Play frames (never in a packaged runtime).
    std::optional<AirVisualizationRequest> airVisualization;
    // AIR.4F F4.5.1b.1: the Editor's temperature points, drawn like the vectors (before them).
    std::optional<AirTemperatureRequest> airTemperature;
    // AIR.4E.2: the Editor's divergence points, drawn like the temperature points (after them); absent frames release their storage.
    std::optional<AirDivergenceRequest> airDivergence;
    // AIR.4F F3: the Editor's volumetric mist, drawn like the vectors (before them) while the air field holds mist.
    std::optional<AirMistRenderRequest> airMist;
    // AIR.4C: the Editor's air-cell diagnostic (blocked and unknown cells of the obstacle mask), drawn like the vectors.
    std::optional<AirCellRequest> airCells;
    // Editor viewport grid for this frame; absent in Play mode, with the Overlay off and in runtime.
    std::optional<EditorGridRequest> editorGrid;

    std::optional<MaterialPreviewRequest> materialPreview;

    // Borrowed only for this Render call; Editor retains resources through GPU completion.
    std::vector<Texture*> editorTextures;

    size_t selectedObject = (std::numeric_limits<size_t>::max)();
    std::vector<size_t> selectedObjects;

    Vector3 selectionOutlineColor{1.0f, 0.72f, 0.0f};
    unsigned int selectionOutlineThickness = 2;
    // Final display tone mapper only; HDR lighting and accumulation are unaffected, so switching never resets them.
    ToneMapOperator toneMapOperator = ToneMapOperator::Existing;
    // The Editor scene view's draw mode (EditorViewMode.h); used on Editor fly-camera frames only.
    EditorViewMode viewMode = EditorViewMode::Lit;

    bool enableRTGI = true;

    float rtgiContactAOStrength = 1.0f;
    float rtgiContactAORadius = 2.5f;

    // Legacy reflection denoising (PS.2B: formerly read from the Debug panel by the renderer).
    ReflectionDenoiserMode reflectionDenoiser = ReflectionDenoiserMode::Nrd;
    bool contributionLimiter = true;
    // Ray Tracing mode L2 (R-30): ray-traced sun shadows (the High option) instead of cascaded shadow maps.
    bool rayTracedSunShadows = false;

    // RTXPT D.3B.0 path-trace denoiser diagnostic view (Normal: the production presentation).
    PathTraceDenoiserVisualization pathTraceDenoiserVisualization{};

    // Checked view for this frame (BuildFlyRenderView/ResolveMainCameraView). Absent: the scene's
    // Editor fly camera, unchanged. Copied by value; the renderer retains only its identity.
    std::optional<RenderView> view;

    // LIGHT.1 scene lighting captured for this frame (FileSceneRuntime::CaptureSceneLighting).
    // Absent: procedural demos use their explicit sun; object-owned file scenes stay dark. Copied by value.
    std::optional<SceneLightingSnapshot> lighting;

    // M3.5: the same, shared (FileSceneRuntime::CaptureSceneLightingShared). When set it is used instead of `lighting`, and
    // an unchanged snapshot revision lets the renderer reuse its frame lighting and skip republishing the light table.
    std::shared_ptr<const SceneLightingSnapshot> sharedLighting;

    // Area lights AL6: the folder Area Light source textures are relative to (the project root; empty: relative to the working
    // folder). Custom sky SK-1: celestial surface and glow textures too.
    std::filesystem::path areaLightTextureRoot;
    // Custom sky SK-1: reads a celestial texture's file bytes by its project-relative path when there are no project files (packaged
    // games: the cooked copy). Unset: read areaLightTextureRoot / path.
    std::function<bool(const std::string&, std::vector<std::uint8_t>&)> celestialTextureReader;

    // The frame's snapshot: sharedLighting, else lighting, else none.
    const SceneLightingSnapshot* GetLighting() const noexcept
    {
        return sharedLighting ? sharedLighting.get() : (lighting ? &*lighting : nullptr);
    }

    // RTXPT.1 experimental lighting mode for this frame only. Legacy is the default; the selection is
    // never persisted. An unavailable reference mode renders Legacy and reports why.
    RendererLightingMode lightingMode = RendererLightingMode::Legacy;
    PathTraceReferenceSettings pathTraceReference;

    // SHARC (NVIDIA SHARC v1.8.3) cached-radiance rendering, default off. Off: the reference pipeline, with no SHARC
    // dispatch, lookup or allocation.
    SharcSettings sharc;

    // Debug panel glass switches (never saved; the ENGINE_FORWARD_* switches still turn a feature off for harness runs).
    bool forwardMirror = true;
    bool forwardDiffuseRay = true;
    bool forwardRefraction = true;
    // Glass reflections read the SHARC cache's stable (slow running mean) values (ForwardTransparencyFlags::StableCache).
    bool forwardStableCache = true;
    // Refraction reads the smoothed background (ForwardRecording::smoothedRefraction). On by default again (Josh 2026-12-08):
    // it cut the NeonCity frosted door's flicker in motion by 89% for about 0.19 ms (off since 2026-12-05).
    bool forwardSmoothedRefraction = true;
    // The glass diffuse ray's irradiance is a per-pixel running mean (ForwardRecording::smoothedDiffuse).
    bool forwardSmoothedDiffuse = true;
    // The glass mirror ray's hits are lit from the SHARC cache (ForwardTransparencyFlags::MirrorCacheLighting).
    bool forwardMirrorCacheLighting = false;
    // The old mirror hit lighting (Lights + cache bounce + cache fallback); off: ForwardTransparencyFlags::MirrorDirect.
    bool forwardMirrorCacheBounce = false;
    // Every thick glass refracts (ForwardTransparencyFlags::ThickRefraction), not only screenRefraction materials.
    bool forwardThickRefraction = false;
    // Frosted glass traces the glass diffuse ray too (ForwardTransparencyFlags::FrostedDiffuseRay).
    bool forwardFrostedDiffuseRay = false;
    // Glass cost (Josh 2026-12-06): refraction may take up to 4 copies a recording (else 1), and mirror hits walk the whole tile
    // list (else its strongest few, ForwardTransparencyFlags::MirrorStrongLights).
    bool forwardMultipleCopies = false;
    bool forwardMirrorAllTileLights = false;
    // Debug panel "Masked distant cutout" (never saved): 0 each material's MaterialDistantCutout, else every masked material
    // uses value - 1 (CameraConstants::maskedDistantCutoutOverride).
    std::uint32_t maskedDistantCutoutOverride = 0;
    // Debug panel "Levels of detail" (never saved): off draws and traces every mesh at full detail.
    bool meshLevels = true;
    // Levels of detail (MeshLevelSelection.cpp): each step up allows twice the error on screen.
    float meshLevelBias = 0.0f;
    // Close-range displacement (project rendering.displacement): off renders displaced materials with parallax occlusion
    // mapping only (raster and ray tracing); T_px and the ray tracing mesh budget otherwise.
    bool displacement = true;
    float displacementEdgePixels = 4.0f;
    std::uint32_t displacementRayBudgetMegabytes = 256;
    // Which objects the wind moves (Project Settings, Features): foliage (organic), everything else (inorganic). Neither: no
    // wind work at all, as without a wind request.
    bool windOrganic = true;
    bool windInorganic = true;
    // Foliage wind promotion (WindPass::SetPromotionLimits): at most this many plants, and this many thousand triangles of
    // their poses a frame, get poses of their own.
    std::uint32_t windPromotedPlants = 256;
    std::uint32_t windPromotionThousands = 2000;
    // MP6 feedback 2 (Project Settings, Matter): the global particle pool (MatterSystem::SetPoolCapacity; a change drains the GPU and
    // drops the live particles).
    std::uint32_t matterPoolCapacity = 262144;
    // Debug panel "Conifer needles" (never saved): the same on top, for the heaviest foliage only.
    float heavyFoliageLevelBias = 0.0f;
    // Debug panel "Triangle size" (never saved): foliage also gets simpler once its triangles average under a pixel.
    // 0 off, 1 the heaviest foliage only, 2 all foliage.
    int foliageTriangleSize = 0;
    // Debug panel "Color levels of detail" (never saved).
    bool meshLevelColors = false;
    // Debug panel "Triangle density" (never saved).
    bool triangleDensity = false;
    // P-03: materials with GpuMaterialOpacityFlags::PathTraced are traced by the path tracer (Path Tracing, Reference) and left
    // out of the forward layer; their shader variants are built only while this is on and such a material is in the table.
    bool pathTracedTransparency = false;

    // SHARC.4E.1: the path-tracing denoiser (RTXPT D.1B signal extraction, D.2B temporal reconstruction, D.3B spatial
    // filtering) on Path Traced Raster Primary frames (with ReSTIR DI too since SHARC.5B), with or without SHARC. The denoised result is presented in place
    // of the progressive mean; the accumulation itself is unchanged. Off here; the Editor selects Engine by default.
    // NRD.2: a mode (PathTraceDenoiserMode). R-45: Path Tracing always requests RayReconstruction.
    PathTraceDenoiserMode pathTraceDenoiserMode = PathTraceDenoiserMode::Off;
    // DENOISE.1 diagnostics: which denoiser stages run (defaults: the production pipeline). Applied when it changes.
    PathTraceDenoiserStages pathTraceDenoiserStages;
    // UPSCALING.2B diagnostics: sub-pixel camera jitter on Path Traced Raster Primary frames (with ReSTIR DI too). Off
    // by default: the unjittered path, unchanged. Not saved.
    bool pathTraceCameraJitter = false;
    // UPSCALING.3B diagnostics: prepare the DLSS inputs (DLSS motion vectors with sky motion, exposure texture, the
    // DLSS jitter phase count, the per-frame upscaler input contract) without evaluating DLSS. Off by default: no pass,
    // no allocation, unchanged rendering. Not saved.
    bool dlssInputPreparation = false;
    // Post processing (build/postfx): the frame's look, lens and quality (Engine::ResolvePostProcess). Default: every effect off,
    // and the renderer records nothing for post.
    PostProcessFrame postProcess;
    // Seconds since the previous frame, for exposure adaptation (0 holds the adapted exposure).
    float frameDeltaSeconds = 0.0f;
    // Snap automatic exposure to its target this frame (scene activation); camera cuts and reference-exposure
    // changes snap on their own.
    bool exposureReset = false;
    // Replaces the viewing camera's exposure (a World's Local Level with its own).
    std::optional<CameraExposure> levelExposure;
    // Built games: how much of what the game waits for has arrived (0-1); covers the frame while set.
    std::optional<float> loadingScreen;
    // Physical sky S1: the scene's effective physical sky while its effective sky type is Physical
    // (FileBackedDemoScene::GetEffectivePhysicalSky, or the Sky window's held drag). Absent: the S0.5 environment (HDRI, neutral
    // or none) lights the frame. Copied by value.
    std::optional<PhysicalSkySettings> physicalSky;
    // S4: rebuild the physical sky now (its On Demand update; the Sky window's Update Now).
    bool physicalSkyUpdateRequest = false;
    // Atmosphere S-20: the weather's frame (WeatherSystem::GetRenderFrame): its layers are physicalSky's cloud layers (substituted by
    // the Engine), with their wind drift and the Weather Field. Null: the sky's own layers, exactly as before the weather system.
    std::shared_ptr<const Weather::RenderFrame> weather;
    // Weather-aware exposure: simulated weather's total cloud cover seen from the ground (0-1; Engine, WeatherSystem::DrawnAt); below 0
    // the renderer estimates the cover overhead from the cloud layers themselves.
    float overheadCloudCover = -1.0f;
    // S4, HDRI option A: the frame's effective sky is the HDRI sky last requested with RequestSkyHdri. The sky's persistent sets
    // light the frame once they hold it (until then, whatever they published last; before any publication, the S0.5 environment).
    bool hdriSky = false;
};

// UPSCALING.3B: Engine's per-frame upscaler input contract, filled on frames that prepare DLSS inputs. Everything a
// temporal upscaler (DLSS now, Engine's own later) consumes at the render extent. The resources are borrowed from the
// renderer and valid until the next scene resize or shutdown; nothing here is DLSS-specific except dlssMotionVectors
// and exposure, which DlssInputPreparationPass derives.
struct UpscalerFrameInputs
{
    // Whether this frame recorded the preparation (all fields below describe that frame).
    bool prepared = false;
    unsigned int renderWidth = 0;
    unsigned int renderHeight = 0;
    unsigned int outputWidth = 0;
    unsigned int outputHeight = 0;
    // Linear HDR scene color at the render extent (RGBA16F, before tone mapping; alpha unused).
    RenderTarget* color = nullptr;
    // Whether color is this frame's per-frame denoised path-traced image (temporal + spatial denoiser ran, samples were
    // traced this frame), the source the vendor upscaler must use. False for held, undenoised or Legacy frames.
    bool colorIsPerFrameDenoised = false;
    // Raster depth at the render extent (D32, near 0 / far 1, sky 1; jittered like the G-buffer).
    DepthBuffer* depth = nullptr;
    // Engine's motion (RGBA16F: xy currentUV - previousUV, unjittered; z view-depth change; w material AO).
    RenderTarget* engineMotion = nullptr;
    // DLSS motion (RG16F: previous - current pixel position, render pixels, unjittered, sky included).
    Texture* dlssMotionVectors = nullptr;
    // 1x1 R16F holding the tone mapper's exposure multiplier, written on the GPU from the exposure state.
    Texture* exposure = nullptr;
    // This frame's jitter (render pixels; CameraJitterStatus convention).
    float jitterX = 0.0f;
    float jitterY = 0.0f;
    std::uint32_t jitterPhaseCount = 0;
    // A history discontinuity since the previous prepared frame (scene activation, material revision, HDRI change,
    // camera cut, resize, mode or option change): DLSS InReset. Camera motion alone never sets it.
    bool reset = false;
};

// UPSCALING.2B: the camera jitter of the most recently recorded frame. The offset is where the frame sampled the scene
// relative to each pixel centre, in render pixels (x right, y down), each component in [-0.5, 0.5).
struct CameraJitterStatus
{
    bool active = false;
    // Index into the Halton(2, 3) sequence, in [0, phaseCount).
    std::uint32_t phase = 0;
    // Renderer::CameraJitterPhaseCount, or the DLSS phase count while DLSS input preparation is on (UPSCALING.3B).
    std::uint32_t phaseCount = 0;
    float x = 0.0f;
    float y = 0.0f;
};

// Evidence of the reference path tracer for the Editor and diagnostics. Values only.
struct PathTraceReferenceStatus
{
    PathTraceReferenceAvailability availability = PathTraceReferenceAvailability::NotRequested;
    std::string unavailableReason;

    // True when the most recent recorded frame rendered with the reference mode.
    bool activeLastFrame = false;
    bool secondaryShadowRayQueryReady = false;
    bool secondaryShadowRayQueryActive = false;
    std::uint64_t visibilityTimingEpoch = 0;
    std::uint32_t accumulatedSamples = 0;
    std::uint64_t accumulationResets = 0;
    std::uint64_t resourceBytes = 0;
};

// RTXPT.2 R4: the camera of the frame a previous G-buffer slot was copied from. The inverse is the
// camera-relative one the raster primary uses (the view without its translation), so reconstruction
// stays precise far from the world origin; world position = cameraPosition + reconstructed offset.
struct PreviousGBufferCamera
{
    Matrix4 view;
    Matrix4 projection;
    Matrix4 inverseCameraRelativeViewProjection;
    Vector3 position;
};

// RTXPT.2 R4: the previous frame's G-buffer as path-traced consumers may read it. Only handed out while
// valid; the SRVs are in the resource descriptor heap and in PIXEL|NON_PIXEL_SHADER_RESOURCE state.
struct PreviousGBufferView
{
    unsigned int depthIndex = 0;
    unsigned int surfaceIndex = 0;
    unsigned int geometricNormalIndex = 0;
    unsigned int materialIndex = 0;
    PreviousGBufferCamera camera;
};

class Scene;
class RenderSlotView;
struct FrameLighting;
class FileSceneAssetCatalog;
class FileSceneRuntime;
struct Material;

class Renderer
{
    public:
    ~Renderer();

    bool Initialize(
        void* windowHandle,
        unsigned int width,
        unsigned int height,
        const std::filesystem::path& assetRoot, std::span<const std::byte> packagedShaders = {},
        const HDRImageData* environment = nullptr, std::string environmentIdentity = {},
        bool deferEditorResources = false,
        // Packaged runtime only: the archive's material table bootstrap entry (empty for archives that predate
        // it). Development loads assets/MaterialTables instead. Absence never fails initialization.
        std::span<const std::byte> packagedMaterialTables = {}, const RenderingConfiguration* initialConfiguration = nullptr,
        // M0c.5 Stage 5.1: the Project Browser initializes only the core (device, shader library, heaps, ImGui, swap
        // chain); EnsureSceneRenderer initializes the rest when a project is selected.
        bool deferSceneRenderer = false,
        // M0c.5 Stages 5.2/5.3: a Project Browser workflow start (a Browser selection or a command-line project). Its renderer
        // bootstraps with the 16x8 neutral environment instead of the first .hdr, and creates AIR, its views, the mist pass and
        // the Legacy passes on first use. Packaged, developer and verification starts create them eagerly, as before.
        bool projectWorkflowStart = false);
    // M0c.5 Stage 5.1: initializes the scene renderer deferred by Initialize, between frames. Idempotent once it
    // succeeds; a failure is final (Shutdown releases the partial group). Required before any scene, configuration
    // preparation or Editor resources.
    bool EnsureSceneRenderer();
    bool IsSceneRendererInitialized() const noexcept { return m_sceneRendererState == SceneRendererState::Initialized; }
    // M0c.5 Stage 5.1: initializes NGX once, on the main thread between frames, when DLSS is requested. Called at project
    // initialization (before the first frame sizes the scene) and by SetRenderScale. Failure is reported, never fatal.
    void EnsureDlssBackend(bool dlssRequested);
    // M0c.5 Stage 5.5: starts NGX's initialization on its own thread (DlssBackend::BeginInitialize) when DLSS is requested and
    // NGX is neither initialized nor initializing. EnsureDlssBackend (the first frame that sizes the scene for DLSS) and
    // configuration preparation (PollDlssBackend) complete it; nothing calls NGX meanwhile.
    void BeginDlssBackend(bool dlssRequested);
    // Adopts a finished initialization without waiting. True when none is pending.
    bool PollDlssBackend();
    // M0c.5 Stage 5.5: between InitializeProject's phases, polls the pending configuration's preparation as a frame would
    // (accepts finished libraries, queues their DXR pipelines), without presenting or switching anything.
    void AdvanceConfigurationPreparation();
    // First project selection only for interactive startup; legacy initialization calls this
    // eagerly. Idempotent, with no project asset requests or scene recording. Requires the scene renderer.
    bool InitializeEditorResources();
    using FrameRenderResult = RendererDiagnostics::FrameRenderResult;

    // ECS phase 9 (9h-3): `view` is the scene's camera, viewport exposure, demo sun and lighting settings (were read from
    // Scene); borrowed for this call.
    [[nodiscard]] FrameRenderResult Render(const Scene& scene, const SceneViewSettings& view, const RendererOptions& options);
    // Foliage wind: sways the scene's wind objects for the frame Render draws next with the same options (options.wind; none
    // takes every sway away). Call right before Render.
    void UpdateWind(Scene& scene, const RendererOptions& options);
    // Project Browser only: no scene, previews, asset uploads or compute recording.
    [[nodiscard]] bool RenderUIOnly();
    void Shutdown();

    bool Resize(
        unsigned int width,
        unsigned int height);

    struct FinalSceneImage
    {
        D3D12_GPU_DESCRIPTOR_HANDLE srv{};

        unsigned int width = 0;
        unsigned int height = 0;
    };

    // Borrowed descriptor: valid until checked renderer resize or shutdown, never owned by ImGui.
    // Its extent is the output extent.
    [[nodiscard]] bool TryGetFinalSceneImage(FinalSceneImage& image) const;

    // UPSCALING.2A: the scene's two extents. Output is the extent ResizeScene requests and the final scene image has;
    // render is the extent every scene pass, history and dispatch is sized from. They are equal until an upscaler
    // exists. All zero before initialization and while a scene resize is incomplete or failed.
    struct SceneResolution
    {
        unsigned int renderWidth = 0;
        unsigned int renderHeight = 0;
        unsigned int outputWidth = 0;
        unsigned int outputHeight = 0;
    };

    SceneResolution GetSceneResolution() const noexcept
    {
        return {m_sceneWidth, m_sceneHeight, m_outputWidth, m_outputHeight};
    }

    // UPSCALING.2C experimental render scale. Diagnostic75 renders the scene at 75% of the output extent per axis and
    // presents it through the diagnostic bilinear resolve (not an upscaler). UPSCALING.3C Dlss75: the same extents,
    // reconstructed by DLSS Super Resolution on raster-primary path-traced frames whenever DLSS can run (otherwise the
    // diagnostic resolve, reported as inactive). UPSCALING.3D DlssQuality/Balanced/Performance: the same, at the render
    // extent NGX reports optimal for that preset and the output extent (75% when NGX reports none; DLSS then inactive).
    enum class RenderScale
    {
        Native,
        Diagnostic75,
        Dlss75,
        DlssQuality,
        DlssBalanced,
        DlssPerformance
    };

    static constexpr bool IsDlssRenderScale(RenderScale scale) noexcept
    {
        return scale == RenderScale::Dlss75 || scale == RenderScale::DlssQuality || scale == RenderScale::DlssBalanced ||
            scale == RenderScale::DlssPerformance;
    }

    // UPSCALING.3D: the NGX preset of a preset scale (none for the diagnostic Dlss75 and the non-DLSS scales).
    static std::optional<DlssQualityPreset> GetDlssPreset(RenderScale scale) noexcept;

    // Takes effect at the next ResizeScene, which recreates the extent-sized resources only when the render extent
    // changes. Set it before ResizeScene, outside any frame recording.
    void SetRenderScale(RenderScale scale, bool eligible = true, bool retry = false, bool normalRequest = false);
    // RR.1C: a latched Ray Reconstruction failure is a pending fallback too.
    bool HasPendingDlssFallback() const noexcept
    {
        return (!m_dlssFailure.empty() && IsDlssRenderScale(m_renderScale)) ||
            (!m_rrFailure.empty() && m_rayReconstructionEffective);
    }
    RenderScale GetRenderScale() const noexcept { return m_renderScale; }

    // UPSCALING.2B: length of the camera jitter sequence (Halton(2, 3), indices 1..8).
    static constexpr std::uint32_t CameraJitterPhaseCount = 8;

    // UPSCALING.3B: the DLSS jitter phase count for a render/output extent pair: max(16, round(8 * output pixels /
    // render pixels)) (DLSS Programming Guide 3.7.1.1 formula and table; 2.2 asks for at least 16).
    static std::uint32_t DlssJitterPhaseCount(unsigned int renderWidth, unsigned int renderHeight,
        unsigned int outputWidth, unsigned int outputHeight) noexcept;

    // UPSCALING.3B: the last prepared frame's upscaler inputs (prepared = false unless preparation is on).
    const UpscalerFrameInputs& GetUpscalerInputs() const noexcept { return m_upscalerInputs; }

    // UPSCALING.3B/3C: how the last frame was presented.
    const char* GetPresentationModeName() const noexcept
    {
        // RR.1C: the experimental Ray Reconstruction path, at DLAA or a preset.
        if(m_rayReconstructionEffective)
        {
            if(!m_rrEvaluatedLastFrame)
            {
                return "DLSS Ray Reconstruction (inactive)";
            }

            return m_renderScale == RenderScale::Native ? "DLSS Ray Reconstruction DLAA" : "DLSS Ray Reconstruction";
        }

        if(!PresentationResolveActive())
        {
            return "Native";
        }

        switch(m_renderScale)
        {
        case RenderScale::Dlss75:
            return m_dlssActiveLastFrame ? "DLSS 75% (diagnostic)" : "Diagnostic Bilinear (DLSS inactive)";
        case RenderScale::DlssQuality:
            return m_dlssActiveLastFrame ? "DLSS Quality" : "Diagnostic Bilinear (DLSS Quality inactive)";
        case RenderScale::DlssBalanced:
            return m_dlssActiveLastFrame ? "DLSS Balanced" : "Diagnostic Bilinear (DLSS Balanced inactive)";
        case RenderScale::DlssPerformance:
            return m_dlssActiveLastFrame ? "DLSS Performance" : "Diagnostic Bilinear (DLSS Performance inactive)";
        default:
            return "Diagnostic Bilinear";
        }
    }

    // UPSCALING.3C: whether the last frame was reconstructed by DLSS, and why not when DLSS was requested.
    bool IsDlssActiveLastFrame() const noexcept { return m_dlssActiveLastFrame; }
    const char* GetDlssInactiveReason() const noexcept { return m_dlssInactiveReason; }
    // PS.5E: the scheduled Native fallback's stage and detail; empty while DLSS has not failed.
    const std::string& GetDlssFailure() const noexcept { return m_dlssFailure; }
    const DlssFeatureStatus& GetDlssFeatureStatus() const noexcept { return m_dlssBackend.GetFeatureStatus(); }

    // UPSCALING.3C: NGX InJitterOffset = DlssJitterSign * CameraJitterStatus (per axis). Verified by the jitter-sign
    // test (build/upscaling-3c/REPORT.md section 4).
    static constexpr float DlssJitterSignX = -1.0f;
    static constexpr float DlssJitterSignY = -1.0f;

    const CameraJitterStatus& GetCameraJitterStatus() const noexcept { return m_cameraJitterStatus; }

    // UPSCALING.3A: what the DLSS Super Resolution backend found at initialization (informational).
    const DlssStatus& GetDlssStatus() const noexcept { return m_dlssBackend.GetStatus(); }

    // Copied evidence of the most recently recorded frame view (identity and matrices) and the
    // number of camera cuts applied. Read-only; selection stays with the caller's RendererOptions.
    const std::optional<RenderViewIdentity>& GetRecordedViewIdentity() const noexcept { return m_renderedViewIdentity; }
    const Matrix4& GetRecordedView() const noexcept { return m_recordedView; }
    const Matrix4& GetRecordedProjection() const noexcept { return m_recordedProjection; }
    std::uint64_t GetCameraCutCount() const noexcept { return m_cameraCutCount; }
    // Physical sky S5B: the lighting cuts applied (a 2-stop jump of the sun, a Directional or the published sky), each handled as a
    // camera cut.
    std::uint64_t GetLightingCutCount() const noexcept { return m_lightingCutCount; }
    // LIGHT.1 evidence: the sun and the deferred light count of the last recorded frame.
    const DirectionalLight& GetRecordedSun() const noexcept { return m_recordedSun; }
    std::uint32_t GetRecordedAdditionalLightCount() const noexcept { return m_recordedAdditionalLightCount; }
    const PathTraceReferenceStatus& GetPathTraceReferenceStatus() const noexcept { return m_pathTraceStatus; }
    // PS.5C: the last recorded frame's PSR: whether it was requested, the replacement chain that actually ran (0: none)
    // and why the requested PSR lighting is unavailable (empty while it runs). The same values DebugUI shows.
    struct PsrStatus
    {
        bool requested = false;
        std::uint32_t activeChain = 0;
        std::string unavailable;
    };
    const PsrStatus& GetPsrStatus() const noexcept { return m_psrStatus; }
    // SHARC.4E: the cache's statistics for the Editor (two frames old; valid only with SharcSettings::statistics).
    const SharcStatus& GetSharcStatus() const noexcept { return m_sharcStatus; }
    // Path Tracing's (the hybrid's) availability, as the last evaluation assessed it.
    const PathTraceModeAvailability& GetPathTracingAvailability() const noexcept
    {
        return m_restirPtAvailability;
    }
    // ER.1 Phase 2: why the selected path-tracing denoiser is not active yet; empty otherwise.
    const std::string& GetDenoiserPreparation() const noexcept { return m_denoiserPreparation; }
    // PS.5B: the effective path-tracing denoiser, and why it cannot denoise (empty while it does): a creation failure
    // of the Engine denoiser's passes, or (R-45) why Ray Reconstruction cannot run.
    PathTraceDenoiserMode GetPathTraceDenoiserMode() const noexcept { return m_pathTraceDenoiserMode; }
    std::string GetPathTraceDenoiserFailure() const;
    // R-45: Path Tracing runs only with DLSS Ray Reconstruction. Empty while it is available (or NGX has not reported
    // yet) and no failure is latched; otherwise why Path Tracing is unavailable (this PC then renders Ray Tracing).
    std::string RayReconstructionUnavailableReason() const;
    // Async DXR preparation: requested versus active lighting mode and the real preparation stage.
    const LightingModeTransitionStatus& GetLightingModeTransitionStatus() const noexcept
    {
        return m_lightingModeTransition.GetStatus();
    }

    // M0c.4 Stage 4.0 (diagnostics, RendererReadiness.cpp): whether the complete requested configuration is ready at this
    // output extent, observed without creating, compiling, allocating, waiting or changing any state; and what the last
    // recorded frame rendered.
    ConfigurationReadiness EvaluateConfigurationReadiness(const RenderingConfiguration& configuration, unsigned int outputWidth,
        unsigned int outputHeight) const;
    RenderedConfiguration GetRenderedConfiguration() const;
    // Layered prep diagnostics (ENGINE_STARTUP_EXIT_AT_TIERS): the ReSTIR PT material tier the published material table
    // needs, once ReSTIR PT runs, that tier is adopted (or failed) and no tier set is preparing; nullopt otherwise.
    std::optional<ReSTIRPTMaterialTier> GetSettledReSTIRPTMaterialTier() const;
    // Layered prep (F5): the ReSTIR PT material tier the active scene's materials need by their definitions (coat, fuzz,
    // thin film, anisotropy; parallax with an assigned height texture, resident or not: a parallax material publishes no
    // height texture until it is resident, so the published table alone shows layered first). Main thread, before
    // SelectPresentedConfiguration, computed against the material table revision GetMaterialTableRevision returns. The tier
    // ReSTIR PT prepares and renders is the union of this and the published table's (NeededReSTIRPTMaterialTier), so a
    // scene asks for layered relief directly. Once a caller gives hints, a tier is requested only while the hint matches
    // the published revision (a table published after the hint waits one frame for its own hint).
    // M5: where baked opacity micromaps are cached (<project>/Cache/OpacityMicromaps; empty: no disk cache).
    void SetOpacityMicromapCacheDirectory(std::filesystem::path directory)
    {
        m_opacityMicromaps.SetCacheDirectory(std::move(directory));
    }

    // M5: a cooked game's shipped .omm blobs (PackagedOpacityMicromaps).
    void AddShippedOpacityMicromaps(std::vector<std::vector<std::byte>> blobs)
    {
        m_opacityMicromaps.AddShippedBlobs(std::move(blobs));
    }

    // H1 (load hitches): the active scene's materials need close-range displacement and/or the forward transparency pass (by
    // their definitions, resident or not). Each pass's pipelines are then created on the pipeline worker, once per session,
    // and adopted at the pass's first use instead of being compiled on the render thread there. Without a pipeline worker, or
    // in a packaged runtime (cooked bytecode), the first use creates them as before.
    void RequestFirstUsePipelines(bool displacement, bool forward);
    // Streaming phase 1 (p1-08): false while a requested job above is still queued or being created, so a level's reveal can
    // wait for the pipelines its materials need.
    bool AreFirstUsePipelinesReady() const;
    // A hidden level's meshes still wait for their ray tracing geometry (RayTracingSceneResources::AreOpaqueRebuildsWaiting).
    bool AreOpaqueRebuildsWaiting() const noexcept { return m_scene->rayTracingScene.AreOpaqueRebuildsWaiting(); }

    void SetSceneMaterialTierHint(ReSTIRPTMaterialTier tier, std::uint64_t revision)
    {
        m_scene->sceneMaterialTierHint = tier;
        m_scene->sceneMaterialTierHintRevision = revision;
    }

    // M0c.4 Stage 4.1/4.2 (RendererConfigurationPreparation.cpp): the configuration to present this frame. Called once per
    // frame before the render scale is applied. While the request's identity (ConfigurationIdentity) differs from the
    // presented one, the presented configuration is returned unchanged and the request is prepared in the background;
    // once everything it needs is ready, the request is returned and becomes presented. Never blocks.
    const RenderingConfiguration& SelectPresentedConfiguration(const RenderingConfiguration& requested);
    // A later request in the same frame (the Editor's settings window draws after the scale is applied): returned when its
    // identity is the one selected this frame (its per-frame values apply now), otherwise the selected configuration
    // (the new identity is prepared from the next frame on).
    RenderingConfiguration PresentConfiguration(const RenderingConfiguration& latest) const;
    // DLSS eligibility of the presented configuration: Path Tracing with a denoiser, prepared and switching or active; while
    // the first request prepares at startup, the request's own eligibility (its render extent is set up once).
    bool IsPresentedDlssEligible() const;
    // Stage 4.4: starts preparing a configuration as soon as it is known, before the first frame (packaged preflight, a
    // command-line project, a Project Browser selection). Equivalent to the first frame's SelectPresentedConfiguration.
    void BeginConfigurationPreparation(const RenderingConfiguration& requested);
    // Stage 4.3: the first request is still preparing: frames record no lighting (no Ray Tracing, no path tracing) and
    // present the preparation screen; uploads, residency, acceleration structures and AIR continue.
    bool IsLightingSuppressed() const noexcept;
    const ConfigurationPreparationStatus& GetConfigurationPreparationStatus() const noexcept
    {
        return m_configurationPreparation.GetStatus();
    }

    // Whether any configuration has been selected yet (BeginConfigurationPreparation or a frame).
    bool HasPresentedConfiguration() const noexcept
    {
        return m_configurationPreparation.HasPresented();
    }

    // BT.3, read-only: the DXR workers' activity (zero when a worker does not exist), and what the last Render's
    // preparation gates concluded. Render thread only.
    void GetDxrWorkerActivity(AsyncWorkerActivity& libraries, AsyncWorkerActivity& pipelines) const;

    const DxrPreparationFrameReport& GetDxrPreparationFrameReport() const noexcept
    {
        return m_dxrPreparationReport;
    }

    // RTXPT.2 R4: false, leaving the view untouched, unless the previous PT frame's copy was submitted and
    // no invalidation has happened since.
    bool TryGetPreviousGBuffer(PreviousGBufferView& view) const;

    std::optional<MaterialPreviewImage> GetMaterialPreviewImage() const
    {
        return m_materialPreviewRenderer.GetImage(m_resourceDescriptorHeap);
    }

    // Asset editor tabs: the mesh an asset tab's viewport previews (levels, bounds, overlay samples), or null.
    const MaterialPreviewRenderer::InteractiveMeshInfo* GetMaterialPreviewMeshInfo(unsigned int level)
    {
        return m_materialPreviewRenderer.GetInteractiveMeshInfo(level);
    }

    MaterialPreviewRenderer::InteractiveStatistics GetMaterialPreviewStatistics() const
    {
        return m_materialPreviewRenderer.GetInteractiveStatistics();
    }

    // Enqueue between frames, before command recording; true means accepted, not image-ready.
    bool RequestSavedMaterialThumbnail(
        const ProjectPaths& paths,
        const ProjectAssetRegistry& registry,
        const AssetID& id,
        std::string& error)
    {
        return m_materialPreviewRenderer.RequestSavedThumbnail(
            paths, registry, id, m_commandContext.GetCompletedFenceValue(), error);
    }

    std::optional<MaterialPreviewImage> GetSavedMaterialThumbnailImage()
    {
        return m_materialPreviewRenderer.GetThumbnailImage(m_resourceDescriptorHeap);
    }

    std::optional<MaterialPreviewImage> GetSavedMaterialThumbnailImage(
        const ProjectPaths& paths, const AssetID& id)
    {
        return m_materialPreviewRenderer.GetThumbnailImage(m_resourceDescriptorHeap, paths, id);
    }

    // O(1) display of a resident saved-thumbnail image by its cache handle; see MaterialPreviewRenderer.
    MaterialPreviewRenderer::ResidentThumbnail PinResidentMaterialThumbnail(size_t slot, std::uint64_t serial,
        D3D12_GPU_DESCRIPTOR_HANDLE& srv)
    {
        return m_materialPreviewRenderer.PinResidentThumbnail(m_resourceDescriptorHeap, slot, serial, srv);
    }

    void BeginSavedMaterialThumbnailWorkingSet()
    {
        m_materialPreviewRenderer.BeginThumbnailWorkingSet();
    }

    // Mesh thumbnail integration points; callers poll between frames using the live project registry.
    bool RequestMeshThumbnail(const ProjectPaths& paths, const ProjectAssetRegistry& registry,
        const AssetID& id, std::uint64_t& ticket, std::string& error,
        MaterialPreviewRenderer::MeshThumbnailConsumer consumer = MaterialPreviewRenderer::MeshThumbnailConsumer::AssetBrowser)
    {
        return m_materialPreviewRenderer.RequestMeshThumbnail(paths, registry, id, ticket, error, consumer);
    }

    void PollMeshThumbnails(const ProjectPaths& paths, const ProjectAssetRegistry& registry)
    {
        auto& diagnostics = MeshThumbnailDiagnostics::Get();
        MeshThumbnailDiagnostics::Timer pollTimer(diagnostics.pollMicroseconds);
        MeshThumbnailDiagnostics::Add(diagnostics.polls);
        const ThumbnailFrameBudget::EntryPoint frameTiming;
        m_materialPreviewRenderer.PollMeshThumbnailGPUCompletion(m_commandContext.GetCompletedFenceValue());
        m_materialPreviewRenderer.PollMeshThumbnailPreparation(paths, registry);
    }

    std::optional<MaterialPreviewRenderer::MeshThumbnailImage> GetMeshThumbnailImage(std::uint64_t ticket)
    {
        return m_materialPreviewRenderer.GetMeshThumbnailImage(m_resourceDescriptorHeap, ticket);
    }

    std::string GetMeshThumbnailError(std::uint64_t ticket) const
    {
        return m_materialPreviewRenderer.GetMeshThumbnailError(ticket);
    }

    bool IsMeshThumbnailRequestCurrent(std::uint64_t ticket) const
    {
        const auto* job = m_materialPreviewRenderer.GetMeshThumbnailPreparation(ticket);
        return job && job->state != MeshThumbnailPreparation::State::Cancelled &&
            job->state != MeshThumbnailPreparation::State::Failed &&
            m_materialPreviewRenderer.GetMeshThumbnailError(ticket).empty();
    }

    // True when preparation itself failed (unreadable, unsupported or invalid source), as opposed
    // to a temporary GPU-side failure reported through GetMeshThumbnailError.
    bool HasMeshThumbnailPreparationFailed(std::uint64_t ticket) const
    {
        const auto* job = m_materialPreviewRenderer.GetMeshThumbnailPreparation(ticket);
        return job && job->state == MeshThumbnailPreparation::State::Failed;
    }

    void DiscardMeshThumbnail(std::uint64_t ticket,
        MaterialPreviewRenderer::MeshThumbnailConsumer consumer = MaterialPreviewRenderer::MeshThumbnailConsumer::AssetBrowser)
    {
        MeshThumbnailDiagnostics::Add(MeshThumbnailDiagnostics::Get().browserDiscards);
        m_materialPreviewRenderer.DiscardMeshThumbnailPreparation(ticket, consumer);
    }

    void DiscardSavedMaterialThumbnailRequests()
    {
        m_materialPreviewRenderer.DiscardThumbnailRequests();
    }

    void InvalidateSavedMaterialThumbnailImages()
    {
        m_materialPreviewRenderer.InvalidateThumbnailImages();
    }

    void InvalidateSavedMaterialThumbnailSource(const std::filesystem::path& path)
    {
        m_materialPreviewRenderer.InvalidateThumbnailSource(path);
    }

    void RevalidateSavedMaterialThumbnails()
    {
        m_materialPreviewRenderer.RevalidateThumbnailImages();
    }

    void SetSavedMaterialThumbnailValidationInterval(std::chrono::milliseconds interval)
    {
        m_materialPreviewRenderer.SetThumbnailValidationInterval(interval);
    }

    void PrepareMaterialPreviewTextures(
        const std::optional<MaterialPreviewRequest>& request,
        const ProjectAssetRegistry& registry)
    {
        // Editor speed P3: the frame's first thumbnail entry point starts the shared 0.5 ms thumbnail budget.
        ThumbnailFrameBudget::BeginFrame();
        m_materialPreviewRenderer.PollThumbnailCapture(m_commandContext.GetCompletedFenceValue());
        m_materialPreviewRenderer.PrepareTextures(request, registry);
    }

    bool ResizeScene(unsigned int width, unsigned int height);

    ID3D12Device* GetDevice();
    ResourceUploader& GetResourceUploader();
    DescriptorHeap& GetResourceDescriptorHeap();
    ShaderLibrary& GetShaderLibrary();
    DebugUI& GetDebugUI();

    // Shared shader-visible CBV/SRV/UAV heap accounting for diagnostics; never logs.
    DescriptorHeap::Statistics GetResourceDescriptorStatistics() const noexcept
    {
        return m_resourceDescriptorHeap.GetStatistics();
    }

    // Main-thread reclaim boundary for descriptor exhaustion. Outside any recording, asks the
    // Editor texture-thumbnail and mesh-thumbnail caches to release idle, fence-retired SRVs.
    // Scene, DXR, material and in-flight descriptors are never touched. Returns the count freed.
    size_t ReclaimIdleEditorDescriptors();


    // W6.4: whether the stable BLAS registry already holds this mesh (a residency batch builds a BLAS for each mesh it lacks).
    bool HasStableBLAS(const Mesh* mesh) const
    {
        return m_scene->rayTracingScene.m_blasRegistry.meshToBottomLevel.contains(mesh);
    }

    unsigned int GetMembershipCandidatesInFlight() const
    {
        return m_commandContext.CountCandidatesInFlight();
    }

    // Preparation only. No scene mesh binding or active DXR snapshot publication.
    std::optional<RayTracingSceneResources::ReplacementCandidate> PrepareDXRMembershipCandidate(
        const FileSceneRuntime& runtime, FileSceneAssetCatalog& catalog,
        const std::vector<RayTracingSceneResources::ResidencyProposal>& proposals,
        unsigned int frameSlot, std::string& error, const FileSceneRuntime* membershipSource = nullptr,
        RayTracingSceneResources::CandidateFailure* failure = nullptr);
    RayTracingSceneResources::CandidateStatus PollDXRMembershipCandidate(
        const RayTracingSceneResources::ReplacementCandidate& candidate, const FileSceneRuntime& runtime,
        FileSceneAssetCatalog& catalog, std::string& error) const;

    bool InitializeSceneResources(
        const Scene& scene,
        const std::vector<Material*>& materials);

    // Failed-attempt recovery only; may drain the queue. Candidate assets must
    // remain alive until this succeeds.
    [[nodiscard]] bool CleanupFailedSceneInitialization(const Scene& candidate);

    [[nodiscard]] bool ReleaseSceneResources();
    // Checked teardown only: the caller's queue drain for `scene`'s current resource lifetime, outside recording.
    [[nodiscard]] bool DrainSceneGPU(const Scene& scene);
    void ResetSceneHistory();

    // Asset editor stage 2 (DESIGN.md section 2): scene slots. The parameterless Initialize/ReleaseSceneResources address the
    // Level slot. The AssetPreview slot is created by its first initialization and released in the background: its
    // acceleration structure build is not waited for (the slot is Building until its fence completes) and its release waits
    // for the last frame that used it (Retiring), so neither drains the GPU (D6).
    enum class SceneSlotState : std::uint8_t
    {
        Absent,
        Building,
        Ready,
        Retiring
    };
    bool InitializeSceneResources(SceneSlot slot, const Scene& scene, const std::vector<Material*>& materials);
    [[nodiscard]] bool ReleaseSceneResources(SceneSlot slot);
    SceneSlotState GetSceneSlotState(SceneSlot slot) const noexcept;
    // Between frames: the slot that per-scene calls without a scene or lifetime argument address (material and texture
    // publications, wind, residency, AIR requests...). Cheap: switch policy runs only when Render draws another slot than the
    // last one. The Engine selects Level at the start of each frame and AssetPreview around its preview work.
    bool SelectSceneSlot(SceneSlot slot) noexcept;
    SceneSlot GetSelectedSceneSlot() const noexcept
    {
        return m_scene->slot;
    }
    // The slot the last rendered frame drew, and how often a frame drew another slot than the one before (switch policy runs).
    std::optional<SceneSlot> GetRenderedSceneSlot() const noexcept;
    std::uint64_t GetSceneSlotActivations() const noexcept
    {
        return m_sceneSlotActivations;
    }
    // Retires released slots whose last frame has completed (also run by Render). Between frames.
    void CollectRetiredSceneSlots();
    // Released slots not torn down yet. Owners of a released slot's meshes and materials keep them until this is 0.
    std::size_t GetRetiredSceneSlotCount() const noexcept
    {
        return m_retiredSceneSlots.size();
    }
    // Stage 2 Studio lighting: `slot` reads a dim neutral environment (radiance `radianceScale` times the neutral 18% grey)
    // instead of the level's environment or sky. The map is made once per session, on first use, and kept until Shutdown.
    bool UseStudioEnvironment(SceneSlot slot, bool use, float radianceScale);
    // Asset editor stage 2 (volumetrics, S2-5): gives a slot's AIR field its pipelines (the level's is prepared at startup; a
    // preview slot's on its first frame with volumetrics). Between frames. False while AIR is unavailable (the level's field
    // never initialized).
    bool PrepareSceneSlotAir(SceneSlot slot);

    // p2b: the Editor's live working color space switch (RendererColorSpaceSwitch.cpp). Waits for the background compile and
    // pipeline workers and the GPU, re-latches the space, compiles every loaded shader and DXR library again for it (the
    // persistent DXIL cache keys on the define, so switching back is mostly cache hits), rebuilds every live pipeline in place
    // (PipelineRegistry) and drops everything converted to or accumulated in the old space: lighting histories, SHARC, the
    // light caches, AIR, mist, haze, probes, sky bakes, the environment and HDRI sky, material thumbnails. The caller then
    // republishes the scene's materials and decals and requests the environment again. Call between frames (no recording
    // open). False with nothing changed in a packaged run (its shaders were cooked for one space) or when a worker stays busy.
    struct WorkingColorSpaceSwitchReport
    {
        double drainSeconds = 0.0;
        double shaderSeconds = 0.0;
        double pipelineSeconds = 0.0;
        double totalSeconds = 0.0;
        std::size_t shaders = 0;
        std::size_t shaderFailures = 0;
        std::size_t libraries = 0;
        std::size_t libraryFailures = 0;
        PipelineRegistry::Report pipelines;
        std::string problem;
    };
    bool SwitchWorkingColorSpace(WorkingColorSpace space, WorkingColorSpaceSwitchReport& report);
    // Post processing PP2 (ColorGrading.h): the last tone-mapped frame, exposed, as Engine log (Rec.2020) 16-bit TIFF plus an identity
    // .cube beside it, for grading in DaVinci Resolve. Waits for the GPU; render thread, between frames.
    bool ExportGradingFrame(const std::filesystem::path& tiffPath, std::string& error);

    // Verification with a fixed frame time (Time::SetFixedDeltaForVerification): AIR, mist and haze wait for their shaders instead of
    // starting whenever those are ready, AIR reads its GPU results at a fixed frame distance, and ResetSceneHistory also restarts the air,
    // the mist, the haze and the GI probes, so a frame's image depends only on how many frames ran since the reset.
    void SetRepeatableFrames(bool enabled) noexcept
    {
        m_repeatableFrames = enabled;
        m_scene->airField.SetRepeatableReadbacks(enabled);
    }

    // SHARC.4B: records a radiance-affecting change for the next scene-lighting latch. History-only resets
    // (camera cuts, leaving path tracing) must not call this.
    void InvalidateSceneLighting(SceneLightingInvalidation reason) noexcept;
    // The scene-lighting epoch of the latest path-traced frame recording (SceneLightingEpoch.h).
    const SceneLightingEpoch::Status& GetSceneLightingEpoch() const noexcept;

    // Nonblocking editor resource retirement; valid only within this Renderer lifetime.
    std::uint64_t GetEditorCompletedFence() const;
    std::uint64_t GetEditorSubmissionFence() const;

    // VX.4C.2: replaces the Editor voxel overlay data (synchronous upload). Call between frames, never while recording.
    // Returns the new generation for EditorVoxelOverlay::Request, or 0 on failure (the previous data stays current).
    std::uint64_t PublishEditorVoxelOverlay(const EditorVoxelOverlay::Data& data, std::string* error);
    // Drops the overlay data; its buffers are released once the GPU completes every frame that read them.
    void ClearEditorVoxelOverlay();
    std::size_t GetEditorVoxelRetiredBufferCount() const noexcept
    {
        return m_editorVoxelPass.GetRetiredCount();
    }

    // VX.5 static voxel obstacle residency (VoxelResidencyResources.h). Main thread, between frames; Render records the uploads
    // at the start of its command list and publishes the table once every region it names is uploaded.
    bool ConfigureVoxelResidency(std::uint32_t regionBricks, int baseExponent, std::uint32_t window, std::string* error);
    void ResetVoxelResidency();
    std::optional<std::uint32_t> AddVoxelResidencyRegion(const Voxel::Residency::PackedRegion& region);
    void RemoveVoxelResidencyRegion(std::uint32_t slot);
    void SetVoxelResidencyTable(std::vector<Voxel::Residency::TableEntry> table);
    std::vector<std::uint32_t> TakeUploadedVoxelResidencySlots();
    // The binding this frame's consumers read; `valid` is 0 until a table is published (every query then answers unknown).
    const VoxelWorldBinding& GetVoxelWorldBinding() const noexcept
    {
        return m_scene->voxelResidency.GetBinding();
    }

    // R1.4c diagnostics: chunk, page, slot, retirement and upload counters of the residency storage (read-only).
    VoxelResidencyResources::Statistics GetVoxelResidencyStatistics() const
    {
        return m_scene->voxelResidency.GetStatistics();
    }

    // AIR.1 air field (AirField.h). Reset re-initializes the whole field on the next enabled frame (scene change); Release frees
    // its storage once the GPU is done with it.
    void ResetAirField() noexcept
    {
        m_scene->airField.ResetField();
    }

    void ReleaseAirField();

    // R1.5b (decisions D4, D5): a packaged game whose cooked scene requests AIR initializes it here, before its first AIR frame: the air
    // field's pipelines, the pressure solver's (eagerly), the mist noise volumes from their archive bytes and the mist's Original
    // Raymarch stages. Main thread, after Initialize, between frames. Allocates no field storage (that waits for the first enabled
    // frame). Idempotent; false when a pipeline cannot be created (the field then stays uninitialized and records nothing).
    struct PackagedAirInitialization
    {
        double milliseconds = 0.0;
        int noiseVolumes = 0;
        bool pressurePipelines = false;
        bool mistPipelines = false;
    };

    bool InitializePackagedAir(std::span<const std::byte> worley, std::span<const std::byte> curl, std::span<const std::byte> filaments,
        PackagedAirInitialization* report = nullptr);
    bool IsAirFieldInitialized() const noexcept
    {
        return m_scene->airField.IsInitialized();
    }

    // Atmosphere S-20: the sky clock (seconds) the clouds drifted to last frame; the next frame adds its clamped frame time.
    double GetSkyTimeSeconds() const noexcept
    {
        return m_skyTimeSeconds;
    }

    // Atmosphere S-20: the direction the last lit frame's sun light travels (zero before the first): the Local weather tier's sun.
    Vector3 GetLastSunTravelDirection() const noexcept;

    // AIR.4F: zeroes all mist on the next frame with mist.
    void ClearAirMist() noexcept
    {
        m_scene->airField.ClearMist();
    }
    // Valid after an enabled frame recorded its update; consumers in that frame read it.
    const AirFieldBinding& GetAirFieldBinding() const noexcept
    {
        return m_scene->airField.GetBinding();
    }

    // AIR.4D D2: the latest Air Motor emission status, by AirMotorInstance::tag (a few frames old; empty while air is off).
    // AIR.4E.5b.1: the fixed air steps the latest frame recorded.
    std::uint32_t GetAirStepCount() const noexcept
    {
        return m_scene->airField.GetLastStepCount();
    }

    // AIR fix A (4): whether the latest projected AIR step applied buoyancy.
    bool WasAirLastStepBuoyant() const noexcept
    {
        return m_scene->airField.WasLastStepBuoyant();
    }

    // AIR async compute (AIR optimization report item 3): which queue each frame's AIR work went to, why a frame kept it on the frame
    // queue, and the GPU time of that work on its queue (two timestamps around it, read once the frame slot's fence completes).
    struct AirQueueStatistics
    {
        std::uint64_t asyncFrames = 0;
        // Async frames ordered after their direct list: a resource created during AIR's recording was activated on the frame list.
        std::uint64_t afterFrame = 0;
        std::uint64_t syncFrames = 0;
        // Why a frame kept AIR on the frame queue: switched off (ENGINE_AIR_ASYNC=0, the setter) or no compute queue; the frame
        // reads AIR (mist shown, an AIR view open); the VX.5 residency wrote this frame; diagnostic stage markers are set.
        std::uint64_t syncDisabled = 0;
        std::uint64_t syncReaders = 0;
        std::uint64_t syncVoxelUploads = 0;
        std::uint64_t syncStageMarkers = 0;
        // Async frames with readers of AIR: the frame's direct recording is split at the first reader, whose part waits for the
        // compute work (CommandContext::SplitForAsyncComputeReaders). ENGINE_AIR_ASYNC_SPLIT=0 keeps such frames on the frame queue.
        std::uint64_t asyncSplitFrames = 0;
        bool lastAsync = false;
        // The latest measured frame's AIR GPU time on its queue in milliseconds (-1: none yet), and whether that was the compute queue.
        double lastMilliseconds = -1.0;
        bool lastMeasuredAsync = false;
        // The latest measured frame's GPU span in milliseconds (-1: none yet): from a direct-queue timestamp at AIR's record point to the
        // later of AIR's end (on its queue) and the end of the frame's direct list, on CPU time (each queue's clock calibration).
        double lastSpanMilliseconds = -1.0;
        std::uint64_t measuredFrames = 0;
        // The latest frame's CPU wait in CommandContext::Begin for its slot's frame fence, in milliseconds.
        double lastBeginFenceWaitMilliseconds = 0.0;
    };

    const AirQueueStatistics& GetAirQueueStatistics() const noexcept
    {
        return m_airQueueStatistics;
    }

    // On by default (ENGINE_AIR_ASYNC=0 turns it off for the session); the A/B probe switches it between frames.
    void SetAirAsyncCompute(bool enabled) noexcept
    {
        m_airAsyncCompute = enabled;
    }

    bool IsAirAsyncComputeEnabled() const noexcept
    {
        return m_airAsyncCompute;
    }

    const std::map<std::uint64_t, AirMotorEmissionStatus>& GetAirMotorEmission() const noexcept
    {
        return m_scene->airField.GetEmissionStatus();
    }

    // AIR.4F F2: the latest Mist Emitter status, by MistEmitterInstance::tag (a few frames old; empty while mist is off).
    const std::map<std::uint64_t, MistEmitterStatus>& GetMistEmitterStatus() const noexcept
    {
        return m_scene->airField.GetMistEmitterStatus();
    }

    // AIR.4F.2b: the latest frame's motors (by tag) that reached the air window but found every motor slot taken.
    const std::vector<std::uint64_t>& GetAirMotorsWithoutCapacity() const noexcept
    {
        return m_scene->airField.GetMotorsWithoutCapacity();
    }

    bool WaitForGPU();

    bool ReplaceMeshGeometry(
        Mesh& mesh,
        const void* vertices,
        size_t vertexCount,
        const unsigned int* indices,
        size_t indexCount);

    const std::vector<EnvironmentAsset>& GetAvailableEnvironments() const
    {
        return m_availableEnvironments;
    }

    size_t GetCurrentEnvironmentIndex() const
    {
        return m_currentEnvironmentIndex;
    }

    // radianceScale: EnvironmentRadianceMultiplier of the scene the environment lights. It is part of the
    // environment's identity, so a calibration change rebuilds the environment.
    bool SetEnvironment(size_t index, float radianceScale);
    bool SetEnvironmentImage(const HDRImageData*, std::string identity, std::string displayName, std::string reference = {},
        float radianceScale = 1.0f);
    const std::string& GetEnvironmentIdentity() const noexcept { return m_environmentIdentity; }

    // Physical sky S1: the renderer's persistent atmosphere (its published generation and failure, for the Editor and tests).
    const SkyAtmosphere& GetSkyAtmosphere() const noexcept { return m_skyAtmosphere; }
    // Whether the most recent frame lit from the physical sky's published environment.
    bool IsSkyEnvironmentActive() const noexcept { return m_skyEnvironmentThisFrame; }

    // Physical sky S4 (§4.11, §4.12.5): the sky's sizes (the Sky project settings: environment width, reflection cube size and the
    // HDRI sky quality), read when the scene renderer initializes; later calls change nothing (the resources are allocated once
    // for the session).
    void SetSkyResourceSizes(unsigned int environmentWidth, unsigned int cubeSize, unsigned int hdriBackgroundWidth) noexcept
    {
        m_skyResourceSizes.environmentWidth = environmentWidth;
        m_skyResourceSizes.cubeSize = cubeSize;
        m_skyResourceSizes.hdriBackgroundWidth = hdriBackgroundWidth;
    }
    // Prepares an HDRI sky on a worker; the sky's sets then bake it (RendererOptions::hdriSky frames). The previous HDRI sky keeps
    // rendering until the new one publishes. The ticket (never 0) is Published once the sky's published set holds it, Failed when
    // the preparation fails (those frames then light from the S0.5 environment). Supersedes any earlier request.
    std::uint64_t RequestSkyHdri(SkyHdriSource source);
    // Forgets the HDRI sky request (Physical, Neutral and None skies); its preparation is cancelled. QuerySkyHdri (below, with the
    // S0.5 states) observes a request.
    void ClearSkyHdri();
    // The prepared HDRI sky (null while none is prepared).
    const SkyHdriTexels* GetPreparedSkyHdri() const noexcept { return m_skyHdri.get(); }

    // S0.5 asynchronous environment replacement (see EnvironmentPreparation.h). Rendering keeps the published environment
    // until the requested one is fully prepared on the GPU; it then becomes active at the start of a frame. Only the newest
    // request can publish: every request supersedes the previous one, and synchronous SetEnvironment/SetEnvironmentImage
    // and CancelEnvironmentPreparation cancel any in flight. Returns the request's ticket (never 0).
    std::uint64_t RequestEnvironment(EnvironmentPreparationSource source);
    enum class EnvironmentPreparationState
    {
        Unknown,
        Pending,
        Published,
        Failed,
        Superseded,
    };
    EnvironmentPreparationState QueryEnvironmentPreparation(std::uint64_t ticket, std::string* error = nullptr) const;
    // Physical sky S4: an HDRI sky request's state (RequestSkyHdri), in the same states.
    EnvironmentPreparationState QuerySkyHdri(std::uint64_t ticket, std::string* error = nullptr) const;
    void CancelEnvironmentPreparation();
    // Also true while a replaced environment or staging buffer waits for its fence, so a settled scene's memory is final.
    bool IsEnvironmentPreparationPending() const noexcept
    {
        return m_environmentState == EnvironmentPreparationState::Pending ||
            std::any_of(m_environmentRetirements.begin(), m_environmentRetirements.end(),
                [](const auto& retirement) { return retirement.fence != UINT64_MAX; });
    }
    // S0.8B asynchronous geometry uploads (RendererGeometryUploads.cpp). A batch of staged buffer copies (collected by
    // ResourceUploader::SetDeferredBufferBatch) is recorded at the end of a later frame recording on the frame queue, at
    // most 32 MiB per frame, so every later BLAS build and draw on that queue sees the data. TakeGeometryUploadState
    // reports Submitted once that frame's submission is confirmed (the destination may then be published) and forgets
    // the ticket. The destinations are borrowed: their owner keeps them alive while the ticket is Queued and, once
    // recorded, until a GPU drain (scene resource release drains and calls ReleaseGeometryUploads). Queue returns 0 when
    // the bounded queue (128 MiB of staging) is full; the caller then uploads synchronously as before.
    enum class GeometryUploadState
    {
        Unknown,
        Queued,
        Submitted,
        Uncertain,
    };
    bool CanQueueGeometryUploads(size_t bytes) const noexcept;
    // H1: `bytes` would be queued once earlier batches drain (it fits the queue on its own but not now): a caller holds the
    // geometry for a later frame instead of uploading it synchronously.
    bool IsGeometryUploadQueueFull(size_t bytes) const noexcept;
    std::uint64_t QueueGeometryUploads(DeferredBufferUploadBatch&& batch);

    // Memory expansion phase C: streamed uploads (texture streaming, the geometry copies above) run on the copy queue
    // (CommandContext::BeginCopyUploads) when one exists. Each frame records new copies up to the byte budget (at least one
    // upload, so a large texture is never starved); geometry and textures share it. Debug: ENGINE_COPY_UPLOAD_MIB sets the
    // starting budget, ENGINE_COPY_QUEUE_UPLOADS=0 keeps the frame-queue path.
    void SetUploadByteBudget(std::uint64_t bytesPerFrame) noexcept
    {
        m_uploadBytesPerFrame = bytesPerFrame;
    }
    struct UploadQueueStatistics
    {
        bool copyQueue = false;
        std::uint64_t budgetBytesPerFrame = 0;
        // Bytes the last submitted frame recorded (textures and geometry).
        std::uint64_t lastFrameBytes = 0;
        // Submitted to the copy queue and not yet complete, and copied but not yet finished on a frame list.
        std::uint64_t backlogBytes = 0;
        std::size_t backlogUploads = 0;
        std::size_t awaitingFinish = 0;
        std::uint64_t ringUsedBytes = 0;
        std::uint64_t ringCapacityBytes = 0;
        std::uint64_t copySubmissions = 0;
        std::uint64_t totalBytes = 0;
    };
    UploadQueueStatistics GetUploadQueueStatistics() const;
    GeometryUploadState TakeGeometryUploadState(std::uint64_t ticket);
    void CancelGeometryUpload(std::uint64_t ticket) noexcept;

    // Sources for the built-in neutral (no assignment) and black (None) environments, as SetEnvironmentImage selects them.
    static EnvironmentPreparationSource NeutralEnvironmentSource(float radianceScale);
    static EnvironmentPreparationSource NoneEnvironmentSource(float radianceScale);
    // The camera exposure state as last read back from the GPU (a few frames old; display only).
    const AutoExposurePass::Readback& GetExposureReadback() const noexcept { return m_autoExposurePass.GetReadback(); }
    // The identity SetEnvironmentImage records for a source identity at a radiance scale.
    static std::string CalibratedEnvironmentIdentity(const std::string& identity, float radianceScale);

    const RendererStatistics& GetStatistics() const;
    // Close-range displacement: the last read-back counters and timing, and the settings the quality guard works from.
    const DisplacementPass::Statistics& GetDisplacementStatistics() const noexcept
    {
        return m_displacementPass.GetLastStatistics();
    }
    DisplacementPass::Settings& GetDisplacementSettings() noexcept { return m_displacementPass.GetSettings(); }
    // The level of detail the slot's mesh was last drawn at (0: full detail).
    std::uint32_t GetDrawnMeshLevel(const Mesh& mesh, std::size_t renderObjectIndex) const;

    // M4.1 shared light sampling: the latest build, its CPU cost and the publication counters. Diagnostics only.
    struct LightSamplingReport
    {
        bool enabled = false;
        bool available = false;
        std::uint64_t revision = 0;
        std::uint64_t builds = 0;
        std::uint64_t copies = 0;
        std::uint64_t failures = 0;
        double lastBuildMilliseconds = 0.0;
        double maximumBuildMilliseconds = 0.0;
        std::uint64_t lastCopyBytes = 0;
        std::uint64_t capacityBytes = 0;
        LightSamplingStatistics statistics;
        // M4.1.1: incremental updates, patch copies, background rebuilds adopted and discarded, and the last
        // incremental update's CPU time.
        std::uint64_t incrementalUpdates = 0;
        std::uint64_t patches = 0;
        std::uint64_t rebuildsAdopted = 0;
        std::uint64_t rebuildsDiscarded = 0;
        // M4.2C: background rebuilds started, whole copies, bytes uploaded in total, and the largest incremental update's
        // CPU time.
        std::uint64_t rebuildsLaunched = 0;
        std::uint64_t fullCopies = 0;
        std::uint64_t uploadBytes = 0;
        double maximumIncrementalMilliseconds = 0.0;
        double lastIncrementalMilliseconds = 0.0;
        bool lastCopyWasPatch = false;
    };

    LightSamplingReport GetLightSamplingReport() const;

    // M4.1: whether the shared light-sampling structures may be built and published. M4.3.5: on by default for ReGIR, which
    // builds them only on its own frames; ENGINE_LIGHT_SAMPLING=1 and sampled NEE build them every frame. Tests turn it off
    // to make the publication unavailable.
    void SetLightSamplingEnabled(bool enabled) noexcept
    {
        m_lightSamplingEnabled = enabled;
    }

    // M4.2A experimental sampled indirect NEE: only with ENGINE_SAMPLED_NEE=1 (the M42A twin libraries), whose estimator
    // these settings select per frame. Sampled NEE runs only when the shared light sampling is published for the frame's
    // table and the table has more than `threshold` lights; otherwise the experimental libraries' exhaustive loop runs.
    struct SampledIndirectNeeSettings
    {
        // false: the exhaustive loop (the in-library reference for A/B comparisons).
        bool sampled = true;
        // K, the RIS candidates per indirect vertex (2..8). M4.2C: 8, the best quality per millisecond in M4.2B.
        std::uint32_t candidates = 8;
        // Sampled only above this many table lights (M4.0: 64). Tests may lower it.
        std::uint32_t threshold = 64;
        // Test only: no indirect luminance clamp on next-event estimates, or on any indirect contribution.
        bool noNeeClamp = false;
        bool noClamp = false;
        // M4.2B: how the indirect luminance clamp treats the sampled finite-light estimate: 0 joint (with the vertex's sun,
        // HDRI and directional estimates, as exhaustive NEE), 1 exempt, 2 separate (clamped on its own).
        std::uint32_t clampPolicy = 1;
        // M4.2B: RIS target p_hat^gamma: 0 gamma 1, 1 gamma 0.75, 2 gamma 0.5.
        std::uint32_t targetTemper = 0;
        // M4.2C: NVIDIA SHARC training's next-event estimation: false keeps its one-light reservoir over every table light
        // (the comparison path). Above the same threshold, with the same K and tempering.
        bool trainingSampled = true;
        // M4.2C: the clamp policy of SHARC training's sampled estimate (as clampPolicy).
        std::uint32_t trainingClampPolicy = 1;
        // ReSTIR DI estimator update (2026-11-30): the finite-light proposal, 0 M4.2 fixed allocation, 1 ReSTIR PT's uniform
        // draw over the cell list and wide pool, 2 (default) as 1 with ReSTIR PT's adaptive walk at the first bounce.
        std::uint32_t proposal = 2;
        // ReSTIR PT's candidate counts per vertex (K at the first bounce, then fewer; default).
        bool vertexCandidates = true;
    };

    struct SampledIndirectNeeReport
    {
        bool librariesRequested = false;
        // The frame selected the sampled estimator for its image paths (mode set, RayQuery twins active).
        bool sampledLastFrame = false;
        // M4.2C: the frame selected sampled SHARC training.
        bool sampledTrainingLastFrame = false;
        std::uint64_t sampledTrainingFrames = 0;
        // M4.2C: frames rendered without table lights because sampling the guard had trusted was unavailable and the
        // exhaustive fallback would have exceeded the workload guard.
        std::uint64_t unsafeFallbackFrames = 0;
        std::uint64_t sampledFrames = 0;
        std::uint64_t exhaustiveFrames = 0;
        // Frames that requested sampling above the threshold but had no light-sampling structures for their table.
        std::uint64_t fallbackFrames = 0;
    };

    void SetSampledIndirectNeeSettings(const SampledIndirectNeeSettings& settings) noexcept
    {
        m_sampledNeeSettings = settings;
    }

    const SampledIndirectNeeSettings& GetSampledIndirectNeeSettings() const noexcept
    {
        return m_sampledNeeSettings;
    }

    const SampledIndirectNeeReport& GetSampledIndirectNeeReport() const noexcept
    {
        return m_sampledNeeReport;
    }

    // The frame's LightSamplingConstants address (0 when not published); valid during the frame's recording.
    D3D12_GPU_VIRTUAL_ADDRESS GetFrameLightSamplingConstants() const noexcept
    {
        return m_frameLightSamplingConstants;
    }

    const CpuTiming::FrameSample& GetCpuFrameTiming() const
    {
        return m_cpuFrameTiming;
    }

    // FG.2: the frame-in-flight slot (0 or 1) that indexes per-frame resources, recordings and fences. It used to be read
    // from the swap chain's back-buffer index; Frame Generation presents twice per frame, so the renderer owns it now.
    unsigned int GetFrameSlot() const noexcept
    {
        return m_frameSlot;
    }

    // FG.2: switches between ordinary presentation (the swap chain on the frame queue presents every frame) and the Frame
    // Generation present path (FramePresenter). Only between frames; drains both queues and recreates the swap chain. False
    // leaves ordinary presentation (or, if even that cannot be restored, stops rendering as a failed resize does).
    bool SetFrameGenerationPresentation(bool enabled);

    bool IsFrameGenerationPresentationActive() const noexcept
    {
        return m_frameGenerationPresentation;
    }

    // Cooked-game port (the packaged status line): whether the last frame presented a generated frame, and why not.
    bool IsFrameGenerationActiveLastFrame() const noexcept
    {
        return m_frameGenerationEvaluatedLastFrame;
    }

    const std::string& GetFrameGenerationInactiveReason() const noexcept
    {
        return m_frameGenerationInactiveReason;
    }

    // FG.3: the saved DLSS Frame Generation toggle, from Engine before each Editor or packaged frame. Render applies it
    // between frames (the present path follows it while Frame Generation is available). ENGINE_FRAME_GENERATION=1
    // (diagnostics, Editor only) requests it whatever is saved.
    void SetFrameGenerationRequested(bool requested);

    // F-08 HDR display output (RendererDisplay.cpp). The saved rendering.display settings, from Engine before each Editor or
    // packaged frame; Render and RenderUIOnly apply them between frames. HDR output runs only when requested and the display the
    // window is on is in HDR mode in Windows.
    struct DisplayOutputRequest
    {
        bool hdr = false;
        bool autoBrightness = true;
        float paperWhiteNits = 203.0f;
        float peakNits = 1000.0f;
        // CS11: 0 Auto (the display's primaries, Display P3 fallback), 1 Display P3, 2 Rec.2020 (no compression).
        int gamut = 0;

        bool operator==(const DisplayOutputRequest&) const = default;
    };

    enum class DisplayOutputState
    {
        Sdr,
        HdrActive,
        // Requested, but Windows has HDR off for this display (or no display information).
        DisplayNotHdr,
        // Requested on an HDR display, but the swap chain could not switch.
        Unsupported
    };

    struct DisplayOutputStatus
    {
        DisplayOutputState state = DisplayOutputState::Sdr;
        // In use while HDR is active (Auto: from the display; Manual: the settings).
        float peakNits = 0.0f;
        float paperWhiteNits = 80.0f;
        // The brightness of display-image 1.0 (the Editor panels and UI): Windows' SDR white level, so the panels match the desktop.
        float uiWhiteNits = 80.0f;
        // What the display reports.
        float displayPeakNits = 0.0f;
        float displaySdrWhiteNits = 80.0f;
    };

    void SetDisplayOutputRequest(const DisplayOutputRequest& request);
    // CS11: the display gamut last resolved (logged when it changes).
    std::string m_displayGamutName;
    // Between frames, before the UI frame begins (ImGui's pipeline may be recreated) and before TryGetFinalSceneImage (the display
    // image may be recreated): reads the display, works out whether HDR runs, and switches the swap chain and images when it changes.
    void ApplyDisplayOutput();
    // The window's display may have changed (WM_DISPLAYCHANGE, a move or resize): read it again before the next frame.
    void NotifyDisplayChanged() noexcept { m_displayChangePending = true; }
    const DisplayOutputStatus& GetDisplayOutputStatus() const noexcept { return m_displayOutputStatus; }
    bool IsHdrOutputActive() const noexcept { return m_hdrOutputActive; }
    // The display image's format: m_finalSceneColor, the Frame Generation images, the UI target. R8G8B8A8_UNORM in SDR.
    DXGI_FORMAT GetDisplayImageFormat() const noexcept
    {
        return m_hdrOutputActive ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
    }

    FramePresenter::Statistics GetFramePresentationStatistics() const
    {
        return m_framePresenter.GetStatistics();
    }

    // NVIDIA Reflex Low Latency (RendererLatency.cpp). Engine::Frame calls BeginLatencyFrame once per frame before it samples
    // input (the driver's sleep point), MarkLatencyInputSampled after the message pump, and MarkLatencyRenderSubmitStart
    // before Render; Render marks its Present. With ReflexMode::Off none of them calls NVAPI.
    void BeginLatencyFrame(ReflexMode mode);
    void MarkLatencyInputSampled();
    void MarkLatencyRenderSubmitStart();

    const ReflexStatus& GetReflexStatus() const noexcept
    {
        return m_reflexLatency.GetStatus();
    }

    // CPU-only diagnostics, independent of asynchronous activation.
    static constexpr bool IsFrameHitchDiagnosticsEnabled()
    {
        return kEnableFrameHitchDiagnostics;
    }

    using FrameHitchRegion = RendererDiagnostics::FrameHitchRegion;

    // Main-thread, between frames only. Identity must be reacquired after scene initialization.
    // Fixed record order/count; texture descriptors cannot change in this checkpoint.
    std::uint64_t GetMaterialTableIdentity() const noexcept
    {
        return m_scene->sceneResourceLifetime;
    }

    // The renderer's frame serial (advances once per rendered frame): the Engine holds a mesh publication off the frame an in-place
    // insertion lands in (6f) by it.
    std::uint64_t GetFrameSerial() const noexcept
    {
        return m_gpuProfilerFrameSerial;
    }

    std::uint64_t GetMaterialTableRevision() const noexcept
    {
        return m_scene->materialPublication.revision;
    }

    bool HasPublishedMaterial(const Material& material) const noexcept;
    // Memory expansion phase C: material table slots are reused. A material the scene catalog evicts (warm cache) gives
    // its slot back: the slot gets a neutral record at once and joins the free list only after every frame recorded
    // before the retirement has completed on the GPU (the frame queue's fence, as texture ranges and descriptors), so no
    // frame still in flight reads the next occupant's record through an index it had for the old material. Each reuse
    // raises the slot's generation (Material::gpuGeneration). `dependencies`: the texture leases of every material that
    // stays (the retired one's textures are released once each frame slot that uploaded them has completed). At most
    // MaterialAdmissionLimit live slots; the table never grows past it. Engine thread, outside recording.
    bool RetireMaterialSlot(const Material& material, std::vector<Texture::Dependency> dependencies,
        std::string* errorMessage = nullptr);
    struct MaterialSlotStatistics
    {
        std::size_t tableSize = 0;
        std::size_t live = 0;
        std::size_t free = 0;
        std::size_t pending = 0;
        std::uint64_t retired = 0;
        std::uint64_t reused = 0;
    };
    MaterialSlotStatistics GetMaterialSlotStatistics() const noexcept;
    // Streaming phase 1 (p1-01): gives each catalog material that is not in the table a slot (retired ones first, else the table
    // grows by the batch) and publishes its record as it stands (a streamed level's materials start with fallback textures; their
    // textures stream in after). Wait: the table is at its limit and retired slots still wait for their frames. Nothing changes
    // unless it returns Ready. Engine thread, outside recording.
    MaterialSlotTable::PlanStatus AdmitStreamedMaterials(std::span<Material* const> materials, std::string& error);
    // Memory expansion phase C (warm cache eviction): whether renderer state that outlives a frame still names the mesh
    // (any of its levels) or the material (or its textures): ray tracing membership and registry, wind poses, displaced
    // ray tracing meshes and height pyramids. While true the scene catalog keeps the asset (and, for a registry entry,
    // asks for a compaction at the next residency candidate).
    bool IsMeshInUse(const Mesh& mesh);
    bool IsMaterialInUse(const Material& material) const;
    // The scene catalog freed this mesh: its opacity micromap entries retire.
    void NoteMeshEvicted(const Mesh& mesh);
    // Engine thread, pre-Render. Repeated calls advance one bounded admission.
    MaterialAdmissionResult AdvanceMaterialAdmission(ProjectMaterialPreparationService& preparation,
        std::shared_ptr<const ProjectMaterialPreparationService::Candidate> candidate,
        FileSceneAssetCatalog& catalog, const ProjectPaths& paths, const ProjectAssetRegistry& registry,
        FileSceneRuntime& runtime);
    MaterialAdmissionResult AdvanceArchiveMaterialAdmission(ProjectMaterialPreparationService& preparation,
        std::shared_ptr<const ProjectMaterialPreparationService::Candidate> candidate,
        FileSceneAssetCatalog& catalog, FileSceneRuntime& runtime);
    void CancelMaterialAdmission();
    static constexpr size_t MaterialAdmissionLimit = 4096;

    // Shared shader-visible CBV/SRV/UAV heap. Measured in B.1: 119 descriptors after renderer
    // initialization; Editor preview caches can hold up to ~137 more (64 texture thumbnails,
    // 9 mesh thumbnail jobs, 32 material images, 32 preview textures); each unique resident mesh
    // needs 2 and each texture 1. The previous 256 could be exhausted by the Editor alone.
    // W6 finalization: one fixed heap sized for Engine's documented maxima, never grown or replaced (so no in-flight GPU work
    // can see a heap change): 8,192 unique resident meshes x 2 (16,384), up to MaterialAdmissionLimit materials with their
    // textures, Editor previews, and per-membership tables (active, candidate, up to four retired) with room to spare.
    // 65,536 descriptors cost ~2 MiB (32-byte descriptors), far below D3D12's 1,000,000 shader-visible limit. Exhaustion
    // still fails each transaction gracefully and recovers (B.1).
    static constexpr unsigned int ResourceDescriptorCapacity = 65536;
    bool CanEditPendingMaterialBindings(const Scene& scene) const noexcept;
    // ECS phase 9 (9e-8): after a level unload, whether the BLAS registry's dead entries call for a compaction at the next candidate.
    bool EvaluateRayTracingRegistryCompaction(const Scene& scene)
    {
        return m_scene->rayTracingScene.EvaluateRegistryCompaction(scene);
    }
    struct SelectionPublicationIdentity
    {
        std::uint64_t rendererLifetime = 0;
        std::uint64_t bindingEpoch = 0;
    };
    SelectionPublicationIdentity GetSelectionPublicationIdentity(const Scene& scene) const noexcept;
    bool IsCommandRecordingActive() const noexcept
    {
        return m_activeRecordingGeneration != 0;
    }
    bool CopyMaterialTableSnapshot(std::uint64_t identity, std::vector<GPUMaterial>& records,
        std::string* errorMessage = nullptr) const;
    bool SubmitMaterialTableSnapshot(std::uint64_t identity, const std::vector<GPUMaterial>& records,
        std::string* errorMessage = nullptr);

    // Complete table + owning leases. Every referenced texture descriptor must be covered.
    bool SubmitMaterialTableRevision(std::uint64_t identity, const std::vector<GPUMaterial>& records,
        std::vector<Texture::Dependency> dependencies, std::string* errorMessage = nullptr,
        MaterialRevisionKind kind = MaterialRevisionKind::Edit);
    // Memory expansion phase E: a texture recreated from another's coarser mips, GPU to GPU on a frame list (the ticket follows
    // QueuePreparedTextureUpload's lifecycle: GetPreparedTextureUploadState, TakeCompletedPreparedTextureUpload, Cancel).
    bool QueueTextureMipCopy(PreparedTextureUpload::GpuMipCopy copy, std::uint64_t& ticket, std::string& error);
    // The newest mip feedback the GPU completed (MipFeedback::Capacity values, one per material table row) and its serial
    // (0: none yet). Valid until the next frame.
    const std::vector<std::uint32_t>& GetMipFeedback(std::uint64_t& serial) const noexcept
    {
        serial = m_mipFeedback.GetLatestSerial();
        return m_mipFeedback.GetLatest();
    }
    static constexpr unsigned int MipFeedbackDescriptor = 65535;          // MIP_FEEDBACK_DESCRIPTOR
    static constexpr std::uint64_t MipCopyBytesPerFrame = 128ull << 20;   // GPU-to-GPU mip copies per frame (at least one)
    // Main-thread requests; no material bindings change. Caller cancels rejected/unused tickets.
    bool QueuePreparedTextureUpload(const PreparedProjectTexture& prepared, std::uint64_t& ticket, std::string& error);
    // S0.8A: the same, sharing the caller's immutable prepared data instead of copying it.
    // Phase E: firstMip > 0 uploads only the levels from firstMip on (a mip-streaming grow).
    bool QueuePreparedTextureUpload(std::shared_ptr<const PreparedProjectTexture> prepared, std::uint64_t& ticket,
        std::string& error, unsigned int firstMip = 0);
    std::optional<PreparedTextureUpload::State> GetPreparedTextureUploadState(std::uint64_t ticket, std::string* error = nullptr) const;
    bool TakeCompletedPreparedTextureUpload(std::uint64_t ticket, Texture& destination);
    void CancelPreparedTextureUpload(std::uint64_t ticket);

    class FrameHitchProbe
    {
        public:
        FrameHitchProbe(
          Renderer& renderer,
          FrameHitchRegion region,
          bool measure = true);
        ~FrameHitchProbe();
        FrameHitchProbe(const FrameHitchProbe&) = delete;
        FrameHitchProbe& operator=(const FrameHitchProbe&) = delete;

        private:
        double* m_total = nullptr;

        CpuTiming::Clock::time_point m_start{};
    };

    void RecordFrameHitchRegion(
        FrameHitchRegion region,
        double milliseconds,
        std::uint64_t cameraRevision);
    // Shared nonblocking texture service. Owned by Renderer and available to all editor consumers.
    TextureThumbnailCache& GetTextureThumbnailCache() { return m_textureThumbnails; }

    void BeginFrameHitchDiagnostics(std::uint64_t engineFrameSerial);
    void RecordFrameHitchDiagnostics(
        CpuTiming::Clock::time_point frameStart,
        double frameMilliseconds,
        std::optional<FrameRenderResult> outcome);

    // Diagnostics only: whether ENGINE_FRAME_HITCH_LOGGING=1 enabled the report, and this frame's Editor phases for it.
    bool IsFrameHitchLoggingEnabled() const noexcept { return m_frameHitchDiagnostics.loggingEnabled; }
    void RecordEditorPhaseTiming(const EditorPhaseTiming::Frame& phases) noexcept
    {
        if constexpr (kEnableFrameHitchDiagnostics)
        {
            m_frameHitchDiagnostics.current.editorPhases = phases;
        }
    }

    void ResetCpuSubmissionCadence()
    {
        m_hasPreviousRenderExecute = false;
    }

    // Decal phase P0: the scene's decals for the next frame (FileSceneRuntime::CaptureSceneDecals). The change applies to the
    // resident set at once (cost follows the change); the frame uploads what changed and resolves the decals over the G-buffer.
    // Never resets history: the changed decals' bounds invalidate the radiance cache inside them only.
    void SetSceneDecals(DecalFrameInput& frame);

    // Matter MP0: the scene's particle volumes and emitters for the next frame (FileSceneRuntime::CaptureMatter). Nothing is
    // created or recorded while no frame has a volume; ENGINE_MATTER=0 ignores every call.
    void SetSceneMatter(MatterFrameInput&& input);
    // Matter MP3a: the last published Matter frame puts something into AIR (aerosols; MP3: folds, unfolds, coupling, heating), which
    // needs AIR's mist on.
    bool MatterUsesAirSources() const noexcept
    {
        return m_matter.UsesAirSources();
    }

    const MatterStatistics& GetMatterStatistics() const noexcept
    {
        return m_matter.GetStatistics();
    }

    // Matter MP5 (design 12.1, MD12): the impact audio frames read back since the last call, for the sounds (EngineMatterAudio.cpp).
    void TakeMatterAudioFrames(std::vector<MatterAudioFrame>& frames)
    {
        m_matter.TakeAudioFrames(frames);
    }

    // Matter MP6 (design 12.2, Save State): reads the live particles of these volumes back (MatterSystem::RequestSaveCapture);
    // TakeMatterSave hands them over a few frames later (false until then). QueueMatterRestore puts saved particles back.
    void RequestMatterSave(std::vector<std::uint64_t> keys)
    {
        m_matter.RequestSaveCapture(std::move(keys));
    }

    bool TakeMatterSave(std::vector<MatterSavedVolume>& volumes)
    {
        return m_matter.TakeSaveCapture(volumes);
    }

    void QueueMatterRestore(std::vector<MatterSavedVolume> volumes)
    {
        m_matter.QueueRestore(std::move(volumes));
    }

    // Matter MP4: the surface records (splats, canvas dabs) read back since the last call, for the accumulation store.
    void TakeMatterSurfaceRecords(std::vector<MatterSurfaceRecordGpu>& records)
    {
        m_matter.TakeSurfaceRecords(records);
    }

    const DecalScene& GetDecalScene() const
    {
        return m_decalScene;
    }

    // Decal phase P4: the accumulation volume's changes this frame (Accumulation::Store::TakeFrame); `store` provides the bricks
    // to copy. Cost follows the changes; like decals, never resets history.
    void SetSceneAccumulation(const Accumulation::FrameInput& frame, const Accumulation::Store& store);
    AccumulationVolume::Statistics GetAccumulationStatistics() const
    {
        return m_decalResolvePass.Accumulation().GetStatistics();
    }

    // Decal phase P4: the GPU spawn append queue (DecalSpawnQueue.h). A pass that appends runtime decals asks for the queue's
    // raw UAV index (the queue is created then; UINT32_MAX when it cannot be); Engine takes the read-back requests each frame.
    std::uint32_t GetDecalSpawnQueueIndex();
    void TakeDecalSpawnRequests(std::vector<GPUDecalSpawnRequest>& requests, std::uint32_t& overflowed)
    {
        m_decalSpawnQueue.Take(requests, overflowed);
    }

#if defined(ENGINE_HAS_VERIFICATION)
    // ECS phase 9 (final review): the packaged check that the ray-tracing record fix-up shader was cooked and its pipeline
    // builds (RayTracingSceneResources::EnsureRecordFixup, otherwise reached only by a copy-path candidate).
    bool PrepareRecordFixupForVerification()
    {
        return m_scene->rayTracingScene.PrepareRecordFixup(GetDevice());
    }
#endif

    private:
    friend class MeshResidencyPublication;
    friend class FileSceneRuntime;
#if defined(ENGINE_HAS_S0_RELEASE_DRIVER)
    // Local Release diagnostics drivers (Git-ignored, diagnostics builds only) run inside Engine::Frame.
    friend class Engine;
#endif
#if defined(ENGINE_HAS_VERIFICATION)
    friend class PresentationTransformVerification;
    // ECS phase 9 (9e soak): forces a BLAS registry compaction.
    friend class CompositeWorldEditorVerification;
    friend class ScenePhysicsDataVerification;
    friend class SceneHierarchyVerification;
    friend class DescriptorRecoveryVerification;
    friend class ThumbnailSchedulingVerification;
    friend class EditorSpeedVerification;
    friend class NormalMapVerification;
    friend class SceneSlotVerification;
    friend class AssetEditorTabsVerification;
    friend class EditorGridVerification;
    friend class VoxelOverlayVerification;
    friend class VoxelResidencyVerification;
    friend class VoxelQueryVerification;
    friend class VoxelQueryRig;
    friend class VoxelStreamingVerification;
    friend class AirFieldVerification;
    friend class AirMotorEditorVerification;
    friend class BackgroundTasksVerification;
    friend class ProjectBrowserVerification;
#endif
    friend class SceneMembershipPublication;
#if defined(ENGINE_HAS_VERIFICATION)
    friend class SceneDuplicationVerification;
    friend class SceneMembershipVerification;
    friend class CompositePlacementStress;
    friend class ResidencyBatchVerification;
    friend class RenderingVerification;
    friend class GamePlayGPUVerification;
    friend class AirPackagedParityVerification;
    friend class MemoryRegistryVerification;
    friend class PackagedVolumetricsVerification;
#endif
    friend class SceneMaterialBindingPublication;
#if defined(ENGINE_HAS_VERIFICATION)
    friend class SceneMaterialBindingVerification;
    friend class MaterialAdmissionVerification;
#endif
    friend class ArchiveSurfaceAdmission;
    MaterialAdmissionResult AdvanceMaterialAdmissionInternal(ProjectMaterialPreparationService&,
        std::shared_ptr<const ProjectMaterialPreparationService::Candidate>, FileSceneAssetCatalog&,
        const ProjectPaths*, const ProjectAssetRegistry*, FileSceneRuntime&);
#if defined(ENGINE_HAS_VERIFICATION)
    friend class ViewportMaterialDropVerification;
#endif
    static constexpr bool kEnableFrameHitchDiagnostics = true;
    static constexpr double kCpuHitchThresholdMilliseconds = 25.0;

    using HitchSampleWindow = RendererDiagnostics::HitchSampleWindow;

    // A fresh snapshot is opened by Engine before Frame(). Optional timings
    // distinguish an operation that did not run from a measured zero duration.
    using FrameHitchSnapshot = RendererDiagnostics::FrameHitchSnapshot;

    // CPU-only accumulation for helpers with multiple early returns.
    struct HitchTimingScope
    {
        explicit HitchTimingScope(double& accumulatedMilliseconds)
            : total(accumulatedMilliseconds), start(CpuTiming::Clock::now())
        {
        }

        ~HitchTimingScope()
        {
            total += CpuTiming::MillisecondsSince(start);
        }

        double& total;

        CpuTiming::Clock::time_point start;
    };

    using FrameHitchDiagnostics = RendererDiagnostics::FrameHitchDiagnostics;

    FrameHitchDiagnostics m_frameHitchDiagnostics{};
    void ReportFrameHitchDiagnostics(CpuTiming::Clock::time_point now) const;

    void InvalidateRecordingEligibility();
    bool BeginTrackedRecording(unsigned int frameSlot);
    bool EndTrackedRecording();
    bool AbortTrackedRecording();
    bool ResolvePreviewAfterGPUDrain();
    bool ExecuteTrackedRecording(unsigned int frameSlot);

    // Archive startup progress only; caller owns slot rotation, cancellation and polling.
    // Failure retains existing recording/submission ownership for checked teardown.
    void SubmitArchiveMaterialProgress(unsigned int frameSlot);

    // Associate a successfully executed recording, not GPU completion. The caller supplies
    // the captured fence and retains its own dependency-confirmation failure policy.
    bool ConfirmRecordedMaterialSubmission(
        unsigned int frameSlot,
        std::uint64_t recordingGeneration,
        std::uint64_t recordedRevision,
        std::uint64_t submissionFence);

    struct RecordingEligibilityScope
    {
        Renderer& renderer;

        explicit RecordingEligibilityScope(Renderer& owner) : renderer(owner)
        {
            renderer.InvalidateRecordingEligibility();
        }

        ~RecordingEligibilityScope()
        {
            renderer.InvalidateRecordingEligibility();
        }
    };

    std::uint64_t m_activeRecordingGeneration = 0;
    // Persists through Close; eligibility's active generation is cleared at End.
    std::uint64_t m_commandRecordingGeneration = 0;
    bool m_commandSubmissionAttempted = false;
    unsigned int m_activeRecordingSlot = UINT_MAX;

    // Pure value assembly only; upload and history mutation remain in RecordRenderFrame.
    // Pre-CAM.4 fly-camera matrices for frames without an explicit view.
    static RenderView DefaultFlyRenderView(const Camera& camera);
    // Identity of the last recorded view; a different identity on the next recording is a cut.
    std::optional<RenderViewIdentity> m_renderedViewIdentity;
    std::uint64_t m_cameraCutCount = 0;
    DirectionalLight m_recordedSun;
    std::uint32_t m_recordedAdditionalLightCount = 0;
    // Last recorded view and projection, reported through GetRecordedView/Projection.
    Matrix4 m_recordedView;
    Matrix4 m_recordedProjection;
    static CameraConstants BuildFrameCameraConstants(
        const Matrix4& currentView,
        const Matrix4& currentViewProjection,
        const Matrix4& previousView,
        const Matrix4& previousViewProjection,
        bool hasPreviousViewProjection);
    // Record against the acquired slot, between geometry drawing and EndGeometryPass.
    void RecordSceneSelectionMask(
        ID3D12GraphicsCommandList* commandList,
        const Scene& scene,
        const RendererOptions& options,
        D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress);
    // Upload failure is the only propagated AO error; pass-local skips remain local.
    bool RecordAmbientOcclusionPasses(
        ID3D12GraphicsCommandList* commandList,
        unsigned int frameSlot,
        const AOConstants& constants,
        const ShadowConstants& shadowConstants,
        unsigned int width,
        unsigned int height,
        bool traceRays = true);
    // M3.5: the frame's lighting, reused while the snapshot revision (non-zero), sun and settings are unchanged; `revision` is
    // set to the content's revision (0 when it must not be reused). Never modified once returned.
    // M3.5: whether a path-traced mode's estimated exhaustive light work for this frame is safely below the GPU timeout
    // (with hysteresis); otherwise `failure` says why and the frame renders Legacy. Logged once per change.
    bool IsPathTraceWorkloadSafe(std::uint32_t tableLights, const PathTraceReferenceSettings& settings,
        const SharcSettings& sharc, std::string& failure);

    public:
    // M4.2C: the path-tracing workload estimate, a pure function of its inputs (unit-tested without a renderer).
    // Far below the 2 s Windows GPU timeout; guarded above the first, released below the second (no flicker at the edge).
    static constexpr double PathTraceWorkloadGuardMilliseconds = 250.0;
    static constexpr double PathTraceWorkloadReleaseMilliseconds = 200.0;

    struct PathTraceWorkloadInputs
    {
        std::uint32_t tableLights = 0;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::uint32_t samplesPerFrame = 1;
        std::uint32_t maxPathDepth = 1;
        // The experimental sampled-NEE permutations are requested (otherwise the production model applies).
        bool estimatorAware = false;
        bool sampledRequested = false;
        bool trainingSampledRequested = false;
        std::uint32_t threshold = 64;
        std::uint32_t candidates = 8;
        std::uint32_t directionalLights = 0;
        // This table's sampling structures are built and were published, and RayQuery visibility is active.
        bool structuresReady = false;
        bool rayQueryActive = false;
        bool sharcEnabled = false;
        std::uint32_t trainingTile = 8;
        std::uint32_t trainingMaxDepth = 8;
    };

    // What an estimate priced. totalMilliseconds is what the guard compares; the exhaustive parts are what the frame would
    // cost if sampling turned out to be unavailable after all (the failed-publication fail-safe).
    struct PathTraceWorkloadModel
    {
        bool estimatorAware = false;
        bool sampledImage = false;
        bool sampledTraining = false;
        double imageMilliseconds = 0.0;
        double trainingMilliseconds = 0.0;
        double exhaustiveImageMilliseconds = 0.0;
        double exhaustiveTrainingMilliseconds = 0.0;
        double totalMilliseconds = 0.0;
        // The recording the estimate was made for (0: none).
        std::uint64_t recordingGeneration = 0;
    };

    static PathTraceWorkloadModel EstimatePathTraceWorkload(const PathTraceWorkloadInputs& inputs) noexcept;

    // M5.1: whether this frame's sampled light structures can be trusted by the guard (its structuresReady input). The
    // structures a frame samples are rebuilt or updated and published for exactly that frame's table, so sampling is
    // available unless publication fails; the last recorded publication is the evidence. It must have succeeded for a table
    // of the same light count (a changed count is a new table: its first frame is priced exhaustively, as before). The
    // lighting revision does not matter: revision-0 content is rebuilt every frame and published just the same. If
    // publication fails after all, the existing per-frame fail-safe drops the table lights rather than run exhaustively.
    static bool SampledLightStructuresTrusted(bool lastPublicationAvailable, std::uint32_t lastPublishedLightCount,
        std::uint32_t tableLights) noexcept
    {
        return lastPublicationAvailable && tableLights != 0 && lastPublishedLightCount == tableLights;
    }

    private:
    PathTraceWorkloadModel m_pathTraceWorkloadModel;
    bool m_pathTraceWorkloadGuarded = false;
    std::uint64_t m_pathTraceWorkloadGuardChanges = 0;
    double m_pathTraceWorkloadEstimateMilliseconds = 0.0;
    // atmosphere: the frame's physical sky (S2 sun coupling), or null. A cached frame lighting is reused while the sky's settings
    // are equal and the camera altitude stays within SunAltitudeTolerance of the one it was built for.
    std::shared_ptr<const FrameLighting> AcquireFrameLighting(const DirectionalLight& legacySun,
        const SceneLightingSnapshot* snapshot, const SceneLightingSettings& proceduralSettings, std::uint64_t& revision,
        const SunAtmosphere* atmosphere = nullptr);
    // Physical sky S2: the camera altitude change (m) that rebuilds a coupled frame lighting (the sun's transmittance changes by
    // about 0.1% over it at the ground).
    static constexpr double SunAltitudeTolerance = 10.0;
    // M4.1: builds (or reuses, for the same non-zero revision) the shared light-sampling structures of the frame's published
    // light table and records their publication; returns the frame's LightSamplingConstants address (0 when disabled).
    D3D12_GPU_VIRTUAL_ADDRESS RecordLightSampling(ID3D12GraphicsCommandList* commandList, const FrameLighting& lighting,
        std::uint64_t lightingRevision, bool regirFrame, bool restirPtFrame);
    bool m_lightSamplingEnabled = false;
    // M4.3.5: built every frame (ENGINE_LIGHT_SAMPLING=1, sampled NEE), not only on ReGIR frames.
    bool m_lightSamplingAlways = false;
    // M4.3.5: the frame's RTXDI local lights while ReGIR is requested (0 otherwise), for ReGIR's threshold.
    std::uint32_t m_frameReGIRLocalLights = 0;
    LightSamplingSettings m_lightSamplingSettings;
    D3D12_GPU_VIRTUAL_ADDRESS m_frameLightSamplingConstants = 0;
    // M4.3 ReGIR: the frame's scene light buffer SRV (for the presampling pass), the presampling pipeline and its slot
    // buffer (allocated on first use for the fixed settings, released at shutdown), and a frame counter for its seeds.
    std::uint32_t m_frameSceneLightBufferIndex = UINT_MAX;
    ComputePipeline m_regirPresamplePipeline;
    // Point-light noise fix #1: ReSTIR PT's exact cell-proposal build (ReGIRPresample.hlsl mainExact; one group per cell).
    ComputePipeline m_regirPresampleExactPipeline;
    bool m_regirPresampleAttempted = false;
    Buffer m_regirSlots;
    std::uint32_t m_regirFrame = 0;
    // Records this frame's ReGIR presampling when ReGIR can be used; returns the slot buffer's UAV index or UINT_MAX.
    // M5.6 O0: shared by ReSTIR DI (PrepareRtxdiFrame) and ReSTIR PT (RecordReSTIRPTFrame); the two never run in one frame,
    // so the one slot buffer serves whichever estimator is active.
    std::uint32_t PrepareReGIRFrame(ID3D12GraphicsCommandList* commandList, const FrameLighting& frameLighting,
        const float cameraPosition[3], bool restirPt = false, std::uint32_t windowCells = 0,
        std::uint32_t presampleFlags = 0, std::uint32_t slotsPerCell = 0);
    // M5.6 flashing fix: the slot buffer's slots per cell (fixed at its creation: the larger of ReSTIR DI's and ReSTIR
    // PT's setting then).
    std::uint32_t m_regirSlotCapacity = 0;
    // VRAM quick win M-03 (2026-12-02): no shader reads the ReGIR slots in production (ReGIRSlotsRead), so the slot buffer
    // holds only its header and every presample writes only the header.
    bool m_regirHeaderOnly = false;
    // The Editor slider's range: the buffer is created with room for this many slots per cell (32-cell window: about
    // 268 MB), so ReSTIR PT's slots can change at run time without reallocation.
    static constexpr std::uint32_t ReGIRMaximumSlotsPerCell = 1024;
    std::uint32_t m_restirPtUiRegirSlots = 512;
    // M5.6 O0.1: the slot buffer holds the larger of ReSTIR DI's window and this many cells per axis, so ReSTIR PT's own
    // window (ReSTIRPTSettings::regirWindow, at most this) shares it.
    static constexpr std::uint32_t ReGIRMaximumWindowCells = 32;
    // M5.6 O0: this frame's path-tracing camera position (PathTraceReferenceConstants), for ReSTIR PT's ReGIR window.
    float m_frameCameraPosition[3]{};
    // M5.6 O0: the Editor's "ReGIR light candidates" state last applied.
    bool m_restirPtUiRegir = true;
    // P-03: the Editor's "Path-traced glass: reflection floor" state last applied.
    bool m_restirPtUiGlassReflectionFloor = true;
    std::uint32_t m_restirPtUiRegirWindow = 16;
    bool m_restirPtUiRegirCone = true;
    bool m_restirPtUiRegirExact = true;
    bool m_restirPtUiRegirSpotTarget = true;
    bool m_restirPtUiRegirList = true;
    // The SHARC radiance cache's Editor switch (mirrors ReSTIRPTSettings::sharc).
    bool m_restirPtUiSharc = true;
    bool m_restirPtUiRegirDirect = true;
    // The descriptor index of the buffer published this frame (valid with m_lightSamplingReport.available).
    std::uint32_t m_frameLightSamplingBufferIndex = 0;
    // M4.2A: the mode word and buffer index the path tracer reads from SceneLightConstants.padding.
    void ApplySampledIndirectNee(const FrameLighting& lighting, SceneLightConstants& constants);
    SampledIndirectNeeSettings m_sampledNeeSettings;
    SampledIndirectNeeReport m_sampledNeeReport;
    bool m_sampledNeeFallbackLogged = false;
    LightSamplingReport m_lightSamplingReport;
    // Physical sky S2: the published sky's inputs SHARC last saw (its global discontinuity rule for sky edits).
    std::optional<SkyAtmosphere::BakeInputs> m_sharcSkyInputs;
    // Diagnostics (Release sky checks): false draws the physical sky's backgrounds from the equirect, as in S1-S2, instead of
    // the sky-view map.
    bool m_skyViewBackgroundForTesting = true;
    // Diagnostics (Release sky checks): false draws an HDRI sky's background and reflection cube from the sets (1024) instead of
    // the background slot.
    bool m_hdriBackgroundForTesting = true;
    // Diagnostics (Release sky checks, S5): false skips the camera-cloud composite (the double-cloud check).
    bool m_cloudCompositeForTesting = true;
    // S4, HDRI option A: the quality, the request and its preparation (the newest job; superseded jobs drain until their
    // worker finishes, so no frame waits on a load), the prepared HDRI the sets bake, and what the previous sky frame showed
    // (an HDRI identity, or empty for the physical sky) and with which background.
    SkyAtmosphere::ResourceSizes m_skyResourceSizes{1024, 256, 2048, 2};
    std::unique_ptr<SkyHdriJob> m_skyHdriJob;
    std::vector<std::unique_ptr<SkyHdriJob>> m_skyHdriDrainingJobs;
    std::shared_ptr<const SkyHdriTexels> m_skyHdri;
    bool m_skyHdriRequested = false;
    // Whether m_skyHdri is the newest request's HDRI (while a newer one prepares, the previous one keeps rendering but cannot resolve
    // the newer request).
    bool m_skyHdriCurrent = false;
    bool m_skyHdriSnapExposure = false;
    std::uint64_t m_skyHdriLatestTicket = 0;
    EnvironmentPreparationState m_skyHdriState = EnvironmentPreparationState::Unknown;
    std::string m_skyHdriError;
    std::optional<std::string> m_frameSkyIdentity;
    // The frame's background and reflection cube when the HDRI background slot serves them (null: the published set's).
    Texture* m_frameHdriBackground = nullptr;
    Texture* m_frameHdriReflectionCube = nullptr;
    // Frame start: adopts finished HDRI sky preparations and resolves the request once the sky publishes it.
    void UpdateSkyHdri();
    void ResolveSkyHdriPublication();
    // The frame's GGX reflection cube: the HDRI background slot's when it serves the frame, else ActiveEnvironment()'s.
    Texture& FrameReflectionCube() noexcept;
    // M3.5 ENGINE_DIAG_LIGHT_PUBLICATION_VERIFY (Debug): reused frame lightings checked and differences found.
    std::uint64_t m_frameLightingVerifications = 0;
    std::uint64_t m_frameLightingMismatches = 0;

    bool RecordRenderFrame(
        const Scene& scene,
        const RendererOptions& options);

    // Where a draw's geometry comes from: today always the published Mesh.
    enum class DrawGeometrySource
    {
        PublishedMesh
    };

    struct DrawGeometryBinding
    {
        DrawGeometrySource source = DrawGeometrySource::PublishedMesh;
        // Published geometry delegates view binding to Mesh::Bind, preserving
        // its exact views and non-indexed behavior without reconstructing them.
        const Mesh* publishedMesh = nullptr;

        size_t vertexCount = 0;
        size_t indexCount = 0;

        bool indexed = false;
    };

    // Output is unchanged on failure.
    bool TryResolveDrawGeometryBinding(
        const Mesh& mesh,
        DrawGeometryBinding& binding) const;
    void BindDrawGeometry(
        ID3D12GraphicsCommandList* commandList,
        const DrawGeometryBinding& binding) const;
    // Zero/null until successful initialization; unique across Renderer
    // instances and reinitialization. Scene remains caller-owned.
    enum class SceneInitializationCommands
    {
        None,
        BeginAttempted,
        Recording,
        Recorded,
        CloseAttempted,
        Closed,
        SubmissionAttempted,
        Submitted,
        Complete,
        Abandoned
    };

    struct SceneInitializationAttempt
    {
        // ECS phase 9 (9h-2): the candidate Scene's identity (was its address).
        SceneIdentity candidate = 0;
        SceneInitializationCommands commands = SceneInitializationCommands::None;

        std::uint64_t recordingGeneration = 0;

        bool failed = false;
        bool gpuCompletionProven = false;
    };


    // The command slot of the last membership candidate's submission.
    unsigned int m_candidateSlot = CommandContext::CandidateSlot;
    // ECS phase 9 (9h-3): the view settings of the Render call in progress (null outside Render).
    const SceneViewSettings* m_frameViewSettings = nullptr;

    CpuTiming::FrameSample m_cpuFrameTiming;

    CpuTiming::Clock::time_point m_previousRenderExecuteStart;

    bool m_hasPreviousRenderExecute = false;
    bool InitializeDevice();
    bool InitializeSwapChain(void* windowHandle);
    // M0c.5 Stage 5.1: everything the Project Browser does not use: scene passes, Editor overlays and AIR views, AIR,
    // mist, LUTs, material tables, Legacy passes, the bootstrap environment and the scene-extent targets.
    bool InitializeSceneRenderer(const HDRImageData* initialEnvironment, std::string environmentIdentity,
        std::span<const std::byte> packagedMaterialTables);

    enum class SceneRendererState
    {
        NotInitialized,
        Initialized,
        Failed
    };

    SceneRendererState m_sceneRendererState = SceneRendererState::NotInitialized;
    bool m_projectWorkflowStart = false;

    // M0c.5 Stage 5.3: the Legacy passes, created at the first Legacy frame of a project workflow start (otherwise eagerly).
    bool InitializeLegacyLighting();
    bool m_legacyLightingInitialized = false;
    bool m_legacyLightingFailed = false;

    // M0c.5 Stage 5.3: a project workflow start's AIR field, AIR views and mist pass (haze included), prepared when a frame first
    // requests any of them. The pipeline worker compiles their shaders into a private library (DXC only, plus throwaway pipelines that warm
    // the driver cache); the render thread adopts the shaders and creates the real objects between frames. Until Ready, frames
    // withhold those requests, and before the first lit frame they stay unlit (no partial lighting). Failure is final for the
    // session: AIR, mist and haze stay off, as an uninitialized field already behaves.
    enum class VolumetricState
    {
        NotRequested,
        Preparing,
        Ready,
        Failed
    };

    static bool RequestsVolumetrics(const RendererOptions& options) noexcept;
    bool PrepareVolumetrics();
    bool InitializeVolumetrics();
    VolumetricState m_volumetricState = VolumetricState::NotRequested;
    std::shared_ptr<ShaderLibrary> m_volumetricShaders;
    // M0c.5 Stage 5.5: the volumetric job's own worker, started by the first request (absent until then).
    std::unique_ptr<RayTracingPipelineWorker> m_volumetricWorker;
    // M0c.6: when a frame last requested enabled AIR (or the field held no storage); after ModeResourceGracePeriod without one the
    // storage is retired (RecordRenderFrame).
    std::chrono::steady_clock::time_point m_airLastRequested = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point m_airVectorsLastRequested = std::chrono::steady_clock::now();
    // AIR async compute: the switch, the statistics and the timestamps around each frame's AIR work (per frame slot: a start and an
    // end query, on the queue AIR used; the queues' frequencies may differ).
    bool m_airAsyncCompute = true;
    AirQueueStatistics m_airQueueStatistics;
    struct AirQueueTiming
    {
        Microsoft::WRL::ComPtr<ID3D12QueryHeap> heap;
        Microsoft::WRL::ComPtr<ID3D12Resource> readback;
        const UINT64* ticks = nullptr;
        bool attempted = false;
        double directTicksPerMillisecond = 0.0;
        double computeTicksPerMillisecond = 0.0;
        // Per queue, a GPU timestamp and the CPU QPC time it matches (GetClockCalibration, once), and QPC ticks per millisecond.
        UINT64 directCalibrationGpu = 0;
        UINT64 directCalibrationCpu = 0;
        UINT64 computeCalibrationGpu = 0;
        UINT64 computeCalibrationCpu = 0;
        double qpcTicksPerMillisecond = 0.0;
        bool pending[CommandContext::FrameCount]{};
        bool async[CommandContext::FrameCount]{};
        // Per slot: the direct list holds the AIR-point stamp (query 2), and once the frame ends the frame-end stamp (query 3).
        bool directPoint[CommandContext::FrameCount]{};
        // The span's direct pair resolves into a readback of its own: the compute queue may resolve AIR's pair at the same time, and
        // two queues writing one resource at once is a debug-layer error (#1047) even for disjoint ranges.
        Microsoft::WRL::ComPtr<ID3D12Resource> spanReadback;
        const UINT64* spanTicks = nullptr;
        bool spanPending[CommandContext::FrameCount]{};
    };
    AirQueueTiming m_airQueueTiming;
    // Records the frame's AIR work on the compute queue when nothing in the frame reads it, otherwise on `commandList` as before.
    void RecordAirWork(ID3D12GraphicsCommandList* commandList, const RendererOptions& options, unsigned int frameIndex);
    bool EnsureAirQueueTiming();
    // The frame-end direct-queue stamp of the AIR span, at the end of the frame's direct list (beside the profiler's TotalFrame end).
    void RecordAirFrameEnd(ID3D12GraphicsCommandList* commandList, unsigned int frameIndex);
    // Set by RecordAirWork when this frame's AIR work went to the compute queue and the frame reads it: RecordRenderFrame splits the
    // recording before the first reader (SplitForAirReaders).
    bool m_airSplitPending = false;
    // S-12 (optimization sweep t4-01): set when this frame split its recording after the TLAS update and the Light buffer upload
    // (CommandContext::SplitForAsyncComputeStart), so the lit mist's front end goes onto AIR's compute list. ENGINE_MIST_ASYNC_FRONT=0
    // keeps it on the frame list (A/B).
    bool m_mistFrontSplitThisFrame = false;
    static bool MistAsyncFrontEndAllowedByEnvironment();
    // Splits the frame recording at AIR's first reader and prepares the field for it on the second list, which it returns with the
    // frame's descriptor heap bound again and a viewport and scissor of `width` x `height`, the target the caller draws to next
    // (nullptr: the frame cannot continue). Without a pending split, returns `commandList` unchanged.
    ID3D12GraphicsCommandList* SplitForAirReaders(ID3D12GraphicsCommandList* commandList, unsigned int frameIndex, unsigned int width,
        unsigned int height);

public:
    std::uint64_t GetAirStorageRetirements() const noexcept
    {
        return m_scene->airStorageRetirements;
    }

private:
    std::chrono::steady_clock::time_point m_volumetricRequested;
    bool m_litFramePresented = false;
    bool m_volumetricHoldThisFrame = false;
    // Whether the latest frame requested AIR, its views, mist or haze. The startup request waits for volumetrics only while
    // they are still requested: after a switch to a scene without them, nothing would ever present it.
    bool m_volumetricsRequestedLastFrame = false;

    // SER S6B: chooses the path tracer's DXR library variant once, before any library is prepared
    // (SelectPathTraceLibraryVariant: ENGINE_PATH_TRACE_LIBRARIES and the device capabilities), and logs it.
    void SelectPathTraceLibraries();

    // UPSCALING.2A/2C: the render extent for a requested output extent. Native: the output extent itself. Diagnostic75
    // and Dlss75: each axis round(0.75 * output) (half up), at least 1. UPSCALING.3D presets: the NGX optimal extent;
    // presetSupported is false (and the extent 75%) when NGX reports none. RR.1C rayReconstruction: a preset's extent is
    // Ray Reconstruction's optimal one instead of Super Resolution's.
    SceneResolution ResolveSceneResolution(unsigned int outputWidth, unsigned int outputHeight, RenderScale scale,
        bool& presetSupported, bool rayReconstruction = false);

    // Private resize stages: called only after Resize() confirms the queue is idle.
    bool ResizeApplicationResources(
        unsigned int width,
        unsigned int height);
    bool ResizeSceneResources(const SceneResolution& resolution);

    // ECS phase 9 (9a): every per-slot read goes through the render slot view.
    // Levels of detail (MeshLevelSelection.cpp): each slot's level for this view, for raster and ray tracing alike.
    bool SelectMeshLevels(const Scene& scene, const RenderView& view, const RendererOptions& options);
    // Debug panel "Color levels of detail".
    void RecordMeshLevelColors(ID3D12GraphicsCommandList* commandList, const RenderSlotView& slots);
    // The mesh of the slot's chosen level.
    Mesh* GetDrawnMesh(const RenderSlotView& slots, std::size_t renderObjectIndex) const;
    struct SlotMeshLevel
    {
        // The full-detail mesh the choice belongs to.
        const Mesh* mesh = nullptr;
        // 0: full detail, n: the mesh's level n - 1.
        std::uint32_t level = 0;
        // How far the level has turned into the next coarser one (0 to 1).
        float blend = 0.0f;
        // Foliage wind: the wind pose drawn and traced in place of the level, or null.
        Mesh* pose = nullptr;
        // Optimization sweep t3-02: the slot's pixels per unit (PixelsPerUnit) and its mesh's metadata stamp when they were
        // computed. Valid while the view, the scene structure and the slot's presented transform have not changed since.
        bool pixelsValid = false;
        float pixels = 0.0f;
        std::uint64_t pixelsStamp = 0;
    };
    // t3-02: the view the cached pixels were computed under (PixelsPerUnit reads only these).
    struct MeshLevelView
    {
        Vector3 position{0.0f, 0.0f, 0.0f};
        float projection11 = 0.0f;
        float projection33 = 0.0f;
        float nearPlane = 0.0f;
        float outputHeight = 0.0f;
        bool operator==(const MeshLevelView& other) const noexcept
        {
            return std::memcmp(this, &other, sizeof(MeshLevelView)) == 0;
        }
    };
    // Selects and moves the wind poses within SelectMeshLevels (MeshLevelSelection.cpp).
    void RecordWindPoses();
    void ChooseWindPose(std::size_t slot, const Mesh& drawn, float pixelsPerUnit);
    void RefitWindPoses();
    bool m_meshLevelColors = false;
    bool m_triangleDensity = false;
    GeometryPipelineCounters<CommandContext::FrameCount> m_geometryCounters;

    // Threads (T13): false for a Thread Set cell wholly outside the view (Renderer.cpp).
    bool ThreadCellInView(const RenderSlotView& slots, std::size_t renderObjectIndex, const Matrix4& viewProjection) const;
    // Occlusion culling C1 (2026-11-30): the same test for every slot, also giving the slot's world-space bounds.
    struct SlotWorldBounds
    {
        float min[3] = {};
        float max[3] = {};
        bool valid = false;
    };
    bool SlotInView(const RenderSlotView& slots, std::size_t renderObjectIndex, const Matrix4& viewProjection,
        SlotWorldBounds& world) const;
    void Draw(
        ID3D12GraphicsCommandList* commandList,
        const RenderSlotView& slots,
        std::size_t renderObjectIndex,
        D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress);
    // depthPrepass: the Editor overlay depth prepass variant (UPSCALING.3C.4) instead of the selection mask pipeline.
    // depthOnly (with depthPrepass): the variant without a color target (packaged prepass, no mask target bound).
    void DrawSelectionMask(
        ID3D12GraphicsCommandList* commandList,
        const RenderSlotView& slots,
        std::size_t renderObjectIndex,
        D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress,
        bool depthPrepass = false,
        bool depthOnly = false);
    // Optimization sweep t1-05: the selected objects' mask draws, gathered and then recorded grouped by pipeline. Both
    // selection passes write a constant mask value against a read-only depth, so their order does not change the result; drawn
    // in selection order they switched pipelines at every masked submesh (DenseForest's trees: 8,192 selected objects cost
    // ~18 ms of driver time). Begin before the DrawSelectionMask calls, Flush after them.
    struct SelectionMaskDraw
    {
        unsigned int pipeline = 0;
        const Mesh* mesh = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS objectConstants = 0;
        UINT count = 0;
        UINT first = 0;
        UINT materialIndex = 0;
        bool indexed = false;
    };
    std::vector<SelectionMaskDraw> m_selectionMaskDraws;
    bool m_selectionMaskDeferred = false;
    void BeginSelectionMaskDraws();
    void FlushSelectionMaskDraws(ID3D12GraphicsCommandList* commandList, D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress);
    // Ray Tracing mode L2 (R-30): fits the sun's cascaded shadow maps for this frame and writes them into the shadow pass's
    // constants. False (constants untouched: the sun ray is traced) when ray-traced sun shadows are selected or the maps or
    // their pipelines are unavailable.
    bool PrepareSunShadowMaps(const Scene& scene, const RendererOptions& options, const RenderView& frameView,
        const Matrix4& view, const Matrix4& projection, const Vector3& directionToLight, ShadowConstants& constants);
    // The depth-only caster pipelines shared by the sun's cascades and the local atlas (built on first use).
    bool EnsureShadowCasterPipelines(const RenderSlotView& slots);
    // Ray Tracing mode L2c: plans and draws this frame's local Light shadow faces and publishes the atlas data. Returns the
    // data's descriptor index, or UINT32_MAX when no Light is shadowed this frame.
    std::uint32_t RecordLocalShadows(ID3D12GraphicsCommandList* commandList, const RenderSlotView& slots,
        const SceneLightTable& table, const Matrix4& cameraViewProjection, const Vector3& cameraPosition);
    // Draws every rendered slot in each cascade's view into its map (depth only), leaving the maps shader-readable.
    void RecordSunShadowMaps(ID3D12GraphicsCommandList* commandList, const RenderSlotView& slots);
    // One slot's shadow casters: opaque and masked submeshes, and forward materials whose shadow mode is Cutout.
    void DrawShadowCaster(ID3D12GraphicsCommandList* commandList, const RenderSlotView& slots, std::size_t renderObjectIndex,
        D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress);
    // A submesh's SelectionMaskPass variant (0: the base pipeline) and its material-table index.
    unsigned int SelectionMaskVariant(const RenderSlotView& slots, std::size_t renderObjectIndex, std::size_t submesh,
        unsigned int& materialIndex) const;
    // The overlay depth prepass's draws, culled against their own depth as the G-buffer's are (RecordGeometryDraws' modes).
    void RecordOverlayDepthDraws(ID3D12GraphicsCommandList* commandList, const RenderSlotView& slots,
        D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress, const Matrix4& viewProjection, bool depthOnly);
    void DrawMaterialRange(ID3D12GraphicsCommandList* commandList, const RenderSlotView& slots, std::size_t renderObjectIndex,
        Material& material, unsigned int firstIndex, unsigned int indexCount,
        D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress);
    // Occlusion culling C2 (2026-11-30): a G-buffer draw resolved on the CPU (DrawMaterialRange = prepare + issue).
    struct PreparedDraw
    {
        const Pipeline* pipeline = nullptr;
        bool mirrored = false;
        // Draw order class (GeometryDrawClass): opaque, then two-sided opaque, then masked, so discarding draws are
        // depth-tested against the opaque depth already written. All opaque scenes keep their order exactly.
        std::uint8_t drawClass = 0;
        D3D12_GPU_VIRTUAL_ADDRESS objectConstants = 0;
        // MaterialConstants (8), one unused constant (the retired displacement LOD descriptor; kept so the indirect
        // command layout is unchanged), the raster identity (2): root parameter 0.
        std::uint32_t rootConstants[GeometryCulling::MaterialRootConstants] = {};
        DrawGeometryBinding geometry{};
        unsigned int firstIndex = 0;
        unsigned int rangeCount = 0;
        // Mesh shaders: not null when the indirect draw uses them.
        const Pipeline* meshPipeline = nullptr;
        std::uint32_t clusterCount = 0;
    };
    struct PreparedSlot
    {
        std::uint32_t slot = 0;
        SlotWorldBounds world{};
    };
    bool PrepareMaterialRange(ID3D12GraphicsCommandList* commandList, const RenderSlotView& slots,
        std::size_t renderObjectIndex, Material& material, unsigned int firstIndex, unsigned int indexCount,
        PreparedDraw& prepared);
    void IssuePreparedDraw(ID3D12GraphicsCommandList* commandList, const PreparedDraw& prepared,
        D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress);
    // The G-buffer pass's draws: frustum culling, then GPU occlusion culling (GeometryCulling) per the culling mode.
    void RecordGeometryDraws(ID3D12GraphicsCommandList* commandList, const RenderSlotView& slots,
        const CameraConstants& cameraConstants, D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress);
    // P-03 phase 3: after RecordGeometryDraws, inside the geometry pass: copies the depth (the fog's, without the glass) and
    // draws the hybrid's opted-in glass (m_pathTracedGlassDraws) into the G-buffer.
    void RecordPathTracedGlassDraws(ID3D12GraphicsCommandList* commandList, D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress);
    void ReadGeometryCullingSettings();
    bool ValidateSceneMaterialSlots(const Scene& scene, const std::vector<Material*>& materials) const;
    void BeginGeometryPass(ID3D12GraphicsCommandList* commandList);
    void EndGeometryPass(ID3D12GraphicsCommandList* commandList, unsigned int frameIndex);
    // Decal phase P0: the decal resolve over the finished G-buffer (EndGeometryPass, before its first reader).
    // Decal phase P1: the frame's decal table uploads, before any reader (sets m_decalFrameIndex).
    void RecordDecalUploads(ID3D12GraphicsCommandList* commandList);
    void RecordDecalResolve(ID3D12GraphicsCommandList* commandList, unsigned int frameIndex);
    bool InitializeMaterials(const std::vector<Material*>& materials);
    bool InitializeRayTracingScene(const Scene& scene);
    // Asset editor stage 2: the body of InitializeSceneResources for the addressed slot (m_scene).
    bool InitializeSceneResourcesInSlot(const Scene& scene, const std::vector<Material*>& materials);
    // The checked, drained release of the Level slot (ReleaseSceneResources()).
    bool ReleaseLevelSceneResources();
    bool DiscoverEnvironments();
    bool PreprocessEnvironment(EnvironmentMap& environment);

    // S0.5 asynchronous environment preparation (RendererEnvironmentPreparation.cpp). m_environmentJob is the newest
    // request, the only one that may publish. Superseded jobs whose worker is still running drain in
    // m_environmentDrainingJobs (at most one: a newer request then waits in m_environmentQueuedSource, latest wins).
    // Retirements hold GPU-referenced owners until their fence completes (UINT64_MAX: until shutdown's drain).
    struct EnvironmentRetirement
    {
        std::uint64_t fence = 0;
        std::unique_ptr<EnvironmentPreparationJob> job;
        // A job's staging buffer, retired on its own once the copies reading it were submitted.
        Microsoft::WRL::ComPtr<ID3D12Resource> staging;
    };
    std::unique_ptr<EnvironmentPreparationJob> m_environmentJob;
    std::vector<std::unique_ptr<EnvironmentPreparationJob>> m_environmentDrainingJobs;
    std::optional<EnvironmentPreparationSource> m_environmentQueuedSource;
    std::uint64_t m_environmentQueuedTicket = 0;
    std::vector<EnvironmentRetirement> m_environmentRetirements;
    std::uint64_t m_environmentLatestTicket = 0;
    EnvironmentPreparationState m_environmentState = EnvironmentPreparationState::Unknown;
    std::string m_environmentError;
    // Environments published by RequestEnvironment (diagnostics and verification).
    std::uint64_t m_environmentPublications = 0;
    // Set by a publication whose request snaps exposure; consumed by that frame's exposure pass.
    bool m_exposureSnapAfterEnvironmentPublication = false;
    // Per-frame budgets: staging bytes copied and estimated precompute GPU microseconds (ENGINE_ENVIRONMENT_PREP_COPY_MIB
    // and ENGINE_ENVIRONMENT_PREP_GPU_US override them for measurement).
    std::uint64_t m_environmentCopyBudget = 0;
    std::uint64_t m_environmentWorkBudget = 0;
    void StartEnvironmentJob(EnvironmentPreparationSource source, std::uint64_t ticket);
    void SupersedeEnvironmentJob();
    void RetireEnvironmentJob(std::unique_ptr<EnvironmentPreparationJob> job);
    void CollectEnvironmentPreparation();
    bool BeginEnvironmentGpuStage(EnvironmentPreparationJob& job);
    void RecordEnvironmentPreparation(ID3D12GraphicsCommandList* commandList);
    void CommitEnvironmentPreparationSubmission(bool executed);
    void PublishPreparedEnvironment();
    void FailEnvironmentJob(const std::string& error);
    void ShutdownEnvironmentPreparation();

    struct QueuedGeometryUpload
    {
        std::uint64_t ticket = 0;
        DeferredBufferUploadBatch batch;
        std::uint64_t lifetime = 0;
        bool recordedUncommitted = false;
        bool uncertain = false;
        // Memory expansion phase C: recorded on the copy list (the frame list holds only the activations).
        bool copyQueue = false;
    };
    // Memory expansion phase C: a geometry batch whose copies were submitted to the copy queue. Once the copy fence completes,
    // a frame list transitions the destinations from COMMON (the copy queue's decay) to their final states; that frame's
    // submission makes the ticket Submitted.
    struct CopiedGeometryUpload
    {
        std::uint64_t ticket = 0;
        std::uint64_t copyFence = 0;
        std::size_t bytes = 0;
        std::vector<std::pair<ID3D12Resource*, D3D12_RESOURCE_STATES>> destinations;
        bool finishRecorded = false;
    };
    std::deque<CopiedGeometryUpload> m_copiedGeometryUploads;
    CopyUploadRing m_copyUploadRing;
    // Memory expansion phase E: texture mip streaming feedback (MipFeedback.h) at the bindless heap's last descriptor, and the
    // GPU bytes of mip copies recorded this frame (their own budget, MipCopyBytesPerFrame).
    MipFeedback m_mipFeedback;
    DecalSpawnQueue m_decalSpawnQueue;
    std::uint64_t m_mipCopyBytesThisFrame = 0;
    std::uint64_t m_uploadBytesPerFrame = 32ull << 20;
    std::uint64_t m_uploadBytesThisFrame = 0;
    std::uint64_t m_lastFrameUploadBytes = 0;
    std::uint64_t m_totalUploadBytes = 0;
    void InitializeCopyUploads();
    bool CopyUploadsEnabled() const noexcept
    {
        return m_commandContext.HasCopyQueue() && m_copyUploadRing.IsInitialized();
    }
    struct GeometryStagingRetirement
    {
        std::uint64_t fence = 0;
        size_t bytes = 0;
        Microsoft::WRL::ComPtr<ID3D12Resource> staging;
    };
    std::deque<QueuedGeometryUpload> m_geometryUploads;
    std::vector<GeometryStagingRetirement> m_geometryStagingRetirements;
    // Phase C: staging of copy-queue batches, retired behind the copy fence.
    std::vector<GeometryStagingRetirement> m_geometryCopyStagingRetirements;
    std::unordered_map<std::uint64_t, GeometryUploadState> m_geometryUploadStates;
    std::uint64_t m_geometryUploadTicket = 0;
    void RecordGeometryUploads(ID3D12GraphicsCommandList* commandList);
    void CommitGeometryUploadSubmission(bool executed);
    void CollectGeometryUploadRetirements();
    void ReleaseGeometryUploads() noexcept;
    // Makes freed BLAS ranges reusable once the frame queue has completed past them (BLASMemoryPool::Collect).
    void CollectBLASMemory();
    // The same for the texture heaps (TextureMemoryAllocator::Collect).
    void CollectTextureMemory();

    GraphicsDevice m_graphicsDevice;

    SwapChain m_swapChain;

    // FG.2: the frame-in-flight slot (GetFrameSlot). While the swap chain presents every frame, it is re-read from the swap
    // chain after each Present, Initialize and Resize, so it is exactly the back-buffer index the per-frame resources used
    // before; the Frame Generation present path, which presents twice per frame, advances it itself.
    unsigned int m_frameSlot = 0;

    void SyncFrameSlotToSwapChain() noexcept
    {
        m_frameSlot = m_swapChain.GetCurrentBackBufferIndex();
    }

    // FG.2: DLSS Frame Generation's present path (RendererPresentation.cpp). While active, every frame ends in one of the
    // presenter's composites and its thread presents it from a three-buffer swap chain on its own queue; the render thread
    // then never touches the swap chain. m_windowHandle recreates the swap chain when the path switches.
    FramePresenter m_framePresenter;
    bool m_frameGenerationPresentation = false;
    void* m_windowHandle = nullptr;
    bool m_framePresentationFailureLogged = false;
    // FG.2 diagnostics (ENGINE_FG_PRESENT_TEST): frames since the test started.
    std::uint64_t m_framePresentationTestFrames = 0;

    // Where a frame's final image goes, and the state it waits in between frames.
    struct PresentationTarget
    {
        ID3D12Resource* resource = nullptr;
        D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
        D3D12_RESOURCE_STATES idleState = D3D12_RESOURCE_STATE_PRESENT;
        // The presenter's composite; none for the swap chain's current back buffer.
        std::optional<unsigned int> composite;
        // FG.3: a second composite for the generated frame (a scene frame that runs DLSS Frame Generation), and whether this
        // recording rendered it (otherwise only the real frame is presented).
        std::optional<unsigned int> generatedComposite;
        ID3D12Resource* generatedResource = nullptr;
        D3D12_CPU_DESCRIPTOR_HANDLE generatedRtv{};
        bool hudlessRecorded = false;
        bool generatedRecorded = false;
    };

    // FG.3: DLSS Frame Generation (RendererPresentation.cpp). The saved toggle (Engine, every Editor frame), whether this
    // frame's evaluation ran, why not, and the generated viewport image and HUD-less copy (output extent, RGBA8).
    bool m_frameGenerationRequested = false;
    // Diagnostics only: replaces the request SetFrameGenerationRequested receives (timing harnesses switch it per scene).
    std::optional<bool> m_frameGenerationRequestForTesting;
    bool m_frameGenerationEvaluatedLastFrame = false;
    std::string m_frameGenerationInactiveReason;
    // The next evaluation resets Frame Generation's history (it was off, the path restarted, or the feature was recreated).
    bool m_frameGenerationResetPending = true;
    RenderTarget m_frameGenerationOutput;
    RenderTarget m_frameGenerationHudless;
    // HDR output only (DLSS-G clamps FP16 color): the real frame encoded as PQ for DLSS-G (its backbuffer), and the generated
    // PQ frame decoded back into a display image, which every reader of the generated frame uses. SDR creates neither.
    RenderTarget m_frameGenerationHdrEncoded;
    RenderTarget m_frameGenerationHdrDecoded;
    FrameGenerationHdrPass m_frameGenerationHdrPass;

    // DLSS-G's color format: HDR10 PQ (R10G10B10A2_UNORM) while HDR output runs, else the display image's format.
    DXGI_FORMAT GetFrameGenerationFormat() const noexcept
    {
        return m_hdrOutputActive ? FrameGenerationHdrPass::EncodedFormat : GetDisplayImageFormat();
    }

    // The generated frame as a display image: the decoded image while HDR output runs, the generated image itself in SDR.
    RenderTarget& GetGeneratedDisplayImage() noexcept
    {
        return m_hdrOutputActive ? m_frameGenerationHdrDecoded : m_frameGenerationOutput;
    }

    void ShutdownFrameGenerationImages()
    {
        m_frameGenerationOutput.Shutdown();
        m_frameGenerationHudless.Shutdown();
        m_frameGenerationHdrEncoded.Shutdown();
        m_frameGenerationHdrDecoded.Shutdown();
    }
    // The output extent the images were last created for, and whether that failed (not retried for the same extent).
    unsigned int m_frameGenerationImageAttemptWidth = 0;
    unsigned int m_frameGenerationImageAttemptHeight = 0;
    bool m_frameGenerationImagesFailed = false;

    // A new output extent, or images released while the extent stayed (Frame Generation switched off and on again).
    bool FrameGenerationImagesNeeded() const noexcept
    {
        const bool sameExtent = m_frameGenerationImageAttemptWidth == m_outputWidth &&
            m_frameGenerationImageAttemptHeight == m_outputHeight;

        if(!sameExtent)
        {
            return true;
        }

        return !m_frameGenerationImagesFailed && m_frameGenerationOutput.GetResource() == nullptr;
    }

    bool RecreateSwapChain(ID3D12CommandQueue* queue, unsigned int bufferCount);

    // F-08 HDR display output (RendererDisplay.cpp). While HDR runs, the display image (m_finalSceneColor, the Frame Generation
    // images) and the UI target are FP16 extended sRGB relative to UI white, and PresentEncode writes scRGB into the back buffer
    // or the present composite. In SDR none of this exists and every frame is drawn as before.
    DisplayInfo m_displayInfo;
    DisplayOutputRequest m_displayOutputRequest;
    DisplayOutputStatus m_displayOutputStatus;
    bool m_displayChangePending = true;
    bool m_hdrOutputActive = false;
    // The attempt that failed (swap chain or images), not retried until the request or the display changes.
    bool m_hdrOutputFailed = false;
    RenderTarget m_uiComposition;
    PresentEncodePass m_presentEncodePass;
    // CS10c follow-up: the Editor color controls' float swatches in HDR output (UiWideColor.h).
    UiSwatchPass m_uiSwatchPass;
    unsigned int m_displayChangeSerial = 0;
    bool SwitchDisplayOutput(bool hdr);
    // The UI target at the application extent (created on demand while HDR runs).
    bool EnsureUiComposition();
    // HDR: source (readable by the pixel shader) into target (RENDER_TARGET) as scRGB.
    void RecordPresentEncode(ID3D12GraphicsCommandList* commandList, RenderTarget& source, D3D12_CPU_DESCRIPTOR_HANDLE target,
        unsigned int width, unsigned int height);
    // HDR: the UI over a cleared UI target with draw(), then the UI target into target (RENDER_TARGET), as scRGB.
    void RecordUiThroughComposition(ID3D12GraphicsCommandList* commandList, D3D12_CPU_DESCRIPTOR_HANDLE target,
        const float clearColor[4], const std::function<void()>& draw);

    bool HasPresentationTarget() const;
    // withGeneratedFrame: a scene frame, which also takes a composite for its generated frame while Frame Generation runs.
    bool AcquirePresentationTarget(PresentationTarget& target, bool withGeneratedFrame = false);
    // Whether this frame should run DLSS Frame Generation: requested, available, and the present path on.
    bool IsFrameGenerationRunning() const;
    // Before the Editor overlays: the HUD-less copy of the final scene image (a Frame Generation frame only).
    void RecordFrameGenerationHudless(ID3D12GraphicsCommandList* commandList, PresentationTarget& target);
    // HDR output: source (a display image or the generated PQ image) through FrameGenerationHdrPass into target, left in
    // RENDER_TARGET; the source is left readable by the pixel shader.
    void RecordFrameGenerationHdrPass(ID3D12GraphicsCommandList* commandList, FrameGenerationHdrPass::Mode mode,
        RenderTarget& source, RenderTarget& target);
    // After the overlays: the generated viewport image into m_frameGenerationOutput. False: no generated frame (the
    // reason is in m_frameGenerationInactiveReason).
    bool RecordFrameGeneration(ID3D12GraphicsCommandList* commandList, unsigned int frameIndex, const RenderView& frameView,
        const Matrix4& previousViewProjection, const PresentationTarget& target);
    // After the real frame's UI: the same UI over the generated image, into the generated composite.
    void RecordGeneratedFrameUi(ID3D12GraphicsCommandList* commandList, const PresentationTarget& target,
        const D3D12_VIEWPORT& viewport, const D3D12_RECT& scissor, const float clearColor[4]);
    // Cooked-game port: a packaged frame's offscreen path (unlit mist or Frame Generation). Copies the finished scene image
    // into the target (left in RENDER_TARGET), and the generated image into its composite when this recording rendered
    // one. Both extents are the window's.
    void RecordPackagedPresentationCopy(ID3D12GraphicsCommandList* commandList, const PresentationTarget& target);
    // After the frame's recording was submitted: the swap chain presents it, or the present thread receives it.
    bool PresentTarget(const PresentationTarget& target);
    // PresentTarget for a scene frame, inside the CPU timing and NVIDIA Reflex present markers.
    bool CompletePresentation(const PresentationTarget& target);
    // Between frames: switches the present path to follow the Frame Generation request (FG.3) or the FG.2 diagnostics.
    void ApplyFramePresentationRequest();

    ReferenceRayCounts m_referenceRayCounts;
    CommandContext m_commandContext;

    GpuTimestampProfiler m_gpuTimestampProfiler;

    uint64_t m_gpuProfilerFrameSerial = 0;

    ResourceUploader m_resourceUploader;

    DescriptorHeap m_resourceDescriptorHeap;
    DescriptorHeap m_rtvDescriptorHeap;
    DescriptorHeap m_dsvDescriptorHeap;

    DeferredLightingPass m_deferredLightingPass;

    // The G-buffer pipelines of draws that cannot use their material's own pipeline, indexed by GeometryPipelineVariant
    // bits: parallax occlusion mapping (Triangle.hlsl PSMainParallax, which writes the relief's depth), masked (alpha
    // test) and two-sided (no culling, back faces shaded with their own frame). Variant 0 is unused: those draws bind
    // their material's own pipeline. An uninitialized parallax variant falls back to its flat-depth twin.
    enum GeometryPipelineVariant : unsigned int
    {
        GeometryVariantParallax = 1u,
        GeometryVariantMasked = 2u,
        GeometryVariantTwoSided = 4u,
        GeometryVariantCount = 8u
    };
    Pipeline m_geometryVariantPipelines[GeometryVariantCount];
    // The same with mesh shaders (TriangleMesh.hlsl), variant 0 included. An uninitialized one: vertex shader draws.
    Pipeline m_geometryMeshPipelines[GeometryVariantCount];
    void InitializeGeometryMeshPipelines();
    // Foliage wind: the same for wind poses (TriangleWind.hlsl: motion vectors from the pose's previous positions), variant 0
    // included, created on first use. An uninitialized one: the draw uses the ordinary pipeline.
    Pipeline m_geometryWindPipelines[GeometryVariantCount];
    bool m_geometryWindPipelinesTried[GeometryVariantCount] = {};
    Pipeline* SelectGeometryWindPipeline(unsigned int variant);
    // Editor view modes (ViewModes.cpp): the G-buffer draws kept for the redraw (RecordGeometryDraws fills it on frames that
    // use a view mode other than Lit), the redraw's pipelines ([mode][geometry variant]; modes as DisplacementPass numbers
    // them: depth prepass, Unlit, Wireframe, Shaded Wireframe) and its output-extent depth (created on first use, released
    // with the other output-extent targets).
    bool m_viewModeCapture = false;
    // Decal phase P4: this frame's Draw Mode for the decal resolve (Decals and Accumulation color the G-buffer there).
    EditorViewMode m_decalDrawMode = EditorViewMode::Lit;
    // The camera constants the vertex color pass draws with in EndGeometryPass (0: the frame has no primary material passes).
    D3D12_GPU_VIRTUAL_ADDRESS m_vertexColorPassCameraConstants = 0;
    std::vector<PreparedDraw> m_viewModeDraws;
    Pipeline m_viewModePipelines[4][GeometryVariantCount];
    bool m_viewModePipelinesTried[4] = {};
    DepthBuffer m_viewModeDepth;
    bool EnsureViewModePipelines(unsigned int mode);
    unsigned int ViewModeGeometryVariant(const Pipeline* pipeline) const;
    void RecordViewMode(ID3D12GraphicsCommandList* commandList, EditorViewMode viewMode, const CameraConstants& cameraConstants);
    static constexpr std::uint8_t GeometryDrawClassCount = 3;
    bool InitializeParallaxGeometryPipeline();
    bool InitializeGeometryVariantPipeline(unsigned int variant);

    // Forward transparency F0 (decision N2): the emissive pass. PrepareMaterialRange collects the frame's emissive G-buffer
    // draws; RecordEmissionPass draws them again after the G-buffer pass (Triangle.hlsl PSEmission) into m_emissionTarget
    // (R11G11B10, render resolution, created on the first frame with an emissive draw), and RecordEmissionComposite adds
    // the target into the lit HDR color (Legacy and Path Tracing; Reference's camera rays add emission at their hits).
    // Frames without emissive draws record neither.
    struct EmissionDraw
    {
        PreparedDraw prepared;
        bool twoSided = false;
    };
    std::vector<EmissionDraw> m_emissionDraws;
    // [0] back faces culled, [1] two-sided.
    Pipeline m_emissionPipelines[2];
    Pipeline m_emissionCompositePipeline;
    RenderTarget m_emissionTarget;
    // Phase P2: creates m_emissionTarget (with a UAV, for decal emission) at the scene size; false on failure.
    bool EnsureEmissionTarget();
    bool m_emissionPipelinesAttempted = false;
    // The target holds this frame's emission (RecordEmissionPass ran).
    bool m_emissionThisFrame = false;
    // GPU value per nit of emission this frame: Photometry::RenderScale of the scene's reference EV100, the scale every
    // light and the environment are stored at (set in RecordRenderFrame before the emissive pass and the path tracer).
    float m_emissionRenderScale = 0.0f;
    bool InitializeEmissionPipelines();
    bool RecordEmissionPass(ID3D12GraphicsCommandList* commandList, D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress);
    void RecordEmissionComposite(ID3D12GraphicsCommandList* commandList);
    // Area lights (AL2): raster-primary frames with Area Lights draw the visible panels in the emission composite (camera rays
    // against the panels, in front of the depth; EmissionComposite.hlsl). Frames without Area Lights record what they did.
    static constexpr std::uint32_t EmissionCompositeConstantCount = 23;
    bool EnsureEmissionCompositePipeline();
    bool m_areaLightCompositeThisFrame = false;
    Matrix4 m_areaLightCompositeInverseViewProjection = Matrix4::Identity();
    Vector3 m_areaLightCompositeCameraPosition{};

    // Layer maps: the G-buffer draws of materials with layer maps, drawn again after the G-buffer pass (Triangle.hlsl
    // PSLayerMapUV) into the UV target the raster primary's consumers read the maps at (RGBA16 UNORM, render resolution,
    // created on the first frame with such a draw). Raster-primary Path Tracing frames only; without such draws a frame
    // records nothing and every consumer gets no target.
    std::vector<EmissionDraw> m_layerMapDraws;
    // [0] back faces culled, [1] two-sided.
    Pipeline m_layerMapPipelines[2];
    RenderTarget m_layerMapTarget;
    bool m_layerMapPipelinesAttempted = false;
    // The target holds this frame's texture coordinates (RecordLayerMapPass ran).
    bool m_layerMapsThisFrame = false;
    // A redraw pass's pipelines (Triangle.hlsl's pixelEntryPoint) and recording: the layer map and vertex color passes.
    bool InitializeRedrawPipelines(const char* pixelEntryPoint, DXGI_FORMAT format, Pipeline (&pipelines)[2]);
    void RecordRedraws(ID3D12GraphicsCommandList* commandList, D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress,
        const std::vector<EmissionDraw>& draws, Pipeline (&pipelines)[2], RenderTarget& target,
        const std::array<float, 4>& clearColor);
    bool EnsureLayerMapTarget();
    bool RecordLayerMapPass(ID3D12GraphicsCommandList* commandList, D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress);
    // This frame's target for a pass's constants: its SRV index, or UINT_MAX.
    unsigned int LayerMapUVIndex() const;

    // Vertex colors: the G-buffer draws of materials that route one to their coat, fuzz or specular, drawn again after the
    // G-buffer pass (Triangle.hlsl PSVertexColor) into the target the raster primary's consumers read the color at (RGBA8,
    // render resolution), under the layer maps' conditions.
    std::vector<EmissionDraw> m_vertexColorDraws;
    // [0] back faces culled, [1] two-sided.
    Pipeline m_vertexColorPipelines[2];
    RenderTarget m_vertexColorTarget;
    bool m_vertexColorPipelinesAttempted = false;
    // This frame's target: its SRV index, or UINT_MAX.
    unsigned int m_vertexColorPrimaryThisFrame = UINT_MAX;
    unsigned int RecordVertexColorPass(ID3D12GraphicsCommandList* commandList,
        D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress);
    // The pipeline a draw of `material` binds: its own, or the variant its parallax, masked and two-sided state needs.
    Pipeline* SelectGeometryPipeline(const GPUMaterial& material, Pipeline* materialPipeline);

    // Forward transparency F1 (decisions D5-D8): the forward materials' draws. PrepareMaterialRange prepares each forward
    // submesh in the view as a G-buffer draw, keeps it here instead of drawing it, and RecordForwardTransparency draws the frame's
    // list back to front (render order first) into the fogged scene color, or RR's copy of its noisy color, after the fog.
    struct ForwardDraw
    {
        PreparedDraw prepared;
        // The world bounds' centre (the sort key's distance) and smallest extent (thick glass's assumed thickness).
        float centre[3] = {};
        float thickness = 0.0f;
        // Transparency perf: the world bounds (boundsValid false: unknown), for the screen rectangles a refracting draw reads.
        float boundsMin[3] = {};
        float boundsMax[3] = {};
        bool boundsValid = false;
        float distanceSquared = 0.0f;
        int renderOrder = 0;
        bool twoSided = false;
        // F2: the material's pass order is After upscaling (drawn at the output extent after DLSS on reconstructed frames).
        bool afterUpscaling = false;
        // F3: the material may read the scene color copy (transmissive, and frosted, or thick with screen refraction).
        bool refracts = false;
        // Thick transmissive glass without screen refraction: refracts only with ForwardRecording::thickRefraction.
        bool thickGlass = false;
        // Matter MP0: a particle volume's sprites (MatterSystem's active index), drawn in the light draws only; -1: a mesh draw.
        int matterVolume = -1;
        // Matter mp3c (Josh's card, "Split at glass depth"): an After upscaling particle volume on a frame with glass before upscaling.
        // It is drawn in both recordings of a reconstructed frame, split at the nearest glass (MatterSystem::GlassSide).
        bool matterGlassSplit = false;
    };
    std::vector<ForwardDraw> m_forwardDraws;
    // Matter MP0: the particle system (MatterSystem.h); its simulation follows AIR (RecordAirWork), its sprites are forward draws.
    MatterSystem m_matter;
    // Matter MP5 (design 10.7, MD9): the ember lights this frame's table reserves (0: none): the Level's frames whose Matter can glow.
    // The simulation (which selects them) and the light publication (which copies the selection a frame later) ask the same.
    std::uint32_t MatterEmberLightCount() const;
    // Matter MP5: this frame's ember block in the scene light table (first record, count; 0: none), and the record set copied into it
    // (null: the placeholders stay). RTXDI's light data is patched from the same set (PrepareRtxdiFrame).
    std::uint32_t m_frameMatterEmberFirst = 0;
    std::uint32_t m_frameMatterEmberLights = 0;
    ID3D12Resource* m_frameMatterEmberSource = nullptr;
    // After the frame's draws are collected: one forward draw per visible volume.
    void AppendMatterDraws();
    // Matter MP3b: on reconstructed frames (DLSS, Ray Reconstruction) the sprites are drawn after upscaling, at the output extent
    // (ENGINE_MATTER_AFTER_UPSCALING=0: before it, as through MP3a).
    bool m_matterAfterUpscaling = true;
    // Matter mp3c: the glass split's front-layer depth this frame (set by the Before upscaling recording that drew it; reset by
    // AppendMatterDraws). Without it a split volume draws whole after upscaling.
    MatterSystem::GlassSplit m_matterGlassDepth;
    // Matter MP3a: AIR applies Matter's source buffer this frame (RecordAirWork sets it before RecordMatterSimulation).
    bool m_matterSourcesThisFrame = false;
    // RecordAirWork: the simulation, on AIR's list (`computeQueue`) or the frame list.
    void RecordMatterSimulation(ID3D12GraphicsCommandList* list, const RendererOptions& options, unsigned int frameIndex,
        bool computeQueue);
    // The camera the forward draws are frustum-culled with (set by RecordGeometryDraws).
    Matrix4 m_forwardCullViewProjection;
    ForwardTransparencyPass m_forwardTransparencyPass;
    bool m_forwardTransparencyAttempted = false;
    // Diagnostics: ENGINE_FORWARD_TRANSPARENCY=0 leaves the forward draws out (the scene without its transparents, for A/B
    // timings and the fog check). Read with the culling settings.
    bool m_forwardTransparencyEnabled = true;
    // P-03: this recording path traces opted-in glass (GpuMaterialOpacityFlags::PathTraced): Reference with the project's
    // path-traced transparency compiled in. The forward layer then leaves those materials out.
    bool m_pathTracedGlassThisFrame = false;
    // P-03 phase 2: the hybrid (Path Tracing) traces opted-in glass, drawn into the G-buffer as its raster primary.
    bool m_pathTracedGlassHybridThisFrame = false;
    // P-03 phase 3: the hybrid's glass draws, held back by PrepareMaterialRange and drawn last (RecordPathTracedGlassDraws).
    std::vector<PreparedDraw> m_pathTracedGlassDraws;
    // Close-range displacement: this frame's displaced draws (DisplacementPass), and each one's prepared parallax draw for
    // when it cannot be displaced (DrawRequest::userIndex).
    std::vector<DisplacementPass::DrawRequest> m_displacementRequests;
    std::vector<PreparedDraw> m_displacementFallbacks;
    // Queues a G-buffer draw for displacement when its material asks for it and the object is near enough for geometry
    // to show; false leaves it to the ordinary (parallax) path.
    // Close-range displacement's pass, initialized on first use; false where it is unavailable.
    bool EnsureDisplacementPass();
    bool QueueDisplacedDraw(const RenderSlotView& slots, std::size_t renderObjectIndex, const Material& material,
        const PreparedDraw& prepared, const SlotWorldBounds& world, const CameraConstants& cameraConstants);
    // After RecordGeometryDraws, inside the geometry pass.
    void RecordDisplacementDraws(ID3D12GraphicsCommandList* commandList, const CameraConstants& cameraConstants,
        D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress);
    // The G-buffer depth before those draws, at the render extent: what the fog composites read on frames with glass drawn
    // (m_pathTracedGlassFogDepthThisFrame), so glass pixels are fogged up to the surface behind them, as on Reference frames.
    // Created on the first such frame, released with every scene resize.
    DepthBuffer m_pathTracedGlassFogDepth;
    bool m_pathTracedGlassFogDepthThisFrame = false;
    // P-03: the path-traced transparency the masked set (UpdateMaskedMaterials) was built for.
    bool m_maskedMaterialsPathTracedGlass = false;
    // Frames that drew transparents (diagnostics), and their draws.
    std::uint64_t m_forwardTransparencyFrames = 0;
    std::uint32_t m_forwardDrawsLastFrame = 0;
    // F2: which of the frame's forward draws one recording draws.
    enum class ForwardDrawSet
    {
        // Every draw (frames that do not reconstruct: the After upscaling order has nothing to follow).
        All,
        // The draws before reconstruction, and the After upscaling ones after it, at the output extent.
        BeforeUpscaling,
        AfterUpscaling
    };
    // One recording of the forward list: the color it draws into against `depth`, and what F2 adds after the light draws.
    struct ForwardRecording
    {
        RenderTarget* color = nullptr;
        DepthBuffer* depth = nullptr;
        ForwardDrawSet set = ForwardDrawSet::All;
        // RR transparency layer (option a): the opacity target the layer-opacity draws accumulate into (cleared first).
        RenderTarget* layerOpacity = nullptr;
        // The front-layer motion target (RG16F, holding the opaque motion): the layer-opacity draws' second target with
        // layerOpacity, else (Super Resolution frames) the motion draws' target.
        RenderTarget* frontMotion = nullptr;
        // The largest extent the pass's tile lists must cover (the output extent).
        std::uint32_t tileCapacity[2] = {};
        // F3: draw the front-layer depth first (the constants carry Mirror or DiffuseRay), and copy the color for refraction (the
        // constants carry Refraction; cleared when no draw of the set refracts or the copy is unavailable).
        bool frontDepth = false;
        bool refraction = false;
        // Every thick glass refracts (Debug "Glass refraction: all thick glass").
        bool thickRefraction = false;
        // Glass noise (option a): refraction reads the smoothed background (CSForwardRefractionHistory; needs the frame's G-buffer
        // motion at the recording's extent and an RGBA16F color, else the raw copy).
        bool smoothedRefraction = false;
        // Glass noise: the front layer's diffuse irradiance is a per-pixel running mean (needs the constants' DiffuseRay flag).
        bool smoothedDiffuse = false;
        // Glass cost (Josh 2026-12-06): the scene color copies a recording may take (1 by default, 4 with Debug "up to 4 copies").
        std::uint32_t sceneColorCopyLimit = 1;
        // Matter MP2: the motion draws are the particles' only (a Ray Reconstruction frame's front-layer motion; glass writes none).
        bool matterMotionOnly = false;
        // Matter mp3c: draw the front-layer depth for the glass split (a split particle volume in this Before upscaling recording).
        bool matterFrontDepth = false;
    };
    // Draws the frame's forward list (the recording's set) into its color against its depth; false when nothing was drawn.
    bool RecordForwardTransparency(ID3D12GraphicsCommandList* commandList, const ForwardRecording& recording,
        const ForwardTransparencyConstants& constants, D3D12_GPU_VIRTUAL_ADDRESS cameraConstantsAddress);
    // Whether the frame's list has a draw of `set`.
    bool HasForwardDraws(ForwardDrawSet set) const;
    // F3: the scene color chain behind refracting glass (m_forwardSceneColor).
    bool EnsureForwardSceneColor(std::uint32_t width, std::uint32_t height);
    void ReleaseForwardSceneColor();
    // Glass noise (option a): the smoothed background's history (two RGBA16F colors with the frame count in alpha, two RGBA16F
    // statistics: view depth, fast luminance, luminance moments) and the composed color at `width` x `height`. False when it cannot exist at that size this frame.
    bool EnsureForwardRefractionHistory(std::uint32_t width, std::uint32_t height);
    // Glass noise: the glass diffuse history (two RGBA16F colors, two RGBA32F positions with the frame written) at `width` x `height`.
    bool EnsureForwardDiffuseHistory(std::uint32_t width, std::uint32_t height);

    ToneMapPass m_toneMapPass;
    EditorColliderPass m_editorColliderPass;
    EditorGridPass m_editorGridPass;
    EditorMeshLevelPass m_editorMeshLevelPass;
    EditorVoxelPass m_editorVoxelPass;
    EditorAirPass m_editorAirPass;
    EditorMistPass m_editorMistPass;
    // Diagnostics: vectors drawn by the last frame.
    std::uint32_t m_lastAirVectorCount = 0;
    std::uint32_t m_lastAirTemperatureCount = 0;
    std::uint32_t m_lastAirDivergenceCount = 0;
    // Diagnostics: cells examined by the last frame's air-cell view.
    std::uint32_t m_lastAirCellCount = 0;
    // Diagnostics: sub-cells examined by the last frame's fluid-pieces view.
    std::uint32_t m_lastAirSubcellCount = 0;
    // PSR.2 Stage 2 development prototype (PathTraceReferenceSettings::primarySurfaceReplacementInPlace).
    PsrInPlaceReplacePass m_psrInPlaceReplacePass;

    // Decal phase P0: the resident decals, their pass (created with the first decal), the decal material table and its textures,
    // the frame's camera for the resolve, and the changed decals' bounds the radiance cache forgets.
    DecalScene m_decalScene;
    DecalResolvePass m_decalResolvePass;
    bool m_decalResolveAttempted = false;
    std::vector<GPUDecalMaterial> m_decalMaterials;
    std::vector<std::uint32_t> m_decalDirtyMaterialRows;
    // p5-emissive-lights: emissive decals sampled as lights on Path Tracing frames (DecalLights.h), the decal material table's
    // version (moves with every change), and ENGINE_DECAL_LIGHTS=0 (bounce light only).
    DecalLightSelection m_decalLights;
    std::uint64_t m_decalMaterialsVersion = 0;
    bool m_decalLightsEnabled = true;
    std::vector<Texture*> m_decalPendingTextures;
    std::vector<std::array<float, 4>> m_decalPendingRegions;
    DecalResolvePass::FrameCamera m_decalFrameCamera;
    bool m_decalFrameCameraValid = false;
    // This frame's share of the pending bounds (RecordDecalResolve takes them; the radiance cache's invalidation reads them).
    std::vector<std::array<float, 4>> m_decalFrameRegions;
    // This frame's decal tables, uploaded (RecordDecalUploads), and their frame element's descriptor (0xFFFFFFFF: none).
    bool m_decalTablesReady = false;
    std::uint32_t m_decalFrameIndex = 0xFFFFFFFFu;
    // Phase P2: the SurfaceExtras target's SRV this frame (0xFFFFFFFF: none; the PT primary and the Ray Tracing composite
    // read the decal specular weight from it), and whether the resolve wrote decal emission into m_emissionTarget (cleared
    // there first, so the emissive pass draws over it without clearing).
    std::uint32_t m_decalExtrasIndex = 0xFFFFFFFFu;
    bool m_decalEmissionWritten = false;
    struct RetiredPsrTransformBuffer
    {
        Buffer buffer;
        std::uint64_t fence = 0;
    };
    // Copies this frame's PSR transforms into m_scene->psrTransformBuffer (`incremental`: only m_scene->psrTransformsDirty may differ from the
    // previous frame's array). Returns the buffer's address, 0 on failure.
    D3D12_GPU_VIRTUAL_ADDRESS UploadPsrTransforms(ID3D12GraphicsCommandList* commandList, bool incremental);
    std::shared_ptr<PsrPipelinePreparation> m_psrPreparedAuxiliary;
    // PS.5C: a packaged game's cooked shader bootstrap, shared with the PSR auxiliary job (null in the Editor).
    std::shared_ptr<const std::vector<std::byte>> m_packagedShaderPayload;
    PsrStatus m_psrStatus;
    bool m_psrAuxiliaryReady = false;
    bool m_psrAuxiliaryFailed = false;
    std::uint32_t m_psrActiveChain = 0;
    ShaderLibraryPreparation PreparePsrAuxiliary();

    // Whether the last recorded frame ran the in-place replacement pass (diagnostics).
    bool m_psrInPlaceReplacedLastFrame = false;
    // Multibounce PSR: this frame's effective chain length (1, or 2 for two-bounce PSR), decided with its lighting.
    std::uint32_t m_psrChainThisFrame = 1;
    // Development verification only: when set (with the pass's diagnostic pipeline initialized), the replacement pass
    // runs its diagnostic variant and writes per-pixel hit records here. Null in normal rendering.
    Buffer* m_psrDiagnosticHits = nullptr;
    bool RecordPsrInPlaceReplacement(ID3D12GraphicsCommandList* commandList, const Scene& scene, const Matrix4& view,
        const Matrix4& renderProjection, const Vector3& cameraPosition, const CameraConstants& cameraConstants);
    // PSR.2 Stage 3A: whether this frame lights replaced pixels (decided before the geometry pass, so replacement runs
    // without a diagnostic view only when it does), and the PSR.2 lighting pair's bindings, set by
    // RecordPsrInPlaceReplacement on such a frame (0 otherwise).
#ifndef NDEBUG
    // Verification only: withholds the combined PSR + SHARC path, as a failed preparation does.
#endif
    D3D12_GPU_VIRTUAL_ADDRESS m_psrGBufferTransformsAddress = 0;
    // Guide-only PSR: RR's PSR constants (PsrDenoiseConstants) on such a frame, 0 otherwise.
    D3D12_GPU_VIRTUAL_ADDRESS m_psrDenoiseConstantsAddress = 0;
    // Whether the last path-traced frame recorded the PSR.2 lighting pair.
    // M5.5 guide-only PSR for ReSTIR PT (configuration B): requested and prepared this frame (eligibility marking in the
    // geometry pass, replacement after lighting and the previous G-buffer copy), and whether it replaced the G-buffer for
    // RR's guides this frame. B's lighting estimator never reads the replaced G-buffer.
    bool m_psrGuideOnlyThisFrame = false;
    // Optimization A5: the Editor's last applied spatial pair count (RecordReSTIRPTFrame applies changes only).
    // Optimization B1a: the Editor's last applied decorrelation mode (true: stagnancy).
    // Optimization B1b: the Editor's last applied firefly replacement setting.
    // Residual boiling §5d option 2: the Editor's last applied direct-light reservoir setting.
    // Wall boiling: the Editor's last applied light-traced bounce setting.
    bool m_psrGuideOnlyLastFrame = false;

    BRDFIntegrationPass m_brdfIntegrationPass;

    GGXAverageAlbedoPass m_ggxAverageAlbedoPass;

    // M0c.1: the passes only Legacy lighting records (LegacyLightingResources.h).
    LegacyLightingResources m_legacyLighting;
    // Ray Tracing mode L2: whether this frame's (and the last frame's) sun shadows come from the cascaded shadow maps, and
    // this frame's cascades.
    bool m_sunShadowMapsThisFrame = false;
    bool m_sunShadowMapsLastFrame = false;
    DirectionalShadowMaps::Frame m_sunShadowFrame{};
    // L2c: this frame's local shadow data (UINT32_MAX: none), the planned faces and the slot count the cache was built for.
    std::uint32_t m_localShadowDataIndex = UINT32_MAX;
    // This frame's probe volume of Ray Tracing (GIProbeVolume), for the haze light cache; UINT32_MAX: none.
    std::uint32_t m_probeDataIndexThisFrame = UINT32_MAX;
    std::vector<LocalShadowAtlas::FaceDraw> m_localShadowDraws;
    std::size_t m_localShadowSlotCount = 0;
    // Brings the Legacy passes to the render extent when a resize skipped them or they retired; before a Legacy recording
    // reads them.
    bool EnsureLegacyLightingExtent();

    // M0c.2 / M0c.3: the residency policy shared by the Legacy and Path Tracing resource owners (ModeResourceResidency.h).
    // An inactive mode keeps its resources this long after the last frame that used them before they may retire; NRD
    // retention groups, AIR's storage and AIR's vector views follow the same rule. Retiring returns their textures and
    // buffers to Engine-owned heaps (TextureMemoryAllocator.h) rather than freeing GPU-used memory, which can hang the next
    // first traversals of new acceleration structures on the RTX 4080 with driver 621.01
    // (Documentation/Rendering/FgTiming_ManyLight_Switch_Hangs.md). An NRD instance still frees NRI's small zero and
    // constant buffers.
    static constexpr std::chrono::seconds ModeResourceGracePeriod{5};

    enum class ModeResourceDecision
    {
        Keep,
        // Due, but the last use has not completed on the GPU; retried by a later recording, never waited for.
        Deferred,
        Retire,
        RetireUnderPressure
    };

    // Whether an inactive mode's resources may retire now: never while a transition is pending or after an unconfirmed
    // submission; otherwise once the grace period ended (or earlier under DXGI memory pressure, or when the caller's own
    // rule makes them due) and the last use completed.
    ModeResourceDecision EvaluateModeResourceRetirement(ModeResourceResidency& residency, bool transitionPending,
        bool dueRegardless = false);
    // At the start of a recording's resource decisions: a use the previous recording never committed makes the residency's
    // last fence unknown.
    static void BeginModeResourceRecording(ModeResourceResidency& residency) noexcept;
    // This recording uses the mode's resources (they are resident): the grace period restarts.
    static void MarkModeResourceUsed(ModeResourceResidency& residency) noexcept;
    // After a confirmed submission: a mode used by the recording was last used at that submission's fence.
    void CommitModeResourceSubmission(ModeResourceResidency& residency);
    // Memory expansion phase B: whether the budget service (MemoryBudget.h) reports pressure, for early retirement.
    bool IsModeResourceMemoryUnderPressure();
    // Once per frame: hands the testing override to the budget service and lets it sample when due.
    void UpdateMemoryBudget();
    bool m_modeResourceUnderPressure = false;
    // Testing only: a headroom fraction the budget service uses instead of the measured one (negative measures).
    double m_modeResourceHeadroomOverrideForTesting = -1.0;

    // Retires the inactive Legacy textures (M0c.2). Called on recordings that do not render Legacy.
    void UpdateLegacyLightingRetention();

    // M0c.3 Phase A: residency of Path Tracing's exclusive resources, shared by Reference, Raster Primary and ReSTIR DI:
    // the reference pass's render-extent textures and buffers, the temporal history, the spatial intermediates, the RTXDI
    // reservoirs and the previous-frame G-buffer copy. Their pass objects stay Renderer members; this record owns their
    // lifecycle.
    ModeResourceResidency m_pathTracingResidency;
    // M0c.4 Stage 4.1/4.2: the presented and pending configurations.
    ConfigurationPreparation m_configurationPreparation;
    // The preparation sets found ready for request generation m_preparedStepsGeneration (bits of PrepareConfiguration).
    std::uint32_t m_preparedSteps = 0;
    std::uint64_t m_preparedStepsGeneration = 0;
#ifndef NDEBUG
    // Verification only (M0c.4): a pending path-traced configuration stays Preparing (a slow compile) or fails to prepare.
    bool m_configurationPreparationHoldForTesting = false;
    bool m_configurationPreparationFailureForTesting = false;
    // M0c.4 diagnostics: frames whose PSR replacement records were validated, and the findings (ValidatePsrFrameRecords).
    std::uint64_t m_psrRecordCheckFrames = 0;
    std::uint64_t m_psrRecordFindings = 0;
    void ValidatePsrFrameRecords();
    bool IsValidMaterialTableDescriptor(Texture& table) const;
#endif
    // M0c.4 diagnostics: a named DRED marker in the frame recording (Debug, ENGINE_DIAG_DRED_MARKERS only; no-op otherwise).
    void MarkDredStage(ID3D12GraphicsCommandList* commandList, const wchar_t* stage) const;
    // One non-blocking preparation step for the pending identity: the same preparation functions, with the same
    // arguments, that the gates evaluate in the frame that switches to it, so that frame passes every gate.
    PreparationStep PrepareConfiguration(const ConfigurationIdentity& identity, std::string& detail);
    float EstimatePreparationProgress(const ConfigurationIdentity& identity) const;
    // Stage 4.4: releases the Legacy textures Initialize created when no recording ever used them and the starting
    // configuration does not render Legacy (they are created again by the first Legacy frame, as after retirement).
    void ReleaseUnusedLegacyTextures();
    void RecordPreparationScreen(ID3D12GraphicsCommandList* commandList, D3D12_CPU_DESCRIPTOR_HANDLE output, unsigned int width,
        unsigned int height, std::optional<float> progressShown) const;
    // Stage 4.3/4.5: set by unlit frames, so the first lit one snaps the auto exposure instead of adapting from black.
    bool m_exposureSnapAfterUnlitFrames = false;
    // ns-look: the last frame's exposure snapped without (or with another view's) clouds: snap once more when they are there.
    bool m_exposureSnapForClouds = false;
    // Whether the last recorded frame lit anything (GetRenderedConfiguration).
    bool m_litLastFrame = true;
    // Stage 4.3: armed by SelectPresentedConfiguration while the first request prepares, consumed by the next recording.
    bool m_lightingSuppressedForNextFrame = false;
    const RenderingConfiguration& Presented();
    // Whether the pending configuration (if any) needs these resources, so retirement keeps them for its switch.
    bool IsPendingConfigurationMode(bool pathTraced) const;
    // The group as its NrdRetentionGroup value (that enum is declared further down this class).
    bool IsPendingConfigurationNrdGroup(int group) const;
    // M0c.4 Stage 4.0: one set of DXR requirements observed through the const paths (libraries first; pipelines once every
    // library is accepted, as PrepareDxrLibraries orders them).
    DependencyReadiness ObserveDxrRequirements(const std::vector<PathTraceLibraryRequirement>& libraries,
        const std::vector<PathTraceReferencePass::PipelineRequirement>& pipelines) const;
    // Retires the inactive Path Tracing resources. Called on recordings that do not render a path-traced mode.
    void UpdatePathTracingRetention();
    // Releases them (the caller has established that no submitted or recorded work references them).
    void ReleasePathTracingResources();
    // Recreates the reference pass's textures at the render extent after a retirement, before a path-traced recording uses
    // them; the lazily created resources follow on first use as after a resize. False fails the recording closed.
    bool EnsurePathTracingResident();
    // Testing only: the next recreation fails as an allocation failure would.
    bool m_pathTracingRecreationFailureForTesting = false;

    // Ray Tracing's (Legacy's) REBLUR instance on the reflections. NRD.2: created on the first frame that denoises with it,
    // released on the first path-traced frame (the only modes that never use it). (R-25 removed the GI instance.)
    NrdDenoiser m_nrdReflectionDenoiser;
    // A creation failure is not retried until the next resize or renderer restart.
    bool m_hybridNrdCreationFailed = false;

    // Creates both hybrid instances at the scene extent when missing. Creation only; the SDK waits for the GPU while
    // building its pipelines.
    bool EnsureHybridNrdDenoisers();
    // Ray Tracing GI (L4 noise): REBLUR_DIFFUSE on the half-resolution raw GI rays; created on first use, released with
    // the reflection instance. false when it cannot be created (the GI keeps its temporal + spatial filter).
    bool EnsureRayTracingGIDenoiser();
    void ReleaseRayTracingGIDenoiser();
    NrdDenoiser m_nrdGIDenoiser;
    bool m_nrdGICreationFailed = false;
    bool m_nrdGIExecutedLastFrame = false;
    // Waits for the GPU, then releases both hybrid instances when they exist. Their next use starts new history.
    void ReleaseHybridNrdDenoisers();

    // RTXPT.1 reference path tracer. Created lazily on the first frame that requests it, so Legacy
    // frames and packaged runtimes never allocate it; resized with the scene; released at shutdown.
    PathTraceReferencePass m_pathTraceReferencePass;
    // RTXPT D.2B temporal reconstruction of the extracted signals (diagnostics only, created on first use).
    PathTraceTemporalPass m_pathTraceTemporalPass;
    // RTXPT D.3B spatial filtering of the temporal outputs (diagnostics only, created on first use; no textures).
    PathTraceSpatialPass m_pathTraceSpatialPass;
    PathTraceReferenceStatus m_pathTraceStatus;

    // RTXPT.2 R4 previous-frame G-buffer, PT modes only (D4). Allocated on the first frame that renders
    // either PT mode, kept across mode switches and Legacy frames, resized with the scene and released at
    // shutdown, both after the existing WaitForGPU. A failed allocation is non-fatal and is not retried
    // until the next scene resize.
    PreviousGBufferHistory m_previousGBufferHistory;
    bool m_previousGBufferHistoryFailed = false;
    void EnsurePreviousGBufferHistory();

    // Each PT frame records a copy of its final G-buffer into the slot that is not being read. The copy
    // becomes the read slot only after the frame's command list was submitted; a frame that fails before
    // that, or a later Render failure, invalidates instead. The single queue orders the next frame's
    // overwrite of a slot after every earlier frame's reads of it.
    unsigned int m_previousGBufferReadSlot = 0;
    bool m_previousGBufferValid = false;
    PreviousGBufferCamera m_previousGBufferCameras[PreviousGBufferHistory::SlotCount];
    std::optional<PathTracePrimary> m_previousGBufferPrimary;

    struct PendingPreviousGBufferCopy
    {
        unsigned int slot = 0;
        PreviousGBufferCamera camera;
    };

    std::optional<PendingPreviousGBufferCopy> m_pendingPreviousGBufferCopy;
    std::uint64_t m_previousGBufferCopiesRecorded = 0;
    std::uint64_t m_previousGBufferCopiesSubmitted = 0;
    // Whether this recording's PT consumers could read history (after its own invalidations). Evidence only.
    bool m_previousGBufferAvailableThisFrame = false;
    void InvalidatePreviousGBufferHistory();
    void RecordPreviousGBufferCopy(ID3D12GraphicsCommandList* commandList, const PreviousGBufferCamera& camera);
    void CommitPreviousGBufferCopy();

    // RTXPT.3 R3.3 ReSTIR DI resources, raster-primary ReSTIR DI variant only. Same lifetime as the R4 history:
    // allocated lazily by that variant's first frame (EnsureRtxdiResources), resized with the scene and
    // released at shutdown after the existing WaitForGPU; a failed allocation is not retried until the next
    // scene resize. Reservoir history is invalidated at the same boundaries as the R4 history and is
    // committed only after a successful submission. No frame uses it yet.
    RtxdiResources m_rtxdiResources;
    bool m_rtxdiResourcesFailed = false;
    void EnsureRtxdiResources();

    // M5.1 ReSTIR PT Enhanced (configuration B; Editor-only, experimental). The pass is created on the mode's first request
    // (EnsureReSTIRPT: pipelines, light tiles, counters) and released at shutdown; its reservoirs follow the render extent
    // and are released with the path-tracing textures. m_restirPtSettings are the published defaults, overridden only by
    // the ENGINE_RESTIR_PT_* diagnostics (Initialize) and the M5.1 harnesses. m_restirPtFrameLastFrame: the last recorded
    // path-traced frame ran configuration B.
    ReSTIRPTPass m_restirPtPass;
    ReSTIRPTSettings m_restirPtSettings;
    PathTraceModeAvailability m_restirPtAvailability;
    std::uint32_t m_restirPtFrame = 0;
    bool m_restirPtFrameLastFrame = false;
    // M5.3: whether the last configuration B recording ran spatial reuse.
    bool m_restirPtSpatialLastFrame = false;
    // M5.6 O0: whether the last ReSTIR PT frame drew its table-light candidates from the shared ReGIR slots.
    bool m_restirPtReGIRLastFrame = false;
    bool m_restirPtFrameThisFrame = false;
    // ReSTIR GI for the hybrid (step 2): this recording and the last committed one ran the GI reuse passes.
    bool m_hybridGiReuseThisFrame = false;
    bool m_hybridGiReuseLastFrame = false;
    bool EnsureReSTIRPT();
    // ReSTIR PT's pipelines are prepared on a pipeline worker of their own (ReSTIRPTPass::PreparePipelines), started once the
    // Editor presents a path-traced configuration or by a request for ReSTIR PT Enhanced, and adopted by EnsureReSTIRPT
    // before the switch, so neither the switch nor ReSTIR PT's first frame creates a pipeline on the render thread (the
    // driver needs seconds for them). The prepared set belongs to the job until the job is taken (Prepared).
    enum class ReSTIRPTPipelinePreparation
    {
        NotSubmitted,
        Preparing,
        // The job is taken: m_restirPtPreparedPipelines holds its set (or its failure) until EnsureReSTIRPT adopts it.
        Prepared,
        // No worker could take the job: EnsureReSTIRPT creates the pipelines itself, blocking.
        Synchronous
    };

    static constexpr const char* ReSTIRPTPipelineJobKey = "ReSTIR PT pipelines";
    // Non-blocking: submits the job, takes it once complete. Ready when EnsureReSTIRPT will not wait for a worker.
    ShaderLibraryPreparation PrepareReSTIRPTPipelines();
    bool SubmitReSTIRPTPipelines();
    void TakeReSTIRPTPipelines();
    // Only while no job uses the set (it was taken, or the worker was joined).
    void ReleasePreparedReSTIRPTPipelines();
    ReSTIRPTPipelinePreparation m_restirPtPipelinePreparation = ReSTIRPTPipelinePreparation::NotSubmitted;
    std::shared_ptr<ReSTIRPTPreparedPipelines> m_restirPtPreparedPipelines;
    // Material tiers: the kernels of every tier but the base (the OpenPBR layered lobes, POM B2's relief shadow, or
    // both; ReSTIRPTMaterialTier) are prepared on the same worker only once a published material needs that tier, and
    // adopted when ready (UpdateReSTIRPTTierPipelines, every ReSTIR PT frame). Until then such materials render through
    // the richest adopted tier the needed one contains. A failed set is not retried. Indexed by tier; entry 0 is unused.
    static constexpr const char* ReSTIRPTTierPipelineJobKeys[ReSTIRPTMaterialTierCount] = {"",
        "ReSTIR PT layered pipelines", "ReSTIR PT relief pipelines", "ReSTIR PT layered relief pipelines"};
    struct ReSTIRPTTierPreparation
    {
        std::shared_ptr<ReSTIRPTPreparedPipelines> prepared;
        bool preparing = false;
        bool failed = false;
        std::chrono::steady_clock::time_point requested{};
    };
    void UpdateReSTIRPTTierPipelines();
    // Layered prep (F1): submits the set of the tier the published material table needs when it is neither adopted,
    // preparing nor failed, dropping a contained smaller tier's set that has not started. Called from every ReSTIR PT
    // recording and every frame a ReSTIR PT configuration is requested (SelectPresentedConfiguration), also before the pass
    // exists, so the tier prepares beside the base set and the configuration's DXR pipelines; adopted once the pass exists.
    void RequestReSTIRPTTierPipelines();
    // Layered prep (F5): the published table's tier joined with the scene's hint (SetSceneMaterialTierHint).
    ReSTIRPTMaterialTier NeededReSTIRPTMaterialTier() const;
    // Layered prep (F5): the configuration gate's step (PrepareConfiguration): takes and requests the needed tier's set and
    // is Ready once it is adopted, or failed (then the request is presented without it, as before), or not needed, or once
    // the request has waited ReSTIRPTTierGateLimit since the base set was ready (ENGINE_TIER_GATE_SECONDS overrides it, 0
    // never waits): after a shader change the tier compiles from scratch, and the request is then presented without it
    // (logged) and the tier is adopted when ready, as on demand.
    ShaderLibraryPreparation PrepareReSTIRPTMaterialTier();
    static constexpr std::chrono::seconds ReSTIRPTTierGateLimit{10};
    // The request generation the gate's wait belongs to, when it began, and whether its limit was logged.
    std::uint64_t m_restirPtTierGateGeneration = 0;
    std::chrono::steady_clock::time_point m_restirPtTierGateStart{};
    bool m_restirPtTierGateExpired = false;
    // Layered prep (F2): whether a material tier's set or a kernel group is preparing on the ReSTIR PT worker (the
    // speculative ReSTIR DI warm-up waits meanwhile).
    bool IsReSTIRPTMaterialWorkPreparing() const;
    bool SubmitReSTIRPTTierPipelines(ReSTIRPTMaterialTier tier);
    // Takes the tier's finished preparation from the worker and adopts it.
    void TakeReSTIRPTTierPipelines(ReSTIRPTMaterialTier tier);
    // Only while no job uses the set (it was taken, or the worker was joined).
    void ReleasePreparedReSTIRPTTierPipelines(ReSTIRPTMaterialTier tier);
    std::array<ReSTIRPTTierPreparation, ReSTIRPTMaterialTierCount> m_restirPtTierPreparations;
    // Startup work (4.2): the test-only and off-by-default kernel groups (ReSTIRPTKernelGroup) the Editor prepares on first
    // use, on the same worker, while frames render with the production kernels (ReSTIRPTPass::RestrictToAdoptedKernels):
    // one job for the base tier's groups and one per tier for its temporal kernels. A failed group is not retried.
    static constexpr const char* ReSTIRPTKernelGroupJobKeys[ReSTIRPTMaterialTierCount] = {"ReSTIR PT kernel groups",
        "ReSTIR PT layered temporal kernels", "ReSTIR PT relief temporal kernels", "ReSTIR PT layered relief temporal kernels"};
    struct ReSTIRPTKernelGroupPreparation
    {
        std::shared_ptr<ReSTIRPTPreparedPipelines> prepared;
        bool preparing = false;
        std::uint32_t failedGroups = 0;
        std::chrono::steady_clock::time_point requested{};
    };
    // Takes finished group jobs and submits the groups the current settings need that are neither adopted nor failed.
    void UpdateReSTIRPTKernelGroups();
    bool SubmitReSTIRPTKernelGroups(ReSTIRPTMaterialTier tier, std::uint32_t groups);
    std::array<ReSTIRPTKernelGroupPreparation, ReSTIRPTMaterialTierCount> m_restirPtKernelGroupPreparations;
    std::unique_ptr<RayTracingPipelineWorker> m_restirPtPipelineWorker;
    // Layered prep (F1): the ReSTIR PT worker's threads (each job spreads its kernels over creation threads of its own).
    static constexpr unsigned int ReSTIRPTPipelineWorkerThreads = 2;
    std::chrono::steady_clock::time_point m_restirPtPipelinesRequested{};
    bool m_restirPtSamplingFailureLogged = false;
    // M5.1-4 (M5.2 prerequisite): this frame's per-instance transforms (by TLAS InstanceID = render-object index) and the
    // original reconnection criteria's minimum distance (2% of the smallest dimension of the scene's world bounds), from
    // the scene's render objects. Only on configuration B frames.
    void PrepareReSTIRPTTransforms(const Scene& scene);
    // ECS phase 6 (6d render extract): the table is kept between consecutive path-traced frames and only the slots in the
    // scene's change sets (this frame's and the previous frame's: an object that moved then has a new previous transform now)
    // are recomputed, with each slot's world bounds; anything else (another scene or structure, a skipped frame, a size change,
    // ENGINE_ECS_EXTRACTION=0) recomputes the whole table as before. Debug: the ECS check compares it with a whole recompute.
    struct ReSTIRPTTransformExtract
    {
        // ECS phase 9 (9h-2): the Scene identity (was its address).
        SceneIdentity scene = 0;
        std::uint64_t structureRevision = 0;
        // ECS phase 7: the DXR membership the table was built under. A mesh residency publication changes a slot's mesh (its
        // bounds) without a structure or transform change; it adopts a new membership.
        const void* membership = nullptr;
        // Optimization sweep t2-08 (T-17): the scene's binding sequence the table was built at. A new membership keeps the
        // table when the binding journal lists every slot written since (a residency publication's mesh change is one).
        std::uint64_t bindingSequence = 0;
        std::uint64_t frameSerial = 0;
        bool valid = false;
        std::vector<std::size_t> previousChanges;
        // Per slot: world bounds of a mesh with valid bounds (low above high when none).
        std::vector<std::array<float, 6>> bounds;
        // Diagnostics: frames that kept the table, and Debug compare mismatches.
        std::uint64_t keptFrames = 0;
        std::uint64_t mismatches = 0;
        // t2-08: kept frames whose membership changed (the binding journal answered).
        std::uint64_t journalFrames = 0;
    };
    // ECS phase 9 (9b-2): regional invalidation for ray-traced geometry changes (hide, reveal, delete, residency arrival).
    // The TLAS geometry identity the ReSTIR PT history and SHARC last saw; the counter the history signature hashes in place
    // of the TLAS identity (it advances only for a change no region covers); this frame's regions (world spheres, from the
    // changed slots' bounds before and after; neighbours share one when there are many), and the per-slot change bits the
    // temporal pass reads (t3). The frame serial says which frame they belong to.
    std::uint64_t m_restirPtGeometryCommitted = 0;
    std::uint64_t m_restirPtUncoveredGeometry = 0;
    // Whether this frame's change (m_restirPtGeometryFrame) lists every changed object.
    bool m_restirPtGeometryCovered = false;
    // ResetSceneHistory calls (Level streaming must cause none).
    std::uint64_t m_sceneHistoryResets = 0;
    std::vector<std::array<float, 4>> m_restirPtGeometryRegions;
    std::vector<std::uint32_t> m_restirPtGeometryChangedBits;
    std::uint64_t m_restirPtGeometryFrame = UINT64_MAX;
    // Cost measurement only (harness): run the bit test every frame with every bit clear.
    bool m_restirPtGeometryBitsProbe = false;
    void FinishReSTIRPTGeometryChanges(bool covered, const std::vector<std::uint32_t>& slots,
        const std::vector<std::array<float, 6>>& before);
    float m_restirPtReconnectionMinDistance = 0.0f;
    void RecordReSTIRPTFrame(ID3D12GraphicsCommandList* commandList, unsigned int frameIndex,
        D3D12_GPU_VIRTUAL_ADDRESS constantsAddress, D3D12_GPU_VIRTUAL_ADDRESS sceneLightConstantsAddress,
        const FrameLighting& frameLighting, const PathTraceReferenceSettings& settings, std::uint32_t frameSamples,
        const Matrix4& view, const Matrix4& projection, bool extract, bool rawExtraction);
    // M5.2: the signature the B frame's reservoirs are computed against (temporal history reuse requires a match). Lights
    // enter by structure (count, stable IDs, types) and the lighting epoch, not by value: a moved or changed light keeps
    // history (its samples are re-evaluated with the current light at shift time).


    // RTXPT.1A.2 bundled GGX single-scatter complement tables, required by the path tracer only. Loaded and
    // published once during Initialize; immutable afterwards; released in Shutdown after the final drain.
    MaterialTableResources m_materialTables;
    std::string m_materialTableUnavailableReason;
    void LoadMaterialTables(std::span<const std::byte> packagedMaterialTables);
    // Set by ResetSceneHistory (scene activation, material revision, HDRI, camera cut, generation).
    bool m_pathTraceResetPending = true;
    bool m_pathTraceRenderedLastFrame = false;

    // Everything the converged image depends on. Any difference restarts accumulation.
    struct PathTraceAccumulationKey
    {
        // Switching between the reference and raster-primary modes restarts accumulation.
        PathTracePrimary primary = PathTracePrimary::Camera;
        Matrix4 view;
        Matrix4 projection;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        PathTraceReferenceSettings settings;
        DirectionalLight sun;
        SceneLightTable lights{};
        D3D12_GPU_VIRTUAL_ADDRESS topLevelAddress = 0;
        std::uint64_t topLevelRecording = 0;
        std::uint64_t materialRevision = 0;
        std::uint64_t sceneResourceLifetime = 0;
        unsigned int environmentTextureIndex = UINT_MAX;
        unsigned int environmentConditionalCDFIndex = UINT_MAX;
        float environmentTotalWeight = 0.0f;
        // Physical sky S1: the published sky's generation (0 while the S0.5 environment lights the frame). The sky's sets keep
        // their descriptor indices for the session, so the indices alone would not see a re-bake.
        std::uint64_t skyGeneration = 0;
    };

    std::optional<PathTraceAccumulationKey> m_pathTraceAccumulationKey;

    // SHARC.4B: the radiance-affecting inputs of a path-traced frame. The accumulation key with its camera-only
    // terms neutralized (view, projection, size, samples per frame, maximum accumulated samples), plus what the key
    // lacks: ray-tracing membership and per-object material bindings, the library variant and the cache's identity.
    struct SceneLightingInputs
    {
        PathTraceAccumulationKey key;
        std::uint64_t materialBindingEpoch = 0;
        PathTraceLibraryVariant libraryVariant = PathTraceLibraryVariant::SM66;
        RadianceCacheConfigurationIdentity cache;
    };

    static SceneLightingInputs MakeSceneLightingInputs(const PathTraceAccumulationKey& key,
        std::uint64_t materialBindingEpoch, PathTraceLibraryVariant libraryVariant,
        const RadianceCacheConfigurationIdentity& cache);
    static bool SameSceneLightingInputs(const SceneLightingInputs& left, const SceneLightingInputs& right);
    // Latches the frame's epoch from its key. Called once per path-traced recording, in RecordPathTraceReference,
    // after the frame's material table, TLAS update and environment are recorded.
    void LatchSceneLighting(const PathTraceAccumulationKey& key);
    SceneLightingEpoch m_sceneLightingEpoch;
    std::optional<SceneLightingInputs> m_sceneLightingInputs;
    // SHARC.4E: applies the frame's SharcSettings; estimator-changing settings restart accumulation. m_sharcStatus is read from the frame slot's readback.
    void ApplySharcSettings(const SharcSettings& requested, bool rasterPrimary);
    // SHARC.4E.1: sets the denoiser's stage flags when the effective denoiser (RendererOptions::pathTraceDenoiserMode, the
    // raster-primary modes only) changes, so diagnostics that drive the flags directly are left alone while it is
    // unchanged. R-45: Ray Reconstruction keeps the Engine stage flags (frames it does not evaluate present through them).
    void ApplyPathTraceDenoiser(PathTraceDenoiserMode requested, bool rasterPrimary);
    bool m_pathTraceDenoiserOption = false;
    // NRD.2: the mode this frame denoises with (Off outside the raster-primary modes).
    PathTraceDenoiserMode m_pathTraceDenoiserMode = PathTraceDenoiserMode::Off;

    // UPSCALING.2B camera jitter (RendererOptions::pathTraceCameraJitter). Applies only to raster-primary path-traced
    // frames. The phase advances once per jittered recording and wraps; switching the option, a scene resize and
    // ResetSceneHistory return it to 0. Switching the option also discards every path-tracing history.
    void ApplyCameraJitter(bool requested);
    // This recording's jitter (0, 0 and inactive unless jitter applies) for a sequence of phaseCount phases; advances
    // the phase. A different phaseCount than the previous jittered frame's restarts the sequence at phase 0.
    CameraJitterStatus NextCameraJitter(bool applies, std::uint32_t phaseCount);
    std::uint32_t m_cameraJitterPhaseCount = CameraJitterPhaseCount;
    bool m_cameraJitterOption = false;
    std::uint32_t m_cameraJitterPhase = 0;
    CameraJitterStatus m_cameraJitterStatus;
    // Diagnostics only: this offset (render pixels) on every jittered frame in place of the sequence.
    std::optional<std::array<float, 2>> m_cameraJitterForTesting;
    // AIR.4F F4.4.1: the last recorded frame's mist request (none: no mist requested), for checking what the Engine passed.
    std::optional<AirMistRenderRequest> m_lastAirMistRequestForTesting;

    void UpdateSharcStatus(unsigned int frameSlot);

    // NVIDIA SHARC Checkpoint A (Documentation/Rendering/NVIDIA_SHARC_Integration_A.md): the cache, its allocation state
    // and its validity rules.
    struct NvidiaSharcSemantics
    {
        std::uint64_t sceneResourceLifetime = 0;
        unsigned int environmentTextureIndex = UINT_MAX;
        unsigned int environmentConditionalCDFIndex = UINT_MAX;
        std::uint32_t maxPathDepth = 0;
        std::uint32_t russianRouletteDepth = 0;
        PathTraceRadianceCacheImplementation implementation = PathTraceRadianceCacheImplementation::Nvidia;

        bool operator==(const NvidiaSharcSemantics&) const = default;
    };

    bool NvidiaSharcSelected() const noexcept
    {
        return m_sharcSettings.enabled;
    }

    // Why NVIDIA SHARC cannot run here (capabilities, deployed headers), checked once; empty when it can.
    const std::string& NvidiaSharcCapabilityFailure();
    // Whether the ReSTIR PT kernels are the SHARC twins (the SHARC radiance cache at x3): NVIDIA SHARC is usable here and,
    // in a packaged game, Build Game cooked the twins (it skips them when SHARC's headers are not deployed).
    bool ReSTIRPTSharcAvailable();
    // Where the ReSTIR PT pipelines' shaders come from: the loose shader directory, or the cooked bootstrap in a packaged
    // game (shared with the worker, as for the PSR auxiliary pipelines).
    ReSTIRPTShaderSource GetReSTIRPTShaderSource() const;
    void UpdateNvidiaSharc(bool enabled);
    // After the scene-lighting latch: clears the cache when what its radiance means changed (scene lifetime, environment
    // replacement, path estimator). Moving objects and lights, light and material edits and residency changes do not clear
    // it: NVIDIA's accumulation window and stale-entry eviction adapt to them.
    void ApplyNvidiaSharcValidity(const PathTraceAccumulationKey& key);
    // Before the frame's cache update: a sudden lighting change since the previous SHARC frame (a light switched, an
    // intensity or color jump, a sun or directional change; FrameLighting.h DetectLightingDiscontinuities) makes the cache
    // forget the stale radiance, around the changed lights or everywhere. Its multi-bounce feedback would otherwise keep
    // the old light for tens of frames (SHARC_ReSTIR_PT_Investigation.md §9.5).
    void ApplySharcLightingDiscontinuities(const FrameLighting& lighting);
    SharcCache::Constants MakeNvidiaSharcConstants(const Vector3& cameraPosition, const PathTraceReferenceSettings& settings);

    SharcCache m_sharcNvidia;
    // The lighting of the latest frame that recorded the cache (ApplySharcLightingDiscontinuities).
    std::shared_ptr<FrameLighting> m_sharcPreviousLighting;
    // The SHARC radiance cache at x3: this configuration B frame's resolved cache, which its kernels query; empty otherwise.
    std::optional<SharcCache::Constants> m_restirPtSharcConstants;
    bool m_sharcNvidiaFailed = false;
    std::optional<std::string> m_sharcNvidiaCapabilityFailure;
    std::optional<NvidiaSharcSemantics> m_sharcNvidiaSemantics;
    std::uint64_t m_sharcNvidiaEpochAdvances = 0;
    std::optional<Vector3> m_sharcNvidiaPreviousCamera;
    std::uint32_t m_sharcNvidiaFrameIndex = 0;
    // Diagnostics: the next allocation fails; a forced capability failure; precision overrides.
    bool m_sharcNvidiaFailAllocationForTesting = false;
    std::optional<std::string> m_sharcNvidiaCapabilityFailureForTesting;
    std::optional<float> m_sharcNvidiaRadianceScaleForTesting;
    float m_sharcNvidiaDepositLuminanceLimitForTesting = 0.0f;
    std::uint32_t m_sharcNvidiaQueryVertexForTesting = 2;
    std::uint32_t m_sharcNvidiaTrainingMaxDepthForTesting = 8;
    // The render library SHARC substitutes cached radiance with (SHARC.4E, 4E.1, 5B).
    SharcSettings m_sharcSettings;
    SharcStatus m_sharcStatus;
    // RTXDI.1 diagnostics: initial RTXDI candidate counts in place of RtxdiInitialLocalLightSamples and
    // RtxdiInitialInfiniteLightSamples (0 = the production constant).
    std::uint32_t m_rtxdiLocalLightSamplesForTesting = 0;
    // WNP.2: shadow-test the selected initial ReSTIR DI sample at the primary vertex and discard it when occluded
    // (RTXDI enableInitialVisibility). Costs one shadow ray per ReSTIR DI sample. False restores the previous
    // visibility-blind initial sampling exactly.
    bool m_rtxdiInitialVisibility = true;
    std::uint32_t m_rtxdiInfiniteLightSamplesForTesting = 0;
    // PT.2A: keep ReSTIR GI history through transform-only TLAS updates (moving objects); bias-correction visibility is traced
    // from the previous surfaces through the current TLAS. False discards all history whenever any transform changes.
    bool m_rtxdiPreserveHistoryThroughTransforms = true;
    // PT.2A: the final shading ray reuses the initial-visibility result when it is provably the same ray (same surface,
    // bit-identical direction and distance, same TLAS within the dispatch). False always traces it.
    bool m_rtxdiReuseInitialVisibility = true;
    // M4.3 ReGIR: whether ReSTIR DI uses ReGIR candidates where they are available (M4.3.5: on by default above
    // ReGIRSettings::localLightThreshold local lights; ENGINE_REGIR=0 disables it; the harness toggles it), and whether the
    // last recorded frame's direct pass used them.
    bool m_regirRequestedForTesting = PathTraceReferencePass::ReGIRLibrariesRequested();
    bool m_regirUsedLastFrameForTesting = false;
    // Default-path diagnostics (ENGINE_PTS_CHECK): the in-run exactness check's counts (words 0-3: direct wave steps, direct
    // mismatches, K2 wave steps, K2 mismatches; 8-15 the first mismatch's details), read by the S0 driver (PTSCHECK).
    Buffer m_ptsCheckForTesting;
    // M4.3.5 harness: the next frame whose direct pass records ReGIR (presampling recorded) is discarded through
    // AbortTrackedRecording before submission, as a recording failure would be; Render then reports it Deferred (nothing
    // executed or presented) instead of Error, so the Editor keeps running. Cleared when it fires; m_abortedFrameForTesting
    // records whether the discard was confirmed.
    bool m_abortFrameAfterReGIRForTesting = false;
    // The control case: false fires on the next path-traced frame whether or not it records ReGIR.
    bool m_abortFrameRequiresReGIRForTesting = true;
    bool m_abortedFrameForTesting = false;
    std::uint32_t m_abortedFramesForTesting = 0;
    // M4.3.5 timing: the last frame's PrepareReGIRFrame CPU time (eligibility, constants, presampling dispatch record).
    double m_regirPrepareMillisecondsForTesting = 0.0;
    // M4.3: ReGIR settings (window, slots, candidates; ENGINE_REGIR_* overrides at startup) and the frame's presampling.
    ReGIRSettings m_regirSettings;
    // PT.2B diagnostics: the RTXDI light layout of another environment strategy, for a build whose path tracer libraries
    // were compiled with that strategy (RtxdiEnvironmentConfig.hlsli swapped in the build's assets). Unset in production,
    // which always uses CompiledRtxdiEnvironmentStrategy().
    std::optional<RtxdiEnvironmentStrategy> m_rtxdiEnvironmentStrategyForTesting;
    // PT.2B diagnostics, Reservoir strategy: environment and BSDF candidate counts in place of
    // RtxdiInitialEnvironmentSamples and RtxdiInitialBrdfSamples (UINT_MAX = the production constant).
    std::uint32_t m_rtxdiEnvironmentSamplesForTesting = UINT_MAX;
    std::uint32_t m_rtxdiBrdfSamplesForTesting = UINT_MAX;
    // Whether the last path-traced frame rendered with the cached-radiance library.
    bool m_sharcRenderedLastFrame = false;
    // A SHARC pipeline failure is logged once.
    bool m_radianceCacheLearningFailureLogged = false;
    // RTXPT D.1A: a fixed seed for every accumulation run (diagnostics only). Empty in production, where each run
    // takes PathTraceSequenceSeed of its first frame's serial relative to m_pathTraceSequenceOrigin, so a moving
    // camera, which restarts accumulation every frame, no longer repeats one random sequence.
    std::optional<std::uint32_t> m_pathTraceRandomSeed;
    // The seed of the current accumulation run, latched when accumulation restarts.
    std::uint32_t m_pathTraceRunSeed = 0;
    // m_gpuProfilerFrameSerial at the last ResetSceneHistory: the first run after a reset uses seed 0.
    std::uint64_t m_pathTraceSequenceOrigin = 0;
    // RTXPT D.1B.2 diffuse/specular signal extraction: requested by diagnostics only (never by default or by any
    // setting). Raster Primary and split ReSTIR DI frames then record the extraction exports, which accumulate
    // exactly as the production ones and also fill the pass's diffuse and specular outputs.
    bool m_pathTraceSignalExtraction = false;
    // Whether the last recorded path-tracing frame ran the extraction exports.
    bool m_pathTraceExtractedLastFrame = false;
    // RTXPT D.2B temporal reconstruction, requested by diagnostics only and only effective with extraction: each
    // extraction frame then reprojects and accumulates the diffuse and specular signals into temporal history.
    // m_pathTraceTemporalPresentation additionally presents that history (diffuse + specular on surface pixels) in
    // place of the progressive mean; the accumulation itself is never touched.
    bool m_pathTraceTemporal = false;
    bool m_pathTraceTemporalPresentation = false;
    // Whether the last recorded path-tracing frame ran the temporal pass.
    bool m_pathTraceTemporalRanLastFrame = false;
    // RTXPT D.3B spatial filtering, requested by diagnostics only and only effective on frames that ran the temporal
    // pass: it filters this frame's temporal outputs and presents the result (remodulated diffuse + specular on
    // surface pixels) instead of the temporal presentation. Without temporal reconstruction it does nothing. It never
    // writes temporal history.
    bool m_pathTraceSpatial = false;
    // Whether the current recording intends to run the spatial pass (decided before the temporal pass, whose own
    // presentation it replaces), and whether the last recorded path-tracing frame ran it.
    bool m_pathTraceSpatialRequested = false;
    bool m_pathTraceSpatialRanLastFrame = false;
    // RTXPT D.3B.0 diagnostic view of the frame being recorded (from the debug UI), and whether the last recorded
    // path-tracing frame presented a scalar view (shown without tone mapping). A view other than Normal runs the
    // spatial dispatch for display only, on frames that ran the temporal pass; it changes no history.
    PathTraceDenoiserVisualization m_pathTraceVisualization{};
    // PS.2B: this frame's requested view (RendererOptions::pathTraceDenoiserVisualization).
    PathTraceDenoiserVisualization m_requestedPathTraceVisualization{};
    bool m_pathTraceScalarViewLastFrame = false;
#if PATH_TRACE_SHARC_SPATIAL_DIAGNOSTIC != 0
    bool m_sharcDiagnosticPresentedThisFrame = false;
#endif
    // RTXPT D.3C.2 diagnostic: the spatial filter's a-trous iterations (0: the D.3B.2 5x5 pass; 1 or 2: 3x3
    // iterations at steps 1 and 2). It only matters while the spatial pass runs; without the a-trous pipelines or
    // intermediate the 5x5 pass is used. The count that ran on the last spatial frame (0 for the 5x5 pass) is kept
    // for diagnostics.
    std::uint32_t m_pathTraceSpatialIterations = 2;
    std::uint32_t m_pathTraceSpatialIterationsLastFrame = 0;
    // DENOISE.1 stage isolation, applied when RendererOptions::pathTraceDenoiserStages changes: the spatial filter
    // sets m_pathTraceSpatialIterations or, when off, m_pathTraceSpatialBypass (the temporal pass presents);
    // m_pathTraceTemporalHistoryDisabled starts new history every frame. Switching either, or a reset request,
    // discards the history.
    void ApplyPathTraceDenoiserStages(const PathTraceDenoiserStages& stages);
    PathTraceDenoiserStages m_pathTraceDenoiserStages{};
    bool m_pathTraceSpatialBypass = false;
    bool m_pathTraceTemporalHistoryDisabled = false;
    // DENOISE.3B extended diffuse history (experimental, PathTraceDenoiserStages::extendedDiffuseHistory): the temporal
    // pass keeps a second diffuse running mean (up to PathTraceExtendedMaximum frames) that restarts whenever the scene
    // or view may have changed, i.e. on an accumulation restart, invalid temporal history or a scene-lighting epoch
    // change. After more than PathTraceExtendedStableFrames frames without a restart it replaces the diffuse history as
    // the presentation's and the spatial pass's input. m_pathTraceExtendedFrames: frames since the last restart (0: not
    // running); m_pathTraceExtendedUsed: whether the frame being recorded uses it.
    static constexpr std::uint32_t PathTraceExtendedStableFrames = 32;
    static constexpr float PathTraceExtendedMaximum = 256.0f;
    bool m_pathTraceExtendedDiffuse = false;
    std::uint32_t m_pathTraceExtendedFrames = 0;
    std::uint64_t m_pathTraceExtendedEpoch = 0;
    bool m_pathTraceExtendedUsed = false;

    // What temporal history depends on beyond geometry: a change of any of it invalidates the history. Lighting is
    // compared exactly; a continuous change cannot be told from an abrupt one here, so both invalidate.
    struct PathTraceTemporalKey
    {
        PathTracePrimary primary = PathTracePrimary::RasterReSTIRDI;
        std::uint32_t samplesPerFrame = 0;
        std::uint32_t maxPathDepth = 0;
        std::uint32_t russianRouletteDepth = 0;
        DirectionalLight sun;
        SceneLightTable lights{};
    };

    std::optional<PathTraceTemporalKey> m_pathTraceTemporalKey;
    // The temporal key of a frame and whether two keys describe the same signal.
    static PathTraceTemporalKey MakePathTraceTemporalKey(
        PathTracePrimary primary,
        const FrameLighting& frameLighting,
        const PathTraceReferenceSettings& settings);
    static bool SamePathTraceTemporalKey(const PathTraceTemporalKey& previous, const PathTraceTemporalKey& key);

    // Samples recorded by the current frame; added to the accumulated count only after the frame
    // records and submits successfully (Render's Rendered path).
    std::uint32_t m_pathTracePendingSamples = 0;

    // Returns true when the reference pass exists or was created now; records the failure otherwise.
    bool EnsurePathTraceReference();

    // Async DXR preparation (Gate 2), render thread only.
    PathTracePrimary GetLightingModePrimary(RendererLightingMode mode) const;
    bool IsLightingModeReady(RendererLightingMode mode) const;
    ShaderLibraryPreparation PrepareLightingModeLibraries(RendererLightingMode mode);
    void CreateLightingModeResources(RendererLightingMode mode);

    // The raster-primary modes' capability, evaluated on frames that request them. RTXPT.2: the shared prerequisites
    // (rasterPrimary), which own no resources beyond the Raster Primary pipeline in the reference pass. RTXPT.3: ReSTIR DI
    // re-evaluates them, then its own pipelines and the RTXDI resources (restirDI; allocated on first request).
    std::string RasterPrimaryPrerequisiteFailure();
    void EvaluatePathTraceReSTIRPT();

    // Prepares this recording's RTXDI frame (light set, SDK buffer indices, reuse inputs, constants b2) and
    // leaves the reservoir buffer in UNORDERED_ACCESS. The frame stays pending until CommitFrame after
    // submission. view is this frame's camera view.
    bool PrepareRtxdiFrame(ID3D12GraphicsCommandList* commandList, const FrameLighting& frameLighting,
        const PathTraceReferenceConstants& constants, const Matrix4& view,
        D3D12_GPU_VIRTUAL_ADDRESS& rtxdiConstantsAddress);

    // Primary of the reference mode. Camera always, except in diagnostics that measure raster-primary
    // agreement against unjittered PixelCenter rays; the Editor never changes it.
    PathTracePrimary m_pathTraceReferencePrimary = PathTracePrimary::Camera;
    // Async DXR preparation (Gate 2). The worker compiles DXIL only; it is joined in Shutdown before the
    // pass that accepts its results.
    std::unique_ptr<ShaderLibraryCompileWorker> m_shaderCompileWorker;
    bool m_shaderCompileWorkerRunning = false;
    // PS.5B.1: DXR libraries and pipelines are prepared off the render thread (the Editor's compile worker, or a
    // packaged game's pipeline worker over its cooked libraries); lighting modes then activate only once ready.
    bool m_asynchronousDxrPreparation = false;
    // ER.1 Phase 4: DXR pipeline creation off the render thread (state objects and shader tables); joined in Shutdown
    // before the pass and the device.
    std::unique_ptr<RayTracingPipelineWorker> m_pipelineWorker;
    bool m_pipelineWorkerRunning = false;
    // BT.3: reset at the start of each Render and filled by the preparation gates; observation only.
    DxrPreparationFrameReport m_dxrPreparationReport;
    // A failure counts only when the reporting call itself took a worker result: an unchanged failure re-reported on
    // every poll (a sticky SHARC or PSR failure, say) must not fail an unrelated batch.
    void RecordDxrPreparation(const ShaderLibraryPreparation& preparation, bool pipelinePhase, bool tookResult);
    std::uint64_t GetDxrResultsTaken() const;
    LightingModeTransition m_lightingModeTransition;
    // ER.1 Phase 2: DXR libraries the worker has prepared and the pass holds (or, for a RayQuery twin, that failed
    // for their current sources). Gates skip polling them, so a settled configuration polls nothing per frame.
    std::vector<std::filesystem::path> m_preparedDxrLibraries;
    // ER.1 Phase 2: the requested NRD denoiser or SHARC whose libraries are still compiling (or failed); the
    // effective setting stays the previous one meanwhile. Empty when nothing is pending.
    std::string m_denoiserPreparation;
    std::string m_sharcPreparation;
    PathTraceLibraryNeeds GetPathTraceLibraryNeeds(RendererLightingMode mode, PathTraceDenoiserMode denoiser,
        bool sharc) const;
    // Polls the worker for every library of the configuration that is not prepared yet, never blocking. Failed
    // outranks Compiling, which outranks Queued, which outranks Ready; an optional twin's failure counts as Ready.
    // Startup work (4.1): background marks a speculative warm-up: its pipeline jobs wait behind every ordinary one and it
    // is not reported as frame preparation.
    ShaderLibraryPreparation PrepareDxrLibraries(const PathTraceLibraryNeeds& needs, bool background = false);
    // The same preparation for every lighting mode a frame may record (the requested one and, while it prepares,
    // the active one); Legacy needs none.
    ShaderLibraryPreparation PrepareDxrLibraries(RendererLightingMode requestedMode, PathTraceDenoiserMode denoiser,
        bool sharc);
    // The effective denoiser and SHARC for this frame: the request once its libraries are prepared, otherwise the
    // previous effective setting.
    PathTraceDenoiserMode GateDenoiserRequest(RendererLightingMode requestedMode, PathTraceDenoiserMode requested);
    bool GateSharcRequest(RendererLightingMode requestedMode, PathTraceDenoiserMode denoiser, bool requested);
    // ER.1 Phase 3.1: inactive NRD resources retained for fast switching, evicted under video-memory pressure. A
    // group is evicted only when it is inactive, its last submitted use has completed and no unsubmitted or uncertain
    // recording referenced it; the eviction never waits for the GPU.
    // M0c.3 Phase B: the groups also retire after the shared grace period, through the residency policy Legacy and Path
    // Tracing use.
    // R-45: Path Tracing's NRD groups (RELAX, REBLUR, the hybrid and the raw diffuse hit distance) were removed with them.
    enum class NrdRetentionGroup
    {
        // The Engine denoiser: the path tracer's temporal history and spatial intermediates.
        EngineDenoiser,
        // Legacy reflection and GI REBLUR pair.
        Legacy,
        Count
    };

    struct NrdRetentionState
    {
        // Use, last-use fence, grace period and counters (retirements are evictions; deferrals were postponed because the
        // last use had not completed yet). `resident` mirrors whether the group holds anything.
        ModeResourceResidency residency;
        // Least-recently-used order (render frame serial of the last frame the group was active).
        std::uint64_t lastActiveFrame = 0;
    };

    struct NrdRetentionStatus
    {
        bool budgetAvailable = false;
        bool underPressure = false;
        std::uint64_t budgetBytes = 0;
        std::uint64_t usageBytes = 0;
    };

    // Pressure (below 10% local-budget headroom, until above 20%) comes from MemoryBudget (memory expansion phase B).
    std::array<NrdRetentionState, static_cast<size_t>(NrdRetentionGroup::Count)> m_nrdRetention{};
    NrdRetentionStatus m_nrdRetentionStatus;
    std::uint64_t m_nrdRetentionFrame = 0;
    // Diagnostics only: behave as if DXGI reported no budget (the one-inactive-group fallback). The headroom override is the
    // shared m_modeResourceHeadroomOverrideForTesting.
    bool m_nrdRetentionBudgetUnavailableForTesting = false;
    // NRD's own report (persistent + transient pools) for the instances of the last evicted group.
    double m_nrdRetentionLastEvictedReportedMegabytes = 0.0;
    bool IsNrdRetentionGroupAllocated(NrdRetentionGroup group) const;
    bool IsNrdRetentionGroupActive(NrdRetentionGroup group, bool runPathTrace) const;
    bool IsNrdRetentionGroupTransitionPending(NrdRetentionGroup group, bool runPathTrace) const;
    // Marks this recording's active groups, then evicts at most one inactive group if the policy asks for it.
    void UpdateNrdRetention(bool runPathTrace);
    // After a confirmed submission: the active groups' last use is that submission's fence.
    void CommitNrdRetentionSubmission();
    bool EvictNrdRetentionGroup(NrdRetentionGroup group, bool underPressure);
    // Records one progressive iteration (or holds a converged image) and presents it as scene color.
    // projection is the frame's rendering projection (jittered when UPSCALING.2B jitter is active): every G-buffer
    // reconstruction uses it. cameraProjection is the unjittered one and identifies the camera in the accumulation key.
    bool RecordPathTraceReference(
        ID3D12GraphicsCommandList* commandList,
        unsigned int frameIndex,
        PathTracePrimary primary,
        const Matrix4& view,
        const Matrix4& projection,
        const Matrix4& cameraProjection,
        const Matrix4& inverseViewProjection,
        const Vector3& cameraPosition,
        const FrameLighting& frameLighting,
        D3D12_GPU_VIRTUAL_ADDRESS sceneLightConstantsAddress,
        const PathTraceReferenceSettings& settings);
    static bool SamePathTraceAccumulationKey(const PathTraceAccumulationKey& left, const PathTraceAccumulationKey& right);
    // RTXPT D.2B: records the temporal pass after an extraction frame; false when it could not run (the caller then
    // invalidates temporal history).
    bool RecordPathTraceTemporal(
        ID3D12GraphicsCommandList* commandList,
        PathTracePrimary primary,
        const Matrix4& view,
        const Matrix4& projection,
        const Vector3& cameraPosition,
        const FrameLighting& frameLighting,
        const PathTraceReferenceSettings& settings);
    // RTXPT D.3B: records the spatial pass over the temporal outputs the temporal pass recorded this frame.
    void RecordPathTraceSpatial(ID3D12GraphicsCommandList* commandList, const Matrix4& view, const Matrix4& projection,
        const PathTraceDenoiserVisualization& visualization);


    // Never recorded or bound until the future coordinator accepts it.
    struct SelectionMaskPipelineCandidate final : SelectionMaskPass
    {
        ~SelectionMaskPipelineCandidate() { Shutdown(); }
    };

    std::unique_ptr<SelectionMaskPipelineCandidate> m_selectionMaskCandidate;
    std::uint64_t m_selectionMaskCandidateLifetime = 0;
    void AdoptSelectionMaskCandidate() noexcept;

    SelectionMaskPass m_selectionMaskPass;

    bool m_previousContributionLimiterEnabled = false;
    bool m_nrdExecutedLastFrame = false;
    bool m_aoExecutedLastFrame = false;

    float m_previousAORadius = 1.5f;

    ShaderLibrary m_shaderLibrary;

    DebugUI m_debugUI;

    unsigned int m_applicationWidth = 0;
    unsigned int m_applicationHeight = 0;

    // Zero denotes an invalid/incomplete scene resource extent after resize failure.
    // Render extent (UPSCALING.2A): every scene pass, history and dispatch.
    unsigned int m_sceneWidth = 0;
    unsigned int m_sceneHeight = 0;
    // Output extent (UPSCALING.2A): m_finalSceneColor and the extent ResizeScene requests.
    unsigned int m_outputWidth = 0;
    unsigned int m_outputHeight = 0;

    // UPSCALING.2C: the requested scale (SetRenderScale) and the one the current extents were built with.
    RenderScale m_requestedRenderScale = RenderScale::Native;
    RenderScale m_renderScale = RenderScale::Native;
    bool m_dlssEligible = true;
    bool m_dlssNormalRequest = false;
    bool m_dlssRetryPending = false;
    std::string m_dlssFailure;
    std::string m_dlssPublishedState;
    std::string m_dlssPublishedDetail;
    // RR.1A: the last Ray Reconstruction readout published (logged on change only).
    std::string m_rayReconstructionPublishedState;
    std::string m_rayReconstructionPublishedDetail;
    // FG.1: the last Frame Generation readout published (logged on change only).
    std::string m_frameGenerationPublishedState;
    std::string m_frameGenerationPublishedDetail;

    // UPSCALING.2C output-extent targets of the diagnostic presentation resolve: HDR color (tone mapping's input),
    // selection mask (the outline's) and depth (the outline's and the Editor overlays'). Allocated only while the render
    // extent differs from the output extent, released otherwise; Native never has them.
    RenderTarget m_presentationColor;
    RenderTarget m_presentationSelectionMask;
    DepthBuffer m_presentationDepth;
    PresentationResolvePass m_presentationResolvePass;

    // UPSCALING.3A: the NGX instance of m_graphicsDevice (Editor only). Initialized after the device, shut down after the
    // final GPU drain and before the device is released. Features are created on demand.
    DlssBackend m_dlssBackend;

    // NVIDIA Reflex's sleep mode and latency markers on m_graphicsDevice. It makes no NVAPI call once the device is released
    // (the frame loop has stopped by then), and sleep mode ends with the device, so Shutdown needs no step for it.
    ReflexLatency m_reflexLatency;

    // UPSCALING.3B DLSS input preparation (RendererOptions::dlssInputPreparation). Switching it releases or creates
    // nothing else and requests an upscaler history reset; the pass's textures follow the render extent.
    void ApplyDlssInputPreparation(bool requested);
    bool m_dlssInputPreparation = false;
    DlssInputPreparationPass m_dlssInputPreparationPass;
    // RR.1B: the Ray Reconstruction inputs (diagnostics only before RR.1C; Editor only). Prepared on path-traced frames
    // that extracted and prepared the DLSS inputs while m_rrInputPreparationForTesting is set; its targets are allocated
    // only then and released on resize and when preparation stops (SetRrInputPreparationForTesting).
    RrInputPreparationPass m_rrInputPreparationPass;
    // Lighting Mode switch hitch: the pass's pipelines, prepared on the pipeline worker while a configuration that requests
    // Ray Reconstruction is pending (PrepareRrInputPipelines), and that request's own Ray Reconstruction selection (the
    // presented configuration's is what SetRayReconstructionRequested receives).
    std::shared_ptr<RrInputPreparationPass::PreparedPipelines> m_rrPreparedPipelines;
    bool m_rrPipelinePreparationDone = false;
    bool m_pendingRayReconstructionRequested = false;
    bool RequestsRayReconstructionInputs(const ConfigurationIdentity& identity) const;
    ShaderLibraryPreparation PrepareRrInputPipelines();
    bool m_rrInputPreparationForTesting = false;
    // Adds the PSR throughput target (RrInputPreparation.hlsl).
    bool m_rrInputDiagnosticsForTesting = false;
    bool m_rrInputsPreparedLastFrame = false;
    std::string m_rrInputPreparationFailure;
    // RR.1C: requested (SetRayReconstructionRequested), applied by ResizeScene, and this frame's RR mode.
    bool m_rayReconstructionRequested = false;
    // ENGINE_EXPERIMENTAL_RR was read (ResizeScene, once per session), and whether it requested RR (ORed with every request).
    bool m_rayReconstructionEnvironmentApplied = false;
    bool m_rayReconstructionEnvironmentRequest = false;
    bool m_rayReconstructionEffective = false;
    bool m_rrModeThisFrame = false;
    bool m_rrEvaluatedLastFrame = false;
    // RR.1C: the latched failure (empty: none); the next ResizeScene falls back.
    std::string m_rrFailure;
    const char* m_rrInactiveReason = "";
    // RR.1C: whether ResizeScene would apply Ray Reconstruction now (requested, permitted, available, not failed, and a
    // scale it supports), and the RR quality of a scale.
    bool RayReconstructionApplicable(RenderScale scale) const;
    static DlssRayReconstructionQuality RayReconstructionQuality(RenderScale scale) noexcept;
    void FailRayReconstruction(const std::string& stage, const std::string& detail);
    // The RR feature for this frame's extents (created on the lifecycle list, Super Resolution's released first).
    bool EnsureRayReconstructionFeature(std::string& failure);
    // Records the RR evaluation of this frame's prepared inputs into m_presentationColor; false leaves the resolve's color.
    bool RecordRayReconstructionEvaluation(ID3D12GraphicsCommandList* commandList, unsigned int frameIndex);
    // Physical Lighting C2: this frame's camera exposure, read by tone mapping and the DLSS exposure texture.
    AutoExposurePass m_autoExposurePass;
    // Post processing (build/postfx): the chain after reconstruction (PostProcessing.h); records nothing while every effect is off.
    PostProcessing m_postProcessing;
    // The image the last frame tone mapped (ExportGradingFrame).
    RenderTarget* m_gradingFrameSource = nullptr;
    // How much daylight reaches the air along the view rays: rooms block the sky's haze.
    HazeVisibilityPass m_hazeVisibilityPass;
    bool m_exposureInitialized = false;
    RenderViewIdentity m_exposureViewIdentity;
    float m_exposureReferenceEV100 = 0.0f;
    // Asset editor stage 2 (exposure memory, DESIGN.md section 2.3): each scene slot's exposure state as it was when another
    // slot took over, put back when it renders again, so returning to a view shows its exposure instead of a snap. A slot
    // with no memory yet snaps on its first frame. Only a switch between two slots uses it (a level's first frame or a new
    // level after a release behaves as before).
    struct SlotExposureMemory
    {
        Buffer state;
        bool valid = false;
        RenderViewIdentity identity;
        float referenceEV100 = 0.0f;
    };
    std::array<SlotExposureMemory, SceneSlotCount> m_slotExposure;
    std::optional<std::pair<std::size_t, std::size_t>> m_exposureSlotSwitch;
    // The slot whose exposure the live state holds (after a pending switch: the incoming one). Kept across a slot's release, so
    // frames of the other slot while one rebuilds are switches too. Unset until the first slot renders.
    std::optional<std::size_t> m_exposureOwner;
    // Records the copies for a pending switch: true when the incoming slot's exposure was restored, false when it snaps.
    bool SwitchExposureMemory(ID3D12GraphicsCommandList* commandList);
    UpscalerFrameInputs m_upscalerInputs;
    // Set by every history discontinuity (ResetSceneHistory, scene resize, option changes); consumed by the next
    // prepared frame as UpscalerFrameInputs::reset.
    bool m_upscalerHistoryResetPending = true;

    // UPSCALING.3C DLSS mode: the applied scale is Dlss75 and the frame is a raster-primary path-traced one. Such a frame
    // jitters with the DLSS phase policy, prepares the DLSS inputs, keeps tracing past the sample target (DLSS needs a
    // changing image) and leaves the extended diffuse history out; Native and Diagnostic75 are unaffected.
    bool m_dlssModeThisFrame = false;
    bool m_dlssActiveLastFrame = false;
    bool m_dlssFrameSubmitted = false;
    // Whether the previous frame evaluated DLSS (a gap resets DLSS history).
    bool m_dlssEvaluatedLastFrame = false;
    const char* m_dlssInactiveReason = "";
    // UPSCALING.3C.4: why DLSS mode falls back to the diagnostic resolve this frame (no jitter forced); "" when it runs.
    const char* m_dlssFallbackReason = "";
    // UPSCALING.3D: NGX reported no render extent for the applied preset at this output extent (set by ResizeScene).
    bool m_dlssPresetUnsupported = false;
    // UPSCALING.3D: the last frame presented DLSS without recording the diagnostic resolve.
    bool m_presentationResolveSkippedLastFrame = false;
    // DLSS frames' material texture mip bias is log2(render / output width) plus this (Programming Guide 3.5); every
    // other frame samples with bias 0. 0, not the guide's -1: on Engine's textured scenes -1 doubled the error against
    // Native and added 35-50% still shimmer, while log2(render / output) halved the error of no bias (UPSCALING.3D).
    static constexpr float DlssTextureMipBiasOffset = 0.0f;
    // This frame's material texture mip bias (CameraConstants::textureMipBias): log2(render / output width) plus the offset on
    // DLSS and RR frames, 0 otherwise. Memory phase D's ray cones use it too (PathTraceReferenceConstants::rayConeMipBias).
    float TextureMipBiasThisFrame() const;

    // Diagnostics only: per-axis multipliers in place of DlssJitterSignX/Y, and a color input in place of the scene
    // color (a noise-free G-buffer target for the jitter-sign test).
    std::optional<std::array<float, 2>> m_dlssJitterSignForTesting;
    RenderTarget* m_dlssColorOverrideForTesting = nullptr;
    // Diagnostics only (UPSCALING.3D): when set, DLSS frames use this offset in place of DlssTextureMipBiasOffset
    // (NaN: bias 0).
    std::optional<float> m_dlssMipBiasOffsetForTesting;
    // Diagnostics only (UPSCALING.3D): DLSS evaluation reports failure before recording anything (exercises the
    // fallback resolve of a frame that skipped it).
    bool m_dlssEvaluationFailureForTesting = false;
    // UPSCALING.3C.4 Editor overlay prepass: on jittered Editor frames, scene depth and the selection mask are rasterized
    // again with the UNJITTERED camera at the output extent, so the grid, collider / light / frustum wireframes and the
    // selection outline test exactly what an unjittered frame would show. Never read by DLSS, the denoiser or any
    // history. Created on the first such frame and released with every scene resize; unjittered frames record nothing.
    DepthBuffer m_overlayDepth;
    RenderTarget m_overlaySelectionMask;
    // An Editor frame whose overlay depth nothing but the overlays reads takes it from the G-buffer (resolved to the output
    // extent) instead of rasterizing every object again; edges are up to a pixel off. ENGINE_EDITOR_OVERLAY_REDRAW=1
    // rasterizes again.
    bool m_editorOverlayRedraw = false;
    bool m_overlayDepthResolvedThisFrame = false;
    // What PresentationResolve.hlsl's PSDepth keeps between frames, and the view it is for.
    RenderTarget m_overlayDepthHistory;
    Matrix4 m_overlayDepthHistoryView;
    bool m_overlayDepthHistoryValid = false;
    // S-17 fog before upscaling: on frames that DLSS reconstructs, the aerial perspective, clouds and lit haze / mist are
    // composited at the render extent against the jittered G-buffer depth, before Super Resolution (into the scene color) or Ray
    // Reconstruction (into m_rrFogColor, a copy of RR's noisy color that NGX then reads). ENGINE_FOG_PRE_UPSCALE=0 restores the
    // composite after reconstruction. Unlit mist stays after tone mapping either way.
    bool m_fogBeforeUpscale = true;
    RenderTarget m_rrFogColor;
    // Forward transparency F1 (RR guide 3.4.11, pInColorBeforeTransparency): m_rrFogColor copied just before the transparents are
    // drawn into it (same format, as the guide requires), on RR frames with transparents only.
    RenderTarget m_rrColorBeforeTransparency;
    bool m_rrColorBeforeTransparencyThisFrame = false;
    // Forward transparency F2, option (a) (design §6): ENGINE_RR_TRANSPARENCY_LAYER=1 gives Ray Reconstruction the transparents as its
    // transparency overlay (color, RGB opacity, front-layer motion) instead of composited into its noisy color (option b, the
    // default). Render extent, created on first use, released at a resize.
    bool m_rrTransparencyLayerEnabled = false;
    bool m_rrTransparencyLayerFourChannel = false;
    RenderTarget m_rrTransparencyLayer;
    RenderTarget m_rrTransparencyLayerOpacity;
    RenderTarget m_rrTransparencyLayerMotion;
    // F2, Super Resolution frames: a render-target copy of DLSS's motion for the forward motion draws (copied back after them).
    RenderTarget m_forwardFrontMotion;
    // Forward transparency F3 (design §7.1, §7.3): the front-layer depth (R32F, render extent) and the scene color chain behind
    // refracting glass (RGBA16F, level 0 the render extent), created on first use, released at a resize.
    RenderTarget m_forwardFrontDepth;
    Texture m_forwardSceneColor[ForwardTransparencyPass::SceneColorLevels];
    // Glass noise (option a): EnsureForwardRefractionHistory's textures; m_forwardRefractionHistoryIndex is the one written last, at
    // frame m_forwardRefractionHistorySerial (m_gpuProfilerFrameSerial).
    Texture m_forwardRefractionColor[2];
    Texture m_forwardRefractionStatistics[2];
    Texture m_forwardRefractionComposed;
    // The color before the glass (bit-equal), so a refraction copy can tell where glass was drawn since (20:14Z).
    Texture m_forwardRefractionRaw;
    std::uint32_t m_forwardRefractionHistoryIndex = 0;
    std::uint64_t m_forwardRefractionHistorySerial = 0;
    bool m_forwardRefractionHistoryValid = false;
    bool m_forwardRefractionHistoryFailed = false;
    // Glass noise: EnsureForwardDiffuseHistory's textures; m_forwardDiffuseHistoryIndex is the one written last.
    Texture m_forwardDiffuseColor[2];
    Texture m_forwardDiffusePosition[2];
    // The outlier excess stores (RGBA16F; ForwardOutlierInput), the diffuse ray's and the smoothed background's.
    Texture m_forwardDiffuseExcess[2];
    Texture m_forwardRefractionExcess[2];
    std::uint32_t m_forwardDiffuseHistoryIndex = 0;
    bool m_forwardDiffuseHistoryFailed = false;
    bool m_forwardSceneColorFailed = false;
    // This frame's SHARC cache for the forward rays (valid on the frame m_forwardSharcFrameSerial names).
    std::optional<SharcCache::Constants> m_forwardSharcConstants;
    std::uint64_t m_forwardSharcFrameSerial = UINT64_MAX;
    // F3 features (ENGINE_FORWARD_MIRROR / ENGINE_FORWARD_DIFFUSE_RAY / ENGINE_FORWARD_REFRACTION = 0 turn one off;
    // ENGINE_FORWARD_GLASS = 0 all of them, the F2 look for before/after captures).
    bool m_forwardMirrorEnabled = true;
    bool m_forwardDiffuseRayEnabled = true;
    bool m_forwardRefractionEnabled = true;
    // F4: mirror hits outside the tile lists take the whole Light table instead of the SHARC cache (ENGINE_FORWARD_MIRROR_ALL_LIGHTS=1;
    // off by default, Josh 12:44Z: +1 ms on NeonCity for a modest gain while the general noise remains).
    bool m_forwardMirrorAllLights = false;
    // Glass noise measurement (20:21Z): ENGINE_FORWARD_MIRROR_TERMS = cache (cache lighting), direct (the default: Lights, sun and
    // the environment fill), bounce (the old Lights + cache bounce) or nolist (sun and the cache bounce, no Lights). Unset: the
    // Debug panel's choice.
    bool m_forwardMirrorTermsSet = false;
    std::uint32_t m_forwardMirrorTermsFlags = 0;
    // Glass cost measurement: ENGINE_FORWARD_STABLE_CACHE / _SMOOTHED_REFRACTION / _SMOOTHED_DIFFUSE = 0 turn the feature off
    // whatever the Debug panel says.
    bool m_forwardStableCacheAllowed = true;
    bool m_forwardSmoothedRefractionAllowed = true;
    bool m_forwardSmoothedDiffuseAllowed = true;
    bool m_forwardOutlierAllowed = true;
    // Glass measurement: ENGINE_FORWARD_THICK_REFRACTION=1 / ENGINE_FORWARD_FROSTED_DIFFUSE_RAY=1 force the Debug switches on.
    bool m_forwardThickRefractionForced = false;
    bool m_forwardFrostedDiffuseRayForced = false;
    // Glass cost measurement: ENGINE_FORWARD_COPIES=4 / ENGINE_FORWARD_MIRROR_LIGHTS=all force the old paths.
    bool m_forwardMultipleCopiesForced = false;
    bool m_forwardMirrorAllTileLightsForced = false;
    bool m_rrTransparencyLayerThisFrame = false;
    // The RR color NGX reads this frame (null: RR's own noisy color) and the frame counter of the mist's dither.
    RenderTarget* m_rrColorOverride = nullptr;
    std::uint32_t m_fogDitherFrame = 0;
    bool m_repeatableFrames = false;
    bool EnsureEditorOverlayTargets();
    // The overlay depth from the G-buffer's, before anything (PSR) replaces it.
    void ResolveEditorOverlayDepth(ID3D12GraphicsCommandList* commandList, const Matrix4& unjitteredViewProjection,
        bool objectsMoved);
    // depthOnly (packaged frames, haze depth step 1): depth without the mask target; the mask is only cleared (the tone
    // map samples it) and no selection is drawn. reuseDepth: keep ResolveEditorOverlayDepth's depth; the selection is drawn
    // with selectionCameraConstantsAddress.
    bool RecordEditorOverlayPrepass(ID3D12GraphicsCommandList* commandList, const Scene& scene,
        const RendererOptions& options, D3D12_GPU_VIRTUAL_ADDRESS unjitteredCameraConstantsAddress,
        const Matrix4& unjitteredViewProjection, bool depthOnly, bool reuseDepth,
        D3D12_GPU_VIRTUAL_ADDRESS selectionCameraConstantsAddress);

    // Diagnostics only (UPSCALING.3C.2): when set, each frame copies the final scene image as it is before the Editor
    // overlays (grid, colliders) into this target of the same extent and format. Null in production: no commands.
    RenderTarget* m_preOverlayCopyForTesting = nullptr;
    // Diagnostics only (PS.5F): when set, each packaged frame copies its back buffer after tone mapping, before
    // Present, into this target of the application extent and the swap chain's format. Null in production.
    RenderTarget* m_packagedPresentCopyForTesting = nullptr;
    // Diagnostics only (M0b.1 P3): the same for Editor frames, after the UI is drawn. Null in production.
    RenderTarget* m_editorPresentCopyForTesting = nullptr;
    // Records the DLSS evaluation of a prepared Dlss75 frame into m_presentationColor; false leaves the resolve's color.
    bool RecordDlssEvaluation(ID3D12GraphicsCommandList* commandList, unsigned int frameIndex);
    void PublishDlssReadout();
    void FailDlss(const std::string& stage, const std::string& detail);
    void RestoreDlssGraphicsState(ID3D12GraphicsCommandList* commandList);

    // RR.1A NGX lifecycle (DLSS_Ray_Reconstruction_RR1A.md). The Super Resolution feature for this frame's extents, created
    // when needed on a lifecycle list (CreateDlssFeatureOnLifecycleList) instead of the discardable frame recording; failure
    // explains a failure that the feature status does not.
    bool EnsureDlssFeature(const UpscalerFrameInputs& inputs, std::string& failure);
    // Records create(list) on the lifecycle list and submits it on the frame queue; a creation that did not succeed is
    // abandoned (never executed) and its handle released.
    bool CreateDlssFeatureOnLifecycleList(DlssFeatureKind kind, const std::function<bool(ID3D12GraphicsCommandList*)>& create,
        std::string& failure);
    // Releases kind's feature once its submitted uses completed: at once when the fences show it (or gpuIdle, a drained
    // caller), otherwise after a GPU drain (lifecycle transitions only). False when it cannot be released (an evaluation
    // pending in the open recording, or a failed drain).
    bool ReleaseDlssFeature(DlssFeatureKind kind, bool freeMemory, bool gpuIdle);
    // Submission and discard of a frame recording, as NGX bookkeeping sees them (both submission paths; AbortTrackedRecording).
    void ConfirmNgxRecordingSubmitted(std::uint64_t recording, std::uint64_t fenceValue);
    void DiscardNgxRecordingState();
    // The open recording consumed a pending upscaler history reset (returned to pending if the recording is discarded).
    bool m_upscalerResetConsumedInRecording = false;
    // RR.1A: a pending NGX restart (DlssBackend::RecoveryRequired) runs between frames: drain, Shutdown, Initialize. A
    // failed attempt blocks further attempts (fail closed: the instance is never evaluated) until DLSS Retry.
    void RecoverNgxIfRequired();
    bool m_ngxRecoveryBlocked = false;

public:
    // RR.1A diagnostics: the Ray Reconstruction feature slot exercised without rendering (no evaluation exists before
    // RR.1C). Create releases Super Resolution's feature first (the ownership policy) and creates Ray Reconstruction's for
    // the current output extent at quality; call between frames.
    bool CreateRayReconstructionFeatureForTesting(DlssRayReconstructionQuality quality, std::string& failure);
    bool ReleaseRayReconstructionFeatureForTesting();
    // RR.1A harness: the next frame that records a DLSS evaluation is discarded right after it (AbortTrackedRecording);
    // Render reports it Deferred, as the M4.3.5 hook does.
    bool m_abortFrameAfterDlssEvaluationForTesting = false;
    // With it: only a frame whose DLSS feature was created (on the lifecycle list) during this recording is discarded.
    bool m_abortRequiresDlssCreationForTesting = false;
    bool m_dlssFeatureCreatedThisRecording = false;
    // RR.1A: NGX feature creations submitted on the lifecycle list, and releases that had to drain the GPU first.
    std::uint64_t m_ngxLifecycleCreationsForTesting = 0;
    std::uint64_t m_ngxReleaseWaitsForTesting = 0;
    // RR.1A: NGX restarts after a discarded evaluation (DlssBackend::RecoveryRequired), with the last one's render-thread
    // cost, and the CPU time of the last lifecycle-list feature creation.
    struct NgxRecoveryTiming
    {
        double drainMilliseconds = 0.0;
        double shutdownMilliseconds = 0.0;
        double initializeMilliseconds = 0.0;
    };

    std::uint64_t m_ngxRecoveriesForTesting = 0;
    NgxRecoveryTiming m_lastNgxRecoveryTiming;
    double m_lastNgxCreationMilliseconds = 0.0;
    bool IsNgxRecoveryBlocked() const noexcept { return m_ngxRecoveryBlocked; }    DlssBackend& GetDlssBackendForTesting() noexcept { return m_dlssBackend; }
    // RR.1B diagnostics: starts or stops the Ray Reconstruction input preparation (between frames). Stopping releases its
    // targets after a GPU drain (no recorded frame reads them afterwards; Texture::Shutdown defers nothing).
    void SetRrInputPreparationForTesting(bool enabled, bool diagnostics = false);

    // RR.1C experimental DLSS Ray Reconstruction (DLSS_Ray_Reconstruction_RR1C.md). RR.1D: requested every frame by the
    // resolved configuration (ApplyRenderScale; the project's "dlssRayReconstruction" denoiser), or for the session by
    // ENGINE_EXPERIMENTAL_RR; never in the packaged runtime (RR is Editor-only). The request takes effect at the
    // next ResizeScene, a drained boundary that recreates the extent-sized resources and releases both NGX features. It is
    // effective while Ray Reconstruction is available, not failed, and the render scale is Native (RR at DLAA) or a DLSS
    // preset (RR at that preset's extent); Dlss75 and Diagnostic75 keep their paths. An RR frame is a raster-primary
    // path-traced frame of the Ray Reconstruction configuration: the path tracer, its extraction and the RR inputs run,
    // the Engine stages and DLSS Super Resolution do not, and RR's output at the output extent goes through the ordinary
    // mist, exposure, tone-mapping and overlay path. A failure latches a reason; R-45: Path Tracing is then unavailable
    // and Ray Tracing renders (SR at a preset) from the next ResizeScene; Retry (SetRenderScale with retry) clears it.
    void SetRayReconstructionRequested(bool requested);
    bool IsRayReconstructionRequested() const noexcept { return m_rayReconstructionRequested; }
    // The applied state (ResizeScene) and whether the last frame presented an RR evaluation.
    bool IsRayReconstructionEffective() const noexcept { return m_rayReconstructionEffective; }
    bool IsRayReconstructionActiveLastFrame() const noexcept { return m_rrEvaluatedLastFrame; }
    const std::string& GetRayReconstructionFailure() const noexcept { return m_rrFailure; }
    // RR's jitter phase floor (RR guide 3.6: "at least 32"); the count is max(this, DlssJitterPhaseCount).
    static constexpr std::uint32_t RayReconstructionMinimumJitterPhases = 32;

    // RR.1C exposure experiment (diagnostics only): how RR's color is exposed. None passes raw radiance and no exposure
    // input (the production configuration, RR.1C section 7); ExposureTexture also binds the auto-exposure texture;
    // PreExposed scales the noisy color by m_rrPreExposureForTesting (RrInputPreparation.hlsl colorScale) and passes it as
    // InPreExposure. RR's output then stays scaled (the presented image is brighter by that factor): measurement only.
    enum class RayReconstructionExposureMode
    {
        None,
        ExposureTexture,
        PreExposed
    };

    RayReconstructionExposureMode m_rrExposureModeForTesting = RayReconstructionExposureMode::None;
    float m_rrPreExposureForTesting = 1.0f;
    // RR.1C harness: the next RR evaluation reports failure (DlssBackend::failNextRayReconstructionEvaluationForTesting).
    bool m_rrEvaluationFailureForTesting = false;
    // RR.2 boiling investigation (diagnostics only): RR's specular-motion input is the ordinary (surface) motion vectors
    // instead of RR.1B's reflection-aware ones. False in production.
    bool m_rrSurfaceMotionAsSpecularForTesting = false;
    // RR.1C harness: RR evaluations recorded in submitted frames, and the last one's InReset.
    // P-17 verification: RayTracingSceneResources::OpacityStateSummaryForTesting.
    std::string OpacityStateSummaryForTesting() const { return m_scene->rayTracingScene.OpacityStateSummaryForTesting(); }

    std::uint64_t GetRayReconstructionEvaluationsForTesting() const noexcept
    {
        return m_dlssBackend.GetRayReconstructionFeatureStatus().evaluations;
    }
    RrInputPreparationPass& GetRrInputPreparationPassForTesting() noexcept { return m_rrInputPreparationPass; }
    RenderTarget& GetPresentationColorForTesting() noexcept { return m_presentationColor; }

private:
    bool PresentationResolveActive() const noexcept
    {
        return m_sceneWidth != m_outputWidth || m_sceneHeight != m_outputHeight;
    }

    bool m_resizeFailed = false;

    unsigned int m_shadowSampleIndex = 0;
    unsigned int m_reflectionSampleIndex = 0;
    uint32_t m_nrdFrameIndex = 0;

    GBuffer m_gBuffer;

    TextureThumbnailCache m_textureThumbnails;
    MaterialPreviewRenderer m_materialPreviewRenderer;
    bool m_editorResourcesInitialized = false;

    UploadBuffer m_uploadBuffer;


    void ValidateMaterialAdmissionLifecycle();
    void InvalidateMaterialAdmission();
    friend struct MaterialAdmissionState;

    void CollectMaterialSlots();
    bool m_opacityMicromapsInitialized = false;
    void UpdateMaskedMaterials();
    struct TextureUploadEntry
    {
        std::uint64_t ticket = 0;

        std::unique_ptr<PreparedTextureUpload> upload;

        std::string error;
    };
    static constexpr size_t kTextureUploadCapacity = 8;
    static constexpr size_t kTextureUploadByteCapacity = 64 * 1024 * 1024;
    void PollPreparedTextureUploads();
    void RecordPreparedTextureUploads(ID3D12GraphicsCommandList* commands);
    StructuredBuffer& CurrentMaterialBuffer();
    void ShutdownMaterialTables(bool afterGPUDrain = true);
    bool RecordMaterialTable(unsigned int slot, ID3D12GraphicsCommandList* commandList);

    EnvironmentMap m_environment;
    std::string m_environmentIdentity;
    // Stage 2: the Studio preset's environment (UseStudioEnvironment), and the radiance scale it was made with.
    std::unique_ptr<EnvironmentMap> m_studioEnvironment;
    float m_studioEnvironmentScale = 0.0f;

    // Physical sky S1 (SkyAtmosphere.h): allocated once at initialization, released at Shutdown. ActiveEnvironment() is the
    // environment every consumer reads this frame: the sky's published set while the frame's effective sky is Physical and the
    // sky has published, otherwise m_environment (which the S0.5 path keeps for Hdri and Neutral skies, and holds the neutral
    // environment while the sky is Physical).
    SkyAtmosphere m_skyAtmosphere;
    bool m_skyEnvironmentThisFrame = false;
    bool m_skyEnvironmentLastFrame = false;
    std::uint64_t m_frameSkyGeneration = 0;
    // S5 (§14.3): the sky clock (seconds of frame time, clamped per frame) the clouds' wind moves with.
    double m_skyTimeSeconds = 0.0;
    Vector3 m_lastSunTravelDirection{0.0f, 0.0f, 0.0f};
    // S5B: lighting cuts. A jump the temporal histories cannot follow (FrameLighting.h historyCut for the lights; the published
    // sky's irradiance-cube mean changing by LightingCutRatio) gets the camera cut's history handling: ApplyLightingCut.
    // m_cutLighting: the last recorded frame's lighting. m_skyIrradianceMean: the published sky's mean (render units) once read
    // back, the lights' ambient floor.
    std::shared_ptr<const FrameLighting> m_cutLighting;
    std::optional<double> m_skyIrradianceMean;
    std::uint64_t m_lightingCutCount = 0;
    // The latest cut's cause and the quantity compared (render units: the sun's illuminance, or the sky's irradiance-cube mean), for
    // diagnostics and the Release sky checks.
    struct LightingCutRecord
    {
        const char* cause = "";
        double before = 0.0;
        double after = 0.0;
    } m_lastLightingCut;
    void ApplyLightingCut(const char* cause, double before, double after);
    EnvironmentMap& ActiveEnvironment() noexcept;
    // Frame start: decides ActiveEnvironment() for the frame; a switch between the sky and m_environment resets histories as an
    // environment publication does.
    void SelectFrameEnvironment(const RendererOptions& options);
    // Inside the frame recording, before any environment reader: a re-bake into the inactive set when needed (§4.9), or (S4) a
    // slice of the HDRI background slot's build.
    void RecordPhysicalSkyBake(ID3D12GraphicsCommandList* commandList, const RendererOptions& options,
        const FrameLighting& frameLighting, const Vector3& cameraPosition, unsigned int frameIndex);

    RenderTarget m_sceneColor;
    RenderTarget m_finalSceneColor;
    RenderTarget m_selectionMask;

    Texture m_brdfIntegrationLUT;
    Texture m_ggxAverageAlbedoLUT;

    // Session-lifetime BLAS result memory (BLASMemoryPool.h): declared before the scene resources, whose BLASes and
    // candidate pins hold its ranges, and shut down only after their final Shutdown.
    BLASMemoryPool m_blasMemoryPool;
    // M5: opacity-micromap BLASes (pool memory, so declared after the pool; the scene resources point at it).
    OpacityMicromapCache m_opacityMicromaps;


    Matrix4 m_previousViewProjection{};
    Matrix4 m_previousView{};

    bool m_hasPreviousViewProjection = false;

    Matrix4 m_previousNrdView{};
    Matrix4 m_previousNrdProjection{};
    // L6: the previous Ray Tracing frame's DLSS jitter (pixels), for its NRD instances.
    float m_previousNrdJitter[2]{};

    bool m_hasPreviousNrdCamera = false;

    Vector3 m_previousShadowLightDirection{};
    float m_previousShadowLightAngularRadius = 0.0f;

    bool m_hasPreviousShadowLightDirection = false;

    Vector3 m_previousGILightColor{};

    float m_previousGILightIntensity = 0.0f;

    bool m_hasPreviousGILight = false;

    SceneLightTable m_previousGILocalLights{};
    // M3.5: the lighting revision m_previousGILocalLights holds (0 = unknown); equal revisions skip the comparison and copy.
    std::uint64_t m_previousGILightingRevision = 0;
    // Area lights (2026-12-23): the source textures and this frame's extension records (RendererAreaLights.cpp), uploaded after
    // the table (SceneLightBuffer::Record); empty without Area Lights.
    AreaLightTextures m_areaLightTextures;
    std::vector<GPULight> m_frameAreaExtension;
    // Builds m_frameAreaExtension for `table` (resolving and uploading source textures on first use).
    void BuildAreaLightExtension(ID3D12GraphicsCommandList* commandList, const SceneLightTable& table,
        const std::filesystem::path& textureRoot);
    // Custom sky SK-1/SK-2 (RendererPhysicalSky.cpp): a celestial texture (cached with the area textures, base luminance kept) and
    // the statistics computed from it, per texture, flipbook grid and limb darkening (recomputed when the texture is read again).
    const AreaLightTextures::Entry& ResolveCelestialTexture(ID3D12GraphicsCommandList* commandList, const RendererOptions& options,
        const std::string& relativePath);
    struct CelestialStatistics
    {
        std::shared_ptr<const std::vector<float>> luminance;
        std::vector<CelestialDisk::FrameStatistics> frames;
        double glowMean = 0.0;
    };
    std::map<std::string, CelestialStatistics> m_celestialStatistics;
    // A Directional Light's disk look for SkyAtmosphere's frame information (unstyled when it has neither a surface texture nor, for
    // the sun, limb darkening other than the default).
    SkyAtmosphere::FrameParameters::DiskStyle ResolveCelestialStyle(ID3D12GraphicsCommandList* commandList,
        const RendererOptions& options, const ResolvedCelestialBody& body, bool sun);
    // Custom sky SK-2: the sun owner's glow for the sky (none without a glow, a sun lighting the atmosphere or with ENGINE_SUN_GLOW=0).
    SkyAtmosphere::BakeInputs::Glow ResolveSunGlow(ID3D12GraphicsCommandList* commandList, const RendererOptions& options,
        const FrameLighting& frameLighting);
    bool m_meshLightsEnabled = true;
    // Test only (ENGINE_MESH_LIGHTS=reference): the Reference path tracer samples them too.
    bool m_meshLightsInReference = false;
    ComputePipeline m_referenceMeshLightCdfPipeline;
    std::uint32_t m_sceneLightPublicationFailureEpisodes = 0;

    // Verification only: records `count` lights into the scene light buffer in the current command list and returns the
    // address of their SceneLightConstants (0 on failure), for harnesses that drive passes directly.
    D3D12_GPU_VIRTUAL_ADDRESS UploadSceneLightsForTesting(const GPULight* lights, std::uint32_t count);
    bool m_hasPreviousGILocalLights = false;

    bool m_packagedRuntime = false;
    bool m_debugUIInitialized = false;
    bool m_commandContextInitialized = false;
    std::filesystem::path m_assetRoot;

    std::vector<EnvironmentAsset> m_availableEnvironments;

    size_t m_currentEnvironmentIndex = 0;

    RendererStatistics m_statistics{};
    RendererStatistics m_currentFrameStatistics{};
    // Occlusion culling (2026-11-30): ENGINE_GEOMETRY_CULLING (Renderer::ReadGeometryCullingSettings).
    enum class GeometryCullingMode : std::uint32_t
    {
        Off,
        Frustum,
        Occlusion,
        Automatic
    };
    GeometryCullingMode m_geometryCullingMode = GeometryCullingMode::Automatic;
    std::optional<GeometryCullingMode> m_geometryCullingModeForTesting;
    std::uint32_t m_occlusionMinimumDraws = 256;
    bool m_geometryCullingSettingsRead = false;
    bool m_geometryCullingAttempted = false;
    GeometryCulling m_geometryCulling;
    DisplacementPass m_displacementPass;
    bool m_displacementAttempted = false;

    // H1 (load hitches): a pass's pipelines prepared on the pipeline worker (RequestFirstUsePipelines) with a private shader
    // library, whose shaders the Renderer's adopts when the pass takes the pipelines at its first use.
    struct FirstUsePipelineJob
    {
        const char* key = nullptr;
        bool requested = false;
        bool taken = false;
        std::shared_ptr<ShaderLibrary> shaders;
    };

    // At the pass's first use: true when the job's pipelines are complete and may be adopted. A job still queued is cancelled
    // (the caller creates the pipelines as before); one being created is waited for, as its result is nearer than a new one.
    bool TakeFirstUsePipelines(FirstUsePipelineJob& job);
    void ReleaseFirstUsePipelineJobs();
    FirstUsePipelineJob m_displacementPipelineJob{"H1 displacement pipelines"};
    std::shared_ptr<DisplacementPass::PreparedPipelines> m_displacementPreparedPipelines;
    FirstUsePipelineJob m_forwardPipelineJob{"H1 forward transparency pipelines"};
    std::shared_ptr<ForwardTransparencyPass> m_forwardPreparedPipelines;
    // RendererOptions::displacement, latched once a frame (SelectMeshLevels).
    bool m_displacementEnabled = true;
    std::vector<PreparedDraw> m_geometryPrepared;
    std::vector<PreparedSlot> m_geometryPreparedSlots;
    // Optimization sweep t2-03: what each slot's drawn mesh's submeshes resolve to (RenderSlotView::GetSlotMaterial, a string
    // map lookup per submesh), kept between frames. An entry holds while its drawn mesh and that mesh's metadata stamp are the
    // same and the scene's binding journal lists no write to the slot; anything the journal cannot answer drops every entry.
    struct SlotMaterialEntry
    {
        const Mesh* mesh = nullptr;
        std::uint64_t metadataStamp = 0;
        std::vector<Material*> materials;
    };
    struct SlotMaterialCache
    {
        SceneIdentity scene{};
        std::uint64_t bindingSequence = 0;
        bool valid = false;
        std::vector<SlotMaterialEntry> entries;
        std::vector<RenderObjectID> written;
    };
    // The materials of `mesh`'s submeshes (in order) for `slot`, from the cache or resolved now.
    const std::vector<Material*>& ResolveSlotMaterials(const RenderSlotView& slots, std::size_t slot, const Mesh& mesh);
    void RefreshSlotMaterialCache(const Scene& scene, std::size_t slotCount);
    std::vector<GeometryCulling::Candidate> m_geometryCandidates;
    // The overlay depth prepass (RecordOverlayDepthDraws): its depth is the output's, unjittered.
    GeometryCulling m_overlayCulling;
    bool m_overlayCullingAttempted = false;
    // A draw waiting for its bucket; unmasked draws leave the material constants unused.
    struct OverlayDepthDraw
    {
        std::uint32_t slot = 0;
        SlotWorldBounds world{};
        const Mesh* mesh = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS objectConstants = 0;
        unsigned int variant = 0;
        bool mirrored = false;
        std::uint32_t materialConstants[2] = {};
        unsigned int firstIndex = 0;
        unsigned int indexCount = 0;
    };
    std::vector<OverlayDepthDraw> m_overlayDepthDraws;
    std::vector<GeometryCulling::Candidate> m_overlayCandidates;

    struct PendingRendererStatistics
    {
        RendererStatistics statistics{};

        bool valid = false;
    };

    PendingRendererStatistics m_pendingStatistics[GpuTimestampProfiler::FrameCount]{};

    // Asset editor stage 2 (build/asseteditors/stage2/DESIGN.md sections 1-2, 7): everything the renderer keeps per Scene. The
    // Level slot always exists; the AssetPreview slot only while an asset tab shows its Full view. m_scene is the active slot
    // (never null): every per-scene access goes through it. Per-view state (targets, histories, caches of the one view drawn
    // per frame) and device-wide state stay Renderer members.
    struct SceneSlotResources
    {
        explicit SceneSlotResources(SceneSlot slotIn) noexcept : slot(slotIn) {}
        SceneSlotResources(const SceneSlotResources&) = delete;
        SceneSlotResources& operator=(const SceneSlotResources&) = delete;

        const SceneSlot slot;
        // Stage 2 (D6): a preview slot whose acceleration structure build has not completed yet (renderable once the
        // completed fence reaches buildFence), and the fence of the last submission that read it.
        bool building = false;
        std::uint64_t buildFence = 0;
        std::uint64_t lastUsedFence = 0;
        // Stage 2 Studio lighting: ActiveEnvironment() is m_studioEnvironment while this slot is addressed.
        bool studioEnvironment = false;
        LightSamplingBuffer lightSamplingBuffer;
        // M4.1.1: the structures sampling m_scene->lightSamplingCacheTable (lighting revision m_scene->lightSamplingCacheRevision), updated
        // in place by incremental updates. Owned by the render thread; the background rebuild works on its own copy.
        std::shared_ptr<LightSamplingData> lightSamplingCache;
        std::uint64_t lightSamplingCacheRevision = 0;
        SceneLightTable lightSamplingCacheTable;
        // M4.1.1: identifies m_scene->lightSamplingCache's contents for the buffer (every build, update or adoption is new), since an
        // adopted rebuild holds different words for the same lighting revision.
        std::uint64_t lightSamplingPublication = 0;
        // M4.1.1: a full build of m_scene->lightSamplingRebuildTable on a worker, started while the structures hold lights an
        // incremental update moved to the wide pool. Adopted (brought up to date incrementally) when it completes.
        std::future<std::shared_ptr<LightSamplingData>> lightSamplingRebuild;
        SceneLightTable lightSamplingRebuildTable;
        // M5.6 O0: the light-sampling structures published this frame (null when none were), whatever their revision. ReSTIR
        // PT's ReGIR uses them when m_scene->lightSamplingCache is empty (revision 0, e.g. harness snapshots); ReSTIR DI keeps the
        // cache only, unchanged.
        std::shared_ptr<LightSamplingData> frameLightSamplingData;
        // M5.1 guard fix: the light count of the table the last recorded publication sampled (0 when that publication failed or
        // nothing was published). Unlike m_scene->lightSamplingCacheTable it is kept for every lighting revision, including revision 0
        // (content not identified), whose structures are rebuilt and published for exactly that frame's table.
        std::uint32_t lightSamplingPublishedLightCount = 0;
        bool lightSamplingFailing = false;
        std::shared_ptr<const FrameLighting> frameLightingCache;
        std::uint64_t frameLightingCacheRevision = 0;
        DirectionalLight frameLightingCacheSun;
        SceneLightingSettings frameLightingCacheSettings;
        std::optional<SunAtmosphere> frameLightingCacheAtmosphere;
        SceneInitializationAttempt sceneInitializationAttempt;
        std::uint64_t sceneResourceLifetime = 0;
        // Read for the scene's physics presentation; compared by m_scene->sceneResourceIdentity (ECS phase 9, 9h-2).
        const Scene* sceneResourceScene = nullptr;
        SceneIdentity sceneResourceIdentity = 0;
        std::uint64_t airStorageRetirements = 0;
        std::vector<SlotMeshLevel> slotMeshLevels;
        MeshLevelView meshLevelView;
        SceneIdentity meshLevelPixelsScene = 0;
        std::uint64_t meshLevelPixelsStructure = 0;
        std::uint64_t meshLevelPixelsSerial = 0;
        // Foliage wind (build/wind/RC_Brief.md): the sway of whole plants (CPU), the shared poses (GPU), this frame's wind and
        // whether a pose BLAS was refit (the TLAS then updates, so its instance bounds follow).
        WindSway windSway;
        WindPass windPass;
        WindAirSampler windAirSampler;
        std::optional<WindFrameRequest> windRequest;
        bool windRefit = false;
        const std::vector<Mesh*>* windMoved = nullptr;
        // A cache of what the slots present, so the const readers fill it too.
        mutable SlotTransformCache slotTransforms;
        std::vector<std::uint32_t> leveledSlots;
        SceneIdentity slotMeshLevelScene = 0;
        VoxelResidencyResources voxelResidency;
        AirField airField;
        // Optimization sweep t2-02: RecordPsrInPlaceReplacement's per-slot transforms, kept between frames so the array (9 MiB on
        // Foliage_DenseForest) is not allocated, zeroed and freed every frame.
        std::vector<PsrInPlaceReplacePass::ObjectTransform> psrTransforms;
        // Optimization sweep t3-04: what m_scene->psrTransforms was last built for (scene, structure, frame), and its slots whose
        // currentToPrevious was not the identity (they must be rebuilt next frame even when unchanged).
        SceneIdentity psrTransformsScene = 0;
        std::uint64_t psrTransformsStructure = 0;
        std::uint64_t psrTransformsSerial = 0;
        bool psrTransformsValid = false;
        std::vector<RenderObjectID> psrTransformsMoved;
        std::vector<RenderObjectID> psrTransformsDirty;
        // Optimization sweep t4-02: m_scene->psrTransforms on the GPU (a default-heap buffer the passes read instead of a 9 MiB upload-ring copy
        // every frame). Each frame copies only the entries its build changed while the buffer is current (it holds the previous frame's
        // array: the last upload was submitted); otherwise the whole array. A discarded or failed recording makes it not current.
        // Outgrown buffers wait for the last submission that may read them.
        Buffer psrTransformBuffer;
        std::size_t psrTransformCapacity = 0;
        bool psrTransformBufferCurrent = false;
        // The last submission's fence value when the buffer was last used (its tracked state is stale after a later submission).
        std::uint64_t psrTransformBufferSubmission = 0;
        std::vector<RetiredPsrTransformBuffer> retiredPsrTransformBuffers;
        std::optional<ReSTIRPTMaterialTier> sceneMaterialTierHint;
        std::uint64_t sceneMaterialTierHintRevision = 0;
        std::vector<ReSTIRPTInstanceTransform> restirPtTransforms;
        ReSTIRPTTransformExtract restirPtTransformExtract;
        std::array<StructuredBuffer, CommandContext::FrameCount> materialBuffers;
        std::array<UploadBuffer, CommandContext::FrameCount> materialUpload;
        std::array<std::unique_ptr<MaterialTableReplacement>, CommandContext::FrameCount> materialReplacements;
        std::shared_ptr<MaterialAdmissionState> materialAdmission;
        std::weak_ptr<const ProjectMaterialPreparationService::Candidate> invalidatedMaterialCandidate;
        std::vector<const Material*> publishedMaterialIdentities;
        // Memory expansion phase C: per-slot generations, slots free for reuse, and retired slots waiting for the frame queue.
        MaterialSlotTable materialSlots;
        MaterialTablePublication<CommandContext::FrameCount> materialPublication;
        // Masked materials (UpdateMaskedMaterials): the masked entries of the desired material table, the publication revision
        // they were read at, and a revision that changes only when the masked set does (0 while nothing is masked).
        std::vector<std::uint8_t> maskedMaterials;
        std::uint64_t maskedMaterialsPublicationRevision = 0;
        std::uint64_t maskedMaterialRevision = 0;
        // M5: the micromap cache revision the masked revision last followed, and whether the cache was initialized.
        std::uint64_t opacityMicromapRevisionSeen = 0;
        // P-17: the cache's full revision (OpacityMicromapCache::GetFullRevision) last seen.
        std::uint64_t opacityMicromapFullRevisionSeen = 0;
        // Retain no more distinct dependencies than the resource heap can describe.
        MaterialDependencyRetention<Texture::Dependency, CommandContext::FrameCount, ResourceDescriptorCapacity>
            materialDependencies;
        std::vector<TextureUploadEntry> preparedTextureUploads;
        RayTracingSceneResources rayTracingScene;
        bool geometryUpdateFailed = false;
        bool pendingGeometryTLASRefresh[2]{};
        // Many-light M2: the GPU scene light table every scene-light consumer reads.
        SceneLightBuffer sceneLightBuffer;
        // Emissive mesh lights (2026-12-05, MeshLights.h): the records and CDFs, and this frame's lights (appended to the scene
        // light buffer's table on Path Tracing frames; empty otherwise). ENGINE_MESH_LIGHTS=0 turns them off.
        MeshLightBuffer meshLightBuffer;
        MeshLightFrame frameMeshLights;
        bool meshLightsFailing = false;
        bool meshLightCdfFailureLogged = false;
        // Many-light M3: true while frames render without table lights (the scene light buffer or RTXDI's light data cannot hold
        // the table) or without RTXDI temporal reuse (RTXDI's light data cannot also hold the previous frame's lights). Logged
        // once when an episode starts and once when it ends; episodes are counted for tests.
        bool sceneLightPublicationFailing = false;
        SlotMaterialCache slotMaterialCache;
    };
    std::array<std::unique_ptr<SceneSlotResources>, SceneSlotCount> m_sceneSlots{
        std::make_unique<SceneSlotResources>(SceneSlot::Level)};
    SceneSlotResources* m_scene = m_sceneSlots[static_cast<std::size_t>(SceneSlot::Level)].get();
    // The slot whose view the per-view state (histories, caches, exposure) belongs to: the slot the last frame drew. A frame of
    // another slot runs the switch policy first (ActivateRenderedSceneSlot). Null after that slot was released.
    SceneSlotResources* m_renderedSlot = m_scene;
    std::uint64_t m_sceneSlotActivations = 0;
    struct RetiredSceneSlot
    {
        std::unique_ptr<SceneSlotResources> slot;
        std::uint64_t fence = 0;
    };
    std::vector<RetiredSceneSlot> m_retiredSceneSlots;
    // Points m_scene at a slot for one call (identity-addressed publications), restoring it afterwards.
    struct ActiveSlotScope
    {
        Renderer& renderer;
        SceneSlotResources* saved;
        ActiveSlotScope(Renderer& owner, SceneSlotResources* slot) noexcept : renderer(owner), saved(owner.m_scene)
        {
            if(slot)
            {
                owner.m_scene = slot;
            }
        }
        ~ActiveSlotScope()
        {
            renderer.m_scene = saved;
        }
        ActiveSlotScope(const ActiveSlotScope&) = delete;
        ActiveSlotScope& operator=(const ActiveSlotScope&) = delete;
    };
    SceneSlotResources* FindSceneSlot(SceneIdentity identity) noexcept;
    SceneSlotResources* FindSceneSlotByLifetime(std::uint64_t lifetime) noexcept;
    bool IsLiveSceneLifetime(std::uint64_t lifetime) const noexcept;
    bool PrepareSceneSlotObjects(SceneSlotResources& slot);
    // Releases every per-scene object of the addressed slot (GPU work that read it has completed).
    void ShutdownSceneSlotObjects(bool afterGPUDrain);
    void ActivateRenderedSceneSlot(SceneSlotResources& next);
    void ShutdownNonLevelSceneSlots();
    void DropGeometryUploads(std::uint64_t lifetime) noexcept;
};
