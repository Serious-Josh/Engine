// Engine's shader variants: one row per variant library or shader, named by the shader-root-relative path the
// renderer requests. Each compiles as its defines, in order, followed by #include of its base (a source file or another
// variant, expanded the same way) and then of each file listed in `after`. The text is generated in memory
// (ShaderVariants.cpp), so a variant needs no file of its own; add a row here instead of a wrapper .hlsl.
// Generated once from the former wrapper files (tools/tests/shader_variants/generate_variant_table.py).
//
// Columns: path, base, defines ("NAME=VALUE", space separated), after (files, space separated).

// ---- Shader root ----
// NRD RELAX R.9B diagnostics: the confidence filter and mapping (CSFilter). See NrdHistoryConfidence.hlsli.
{"NrdHistoryConfidenceFilter.hlsl", "NrdHistoryConfidence.hlsli", "NRD_CONFIDENCE_FILTER=1", ""},
// NRD RELAX R.9B diagnostics: the paired-visibility probe pass (CSProbe). See NrdHistoryConfidence.hlsli.
{"NrdHistoryConfidenceProbe.hlsl", "NrdHistoryConfidence.hlsli", "NRD_CONFIDENCE_PROBE=1", ""},
// RR.1B: the DLSS Ray Reconstruction input preparation with RR_INPUT_PSR (PsrDenoise.hlsli), on frames that light replaced
// pixels. Cooked for packaged games since the cooked-game port (PackagedShaderInventory, Feature::RayReconstruction).
{"RrInputPreparationPsr.hlsl", "RrInputPreparation.hlsl", "RR_INPUT_PSR=1", ""},
// NRD.RELAX.2B: the extraction exports with the raw primary diffuse hit distance
// (PATH_TRACE_RAW_DIFFUSE_HIT_DISTANCE_LIBRARY, PathTraceReference.hlsl), in a DXR library of their own so the
// production and REBLUR extraction libraries compile exactly as before. Diagnostics only: created when RELAX inputs are
// requested. Compiled as lib_6_6, as PathTraceReference.hlsl.
{"PathTraceReferenceRawDiffuseHitDistance.hlsl", "PathTraceReference.hlsl",
    "PATH_TRACE_RAW_DIFFUSE_HIT_DISTANCE_LIBRARY=1", ""},
// NRD.RELAX.2B: the extraction exports with the raw primary diffuse hit distance
// (PATH_TRACE_RAW_DIFFUSE_HIT_DISTANCE_LIBRARY, PathTraceReference.hlsl), in a DXR library of their own so the
// production and REBLUR extraction libraries compile exactly as before. Diagnostics only: created when RELAX inputs are
// requested. Compiled as lib_6_9 with SER, as PathTraceReferenceSERSM69.hlsl.
{"PathTraceReferenceRawDiffuseHitDistanceSERSM69.hlsl", "PathTraceReference.hlsl",
    "PATH_TRACE_RAW_DIFFUSE_HIT_DISTANCE_LIBRARY=1 PATH_TRACE_SER=1", ""},
// NRD.RELAX.2B: the extraction exports with the raw primary diffuse hit distance
// (PATH_TRACE_RAW_DIFFUSE_HIT_DISTANCE_LIBRARY, PathTraceReference.hlsl), in a DXR library of their own so the
// production and REBLUR extraction libraries compile exactly as before. Diagnostics only: created when RELAX inputs are
// requested. Compiled as lib_6_9, as PathTraceReferenceSM69.hlsl (ShaderCompiler::GetLibraryProfile).
{"PathTraceReferenceRawDiffuseHitDistanceSM69.hlsl", "PathTraceReference.hlsl",
    "PATH_TRACE_RAW_DIFFUSE_HIT_DISTANCE_LIBRARY=1", ""},
