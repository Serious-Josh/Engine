#include "Renderer/RenderingConfiguration.h"

#include "Renderer/Renderer.h"
#include "Renderer/Shader/ShaderCompiler.h"

#include <algorithm>

void ApplyRenderingConfiguration(const RenderingConfiguration& configuration, Renderer& renderer,
    RendererOptions& options)
{
    options.lightingMode = configuration.lightingMode;
    options.toneMapOperator = configuration.toneMapOperator;

    options.reflectionDenoiser = configuration.reflectionDenoiser;
    options.contributionLimiter = configuration.contributionLimiter;
    options.enableRTGI = configuration.rtgi;
    options.rtgiContactAOStrength = configuration.rtgiContactAOStrength;
    options.rtgiContactAORadius = configuration.rtgiContactAORadius;
    options.rayTracedSunShadows = configuration.rayTracedSunShadows;

    options.pathTraceReference = configuration.pathTrace;
    options.sharc = configuration.sharc;
    options.forwardMirror = configuration.forwardMirror;
    options.forwardDiffuseRay = configuration.forwardDiffuseRay;
    options.forwardRefraction = configuration.forwardRefraction;
    options.forwardStableCache = configuration.forwardStableCache;
    options.forwardSmoothedRefraction = configuration.forwardSmoothedRefraction;
    options.forwardSmoothedDiffuse = configuration.forwardSmoothedDiffuse;
    options.forwardMirrorCacheLighting = configuration.forwardMirrorCacheLighting;
    options.forwardMirrorCacheBounce = configuration.forwardMirrorCacheBounce;
    options.forwardThickRefraction = configuration.forwardThickRefraction;
    options.forwardFrostedDiffuseRay = configuration.forwardFrostedDiffuseRay;
    options.forwardMultipleCopies = configuration.forwardMultipleCopies;
    options.forwardMirrorAllTileLights = configuration.forwardMirrorAllTileLights;
    options.maskedDistantCutoutOverride = configuration.maskedDistantCutoutOverride;
    options.meshLevelBias = configuration.meshLevelBias;
    options.displacement = configuration.displacement;
    options.displacementEdgePixels = configuration.displacementEdgePixels;
    options.displacementRayBudgetMegabytes = configuration.displacementRayBudgetMegabytes;
    options.windOrganic = configuration.windOrganic;
    options.windInorganic = configuration.windInorganic;
    options.windPromotedPlants = configuration.windPromotedPlants;
    options.windPromotionThousands = configuration.windPromotionThousands;
    options.matterPoolCapacity = configuration.matterPoolCapacity;
    options.meshLevels = configuration.meshLevels;
    options.meshLevelColors = configuration.meshLevelColors;
    options.triangleDensity = configuration.triangleDensity;
    options.heavyFoliageLevelBias = configuration.heavyFoliageLevelBias;
    options.foliageTriangleSize = configuration.foliageTriangleSize;
    options.pathTraceDenoiserMode = configuration.denoiser;
    options.pathTraceDenoiserStages = configuration.denoiserStages;
    options.pathTraceDenoiserVisualization = configuration.denoiserVisualization;
    options.pathTraceCameraJitter = configuration.cameraJitter;
    options.pathTracedTransparency = configuration.pathTracedTransparency;
    ShaderCompiler::RequestPathTracedTransparency(configuration.pathTracedTransparencyRequested);
    options.dlssInputPreparation = configuration.dlssInputPreparation;
}

void ApplyRenderScale(const RenderingConfiguration& configuration, Renderer& renderer, bool dlssEligible,
    bool dlssRetry)
{
    const int scale = std::clamp(configuration.renderScaleIndex, 0,
        static_cast<int>(Renderer::RenderScale::DlssPerformance));

    // RR.1D: the selection, applied by the same ResizeScene as the scale (the renderer keeps it apart from its effective state).
    renderer.SetRayReconstructionRequested(configuration.rayReconstructionRequested);
    renderer.SetRenderScale(static_cast<Renderer::RenderScale>(scale), dlssEligible, dlssRetry,
        configuration.dlssRequested);
}
