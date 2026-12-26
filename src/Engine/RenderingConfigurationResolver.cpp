#include "Engine/RenderingConfigurationResolver.h"
#include "Core/Log.h"
#include "Renderer/Shader/ShaderCompiler.h"

#include <algorithm>
#include <cstdlib>

namespace
{
    RendererLightingMode ToRendererLightingMode(ProjectLightingMode mode)
    {
        switch(mode)
        {
        case ProjectLightingMode::ReferencePathTracer:
            return RendererLightingMode::PathTracedReference;
        case ProjectLightingMode::PathTracing:
            return RendererLightingMode::PathTracedRasterPrimaryReSTIRPT;
        case ProjectLightingMode::Legacy:
        default:
            return RendererLightingMode::Legacy;
        }
    }

    ToneMapOperator ToToneMapOperator(ProjectToneMapper toneMapper)
    {
        return toneMapper == ProjectToneMapper::GT7 ? ToneMapOperator::GT7 : ToneMapOperator::Existing;
    }

    // Ray Tracing mode D8: NRD is the only reflection denoiser; a saved "native" still loads and resolves to NRD.
    ReflectionDenoiserMode ToReflectionDenoiser(ProjectReflectionDenoiser)
    {
        return ReflectionDenoiserMode::Nrd;
    }

    PathTraceDenoiserView ToDenoiserView(ProjectPathTraceDenoiserView view)
    {
        switch(view)
        {
        case ProjectPathTraceDenoiserView::Temporal:
            return PathTraceDenoiserView::TemporalRadiance;
        case ProjectPathTraceDenoiserView::Spatial:
            return PathTraceDenoiserView::SpatialRadiance;
        case ProjectPathTraceDenoiserView::SpatialTemporalDifference:
            return PathTraceDenoiserView::Difference;
        case ProjectPathTraceDenoiserView::EstimatedUncertainty:
            return PathTraceDenoiserView::Uncertainty;
        case ProjectPathTraceDenoiserView::HistoryLength:
            return PathTraceDenoiserView::History;
        case ProjectPathTraceDenoiserView::RawExtraction:
            return PathTraceDenoiserView::Raw;
        case ProjectPathTraceDenoiserView::Normal:
        default:
            return PathTraceDenoiserView::Normal;
        }
    }

    // Path Tracing's quality and PSR request; the renderer decides the effective PSR chain.
    PathTraceReferenceSettings ToPathTracingQuality(const PathTracingRenderingSettings& pathTracing)
    {
        PathTraceReferenceSettings quality;
        quality.samplesPerFrame = pathTracing.samplesPerFrame;
        quality.maxPathDepth = pathTracing.maxPathDepth;
        quality.russianRouletteDepth = pathTracing.rouletteFromDepth;
        quality.maxAccumulatedSamples = (std::max)(pathTracing.sampleTarget, pathTracing.samplesPerFrame);
        quality.primarySurfaceReplacementInPlace = pathTracing.psrMode != ProjectPsrMode::Off;
        quality.primarySurfaceReplacementChain = pathTracing.psrMode == ProjectPsrMode::SingleBounce ? 1u : 2u;

        return quality;
    }

    PathTraceReferenceSettings ToReferenceQuality(const RenderingDiagnostics& diagnostics)
    {
        PathTraceReferenceSettings quality = GetReferencePathTracerQuality();

        if(diagnostics.referenceQuality)
        {
            const PathTraceReferenceSettings& requested = *diagnostics.referenceQuality;
            quality.samplesPerFrame = requested.samplesPerFrame;
            quality.maxPathDepth = requested.maxPathDepth;
            quality.russianRouletteDepth = requested.russianRouletteDepth;
            quality.maxAccumulatedSamples = (std::max)(requested.maxAccumulatedSamples, requested.samplesPerFrame);
        }

        return quality;
    }

    // Path Tracing's denoiser views and stage isolation run only with the Engine denoiser, which Path Tracing presents
    // through on the frames Ray Reconstruction does not evaluate.
    PathTraceDenoiserVisualization ToDenoiserVisualization(const PathTracingRenderingSettings& pathTracing)
    {
        PathTraceDenoiserVisualization visualization;
        visualization.view = ToDenoiserView(pathTracing.denoiserView);
        visualization.signal = pathTracing.denoiserSignal == ProjectPathTraceDenoiserSignal::Specular ? 1u : 0u;
        visualization.exposureStops = pathTracing.viewExposureStops;
        visualization.differenceAmplification = pathTracing.differenceAmplification;
        visualization.uncertaintyFloorLog10 = pathTracing.uncertaintyFloorLog10;

        return visualization;
    }