// SER S3A: PathTraceReference.hlsl compiled as lib_6_9 with standardized DirectX shader execution reordering on the
// Reference primary's radiance continuation rays (ShaderCompiler::GetLibraryProfile). Experimental: no renderer path
// selects this library yet; PathTraceReferenceSM69.hlsl is its non-SER comparison baseline.
{"PathTraceReferenceSERSM69.hlsl", "PathTraceReference.hlsl", "PATH_TRACE_SER=1", ""},
// SER S1: PathTraceReference.hlsl compiled as lib_6_9 (ShaderCompiler::GetLibraryProfile). Experimental: no SER
// instructions, and no renderer path selects this library yet.
{"PathTraceReferenceSM69.hlsl", "PathTraceReference.hlsl", "", ""},
// Multibounce PSR: the in-place replacement pass with two-mirror chains (PSR_MAX_CHAIN 2), selected on frames whose PSR
// mode is two-bounce. Single-bounce frames keep PsrInPlaceReplace.hlsl, whose compiled code this variant leaves
// unchanged.
{"PsrInPlaceReplaceK2.hlsl", "PsrInPlaceReplace.hlsl", "PSR_MAX_CHAIN=2", ""},

// ---- DirectLighting ----
// Production ReSTIR DI direct pass as a compute shader (cs_6_6, entry PathTraceReSTIRDIDirectCS; ShaderCompiler maps
// DirectLighting/ to it), compiled from PathTraceReference.hlsl: PATH_TRACE_RESTIR_DI_LIBRARY selects the ReSTIR DI
// direct pass, PATH_TRACE_DIRECT_COMPUTE its compute entry, and its shadow rays are inline RayQuery
// (PATH_TRACE_PRIMARY_DI_SHADOW_RAY_QUERY). PSR off.
{"DirectLighting/ReSTIRDIDirect.hlsl", "PathTraceReference.hlsl",
    "PATH_TRACE_DIRECT_COMPUTE=1 PATH_TRACE_PRIMARY_DI_SHADOW_RAY_QUERY=1 PATH_TRACE_RESTIR_DI_LIBRARY=1", ""},
// Production ReSTIR DI direct pass as a compute shader (cs_6_6, entry PathTraceReSTIRDIDirectCS; ShaderCompiler maps
// DirectLighting/ to it), compiled from PathTraceReference.hlsl: PATH_TRACE_RESTIR_DI_LIBRARY selects the ReSTIR DI
// direct pass, PATH_TRACE_DIRECT_COMPUTE its compute entry, and its shadow rays are inline RayQuery
// (PATH_TRACE_PRIMARY_DI_SHADOW_RAY_QUERY). PSR off, with NRD signal extraction.
{"DirectLighting/ReSTIRDIDirectExtract.hlsl", "PathTraceReference.hlsl",
    "PATH_TRACE_DIRECT_COMPUTE=1 PATH_TRACE_PRIMARY_DI_SHADOW_RAY_QUERY=1 PATH_TRACE_RESTIR_DI_LIBRARY=1 "
    "PATH_TRACE_RESTIR_DI_EXTRACTION_LIBRARY=1", ""},

