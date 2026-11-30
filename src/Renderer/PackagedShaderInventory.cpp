#include "Renderer/PackagedShaderInventory.h"

#include "Renderer/Passes/PathTraceReferencePass.h"

#include <iterator>

namespace
{
    using Feature = PackagedShaderFeature;
    constexpr ShaderStage Vertex = ShaderStage::Vertex;
    constexpr ShaderStage Pixel = ShaderStage::Pixel;
    constexpr ShaderStage Compute = ShaderStage::Compute;

    // Each pass's ShaderDescription, by feature. A pass that loads a new entry point adds its row here.
    constexpr PackagedShaderEntry kShaders[] = {
        // Core raster, exposure, tone mapping and the material preview.
        {"BRDFIntegration.hlsl", "VSMain", Vertex, Feature::Core},
        {"BRDFIntegration.hlsl", "PSMain", Pixel, Feature::Core},
        {"DeferredLighting.hlsl", "VSMain", Vertex, Feature::Core},
        {"DeferredLighting.hlsl", "PSMain", Pixel, Feature::Core},
        // ECS phase 9 (9b-4): the lookup tables' record fix-up (residency candidates' and material publications' table copies).
        {"RayTracingRecordFixup.hlsl", "main", Compute, Feature::Core},
        {"DiffuseIrradiance.hlsl", "VSMain", Vertex, Feature::Core},
        {"DiffuseIrradiance.hlsl", "PSMain", Pixel, Feature::Core},
        {"EnvironmentMip.hlsl", "VSMain", Vertex, Feature::Core},
        {"EnvironmentMip.hlsl", "PSMain", Pixel, Feature::Core},
        {"EquirectangularToCubemap.hlsl", "VSMain", Vertex, Feature::Core},
        {"EquirectangularToCubemap.hlsl", "PSMain", Pixel, Feature::Core},
        {"GGXAverageAlbedo.hlsl", "VSMain", Vertex, Feature::Core},
        {"GGXAverageAlbedo.hlsl", "PSMain", Pixel, Feature::Core},
        {"GGXMultiscatterIrradiance.hlsl", "VSMain", Vertex, Feature::Core},
        {"GGXMultiscatterIrradiance.hlsl", "PSMain", Pixel, Feature::Core},
        {"SelectionMask.hlsl", "VSMain", Vertex, Feature::Core},
        {"SelectionMask.hlsl", "PSMain", Pixel, Feature::Core},
        {"ToneMap.hlsl", "VSMain", Vertex, Feature::Core},
        {"ToneMap.hlsl", "PSMain", Pixel, Feature::Core},
        {"Triangle.hlsl", "VSMain", Vertex, Feature::Core},
        {"Triangle.hlsl", "PSMain", Pixel, Feature::Core},
        // Parallax materials' G-buffer pixel shader (Renderer::InitializeParallaxGeometryPipeline).
        {"Triangle.hlsl", "PSMainParallax", Pixel, Feature::Core},
        // Occlusion culling (2026-11-30): GPU-driven G-buffer draws with two-pass Hi-Z occlusion culling (GeometryCulling).
        {"GeometryCulling.hlsl", "TestFirst", Compute, Feature::Core},
        {"GeometryCulling.hlsl", "TestSecond", Compute, Feature::Core},
        {"GeometryCulling.hlsl", "Compact", Compute, Feature::Core},
        {"GeometryCulling.hlsl", "HiZFirst", Compute, Feature::Core},
        {"GeometryCulling.hlsl", "HiZDown", Compute, Feature::Core},
        {"AutoExposure.hlsl", "CSClear", Compute, Feature::Core},
        {"AutoExposure.hlsl", "CSHistogram", Compute, Feature::Core},
        {"AutoExposure.hlsl", "CSAdapt", Compute, Feature::Core},
        // Physical sky S1: SkyAtmosphere's passes, created at every renderer initialization (EngineRuntime included).
        {"SkyAtmosphere.hlsl", "CSTransmittance", Compute, Feature::Core},
        {"SkyAtmosphere.hlsl", "CSMultipleScattering", Compute, Feature::Core},
        {"SkyAtmosphere.hlsl", "CSEnvironment", Compute, Feature::Core},
        {"SkyAtmosphere.hlsl", "CSImportanceRows", Compute, Feature::Core},
        {"SkyAtmosphere.hlsl", "CSImportanceMarginal", Compute, Feature::Core},
        {"SkyAtmosphere.hlsl", "CSSkyView", Compute, Feature::Core},
        {"SkyAtmosphere.hlsl", "CSAerialPerspective", Compute, Feature::Core},
        {"SkyAerialPerspective.hlsl", "VSComposite", Vertex, Feature::Core},
        {"SkyAerialPerspective.hlsl", "PSComposite", Pixel, Feature::Core},
        // Physical sky S5: clouds.
        {"SkyAtmosphere.hlsl", "CSCloudShapeNoise", Compute, Feature::Core},
        {"SkyAtmosphere.hlsl", "CSCloudDetailNoise", Compute, Feature::Core},
        {"SkyAtmosphere.hlsl", "CSCloudAmbient", Compute, Feature::Core},
        {"SkyAtmosphere.hlsl", "CSCloudEnvironment", Compute, Feature::Core},
        {"SkyAtmosphere.hlsl", "CSCloudShadow", Compute, Feature::Core},
        {"SkyAtmosphere.hlsl", "CSCloudTrace", Compute, Feature::Core},
        {"SkyAtmosphere.hlsl", "CSCloudReproject", Compute, Feature::Core},
        {"SkyCloudComposite.hlsl", "VSComposite", Vertex, Feature::Core},
        {"SkyCloudComposite.hlsl", "PSComposite", Pixel, Feature::Core},
        {"SkyDiffuseIrradiance.hlsl", "VSMain", Vertex, Feature::Core},
        {"SkyDiffuseIrradiance.hlsl", "PSMain", Pixel, Feature::Core},
        {"SkyEquirectangularToCubemap.hlsl", "VSMain", Vertex, Feature::Core},
        {"SkyEquirectangularToCubemap.hlsl", "PSMain", Pixel, Feature::Core},
        {"SkyGGXMultiscatterIrradiance.hlsl", "VSMain", Vertex, Feature::Core},
        {"SkyGGXMultiscatterIrradiance.hlsl", "PSMain", Pixel, Feature::Core},
        {"MaterialPreview.hlsl", "SphereVS", Vertex, Feature::Core},
        {"MaterialPreview.hlsl", "LightingVS", Vertex, Feature::Core},
        {"MaterialPreview.hlsl", "SpherePS", Pixel, Feature::Core},
        {"MaterialPreview.hlsl", "LightingPS", Pixel, Feature::Core},
        {"DisplacementIndices.hlsl", "CSMain", Compute, Feature::Core},
        {"DisplacementVertices.hlsl", "CSMain", Compute, Feature::Core},

        // Legacy lighting's denoisers and resolves.
        {"AODenoise.hlsl", "CSMain", Compute, Feature::Legacy},
        {"AOResolve.hlsl", "CSMain", Compute, Feature::Legacy},
        {"AOTemporal.hlsl", "CSMain", Compute, Feature::Legacy},
        {"GISignedCorrection.hlsl", "CSMain", Compute, Feature::Legacy},
        {"GISignedReconstruct.hlsl", "CSMain", Compute, Feature::Legacy},
        {"GISpatialDenoise.hlsl", "CSMain", Compute, Feature::Legacy},
        {"NrdDiffuseResolve.hlsl", "CSMain", Compute, Feature::Legacy},
        {"NrdGIPrepare.hlsl", "CSMain", Compute, Feature::Legacy},
        {"NrdReflectionPrepare.hlsl", "CSMain", Compute, Feature::Legacy},
        {"NrdReflectionResolve.hlsl", "CSMain", Compute, Feature::Legacy},
        {"RayTracedReflectionsDenoise.hlsl", "CSMain", Compute, Feature::Legacy},
        {"RayTracedReflectionTemporal.hlsl", "CSMain", Compute, Feature::Legacy},
        {"ReflectionContributionLimit.hlsl", "CSMain", Compute, Feature::Legacy},
        {"ShadowDenoise.hlsl", "CSMain", Compute, Feature::Legacy},

        // The Engine denoiser (PathTraceTemporalPass, PathTraceSpatialPass) and NrdPathTracePreparePass.
        {"PathTraceTemporal.hlsl", "CSMain", Compute, Feature::PathTraceDenoiser},
        {"PathTraceSpatial.hlsl", "CSMain", Compute, Feature::PathTraceDenoiser},
        {"PathTraceSpatial.hlsl", "CSDiagnostic", Compute, Feature::PathTraceDenoiser},
        {"PathTraceSpatialAtrous.hlsl", "CSFirst", Compute, Feature::PathTraceDenoiser},
        {"PathTraceSpatialAtrous.hlsl", "CSFirstPresent", Compute, Feature::PathTraceDenoiser},
        {"PathTraceSpatialAtrous.hlsl", "CSSecond", Compute, Feature::PathTraceDenoiser},
        {"PathTraceSpatialAtrous.hlsl", "CSFirstPresentDiagnostic", Compute, Feature::PathTraceDenoiser},
        {"PathTraceSpatialAtrous.hlsl", "CSSecondDiagnostic", Compute, Feature::PathTraceDenoiser},
        {"NrdPathTracePrepare.hlsl", "CSPrepare", Compute, Feature::PathTraceDenoiser},
        {"NrdPathTracePrepare.hlsl", "CSResolve", Compute, Feature::PathTraceDenoiser},
        {"NrdPathTracePrepare.hlsl", "CSResolveDenoised", Compute, Feature::PathTraceDenoiser},
        {"NrdPathTracePrepare.hlsl", "CSPrepareRelax", Compute, Feature::PathTraceDenoiser},
        {"NrdPathTracePrepare.hlsl", "CSResolveRelax", Compute, Feature::PathTraceDenoiser},
        {"NrdPathTracePrepare.hlsl", "CSResolveDenoisedRelax", Compute, Feature::PathTraceDenoiser},
        {"NrdPathTracePrepare.hlsl", "CSResolveRelaxSignalView", Compute, Feature::PathTraceDenoiser},
        {"NrdPathTracePrepare.hlsl", "CSPrepareHybrid", Compute, Feature::PathTraceDenoiser},
        {"NrdPathTracePrepare.hlsl", "CSResolveDenoisedHybrid", Compute, Feature::PathTraceDenoiser},
        // M4.3.5: ReGIR presampling (Renderer::PrepareReGIRFrame), on by default with the ReSTIR DI ReGIR permutations.
        {"ReGIRPresample.hlsl", "main", Compute, Feature::PathTracing},

        // PresentationResolvePass (its SHARC spatial diagnostic pixel shader is a compile-time diagnostic, never packaged).
        {"PresentationResolve.hlsl", "VSMain", Vertex, Feature::Presentation},
        {"PresentationResolve.hlsl", "PSMain", Pixel, Feature::Presentation},

        // PSR: PsrInPlaceReplacePass (PsrInPlaceReplaceK2 is the two-bounce pixel shader) and the PSR variants of the
        // Engine denoiser and NRD preparation passes, created by Renderer::PreparePsrAuxiliary on the pipeline worker.
        {"PsrInPlaceReplace.hlsl", "VSMain", Vertex, Feature::PrimarySurfaceReplacement},
        {"PsrInPlaceReplace.hlsl", "PSMain", Pixel, Feature::PrimarySurfaceReplacement},
        {"PsrInPlaceReplaceK2.hlsl", "PSMain", Pixel, Feature::PrimarySurfaceReplacement},
        {"PathTraceTemporalPsr.hlsl", "CSMain", Compute, Feature::PrimarySurfaceReplacement},
        {"PathTraceSpatialAtrousPsr.hlsl", "CSFirst", Compute, Feature::PrimarySurfaceReplacement},
        {"PathTraceSpatialAtrousPsr.hlsl", "CSFirstPresent", Compute, Feature::PrimarySurfaceReplacement},
        {"PathTraceSpatialAtrousPsr.hlsl", "CSSecond", Compute, Feature::PrimarySurfaceReplacement},
        {"PathTraceSpatialAtrousPsr.hlsl", "CSFirstPresentDiagnostic", Compute, Feature::PrimarySurfaceReplacement},
        {"PathTraceSpatialAtrousPsr.hlsl", "CSSecondDiagnostic", Compute, Feature::PrimarySurfaceReplacement},
        {"NrdPathTracePreparePsr.hlsl", "CSPrepare", Compute, Feature::PrimarySurfaceReplacement},
        {"NrdPathTracePreparePsr.hlsl", "CSResolve", Compute, Feature::PrimarySurfaceReplacement},
        {"NrdPathTracePreparePsr.hlsl", "CSResolveDenoised", Compute, Feature::PrimarySurfaceReplacement},
        {"NrdPathTracePreparePsr.hlsl", "CSPrepareRelax", Compute, Feature::PrimarySurfaceReplacement},
        {"NrdPathTracePreparePsr.hlsl", "CSResolveRelax", Compute, Feature::PrimarySurfaceReplacement},
        {"NrdPathTracePreparePsr.hlsl", "CSResolveDenoisedRelax", Compute, Feature::PrimarySurfaceReplacement},
        {"NrdPathTracePreparePsr.hlsl", "CSPrepareHybrid", Compute, Feature::PrimarySurfaceReplacement},
        {"NrdPathTracePreparePsr.hlsl", "CSResolveDenoisedHybrid", Compute, Feature::PrimarySurfaceReplacement},

        // SHARC: NVIDIA SHARC's clear, resolve, statistics and region invalidation passes (SharcCache::EnsurePipelines),
        // cooked as DXIL. SharcCache creates all six or none, so a missing row turns SHARC (and PSR, which renders on the
        // PSR + SHARC path) off in packaged games: keep this list in step with EnsurePipelines.
        {"SharcNv/SharcNvResolve.hlsl", "CSClear", Compute, Feature::Sharc},
        {"SharcNv/SharcNvResolve.hlsl", "CSClearStatistics", Compute, Feature::Sharc},
        {"SharcNv/SharcNvResolve.hlsl", "CSAccumulationStatistics", Compute, Feature::Sharc},
        {"SharcNv/SharcNvResolve.hlsl", "CSResolve", Compute, Feature::Sharc},
        {"SharcNv/SharcNvResolve.hlsl", "CSResolvedStatistics", Compute, Feature::Sharc},
        {"SharcNv/SharcNvResolve.hlsl", "CSInvalidateRegions", Compute, Feature::Sharc},

        // DLSS: the input preparation every DLSS frame records (Renderer::RecordRenderFrame, DlssInputPreparationPass).
        {"DlssInputPreparation.hlsl", "CSMain", Compute, Feature::Dlss},

        // Cooked-game port: DLSS Ray Reconstruction's input preparation (RrInputPreparationPass) and its PSR variant.
        {"RrInputPreparation.hlsl", "CSMain", Compute, Feature::RayReconstruction},
        {"RrInputPreparationPsr.hlsl", "CSMain", Compute, Feature::RayReconstruction},

        // Cooked-game port: ReSTIR PT Enhanced's production pipelines (ReSTIRPTPass's PipelineSources and
        // TierPipelineSources rows marked production): the base tier, the OpenPBR layered tier, then (POM B2) the
        // parallax and layered parallax tiers, and the SHARC twins of its kernels. Keep these in step with those
        // tables: a missing row makes ReSTIR PT unavailable in packaged games.
        {"ReSTIRPT/RestirPtInitialReGIRLightBounce.hlsl", "RestirPtInitialCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitialReGIR.hlsl", "RestirPtInitialCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitial.hlsl", "RestirPtInitialCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitial.hlsl", "RestirPtSpatialPairsCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitial.hlsl", "RestirPtSpatialResampleCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtLightTiles.hlsl", "main", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtReGIRLights.hlsl", "main", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitialReGIRLightBounceLayered.hlsl", "RestirPtInitialCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitialReGIRLayered.hlsl", "RestirPtInitialCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitialLayered.hlsl", "RestirPtInitialCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitialLayered.hlsl", "RestirPtSpatialPairsCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitialLayered.hlsl", "RestirPtSpatialResampleCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitialReGIRLightBounceRelief.hlsl", "RestirPtInitialCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitialReGIRRelief.hlsl", "RestirPtInitialCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitialRelief.hlsl", "RestirPtInitialCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitialRelief.hlsl", "RestirPtSpatialPairsCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitialRelief.hlsl", "RestirPtSpatialResampleCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitialReGIRLightBounceLayeredRelief.hlsl", "RestirPtInitialCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitialReGIRLayeredRelief.hlsl", "RestirPtInitialCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitialLayeredRelief.hlsl", "RestirPtInitialCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitialLayeredRelief.hlsl", "RestirPtSpatialPairsCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitialLayeredRelief.hlsl", "RestirPtSpatialResampleCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitialReGIRLightBounceSharc.hlsl", "RestirPtInitialCS", Compute, Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialReGIRSharc.hlsl", "RestirPtInitialCS", Compute, Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialSharc.hlsl", "RestirPtInitialCS", Compute, Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialSharc.hlsl", "RestirPtSpatialPairsCS", Compute, Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialSharc.hlsl", "RestirPtSpatialResampleCS", Compute, Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialReGIRLightBounceLayeredSharc.hlsl", "RestirPtInitialCS", Compute,
            Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialReGIRLayeredSharc.hlsl", "RestirPtInitialCS", Compute, Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialLayeredSharc.hlsl", "RestirPtInitialCS", Compute, Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialLayeredSharc.hlsl", "RestirPtSpatialPairsCS", Compute, Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialLayeredSharc.hlsl", "RestirPtSpatialResampleCS", Compute, Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialReGIRLightBounceReliefSharc.hlsl", "RestirPtInitialCS", Compute,
            Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialReGIRReliefSharc.hlsl", "RestirPtInitialCS", Compute, Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialReliefSharc.hlsl", "RestirPtInitialCS", Compute, Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialReliefSharc.hlsl", "RestirPtSpatialPairsCS", Compute, Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialReliefSharc.hlsl", "RestirPtSpatialResampleCS", Compute, Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialReGIRLightBounceLayeredReliefSharc.hlsl", "RestirPtInitialCS", Compute,
            Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialReGIRLayeredReliefSharc.hlsl", "RestirPtInitialCS", Compute, Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialLayeredReliefSharc.hlsl", "RestirPtInitialCS", Compute, Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialLayeredReliefSharc.hlsl", "RestirPtSpatialPairsCS", Compute, Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialLayeredReliefSharc.hlsl", "RestirPtSpatialResampleCS", Compute,
            Feature::ReSTIRPTSharc},

        // R1.2b: EditorMistPass's haze core (Initialize) and its production Gaussian filter (EnsureFilterPipeline). The mist
        // stages (EnsureMistPipelines) are Feature::Air below; the froxel diagnostics stay unpackaged.
        {"EditorMist.hlsl", "CSRaymarchAtmosphere", Compute, Feature::Volumetrics},
        {"EditorMist.hlsl", "CSRaymarchAtmosphereBounded", Compute, Feature::Volumetrics},
        {"EditorMist.hlsl", "CSFilterIntegrated", Compute, Feature::Volumetrics},
        {"EditorMist.hlsl", "VSComposite", Vertex, Feature::Volumetrics},
        {"EditorMist.hlsl", "PSComposite", Pixel, Feature::Volumetrics},
        // R1.5b: the AIR simulation (Feature::Air, cooked only when the startup scene requests AIR). AirField::Initialize creates the
        // field, solver, mist, mist flux and moving-solid kernels; AirPressure::EnsurePipelines its 34 (eagerly when packaged).
        {"AirField.hlsl", "CSInitializeVelocity", Compute, Feature::Air},
        {"AirField.hlsl", "CSBuildObstacles", Compute, Feature::Air},
        {"AirField.hlsl", "CSBuildPieces", Compute, Feature::Air},
        {"AirField.hlsl", "CSBuildApertures", Compute, Feature::Air},
        {"AirSolver.hlsl", "CSStepOpen", Compute, Feature::Air},
        {"AirSolver.hlsl", "CSStepSplit", Compute, Feature::Air},
        {"AirSolver.hlsl", "CSPrepareSplit", Compute, Feature::Air},
        {"AirSolver.hlsl", "CSResetSplit", Compute, Feature::Air},
        {"AirSolver.hlsl", "CSResetActivity", Compute, Feature::Air},
        {"AirSolver.hlsl", "CSZeroVelocity", Compute, Feature::Air},
        {"AirSolver.hlsl", "CSMotorVisibility", Compute, Feature::Air},
        {"AirSolver.hlsl", "CSEmissionStatus", Compute, Feature::Air},
        {"AirSolver.hlsl", "CSEmissionSamples", Compute, Feature::Air},
        {"AirMist.hlsl", "CSMistOpen", Compute, Feature::Air},
        {"AirMist.hlsl", "CSMistSplit", Compute, Feature::Air},
        {"AirMist.hlsl", "CSMistPrepare", Compute, Feature::Air},
        {"AirMist.hlsl", "CSMistClear", Compute, Feature::Air},
        {"AirMist.hlsl", "CSMistEmit", Compute, Feature::Air},
        {"AirMist.hlsl", "CSMistEmitterStatus", Compute, Feature::Air},
        {"AirMist.hlsl", "CSMistPointSum", Compute, Feature::Air},
        {"AirMist.hlsl", "CSMistPointDeposit", Compute, Feature::Air},
        {"AirMist.hlsl", "CSMistVolume", Compute, Feature::Air},
        {"AirMistFlux.hlsl", "CSMistFluxOut", Compute, Feature::Air},
        {"AirMistFlux.hlsl", "CSMistFluxUpdate", Compute, Feature::Air},
        {"AirMistFlux.hlsl", "CSMistCourant", Compute, Feature::Air},
        {"AirMistFlux.hlsl", "CSMistSubsteps", Compute, Feature::Air},
        {"AirMovingSolids.hlsl", "CSMovingSolidPieces", Compute, Feature::Air},
        {"AirMovingSolids.hlsl", "CSMovingSolidApertures", Compute, Feature::Air},
        {"AirMovingSolids.hlsl", "CSMovingSolidTopologyReset", Compute, Feature::Air},
        {"AirMovingSolids.hlsl", "CSMovingSolidRemapClassify", Compute, Feature::Air},
        {"AirMovingSolids.hlsl", "CSMovingSolidRelayDistance", Compute, Feature::Air},
        {"AirMovingSolids.hlsl", "CSMovingSolidRelayFlow", Compute, Feature::Air},
        {"AirMovingSolids.hlsl", "CSMovingSolidRemapDistribute", Compute, Feature::Air},
        {"AirMovingSolids.hlsl", "CSBoundaryCorrectionClear", Compute, Feature::Air},
        {"AirMovingSolids.hlsl", "CSBoundaryCorrectionSums", Compute, Feature::Air},
        {"AirMovingSolids.hlsl", "CSBoundaryVolumes", Compute, Feature::Air},
        {"AirMovingSolids.hlsl", "CSBoundaryGather", Compute, Feature::Air},
        {"AirMovingSolids.hlsl", "CSWallTangential", Compute, Feature::Air},
        {"AirMovingSolids.hlsl", "CSBoundaryClear", Compute, Feature::Air},
        {"AirMovingSolids.hlsl", "CSBoundarySnapshot", Compute, Feature::Air},
        {"AirMovingSolids.hlsl", "CSBoundaryToGeometric", Compute, Feature::Air},
        {"AirMovingSolids.hlsl", "CSBoundaryZero", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSLabelInit", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSLabelHook", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSLabelJump", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSLabelGround", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSLabelCompact", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSLabelFinalize", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSLabelVolume", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSClearEntries", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSAggregateFine", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSAggregateCoarse", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSCouplingsFine", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSCouplingsCoarse", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSDiagonal", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSClearSums", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSPrepare", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSClosedSum", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSCompatible", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSSmoothFine", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSRestrictFine", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSSmoothCoarse", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSRestrictCoarse", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSCoarsest", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSProlongCoarse", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSProlongFine", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSGaugeScale", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSGaugeSum", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSGaugeApply", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSResidual", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSZeroPhi", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSCorrect", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSLabelGate", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSTopologyCheck", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSTopologyArguments", Compute, Feature::Air},
        {"AirPressure.hlsl", "CSRecoveryGate", Compute, Feature::Air},
        // R1.5b: the AIR mist's Original Raymarch stages (EditorMistPass::EnsureMistPipelines). The froxel and integrated renderers
        // stay unpackaged (experimental).
        {"EditorMist.hlsl", "CSRaymarch", Compute, Feature::Air},
        {"EditorMist.hlsl", "CSSunVisibility", Compute, Feature::Air},
        {"EditorMist.hlsl", "CSIndirectFill", Compute, Feature::Air},
        {"EditorMist.hlsl", "CSOccupancy", Compute, Feature::Air},
        // Fog step 1: the render volume's build and the three marches that read it (EditorMistPass::EnsureRenderVolumePipelines).
        {"EditorMist.hlsl", "CSBuildRenderVolume", Compute, Feature::Air},
        {"EditorMist.hlsl", "CSRaymarchVolume", Compute, Feature::Air},
        {"EditorMist.hlsl", "CSRaymarchAtmosphereVolume", Compute, Feature::Air},
        {"EditorMist.hlsl", "CSRaymarchAtmosphereBoundedVolume", Compute, Feature::Air},
        // Fog step 2: the hybrid froxel lights and the three marches that read them (EditorMistPass::EnsureHybridLightPipelines).
        {"EditorMist.hlsl", "CSFroxelHybridLights", Compute, Feature::Air},
        {"EditorMist.hlsl", "CSRaymarchVolumeLights", Compute, Feature::Air},
        {"EditorMist.hlsl", "CSRaymarchAtmosphereVolumeLights", Compute, Feature::Air},
        {"EditorMist.hlsl", "CSRaymarchAtmosphereBoundedVolumeLights", Compute, Feature::Air},
        // Step 2b: the automatic choice's Light count.
        {"EditorMist.hlsl", "CSCountFogLights", Compute, Feature::Air}};
}

const char* PackagedShaderFeatureName(PackagedShaderFeature feature)
{
    switch(feature)
    {
    case Feature::Core:
        return "core";
    case Feature::Legacy:
        return "Legacy";
    case Feature::PathTracing:
        return "Path Tracing";
    case Feature::PathTraceDenoiser:
        return "path-tracing denoiser";
    case Feature::PrimarySurfaceReplacement:
        return "Primary Surface Replacement";
    case Feature::Sharc:
        return "SHARC";
    case Feature::Dlss:
        return "DLSS";
    case Feature::RayReconstruction:
        return "DLSS Ray Reconstruction";
    case Feature::ReSTIRPT:
        return "ReSTIR PT Enhanced";
    case Feature::ReSTIRPTSharc:
        return "ReSTIR PT Enhanced with SHARC";
    case Feature::Volumetrics:
        return "volumetrics";
    case Feature::Air:
        return "AIR";
    case Feature::Presentation:
    default:
        return "presentation";
    }
}

std::span<const PackagedShaderEntry> GetPackagedShaderInventory()
{
    return kShaders;
}

std::vector<PackagedShaderEntry> SelectPackagedShaderInventory(bool air)
{
    std::vector<PackagedShaderEntry> selected;

    for(const PackagedShaderEntry& entry : kShaders)
    {
        if(air || entry.feature != Feature::Air)
        {
            selected.push_back(entry);
        }
    }

    return selected;
}

std::vector<PackagedLibraryEntry> GetPackagedLibraryInventory()
{
    // Legacy ray-traced lighting.
    std::vector<PackagedLibraryEntry> libraries = {
        {"RayTracedAO.hlsl", Feature::Legacy},
        {"RayTracedGI.hlsl", Feature::Legacy},
        {"RayTracedReflection.hlsl", Feature::Legacy},
        {"RayTracedShadow.hlsl", Feature::Legacy}};

    // The path tracer's own inventory (GetRequiredLibraries) for the packaged configurations.
    for(const PathTraceLibraryRequirement& library : PathTraceReferencePass::GetPackagedLibraries())
    {
        const std::string name = library.path.generic_string();
        const Feature feature = name.find("Sharc") != std::string::npos ||
            name.find("RadianceCache") != std::string::npos ? Feature::Sharc :
            name.find("Psr") != std::string::npos ? Feature::PrimarySurfaceReplacement : Feature::PathTracing;
        libraries.push_back({library.path, feature, library.optional});
    }

    return libraries;
}