    // Renderer::RenderScale: DLSS Super Resolution's presets follow the three diagnostic scales.
    int ToRenderScaleIndex(const PathTracingRenderingSettings& pathTracing, const RenderingDiagnostics& diagnostics)
    {
        if(!pathTracing.dlss)
        {
            return std::clamp(diagnostics.diagnosticRenderScale, 0, 2);
        }

        switch(pathTracing.dlssQuality)
        {
        case ProjectDlssQuality::Balanced:
            return 4;
        case ProjectDlssQuality::Performance:
            return 5;
        case ProjectDlssQuality::Quality:
        default:
            return 3;
        }
    }
}

RenderingConfiguration ResolveRenderingConfiguration(const RenderingSettings& settings,
    const RenderingDiagnostics& diagnostics)
{
    const PathTracingRenderingSettings& pathTracing = settings.pathTracing;
    // Path Tracing is the hybrid (RTXDI direct light, ReSTIR GI and the bounce kernel; Josh, 2026-12-02), whatever estimator
    // an older project saved: the renderer's ReSTIR PT mode runs it.
    const RendererLightingMode mode = ToRendererLightingMode(settings.lightingMode);

    const bool isPathTracing = IsRasterPrimaryReSTIRMode(mode);
    const bool isReference = mode == RendererLightingMode::PathTracedReference;

    RenderingConfiguration configuration;
    configuration.lightingMode = mode;
    configuration.toneMapOperator = ToToneMapOperator(settings.toneMapper);

    // R1.3: the fog pass is mode-independent, so its settings reach every frame unchanged.
    switch(settings.volumetrics.quality)
    {
    case ProjectVolumetricQuality::Low:
        configuration.volumetricQuality = AirMistQuality::Low;
        break;
    case ProjectVolumetricQuality::High:
        configuration.volumetricQuality = AirMistQuality::High;
        break;
    case ProjectVolumetricQuality::Medium:
    default:
        configuration.volumetricQuality = AirMistQuality::Medium;
        break;
    }

    configuration.volumetricResolutionBasis = settings.volumetrics.resolutionBasis == ProjectVolumetricResolutionBasis::Output ?
        AirMistResolutionBasis::Output : AirMistResolutionBasis::Internal;

    // The Legacy values reach every frame, as before; the renderer applies them to Legacy lighting only.
    configuration.reflectionDenoiser = ToReflectionDenoiser(settings.legacy.reflectionDenoiser);
    configuration.contributionLimiter = settings.legacy.contributionLimiter;
    configuration.rtgi = settings.legacy.rtgi;
    configuration.rtgiContactAOStrength = settings.legacy.rtgiContactAOStrength;
    configuration.rtgiContactAORadius = settings.legacy.rtgiContactAORadius;
    configuration.rayTracedSunShadows = settings.legacy.rayTracedSunShadows;

    // Legacy frames carry Path Tracing's quality unused, so returning to Path Tracing changes nothing.
    configuration.pathTrace = isReference ? ToReferenceQuality(diagnostics) : ToPathTracingQuality(pathTracing);

    // Stage isolation is applied whenever it changes (a change discards denoiser history), in every mode.
    configuration.denoiserStages = diagnostics.denoiserStages;
    configuration.dlssRequested = pathTracing.dlss;
    configuration.dlssInputPreparation = diagnostics.dlssInputPreparation;

    configuration.sharc = diagnostics.sharcTuning;
    configuration.forwardMirror = diagnostics.forwardMirror;
    configuration.forwardDiffuseRay = diagnostics.forwardDiffuseRay;
    configuration.forwardRefraction = diagnostics.forwardRefraction;
    configuration.forwardStableCache = diagnostics.forwardStableCache;
    configuration.forwardSmoothedRefraction = diagnostics.forwardSmoothedRefraction;
    configuration.forwardSmoothedDiffuse = diagnostics.forwardSmoothedDiffuse;
    configuration.forwardMirrorCacheLighting = diagnostics.forwardMirrorCacheLighting;
    configuration.forwardMirrorCacheBounce = diagnostics.forwardMirrorCacheBounce;
    configuration.forwardThickRefraction = diagnostics.forwardThickRefraction;
    configuration.forwardFrostedDiffuseRay = diagnostics.forwardFrostedDiffuseRay;
    configuration.forwardMultipleCopies = diagnostics.forwardMultipleCopies;
    configuration.forwardMirrorAllTileLights = diagnostics.forwardMirrorAllTileLights;
    configuration.maskedDistantCutoutOverride = diagnostics.maskedDistantCutoutOverride;
    configuration.meshLevelBias = settings.levelsOfDetail.bias;
    // Close-range displacement quality: Off = parallax only; Low / Medium / High = 6 / 4 / 3 pixel edges.
    configuration.displacement = settings.displacement.quality != ProjectDisplacementQuality::Off;
    configuration.displacementEdgePixels = DisplacementRenderingSettings::EdgePixels(settings.displacement.quality);
    configuration.displacementRayBudgetMegabytes = settings.displacement.rayTracingBudgetMegabytes;
    // Foliage wind: which objects it moves (Features), and how many of the nearest plants get poses of their own, within a
    // triangle budget.
    configuration.windOrganic = settings.wind.movement == ProjectWindMovement::Organic ||
        settings.wind.movement == ProjectWindMovement::All;
    configuration.windInorganic = settings.wind.movement == ProjectWindMovement::Inorganic ||
        settings.wind.movement == ProjectWindMovement::All;
    configuration.windPromotedPlants = settings.wind.promotedPlants;
    configuration.windPromotionThousands = settings.wind.promotionThousands;
    configuration.matterPoolCapacity = settings.matter.poolCapacity;
    configuration.meshLevels = diagnostics.meshLevels;
    configuration.meshLevelColors = diagnostics.meshLevelColors;
    configuration.triangleDensity = diagnostics.triangleDensity;
    configuration.heavyFoliageLevelBias = diagnostics.heavyFoliageLevelBias;
    configuration.foliageTriangleSize = diagnostics.foliageTriangleSize;
    // M5.1: ReSTIR PT Enhanced runs without SHARC (and without PSR; the renderer ignores its PSR request).
    configuration.sharc.enabled = isPathTracing && mode != RendererLightingMode::PathTracedRasterPrimaryReSTIRPT &&
        pathTracing.sharc;
    // P-03: the project's path-traced transparency reaches both path-traced modes (Reference is the ground truth).
    configuration.pathTracedTransparency = (isPathTracing || isReference) && pathTracing.pathTracedTransparency;
    configuration.pathTracedTransparencyRequested = pathTracing.pathTracedTransparency;
    // Before any preparation this configuration starts: the shader compiler latches it at the first path-tracing compile.
    ShaderCompiler::RequestPathTracedTransparency(pathTracing.pathTracedTransparency);
    // The working color space is latched at startup (LatchWorkingColorSpace); a resolve records the request only.
    ColorSpace::Request(ToWorkingColorSpace(settings.workingColorSpace));

    if(isPathTracing)
    {
        // R-45 (Josh, 2026-12-20): Path Tracing is denoised by DLSS Ray Reconstruction only; the renderer makes Path Tracing
        // unavailable (and renders Ray Tracing) where Ray Reconstruction is unavailable or fails.
        // Verification harnesses alone may replace it (RenderingDiagnostics::pathTraceDenoiserForTesting; no setting or
        // panel reaches it): Off for the raw accumulation, or the Engine denoiser.
        configuration.denoiser = diagnostics.pathTraceDenoiserForTesting.value_or(PathTraceDenoiserMode::RayReconstruction);
        configuration.rayReconstructionRequested = configuration.denoiser == PathTraceDenoiserMode::RayReconstruction;
        configuration.denoiserVisualization = ToDenoiserVisualization(pathTracing);
        configuration.cameraJitter = pathTracing.cameraJitter;
        configuration.renderScaleIndex = ToRenderScaleIndex(pathTracing, diagnostics);
    }
    else if(mode == RendererLightingMode::Legacy)
    {
        // Ray Tracing mode L6 (D6): the project's DLSS Super Resolution and quality, never Ray Reconstruction (its NRD
        // denoisers stay); DLSS jitters the camera itself.
        configuration.renderScaleIndex = pathTracing.dlss ? ToRenderScaleIndex(pathTracing, diagnostics) : 0;
    }

    return configuration;
}