// M4.3 ReGIR (experimental, ENGINE_REGIR=1): each ReSTIR DI direct pass with ReGIR local-light candidates
// (PATH_TRACE_REGIR, RtxdiApplicationBridge.hlsli), selected only on frames whose ReGIR slots were presampled for the
// frame's light table; production frames keep the passes above.
{"DirectLighting/ReGIR/ReSTIRDIDirect.hlsl", "DirectLighting/ReSTIRDIDirect.hlsl", "PATH_TRACE_REGIR=1", ""},
{"DirectLighting/ReGIR/ReSTIRDIDirectExtract.hlsl", "DirectLighting/ReSTIRDIDirectExtract.hlsl", "PATH_TRACE_REGIR=1", ""},
// The hybrid's split direct pass: each direct pass (and its ReGIR permutation) as two stages (PATH_TRACE_RTXDI_STAGE:
// 1 initial sampling, 3 shading; stage 2, the old estimator's reuse, was retired on 2026-12-02).
{"DirectLighting/Stage1/ReSTIRDIDirect.hlsl", "DirectLighting/ReSTIRDIDirect.hlsl", "PATH_TRACE_RTXDI_STAGE=1", ""},
{"DirectLighting/Stage3/ReSTIRDIDirect.hlsl", "DirectLighting/ReSTIRDIDirect.hlsl", "PATH_TRACE_RTXDI_STAGE=3", ""},
{"DirectLighting/Stage1/ReSTIRDIDirectExtract.hlsl", "DirectLighting/ReSTIRDIDirectExtract.hlsl", "PATH_TRACE_RTXDI_STAGE=1", ""},
{"DirectLighting/Stage3/ReSTIRDIDirectExtract.hlsl", "DirectLighting/ReSTIRDIDirectExtract.hlsl", "PATH_TRACE_RTXDI_STAGE=3", ""},
{"DirectLighting/ReGIR/Stage1/ReSTIRDIDirect.hlsl", "DirectLighting/ReGIR/ReSTIRDIDirect.hlsl", "PATH_TRACE_RTXDI_STAGE=1", ""},
{"DirectLighting/ReGIR/Stage3/ReSTIRDIDirect.hlsl", "DirectLighting/ReGIR/ReSTIRDIDirect.hlsl", "PATH_TRACE_RTXDI_STAGE=3", ""},
{"DirectLighting/ReGIR/Stage1/ReSTIRDIDirectExtract.hlsl", "DirectLighting/ReGIR/ReSTIRDIDirectExtract.hlsl", "PATH_TRACE_RTXDI_STAGE=1", ""},
{"DirectLighting/ReGIR/Stage3/ReSTIRDIDirectExtract.hlsl", "DirectLighting/ReGIR/ReSTIRDIDirectExtract.hlsl", "PATH_TRACE_RTXDI_STAGE=3", ""},
// ReSTIR GI for the hybrid (step 1): the GI shading pass (stage 7) of the non-PSR direct passes, run after the ReSTIR PT
// kernel when ENGINE_RESTIR_PT_HYBRID_GI=1.
{"DirectLighting/Stage7/ReSTIRDIDirect.hlsl", "DirectLighting/ReSTIRDIDirect.hlsl", "PATH_TRACE_RTXDI_STAGE=7", ""},
{"DirectLighting/Stage7/ReSTIRDIDirectExtract.hlsl", "DirectLighting/ReSTIRDIDirectExtract.hlsl", "PATH_TRACE_RTXDI_STAGE=7", ""},
{"DirectLighting/ReGIR/Stage7/ReSTIRDIDirect.hlsl", "DirectLighting/ReGIR/ReSTIRDIDirect.hlsl", "PATH_TRACE_RTXDI_STAGE=7", ""},
{"DirectLighting/ReGIR/Stage7/ReSTIRDIDirectExtract.hlsl", "DirectLighting/ReGIR/ReSTIRDIDirectExtract.hlsl", "PATH_TRACE_RTXDI_STAGE=7", ""},
// ReSTIR GI for the hybrid (step 2): the GI temporal (stage 8) and spatial (stage 9) reuse passes of the non-PSR direct
// passes.
{"DirectLighting/Stage8/ReSTIRDIDirect.hlsl", "DirectLighting/ReSTIRDIDirect.hlsl", "PATH_TRACE_RTXDI_STAGE=8", ""},
{"DirectLighting/Stage9/ReSTIRDIDirect.hlsl", "DirectLighting/ReSTIRDIDirect.hlsl", "PATH_TRACE_RTXDI_STAGE=9", ""},
{"DirectLighting/Stage8/ReSTIRDIDirectExtract.hlsl", "DirectLighting/ReSTIRDIDirectExtract.hlsl", "PATH_TRACE_RTXDI_STAGE=8", ""},
{"DirectLighting/Stage9/ReSTIRDIDirectExtract.hlsl", "DirectLighting/ReSTIRDIDirectExtract.hlsl", "PATH_TRACE_RTXDI_STAGE=9", ""},
{"DirectLighting/ReGIR/Stage8/ReSTIRDIDirect.hlsl", "DirectLighting/ReGIR/ReSTIRDIDirect.hlsl", "PATH_TRACE_RTXDI_STAGE=8", ""},
{"DirectLighting/ReGIR/Stage9/ReSTIRDIDirect.hlsl", "DirectLighting/ReGIR/ReSTIRDIDirect.hlsl", "PATH_TRACE_RTXDI_STAGE=9", ""},
{"DirectLighting/ReGIR/Stage8/ReSTIRDIDirectExtract.hlsl", "DirectLighting/ReGIR/ReSTIRDIDirectExtract.hlsl", "PATH_TRACE_RTXDI_STAGE=8", ""},
{"DirectLighting/ReGIR/Stage9/ReSTIRDIDirectExtract.hlsl", "DirectLighting/ReGIR/ReSTIRDIDirectExtract.hlsl", "PATH_TRACE_RTXDI_STAGE=9", ""},
// Hybrid firefly clamp (stage 10, 2026-12-03 rebuild): extraction frames only, so only the extraction direct passes.
{"DirectLighting/Stage10/ReSTIRDIDirectExtract.hlsl", "DirectLighting/ReSTIRDIDirectExtract.hlsl", "PATH_TRACE_RTXDI_STAGE=10", ""},
{"DirectLighting/ReGIR/Stage10/ReSTIRDIDirectExtract.hlsl", "DirectLighting/ReGIR/ReSTIRDIDirectExtract.hlsl", "PATH_TRACE_RTXDI_STAGE=10", ""},

