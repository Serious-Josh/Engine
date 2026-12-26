#pragma once

#include "Renderer/Passes/EditorMistPass.h"
#include "Renderer/Passes/PathTraceSpatialPass.h"
#include "Renderer/Passes/ToneMapPass.h"
#include "Renderer/RendererLightingMode.h"

#include <cstdint>
#include <optional>

class Renderer;
struct RendererOptions;

// Legacy reflection denoiser.
enum class ReflectionDenoiserMode
{
    Nrd,
    Native
};

// PS.2B: the effective rendering configuration of a frame, already resolved for its lighting mode
// (ResolveRenderingConfiguration). Every value here is what the renderer applies; values that do not
// apply to the mode hold their inactive defaults. Independent of DebugUI, the Editor and the project
// layer, so the Editor and the packaged runtime share it.
struct RenderingConfiguration
{
    RendererLightingMode lightingMode = RendererLightingMode::Legacy;
    // Final display mapping only. Existing is AgX.
    ToneMapOperator toneMapOperator = ToneMapOperator::Existing;

    // Legacy.
    ReflectionDenoiserMode reflectionDenoiser = ReflectionDenoiserMode::Nrd;
    bool contributionLimiter = true;
    bool rtgi = true;
    float rtgiContactAOStrength = 1.0f;
    float rtgiContactAORadius = 2.5f;
    // Ray Tracing mode L2: ray-traced sun shadows (High) instead of cascaded shadow maps.
    bool rayTracedSunShadows = false;

    // Path-traced modes: Path Tracing's quality and PSR, or Reference's fixed quality.
    PathTraceReferenceSettings pathTrace;

    // Path Tracing only (None / Off / defaults in the other modes).
    PathTraceDenoiserMode denoiser = PathTraceDenoiserMode::Off;
    PathTraceDenoiserVisualization denoiserVisualization{};
    PathTraceDenoiserStages denoiserStages{};
    bool cameraJitter = false;
    // Renderer::RenderScale order: 0 Native, 1 bilinear 75%, 2 DLSS 75%, 3 DLSS Quality, 4 Balanced, 5 Performance.
    int renderScaleIndex = 0;
    // The user asked for DLSS Super Resolution (normal, not diagnostic, DLSS).
    bool dlssRequested = false;
    // Path Tracing requests DLSS Ray Reconstruction on every frame (R-45; denoiser then holds RayReconstruction). The renderer
    // decides whether it is effective (Renderer::SetRayReconstructionRequested); without it Path Tracing is unavailable.
    bool rayReconstructionRequested = false;
    bool dlssInputPreparation = false;
    SharcSettings sharc{};
    // P-03: opted-in glass is path traced (Path Tracing and Reference; false in Legacy).
    bool pathTracedTransparency = false;
    // The project's toggle in every lighting mode: the shader compiler latches it at the first path-tracing compile.
    bool pathTracedTransparencyRequested = false;
    // Glass feature switches (Debug panel): RendererOptions::forwardMirror etc.
    bool forwardMirror = true;
    bool forwardDiffuseRay = true;
    bool forwardRefraction = true;
    bool forwardStableCache = true;
    bool forwardSmoothedRefraction = true;
    bool forwardSmoothedDiffuse = true;
    bool forwardMirrorCacheLighting = false;
    bool forwardMirrorCacheBounce = false;
    bool forwardThickRefraction = false;
    bool forwardFrostedDiffuseRay = false;
    bool forwardMultipleCopies = false;
    bool forwardMirrorAllTileLights = false;
    // Debug panel "Masked distant cutout" (RendererOptions::maskedDistantCutoutOverride).
    std::uint32_t maskedDistantCutoutOverride = 0;
    // RendererOptions::meshLevels, meshLevelBias, heavyFoliageLevelBias, foliageTriangleSize, meshLevelColors and triangleDensity.
    bool meshLevels = true;
    float meshLevelBias = 0.0f;
    // RendererOptions::displacement, displacementEdgePixels and displacementRayBudgetMegabytes.
    bool displacement = true;
    float displacementEdgePixels = 4.0f;
    std::uint32_t displacementRayBudgetMegabytes = 256;
    // Foliage wind: RendererOptions::windOrganic, windInorganic, windPromotedPlants and windPromotionThousands.
    bool windOrganic = true;
    bool windInorganic = true;
    std::uint32_t windPromotedPlants = 256;
    std::uint32_t windPromotionThousands = 2000;
    // MP6 feedback 2: RendererOptions::matterPoolCapacity.
    std::uint32_t matterPoolCapacity = 262144;
    float heavyFoliageLevelBias = 0.0f;
    int foliageTriangleSize = 0;
    bool meshLevelColors = false;
    bool triangleDensity = false;

