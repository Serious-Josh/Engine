#include "Renderer/PackagedShaderInventory.h"

#include "Renderer/Passes/PathTraceReferencePass.h"

#include <iterator>

namespace
{
    using Feature = PackagedShaderFeature;
    constexpr ShaderStage Vertex = ShaderStage::Vertex;
    constexpr ShaderStage Pixel = ShaderStage::Pixel;
    constexpr ShaderStage Compute = ShaderStage::Compute;
    constexpr ShaderStage Amplification = ShaderStage::Amplification;
    constexpr ShaderStage MeshStage = ShaderStage::Mesh;

    // Each pass's ShaderDescription, by feature. A pass that loads a new entry point adds its row here.
    constexpr PackagedShaderEntry kShaders[] = {
        // Core raster, exposure, tone mapping and the material preview.
        {"BRDFIntegration.hlsl", "VSMain", Vertex, Feature::Core},
        {"BRDFIntegration.hlsl", "PSMain", Pixel, Feature::Core},
        {"DeferredLighting.hlsl", "VSMain", Vertex, Feature::Core},
        {"DeferredLighting.hlsl", "PSMain", Pixel, Feature::Core},
        {"DeferredLightingBase.hlsl", "PSMain", Pixel, Feature::Core},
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
        // Masked materials' selection outline and overlay depth (SelectionMaskPass variants).
        {"SelectionMask.hlsl", "VSMainMasked", Vertex, Feature::Core},
        {"SelectionMask.hlsl", "PSMainMasked", Pixel, Feature::Core},
        // The packaged overlay depth prepass (depth only, no mask target).
        {"SelectionMask.hlsl", "PSDepthOnly", Pixel, Feature::Core},
        {"SelectionMask.hlsl", "PSDepthOnlyMasked", Pixel, Feature::Core},
        {"ToneMap.hlsl", "VSMain", Vertex, Feature::Core},
        {"ToneMap.hlsl", "PSMain", Pixel, Feature::Core},
        // Post processing (build/postfx): the tone map's post variant and the lens passes, created at the first frame that uses them.
        {"ToneMapPost.hlsl", "PSMain", Pixel, Feature::Core},
        {"PostBloom.hlsl", "CSDownsampleFirst", Compute, Feature::Core},
        {"PostBloom.hlsl", "CSDownsample", Compute, Feature::Core},
        {"PostBloom.hlsl", "CSUpsample", Compute, Feature::Core},
        {"PostSunVisibility.hlsl", "CSMain", Compute, Feature::Core},
        {"PostMotionBlur.hlsl", "CSVelocity", Compute, Feature::Core},
        {"PostMotionBlur.hlsl", "CSNeighbor", Compute, Feature::Core},
        {"PostMotionBlur.hlsl", "CSGather", Compute, Feature::Core},
        {"PostDepthOfField.hlsl", "CSFocus", Compute, Feature::Core},
        {"PostDepthOfField.hlsl", "CSCoc", Compute, Feature::Core},
        {"PostDepthOfField.hlsl", "CSDilate", Compute, Feature::Core},
        {"PostDepthOfField.hlsl", "CSDownsample", Compute, Feature::Core},
        {"PostDepthOfField.hlsl", "CSGather", Compute, Feature::Core},
        {"PostDepthOfField.hlsl", "CSComposite", Compute, Feature::Core},
        {"Triangle.hlsl", "VSMain", Vertex, Feature::Core},
        {"Triangle.hlsl", "PSMain", Pixel, Feature::Core},
        // Parallax materials' G-buffer pixel shader (Renderer::InitializeParallaxGeometryPipeline).
        {"Triangle.hlsl", "PSMainParallax", Pixel, Feature::Core},
        // Masked and two-sided materials' G-buffer pixel shaders (Renderer::InitializeGeometryVariantPipeline).
        {"Triangle.hlsl", "PSMainMasked", Pixel, Feature::Core},
        {"Triangle.hlsl", "PSMainParallaxMasked", Pixel, Feature::Core},
        {"Triangle.hlsl", "PSMainTwoSided", Pixel, Feature::Core},
        {"Triangle.hlsl", "PSMainParallaxTwoSided", Pixel, Feature::Core},
        {"Triangle.hlsl", "PSMainMaskedTwoSided", Pixel, Feature::Core},
        {"Triangle.hlsl", "PSMainParallaxMaskedTwoSided", Pixel, Feature::Core},
        // Foliage wind: the wind poses' G-buffer pipelines (Renderer::SelectGeometryWindPipeline) and their moves (WindPass).
        {"TriangleWind.hlsl", "VSMain", Vertex, Feature::Core},
        {"TriangleWind.hlsl", "PSMain", Pixel, Feature::Core},
        {"TriangleWind.hlsl", "PSMainParallax", Pixel, Feature::Core},
        {"TriangleWind.hlsl", "PSMainMasked", Pixel, Feature::Core},
        {"TriangleWind.hlsl", "PSMainParallaxMasked", Pixel, Feature::Core},
        {"TriangleWind.hlsl", "PSMainTwoSided", Pixel, Feature::Core},
        {"TriangleWind.hlsl", "PSMainParallaxTwoSided", Pixel, Feature::Core},
        {"TriangleWind.hlsl", "PSMainMaskedTwoSided", Pixel, Feature::Core},
        {"TriangleWind.hlsl", "PSMainParallaxMaskedTwoSided", Pixel, Feature::Core},
        {"WindDeform.hlsl", "CSMain", Compute, Feature::Core},
        {"MipFeedbackReduce.hlsl", "CSMain", Compute, Feature::Core}, // Memory expansion phase E
        // Decal phase P0: DecalResolvePass, created with the first resident decal.
        {"DecalResolve.hlsl", "CSMain", Compute, Feature::Core},
        // Matter MP0 (MatterSystem): the particle update, light and sort kernels and the sprite draw, created with the first Matter
        // Volume.
        {"MatterUpdate.hlsl", "CSMatterReset", Compute, Feature::Core},
        {"MatterUpdate.hlsl", "CSMatterArgs", Compute, Feature::Core},
        {"MatterUpdate.hlsl", "CSMatterUpdate", Compute, Feature::Core},
        {"MatterUpdate.hlsl", "CSMatterEmit", Compute, Feature::Core},
        {"MatterUpdate.hlsl", "CSMatterPost", Compute, Feature::Core},
        // MP1: the rays' and splashes' dispatch arguments, the splashes, the hero particles' rays.
        {"MatterUpdate.hlsl", "CSMatterCounters", Compute, Feature::Core},
        {"MatterUpdate.hlsl", "CSMatterSplash", Compute, Feature::Core},
        {"MatterCollide.hlsl", "CSMatterRayCollide", Compute, Feature::Core},
        // Matter MP6: the weather volume's shelter grid.
        {"MatterCollide.hlsl", "CSMatterWeatherShelter", Compute, Feature::Core},
        {"MatterLight.hlsl", "CSMatterClearBins", Compute, Feature::Core},
        {"MatterLight.hlsl", "CSMatterLight", Compute, Feature::Core},
        {"MatterLight.hlsl", "CSMatterPrefix", Compute, Feature::Core},
        {"MatterLight.hlsl", "CSMatterScatter", Compute, Feature::Core},
        {"MatterDraw.hlsl", "VSMatter", Vertex, Feature::Core},
        {"MatterDraw.hlsl", "PSMatter", Pixel, Feature::Core},
        // MP2: the tile Lights, the particles' motion vectors and the half-resolution soft target's composite.
        {"MatterTileLights.hlsl", "CSMatterTileLights", Compute, Feature::Core},
        {"MatterDraw.hlsl", "PSMatterMotion", Pixel, Feature::Core},
        {"MatterDraw.hlsl", "VSMatterComposite", Vertex, Feature::Core},
        {"MatterDraw.hlsl", "PSMatterComposite", Pixel, Feature::Core},
        // Matter MP4: the surface buffer's clear and merge (missing from MP4's inventory); MP5: the ember lights and the impact audio
        // buffer's clear.
        {"MatterUpdate.hlsl", "CSMatterSurfaceClear", Compute, Feature::Core},
        {"MatterUpdate.hlsl", "CSMatterSurfaceMerge", Compute, Feature::Core},
        // AIR humidity H3: AIR's surface skin's deposits.
        {"MatterUpdate.hlsl", "CSMatterSkinDeposit", Compute, Feature::Core},
        {"MatterUpdate.hlsl", "CSMatterAudioClear", Compute, Feature::Core},
        {"MatterEmbers.hlsl", "CSMatterEmberClear", Compute, Feature::Core},
        {"MatterEmbers.hlsl", "CSMatterEmberBin", Compute, Feature::Core},
        {"MatterEmbers.hlsl", "CSMatterEmberSelect", Compute, Feature::Core},
        {"DecalResolve.hlsl", "VSWriteBack", Vertex, Feature::Core},
        {"DecalResolve.hlsl", "PSWriteBack", Pixel, Feature::Core},
        // Decal phase P4: the accumulation volume's splat apply pass, created with the first brick.
        {"AccumulationApply.hlsl", "CSMain", Compute, Feature::Core},
        {"WindClusterGather.hlsl", "CSMain", Compute, Feature::Core},
        {"WindAirSample.hlsl", "CSMain", Compute, Feature::Core},
        // The G-buffer's mesh shaders (Renderer::InitializeGeometryMeshPipelines).
        {"TriangleMesh.hlsl", "ASMain", Amplification, Feature::Core},
        {"TriangleMesh.hlsl", "ASMainTwoSided", Amplification, Feature::Core},
        {"TriangleMesh.hlsl", "MSMain", MeshStage, Feature::Core},
        // Forward transparency F0: the emissive pass and its composite (Renderer::InitializeEmissionPipelines).
        {"Triangle.hlsl", "PSEmission", Pixel, Feature::Core},
        // Layer maps: the layer map UV pass (Renderer::RecordLayerMapPass).
        {"Triangle.hlsl", "PSLayerMapUV", Pixel, Feature::Core},
        // Vertex colors: the vertex color pass (Renderer::RecordVertexColorPass).
        {"Triangle.hlsl", "PSVertexColor", Pixel, Feature::Core},
        {"EmissionComposite.hlsl", "VSComposite", Vertex, Feature::Core},
        {"EmissionComposite.hlsl", "PSComposite", Pixel, Feature::Core},
        // Forward transparency F1: the forward pass (ForwardTransparencyPass; its vertex shader is Triangle.hlsl VSMain).
        {"ForwardTransparency.hlsl", "PSForward", Pixel, Feature::Core},
        // F2: the RR transparency layer's opacity and the front-layer motion draws.
        {"ForwardTransparency.hlsl", "PSForwardLayerOpacity", Pixel, Feature::Core},
        {"ForwardTransparency.hlsl", "PSForwardMotion", Pixel, Feature::Core},
        {"ForwardTransparency.hlsl", "CSForwardLightTiles", Compute, Feature::Core},
        // F3: the front-layer depth, the scene color chain behind refracting glass, and PSForward with the SHARC radiance cache.
        {"ForwardTransparency.hlsl", "PSForwardFrontDepth", Pixel, Feature::Core},
        {"ForwardTransparency.hlsl", "CSForwardColorDownsample", Compute, Feature::Core},
        {"ForwardTransparency.hlsl", "CSForwardRefractionHistory", Compute, Feature::Core},
        {"ForwardTransparencySharc.hlsl", "PSForward", Pixel, Feature::Sharc},
        // Occlusion culling (2026-11-30): GPU-driven G-buffer draws with two-pass Hi-Z occlusion culling (GeometryCulling).
        {"GeometryCulling.hlsl", "TestFirst", Compute, Feature::Core},
        {"GeometryCulling.hlsl", "TestSecond", Compute, Feature::Core},
        {"GeometryCulling.hlsl", "Compact", Compute, Feature::Core},
        {"GeometryCulling.hlsl", "HiZFirst", Compute, Feature::Core},
        {"GeometryCulling.hlsl", "HiZDown", Compute, Feature::Core},
        // Close-range displacement (DisplacementPass): height pyramids, patch selection, and the mesh shader draws.
        {"HeightPyramidBuild.hlsl", "BuildFirstLevel", Compute, Feature::Core},
        {"HeightPyramidBuild.hlsl", "BuildNextLevel", Compute, Feature::Core},
        {"DisplacementSelect.hlsl", "CornerClear", Compute, Feature::Core},
        {"DisplacementSelect.hlsl", "CornerHeights", Compute, Feature::Core},
        {"DisplacementSelect.hlsl", "SelectInit", Compute, Feature::Core},
        {"DisplacementSelect.hlsl", "SelectSplit", Compute, Feature::Core},
        {"DisplacementSelect.hlsl", "LeafPrefix", Compute, Feature::Core},
        {"DisplacementSelect.hlsl", "LeafScatter", Compute, Feature::Core},
        // The static ray tracing mesh builds (DisplacementPass::RecordRayTracingBuilds).
        {"DisplacementSelectStatic.hlsl", "SelectInit", Compute, Feature::Core},
        {"DisplacementSelectStatic.hlsl", "SelectSplit", Compute, Feature::Core},
        {"DisplacementBuild.hlsl", "BuildEmitPatches", Compute, Feature::Core},
        {"DisplacementBuild.hlsl", "BuildEmitFlats", Compute, Feature::Core},
        {"DisplacementMesh.hlsl", "MSPatch", MeshStage, Feature::Core},
        {"DisplacementMesh.hlsl", "MSFlat", MeshStage, Feature::Core},
        {"DisplacementSelectAngle.hlsl", "SelectInit", Compute, Feature::Core},
        {"DisplacementSelectAngle.hlsl", "SelectSplit", Compute, Feature::Core},
        {"DisplacementMeshAngle.hlsl", "MSPatch", MeshStage, Feature::Core},
        {"DisplacementMeshAngle.hlsl", "MSFlat", MeshStage, Feature::Core},
        {"DisplacementMeshNoResidual.hlsl", "PSMainParallax", Pixel, Feature::Core},
        {"DisplacementMeshNoResidual.hlsl", "PSMainParallaxMasked", Pixel, Feature::Core},
        {"DisplacementMeshNoResidual.hlsl", "PSMainParallaxTwoSided", Pixel, Feature::Core},
        {"DisplacementMeshNoResidual.hlsl", "PSMainParallaxMaskedTwoSided", Pixel, Feature::Core},
        {"DisplacementMesh.hlsl", "PSMainParallax", Pixel, Feature::Core},
        {"DisplacementMesh.hlsl", "PSMainParallaxMasked", Pixel, Feature::Core},
        {"DisplacementMesh.hlsl", "PSMainParallaxTwoSided", Pixel, Feature::Core},
        {"DisplacementMesh.hlsl", "PSMainParallaxMaskedTwoSided", Pixel, Feature::Core},
        {"AutoExposure.hlsl", "CSClear", Compute, Feature::Core},
        {"AutoExposure.hlsl", "CSHistogram", Compute, Feature::Core},
        {"AutoExposure.hlsl", "CSAdapt", Compute, Feature::Core},
        {"AutoExposure.hlsl", "CSDaylightProbe", Compute, Feature::Core},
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
        // The haze light cache (HazeVisibilityPass), its trace with the SHARC radiance cache, and the visibility grid before it
        // (ENGINE_HAZE_LIGHT_CACHE=0).
        {"HazeVisibility.hlsl", "CSTraceLight", Compute, Feature::Core},
        {"HazeVisibility.hlsl", "CSIntegrateLight", Compute, Feature::Core},
        {"HazeVisibilitySharc.hlsl", "CSTraceLight", Compute, Feature::Sharc},
        {"HazeVisibility.hlsl", "CSTrace", Compute, Feature::Core},
        {"HazeVisibility.hlsl", "CSIntegrate", Compute, Feature::Core},
        // Physical sky S5: clouds.
        {"SkyAtmosphere.hlsl", "CSCloudShapeNoise", Compute, Feature::Core},
        {"SkyAtmosphere.hlsl", "CSCloudDetailNoise", Compute, Feature::Core},
        {"SkyAtmosphere.hlsl", "CSCloudCurlNoise", Compute, Feature::Core},
        {"SkyAtmosphere.hlsl", "CSCloudWeather", Compute, Feature::Core},
        {"SkyAtmosphere.hlsl", "CSCloudTypeLut", Compute, Feature::Core},
        {"SkyAtmosphere.hlsl", "CSCloudLightVolume", Compute, Feature::Core},
        {"SkyAtmosphere.hlsl", "CSCloudAmbient", Compute, Feature::Core},
        {"SkyAtmosphere.hlsl", "CSCloudEnvironment", Compute, Feature::Core},
        {"SkyAtmosphere.hlsl", "CSCloudShadow", Compute, Feature::Core},
        {"SkyAtmosphere.hlsl", "CSCloudTrace", Compute, Feature::Core},
        {"SkyAtmosphere.hlsl", "CSCloudTraceLean", Compute, Feature::Core},
        {"SkyAtmosphere.hlsl", "CSCloudTraceReference", Compute, Feature::Core},
        {"SkyAtmosphere.hlsl", "CSCloudReproject", Compute, Feature::Core},
        {"SkyAtmosphere.hlsl", "CSCloudTraceRevealed", Compute, Feature::Core},
        {"SkyAtmosphere.hlsl", "CSCloudMotion", Compute, Feature::Core},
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

        // Legacy lighting's denoisers and resolves.
        {"AODenoise.hlsl", "CSMain", Compute, Feature::Legacy},
        {"AOResolve.hlsl", "CSMain", Compute, Feature::Legacy},
        {"AOTemporal.hlsl", "CSMain", Compute, Feature::Legacy},
        {"GISpatialDenoise.hlsl", "CSMain", Compute, Feature::Legacy},
        // Ray Tracing mode L2b: the composite's light grid.
        {"LightTiles.hlsl", "CSLightTiles", Compute, Feature::Legacy},
        {"ProbeVolume.hlsl", "CSProbeTrace", Compute, Feature::Legacy},
        {"ProbeVolume.hlsl", "CSProbeBlend", Compute, Feature::Legacy},
        {"NrdDiffuseResolve.hlsl", "CSMain", Compute, Feature::Legacy},
        {"NrdGIPrepare.hlsl", "CSMain", Compute, Feature::Legacy},
        {"NrdReflectionPrepare.hlsl", "CSMain", Compute, Feature::Legacy},
        {"NrdReflectionResolve.hlsl", "CSMain", Compute, Feature::Legacy},
        {"ReflectionContributionLimit.hlsl", "CSMain", Compute, Feature::Legacy},
        {"ShadowDenoise.hlsl", "CSMain", Compute, Feature::Legacy},

        // The Engine denoiser (PathTraceTemporalPass, PathTraceSpatialPass). R-45 removed NrdPathTracePreparePass's rows
        // with Path Tracing's NRD denoisers.
        {"PathTraceTemporal.hlsl", "CSMain", Compute, Feature::PathTraceDenoiser},
        {"PathTraceSpatial.hlsl", "CSMain", Compute, Feature::PathTraceDenoiser},
        {"PathTraceSpatial.hlsl", "CSDiagnostic", Compute, Feature::PathTraceDenoiser},
        {"PathTraceSpatialAtrous.hlsl", "CSFirst", Compute, Feature::PathTraceDenoiser},
        {"PathTraceSpatialAtrous.hlsl", "CSFirstPresent", Compute, Feature::PathTraceDenoiser},
        {"PathTraceSpatialAtrous.hlsl", "CSSecond", Compute, Feature::PathTraceDenoiser},
        {"PathTraceSpatialAtrous.hlsl", "CSFirstPresentDiagnostic", Compute, Feature::PathTraceDenoiser},
        {"PathTraceSpatialAtrous.hlsl", "CSSecondDiagnostic", Compute, Feature::PathTraceDenoiser},
        // M4.3.5: ReGIR presampling (Renderer::PrepareReGIRFrame), on by default with the ReSTIR DI ReGIR permutations.
        {"ReGIRPresample.hlsl", "main", Compute, Feature::PathTracing},
        // Point-light noise fix #1: ReSTIR PT's exact cell-proposal build (Renderer::PrepareReGIRFrame loads it beside main;
        // without it the packaged game logged a missing shader and fell back to the RIS slot build).
        {"ReGIRPresample.hlsl", "mainExact", Compute, Feature::ReSTIRPT},

        // PresentationResolvePass (its SHARC spatial diagnostic pixel shader is a compile-time diagnostic, never packaged).
        {"PresentationResolve.hlsl", "VSMain", Vertex, Feature::Presentation},
        {"PresentationResolve.hlsl", "PSMain", Pixel, Feature::Presentation},
        // F-08: HDR output (PresentEncodePass: the display image into the scRGB back buffer).
        {"PresentEncode.hlsl", "VSMain", Vertex, Feature::Presentation},
        {"PresentEncode.hlsl", "PSMain", Pixel, Feature::Presentation},
        // F-08: HDR output with Frame Generation (FrameGenerationHdrPass, PQ encode / decode around DLSS-G).
        {"FrameGenerationHdr.hlsl", "VSMain", Vertex, Feature::Presentation},
        {"FrameGenerationHdr.hlsl", "PSMain", Pixel, Feature::Presentation},

        // PSR: PsrInPlaceReplacePass (PsrInPlaceReplaceK2 is the two-bounce pixel shader), created by
        // Renderer::PreparePsrAuxiliary on the pipeline worker for guide-only PSR.
        {"PsrInPlaceReplace.hlsl", "VSMain", Vertex, Feature::PrimarySurfaceReplacement},
        {"PsrInPlaceReplace.hlsl", "PSMain", Pixel, Feature::PrimarySurfaceReplacement},
        {"PsrInPlaceReplaceK2.hlsl", "PSMain", Pixel, Feature::PrimarySurfaceReplacement},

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
        {"ReSTIRPT/RestirPtLightTiles.hlsl", "main", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtReGIRLights.hlsl", "main", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtMeshLightCdf.hlsl", "main", Compute, Feature::ReSTIRPT},
        // T4-D1: the bounce split's material sort.
        {"ReSTIRPT/RestirPtBounceSort.hlsl", "RestirPtBounceSortScanCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtBounceSort.hlsl", "RestirPtBounceSortScatterCS", Compute, Feature::ReSTIRPT},
        // The bounce split (R-41): each tier's K1 (no light is sampled there, so one for both light samplers), and both classes' K2s
        // in the tiers without layered lobes.
        {"ReSTIRPT/RestirPtInitial.hlsl", "RestirPtBounceFirstCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitialLayered.hlsl", "RestirPtBounceFirstCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitialRelief.hlsl", "RestirPtBounceFirstCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitialLayeredRelief.hlsl", "RestirPtBounceFirstCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitialReGIRPlain.hlsl", "RestirPtBounceSecondCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitialPlain.hlsl", "RestirPtBounceSecondCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitialReGIR.hlsl", "RestirPtBounceSecondCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitial.hlsl", "RestirPtBounceSecondCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitialReGIRPlainRelief.hlsl", "RestirPtBounceSecondCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitialPlainRelief.hlsl", "RestirPtBounceSecondCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitialReGIRRelief.hlsl", "RestirPtBounceSecondCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitialRelief.hlsl", "RestirPtBounceSecondCS", Compute, Feature::ReSTIRPT},
        {"ReSTIRPT/RestirPtInitialSharc.hlsl", "RestirPtBounceFirstCS", Compute, Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialLayeredSharc.hlsl", "RestirPtBounceFirstCS", Compute, Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialReliefSharc.hlsl", "RestirPtBounceFirstCS", Compute, Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialLayeredReliefSharc.hlsl", "RestirPtBounceFirstCS", Compute, Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialReGIRPlainSharc.hlsl", "RestirPtBounceSecondCS", Compute, Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialPlainSharc.hlsl", "RestirPtBounceSecondCS", Compute, Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialReGIRSharc.hlsl", "RestirPtBounceSecondCS", Compute, Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialSharc.hlsl", "RestirPtBounceSecondCS", Compute, Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialReGIRPlainReliefSharc.hlsl", "RestirPtBounceSecondCS", Compute, Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialPlainReliefSharc.hlsl", "RestirPtBounceSecondCS", Compute, Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialReGIRReliefSharc.hlsl", "RestirPtBounceSecondCS", Compute, Feature::ReSTIRPTSharc},
        {"ReSTIRPT/RestirPtInitialReliefSharc.hlsl", "RestirPtBounceSecondCS", Compute, Feature::ReSTIRPTSharc},

        // R1.2b: EditorMistPass's haze core (Initialize) and its production Gaussian filter (EnsureFilterPipeline). The mist
        // stages (EnsureMistPipelines) are Feature::Air below; the froxel diagnostics stay unpackaged.
        {"EditorMist.hlsl", "CSRaymarchAtmosphere", Compute, Feature::Volumetrics},
        {"EditorMist.hlsl", "CSRaymarchAtmosphereBounded", Compute, Feature::Volumetrics},
        {"EditorMist.hlsl", "CSFilterIntegrated", Compute, Feature::Volumetrics},
        {"EditorMist.hlsl", "VSComposite", Vertex, Feature::Volumetrics},
        {"EditorMist.hlsl", "PSComposite", Pixel, Feature::Volumetrics},
        // Forward transparency F1: the haze in front of transparents (EditorMistPass::RequestTransparentHaze).
        {"EditorMist.hlsl", "CSTransparentHazeVolume", Compute, Feature::Volumetrics},
        // Forward transparency F3: the transparents' fog volume with the AIR mist (the march's variants).
        {"EditorMist.hlsl", "CSTransparentAtmosphereVolume", Compute, Feature::Volumetrics},
        {"EditorMist.hlsl", "CSTransparentAtmosphereVolumeBounded", Compute, Feature::Volumetrics},
        {"EditorMist.hlsl", "CSTransparentAtmosphereVolumeRender", Compute, Feature::Volumetrics},
        {"EditorMist.hlsl", "CSTransparentAtmosphereVolumeRenderBounded", Compute, Feature::Volumetrics},
        {"EditorMist.hlsl", "CSTransparentAtmosphereVolumeLights", Compute, Feature::Volumetrics},
        {"EditorMist.hlsl", "CSTransparentAtmosphereVolumeLightsBounded", Compute, Feature::Volumetrics},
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
        {"AirMist.hlsl", "CSMistSource", Compute, Feature::Air},
        {"AirMist.hlsl", "CSHumidityStep", Compute, Feature::Air},
        // AIR humidity H3: the surface skin.
        {"AirSurfaceSkin.hlsl", "CSSurfaceSkin", Compute, Feature::Air},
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
        {"EditorMist.hlsl", "CSCountFogLights", Compute, Feature::Air},
        // S-18: the per-tile Light lists for the march's per-pixel Light loops (EditorMistPass::EnsureHazeLampPipeline). Volumetrics, not
        // Air (atmosphere follow-up): the haze uses them without AIR, e.g. a weather scene's haze.
        {"EditorMist.hlsl", "CSHazeLampTiles", Compute, Feature::Volumetrics},
        // AIR humidity H0 GM3: the Lights' visibility in the mist and haze on frames without shadow maps (EditorMistPass::
        // EnsureLightShadowPipeline). Volumetrics, as the Light lists: the haze uses it without AIR.
        {"EditorMist.hlsl", "CSMistLightShadows", Compute, Feature::Volumetrics}};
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