// ---- GI6 ----
// Diagnostic GI.6 image-path visibility variant; original wrapper preserves profile and SER.
{"GI6/PathTraceReference.hlsl", "PathTraceReference.hlsl", "PATH_TRACE_SECONDARY_SHADOW_RAY_QUERY=1", ""},
{"GI6/PathTraceReferenceRawDiffuseHitDistance.hlsl", "PathTraceReferenceRawDiffuseHitDistance.hlsl",
    "PATH_TRACE_SECONDARY_SHADOW_RAY_QUERY=1", ""},
// Diagnostic GI.6 image-path visibility variant; original wrapper preserves profile and SER.
{"GI6/PathTraceReferenceRawDiffuseHitDistanceSERSM69.hlsl", "PathTraceReferenceRawDiffuseHitDistanceSERSM69.hlsl",
    "PATH_TRACE_SECONDARY_SHADOW_RAY_QUERY=1", ""},
{"GI6/PathTraceReferenceRawDiffuseHitDistanceSM69.hlsl", "PathTraceReferenceRawDiffuseHitDistanceSM69.hlsl",
    "PATH_TRACE_SECONDARY_SHADOW_RAY_QUERY=1", ""},
{"GI6/PathTraceReferenceSERSM69.hlsl", "PathTraceReferenceSERSM69.hlsl", "PATH_TRACE_SECONDARY_SHADOW_RAY_QUERY=1", ""},
{"GI6/PathTraceReferenceSM69.hlsl", "PathTraceReferenceSM69.hlsl", "PATH_TRACE_SECONDARY_SHADOW_RAY_QUERY=1", ""},

// ---- M42A ----
// M4.2A sampled indirect NEE (ENGINE_SAMPLED_NEE=1): the GI.6 RayQuery twin plus the sampled finite-light estimator
// (PathTraceReference.hlsl, PATH_TRACE_SAMPLED_NEE).
{"M42A/PathTraceReference.hlsl", "GI6/PathTraceReference.hlsl", "PATH_TRACE_SAMPLED_NEE=1", ""},
{"M42A/PathTraceReferenceRawDiffuseHitDistance.hlsl", "GI6/PathTraceReferenceRawDiffuseHitDistance.hlsl",
    "PATH_TRACE_SAMPLED_NEE=1", ""},
{"M42A/PathTraceReferenceRawDiffuseHitDistanceSERSM69.hlsl", "GI6/PathTraceReferenceRawDiffuseHitDistanceSERSM69.hlsl",
    "PATH_TRACE_SAMPLED_NEE=1", ""},
{"M42A/PathTraceReferenceRawDiffuseHitDistanceSM69.hlsl", "GI6/PathTraceReferenceRawDiffuseHitDistanceSM69.hlsl",
    "PATH_TRACE_SAMPLED_NEE=1", ""},
{"M42A/PathTraceReferenceSERSM69.hlsl", "GI6/PathTraceReferenceSERSM69.hlsl", "PATH_TRACE_SAMPLED_NEE=1", ""},
{"M42A/PathTraceReferenceSM69.hlsl", "GI6/PathTraceReferenceSM69.hlsl", "PATH_TRACE_SAMPLED_NEE=1", ""},
// M4.2C sampled SHARC training (ENGINE_SAMPLED_NEE=1): the NVIDIA SHARC update library plus the sampled finite-light
// estimator for its next-event estimation (PathTraceReference.hlsl, PATH_TRACE_SAMPLED_NEE).
{"M42A/SharcNv/PathTraceSharcNvTraining.hlsl", "SharcNv/PathTraceSharcNvTraining.hlsl", "PATH_TRACE_SAMPLED_NEE=1", ""},
{"M42A/SharcNv/PathTraceSharcNvTrainingDepthMatched.hlsl", "SharcNv/PathTraceSharcNvTrainingDepthMatched.hlsl",
    "PATH_TRACE_SAMPLED_NEE=1", ""},
{"M42A/SharcNv/PathTraceSharcNvTrainingDepthMatchedSERSM69.hlsl",
    "SharcNv/PathTraceSharcNvTrainingDepthMatchedSERSM69.hlsl",
    "PATH_TRACE_SAMPLED_NEE=1", ""},
{"M42A/SharcNv/PathTraceSharcNvTrainingDepthMatchedSM69.hlsl", "SharcNv/PathTraceSharcNvTrainingDepthMatchedSM69.hlsl",
    "PATH_TRACE_SAMPLED_NEE=1", ""},
{"M42A/SharcNv/PathTraceSharcNvTrainingSERSM69.hlsl", "SharcNv/PathTraceSharcNvTrainingSERSM69.hlsl",
    "PATH_TRACE_SAMPLED_NEE=1", ""},
{"M42A/SharcNv/PathTraceSharcNvTrainingSM69.hlsl", "SharcNv/PathTraceSharcNvTrainingSM69.hlsl",
    "PATH_TRACE_SAMPLED_NEE=1", ""},