WorkingColorSpace ToWorkingColorSpace(ProjectWorkingColorSpace space)
{
    return space == ProjectWorkingColorSpace::Rec2020 ? WorkingColorSpace::Rec2020 : WorkingColorSpace::Rec709;
}

WorkingColorSpace LatchWorkingColorSpace(const RenderingSettings& settings)
{
    const bool latched = ColorSpace::Latched();
    ColorSpace::Request(ToWorkingColorSpace(settings.workingColorSpace));
    const WorkingColorSpace space = ColorSpace::Latch();

    if(!latched)
    {
        Log::Info(std::string("Working color space: ") + ColorSpace::DisplayName(space) +
            (space != ColorSpace::Requested() ? " (ENGINE_WORKING_COLOR_SPACE overrides the project's setting)" : "") + ".");
    }
    else if(space != ColorSpace::Requested() && !std::getenv("ENGINE_WORKING_COLOR_SPACE"))
    {
        Log::Info(std::string("Working color space: ") + ColorSpace::DisplayName(ColorSpace::Requested()) +
            " applies from the next launch; this run keeps " + ColorSpace::DisplayName(space) + ".");
    }

    return space;
}

bool IsFrameGenerationRequested(const RenderingSettings& settings)
{
    return settings.frameGeneration.enabled;
}

ReflexMode ResolveReflexMode(const RenderingSettings& settings)
{
    if(IsFrameGenerationRequested(settings))
    {
        return ReflexMode::On;
    }

    switch(settings.latency.reflex)
    {
    case ProjectReflexMode::On:
        return ReflexMode::On;
    case ProjectReflexMode::OnBoost:
        return ReflexMode::OnBoost;
    case ProjectReflexMode::Off:
    default:
        return ReflexMode::Off;
    }
}