    // R1.3: the volumetric fog's quality preset and resolution basis, in every lighting mode (RenderingSettings::volumetrics).
    AirMistQuality volumetricQuality = AirMistQuality::Medium;
    AirMistResolutionBasis volumetricResolutionBasis = AirMistResolutionBasis::Internal;

    bool operator==(const RenderingConfiguration&) const = default;
};

// Debug panel inputs outside the project model: development and diagnostic controls. Never saved.
// Mode rules for them are applied by ResolveRenderingConfiguration like everything else.
struct RenderingDiagnostics
{
    // 0 Native, 1 bilinear 75%, 2 DLSS 75%; superseded by DLSS Super Resolution.
    int diagnosticRenderScale = 0;
    bool dlssInputPreparation = false;
    PathTraceDenoiserStages denoiserStages{};
    // SHARC tuning; enabled comes from the settings.
    SharcSettings sharcTuning{};
    // Glass features (Debug panel, never saved): the mirror ray, the diffuse ray and refraction.
    bool forwardMirror = true;
    bool forwardDiffuseRay = true;
    bool forwardRefraction = true;
    bool forwardStableCache = true;
    bool forwardSmoothedRefraction = true;
    bool forwardSmoothedDiffuse = true;
    bool forwardMirrorCacheLighting = false;
    bool forwardMirrorCacheBounce = false;
    bool forwardThickRefraction = false;
    bool forwardFrostedDiffuseRay = false;
    bool forwardMultipleCopies = false;
    bool forwardMirrorAllTileLights = false;
    // Debug panel "Masked distant cutout" (RendererOptions::maskedDistantCutoutOverride).
    std::uint32_t maskedDistantCutoutOverride = 0;
    // Debug panel "Levels of detail", "Conifer needles", "Triangle size", "Color levels of detail" and "Triangle density".
    bool meshLevels = true;
    float heavyFoliageLevelBias = 0.0f;
    int foliageTriangleSize = 0;
    bool meshLevelColors = false;
    bool triangleDensity = false;

    // Reference quality requested by the Debug panel, whose quality sliders both path-traced modes share
    // until PS.2C. Absent: Reference's fixed internal quality.
    std::optional<PathTraceReferenceSettings> referenceQuality;
    // R-45: verification harnesses only (no panel control): Path Tracing's denoiser in place of Ray Reconstruction (Off
    // for the raw accumulation, or the Engine denoiser). Absent: Ray Reconstruction, the only product choice.
    std::optional<PathTraceDenoiserMode> pathTraceDenoiserForTesting;

    bool operator==(const RenderingDiagnostics&) const = default;
};

// Reference Path Tracer's fixed internal quality (1 spp, depth 3, roulette 3, target 65536; no PSR).
PathTraceReferenceSettings GetReferencePathTracerQuality();

// DLSS may be configured only in an active Path Tracing frame whose denoiser runs and is prepared, or (L6) in active Ray
// Tracing (Legacy) frames.
bool IsDlssConfigurationEligible(const RenderingConfiguration& configuration, RendererLightingMode activeMode,
    bool denoiserPreparing);

// Path Tracing with a denoiser is requested, but the mode or the denoiser is still preparing.
bool IsDlssPreparing(const RenderingConfiguration& configuration, RendererLightingMode activeMode,
    bool denoiserPreparing);

// The one application path of a configuration: its per-frame values into options.
void ApplyRenderingConfiguration(const RenderingConfiguration& configuration, Renderer& renderer,
    RendererOptions& options);

// The render scale, applied with the next scene resize. Eligibility and retry come from the caller's
// view of the renderer state (IsDlssConfigurationEligible).
void ApplyRenderScale(const RenderingConfiguration& configuration, Renderer& renderer, bool dlssEligible,
    bool dlssRetry);