// ---- PsrDiagnostics ----
// PSR.2 Stage 2 diagnostic variant (development only): reflected-ray origin 1 (decoded) with per-pixel hit records. See
// PsrInPlaceReplace.hlsl.
{"PsrDiagnostics/PsrInPlaceReplaceDecodedHits.hlsl", "PsrInPlaceReplace.hlsl",
    "PSR_REPLACEMENT_ORIGIN=1 PSR_DIAGNOSTIC_HITS=1", ""},
// PSR.2 Stage 2 diagnostic variant (development only): reflected-ray origin 2 (exact) with per-pixel hit records. See
// PsrInPlaceReplace.hlsl.
{"PsrDiagnostics/PsrInPlaceReplaceExactHits.hlsl", "PsrInPlaceReplace.hlsl",
    "PSR_REPLACEMENT_ORIGIN=2 PSR_DIAGNOSTIC_HITS=1", ""},
// PSR.2 Stage 2 diagnostic variant (development only): reflected-ray origin 2 (exact) with the mirror's emulated
// normals rounded to nearest even, and per-pixel hit records. See PsrInPlaceReplace.hlsl.
{"PsrDiagnostics/PsrInPlaceReplaceExactNearestHits.hlsl", "PsrInPlaceReplace.hlsl",
    "PSR_REPLACEMENT_ORIGIN=2 PSR_MIRROR_HALF_ROUNDING=1 PSR_DIAGNOSTIC_HITS=1", ""},
// PSR.2 Stage 2 diagnostic variant (development only): reflected-ray origin 0 (lift) with per-pixel hit records. See
// PsrInPlaceReplace.hlsl.
{"PsrDiagnostics/PsrInPlaceReplaceLiftHits.hlsl", "PsrInPlaceReplace.hlsl",
    "PSR_REPLACEMENT_ORIGIN=0 PSR_DIAGNOSTIC_HITS=1", ""},

// ---- PsrK2 ----

// ---- SharcNv ----
// NVIDIA SHARC v1.8.3 update (training) library: PathTraceReference.hlsl with the SHARC update hooks and cache
// resampling (NVIDIA's multi-bounce feedback), compiled as lib_6_6 with -enable-16bit-types (SharcNv/ variant tree).
{"SharcNv/PathTraceSharcNvTraining.hlsl", "PathTraceReference.hlsl",
    "SHARC_UPDATE=1 PATH_TRACE_SHARC_NV_TRAINING=1", "PathTraceSharcNvTraining.hlsli"},
// NVIDIA SHARC v1.8.3 depth-matched diagnostic update library: as PathTraceSharcNvTraining.hlsl without cache
// resampling, so cached radiance holds only what the traced training paths add (compiled as lib_6_6 with
// -enable-16bit-types).
{"SharcNv/PathTraceSharcNvTrainingDepthMatched.hlsl", "PathTraceReference.hlsl",
    "SHARC_UPDATE=1 SHARC_ENABLE_CACHE_RESAMPLING=0 PATH_TRACE_SHARC_NV_TRAINING=1", "PathTraceSharcNvTraining.hlsli"},
// NVIDIA SHARC v1.8.3 depth-matched diagnostic update library: as PathTraceSharcNvTrainingSERSM69.hlsl without cache
// resampling, so cached radiance holds only what the traced training paths add (compiled as lib_6_9 with shader
// execution reordering and -enable-16bit-types).
{"SharcNv/PathTraceSharcNvTrainingDepthMatchedSERSM69.hlsl", "PathTraceReference.hlsl",
    "PATH_TRACE_SER=1 SHARC_UPDATE=1 SHARC_ENABLE_CACHE_RESAMPLING=0 PATH_TRACE_SHARC_NV_TRAINING=1",
    "PathTraceSharcNvTraining.hlsli"},
// NVIDIA SHARC v1.8.3 depth-matched diagnostic update library: as PathTraceSharcNvTrainingSM69.hlsl without cache
// resampling, so cached radiance holds only what the traced training paths add (compiled as lib_6_9 with
// -enable-16bit-types).
{"SharcNv/PathTraceSharcNvTrainingDepthMatchedSM69.hlsl", "PathTraceReference.hlsl",
    "SHARC_UPDATE=1 SHARC_ENABLE_CACHE_RESAMPLING=0 PATH_TRACE_SHARC_NV_TRAINING=1", "PathTraceSharcNvTraining.hlsli"},
// NVIDIA SHARC v1.8.3 update (training) library: PathTraceReference.hlsl with the SHARC update hooks and cache
// resampling (NVIDIA's multi-bounce feedback), compiled as lib_6_9 with shader execution reordering and
// -enable-16bit-types (SharcNv/ variant tree).
{"SharcNv/PathTraceSharcNvTrainingSERSM69.hlsl", "PathTraceReference.hlsl",
    "PATH_TRACE_SER=1 SHARC_UPDATE=1 PATH_TRACE_SHARC_NV_TRAINING=1", "PathTraceSharcNvTraining.hlsli"},
// NVIDIA SHARC v1.8.3 update (training) library: PathTraceReference.hlsl with the SHARC update hooks and cache
// resampling (NVIDIA's multi-bounce feedback), compiled as lib_6_9 with -enable-16bit-types (SharcNv/ variant tree).
{"SharcNv/PathTraceSharcNvTrainingSM69.hlsl", "PathTraceReference.hlsl",
    "SHARC_UPDATE=1 PATH_TRACE_SHARC_NV_TRAINING=1", "PathTraceSharcNvTraining.hlsli"},

// ---- ReSTIRPT ----
// M5.1 ReSTIR PT Enhanced (configuration B, Editor-only, experimental): the unified initial path sampling as a compute
// shader (cs_6_6, entry RestirPtInitialCS), compiled from PathTraceReference.hlsl in its compute form so it shares the
// surfaces, lights, BSDF primitives and inline radiance tracing: PATH_TRACE_DIRECT_COMPUTE (inline radiance rays),
// PATH_TRACE_SECONDARY_SHADOW_RAY_QUERY (inline visibility), PATH_TRACE_RAW_DIFFUSE_HIT_DISTANCE_LIBRARY (the raw-distance
// constant row). PATH_TRACE_RESTIR_PT_LIBRARY marks the build; the path tree itself is ReSTIRPT/RestirPtInitialBody.hlsli.
// No production library includes it.
{"ReSTIRPT/RestirPtInitial.hlsl", "PathTraceReference.hlsl",
    "PATH_TRACE_DIRECT_COMPUTE=1 PATH_TRACE_SECONDARY_SHADOW_RAY_QUERY=1 PATH_TRACE_RAW_DIFFUSE_HIT_DISTANCE_LIBRARY=1 "
    "PATH_TRACE_RESTIR_PT_LIBRARY=1 OPENPBR_LAYERED_LOBES=0", "ReSTIRPT/RestirPtInitialBody.hlsli"},
// M5.2: the same kernel with temporal reuse compiled in (RESTIR_PT_TEMPORAL), selected while temporal reuse is on; the
// row above carries none of the temporal code.
// M5.6 O0: the production kernel with the shared ReGIR candidates compiled in (RESTIR_PT_REGIR), selected only on frames
// whose ReGIR slots were built (more than 64 local lights, O0 on); the rows above carry none of its code.
{"ReSTIRPT/RestirPtInitialReGIR.hlsl", "PathTraceReference.hlsl",
    "PATH_TRACE_DIRECT_COMPUTE=1 PATH_TRACE_SECONDARY_SHADOW_RAY_QUERY=1 PATH_TRACE_RAW_DIFFUSE_HIT_DISTANCE_LIBRARY=1 "
    "PATH_TRACE_RESTIR_PT_LIBRARY=1 RESTIR_PT_REGIR=1 OPENPBR_LAYERED_LOBES=0", "ReSTIRPT/RestirPtInitialBody.hlsli"},
// Wall boiling (experimental, ReSTIRPTSettings::lightTracedBounce): the ReGIR kernel with light-traced bounce connections
// compiled in (RESTIR_PT_LIGHT_BOUNCE); the rows above carry none of its code.
// OpenPBR (2026-11-25): the four production kernels above are the base tier (OPENPBR_LAYERED_LOBES=0: coat, fuzz, thin
// film and anisotropy compiled out, MaterialLighting.hlsli). These layered twins compile those lobes in; ReSTIRPTPass
// prepares them only once a published material uses one (MaterialTablePublication::layeredLobes), as a set of their own.
{"ReSTIRPT/RestirPtInitialLayered.hlsl", "PathTraceReference.hlsl",
    "PATH_TRACE_DIRECT_COMPUTE=1 PATH_TRACE_SECONDARY_SHADOW_RAY_QUERY=1 PATH_TRACE_RAW_DIFFUSE_HIT_DISTANCE_LIBRARY=1 "
    "PATH_TRACE_RESTIR_PT_LIBRARY=1", "ReSTIRPT/RestirPtInitialBody.hlsli"},
{"ReSTIRPT/RestirPtInitialReGIRLayered.hlsl", "PathTraceReference.hlsl",
    "PATH_TRACE_DIRECT_COMPUTE=1 PATH_TRACE_SECONDARY_SHADOW_RAY_QUERY=1 PATH_TRACE_RAW_DIFFUSE_HIT_DISTANCE_LIBRARY=1 "
    "PATH_TRACE_RESTIR_PT_LIBRARY=1 RESTIR_PT_REGIR=1", "ReSTIRPT/RestirPtInitialBody.hlsli"},
// POM B2 (2026-11-26): the parallax tiers, each production kernel with the relief's own shadow at parallax occlusion
// mapping pixels compiled in (PATH_TRACE_SURFACE_DETAIL_RELIEF: the shell march for rays leaving the raster primary),
// without and with the OpenPBR layered lobes. ReSTIRPTPass prepares a tier only once a published material needs it
// (MaterialTablePublication::parallax), as a set of its own; the other tiers carry none of its code.
{"ReSTIRPT/RestirPtInitialRelief.hlsl", "PathTraceReference.hlsl",
    "PATH_TRACE_DIRECT_COMPUTE=1 PATH_TRACE_SECONDARY_SHADOW_RAY_QUERY=1 PATH_TRACE_RAW_DIFFUSE_HIT_DISTANCE_LIBRARY=1 "
    "PATH_TRACE_RESTIR_PT_LIBRARY=1 PATH_TRACE_SURFACE_DETAIL_RELIEF=1 OPENPBR_LAYERED_LOBES=0",
    "ReSTIRPT/RestirPtInitialBody.hlsli"},
{"ReSTIRPT/RestirPtInitialReGIRRelief.hlsl", "PathTraceReference.hlsl",
    "PATH_TRACE_DIRECT_COMPUTE=1 PATH_TRACE_SECONDARY_SHADOW_RAY_QUERY=1 PATH_TRACE_RAW_DIFFUSE_HIT_DISTANCE_LIBRARY=1 "
    "PATH_TRACE_RESTIR_PT_LIBRARY=1 RESTIR_PT_REGIR=1 PATH_TRACE_SURFACE_DETAIL_RELIEF=1 OPENPBR_LAYERED_LOBES=0",
    "ReSTIRPT/RestirPtInitialBody.hlsli"},
{"ReSTIRPT/RestirPtInitialLayeredRelief.hlsl", "PathTraceReference.hlsl",
    "PATH_TRACE_DIRECT_COMPUTE=1 PATH_TRACE_SECONDARY_SHADOW_RAY_QUERY=1 PATH_TRACE_RAW_DIFFUSE_HIT_DISTANCE_LIBRARY=1 "
    "PATH_TRACE_RESTIR_PT_LIBRARY=1 PATH_TRACE_SURFACE_DETAIL_RELIEF=1",
    "ReSTIRPT/RestirPtInitialBody.hlsli"},
{"ReSTIRPT/RestirPtInitialReGIRLayeredRelief.hlsl", "PathTraceReference.hlsl",
    "PATH_TRACE_DIRECT_COMPUTE=1 PATH_TRACE_SECONDARY_SHADOW_RAY_QUERY=1 PATH_TRACE_RAW_DIFFUSE_HIT_DISTANCE_LIBRARY=1 "
    "PATH_TRACE_RESTIR_PT_LIBRARY=1 RESTIR_PT_REGIR=1 PATH_TRACE_SURFACE_DETAIL_RELIEF=1",
    "ReSTIRPT/RestirPtInitialBody.hlsli"},
// M5.2 C0: test-only variants of the same kernel, isolated so production B never compiles their state (it lowered
// occupancy): the T-2.1 self-shift and its diagnostics (RESTIR_PT_DIAGNOSTICS), and the reconnection visibility bench
// (RESTIR_PT_VISIBILITY_BENCH). ReSTIRPTPass selects one only when its diagnostic setting is on. Both are base tier
// (OpenPBR's coat, fuzz, thin film and anisotropy compiled out), which keeps the pass's compile time down.
// Cooked-game port (2026-11-26): each kernel above with the SHARC radiance cache at x3 compiled in (RESTIR_PT_SHARC; native
// 16-bit types, ShaderCompiler::UsesNative16BitTypes). ReSTIRPTPass selects these twins exactly when NVIDIA SHARC is usable
// on the device. They replace the argument the whole ReSTIRPT/ tree used to get at runtime (ShaderCompiler::SetRestirPtSharc),
// so a packaged game's bootstrap can hold both choices under their own names.
{"ReSTIRPT/RestirPtInitialSharc.hlsl", "ReSTIRPT/RestirPtInitial.hlsl", "RESTIR_PT_SHARC=1", ""},
{"ReSTIRPT/RestirPtInitialReGIRSharc.hlsl", "ReSTIRPT/RestirPtInitialReGIR.hlsl", "RESTIR_PT_SHARC=1", ""},
{"ReSTIRPT/RestirPtInitialLayeredSharc.hlsl", "ReSTIRPT/RestirPtInitialLayered.hlsl", "RESTIR_PT_SHARC=1", ""},
{"ReSTIRPT/RestirPtInitialReGIRLayeredSharc.hlsl", "ReSTIRPT/RestirPtInitialReGIRLayered.hlsl",
    "RESTIR_PT_SHARC=1", ""},
{"ReSTIRPT/RestirPtInitialReliefSharc.hlsl",
    "ReSTIRPT/RestirPtInitialRelief.hlsl", "RESTIR_PT_SHARC=1", ""},
{"ReSTIRPT/RestirPtInitialReGIRReliefSharc.hlsl",
    "ReSTIRPT/RestirPtInitialReGIRRelief.hlsl", "RESTIR_PT_SHARC=1", ""},
{"ReSTIRPT/RestirPtInitialLayeredReliefSharc.hlsl",
    "ReSTIRPT/RestirPtInitialLayeredRelief.hlsl", "RESTIR_PT_SHARC=1", ""},
{"ReSTIRPT/RestirPtInitialReGIRLayeredReliefSharc.hlsl",
    "ReSTIRPT/RestirPtInitialReGIRLayeredRelief.hlsl", "RESTIR_PT_SHARC=1", ""},
