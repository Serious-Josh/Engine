// RTXPT.1 progressive Monte Carlo reference path tracer (experimental, opt-in).
//
// One raygen thread per pixel runs an iterative path loop: camera ray, BSDF continuation and next-event
// estimation at every non-delta vertex. Environment radiance arrives only along traced rays that miss
// all geometry, so an opaque sealed room receives exactly zero environment light. No prefiltered IBL,
// irradiance cube, AO or history from the legacy renderer is read.
//
// Accumulation: accumulationTexture stores the running mean in RGBA32F. With n previous samples and s new
// samples, mean' = mean * n / (n + s) + sum / (n + s). n = 0 ignores previous contents entirely.

// Physical sky S5B: table lights through the clouds' moon shadow (SceneLights.hlsli; SceneLightMoonCloudShadow is defined below).
#define SCENE_LIGHTS_MOON_CLOUD_SHADOW 1
// Emissive mesh lights: table lights of type SCENE_LIGHT_MESH are sampled here (PathTraceSampleMeshLight, defined below).
#define PATH_TRACE_MESH_LIGHTS 1
#include "SceneDepth.hlsli"
#include "PathTraceBSDF.hlsli"
#include "PathTraceLights.hlsli"
#include "SkyFrame.hlsli"
// Physical sky S5: RtxdiLights.hlsli shades the sun through the cloud shadow (SkyFrameInfoIndexForLights, defined below).
#define SKY_FRAME_HAS_INFO_FUNCTION 1
uint SkyFrameInfoIndexForLights();
// OpenPBR path-traced AO: the raster primary reads the G-buffer's material AO (PathTracePrimaryOcclusion, defined below).
#define PATH_TRACE_PRIMARY_HAS_OCCLUSION 1
float PathTracePrimaryOcclusion(uint2 pixel);
// OpenPBR anisotropy: the raster primary's tangent (PathTracePrimaryTangent, defined below). Set while a previous frame's
// G-buffer is decoded, whose pixels the current identity target does not describe.
#define PATH_TRACE_PRIMARY_HAS_TANGENT 1
uint PathTracePrimaryTangent(uint2 pixel, float3 origin, float3 position, uint materialIndex);
static bool g_pathTracePrimaryPreviousFrame = false;
// Layer maps at the raster primary (PathTracePrimaryLayerMaps, defined below).
#define PATH_TRACE_PRIMARY_HAS_LAYER_MAPS 1
void PathTracePrimaryLayerMaps(uint2 pixel, StructuredBuffer<GPUMaterial> materials, uint materialIndex, float3 baseColor,
    inout GPUMaterial material);
// Vertex colors at the raster primary: the coat, fuzz and specular routes (PathTracePrimaryVertexColor, defined below).
#define PATH_TRACE_PRIMARY_HAS_VERTEX_COLOR 1
void PathTracePrimaryVertexColor(uint2 pixel, StructuredBuffer<GPUMaterial> materials, uint materialIndex,
    inout GPUMaterial material);
// Decal phase P2: the decal specular weight at the raster primary (PathTracePrimaryDecalExtras, defined below).
#define PATH_TRACE_PRIMARY_HAS_DECAL_EXTRAS 1
void PathTracePrimaryDecalExtras(uint2 pixel, inout GPUMaterial material);
#include "PathTracePrimarySurface.hlsli"
#include "RayTracingInstanceData.hlsli"
#include "MaterialVertexColor.hlsli"
#include "MaterialAlphaTest.hlsli"
#include "RayCone.hlsli"
#include "MipFeedback.hlsli"
#include "SceneRayMask.hlsli"
// Decal phase P1: decals at ray-traced hits (PathTraceApplyDecals). Phase P2: height-blended decals read the hit material's
// height map at the hit's UV (SurfaceAccumulationReceiverHeight, below).
#define SURFACE_ACCUMULATION_HAS_RECEIVER_HEIGHT 1
#include "SurfaceAccumulation.hlsli"
// Close-range displacement (§5.11): the reference path tracer marches the residual relief at hits on displaced ray tracing
// meshes (PathTraceClosestHitBody.hlsli); its other libraries do not.
#if !defined(PATH_TRACE_RESTIR_PT_LIBRARY) && !defined(PATH_TRACE_RESTIR_DI_LIBRARY) &&     !defined(PATH_TRACE_RAW_DIFFUSE_HIT_DISTANCE_LIBRARY) && !defined(PATH_TRACE_DIRECT_COMPUTE)
#define PATH_TRACE_HIT_RESIDUAL_RELIEF 1
#endif
#if (defined(PATH_TRACE_RESTIR_PT_LIBRARY) && defined(PATH_TRACE_SURFACE_DETAIL_RELIEF)) || defined(PATH_TRACE_HIT_RESIDUAL_RELIEF)
// POM B2: the relief's own shadow on rays that leave a parallax occlusion mapping pixel's raster primary (the shell
// march).
#include "SurfaceDetail.hlsli"
#endif
// PT.2B: who estimates the HDRI at the ReSTIR DI vertex; read by the ReSTIR DI direct pass and by every split indirect pass.
#include "RtxdiEnvironmentConfig.hlsli"

// RTXPT.3: the compute wrappers in DirectLighting/ compile this file with PATH_TRACE_RESTIR_DI_LIBRARY defined, for the
// ReSTIR DI direct pass. Every RTXDI addition below is inside that specialization, so this library (the reference,
// raster-primary, pixel-centre and ReSTIR DI indirect pipelines) contains no RTXDI code and does not depend on the
// RTXDI SDK headers.
#ifdef PATH_TRACE_RESTIR_DI_LIBRARY
// RTXDI types for constants b2 and the application bridge. RTXDI presampling is not used.
#define RTXDI_ENABLE_PRESAMPLING 0
#include "RtxdiLights.hlsli"
#include "Rtxdi/RtxdiParameters.h"
#include "Rtxdi/DI/ReSTIRDIParameters.h"
#endif

// SER S1: SM 6.7+ libraries (the SM69 wrappers) require payload access qualifiers. Both macros expand to
// nothing below SM 6.7, so the lib_6_6 bytecode is unchanged. Every field stays caller-written and caller-read,
// so the caller's initial values survive a miss exactly as they do without qualifiers.
#if __SHADER_TARGET_MAJOR > 6 || (__SHADER_TARGET_MAJOR == 6 && __SHADER_TARGET_MINOR >= 7)
#define PATH_TRACE_RAY_PAYLOAD [raypayload]
#define PATH_TRACE_PAYLOAD_ACCESS(access) : access
#else
#define PATH_TRACE_RAY_PAYLOAD
#define PATH_TRACE_PAYLOAD_ACCESS(access)
#endif

struct PATH_TRACE_RAY_PAYLOAD PathTracePayload
{
    // Negative on a miss.
    float hitDistance PATH_TRACE_PAYLOAD_ACCESS(write(caller, closesthit, miss) : read(caller));
    float3 geometricNormal PATH_TRACE_PAYLOAD_ACCESS(write(caller, closesthit) : read(caller));
    float3 shadingNormal PATH_TRACE_PAYLOAD_ACCESS(write(caller, closesthit) : read(caller));
    float2 uv PATH_TRACE_PAYLOAD_ACCESS(write(caller, closesthit) : read(caller));
    uint materialIndex PATH_TRACE_PAYLOAD_ACCESS(write(caller, closesthit) : read(caller));
    // OpenPBR: the smooth interpolated normal of a coated material and the tangent of an anisotropic one
    // (OpenPBRPackUnitVector; OPENPBR_PACKED_VECTOR_NONE otherwise).
    uint packedSmoothNormal PATH_TRACE_PAYLOAD_ACCESS(write(caller, closesthit) : read(caller));
    uint packedTangent PATH_TRACE_PAYLOAD_ACCESS(write(caller, closesthit) : read(caller));
    // The mesh's vertex color (VertexColorPack), white where the material does not use it.
    uint vertexColor PATH_TRACE_PAYLOAD_ACCESS(write(caller, closesthit) : read(caller));
    // Memory phase D: the hit's texture logFootprint and triangle curvature (RayConePackHit); level 0 without a cone.
    uint rayConeHit PATH_TRACE_PAYLOAD_ACCESS(write(caller, closesthit) : read(caller));
};

struct PATH_TRACE_RAY_PAYLOAD PathTraceVisibilityPayload
{
    uint visible PATH_TRACE_PAYLOAD_ACCESS(write(caller, miss) : read(caller));
#if defined(PATH_TRACE_TRANSMISSION)
    // P-03: the opted-in glass the ray crossed (PathTraceVisibilityAnyHit).
    float3 tint PATH_TRACE_PAYLOAD_ACCESS(write(caller, anyhit) : read(caller, anyhit));
#endif
};


cbuffer PathTraceConstants : register(b0)
{
    row_major float4x4 inverseViewProjection;

    uint2 resolution;
    uint accumulatedSamples;
    uint samplesPerFrame;

    uint maxPathDepth;
    uint russianRouletteDepth;
    uint instanceDataIndex;
    uint materialBufferIndex;

    uint environmentTextureIndex;
    uint environmentConditionalCDFIndex;
    uint environmentMarginalCDFIndex;
    uint environmentWidth;

    uint environmentHeight;
    float environmentTotalWeight;
    uint materialTableIndex;
    uint materialAverageTableIndex;

    float3 sunDirectionToLight;
    float sunCosAngularRadius;

    float3 sunIrradiance;
    uint randomSeed;

    uint materialTableCosineMapping;
    // RTXPT D.1B.2 signal extraction, read only by the *Extract* ray generations: the raw UAVs of the diffuse and
    // specular RGBA16F outputs, and of the per-sample vertex-0 diffuse direct radiance of split ReSTIR DI (laid out
    // like splitDirectRadianceIndex).
    uint diffuseOutputIndex;
    uint specularOutputIndex;
    uint splitDirectDiffuseIndex;

    // RTXPT.2 R3, appended: read only by PathTraceRasterPrimaryRayGeneration.
    row_major float4x4 inverseCameraRelativeViewProjection;

    float3 cameraPosition;
    uint gBufferDepthIndex;

    uint gBufferMaterialIndex;
    uint gBufferSurfaceIndex;
    uint gBufferGeometricNormalIndex;
    // RTXPT.3 ReSTIR DI: the raw UAV of the per-sample vertex-0 direct radiance, written by the direct pass
    // (PathTraceReSTIRDIDirectCS) and read by PathTraceReSTIRDISplitIndirectRayGeneration.
    uint splitDirectRadianceIndex;

#ifdef PATH_TRACE_RAW_DIFFUSE_HIT_DISTANCE_LIBRARY
    // NRD.RELAX.2, appended: the raw UAV of the R32F raw primary diffuse hit distance, written only by the extraction ray
    // generations; PATH_TRACE_NO_RAW_DIFFUSE_HIT_DISTANCE (the default) writes nothing.
    // The following padding word now holds the optional Reference counter UAV index.
    // Ordinary libraries reserve the same row so its offset is always 276.
    uint rawDiffuseHitDistanceIndex;
    uint referenceRayCountIndex;
    uint rawDiffuseHitDistancePadding;
    // Layer maps: the layer map UV target (MaterialLoadLayerMapUV), or 0xFFFFFFFF.
    uint gBufferLayerMapUVIndex;
#else
    uint unusedRawDiffuseHitDistanceIndex;
    uint referenceRayCountIndex;
    uint referenceRayCountPadding;
    uint gBufferLayerMapUVIndex;
#endif

    // Physical sky S3, appended: the published sky-view map for camera rays and delta-mirror misses, or 0xFFFFFFFF.
    uint skyBackgroundIndex;
    // S4: 1 when skyBackgroundIndex is an HDRI sky's background equirect, 0 for a sky-view map.
    uint skyBackgroundEquirect;
    // S5: the physical sky's frame information (SkyFrame.hlsli), or 0xFFFFFFFF.
    uint skyFrameInfoIndex;
    // OpenPBR path-traced AO (former padding): the G-buffer motion target, whose alpha holds the material AO, for the
    // raster primary (PathTracePrimaryOcclusion), or 0xFFFFFFFF.
    uint gBufferMotionIndex;

    // ReSTIR PT brightness (2026-11-26), appended: the indirect luminance clamp's threshold (PathTraceIndirectClampScale),
    // PATH_TRACE_INDIRECT_LUMINANCE_CLAMP in the real-time modes and 0 (no clamp) in the reference mode.
    float indirectLuminanceClamp;
    // ReSTIR GI for the hybrid (step 1, former padding): the raw UAV of the per-pixel GI samples (four 12-byte planes, as
    // the split direct radiance), or 0xFFFFFFFF.
    uint hybridGiSampleIndex;
    // Forward transparency F0 (former padding): GPU value per nit of material emission (the reference exposure's render
    // scale) when the published material table has an emissive material (PathTraceHitEmission reads hit materials only
    // then), 0 otherwise.
    float sceneEmissionScale;
    // Emissive mesh lights (former padding): the frame's mesh light count (high 16 bits) and the descriptor index of their
    // buffer (low 16 bits; MeshLightBuffer), 0 on frames without them (every frame but hybrid path-traced ones). The mesh
    // lights follow the scene's Lights in the light table, so the path tracer reads count + scene lights (sceneLightCount).
    uint pathTraceMeshLights;

    // Vertex colors: the raster primary's vertex color target, or 0xFFFFFFFF.
    uint vertexColorPrimaryIndex;
    // Memory phase D (former padding): the material texture mip bias of DLSS/RR frames (the raster's textureMipBias), which
    // scales raster-primary ray cones (PathTraceRasterPrimaryCone).
    float rayConeMipBias;
    // Decal phase P1 (former padding): the decal tables' frame element (SurfaceAccumulation.hlsli), or 0xFFFFFFFF without
    // decals this frame.
    uint decalFrameIndex;
    // Decal phase P2: the SurfaceExtras target (PathTracePrimaryDecalExtras), or 0xFFFFFFFF.
    uint decalExtrasIndex;
};

// The raster primary's material AO from the G-buffer (PathTracePrimarySurface.hlsli); 1 without a motion target.
float PathTracePrimaryOcclusion(uint2 pixel)
{
    if(gBufferMotionIndex == 0xFFFFFFFFu)
    {
        return 1.0f;
    }

    Texture2D<float4> motionTexture = ResourceDescriptorHeap[gBufferMotionIndex];
    return saturate(motionTexture.Load(int3(pixel, 0)).a);
}

cbuffer SceneLightConstants : register(b1)
{
    // The scene's Lights (every consumer's count); the path tracer's table continues with this frame's mesh lights.
    uint sceneLightTableCount;
    uint sceneLightBufferIndex;
    uint2 sceneLightPadding;
};

// Emissive mesh lights: the path tracer's light count (the scene's Lights, then the mesh lights), read by every table-light
// loop, light list check and RTXDI bridge below.
#define sceneLightCount (sceneLightTableCount + (pathTraceMeshLights >> 16u))

// Area lights (A5): bit 31 of sceneLightPadding.y (Renderer AreaLightFrameFlag), set when the frame's table holds Area
// Lights. Every library reads it (the sampled-NEE mode bits below use 0..16), so frames without Area Lights skip the panel
// test of traced rays.
static const uint PATH_TRACE_AREA_LIGHTS_FLAG = 1u << 31;

bool PathTraceFrameHasAreaLights()
{
    return (sceneLightPadding.y & PATH_TRACE_AREA_LIGHTS_FLAG) != 0u;
}

uint PathTraceMeshLightCount()
{
    return pathTraceMeshLights >> 16u;
}

bool PathTraceMeshLightsActive()
{
    return PathTraceMeshLightCount() != 0u;
}

// The mesh light buffer header's tuning (MeshLights.h): x the range scale (metres per sqrt(nit)), y the MIS reference area
// (square metres). Read only while mesh lights are active.
float2 PathTraceMeshLightTuning()
{
    ByteAddressBuffer meshLights = ResourceDescriptorHeap[pathTraceMeshLights & 0xFFFFu];
    return asfloat(meshLights.Load2(4u));
}

// A light sample as the shading vertex `surface` uses it: a mesh light's point carries its MIS weight against BSDF-sampled
// hits, w = p / (p + q) (PathTraceLights.hlsli), in its radiance; every other sample is unchanged. Every caller that shades,
// ranks or stores a table-light sample applies it once, right after sampling.
PathTraceLightSample PathTraceWeightMeshLightSample(PathTraceSurface surface, PathTraceLightSample lightSample)
{
    if(lightSample.valid && lightSample.misDensity > 0.0f && !g_meshLightCandidate)
    {
        const float bsdfPdf = max(PathTracePdf(surface, lightSample.direction), 0.0f);
        lightSample.radiance *= lightSample.misDensity / (lightSample.misDensity + bsdfPdf);
    }

    return lightSample;
}

PathTraceLightSample PathTraceSampleTableLightFor(PathTraceSurface surface, GPULight light, float3 position)
{
    return PathTraceWeightMeshLightSample(surface, PathTraceSampleTableLight(light, position));
}

#ifdef PATH_TRACE_SAMPLED_NEE
// M4.2A experimental sampled indirect NEE: compiled only into the M42A twin libraries (ENGINE_SAMPLED_NEE=1); production
// libraries never read sceneLightPadding. sceneLightPadding.x is the shared light-sampling buffer's descriptor index
// (LightSamplingBuffer, published with this frame's light table) and sceneLightPadding.y the mode:
//   bit 0      sampled finite-light NEE at vertices >= 1 (otherwise the exhaustive loop below);
//   bits 1-4   K, the RIS candidate count (2..8);
//   bit 5      test only: no indirect luminance clamp on next-event estimates;
//   bit 6      test only: no indirect luminance clamp anywhere (next-event estimates, misses, cache queries);
//   bits 7-8   M4.2B clamp policy for the sampled finite-light estimate: 0 joint (clamped with the vertex's sun, HDRI and
//              directional estimates, as exhaustive NEE), 1 exempt (only the rest is clamped), 2 separate (each part clamped
//              on its own);
//   bits 9-10  M4.2B RIS target tempering: p_hat^gamma with gamma 1, 0.75 or 0.5 (any target positive wherever the
//              contribution is keeps the estimator unbiased; a flatter one lets occluded bright lights dominate less).
#include "LightSampling.hlsli"

static const uint PATH_TRACE_SAMPLED_NEE_ENABLED = 1u;
static const uint PATH_TRACE_SAMPLED_NEE_CANDIDATE_SHIFT = 1u;
static const uint PATH_TRACE_SAMPLED_NEE_CANDIDATE_MASK = 0xFu;
static const uint PATH_TRACE_SAMPLED_NEE_NO_NEE_CLAMP = 1u << 5;
static const uint PATH_TRACE_SAMPLED_NEE_NO_CLAMP = 1u << 6;
static const uint PATH_TRACE_SAMPLED_NEE_CLAMP_POLICY_SHIFT = 7u;
static const uint PATH_TRACE_SAMPLED_NEE_CLAMP_JOINT = 0u;
static const uint PATH_TRACE_SAMPLED_NEE_CLAMP_SEPARATE = 2u;
static const uint PATH_TRACE_SAMPLED_NEE_TEMPER_SHIFT = 9u;
// M4.2C: SHARC training's own switch and clamp policy, so its estimator is chosen apart from the image's.
static const uint PATH_TRACE_SAMPLED_NEE_TRAINING = 1u << 11;
static const uint PATH_TRACE_SAMPLED_NEE_TRAINING_CLAMP_POLICY_SHIFT = 12u;
// ReSTIR DI estimator update (phase 1, experimental): the finite-light proposal, bits 14-15:
//   0  M4.2 fixed allocation (K - 1 uniform cell draws + 1 power-weighted wide draw; global outside the grid);
//   1  ReSTIR PT's deeper-vertex rule: K uniform draws over the union of the cell's nominal list and the wide pool;
//   2  as 1, but the first bounce (vertex 1) walks the whole union with ReSTIR PT's adaptive systematic sampler.
// Bit 16: ReSTIR PT's candidate counts per vertex (K at the first bounce, then K 4 / (v + 1)^2: 3 and 2 for K = 8).
static const uint PATH_TRACE_SAMPLED_NEE_PROPOSAL_SHIFT = 14u;
static const uint PATH_TRACE_SAMPLED_NEE_PROPOSAL_M42 = 0u;
static const uint PATH_TRACE_SAMPLED_NEE_PROPOSAL_WALK = 2u;
static const uint PATH_TRACE_SAMPLED_NEE_VERTEX_CANDIDATES = 1u << 16;

// The mode bit that enables the sampled estimator in this library: SHARC training's, or the image's.
#ifdef PATH_TRACE_SHARC_NV_TRAINING
#define PATH_TRACE_SAMPLED_NEE_ACTIVE PATH_TRACE_SAMPLED_NEE_TRAINING
#else
#define PATH_TRACE_SAMPLED_NEE_ACTIVE PATH_TRACE_SAMPLED_NEE_ENABLED
#endif

// M4.2B: the sampled finite-light estimate of the current vertex when the clamp policy keeps it apart from the rest of
// the vertex's next-event estimate (exempt or separate), consumed and reset by the vertex loop's clamp.
static float3 g_pathTraceSampledFinite = float3(0.0f, 0.0f, 0.0f);
static float3 g_pathTraceSampledFiniteDiffuse = float3(0.0f, 0.0f, 0.0f);

uint PathTraceSampledNeeClampPolicy()
{
#ifdef PATH_TRACE_SHARC_NV_TRAINING
    return (sceneLightPadding.y >> PATH_TRACE_SAMPLED_NEE_TRAINING_CLAMP_POLICY_SHIFT) & 3u;
#else
    return (sceneLightPadding.y >> PATH_TRACE_SAMPLED_NEE_CLAMP_POLICY_SHIFT) & 3u;
#endif
}

// The RIS target from the unshadowed contribution's luminance, tempered per the mode.
float PathTraceSampledNeeTarget(float luminance)
{
    const uint temper = (sceneLightPadding.y >> PATH_TRACE_SAMPLED_NEE_TEMPER_SHIFT) & 3u;
    return temper == 0u ? luminance : (temper == 1u ? pow(luminance, 0.75f) : sqrt(luminance));
}

// The path vertex whose next-event estimate is being computed (set by the vertex loop; 0 elsewhere, so primary and
// non-loop callers keep the exhaustive estimator).
static uint g_pathTraceNeeVertex = 0u;

#endif

#ifdef PATH_TRACE_RESTIR_DI_LIBRARY
// RTXPT.3, read only by the ReSTIR DI direct pass (PathTraceReSTIRDIDirectCS), whose pipeline alone binds b2.
// Identical layout to PathTraceRtxdiConstants (RtxdiShaderData.h).
cbuffer RtxdiConstants : register(b2)
{
    RTXDI_LightBufferParameters rtxdiLightBuffer;
    RTXDI_ReservoirBufferParameters rtxdiReservoirBuffer;

    uint rtxdiReservoirBufferIndex;
    uint rtxdiLocalLightSamples;
    uint rtxdiInfiniteLightSamples;
    // WNP.2: 1 shadow-tests the selected initial sample (RtxdiBridgeInitialVisible).
    uint rtxdiInitialVisibility;

    // PT.2B: the raw SRV of the frame's light data (RtxdiLightDataLayout) and its record count.
    uint rtxdiLightDataIndex;
    uint rtxdiCurrentLightCount;
    // PT.2B, Reservoir environment strategy only: environment and BSDF candidates per path sample.
    uint rtxdiEnvironmentSamples;
    uint rtxdiBrdfSamples;

    uint rtxdiNeighborOffsetsIndex;
    uint rtxdiMotionIndex;
    // PT.2A: 1 lets final shading reuse the initial-visibility result for a provably identical ray.
    uint rtxdiReuseInitialVisibility;
    // ReSTIR GI temporal reuse: the frame's permutation-sampling random number.
    uint rtxdiGiRandomNumber;

    RTXDI_RuntimeParameters rtxdiRuntime;

    // ReSTIR GI reuse: the previous frame's G-buffer and camera; valid while rtxdiGiHistoryValid is 1.
    uint rtxdiPreviousDepthIndex;
    uint rtxdiPreviousSurfaceIndex;
    uint rtxdiPreviousGeometricNormalIndex;
    uint rtxdiPreviousMaterialIndex;

    float3 rtxdiPreviousCameraPosition;
    uint rtxdiPadding0;
    float3 rtxdiCameraForward;
    // ReSTIR GI for the hybrid (step 2, former padding): the GI reservoirs (structured UAV), or 0xFFFFFFFF; whether last
    // frame's GI reservoirs may be reused.
    uint rtxdiGiReservoirIndex;
    float3 rtxdiPreviousCameraForward;
    uint rtxdiGiHistoryValid;

    row_major float4x4 rtxdiPreviousInverseCameraRelativeViewProjection;

    // ReSTIR GI boiling filter by distance (2026-12-06, appended; PathTraceHybridGiBoilingStrength).
    float rtxdiGiBoilingNear;
    float rtxdiGiBoilingFar;
    float rtxdiGiBoilingStart;
    float rtxdiGiBoilingEnd;
    uint rtxdiGiBoilingByDistance;
    uint rtxdiPadding1;
    uint rtxdiGiBoilingPadding;
    // Matter MP6 feedback 3 (PathTraceRtxdiConstants::matterEmberBlock): the ember block's first light index (bits 0-21) and size
    // (bits 22-31), or 0.
    uint rtxdiMatterEmberBlock;
};
#endif

SamplerState materialSampler : register(s0);
SamplerState environmentSampler : register(s1);

RaytracingAccelerationStructure scene : register(t0);

RWTexture2D<float4> accumulationTexture : register(u0);
RWTexture2D<float4> outputTexture : register(u1);
// [0..1] rays traced (64-bit), [2..3] completed path samples (64-bit), [4] rejected non-finite samples.
RWTexture2D<uint> statisticsTexture : register(u2);

static const uint PATH_TRACE_MISS_RADIANCE = 0u;
static const uint PATH_TRACE_MISS_VISIBILITY = 1u;
static const float PATH_TRACE_HALF_MAXIMUM = 65504.0f;

// -----------------------------------------------------------------------------
// Random numbers: PCG32, seeded per pixel and per global sample index.
// -----------------------------------------------------------------------------

uint PathTraceHash(uint value)
{
    uint state = value * 747796405u + 2891336453u;
    uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

struct PathTraceRandom
{
    uint state;
};

PathTraceRandom PathTraceCreateRandom(uint2 pixel, uint sampleIndex)
{
    PathTraceRandom random;
    random.state = PathTraceHash(pixel.x ^ PathTraceHash(pixel.y ^ PathTraceHash(sampleIndex ^ PathTraceHash(randomSeed))));
    return random;
}

float PathTraceNextFloat(inout PathTraceRandom random)
{
    random.state = random.state * 747796405u + 2891336453u;
    uint word = ((random.state >> ((random.state >> 28u) + 4u)) ^ random.state) * 277803737u;
    word = (word >> 22u) ^ word;
    return float(word >> 8u) * (1.0f / 16777216.0f);
}

#ifdef PATH_TRACE_SAMPLED_NEE
// The same PCG step as PathTraceNextFloat, returning the whole uniformly distributed 32-bit output word (the light-sampling
// draws' probabilities assume uniform uint32 inputs).
uint PathTraceNextUint(inout PathTraceRandom random)
{
    random.state = random.state * 747796405u + 2891336453u;
    uint word = ((random.state >> ((random.state >> 28u) + 4u)) ^ random.state) * 277803737u;
    return (word >> 22u) ^ word;
}
#endif

float2 PathTraceNextFloat2(inout PathTraceRandom random)
{
    float x = PathTraceNextFloat(random);
    float y = PathTraceNextFloat(random);
    return float2(x, y);
}

float3 PathTraceNextFloat3(inout PathTraceRandom random)
{
    float x = PathTraceNextFloat(random);
    float y = PathTraceNextFloat(random);
    float z = PathTraceNextFloat(random);
    return float3(x, y, z);
}

float4 PathTraceNextFloat4(inout PathTraceRandom random)
{
    float2 first = PathTraceNextFloat2(random);
    float2 second = PathTraceNextFloat2(random);
    return float4(first, second);
}

// -----------------------------------------------------------------------------
// Scene access
// -----------------------------------------------------------------------------

PathTraceEnvironment PathTraceFrameEnvironment()
{
    PathTraceEnvironment environment;
    environment.textureIndex = environmentTextureIndex;
    environment.conditionalCDFIndex = environmentConditionalCDFIndex;
    environment.marginalCDFIndex = environmentMarginalCDFIndex;
    environment.width = environmentWidth;
    environment.height = environmentHeight;
    environment.totalWeight = environmentTotalWeight;
    return environment;
}

uint SkyFrameInfoIndexForLights()
{
    return skyFrameInfoIndex;
}

float SceneLightMoonCloudShadow(float3 surfacePosition)
{
    return SkyFrameMoonCloudShadow(skyFrameInfoIndex, surfacePosition);
}

PathTraceSun PathTraceFrameSun()
{
    PathTraceSun sun;
    sun.directionToSun = sunDirectionToLight;
    sun.cosAngularRadius = sunCosAngularRadius;
    sun.irradiance = sunIrradiance;
    return sun;
}

#ifdef PATH_TRACE_RESTIR_DI_LIBRARY
// -----------------------------------------------------------------------------
// RTXPT.3 RTXDI application bridge inputs (ReSTIR DI variant only): the frame's own lights and HDRI.
// -----------------------------------------------------------------------------

// PT.2B: a light of this frame's set, from the light data. Only this frame's lights are kept, so a previous frame's light
// (RTXDI's callbacks can ask for one; nothing here does) and any index outside the set are no light.
GPULight RtxdiBridgeLoadLight(uint lightIndex, bool previousFrame)
{
    if(previousFrame || lightIndex >= rtxdiCurrentLightCount)
    {
        return RtxdiInvalidLightRecord();
    }

    ByteAddressBuffer lightData = ResourceDescriptorHeap[rtxdiLightDataIndex];
    // Area lights: their extension records are in the scene light buffer.
    SceneLightSetBufferIndex(sceneLightBufferIndex);
    return RtxdiLoadLightRecord(lightData, lightIndex * RTXDI_LIGHT_RECORD_BYTES);
}

PathTraceEnvironment RtxdiBridgeEnvironment()
{
    return PathTraceFrameEnvironment();
}

RWStructuredBuffer<RTXDI_PackedDIReservoir> RtxdiReservoirs()
{
    return ResourceDescriptorHeap[rtxdiReservoirBufferIndex];
}

#define RTXDI_BRIDGE_ENVIRONMENT_SAMPLER environmentSampler
#define RTXDI_LIGHT_RESERVOIR_BUFFER RtxdiReservoirs()
#define RTXDI_BRIDGE_TRACED_INITIAL_VISIBILITY 1
// ReSTIR DI estimator update (2026-12-01, default): RTXDI's target from the light base-layer model
// (RtxdiApplicationBridge.hlsli).
#define RTXDI_BRIDGE_CHEAP_TARGET 1
#include "RtxdiApplicationBridge.hlsli"
#endif

// Ray Tracing Gems, chapter 6 (Waechter and Binder): scale-independent self-intersection offset.
float3 PathTraceOffsetRayOrigin(float3 position, float3 normal)
{
    const float originThreshold = 1.0f / 32.0f;
    const float floatScale = 1.0f / 65536.0f;
    const float integerScale = 256.0f;

    int3 integerOffset = int3(integerScale * normal);
    float3 integerOffsetPosition = asfloat(asint(position) + select(position < 0.0f, -integerOffset, integerOffset));
    return select(abs(position) < originThreshold, position + floatScale * normal, integerOffsetPosition);
}

// P-13: the origin of a ray leaving a surface point. A direction below a translucent sheet leaves through the far side:
// the point first moves surface.rayBackLift under its geometric normal (a raster primary sits lifted above the surface),
// then the offset runs along -n_g. Every other ray keeps the view-side offset (PathTraceOffsetRayOrigin along n_g).
float3 PathTraceSurfaceRayOrigin(float3 position, PathTraceSurface surface, float3 direction)
{
    if(PathTraceTranslucent(surface) && dot(surface.geometricNormal, direction) < 0.0f)
    {
        return PathTraceOffsetRayOrigin(position - surface.geometricNormal * surface.rayBackLift,
            -surface.geometricNormal);
    }

    return PathTraceOffsetRayOrigin(position, surface.geometricNormal);
}

// Enabled only by the Reference raygen. Other modes never write these counters.
static bool g_referenceRayCounts = false;
void PathTraceCountReferenceRay(uint category)
{
    if(g_referenceRayCounts)
    {
        RWByteAddressBuffer counts = ResourceDescriptorHeap[referenceRayCountIndex];
        uint previous;
        counts.InterlockedAdd(category * 8u, 1u, previous);
        // A carry pair works on SM6.6 without requiring 64-bit atomic feature support.
        if(previous == 0xFFFFFFFFu) counts.InterlockedAdd(category * 8u + 4u, 1u);
    }
}

// RT perf round 9 (small-prop culling, diagnostic; ShaderCompiler define RTPERF_SMALL_PROP_DISTANCE from
// ENGINE_RTPERF_SMALL_PROP_DISTANCE=<metres>, with ENGINE_RTPERF_SMALL_PROP_RADIUS on the CPU): ReSTIR PT rays leaving a
// point farther than the distance from the camera skip instances with mask 0x01 (small props,
// TopLevelAccelerationStructure.cpp InstanceMaskFor). Every other ray, and every mode without the define, traces with
// SCENE_RAY_MASK (forward transparency F0: every bit but the forward instances' 0x04).
uint PathTraceRayMask(float3 origin)
{
#if defined(PATH_TRACE_RESTIR_PT_LIBRARY) && defined(RTPERF_SMALL_PROP_DISTANCE)
    const float3 offset = origin - cameraPosition;
    return dot(offset, offset) > RTPERF_SMALL_PROP_DISTANCE * RTPERF_SMALL_PROP_DISTANCE ? SCENE_RAY_MASK & ~0x01u :
        SCENE_RAY_MASK;
#else
    return SCENE_RAY_MASK;
#endif
}

// M6 (masked materials, decision 7; ShaderCompiler UsesOmmTwoStateGi): the ReSTIR PT library's rays (bounce, GI and SHARC)
// force opacity micromaps to two states (NVAPI_RAY_FLAG_FORCE_OMM_2_STATE_EX, NV_BIT(10)): unknown micro-triangles are taken
// as their nearer state instead of running the alpha test. Every ray of the library uses it, so a shift's replay traces
// exactly what its capture traced.
#if defined(PATH_TRACE_OMM_GI_TWO_STATE) && defined(PATH_TRACE_RESTIR_PT_LIBRARY)
#define PATH_TRACE_OMM_RAY_FLAGS 0x400u
#elif defined(PTS_DI_OMM2) && defined(PATH_TRACE_RESTIR_DI_LIBRARY)
// ptspeed Phase B (ENGINE_PTS_DIOMM2=1, off by default): the ReSTIR DI library's rays (direct shadow rays, hybrid GI) also
// force two-state micromaps; unknown micro-triangles are taken as their nearer state instead of running the alpha test.
#define PATH_TRACE_OMM_RAY_FLAGS 0x400u
#else
#define PATH_TRACE_OMM_RAY_FLAGS 0u
#endif

#if defined(PATH_TRACE_TRANSMISSION)
// P-03 tinted shadows (P03_DESIGN.md §3.4): the straight-through transmittance of the opted-in glass a shadow ray crossed, set
// by PathTraceVisible (1 without glass). Callers multiply their light by it. Refraction is ignored (no caustics); each face
// passes (1 - F0) and the tint: thin-walled glass its slab sum and the full tint per face, thick glass the tint's square
// root per face, so a crossing (two faces) passes transmission_color, as an object about transmission_depth thick would.
static float3 g_pathTraceShadowTint = float3(1.0f, 1.0f, 1.0f);

// Whether the candidate is opted-in glass, and its face transmittance.
bool PathTraceGlassShadowTint(uint instanceID, uint primitiveIndex, out float3 tint)
{
    tint = float3(1.0f, 1.0f, 1.0f);
    StructuredBuffer<RayTracingInstanceData> instances = ResourceDescriptorHeap[instanceDataIndex];
    const uint materialIndex = ResolveHitMaterial(instances[instanceID], primitiveIndex);
    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    uint materialCount;
    uint materialStride;
    materials.GetDimensions(materialCount, materialStride);

    if(materialIndex >= materialCount)
    {
        return false;
    }

    const uint flags = materials[materialIndex].opacityFlags;

    if((flags & (GPU_MATERIAL_OPACITY_PATH_TRACED | GPU_MATERIAL_OPACITY_FORWARD)) !=
        (GPU_MATERIAL_OPACITY_PATH_TRACED | GPU_MATERIAL_OPACITY_FORWARD))
    {
        return false;
    }

    const GPUMaterial material = materials[materialIndex];
    const float ior = max(material.ior, 1.0001f);
    const float f0 = (ior - 1.0f) * (ior - 1.0f) / ((ior + 1.0f) * (ior + 1.0f));
    const bool thin = (flags & GPU_MATERIAL_OPACITY_THIN_WALLED) != 0u;
    const float3 color = saturate(material.transmissionColor);
    const float3 face = thin ? color * (1.0f - f0) / (1.0f + f0) : sqrt(color) * (1.0f - f0);
    const float transmissionWeight = saturate(material.transmissionWeight) * (1.0f - saturate(material.metallic));
    const float coverage = saturate(material.geometryOpacity);
    tint = (1.0f - coverage) + coverage * transmissionWeight * face;
    return true;
}
#endif

// A shadow ray from an offset origin (PathTraceOffsetRayOrigin or PathTraceSurfaceRayOrigin) toward a light.
bool PathTraceVisibleFrom(float3 origin, float3 direction, float distance, inout uint rayCount)
{
#if PTS_DIAG == 2
    // FW6 diagnostics: every shadow ray visible, untraced.
#if defined(PATH_TRACE_TRANSMISSION)
    g_pathTraceShadowTint = float3(1.0f, 1.0f, 1.0f);
#endif
    return true;
#endif
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.0f;
    // A positional light is reached when nothing intersects before it; stop just short of it.
    ray.TMax = distance >= PATH_TRACE_DISTANT_LIGHT_DISTANCE ? PATH_TRACE_DISTANT_LIGHT_DISTANCE :
        distance * (1.0f - 1.0e-4f);

#if (defined(PATH_TRACE_PRIMARY_DI_SHADOW_RAY_QUERY) && defined(PATH_TRACE_RESTIR_DI_LIBRARY)) || \
    (defined(PATH_TRACE_SECONDARY_SHADOW_RAY_QUERY) && !defined(PATH_TRACE_RESTIR_DI_LIBRARY))
#if PTS_DIAG == 5
    // FW6 diagnostics: shadow rays opaque (no alpha-test candidates).
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | PTS_RQ_SKIP_PROCEDURAL> query;
#else
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | PTS_RQ_SKIP_PROCEDURAL> query;
#endif
    PathTraceCountReferenceRay(2u);
    // F4 Cutout shadows: shadow rays also meet the Cutout transparents' instances (0x04).
    query.TraceRayInline(scene, RAY_FLAG_NONE | PATH_TRACE_OMM_RAY_FLAGS, PathTraceRayMask(ray.Origin) | 0x04u, ray);
#if defined(PATH_TRACE_TRANSMISSION)
    // P-03: opted-in glass tints instead of blocking (its micromaps are off, so every glass candidate reaches this loop).
    g_pathTraceShadowTint = float3(1.0f, 1.0f, 1.0f);

    while(query.Proceed())
    {
        if(query.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE)
        {
            continue;
        }

        float3 glassTint;

        if(PathTraceGlassShadowTint(query.CandidateInstanceID(), CANDIDATE_TRIANGLE_INDEX(query), glassTint))
        {
            g_pathTraceShadowTint *= glassTint;
            continue;
        }

        if(MaterialAlphaTestCandidate(instanceDataIndex, materialBufferIndex, query.CandidateInstanceID(),
            CANDIDATE_TRIANGLE_INDEX(query), query.CandidateTriangleBarycentrics(), true, query.CandidateTriangleRayT(),
            (float3x3)query.CandidateObjectToWorld3x4()))
        {
            query.CommitNonOpaqueTriangleHit();
        }
    }
#else
    MATERIAL_ALPHA_TEST_PROCEED_SHADOW(query, instanceDataIndex, materialBufferIndex)
#endif
    ++rayCount;
    return query.CommittedStatus() == COMMITTED_NOTHING;
#else
    PathTraceVisibilityPayload payload;
    payload.visible = 0u;
#if defined(PATH_TRACE_TRANSMISSION)
    payload.tint = float3(1.0f, 1.0f, 1.0f);
#endif
    PathTraceCountReferenceRay(2u);
    // Hit-group contribution 1: PathTraceVisibilityHitGroup, whose any-hit takes this payload type.
    TraceRay(scene, RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER | PATH_TRACE_OMM_RAY_FLAGS, SHADOW_RAY_MASK,
        1, HIT_GROUP_GEOMETRY_STRIDE, PATH_TRACE_MISS_VISIBILITY, ray, payload);
    ++rayCount;
#if defined(PATH_TRACE_TRANSMISSION)
    g_pathTraceShadowTint = payload.tint;
#endif
    return payload.visible != 0u;
#endif
}

bool PathTraceVisible(float3 position, float3 geometricNormal, float3 direction, float distance, inout uint rayCount)
{
    return PathTraceVisibleFrom(PathTraceOffsetRayOrigin(position, geometricNormal), direction, distance, rayCount);
}

// P-13: a shadow ray from a surface point, on the side the direction leaves through (PathTraceSurfaceRayOrigin).
bool PathTraceSurfaceVisible(float3 position, PathTraceSurface surface, float3 direction, float distance,
    inout uint rayCount)
{
    return PathTraceVisibleFrom(PathTraceSurfaceRayOrigin(position, surface, direction), direction, distance, rayCount);
}

float PathTraceResolveMetallic(GPUMaterial material, float2 uv, bool useARM, float sampledARMMetallic, float logFootprint)
{
    float metallic = saturate(material.metallic);

    if(useARM)
    {
        return saturate(metallic * sampledARMMetallic);
    }

    if(material.metallicTextureIndex != 0xFFFFFFFFu)
    {
        Texture2D<float4> metallicTexture = ResourceDescriptorHeap[NonUniformResourceIndex(material.metallicTextureIndex)];
        return saturate(metallic * RayConeSample(metallicTexture, materialSampler, uv, logFootprint).r);
    }

    return metallic;
}

void PathTracePrimaryLayerMaps(uint2 pixel, StructuredBuffer<GPUMaterial> materials, uint materialIndex, float3 baseColor,
    inout GPUMaterial material)
{
    float2 uv;
    float logFootprint;

    if(MaterialLoadLayerMapUV(gBufferLayerMapUVIndex, pixel, uv, logFootprint))
    {
        MaterialResolveLayerMaps(material, materials, materialIndex, baseColor, materialSampler, uv, logFootprint);
    }
}

void PathTracePrimaryVertexColor(uint2 pixel, StructuredBuffer<GPUMaterial> materials, uint materialIndex,
    inout GPUMaterial material)
{
    MaterialPrimaryVertexColorLobes(vertexColorPrimaryIndex, pixel, materials, materialIndex, material);
}

void PathTracePrimaryDecalExtras(uint2 pixel, inout GPUMaterial material)
{
    // Only while a visible decal changes specular weight (the target exists): no-decal frames skip the multiplies too.
    [branch]
    if(decalExtrasIndex != DECAL_INDEX_NONE)
    {
        const float specular = SurfaceAccumulationExtrasSpecular(decalExtrasIndex, pixel);
        material.specularWeight *= specular;
        material.dielectricF0 *= specular;
    }
}

// Resolves the material exactly as the G-buffer pixel shader does (base color, ARM/roughness/metallic
// textures), at texture LOD 0. Parallax UV offsets are not applied (see the report); material AO only through the
// opt-in path-traced AO controls (OpenPBRApplyOcclusion).
// Path regularization (window noise, 2026-12-08): the least specular and coat roughness of the surface being built. 0 except
// where ReSTIR PT's kernel raises it behind a non-delta bounce; Reference and SHARC training never set it.
static float g_pathTraceRoughnessFloor = 0.0f;

#if RAY_CONE_HISTOGRAM
// Memory phase D diagnostics (ENGINE_RAY_CONE_HISTOGRAM=1): which base color mip each hit reads, for phase E's residency. Bins of
// 64-bit counts (low, high word) in the statistics row from texel PATH_TRACE_RAY_CONE_HISTOGRAM_FIRST: levels 0-15 (the finer
// of the two trilinear levels, clamped to the texture's chain), then hits without a cone, then textures with a single level
// (placeholders: no chain to choose from). One atomic per wave and bin.
static const uint PATH_TRACE_RAY_CONE_HISTOGRAM_FIRST = 8u;
static const uint PATH_TRACE_RAY_CONE_HISTOGRAM_NO_CONE = 16u;
static const uint PATH_TRACE_RAY_CONE_HISTOGRAM_SINGLE_LEVEL = 17u;

void PathTraceCountRayConeLevel(Texture2D<float4> texture, float logFootprint)
{
    uint width;
    uint height;
    uint levels;
    texture.GetDimensions(0u, width, height, levels);
    uint bin = PATH_TRACE_RAY_CONE_HISTOGRAM_NO_CONE;

    if(levels <= 1u)
    {
        bin = PATH_TRACE_RAY_CONE_HISTOGRAM_SINGLE_LEVEL;
    }
    else if(!RayConeLevelZero(logFootprint))
    {
        bin = min(uint(RayConeTextureLevel(width, height, logFootprint)), levels - 1u);
        bin = min(bin, PATH_TRACE_RAY_CONE_HISTOGRAM_NO_CONE - 1u);
    }

    for(uint candidate = 0u; candidate <= PATH_TRACE_RAY_CONE_HISTOGRAM_SINGLE_LEVEL; ++candidate)
    {
        const uint count = WaveActiveCountBits(bin == candidate);

        if(WaveIsFirstLane() && count != 0u)
        {
            const uint low = PATH_TRACE_RAY_CONE_HISTOGRAM_FIRST + candidate * 2u;
            uint previous;
            InterlockedAdd(statisticsTexture[uint2(low, 0u)], count, previous);

            if(previous + count < previous)
            {
                InterlockedAdd(statisticsTexture[uint2(low + 1u, 0u)], 1u);
            }
        }
    }
}
#endif

// Decal phase P1: where a hit is and which decal tier applies there (SurfaceAccumulation.hlsli). A raster primary never resolves
// decals again: the G-buffer already holds them.
static const uint PATH_TRACE_DECALS_OFF = 0xFFFFFFFFu;

struct PathTraceDecalPoint
{
    float3 position;
    // The hit's ray cone width (RayConeWidthAt); negative: level 0.
    float coneWidth;
    uint tier;
    // p5-emissive-lights: at a BSDF-sampled hit, the hitting vertex's density for the ray and the hit's distance, which weigh
    // decal lights' emission against light sampling (PathTraceDecalsWithLightWeight); 0: weight 1.
    float lightPdf;
    float hitDistance;
};

PathTraceDecalPoint PathTraceNoDecals()
{
    PathTraceDecalPoint decalPoint;
    decalPoint.position = float3(0.0f, 0.0f, 0.0f);
    decalPoint.coneWidth = -1.0f;
    decalPoint.tier = PATH_TRACE_DECALS_OFF;
    decalPoint.lightPdf = 0.0f;
    decalPoint.hitDistance = 0.0f;
    return decalPoint;
}

PathTraceDecalPoint PathTraceDecalsAt(float3 position, float coneWidth, uint tier)
{
    PathTraceDecalPoint decalPoint;
    decalPoint.position = position;
    decalPoint.coneWidth = coneWidth;
    decalPoint.tier = tier;
    decalPoint.lightPdf = 0.0f;
    decalPoint.hitDistance = 0.0f;
    return decalPoint;
}

// p5-emissive-lights: a decal point at a BSDF-sampled hit, with what weighs its decal lights' emission against the light sampling
// of the vertex the ray left (PathTraceMeshLightHitWeight's inputs: that vertex's density for the ray, 0 for a delta bounce, and
// whether its light sampling took the frame's mesh and decal lights).
PathTraceDecalPoint PathTraceDecalsWithLightWeight(PathTraceDecalPoint decalPoint, float bsdfPdf, bool lightSampled,
    float hitDistance)
{
    if(lightSampled && PathTraceMeshLightsActive() && bsdfPdf > 0.0f && isfinite(bsdfPdf))
    {
        decalPoint.lightPdf = bsdfPdf;
        decalPoint.hitDistance = hitDistance;
    }

    return decalPoint;
}

// receiverHeightContext: the hit's UV (xy), its texture footprint (z) and the material's height map (w, a descriptor index).
float SurfaceAccumulationReceiverHeight(SurfaceAccumulationSurface surface)
{
    const uint heightTextureIndex = asuint(surface.receiverHeightContext.w);

    if(heightTextureIndex == 0xFFFFFFFFu)
    {
        return -1.0f;
    }

    Texture2D<float4> heightTexture = ResourceDescriptorHeap[NonUniformResourceIndex(heightTextureIndex)];
    return saturate(RayConeSample(heightTexture, materialSampler, surface.receiverHeightContext.xy,
        surface.receiverHeightContext.z).r);
}

// Applies the decals at a hit to its resolved material (base color, roughness, metalness; the shading normal in the Reference
// tier; the emission decals add into emission). Frames without decals skip it on a constant. uv and
// logFootprint are the hit's, for height-blended decals.
void PathTraceApplyDecals(PathTraceDecalPoint decalPoint, float3 rayDirection, float2 uv, float logFootprint, uint vertexColor,
    inout PathTraceSurface surface, inout GPUMaterial material, inout float3 emission)
{
    SurfaceAccumulationTables tables;

    [branch]
    if(decalPoint.tier == PATH_TRACE_DECALS_OFF || !SurfaceAccumulationLoadTables(decalFrameIndex, tables))
    {
        return;
    }

    const uint decalGroups = (material.layerFlags >> GPU_MATERIAL_LAYER_DECAL_GROUP_SHIFT) & GPU_MATERIAL_LAYER_DECAL_GROUP_MASK;

    if(!SurfaceAccumulationReceives(tables, decalGroups, material.layerFlags) || !all(isfinite(decalPoint.position)))
    {
        return;
    }

    // The ray's origin side stands in for the camera, so the footprint's obliquity is the ray's own.
    SurfaceAccumulationSurface decalSurface = SurfaceAccumulationEmptySurface();
    decalSurface.cameraRelativePosition = rayDirection;
    decalSurface.cameraPosition = decalPoint.position - rayDirection;
    decalSurface.geometricNormal = surface.geometricNormal;
    decalSurface.shadingNormal = surface.normal;
    decalSurface.baseColor = surface.baseColor;
    decalSurface.roughness = material.roughness;
    decalSurface.metalness = material.metallic;
    decalSurface.decalGroups = decalGroups;
    decalSurface.coneWidth = decalPoint.coneWidth;
    decalSurface.receiverHeightContext = float4(uv, logFootprint, asfloat(material.heightTextureIndex));
    decalSurface.accumulationInputs = SurfaceAccumulationMaterialInputs(material.layerFlags, material.lobeFlags);
    decalSurface.coatRoughness = (material.lobeFlags & GPU_MATERIAL_LOBE_COAT) != 0u ? material.coatRoughness : -1.0f;

    if(decalPoint.lightPdf > 0.0f)
    {
        decalSurface.emissionLightPdf = decalPoint.lightPdf;
        decalSurface.emissionLightDistance = decalPoint.hitDistance;
        decalSurface.emissionLightTuning = PathTraceMeshLightTuning();
    }

    // Phase P4: vertex color channels routed to accumulation amounts.
    if(tables.vertexAmounts != 0u)
    {
        decalSurface.decalAmounts = SurfaceAccumulationVertexAmounts(material.layerFlags, VertexColorUnpack(vertexColor));
    }

    if(SurfaceAccumulationResolve(decalPoint.tier, tables, materialSampler, decalSurface))
    {
        surface.baseColor = max(decalSurface.baseColor, 0.0f);
        surface.normal = decalSurface.shadingNormal;
        material.roughness = saturate(decalSurface.roughness);
        material.metallic = saturate(decalSurface.metalness);
        material.specularWeight *= decalSurface.specularWeight;
        material.dielectricF0 *= decalSurface.specularWeight;
        emission = decalSurface.emission;

        if(decalSurface.coatRoughness >= 0.0f)
        {
            material.coatRoughness = saturate(decalSurface.coatRoughness);
        }
    }
}

// Decal phase P1: the Glass tier's two factors at a point on glass, the shares of its transmission and of its specular
// reflection the decals there leave (both 1 without decals). The decals' color and roughness reach the glass's opaque base
// through the surface build (the G-buffer at the raster primary, PathTraceApplyDecals at hits).
void PathTraceGlassDecalFactors(float3 position, float3 cameraRelativePosition, float3 geometricNormal, float coneWidth,
    GPUMaterial material, out float transmission, out float specularWeight)
{
    transmission = 1.0f;
    specularWeight = 1.0f;
    SurfaceAccumulationTables tables;

    [branch]
    if(!SurfaceAccumulationLoadTables(decalFrameIndex, tables))
    {
        return;
    }

    const uint decalGroups = (material.layerFlags >> GPU_MATERIAL_LAYER_DECAL_GROUP_SHIFT) & GPU_MATERIAL_LAYER_DECAL_GROUP_MASK;

    if(!SurfaceAccumulationReceives(tables, decalGroups, material.layerFlags) || !all(isfinite(position)))
    {
        return;
    }

    SurfaceAccumulationSurface decalSurface = SurfaceAccumulationEmptySurface();
    decalSurface.cameraRelativePosition = cameraRelativePosition;
    decalSurface.cameraPosition = position - cameraRelativePosition;
    decalSurface.geometricNormal = dot(geometricNormal, cameraRelativePosition) > 0.0f ? -geometricNormal : geometricNormal;
    decalSurface.shadingNormal = decalSurface.geometricNormal;
    decalSurface.baseColor = material.baseColor;
    decalSurface.roughness = material.roughness;
    decalSurface.metalness = material.metallic;
    decalSurface.decalGroups = decalGroups;
    decalSurface.coneWidth = coneWidth;
    decalSurface.accumulationInputs = SurfaceAccumulationMaterialInputs(material.layerFlags, material.lobeFlags);

    if(SurfaceAccumulationResolve(SURFACE_ACCUMULATION_TIER_GLASS, tables, materialSampler, decalSurface))
    {
        transmission = saturate(decalSurface.transmission);
        specularWeight = saturate(decalSurface.specularWeight);
    }
}

// p5-emissive-lights: the emissive decals' radiance (nits) at a path's last hit, where no surface is built: the decals
// resolved on a bare surface (the hit's normals, its material's receiver groups), for their emission alone. 0 unless some
// visible decal emits.
float3 PathTraceDecalEmissionAt(PathTracePayload payload, float3 rayDirection, PathTraceDecalPoint decalPoint)
{
    SurfaceAccumulationTables tables;

    [branch]
    if(decalPoint.tier == PATH_TRACE_DECALS_OFF || !SurfaceAccumulationLoadTables(decalFrameIndex, tables) ||
        tables.emittingDecals == 0u || !all(isfinite(decalPoint.position)))
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    uint materialCount;
    uint materialStride;
    materials.GetDimensions(materialCount, materialStride);

    if(payload.materialIndex >= materialCount)
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    const uint layerFlags = materials[payload.materialIndex].layerFlags;
    const uint decalGroups = (layerFlags >> GPU_MATERIAL_LAYER_DECAL_GROUP_SHIFT) & GPU_MATERIAL_LAYER_DECAL_GROUP_MASK;

    if(!SurfaceAccumulationReceives(tables, decalGroups, layerFlags))
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    float3 geometricNormal = payload.geometricNormal;
    float3 shadingNormal = payload.shadingNormal;

    if(dot(geometricNormal, rayDirection) > 0.0f)
    {
        geometricNormal = -geometricNormal;
        shadingNormal = -shadingNormal;
    }

    // As PathTraceApplyDecals: the ray's origin side stands in for the camera.
    SurfaceAccumulationSurface decalSurface = SurfaceAccumulationEmptySurface();
    decalSurface.cameraRelativePosition = rayDirection;
    decalSurface.cameraPosition = decalPoint.position - rayDirection;
    decalSurface.geometricNormal = geometricNormal;
    decalSurface.shadingNormal = shadingNormal;
    decalSurface.decalGroups = decalGroups;
    decalSurface.coneWidth = decalPoint.coneWidth;
    decalSurface.receiverHeightContext = float4(payload.uv, RAY_CONE_LEVEL_ZERO, asfloat(0xFFFFFFFFu));

    if(decalPoint.lightPdf > 0.0f)
    {
        decalSurface.emissionLightPdf = decalPoint.lightPdf;
        decalSurface.emissionLightDistance = decalPoint.hitDistance;
        decalSurface.emissionLightTuning = PathTraceMeshLightTuning();
    }

    SurfaceAccumulationResolveDecalEmission(decalPoint.tier, tables, materialSampler, decalSurface);
    return max(decalSurface.emission, 0.0f);
}

// decalEmission: the radiance (nits) emissive decals add at the hit (Reference and hit tiers; 0 on glass and without decals).
#if PTS_DIAG == 10
// Default-path diagnostics (build\ptspeed\DEFAULT_PATH_REPORT.md, timing only): a constant grey dielectric with no textures,
// in place of every traced hit's material (no material table or texture reads while building the hit's surface).
GPUMaterial PtsDiagConstantMaterial()
{
    GPUMaterial m = (GPUMaterial)0;
    m.roughness = 0.5f;
    m.ior = 1.5f;
    m.baseColor = float3(0.5f, 0.5f, 0.5f);
    m.specularColor = float3(1.0f, 1.0f, 1.0f);
    m.baseWeight = 1.0f;
    m.specularWeight = 1.0f;
    m.dielectricF0 = 0.04f;
    m.coatIor = 1.5f;
    m.thinFilmIor = 1.5f;
    m.aoDiffuse = 1.0f;
    m.aoSpecularWeight = 1.0f;
    m.diffuseOcclusion = 1.0f;
    m.geometryOpacity = 1.0f;
    m.uvTransform = float4(1.0f, 1.0f, 0.0f, 0.0f);
    m.textureIndex = 0xFFFFFFFFu;
    m.roughnessTextureIndex = 0xFFFFFFFFu;
    m.metallicTextureIndex = 0xFFFFFFFFu;
    m.normalTextureIndex = 0xFFFFFFFFu;
    m.armTextureIndex = 0xFFFFFFFFu;
    m.aoTextureIndex = 0xFFFFFFFFu;
    m.heightTextureIndex = 0xFFFFFFFFu;
    m.opacityTextureIndex = 0xFFFFFFFFu;
    m.emissionTextureIndex = 0xFFFFFFFFu;
    m.subsurfaceTextureIndex = 0xFFFFFFFFu;
    m.layersTextureIndex = 0xFFFFFFFFu;
    m.specularTextureIndex = 0xFFFFFFFFu;
    m.anisotropyTextureIndex = 0xFFFFFFFFu;
    return m;
}
#endif

bool PathTraceBuildSurfaceWithDecalEmission(PathTracePayload payload, float3 rayDirection, PathTraceDecalPoint decals,
    out PathTraceSurface surface, out float3 decalEmission)
{
    decalEmission = 0.0f;
    surface = (PathTraceSurface)0;
    surface.view = -rayDirection;
    surface.geometricNormal = payload.geometricNormal;
    surface.normal = payload.shadingNormal;
    surface.materialTableIndex = materialTableIndex;
    surface.materialAverageTableIndex = materialAverageTableIndex;
    surface.materialTableCosineMapping = materialTableCosineMapping;

    // Surfaces are two-sided: face both normals towards the arriving ray.
    if(dot(surface.geometricNormal, surface.view) < 0.0f)
    {
        surface.geometricNormal = -surface.geometricNormal;
        surface.normal = -surface.normal;
    }

#if PTS_DIAG == 10
    surface.material = PtsDiagConstantMaterial();
    surface.baseColor = surface.material.baseColor;
    surface.packedSmoothNormal = OPENPBR_PACKED_VECTOR_NONE;
    surface.packedTangent = OPENPBR_PACKED_VECTOR_NONE;
    return PathTraceFinalizeSurface(surface);
#endif

    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    uint materialCount;
    uint materialStride;
    materials.GetDimensions(materialCount, materialStride);

    if(payload.materialIndex >= materialCount || !all(isfinite(payload.uv)))
    {
        return false;
    }

    GPUMaterial material = materials[payload.materialIndex];
    // Memory phase D: every texture read below at the hit's ray cone level (level 0 without a cone).
    const float hitLogFootprint = RayConeHitLogFootprint(payload.rayConeHit);
    // Memory expansion phase E: the material's footprint at this hit (MipFeedback.hlsli; level-0 reads write nothing).
    MipFeedbackRecordHit(payload.materialIndex, RayConeLevelZero(hitLogFootprint) ? 1000.0f : hitLogFootprint);
    surface.packedSmoothNormal = payload.packedSmoothNormal;
    surface.packedTangent = payload.packedTangent;

    Texture2D<float4> baseColorTexture = ResourceDescriptorHeap[NonUniformResourceIndex(material.textureIndex)];
    float3 baseTexel = WorkingFromAsset(RayConeSample(baseColorTexture, materialSampler, payload.uv, hitLogFootprint).rgb);
#if RAY_CONE_HISTOGRAM
    PathTraceCountRayConeLevel(baseColorTexture, hitLogFootprint);
#endif

    // The routes' row of the material table is read through materials, as MaterialResolveLayerMaps reads the maps'.
    [branch]
    if((material.lobeFlags & GPU_MATERIAL_VERTEX_COLOR) != 0u)
    {
        MaterialResolveVertexColorAtHit(material, materials[payload.materialIndex].layerFlags, payload.vertexColor, baseTexel);
    }

    surface.baseColor = max(material.baseColor * baseTexel, 0.0f);

    if(MaterialHasSubsurface(material))
    {
        surface.baseColor = max(MaterialResolveSubsurfaceAtHit(material, surface.baseColor, baseTexel, materialSampler,
            payload.uv, hitLogFootprint), 0.0f);
    }

    bool useARM = material.armTextureIndex != 0xFFFFFFFFu && material.preferARM != 0u;
    float2 armRoughnessMetallic = float2(1.0f, 1.0f);
    float armOcclusion = 1.0f;

    if(useARM)
    {
        Texture2D<float4> armTexture = ResourceDescriptorHeap[NonUniformResourceIndex(material.armTextureIndex)];
        float3 arm = RayConeSample(armTexture, materialSampler, payload.uv, hitLogFootprint).rgb;
        armOcclusion = arm.r;
        armRoughnessMetallic = arm.gb;
    }

    float roughness = material.roughness;

    if(useARM)
    {
        roughness = saturate(roughness * armRoughnessMetallic.x);
    }
    else if(material.roughnessTextureIndex != 0xFFFFFFFFu)
    {
        Texture2D<float4> roughnessTexture = ResourceDescriptorHeap[NonUniformResourceIndex(material.roughnessTextureIndex)];
        roughness = saturate(roughness * RayConeSample(roughnessTexture, materialSampler, payload.uv, hitLogFootprint).r);
    }

    material.roughness = roughness;
    material.metallic = PathTraceResolveMetallic(material, payload.uv, useARM, armRoughnessMetallic.y,
        hitLogFootprint);
    MaterialResolveLayerMaps(material, materials, payload.materialIndex, surface.baseColor, materialSampler, payload.uv,
        hitLogFootprint);

    if((material.lobeFlags & GPU_MATERIAL_PATH_TRACED_AO) != 0u)
    {
        float occlusion = OpenPBRMaterialOcclusion(material, materialSampler, payload.uv, useARM, armOcclusion,
            hitLogFootprint);

        [branch]
        if((material.lobeFlags & GPU_MATERIAL_VERTEX_COLOR) != 0u)
        {
            occlusion *= MaterialVertexColorScale(materials[payload.materialIndex].layerFlags,
                VertexColorUnpack(payload.vertexColor), VERTEX_COLOR_ROUTE_OCCLUSION);
        }

        OpenPBRApplyOcclusion(material, occlusion);
    }

    PathTraceApplyDecals(decals, rayDirection, payload.uv, hitLogFootprint, payload.vertexColor, surface, material,
        decalEmission);
    material.roughness = max(material.roughness, g_pathTraceRoughnessFloor);
    material.coatRoughness = max(material.coatRoughness, g_pathTraceRoughnessFloor);
#if defined(PTS_LEAFX2) && defined(PATH_TRACE_RESTIR_PT_LIBRARY)
    // ptspeed Phase B (ENGINE_PTS_LEAFX2=1, off by default): the ReSTIR PT library builds surfaces only past x1 (x1 comes
    // from the raster decode), where a translucent sheet is shaded as an opaque diffuse surface whose reflectance also
    // carries the transmitted part (base color + rho_T, both scaled by (1 - M) base_weight, so the sheet's total albedo is
    // kept): no far-side lobe, no back-lit light samples.
    if((material.lobeFlags & GPU_MATERIAL_TRANSLUCENT) != 0u)
    {
        surface.baseColor = saturate(surface.baseColor + max(material.subsurfaceTransmission, 0.0f));
        material.lobeFlags &= ~GPU_MATERIAL_TRANSLUCENT;
    }
#endif
    surface.material = material;

    if(!all(isfinite(surface.baseColor)) || !isfinite(material.roughness) || !isfinite(material.metallic))
    {
        return false;
    }

    return PathTraceFinalizeSurface(surface);
}

// Decal phase P2: without the decals' emission.
bool PathTraceBuildSurfaceWithDecals(PathTracePayload payload, float3 rayDirection, PathTraceDecalPoint decals,
    out PathTraceSurface surface)
{
    float3 decalEmission;
    return PathTraceBuildSurfaceWithDecalEmission(payload, rayDirection, decals, surface, decalEmission);
}

bool PathTraceBuildSurface(PathTracePayload payload, float3 rayDirection, out PathTraceSurface surface)
{
    return PathTraceBuildSurfaceWithDecals(payload, rayDirection, PathTraceNoDecals(), surface);
}

// Forward transparency F0 (decision N2): the radiance a traced hit's material emits toward the ray (MaterialEmission at
// the hit's UV, level 0, nits scaled by sceneEmissionScale), or 0 on frames whose material table has no emissive material. Emissive
// surfaces are not sampled as lights, so a path that hits one adds its emission with weight 1 (no MIS). Emission is
// two-sided, like the path tracer's surfaces.
float3 PathTraceHitEmission(PathTracePayload payload)
{
#if PTS_DIAG == 10
    return float3(0.0f, 0.0f, 0.0f);
#endif
    if(sceneEmissionScale <= 0.0f)
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    uint materialCount;
    uint materialStride;
    materials.GetDimensions(materialCount, materialStride);

    if(payload.materialIndex >= materialCount || !all(isfinite(payload.uv)))
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    return max(MaterialEmission(materials[payload.materialIndex], materialSampler, payload.uv,
        RayConeHitLogFootprint(payload.rayConeHit)), 0.0f) *
        sceneEmissionScale;
}

// Emissive mesh lights: the MIS weight of an emissive hit found by a BSDF-sampled ray (direction, from a vertex whose light
// sampling took the frame's mesh lights) against light sampling of the same point, w = q / (q + p) with q that vertex's
// PathTracePdf for the ray (bsdfPdf). 1 where light sampling cannot take the point: frames without mesh lights, a delta or
// zero-density continuation (bsdfPdf 0) and hits beyond the material's emission range. Callers pass lightSampled = false for
// a vertex whose light sampling did not run.
float PathTraceMeshLightHitWeight(PathTracePayload payload, float3 direction, float bsdfPdf, bool lightSampled)
{
    if(!lightSampled || !PathTraceMeshLightsActive() || !(bsdfPdf > 0.0f) || !isfinite(bsdfPdf))
    {
        return 1.0f;
    }

    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    const float2 tuning = PathTraceMeshLightTuning();
    const float range = PathTraceMeshLightRange(materials[payload.materialIndex].emission, tuning.x);

    if(!(payload.hitDistance < range))
    {
        return 1.0f;
    }

    const float lightDensity = PathTraceMeshLightMisDensity(payload.hitDistance * payload.hitDistance,
        abs(dot(payload.geometricNormal, direction)), tuning.y);
    return bsdfPdf / (bsdfPdf + lightDensity);
}

// Area lights (AL2): the light a traced ray takes from the nearest visible Area Light panel in front of its hit (or along its
// miss): the panel's radiance times its range window (none for a camera ray: the panel itself is seen wherever it is) and its
// MIS weight against the light sampling of the vertex the ray left (bsdfPdf: that vertex's density for the ray, 0 for a delta
// bounce or a camera ray). False when no panel lies in front; the panel then ends the path (it is opaque and does not reflect).
// Frames without Area Lights (PathTraceFrameHasAreaLights false: a uniform branch) read nothing.
bool PathTraceAreaLightAlongRay(RayDesc ray, float hitDistance, bool cameraRay, float bsdfPdf, bool lightSampled,
    out float3 emission)
{
    emission = float3(0.0f, 0.0f, 0.0f);

    if(!PathTraceFrameHasAreaLights())
    {
        return false;
    }
    const AreaLightHit hit = SceneAreaLightTrace(sceneLightBufferIndex, ray.Origin, ray.Direction,
        hitDistance < 0.0f ? ray.TMax : hitDistance);

    if(!hit.hit)
    {
        return false;
    }

    const float window = cameraRay ? 1.0f : AreaLightRangeWindow(hit.area.signedRange, length(hit.area.centre - ray.Origin));
    emission = hit.radiance * window * PathTraceAreaLightHitWeight(hit.area, ray.Origin, hit.position, bsdfPdf, lightSampled);
    emission = all(isfinite(emission)) ? max(emission, 0.0f) : float3(0.0f, 0.0f, 0.0f);
    return true;
}

// -----------------------------------------------------------------------------
// Transport
// -----------------------------------------------------------------------------

// Indirect luminance clamp: the scene-linear luminance above which one indirect contribution (last scattering vertex
// >= 1) is scaled down to it, preserving RGB ratios. Primary direct lighting, ReSTIR DI and camera-ray misses are exempt.
// The threshold the loop uses is indirectLuminanceClamp (b0): this value in the real-time modes (and ReSTIR PT's
// would-clamp counter), 0 in the reference mode, whose progressive mean is unclamped ground truth
// (PathTraceReferenceSettings::referenceIndirectLuminanceClamp restores the clamp there).
static const float PATH_TRACE_INDIRECT_LUMINANCE_CLAMP = 10.0f;

// True when a contribution whose last scattering vertex is `vertex` is subject to the clamp.
bool PathTraceIndirectClampActive(uint vertex)
{
    return vertex >= 1u;
}

// The factor that brings contribution's luminance down to the threshold (1 at or below it). The same factor scales
// the contribution's diffuse-extraction share and its radiance-cache harvest, so the signals stay consistent.
float PathTraceIndirectClampScale(float3 contribution)
{
#ifdef PATH_TRACE_SAMPLED_NEE
    if((sceneLightPadding.y & PATH_TRACE_SAMPLED_NEE_NO_CLAMP) != 0u)
    {
        return 1.0f;
    }
#endif

    if(!(indirectLuminanceClamp > 0.0f))
    {
        return 1.0f;
    }

    float luminance = PathTraceLuminance(contribution);
    return luminance > indirectLuminanceClamp ? indirectLuminanceClamp / luminance : 1.0f;
}

// PT.2B Approach B (RTXDI_ENVIRONMENT_STRATEGY_SEPARATE_MIS): only the HDRI term of PathTraceMissRadiance for a non-delta
// continuation, power-heuristic weighted against the HDRI light sample exactly as there.
float3 PathTraceMissEnvironmentRadiance(float3 direction, float previousPdf)
{
    PathTraceEnvironment environment = PathTraceFrameEnvironment();
    float3 environmentRadiance = PathTraceEnvironmentRadiance(environment, environmentSampler, direction);
    float environmentWeight = PathTraceEnvironmentSamplingEnabled(environment) ?
        PathTracePowerHeuristic(previousPdf, PathTraceEnvironmentPdf(environment, direction)) : 1.0f;
    return environmentRadiance * environmentWeight;
}

// Sun disk edge (2026-11-25): the angular size of one camera pixel toward a direction (radians): the pixel at the view axis (two
// pixel-centre rays through the frame's inverse view-projection, as PathTraceCameraRay builds them), times cos^2 of the direction's
// angle from the axis, as a pinhole's pixel shrinks off axis. The visible sun disk's edge is filtered over it.
float PathTraceCameraPixelAngle(float3 direction)
{
    const float2 step = 2.0f / float2(resolution);
    const float4 axisNear = mul(inverseViewProjection, float4(0.0f, 0.0f, SCENE_DEPTH_NEAR, 1.0f));
    const float4 axisFar = mul(inverseViewProjection, float4(0.0f, 0.0f, SCENE_DEPTH_FAR, 1.0f));
    const float4 nextFar = mul(inverseViewProjection, float4(0.0f, step.y, SCENE_DEPTH_FAR, 1.0f));
    const float3 origin = axisNear.xyz / axisNear.w;
    const float3 axis = normalize(axisFar.xyz / axisFar.w - origin);
    const float3 next = normalize(nextFar.xyz / nextFar.w - origin);
    const float cosAxis = saturate(dot(normalize(direction), axis));
    return length(next - axis) * cosAxis * cosAxis;
}

// Memory phase D (RayCone.hlsli): the cone at a raster primary surface point (world metres): the camera pixel's angle toward
// it (scaled by the frame's texture mip bias), and its width at the point.
RayCone PathTraceRasterPrimaryCone(float3 position)
{
    const float3 offset = position - cameraPosition;
    const float distance = length(offset);

    if(!(distance > 0.0f) || !isfinite(distance))
    {
        return RayConeNone();
    }

    // The DLSS/RR mip bias narrows the cone as it sharpens the raster's reads (exp2 of a negative bias at upscaling).
    return RayConeFromCamera(distance, PathTraceCameraPixelAngle(offset / distance) * exp2(rayConeMipBias));
}

// The GGX alpha a scattering vertex adds to its continuation's cone (RayConeScatter), from the lobe it sampled: 1 for the
// diffuse (cosine) lobe, the surface's smallest glossy alpha for a GGX lobe, 0 for a delta lobe. Quantized to 1/31 so the
// bounce split's hand-off can carry it (5 bits) and both kernels see the same value.
float PathTraceConeAlpha(PathTraceSurface surface, bool cosineLobe, bool deltaLobe)
{
    const float alpha = deltaLobe ? 0.0f : cosineLobe ? 1.0f : PathTraceGlossyMinimumAlpha(surface);
    return round(saturate(isfinite(alpha) ? alpha : 1.0f) * 31.0f) * (1.0f / 31.0f);
}

// S5: origin is the vertex the ray left (world metres): the clouds' shadow on a BSDF-sampled sun. cameraRay: the camera's own ray,
// whose clouds the full-resolution composite adds; a delta continuation sees the published set's cloud map instead.
float3 PathTraceMissRadiance(float3 origin, float3 direction, bool previousDelta, float previousPdf, bool cameraRay)
{
    PathTraceEnvironment environment = PathTraceFrameEnvironment();
    PathTraceSun sun = PathTraceFrameSun();

    float3 environmentRadiance = PathTraceEnvironmentRadiance(environment, environmentSampler, direction);
    float3 sunRadiance = PathTraceSunRadiance(sun, direction);

    if(previousDelta)
    {
        // Camera rays and delta-mirror continuations: no light-sampling strategy could produce them, so they may show the
        // sharper sky-view map instead of the sampled equirect (Physical sky S3), or an HDRI sky's higher-resolution background
        // (S4). The disk is shown within the display maximum (Physical sky S2).
        bool clearSkyView = false;

        if(skyBackgroundIndex != 0xFFFFFFFFu)
        {
            if(skyBackgroundEquirect != 0u)
            {
                Texture2D<float4> background = ResourceDescriptorHeap[skyBackgroundIndex];
                environmentRadiance = background.SampleLevel(environmentSampler, DirectionToEquirectangularUV(direction), 0.0f).rgb;
            }
            else
            {
                // Custom sky SK-2: the sky-view map leaves the sun's glow out; it is drawn per pixel.
                environmentRadiance = SampleSkyView(skyBackgroundIndex, direction) +
                    SkyFrameSunGlow(skyFrameInfoIndex, sun.directionToSun, direction);
                clearSkyView = true;
            }
        }

        // Physical sky S5: the stars and the moon's disk per pixel. The sky-view map is cloud-free: a delta continuation adds the
        // published set's clouds over it; the camera's own rays get theirs from the full-resolution composite (never both).
        // Sun disk edge (2026-11-25): the disk limb-darkened and filtered over the camera pixel's footprint (Common.hlsli's
        // SunDiskDisplayRadiance), evaluated within a degree of the disk only.
        // The stars keep footprint 0 here (the samples accumulate, S5B); the moon's disk edge is filtered like the sun's.
        const float pixelAngle = PathTraceCameraPixelAngle(direction);
        float3 sunDisk = float3(0.0f, 0.0f, 0.0f);

        if(!PathTraceSunIsDelta(sun) && PathTraceSunHasEnergy(sun) &&
            dot(direction, sun.directionToSun) >= cos(acos(sun.cosAngularRadius) + 0.0175f))
        {
            const float sinSquared = (1.0f - sun.cosAngularRadius) * (1.0f + sun.cosAngularRadius);
            // Custom sky SK-1: a styled sun (surface texture, limb darkening) through SkyFrameSunDisk.
            sunDisk = SkyFrameSunDisk(skyFrameInfoIndex, sun.irradiance / (PI * sinSquared), sun.directionToSun, direction,
                sun.cosAngularRadius, pixelAngle);
        }

        float3 background = environmentRadiance + sunDisk + SkyFrameNightBackground(skyFrameInfoIndex, direction, 0.0f, pixelAngle);

        if(clearSkyView && !cameraRay)
        {
            const float4 clouds = SkyFrameCloudEnvironment(skyFrameInfoIndex, direction);
            background = background * clouds.a + clouds.rgb;
        }

        return background;
    }

    float environmentWeight = PathTraceEnvironmentSamplingEnabled(environment) ?
        PathTracePowerHeuristic(previousPdf, PathTraceEnvironmentPdf(environment, direction)) : 1.0f;
    float sunWeight = PathTracePowerHeuristic(previousPdf, PathTraceSunPdf(sun, direction));
    // S5: the clouds' shadow on the sun, as on its light samples.
    return environmentRadiance * environmentWeight + sunRadiance * sunWeight * SkyFrameCloudShadow(skyFrameInfoIndex, origin);
}

// Adds one light sample: f * cos * Li * visibility * MIS / pdf. Delta lights (pdf 0) use weight 1. diffuseRadiance
// is the same expression with the BSDF's diffuse lobe in place of f (signal extraction only): the MIS weight and
// the densities are those of the full estimator, so the two lobes' parts of a sample are split exactly.
float3 PathTraceShadeLightSampleLobes(PathTraceSurface surface, float3 position, PathTraceLightSample lightSample,
    inout uint rayCount, out float3 diffuseRadiance)
{
    diffuseRadiance = float3(0.0f, 0.0f, 0.0f);

    if(!lightSample.valid || !PathTraceDirectionOnSurface(surface, lightSample.direction))
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    float3 diffuseValue;
    float cosine = PathTraceSurfaceCosine(surface, lightSample.direction);
    float3 value = PathTraceEvaluateBSDFLobes(surface, lightSample.direction, diffuseValue) * cosine *
        lightSample.radiance;

    if(!any(value > 0.0f))
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    float weight = 1.0f;

    if(lightSample.pdf > 0.0f)
    {
        weight = PathTracePowerHeuristic(lightSample.pdf, PathTracePdf(surface, lightSample.direction)) / lightSample.pdf;
    }

    if(!PathTraceSurfaceVisible(position, surface, lightSample.direction, lightSample.distance, rayCount))
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

#if defined(PATH_TRACE_TRANSMISSION)
    diffuseRadiance = diffuseValue * cosine * lightSample.radiance * weight * g_pathTraceShadowTint;
    return value * weight * g_pathTraceShadowTint;
#else
    diffuseRadiance = diffuseValue * cosine * lightSample.radiance * weight;
    return value * weight;
#endif
}

float3 PathTraceShadeLightSample(PathTraceSurface surface, float3 position, PathTraceLightSample lightSample,
    inout uint rayCount)
{
    float3 diffuseRadiance;
    return PathTraceShadeLightSampleLobes(surface, position, lightSample, rayCount, diffuseRadiance);
}

#ifdef PATH_TRACE_SAMPLED_NEE
// PathTraceShadeLightSampleLobes before its visibility test: the light sample's unshadowed contribution f * cos * Li (and
// its diffuse-lobe part), zero exactly where the shade helper returns zero without tracing. Table lights are delta lights
// (pdf 0), so the shade helper's MIS weight is one for them.
float3 PathTraceUnshadowedLightSampleLobes(PathTraceSurface surface, PathTraceLightSample lightSample,
    out float3 diffuseValue)
{
    diffuseValue = float3(0.0f, 0.0f, 0.0f);

    if(!lightSample.valid || !PathTraceDirectionOnSurface(surface, lightSample.direction))
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    float3 diffuseLobe;
    const float cosine = PathTraceSurfaceCosine(surface, lightSample.direction);
    const float3 value = PathTraceEvaluateBSDFLobes(surface, lightSample.direction, diffuseLobe) * cosine *
        lightSample.radiance;

    if(!any(value > 0.0f))
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    diffuseValue = diffuseLobe * cosine * lightSample.radiance;
    return value;
}

// M4.2A sampled table-light NEE at an indirect vertex: the directional table lights enumerated as in the exhaustive loop,
// then fixed-allocation RIS over the disjoint finite-light pools (LightSamplingAllocate) with one visibility test for the
// selected light. Candidate weights w = p_hat / (K_t p_t), p_hat the luminance of the unshadowed contribution; the
// selected light Y contributes f(Y) V(Y) * sum(w) / p_hat(Y). Adds to radiance and diffuseRadiance and returns true; returns
// false (nothing added, no random numbers drawn) when the exhaustive loop must run instead: mode off, a primary vertex,
// or no light-sampling structures published for exactly this light table.
bool PathTraceSampledTableLighting(PathTraceSurface surface, float3 position, inout PathTraceRandom random,
    inout uint rayCount, inout float3 radiance, inout float3 diffuseRadiance)
{
    const uint mode = sceneLightPadding.y;

    if((mode & PATH_TRACE_SAMPLED_NEE_ACTIVE) == 0u || g_pathTraceNeeVertex == 0u)
    {
        return false;
    }

    const LightSamplingConstants sampling = LightSamplingLoadConstants(sceneLightPadding.x);

    if(sampling.valid == 0u || sampling.tableLightCount != sceneLightCount)
    {
        return false;
    }

    float3 sampleDiffuse;

    for(uint directional = 0u; directional < sampling.directionalCount; ++directional)
    {
        const uint lightIndex = LightSamplingDirectionalLight(sampling, directional);
        PathTraceLightSample lightSample = PathTraceSampleTableLightFor(surface, SceneLightLoad(sceneLightBufferIndex, lightIndex),
            position);
        radiance += PathTraceShadeLightSampleLobes(surface, position, lightSample, rayCount, sampleDiffuse);
        diffuseRadiance += sampleDiffuse;
    }

    const LightSamplingPools pools = LightSamplingPoolsAt(sampling, position);
    uint candidates = clamp((mode >> PATH_TRACE_SAMPLED_NEE_CANDIDATE_SHIFT) & PATH_TRACE_SAMPLED_NEE_CANDIDATE_MASK,
        2u, 8u);
    const uint proposal = (mode >> PATH_TRACE_SAMPLED_NEE_PROPOSAL_SHIFT) & 3u;

    if((mode & PATH_TRACE_SAMPLED_NEE_VERTEX_CANDIDATES) != 0u)
    {
        const uint next = g_pathTraceNeeVertex + 1u;
        candidates = max(4u * candidates / (next * next), 1u);
    }

    float weightSum = 0.0f;
    float selectedTarget = 0.0f;
    float3 selectedValue = float3(0.0f, 0.0f, 0.0f);
    float3 selectedDiffuse = float3(0.0f, 0.0f, 0.0f);
    PathTraceLightSample selected = (PathTraceLightSample)0;

    if(proposal != PATH_TRACE_SAMPLED_NEE_PROPOSAL_M42)
    {
        // The union of the cell's nominal list (every binned light reaching the point) and the wide pool; outside the grid
        // the cell list is empty and the wide pool alone reaches the point. Disjoint, so each light appears once.
        ByteAddressBuffer structures = LightSamplingBuffer(sampling);
        const uint nominal = pools.cell.nominalCount;
        const uint members = nominal + pools.wideCount;

        // Proposal 3 (test only): the walk at every vertex.
        if((proposal == PATH_TRACE_SAMPLED_NEE_PROPOSAL_WALK && g_pathTraceNeeVertex == 1u) || proposal == 3u)
        {
            // ReSTIR PT's adaptive systematic sampler (RestirPtInitialBody.hlsli, x1): member l with cheap target t_l > 0
            // is crossed with spacing s_l = (T_{l-1} + t_l) (N / l) / M; the phase stays uniform from member to member, so
            // member l receives c_l samples with E[c_l] = t_l / s_l, each weighing p_hat s_l / t_l. The weight sum is an
            // unbiased estimate of sum p_hat, and RIS over the samples is unbiased.
            float cumulative = 0.0f;
            float phase = PathTraceNextFloat(random);
            // ReSTIR PT's deferred evaluation (E1q): the cheap scan in lockstep across the wave, at most two queued members
            // per lane, one full-evaluation round whenever a lane's queue is full or a lane has finished its list.
            uint queueFrontLight = 0u;
            float queueFrontScale = 0.0f;
            uint queueBackLight = 0u;
            float queueBackScale = 0.0f;
            uint queued = 0u;
            uint member = 0u;

            [loop]
            while(member < members || queued != 0u)
            {
                if(member < members)
                {
                    const uint light = member < nominal ?
                        structures.Load(LIGHT_SAMPLING_HEADER_BYTES + sampling.listsOffset + (pools.cell.offset + member) * 4u) :
                        structures.Load(LIGHT_SAMPLING_HEADER_BYTES + sampling.wideOffset + (member - nominal) * 16u + 12u);
                    const GPULight scanLight = SceneLightLoad(sceneLightBufferIndex, light);
                    float cheap;

                    // A mesh light's full evaluation below samples a new point, so its cheap weight cannot depend on one:
                    // the point-free proposal (positive wherever any of its points may contribute).
                    if(scanLight.type == SCENE_LIGHT_MESH)
                    {
                        cheap = PathTraceMeshLightCheap(scanLight, position, surface.normal,
                            PathTraceTranslucent(surface));
                    }
                    else if(scanLight.type == SCENE_LIGHT_AREA)
                    {
                        // Area lights: point-free too (PathTraceAreaLightCheap).
                        cheap = PathTraceAreaLightCheap(scanLight, position, surface.normal, PathTraceTranslucent(surface));
                    }
                    else
                    {
                        const PathTraceLightSample lightSample = PathTraceSampleTableLight(scanLight, position);
                        cheap = lightSample.valid && PathTraceDirectionOnSurface(surface, lightSample.direction) ?
                            PathTraceLuminance(lightSample.radiance) *
                            max(PathTraceSurfaceCosine(surface, lightSample.direction), 0.05f) : 0.0f;
                    }

                    if(cheap > 0.0f && isfinite(cheap))
                    {
                        cumulative += cheap;
                        const float spacing = cumulative * (float(members) / float(member + 1u)) / float(candidates);
                        const float span = cheap / spacing;
                        const uint count = span > phase ? uint(ceil(span - phase)) : 0u;
                        phase = frac(phase + float(count) - span);

                        if(count != 0u)
                        {
                            const float scale = float(count) * spacing / cheap;

                            if(queued == 0u)
                            {
                                queueFrontLight = light;
                                queueFrontScale = scale;
                            }
                            else
                            {
                                queueBackLight = light;
                                queueBackScale = scale;
                            }

                            ++queued;
                        }
                    }

                    ++member;
                }

                const bool listDone = member >= members;

                if(WaveActiveAnyTrue(queued == 2u || (listDone && queued != 0u)) && queued != 0u)
                {
                    const PathTraceLightSample lightSample = PathTraceSampleTableLightFor(surface, SceneLightLoad(sceneLightBufferIndex,
                        queueFrontLight), position);
                    float3 diffuseValue;
                    const float3 value = PathTraceUnshadowedLightSampleLobes(surface, lightSample, diffuseValue);
                    const float target = PathTraceSampledNeeTarget(PathTraceLuminance(value));
                    const float weight = target * queueFrontScale;
                    const float selectionRandom = PathTraceNextFloat(random);
                    queueFrontLight = queueBackLight;
                    queueFrontScale = queueBackScale;
                    --queued;

                    if(weight > 0.0f && isfinite(weight) && all(isfinite(value)))
                    {
                        weightSum += weight;

                        if(selectionRandom * weightSum < weight)
                        {
                            selected = lightSample;
                            selectedTarget = target;
                            selectedValue = value;
                            selectedDiffuse = diffuseValue;
                        }
                    }
                }
            }
        }
        else
        {
            [loop]
            for(uint candidateIndex = 0u; candidateIndex < candidates && members != 0u; ++candidateIndex)
            {
                const uint draw = LightSamplingMulHi(PathTraceNextUint(random), members);
                const float selectionRandom = PathTraceNextFloat(random);
                const uint light = draw < nominal ?
                    structures.Load(LIGHT_SAMPLING_HEADER_BYTES + sampling.listsOffset + (pools.cell.offset + draw) * 4u) :
                    structures.Load(LIGHT_SAMPLING_HEADER_BYTES + sampling.wideOffset + (draw - nominal) * 16u + 12u);
                const PathTraceLightSample lightSample = PathTraceSampleTableLightFor(surface, SceneLightLoad(sceneLightBufferIndex,
                    light), position);
                float3 diffuseValue;
                const float3 value = PathTraceUnshadowedLightSampleLobes(surface, lightSample, diffuseValue);
                const float target = PathTraceSampledNeeTarget(PathTraceLuminance(value));
                const float weight = target / (float(candidates) * LightSamplingUniformProbability(draw, members));

                if(!(weight > 0.0f) || !isfinite(weight) || !all(isfinite(value)))
                {
                    continue;
                }

                weightSum += weight;

                if(selectionRandom * weightSum < weight)
                {
                    selected = lightSample;
                    selectedTarget = target;
                    selectedValue = value;
                    selectedDiffuse = diffuseValue;
                }
            }
        }
    }

    const LightSamplingAllocation allocation = LightSamplingAllocate(sampling, pools, candidates);
    const uint candidateCount = proposal == PATH_TRACE_SAMPLED_NEE_PROPOSAL_M42 ? LightSamplingCandidateCount(allocation) : 0u;

    [loop]
    for(uint candidateIndex = 0u; candidateIndex < candidateCount; ++candidateIndex)
    {
        const uint random0 = PathTraceNextUint(random);
        const uint random1 = PathTraceNextUint(random);
        const float selectionRandom = PathTraceNextFloat(random);
        const LightSamplingCandidate candidate = LightSamplingDrawCandidate(sampling, pools, allocation, candidateIndex,
            random0, random1);

        if(!candidate.valid)
        {
            continue;
        }

        const PathTraceLightSample lightSample = PathTraceSampleTableLightFor(surface, SceneLightLoad(sceneLightBufferIndex,
            candidate.light), position);
        float3 diffuseValue;
        const float3 value = PathTraceUnshadowedLightSampleLobes(surface, lightSample, diffuseValue);
        const float target = PathTraceSampledNeeTarget(PathTraceLuminance(value));
        const float weight = target / candidate.density;

        // A zero, negative or non-finite weight is a candidate that contributes nothing; it still counts in K.
        if(!(weight > 0.0f) || !isfinite(weight) || !all(isfinite(value)))
        {
            continue;
        }

        weightSum += weight;

        if(selectionRandom * weightSum < weight)
        {
            selected = lightSample;
            selectedTarget = target;
            selectedValue = value;
            selectedDiffuse = diffuseValue;
        }
    }

    if(weightSum > 0.0f && isfinite(weightSum) &&
        PathTraceSurfaceVisible(position, surface, selected.direction, selected.distance, rayCount))
    {
#if defined(PATH_TRACE_TRANSMISSION)
        const float3 scale = weightSum / selectedTarget * g_pathTraceShadowTint;
#else
        const float scale = weightSum / selectedTarget;
#endif

        // M4.2B: with the exempt or separate clamp policy the vertex loop clamps this estimate apart from the rest.
        if(PathTraceSampledNeeClampPolicy() == PATH_TRACE_SAMPLED_NEE_CLAMP_JOINT)
        {
            radiance += selectedValue * scale;
            diffuseRadiance += selectedDiffuse * scale;
        }
        else
        {
            g_pathTraceSampledFinite = selectedValue * scale;
            g_pathTraceSampledFiniteDiffuse = selectedDiffuse * scale;
        }
    }

    return true;
}
#endif

float3 PathTraceDirectLightingLobes(PathTraceSurface surface, float3 position, inout PathTraceRandom random,
    inout uint rayCount, out float3 diffuseRadiance)
{
    float3 radiance = float3(0.0f, 0.0f, 0.0f);
    diffuseRadiance = float3(0.0f, 0.0f, 0.0f);
    float3 sampleDiffuse;

    // Random numbers are consumed unconditionally so sample streams stay aligned across scenes.
    float2 sunRandom = PathTraceNextFloat2(random);
    float4 environmentRandom = PathTraceNextFloat4(random);

    PathTraceSun sun = PathTraceFrameSun();

    if(PathTraceSunHasEnergy(sun))
    {
        // S5: through the clouds' shadow at this vertex.
        PathTraceLightSample sunSample = PathTraceSampleSun(sun, sunRandom);
        sunSample.radiance *= SkyFrameCloudShadow(skyFrameInfoIndex, position);
        radiance += PathTraceShadeLightSampleLobes(surface, position, sunSample, rayCount, sampleDiffuse);
        diffuseRadiance += sampleDiffuse;
    }

    uint lightCount = sceneLightCount;

#ifdef PATH_TRACE_SAMPLED_NEE
    // M4.2A: the sampled estimator replaces the table loop below at indirect vertices when it is active.
    if(PathTraceSampledTableLighting(surface, position, random, rayCount, radiance, diffuseRadiance))
    {
        lightCount = 0u;
    }
#endif

    for(uint lightIndex = 0u; lightIndex < lightCount; ++lightIndex)
    {
        PathTraceLightSample lightSample = PathTraceSampleTableLightFor(surface, SceneLightLoad(sceneLightBufferIndex, lightIndex), position);
        radiance += PathTraceShadeLightSampleLobes(surface, position, lightSample, rayCount, sampleDiffuse);
        diffuseRadiance += sampleDiffuse;
    }

    PathTraceEnvironment environment = PathTraceFrameEnvironment();

    if(PathTraceEnvironmentSamplingEnabled(environment))
    {
        PathTraceLightSample environmentSample = PathTraceSampleEnvironment(environment, environmentSampler,
            environmentRandom);
        radiance += PathTraceShadeLightSampleLobes(surface, position, environmentSample, rayCount, sampleDiffuse);
        diffuseRadiance += sampleDiffuse;
    }

    return radiance;
}

#ifdef PATH_TRACE_SHARC_NV_TRAINING
// NVIDIA SHARC training's next-event estimation: the sun and environment as PathTraceDirectLightingLobes, but one table
// light instead of all of them. A single-pass weighted reservoir picks light i with probability w_i / sum(w), where w_i
// is the luminance of its unshadowed incident radiance here (no rays). w_i is zero only where the light contributes
// nothing (out of range, outside its cone), so dividing the shaded sample by its probability is unbiased. Table lights
// are delta lights (pdf 0), so no BSDF-sampled MIS weight depends on the selection.
float3 PathTraceSharcNvTrainingDirectLighting(PathTraceSurface surface, float3 position, inout PathTraceRandom random,
    inout uint rayCount, out float3 diffuseRadiance)
{
    float3 radiance = float3(0.0f, 0.0f, 0.0f);
    diffuseRadiance = float3(0.0f, 0.0f, 0.0f);
    float3 sampleDiffuse;
    float2 sunRandom = PathTraceNextFloat2(random);
    float4 environmentRandom = PathTraceNextFloat4(random);
    float selectionRandom = PathTraceNextFloat(random);

    PathTraceSun sun = PathTraceFrameSun();

    if(PathTraceSunHasEnergy(sun))
    {
        // S5: through the clouds' shadow at this vertex.
        PathTraceLightSample sunSample = PathTraceSampleSun(sun, sunRandom);
        sunSample.radiance *= SkyFrameCloudShadow(skyFrameInfoIndex, position);
        radiance += PathTraceShadeLightSampleLobes(surface, position, sunSample, rayCount, sampleDiffuse);
        diffuseRadiance += sampleDiffuse;
    }

    uint lightCount = sceneLightCount;
    float totalWeight = 0.0f;
    float selectedWeight = 0.0f;
    PathTraceLightSample selected = (PathTraceLightSample)0;

#ifdef PATH_TRACE_SAMPLED_NEE
    // M4.2C: the M4.2B sampled estimator (directionals enumerated, RIS over the disjoint finite-light pools, one shadow
    // ray) replaces the one-light reservoir over every table light when the training mode bit selects it. Both are
    // unbiased estimates of the vertex's table-light NEE; the clamp policy of the vertex loop applies to either.
    if(PathTraceSampledTableLighting(surface, position, random, rayCount, radiance, diffuseRadiance))
    {
        lightCount = 0u;
    }
#endif

    for(uint lightIndex = 0u; lightIndex < lightCount; ++lightIndex)
    {
        PathTraceLightSample lightSample = PathTraceSampleTableLightFor(surface, SceneLightLoad(sceneLightBufferIndex, lightIndex), position);
        float weight = lightSample.valid ? PathTraceLuminance(lightSample.radiance) : 0.0f;

        if(!(weight > 0.0f) || !isfinite(weight))
        {
            continue;
        }

        totalWeight += weight;

        // Keeps candidate i with probability w_i / (running total); the survivor has probability w_i / sum(w).
        if(selectionRandom * totalWeight < weight)
        {
            selected = lightSample;
            selectedWeight = weight;
            selectionRandom = selectionRandom * totalWeight / weight;
        }
        else
        {
            selectionRandom = (selectionRandom * totalWeight - weight) / (totalWeight - weight);
        }
    }

    if(selectedWeight > 0.0f && isfinite(totalWeight))
    {
        float inverseProbability = totalWeight / selectedWeight;
        radiance += PathTraceShadeLightSampleLobes(surface, position, selected, rayCount, sampleDiffuse) *
            inverseProbability;
        diffuseRadiance += sampleDiffuse * inverseProbability;
    }

    PathTraceEnvironment environment = PathTraceFrameEnvironment();

    if(PathTraceEnvironmentSamplingEnabled(environment))
    {
        PathTraceLightSample environmentSample = PathTraceSampleEnvironment(environment, environmentSampler,
            environmentRandom);
        radiance += PathTraceShadeLightSampleLobes(surface, position, environmentSample, rayCount, sampleDiffuse);
        diffuseRadiance += sampleDiffuse;
    }

    return radiance;
}
#endif

float3 PathTraceDirectLighting(PathTraceSurface surface, float3 position, inout PathTraceRandom random,
    inout uint rayCount)
{
    float3 diffuseRadiance;
    return PathTraceDirectLightingLobes(surface, position, random, rayCount, diffuseRadiance);
}

void PathTraceCameraRay(uint2 pixel, float2 jitter, out float3 origin, out float3 direction, out float maximumDistance)
{
    // The ray spans exactly the raster frustum.
    float2 uv = (float2(pixel) + jitter) / float2(resolution);
    float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
    float4 nearPoint = mul(inverseViewProjection, float4(ndc, SCENE_DEPTH_NEAR, 1.0f));
    float4 farPoint = mul(inverseViewProjection, float4(ndc, SCENE_DEPTH_FAR, 1.0f));
    origin = nearPoint.xyz / nearPoint.w;
    float3 segment = farPoint.xyz / farPoint.w - origin;
    maximumDistance = length(segment);
    direction = segment / max(maximumDistance, 1.0e-20f);
}

#ifdef PATH_TRACE_SER
// SER S3A/S5A (the SER wrappers only, lib_6_9): a radiance ray traced as a HitObject, then executed by
// Invoke, which runs the same closest-hit or miss shader with the same payload as TraceRay would. Only reorder
// moves the thread: per-pixel state (RNG, throughput, radiance, ray counts) is thread-local and the path tracer
// writes its UAVs at the pixel's own address after the loop, so reordering changes no result (the wave sums of
// the statistics still count every thread once, in whichever wave it ends). The hint is the hit instance's
// InstanceID (its RayTracingInstanceData index), truncated to the hint bits; misses use the top hint value. A
// collision only costs coherence. Visibility rays never come here.
static const uint PATH_TRACE_SER_MISS_HINT = 0xFFFFu;
static const uint PATH_TRACE_SER_HINT_BITS = 16u;

void PathTraceTraceRadianceReordered(RayDesc ray, uint instanceMask, bool reorder, inout PathTracePayload payload)
{
    PathTraceCountReferenceRay(reorder ? 1u : 0u);
    dx::HitObject hit = dx::HitObject::TraceRay(scene, RAY_FLAG_NONE, instanceMask, 0, HIT_GROUP_GEOMETRY_STRIDE, PATH_TRACE_MISS_RADIANCE,
        ray, payload);

    if(reorder)
    {
        uint hint = hit.IsHit() ? (hit.GetInstanceID() & PATH_TRACE_SER_MISS_HINT) : PATH_TRACE_SER_MISS_HINT;
        dx::MaybeReorderThread(hit, hint, PATH_TRACE_SER_HINT_BITS);
    }

    dx::HitObject::Invoke(hit, payload);
}
#endif

#ifdef PATH_TRACE_DIRECT_COMPUTE
// The ReSTIR DI direct pass as a compute shader (DirectLighting/): a radiance ray traced with inline RayQuery, defined
// after the closest-hit helpers it shares with PathTraceClosestHit.
void PathTraceTraceRadianceInline(RayDesc ray, uint instanceMask, inout PathTracePayload payload);
#endif

#ifdef PATH_TRACE_RESTIR_PT_LIBRARY
// ReSTIR PT reads the tangent from the triangle the G-buffer identity names (RestirPtInitialBody.hlsli); false when this
// frame's identity target is unavailable.
bool RestirPtPrimaryTangentFromIdentity(uint2 pixel, float3 position, uint materialIndex, out uint packedTangent);
#endif

// OpenPBR anisotropy at the raster primary (PathTracePrimarySurface.hlsli; layered tier only, since the base tier compiles
// the anisotropy flag out). The G-buffer has no tangent. ReSTIR PT interpolates it on the triangle the identity target
// names, with no ray; otherwise an anisotropic pixel traces its camera ray once and takes the hit's tangent
// (PathTraceClosestHitBody.hlsli) when the hit has the decoded material. A miss, another material (such as a PSR-replaced
// pixel) or a mesh without tangents leaves the base isotropic.
uint PathTracePrimaryTangent(uint2 pixel, float3 origin, float3 position, uint materialIndex)
{
#ifdef PATH_TRACE_RESTIR_PT_LIBRARY
    uint identityTangent;

    if(!g_pathTracePrimaryPreviousFrame &&
        RestirPtPrimaryTangentFromIdentity(pixel, position, materialIndex, identityTangent))
    {
        return identityTangent;
    }
#endif

    float3 offset = position - origin;
    float distance = length(offset);

    if(!(distance > 0.0f) || !isfinite(distance))
    {
        return OPENPBR_PACKED_VECTOR_NONE;
    }

    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = offset / distance;
    ray.TMin = 0.0f;
    ray.TMax = distance * 1.01f + 1.0e-3f;

    PathTracePayload payload = (PathTracePayload)0;
    payload.hitDistance = -1.0f;
    payload.packedTangent = OPENPBR_PACKED_VECTOR_NONE;
#if defined(PATH_TRACE_DIRECT_COMPUTE)
    PathTraceTraceRadianceInline(ray, SCENE_RAY_MASK, payload);
#else
    TraceRay(scene, RAY_FLAG_NONE, SCENE_RAY_MASK, 0, HIT_GROUP_GEOMETRY_STRIDE, PATH_TRACE_MISS_RADIANCE, ray, payload);
#endif

    if(payload.hitDistance < 0.0f || payload.materialIndex != materialIndex)
    {
        return OPENPBR_PACKED_VECTOR_NONE;
    }

    return payload.packedTangent;
}

// How the path loop forms its first vertex. Every ray-generation entry passes one of these as a literal,
// so the compiler specialises the loop per entry and folds the other cases away: the reference entry's loop
// is exactly the RTXPT.1 loop (RTXPT.2 R2 and R3 verify its accumulation bit for bit).
static const uint PATH_TRACE_PRIMARY_CAMERA = 0u;
static const uint PATH_TRACE_PRIMARY_PIXEL_CENTER = 1u;
static const uint PATH_TRACE_PRIMARY_RASTER = 2u;
// RTXPT.3 ReSTIR DI indirect pass: the raster primary whose vertex-0 direct light is the RTXDI estimate the ReSTIR
// DI direct pass stored for this pixel and sample. (3 was the retired fused ReSTIR DI primary.)
static const uint PATH_TRACE_PRIMARY_RASTER_SPLIT_INDIRECT = 4u;

// The tier of a path's hits: the Reference camera paths apply every decal with its normals; the real-time paths the hit tier.
uint PathTraceDecalTier(uint primary)
{
    return primary == PATH_TRACE_PRIMARY_CAMERA || primary == PATH_TRACE_PRIMARY_PIXEL_CENTER ?
        SURFACE_ACCUMULATION_TIER_REFERENCE : SURFACE_ACCUMULATION_TIER_HIT;
}

// -----------------------------------------------------------------------------
// RTXPT.3 ReSTIR DI: per-sample vertex-0 direct radiance, three floats per pixel and sample, sample-major. The
// direct pass writes every active pixel's slots before the indirect pass reads them.
// -----------------------------------------------------------------------------

static uint2 g_splitPixel;
static uint g_splitSampleOffset;

uint PathTraceSplitDirectRadianceAddress(uint2 pixel, uint sampleOffset)
{
    uint element = (sampleOffset * resolution.y + pixel.y) * resolution.x + pixel.x;
    return element * 12u;
}

// The indirect pass's vertex-0 direct light. The six randoms PathTraceDirectLighting would draw are drawn and
// discarded, so every later random number of the path matches the raster-primary mode's.
float3 PathTraceSplitDirectLighting(inout PathTraceRandom random)
{
    PathTraceNextFloat2(random);
    PathTraceNextFloat4(random);

    RWByteAddressBuffer directRadiance = ResourceDescriptorHeap[splitDirectRadianceIndex];
    return asfloat(directRadiance.Load3(PathTraceSplitDirectRadianceAddress(g_splitPixel, g_splitSampleOffset)));
}

// RTXPT D.1B.2: the diffuse part of the same sample's vertex-0 direct radiance, written by the direct pass's
// extraction ray generation.
float3 PathTraceSplitDirectDiffuse()
{
    RWByteAddressBuffer directDiffuse = ResourceDescriptorHeap[splitDirectDiffuseIndex];
    return asfloat(directDiffuse.Load3(PathTraceSplitDirectRadianceAddress(g_splitPixel, g_splitSampleOffset)));
}

#ifdef PATH_TRACE_RESTIR_DI_LIBRARY
// RTXPT.3 ReSTIR DI direct pass: per-path-sample RTXDI inputs, set by its ray generation before each sample.
static uint2 g_rtxdiPixel;
static uint g_rtxdiSampleSeed;
// Visibility rays traced by initial sampling, added to the pixel's ray count.
static uint g_rtxdiInitialSamplingRays;
// PT.2A: the initial-visibility ray of this path sample (RtxdiBridgeInitialVisible). It leaves the current surface at the
// position and geometric normal shading uses, so a final ray with the same direction and distance bits is the same ray.
static bool g_rtxdiInitialRayKnown;
static float3 g_rtxdiInitialRayDirection;
static float g_rtxdiInitialRayDistance;
static bool g_rtxdiInitialRayVisible;
#if defined(PATH_TRACE_TRANSMISSION)
static float3 g_rtxdiInitialRayTint;
#endif
// PT.2B, separate-MIS strategy: the RTXDI random-sampler pass of the HDRI light sample (unused by the SDK's passes).
static const uint PATH_TRACE_RTXDI_ENVIRONMENT_RANDOM_SEED = 41u;

// -----------------------------------------------------------------------------
// ReSTIR GI reuse inputs: this frame's and the previous frame's G-buffer surfaces (R4 history).
// -----------------------------------------------------------------------------

#if PATH_TRACE_RTXDI_STAGE == 8 || PATH_TRACE_RTXDI_STAGE == 9
// GI optimization (2026-12-02): the GI reuse passes' surface. Reuse needs a neighbour's position, normals, linear depth and
// similarity fields (lobe flags, roughness, metallic), and the diffuse target needs no material (RAB_GetGISampleTargetPdf-
// ForSurface below), so the surface is decoded and lifted exactly as PathTraceReconstructPrimaryVertex does (position, the
// geometric normal facing the viewer, the horizon-corrected shading normal) without the OpenPBR material setup and BSDF
// finalization: the full reconstruction ran for every neighbour and kept the passes at ~20% occupancy (Nsight 2026-12-02).
RAB_Surface PathTraceHybridGiLoadSurface(int2 pixel, bool previousFrame)
{
    RAB_Surface bridgeSurface = RAB_EmptySurface();

    if(any(pixel < 0) || any(pixel >= int2(resolution)))
    {
        return bridgeSurface;
    }

    Texture2D<float> depthTexture = ResourceDescriptorHeap[previousFrame ? rtxdiPreviousDepthIndex : gBufferDepthIndex];
    Texture2D<float4> materialTexture = ResourceDescriptorHeap[previousFrame ? rtxdiPreviousMaterialIndex :
        gBufferMaterialIndex];
    Texture2D<float4> surfaceTexture = ResourceDescriptorHeap[previousFrame ? rtxdiPreviousSurfaceIndex :
        gBufferSurfaceIndex];
    Texture2D<float4> geometricNormalTexture = ResourceDescriptorHeap[previousFrame ?
        rtxdiPreviousGeometricNormalIndex : gBufferGeometricNormalIndex];
    const PathTraceGBufferSample gBuffer = PathTraceLoadGBuffer(uint2(pixel), depthTexture, materialTexture,
        surfaceTexture, geometricNormalTexture);

    if(!SceneDepthIsSurface(gBuffer.depth))
    {
        return bridgeSurface;
    }

    // The material index's validity, as PathTraceDecodePrimaryVertex checks it; only the lobe flags are read.
    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    uint materialCount;
    uint materialStride;
    materials.GetDimensions(materialCount, materialStride);
    const uint storedRow = MaterialRowDecode(gBuffer.surface.w);

    if(storedRow >= PATH_TRACE_PRIMARY_MAXIMUM_MATERIALS || storedRow >= materialCount)
    {
        return bridgeSurface;
    }

    PathTracePrimaryCamera camera;
    camera.inverseCameraRelativeViewProjection = previousFrame ? rtxdiPreviousInverseCameraRelativeViewProjection :
        inverseCameraRelativeViewProjection;
    camera.cameraPosition = previousFrame ? rtxdiPreviousCameraPosition : cameraPosition;
    camera.resolution = resolution;

    float3 cameraRelative = PathTraceUnprojectCameraRelative(uint2(pixel), gBuffer.depth, camera);
    const float distanceSquared = dot(cameraRelative, cameraRelative);
    const float shadingLengthSquared = dot(gBuffer.surface.xyz, gBuffer.surface.xyz);
    const float geometricLengthSquared = dot(gBuffer.geometricNormal.xyz, gBuffer.geometricNormal.xyz);

    if(!all(isfinite(cameraRelative)) || !(distanceSquared > 0.0f) || !(shadingLengthSquared > 1.0e-8f) ||
        !isfinite(shadingLengthSquared) || !(geometricLengthSquared > 1.0e-8f) || !isfinite(geometricLengthSquared))
    {
        return bridgeSurface;
    }

    const float3 view = -cameraRelative * rsqrt(distanceSquared);
    float3 normal = gBuffer.surface.xyz * rsqrt(shadingLengthSquared);
    float3 geometricNormal = gBuffer.geometricNormal.xyz * rsqrt(geometricLengthSquared);

    // Two-sided, as PathTraceDecodePrimaryVertex; then PathTraceFinalizeSurface's view tests and horizon correction.
    if(dot(geometricNormal, view) < 0.0f)
    {
        geometricNormal = -geometricNormal;
        normal = -normal;
    }

    if(!(dot(geometricNormal, view) > 0.0f))
    {
        return bridgeSurface;
    }

    normal = CorrectShadingNormalViewHorizon(normal, geometricNormal, view);
    const float normalDotView = dot(normal, view);

    if(!(normalDotView > 0.0f))
    {
        return bridgeSurface;
    }

    const float lift = PathTracePrimarySurfaceLift(uint2(pixel), gBuffer.depth, cameraRelative, geometricNormal, camera) *
        PathTracePrimaryLiftScale(gBuffer.geometricNormal.xyz);
    cameraRelative += geometricNormal * lift;

    bridgeSurface.position = camera.cameraPosition + cameraRelative;
    bridgeSurface.surface.view = view;
    bridgeSurface.surface.normal = normal;
    bridgeSurface.surface.geometricNormal = geometricNormal;
    bridgeSurface.surface.normalDotView = normalDotView;
    bridgeSurface.surface.baseColor = gBuffer.material.rgb;
#if defined(PATH_TRACE_TRANSMISSION)
    bridgeSurface.surface.baseColor *= PathTraceGlassDiffuseScale(materials[storedRow]);
#endif
    bridgeSurface.surface.material.lobeFlags = materials[storedRow].lobeFlags;
    bridgeSurface.surface.material.roughness = saturate(gBuffer.material.w);
    bridgeSurface.surface.material.metallic = saturate(gBuffer.geometricNormal.w);

    // P-13: a translucent sheet's far side (the GI target weighs both sides, visibility leaves through the far side).
    if(PathTraceTranslucent(bridgeSurface.surface))
    {
        bridgeSurface.surface.rayBackLift = 2.0f * lift;
        bridgeSurface.surface.material.subsurfaceTransmission = MaterialSubsurfaceTransmissionFromFront(
            materials[storedRow], gBuffer.material.rgb);
    }

    bridgeSurface.valid = true;
    bridgeSurface.linearDepth = dot(previousFrame ? rtxdiPreviousCameraForward : rtxdiCameraForward,
        bridgeSurface.position - camera.cameraPosition);
    return bridgeSurface;
}

RAB_Surface RtxdiBridgeLoadSurface(int2 pixel, bool previousFrame)
{
    return PathTraceHybridGiLoadSurface(pixel, previousFrame);
}
#endif

// WNP.2 initial visibility: the same shadow ray shading uses, from the current surface.
// PT.2A: the ray and its result are remembered for final shading.
bool RtxdiBridgeInitialVisible(RAB_Surface bridgeSurface, RAB_LightSample lightSample)
{
    if(!lightSample.sample.valid)
    {
        return false;
    }

    g_rtxdiInitialRayVisible = PathTraceSurfaceVisible(bridgeSurface.position, bridgeSurface.surface,
        lightSample.sample.direction, lightSample.sample.distance, g_rtxdiInitialSamplingRays);
#if defined(PATH_TRACE_TRANSMISSION)
    g_rtxdiInitialRayTint = g_pathTraceShadowTint;
#endif
    g_rtxdiInitialRayDirection = lightSample.sample.direction;
    g_rtxdiInitialRayDistance = lightSample.sample.distance;
    g_rtxdiInitialRayKnown = true;
    return g_rtxdiInitialRayVisible;
}

#if RTXDI_ENVIRONMENT_STRATEGY == RTXDI_ENVIRONMENT_STRATEGY_RESERVOIR
// A BSDF candidate's ray: the shadow ray shading would trace toward a distant light in that direction.
bool RtxdiBridgeEscapes(RAB_Surface bridgeSurface, float3 direction)
{
    return PathTraceSurfaceVisible(bridgeSurface.position, bridgeSurface.surface, direction,
        PATH_TRACE_DISTANT_LIGHT_DISTANCE, g_rtxdiInitialSamplingRays);
}
#endif

#if PATH_TRACE_RTXDI_STAGE == 8 || PATH_TRACE_RTXDI_STAGE == 9
Buffer<float2> RtxdiNeighborOffsets()
{
    return ResourceDescriptorHeap[rtxdiNeighborOffsetsIndex];
}

#define RTXDI_NEIGHBOR_OFFSETS_BUFFER RtxdiNeighborOffsets()
#include "RtxdiReuseBridge.hlsli"
#endif

#if PATH_TRACE_RTXDI_STAGE >= 7 && PATH_TRACE_RTXDI_STAGE <= 9
// ReSTIR GI for the hybrid, step 2 (Documentation/Handoff/ReSTIR_GI_Hybrid_Design.md): RTXDI's GI reservoirs (three arrays:
// temporal output alternating 0/1 by RTXDI frame parity, the spatial output in 2) and the GI bridge callbacks. The target is
// the luminance of x1's broad (diffuse) lobe toward the sample times its radiance, the integrand GI estimates.
#include "Rtxdi/GI/ReSTIRGIParameters.h"

RWStructuredBuffer<RTXDI_PackedGIReservoir> RtxdiGIReservoirs()
{
    return ResourceDescriptorHeap[rtxdiGiReservoirIndex];
}

#define RTXDI_GI_RESERVOIR_BUFFER RtxdiGIReservoirs()
// Ray-traced bias correction: neighbours that cannot see the selected secondary vertex do not count in the normalization.
// Basic correction ignored occlusion and lost light near occluders (bedroom -10.9% against the plain hybrid).
#define RTXDI_GI_ALLOWED_BIAS_CORRECTION RTXDI_BIAS_CORRECTION_RAY_TRACED

// Tuning (compile-time; SDK defaults where they exist; permutation on as the RR guide asks).
#ifndef RTXDI_HYBRID_GI_SPATIAL_SAMPLES
#define RTXDI_HYBRID_GI_SPATIAL_SAMPLES 2
#endif
#ifndef RTXDI_HYBRID_GI_SPATIAL_RADIUS
#define RTXDI_HYBRID_GI_SPATIAL_RADIUS 32.0f
#endif
#ifndef RTXDI_HYBRID_GI_BOILING
// Distant-tower noise fix (Josh, 2026-12-05): 0.5 (was 0.2) suppresses the rare very bright GI samples that reuse spread
// into slow blotches under RR (NeonCity tower p99 2.75 -> 0.98, about 5% less GI light; build/ptdistant/review).
#define RTXDI_HYBRID_GI_BOILING 0.5f
#endif
#ifndef RTXDI_HYBRID_GI_PERMUTATION
#define RTXDI_HYBRID_GI_PERMUTATION 1
#endif
// The GI reuse passes' bias correction (ray-traced: basic correction lost light near occluders; it was only 0.4 ms cheaper).
#ifndef RTXDI_HYBRID_GI_BIAS_CORRECTION
#define RTXDI_HYBRID_GI_BIAS_CORRECTION RTXDI_BIAS_CORRECTION_RAY_TRACED
#endif
#ifndef RTXDI_HYBRID_GI_SPATIAL
#define RTXDI_HYBRID_GI_SPATIAL 1
#endif

float RAB_GetGISampleTargetPdfForSurface(float3 samplePosition, float3 sampleRadiance, RAB_Surface surface)
{
    if(!surface.valid)
    {
        return 0.0f;
    }

    const float3 toSample = samplePosition - surface.position;
    const float distance = length(toSample);

    if(!(distance > 0.0f))
    {
        return 0.0f;
    }

    const float3 direction = toSample / distance;

    if(!PathTraceDirectionOnSurface(surface.surface, direction))
    {
        return 0.0f;
    }

#if PATH_TRACE_RTXDI_STAGE == 8 || PATH_TRACE_RTXDI_STAGE == 9
    // P-13: on a translucent sheet each side's cosine is weighted by that side's albedo (the front color, or the
    // transmitted albedo), with a floor so the target stays positive wherever the broad lobe is (its multiple scatter).
    if(PathTraceTranslucent(surface.surface))
    {
        const bool below = PathTraceDirectionBelowSurface(surface.surface, direction);
        const float albedo = PathTraceLuminance(below ? surface.surface.material.subsurfaceTransmission :
            surface.surface.baseColor) + 0.02f;
        const float sideTarget = PathTraceLuminance(sampleRadiance) * PathTraceSurfaceCosine(surface.surface, direction) *
            albedo;
        return isfinite(sideTarget) && sideTarget > 0.0f ? sideTarget : 0.0f;
    }

    // GI optimization (2026-12-02): the reuse passes' target is the cosine-weighted radiance. The broad lobe is close to
    // Lambertian (diffuse plus multiple-scattering compensation), and its albedo is the same for every candidate a surface
    // resamples, so the selection is nearly unchanged; the target is positive wherever the broad lobe is, so the
    // estimate stays unbiased. The shading pass (stage 7) evaluates the full lobe.
    const float cosineTarget = PathTraceLuminance(sampleRadiance) * dot(surface.surface.normal, direction);
    return isfinite(cosineTarget) && cosineTarget > 0.0f ? cosineTarget : 0.0f;
#endif

    float3 diffuseValue;
    const float3 value = PathTraceEvaluateBroadLobe(surface.surface, direction, diffuseValue);
    const float target = PathTraceLuminance(value * saturate(PathTraceSurfaceCosine(surface.surface, direction)) *
        sampleRadiance);
    return isfinite(target) && target > 0.0f ? target : 0.0f;
}

// Reconnection Jacobians outside [1/10, 10] (grazing or much nearer/farther reuse) are rejected, as NVIDIA's sample does.
bool RAB_ValidateGISampleWithJacobian(inout float jacobian)
{
    return jacobian > 0.1f && jacobian < 10.0f && isfinite(jacobian);
}

bool RAB_GetConservativeVisibility(RAB_Surface surface, float3 samplePosition)
{
    const float3 toSample = samplePosition - surface.position;
    const float distance = length(toSample);
    uint rayCount = 0u;
    return distance > 0.0f && PathTraceSurfaceVisible(surface.position, surface.surface, toSample / distance,
        distance * 0.99f, rayCount);
}

// The temporal neighbour's visibility of a secondary vertex: from the previous surface through the current TLAS (the
// previous one is not retained, so after moved transforms the test meets the current occluders).
bool RAB_GetTemporalConservativeVisibility(RAB_Surface currentSurface, RAB_Surface previousSurface, float3 samplePosition)
{
    return previousSurface.valid && RAB_GetConservativeVisibility(previousSurface, samplePosition);
}

#include "Rtxdi/GI/Reservoir.hlsli"
#if PATH_TRACE_RTXDI_STAGE == 8
#define RTXDI_ENABLE_BOILING_FILTER 1
#define RTXDI_BOILING_FILTER_GROUP_SIZE 8
#include "Rtxdi/GI/TemporalResampling.hlsli"
#include "Rtxdi/GI/BoilingFilter.hlsli"
#elif PATH_TRACE_RTXDI_STAGE == 9
#include "Rtxdi/GI/SpatialResampling.hlsli"
#endif

uint PathTraceHybridGiCurrentArray()
{
    return rtxdiRuntime.frameIndex & 1u;
}

uint PathTraceHybridGiFinalArray()
{
    return RTXDI_HYBRID_GI_SPATIAL ? 2u : PathTraceHybridGiCurrentArray();
}
#endif

// RTXPT.3 Gate 1: vertex-0 direct light from one RTXDI reservoir, with MIS weight 1: a fresh initial reservoir, with no
// temporal or spatial reuse (Josh, 2026-12-01: under Ray Reconstruction it measured no better on NeonCity and worse on
// ManyLight; the reuse code was removed on 2026-12-20). The
// estimate is F(y) * V(y) * W (RtxdiApplicationBridge.hlsli); the indirect pass's non-delta continuation misses
// then add no sun radiance, and no HDRI radiance unless the HDRI is estimated separately (PT.2B, below). The six randoms
// PathTraceDirectLighting would draw are drawn and discarded, matching PathTraceSplitDirectLighting; the caller's
// stream is a placeholder (zero state), so nothing here may use those values.
// RTXPT D.1B.2: diffuseContribution is the diffuse-lobe part of the returned estimate, F_diffuse(y) V(y) W with the
// same selected sample and reservoir weight (signal extraction only).
// ReSTIR DI estimator update (default since 2026-12-01; ENGINE_RTXDI_SPLIT=0 off): the direct pass split into dispatches of
// this source, so each compiles only its own code and runs at the occupancy its own register count allows.
//   0  fused (ENGINE_RTXDI_SPLIT=0, and frames before the stage pipelines are ready): initial sampling and shading in one
//      dispatch;
//   1  initial sampling: the pixel's initial reservoir into the DI reservoir buffer;
//   3  shading: stage 1's reservoir, visibility, the environment sample and the outputs, exactly as the fused pass shades.
// The stages draw the same random numbers through the same RTXDI calls in the same order, so they reproduce the fused
// pass's result (apart from the final ray, which stage 3 always traces instead of reusing the initial-visibility ray).
#ifndef PATH_TRACE_RTXDI_STAGE
#define PATH_TRACE_RTXDI_STAGE 0
#endif

// The DI reservoir buffer's only array (RtxdiResources::ReservoirArrayCount): stage 1's initial reservoirs.
static const uint PATH_TRACE_RTXDI_INITIAL_RESERVOIR_ARRAY = 0u;

// The light sample a stored reservoir selected, rebuilt at the surface it was formed on (light index and uv).
void RtxdiBridgeReservoirSample(RTXDI_DIReservoir reservoir, RAB_Surface surface, out RAB_LightSample sample)
{
    sample = RAB_EmptyLightSample();

    if(RTXDI_IsValidDIReservoir(reservoir))
    {
        sample = RAB_SamplePolymorphicLight(RAB_LoadLightInfo(RTXDI_GetDIReservoirLightIndex(reservoir), false), surface,
            RTXDI_GetDIReservoirSampleUV(reservoir));
    }
}

float3 PathTraceRtxdiDirectLighting(PathTraceSurface surface, float3 position, inout PathTraceRandom random,
    inout uint rayCount, out float3 diffuseContribution)
{
    diffuseContribution = float3(0.0f, 0.0f, 0.0f);
    PathTraceNextFloat2(random);
    PathTraceNextFloat4(random);

    RAB_Surface bridgeSurface;
    bridgeSurface.position = position;
    bridgeSurface.surface = surface;
    bridgeSurface.valid = true;
    bridgeSurface.linearDepth = dot(rtxdiCameraForward, position - cameraPosition);

    // WNP.2: with initial visibility, an occluded initial sample is discarded (W = 0, M kept). Its shaded value would have
    // been zero anyway (F V W with V = 0), so the estimate is unchanged.
    RAB_LightSample selectedSample;
    g_rtxdiInitialSamplingRays = 0u;
    g_rtxdiInitialRayKnown = false;
#if PATH_TRACE_RTXDI_STAGE == 3
    // Split stage 3: the pixel's initial reservoir.
    RTXDI_DIReservoir reservoir = RTXDI_LoadDIReservoir(rtxdiReservoirBuffer, g_rtxdiPixel,
        PATH_TRACE_RTXDI_INITIAL_RESERVOIR_ARRAY);
    RtxdiBridgeReservoirSample(reservoir, bridgeSurface, selectedSample);
#else
    // Mesh light candidates are ranked by their cheap value (g_meshLightCandidate); the reservoir's sample (light and uv)
    // is evaluated again in full below, and in split stage 3 by RtxdiBridgeReservoirSample.
    g_meshLightCandidate = true;
    RTXDI_DIReservoir reservoir = RtxdiBridgeSampleInitialReservoir(bridgeSurface, g_rtxdiPixel, g_rtxdiSampleSeed,
        RtxdiBridgeInitialSamplingParameters(rtxdiLocalLightSamples, rtxdiInfiniteLightSamples, rtxdiInitialVisibility,
            rtxdiEnvironmentSamples, rtxdiBrdfSamples), rtxdiLightBuffer, selectedSample);
    rayCount += g_rtxdiInitialSamplingRays;
#endif

#if PATH_TRACE_RTXDI_STAGE == 1
    // Split stage 1: the initial reservoir only.
    g_meshLightCandidate = false;
    RTXDI_StoreDIReservoir(reservoir, rtxdiReservoirBuffer, g_rtxdiPixel, PATH_TRACE_RTXDI_INITIAL_RESERVOIR_ARRAY);
    return float3(0.0f, 0.0f, 0.0f);
#else

#if PATH_TRACE_RTXDI_STAGE != 3
    // Initial sampling ranks with the cheap mesh light values; the selected sample is shaded in full.
    g_meshLightCandidate = false;

    if(selectedSample.sample.valid && selectedSample.sample.misDensity > 0.0f)
    {
        RtxdiBridgeReservoirSample(reservoir, bridgeSurface, selectedSample);
    }
#endif

    float3 contribution = float3(0.0f, 0.0f, 0.0f);
    bool visible = false;
    bool finalRayReused = false;

    if(RTXDI_IsValidDIReservoir(reservoir))
    {
        float weight = RTXDI_GetDIReservoirInvPdf(reservoir);
        float3 unshadowedDiffuse;
        float3 unshadowed = RtxdiBridgeSampleContributionLobes(selectedSample, bridgeSurface, unshadowedDiffuse);

        if(weight > 0.0f && isfinite(weight) && any(unshadowed > 0.0f))
        {
            // PT.2A: the initial-visibility ray of this dispatch left the same surface (position and geometric normal) through
            // the same TLAS. When the final sample's direction and distance are bit-identical, the final ray is that ray, so
            // its result is reused; anything else (a different light point) is traced.
            bool sameRay = rtxdiReuseInitialVisibility != 0u && g_rtxdiInitialRayKnown &&
                all(asuint(selectedSample.sample.direction) == asuint(g_rtxdiInitialRayDirection)) &&
                asuint(selectedSample.sample.distance) == asuint(g_rtxdiInitialRayDistance);

            if(sameRay)
            {
                visible = g_rtxdiInitialRayVisible;
                finalRayReused = true;
            }
            else
            {
                visible = PathTraceSurfaceVisible(position, surface, selectedSample.sample.direction,
                    selectedSample.sample.distance, rayCount);
            }

#if defined(PATH_TRACE_TRANSMISSION)
            // P-03: the tint of the ray that decided visibility (the remembered initial ray's, or the final ray's).
            const float3 shadowTint = finalRayReused ? g_rtxdiInitialRayTint : g_pathTraceShadowTint;
            contribution = visible ? unshadowed * weight * shadowTint : float3(0.0f, 0.0f, 0.0f);
            diffuseContribution = visible ? unshadowedDiffuse * weight * shadowTint : float3(0.0f, 0.0f, 0.0f);
#else
            contribution = visible ? unshadowed * weight : float3(0.0f, 0.0f, 0.0f);
            diffuseContribution = visible ? unshadowedDiffuse * weight : float3(0.0f, 0.0f, 0.0f);
#endif
        }
    }

#if RTXDI_ENVIRONMENT_STRATEGY == RTXDI_ENVIRONMENT_STRATEGY_SEPARATE_MIS
    // PT.2B Approach B: the HDRI is no RTXDI light. One HDRI light sample, power-heuristic weighted against the BSDF
    // continuation, which the indirect pass adds when it escapes (PathTraceMissEnvironmentRadiance): the reference path
    // tracer's estimator of the HDRI at this vertex. Its randoms are an independent per-pixel, per-sample RTXDI sequence.
    PathTraceEnvironment environment = PathTraceFrameEnvironment();

    if(PathTraceEnvironmentSamplingEnabled(environment))
    {
        RTXDI_RandomSamplerState environmentRng = RTXDI_InitRandomSampler(g_rtxdiPixel, g_rtxdiSampleSeed,
            PATH_TRACE_RTXDI_ENVIRONMENT_RANDOM_SEED);
        float4 environmentRandom;
        environmentRandom.x = RTXDI_GetNextRandom(environmentRng);
        environmentRandom.y = RTXDI_GetNextRandom(environmentRng);
        environmentRandom.z = RTXDI_GetNextRandom(environmentRng);
        environmentRandom.w = RTXDI_GetNextRandom(environmentRng);
        float3 environmentDiffuse;
        contribution += PathTraceShadeLightSampleLobes(surface, position,
            PathTraceSampleEnvironment(environment, environmentSampler, environmentRandom), rayCount, environmentDiffuse);
        diffuseContribution += environmentDiffuse;
    }
#endif

    return contribution;
#endif
}
#endif

// RTXPT.2 raster primary: this pixel's first vertex, decoded once per pixel before the sample loop (it is the
// same for every sample; only the random numbers differ). state: 1 surface, 0 background, -1 unusable sample.

#if defined(PATH_TRACE_RESTIR_PT_LIBRARY) && defined(PATH_TRACE_SURFACE_DETAIL_RELIEF)
// POM B2: a parallax occlusion mapping pixel's point on its relief, which lies below the mesh that is in the
// acceleration structure, so no traced ray sees the relief around it. Rays leaving the raster primary consult it first
// (RestirPtPrimaryReliefBlocks). Zero (a zero height scale) where the pixel has no relief to check.
struct PathTracePrimaryRelief
{
    SurfaceDetailHeightField field;
    float2 uv;
    // At or below 0, the mesh surface, along the geometric normal.
    float height;
    // The pixel's size in UV, for the height mip.
    float uvFootprint;
    // The UV crossed per unit of height gained for a sideways travel W: (dot(axisU, W), dot(axisV, W)).
    float3 axisU;
    float3 axisV;
};

// Loads the relief of a decoded pixel (RestirPtInitialBody.hlsli) from the triangle the identity target names for this
// frame.
PathTracePrimaryRelief RestirPtLoadPrimaryRelief(uint2 pixel, int state, float3 geometricNormal);
// RTPERF diagnostic (ENGINE_RTPERF_DIAG bits 0-1, RestirPtInitialBody.hlsli): whether a secondary hit runs the parallax
// march (PathTraceClosestHitBody.hlsli). Always true while the switch is unset.
bool RestirPtRtperfSecondaryMarch();
#endif

struct PathTraceRasterFirstVertex
{
    int state;
    float3 position;
    PathTraceSurface surface;
    float3 backgroundDirection;
#if defined(PATH_TRACE_RESTIR_PT_LIBRARY) && defined(PATH_TRACE_SURFACE_DETAIL_RELIEF)
    PathTracePrimaryRelief relief;
#endif
};

// RTXPT.2 raster primary: the first vertex from this pixel's G-buffer sample, without a camera ray.
// Returns 1 for a surface, 0 for a background pixel (backgroundDirection is then the pixel-centre camera
// direction, as a camera ray that misses would see), and -1 for a sample that cannot form a surface (it
// contributes nothing, as a failed PathTraceBuildSurface does for an RT hit).
int PathTraceLoadRasterPrimaryVertex(uint2 pixel, out float3 position, out PathTraceSurface surface,
    out float3 backgroundDirection)
{
    position = float3(0.0f, 0.0f, 0.0f);
    surface = (PathTraceSurface)0;
    backgroundDirection = float3(0.0f, 0.0f, 1.0f);

    Texture2D<float> depthTexture = ResourceDescriptorHeap[gBufferDepthIndex];
    Texture2D<float4> materialTexture = ResourceDescriptorHeap[gBufferMaterialIndex];
    Texture2D<float4> surfaceTexture = ResourceDescriptorHeap[gBufferSurfaceIndex];
    Texture2D<float4> geometricNormalTexture = ResourceDescriptorHeap[gBufferGeometricNormalIndex];
    PathTraceGBufferSample gBuffer = PathTraceLoadGBuffer(pixel, depthTexture, materialTexture, surfaceTexture,
        geometricNormalTexture);

    if(!SceneDepthIsSurface(gBuffer.depth))
    {
        float3 origin;
        float maximumDistance;
        PathTraceCameraRay(pixel, float2(0.5f, 0.5f), origin, backgroundDirection, maximumDistance);
        return 0;
    }

    PathTracePrimaryCamera camera;
    camera.inverseCameraRelativeViewProjection = inverseCameraRelativeViewProjection;
    camera.cameraPosition = cameraPosition;
    camera.resolution = resolution;

    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    PathTracePrimaryVertex vertex;

    if(!PathTraceReconstructPrimaryVertex(pixel, gBuffer, camera, materials, materialTableIndex,
        materialAverageTableIndex, materialTableCosineMapping, vertex))
    {
        return -1;
    }

    position = vertex.position;
    surface = vertex.surface;
    return 1;
}

PathTraceRasterFirstVertex PathTraceDecodeRasterFirstVertex(uint2 pixel)
{
    PathTraceRasterFirstVertex firstVertex;
    firstVertex.state = PathTraceLoadRasterPrimaryVertex(pixel, firstVertex.position, firstVertex.surface,
        firstVertex.backgroundDirection);
#if defined(PATH_TRACE_RESTIR_PT_LIBRARY) && defined(PATH_TRACE_SURFACE_DETAIL_RELIEF)
    firstVertex.relief = RestirPtLoadPrimaryRelief(pixel, firstVertex.state, firstVertex.surface.geometricNormal);
#endif
#if PTS_DIAG == 15
    // Default-path diagnostics (timing only): every kernel decodes x1 in full, then sees an unusable sample (-1) and does
    // nothing else. The impossible test keeps the decode live.
    firstVertex.state = asuint(dot(firstVertex.position, firstVertex.surface.normal) + firstVertex.surface.baseColor.x +
        firstVertex.surface.material.roughness + firstVertex.surface.specularProbability) == 0x7FC0DEADu ? firstVertex.state : -1;
#endif
    return firstVertex;
}


// RTXPT D.1B.2 signal extraction for the raster primaries. A sample's radiance splits exactly into the parts its
// vertex-0 BSDF lobes carry: vertex-0 direct light is evaluated per lobe with the full estimator's MIS weights and
// densities, and everything after vertex 0 is scaled by the diffuse share f_diffuse / f of the vertex-0 BSDF
// sample (carried as a diffuse throughput), never classified by the sampled lobe. The specular part is the rest.
static const float PATH_TRACE_EXTRACTION_NO_SPECULAR = -1.0f;
static const float PATH_TRACE_EXTRACTION_SPECULAR_PENDING = -2.0f;
static const float PATH_TRACE_EXTRACTION_NO_DIFFUSE = -1.0f;
static const float PATH_TRACE_EXTRACTION_DIFFUSE_PENDING = -2.0f;
// NRD.4A: the diffuse output's alpha is REBLUR's normalized hit distance (NRD.hlsli REBLUR_FrontEnd_GetNormHitDist),
// with the nrd::ReblurHitDistanceParameters defaults A and B; a REBLUR instance consuming it must be given them. For the
// diffuse lobe (roughness 1) the normalization distance is A + B |viewZ| (_NRD_GetSpecMagicCurve(1) = 1, so C drops out).
static const float PATH_TRACE_EXTRACTION_HIT_DISTANCE_A = 3.0f;
static const float PATH_TRACE_EXTRACTION_HIT_DISTANCE_B = 0.1f;
// NRD_EPS: a taken lobe never normalizes to 0, which means "no data".
static const float PATH_TRACE_EXTRACTION_MINIMUM_NORMALIZED_DISTANCE = 1.0e-6f;
#ifdef PATH_TRACE_RAW_DIFFUSE_HIT_DISTANCE_LIBRARY
// NRD.RELAX.2: rawDiffuseHitDistanceIndex when no raw diffuse hit distance is requested.
static const uint PATH_TRACE_NO_RAW_DIFFUSE_HIT_DISTANCE = 0xFFFFFFFFu;
#endif

struct PathTraceExtraction
{
    // The diffuse part of the sample's radiance.
    float3 diffuse;
    // The diffuse part of the path throughput: f_diffuse / f of the vertex-0 BSDF sample times the throughput,
    // carried beside it with the same BSDF weights and roulette.
    float3 diffuseThroughput;
    // Primary specular hit distance: the length of the vertex-0 continuation ray when the specular strategy was
    // selected there (delta mirrors included), PATH_TRACE_HALF_MAXIMUM when that ray missed, and negative when the
    // sample made no specular continuation.
    float hitDistance;
    // NRD.3 primary diffuse hit distance: the same for the diffuse (cosine) strategy. Negative when the sample made no
    // diffuse continuation.
    float diffuseHitDistance;
};

// NRD.4A: REBLUR's diffuse normalization distance at a raster-primary vertex 0. View Z is the distance along the camera's
// forward axis (the RTXDI bridge's linear depth), the axis taken from the camera-relative inverse view-projection.
float PathTraceExtractionDiffuseNormalization(float3 position)
{
    float4 nearPoint = mul(inverseCameraRelativeViewProjection, float4(0.0f, 0.0f, SCENE_DEPTH_NEAR, 1.0f));
    float4 farPoint = mul(inverseCameraRelativeViewProjection, float4(0.0f, 0.0f, SCENE_DEPTH_FAR, 1.0f));
    float3 forward = normalize(farPoint.xyz / farPoint.w - nearPoint.xyz / nearPoint.w);
    float viewZ = abs(dot(forward, position - cameraPosition));
    return PATH_TRACE_EXTRACTION_HIT_DISTANCE_A + viewZ * PATH_TRACE_EXTRACTION_HIT_DISTANCE_B;
}

// NRD.4A: one sample's normalized distance; a missed continuation counts as 1, as in NRD's reference integration.
float PathTraceExtractionNormalizedHitDistance(float hitDistance, float normalization)
{
    if(hitDistance >= PATH_TRACE_HALF_MAXIMUM)
    {
        return 1.0f;
    }

    return max(saturate(hitDistance / normalization), PATH_TRACE_EXTRACTION_MINIMUM_NORMALIZED_DISTANCE);
}

PathTraceExtraction PathTraceEmptyExtraction()
{
    PathTraceExtraction extraction;
    extraction.diffuse = float3(0.0f, 0.0f, 0.0f);
    extraction.diffuseThroughput = float3(0.0f, 0.0f, 0.0f);
    extraction.hitDistance = PATH_TRACE_EXTRACTION_NO_SPECULAR;
    extraction.diffuseHitDistance = PATH_TRACE_EXTRACTION_NO_DIFFUSE;
    return extraction;
}

// The path loop shared by every primary constructor. The raster primary takes vertex 0 from its decoded
// G-buffer sample where the camera primaries trace and build their first hit; everything after it (sampling,
// BSDF, MIS, bounces, roulette) is the same code. extract is a literal at every call site; without it the
// extraction state is never read, and the loop is the production loop.

// NVIDIA SHARC v1.8.3 (the SharcNv/ libraries only, PathTraceSharcNv.hlsli): its update and render hooks. In every other
// library PATH_TRACE_SHARC_NV expands to nothing, the loop's depth is maxPathDepth and every vertex is shaded.
#if defined(PATH_TRACE_SHARC_NV_TRAINING)
#include "PathTraceSharcNv.hlsli"
#define PATH_TRACE_SHARC_NV(statement) statement
#define PATH_TRACE_LOOP_MAX_DEPTH PATH_TRACE_SHARC_NV_MAX_DEPTH
#else
#define PATH_TRACE_SHARC_NV(statement)
#define PATH_TRACE_LOOP_MAX_DEPTH maxPathDepth
#define PATH_TRACE_SHARC_NV_SHADES(vertex) true
#define PATH_TRACE_SHARC_NV_CLAMPS true
#endif

#if defined(PATH_TRACE_TRANSMISSION)
// -----------------------------------------------------------------------------
// P-03 (build/transparency/P03_DESIGN.md §3.2-3.3): opted-in glass (GPU_MATERIAL_OPACITY_PATH_TRACED) as a dielectric
// interface (phase 4: rough above PATH_TRACE_GLASS_SMOOTH_ROUGHNESS). A hit on it is not a path vertex: the event picks reflection or transmission by exact Fresnel and the path
// continues from the interface, up to PATH_TRACE_GLASS_EVENT_LIMIT interfaces. Coverage below 1 passes straight through,
// and transmission_weight below 1 leaves the rest to the opaque base (shaded as a vertex).
// -----------------------------------------------------------------------------
static const uint PATH_TRACE_GLASS_NONE = 0u;     // Not glass, or the opaque base was chosen: shade the hit as a vertex.
static const uint PATH_TRACE_GLASS_CONTINUE = 1u; // The ray was replaced by the event's continuation.
static const uint PATH_TRACE_GLASS_STOP = 2u;     // The interface limit was reached.
static const uint PATH_TRACE_GLASS_EVENT_LIMIT = 12u;

// P-03 phase 4b: path-traced glass's specular_roughness times its ARM or roughness texture at uv (as the G-buffer resolves it).
float PathTraceGlassRoughness(GPUMaterial material, float2 uv, float logFootprint)
{
    float roughness = material.roughness;

    if(material.armTextureIndex != 0xFFFFFFFFu && material.preferARM != 0u)
    {
        Texture2D<float4> armTexture = ResourceDescriptorHeap[NonUniformResourceIndex(material.armTextureIndex)];
        roughness *= RayConeSample(armTexture, materialSampler, uv, logFootprint).g;
    }
    else if(material.roughnessTextureIndex != 0xFFFFFFFFu)
    {
        Texture2D<float4> roughnessTexture = ResourceDescriptorHeap[NonUniformResourceIndex(material.roughnessTextureIndex)];
        roughness *= RayConeSample(roughnessTexture, materialSampler, uv, logFootprint).r;
    }

    return saturate(roughness);
}

// P-03 phase 4: a GGX visible normal for a ray arriving along `incident` at a surface whose normal `normal` faces it, alpha
// the GGX roughness (Heitz 2018; the spherical-cap form of Dupuy and Benyoub 2023). Rough glass reflects and refracts about
// it, weighted by Smith G1 of the outgoing direction (the VNDF estimator's weight, Fresnel picking the event).
float3 PathTraceGlassMicrofacetNormal(float3 normal, float3 incident, float alpha, float2 random)
{
    float3 tangent;
    float3 bitangent;
    PathTraceBuildFrame(normal, tangent, bitangent);
    const float3 view = -incident;
    const float3 local = float3(dot(view, tangent), dot(view, bitangent), max(dot(view, normal), 1.0e-6f));
    const float3 stretched = normalize(float3(alpha * local.xy, local.z));
    const float phi = 6.28318530718f * random.x;
    const float z = (1.0f - random.y) * (1.0f + stretched.z) - stretched.z;
    const float sinTheta = sqrt(saturate(1.0f - z * z));
    const float3 halfway = float3(sinTheta * cos(phi), sinTheta * sin(phi), z) + stretched;
    const float3 micro = normalize(float3(alpha * halfway.xy, max(halfway.z, 1.0e-6f)));
    return normalize(micro.x * tangent + micro.y * bitangent + micro.z * normal);
}

uint PathTraceGlassEvent(PathTracePayload payload, inout RayDesc ray, inout float3 throughput, inout PathTraceRandom random,
    inout uint glassEvents, out bool reflected)
{
    reflected = false;
    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    uint materialCount;
    uint materialStride;
    materials.GetDimensions(materialCount, materialStride);

    if(payload.materialIndex >= materialCount)
    {
        return PATH_TRACE_GLASS_NONE;
    }

    const uint flags = materials[payload.materialIndex].opacityFlags;

    if((flags & (GPU_MATERIAL_OPACITY_PATH_TRACED | GPU_MATERIAL_OPACITY_FORWARD)) !=
        (GPU_MATERIAL_OPACITY_PATH_TRACED | GPU_MATERIAL_OPACITY_FORWARD))
    {
        return PATH_TRACE_GLASS_NONE;
    }

    const GPUMaterial material = materials[payload.materialIndex];
    const bool thin = (flags & GPU_MATERIAL_OPACITY_THIN_WALLED) != 0u;
    // The geometric normal is oriented like the interpolated normals (outward), so the side tells entering from leaving.
    const bool entering = dot(payload.geometricNormal, ray.Direction) < 0.0f;
    const float3 faceNormal = entering ? payload.geometricNormal : -payload.geometricNormal; // Towards the arriving ray.
    const float3 position = ray.Origin + ray.Direction * payload.hitDistance;
    const float3 tint = saturate(material.transmissionColor);
    const bool volumetric = !thin && material.transmissionDepth > 0.0f;

    // Beer-Lambert over the segment just travelled inside thick glass (transmission_color after transmission_depth cm).
    if(volumetric && !entering)
    {
        const float3 extinction = -log(max(tint, 1.0e-4f)) / (material.transmissionDepth * 0.01f);
        throughput *= exp(-extinction * payload.hitDistance);
    }

    if(glassEvents >= PATH_TRACE_GLASS_EVENT_LIMIT)
    {
        return PATH_TRACE_GLASS_STOP;
    }

    // Decal phase P1: decals aimed at the glass take away transmission (their paint is the opaque base's) and reflection.
    float decalTransmission;
    float decalSpecularWeight;
    PathTraceGlassDecalFactors(position, ray.Direction, payload.geometricNormal, -1.0f, material, decalTransmission,
        decalSpecularWeight);

    // Coverage (geometry_opacity): the uncovered share passes straight on, untouched.
    const float coverage = saturate(material.geometryOpacity);
    float selection = PathTraceNextFloat(random);
    float3 direction;
    float3 originNormal;

    if(selection >= coverage)
    {
        direction = ray.Direction;
        originNormal = -faceNormal;
    }
    else
    {
        // OpenPBR's dielectric base: transmission_weight of it transmits (metals none); the rest is the opaque base.
        selection /= max(coverage, 1.0e-6f);
        const float transmissionWeight = saturate(material.transmissionWeight) * (1.0f - saturate(material.metallic)) *
            decalTransmission;

        if(selection >= transmissionWeight)
        {
            return PATH_TRACE_GLASS_NONE;
        }

        float3 normal = payload.shadingNormal;
        normal = dot(normal, faceNormal) < 0.0f ? -normal : normal;
        // P-03 phase 4: rough glass's interface normal is a GGX visible normal (two more random numbers); smooth glass keeps
        // the shading normal.
        const float roughness = PathTraceGlassRoughness(material, payload.uv, RayConeHitLogFootprint(payload.rayConeHit));
        const bool rough = roughness >= PATH_TRACE_GLASS_SMOOTH_ROUGHNESS;
        const float alpha = roughness * roughness;
        const float3 macroNormal = normal;

        if(rough)
        {
            const float2 microRandom = float2(PathTraceNextFloat(random), PathTraceNextFloat(random));
            normal = PathTraceGlassMicrofacetNormal(macroNormal, ray.Direction, alpha, microRandom);
        }

        const float ior = max(material.ior, 1.0001f);
        // Exact Fresnel for eta = n_transmitted / n_incident (1 under total internal reflection). Thin-walled glass sums the
        // slab's two faces: R = 2F / (1 + F), T = (1 - F) / (1 + F).
        const float cosine = saturate(dot(-ray.Direction, normal));
        const float fresnel = OpenPBRDielectricFresnel(cosine, thin || entering ? ior : 1.0f / ior);
        const float reflectance = (thin ? 2.0f * fresnel / (1.0f + fresnel) : fresnel) * decalSpecularWeight;

        if(PathTraceNextFloat(random) < reflectance)
        {
            // The probability is the reflectance, so the weight is the specular tint.
            reflected = true;
            direction = reflect(ray.Direction, normal);

            if(rough)
            {
                // Smith G1 of the outgoing direction; a reflection below the surface ends the path.
                throughput *= dot(direction, faceNormal) > 0.0f ? PathTraceSmithG1(alpha, saturate(dot(direction, macroNormal))) :
                    0.0f;
            }

            direction = dot(direction, faceNormal) > 0.0f ? direction : reflect(ray.Direction, faceNormal);
            originNormal = faceNormal;
            throughput *= MaterialSpecularTintAtHit(materials, payload.materialIndex, materialSampler, payload.uv,
                RayConeHitLogFootprint(payload.rayConeHit));
        }
        else
        {
            direction = ray.Direction;

            if(!thin)
            {
                // HLSL refract takes n_incident / n_transmitted. A normal-mapped normal can disagree with the face: refract
                // about the face then.
                const float ratio = entering ? 1.0f / ior : ior;
                direction = refract(ray.Direction, normal, ratio);

                if(dot(direction, direction) < 1.0e-6f || dot(direction, faceNormal) >= 0.0f)
                {
                    direction = refract(ray.Direction, faceNormal, ratio);
                }

                direction = dot(direction, direction) < 1.0e-6f ? ray.Direction : normalize(direction);
            }

            if(rough)
            {
                if(thin)
                {
                    // Thin-walled: the microfacet's reflection mirrored through the face (both faces equally rough).
                    const float3 mirrored = reflect(ray.Direction, normal);
                    direction = mirrored - 2.0f * dot(mirrored, faceNormal) * faceNormal;
                }

                // Smith G1 of the outgoing direction; a transmission that leaves on the arriving side ends the path.
                throughput *= dot(direction, faceNormal) < 0.0f ? PathTraceSmithG1(alpha, saturate(-dot(direction, macroNormal))) :
                    0.0f;
            }

            originNormal = -faceNormal;

            // A surface tint: thin glass at each pass, thick glass without depth on the way in.
            if(thin || (!volumetric && entering))
            {
                throughput *= tint;
            }
        }
    }

    ++glassEvents;
    ray.Origin = PathTraceOffsetRayOrigin(position, originNormal);
    ray.Direction = direction;
    ray.TMin = 0.0f;
    ray.TMax = PATH_TRACE_DISTANT_LIGHT_DISTANCE;
    return PATH_TRACE_GLASS_CONTINUE;
}
#endif

float3 PathTraceTracePath(RayDesc ray, uint primary, PathTraceRasterFirstVertex rasterFirstVertex,
    inout PathTraceRandom random, inout uint rayCount, bool extract, inout PathTraceExtraction extraction)
{
    float3 radiance = float3(0.0f, 0.0f, 0.0f);
    float3 throughput = float3(1.0f, 1.0f, 1.0f);
    bool previousDelta = true;
    float previousPdf = 0.0f;
    // Emissive mesh lights: whether the previous vertex's light sampling ran (and so took the mesh lights), which gives an
    // emissive hit of its continuation its MIS weight (PathTraceMeshLightHitWeight).
    bool previousLightSampled = false;
    PATH_TRACE_SHARC_NV(PathTraceSharcNvPath sharcNvPath = PathTraceSharcNvBegin(rasterFirstVertex));
#if defined(PATH_TRACE_TRANSMISSION)
    uint glassEvents = 0u;
#endif
#define PATH_TRACE_EXTRACTION_VERTEX 0u
    // Memory phase D (RayCone.hlsli): raster-primary paths (SHARC training, the compute kernels) carry a ray cone: the cone of
    // the ray being traced, the cone at the current vertex and its triangle's curvature. The camera primaries (the Reference)
    // keep none, so their hits read level 0 (and DXR closest-hit shaders never see these statics anyway).
    const bool conePath = primary == PATH_TRACE_PRIMARY_RASTER || primary == PATH_TRACE_PRIMARY_RASTER_SPLIT_INDIRECT;
    RayCone traceCone = RayConeNone();
    RayCone vertexCone = RayConeNone();
    float vertexCurvature = 0.0f;

    // vertex counts surface interactions. The ray traced after the last allowed vertex is still
    // traced so distant lights reached by BSDF sampling pair with that vertex's light samples.
    for(uint vertex = 0u; vertex <= PATH_TRACE_LOOP_MAX_DEPTH; ++vertex)
    {
        float3 position;
        PathTraceSurface surface;

        if(primary == PATH_TRACE_PRIMARY_RASTER || primary == PATH_TRACE_PRIMARY_RASTER_SPLIT_INDIRECT)
        {
            // RTXPT.2 R3-F: every lane executes this one TraceRay call at every vertex. Lanes of a warp run
            // different samples at different vertices; a call skipped by some of them (the G-buffer vertex)
            // serialized the warp and cost up to 3.7x at 8 spp (R3-P). At vertex 0 the ray includes no instance
            // (mask 0) over an empty interval, so nothing is traversed and no intersection is counted; the
            // vertex is the decoded G-buffer sample.
            bool gBufferVertex = vertex == 0u;
            PathTracePayload payload;
            payload.hitDistance = -1.0f;
            payload.geometricNormal = float3(0.0f, 0.0f, 1.0f);
            payload.shadingNormal = float3(0.0f, 0.0f, 1.0f);
            payload.uv = float2(0.0f, 0.0f);
            payload.materialIndex = 0u;
            payload.rayConeHit = RAY_CONE_HIT_LEVEL_ZERO;
            g_pathTraceHitCone = traceCone;
#if !defined(PATH_TRACE_SHARC_NV_TRAINING)
            g_visibilityCone = traceCone;
#endif
#ifdef PATH_TRACE_SER
            // SER S5A: the same single call site, as a HitObject. The empty vertex-0 ray keeps mask 0 and is never
            // reordered (it misses without traversal, exactly as before); continuation rays reorder.
            PathTraceTraceRadianceReordered(ray, gBufferVertex ? 0x00 : SCENE_RAY_MASK, !gBufferVertex, payload);
#elif defined(PATH_TRACE_DIRECT_COMPUTE)
            // R-48: SHARC training's compute kernel (SharcNv/...Compute.hlsl) traces the same ray inline. Mask 0 over the
            // empty vertex-0 interval commits nothing, exactly like the TraceRay miss.
            PathTraceTraceRadianceInline(ray, gBufferVertex ? 0x00 : SCENE_RAY_MASK, payload);
#else
            TraceRay(scene, RAY_FLAG_NONE, gBufferVertex ? 0x00 : SCENE_RAY_MASK, 0, HIT_GROUP_GEOMETRY_STRIDE, PATH_TRACE_MISS_RADIANCE, ray, payload);
#endif

            if(gBufferVertex)
            {
                if(rasterFirstVertex.state == 0)
                {
                    float3 background = PathTraceMissRadiance(ray.Origin, rasterFirstVertex.backgroundDirection, previousDelta,
                        previousPdf, true);
                    radiance += throughput * background;
                    break;
                }

                if(rasterFirstVertex.state < 0 || vertex == PATH_TRACE_LOOP_MAX_DEPTH)
                {
                    break;
                }

                position = rasterFirstVertex.position;
                surface = rasterFirstVertex.surface;
                vertexCone = PathTraceRasterPrimaryCone(position);
                vertexCurvature = 0.0f;
            }
            else
            {
                // The camera primaries' hit handling, unchanged.
                ++rayCount;

                // Area lights (AL2): a visible panel in front of the hit ends the path with its light (clamped and extracted as
                // the hit's own emission below).
                {
                    float3 areaEmission;

                    if(PathTraceAreaLightAlongRay(ray, payload.hitDistance, false, previousDelta ? 0.0f : previousPdf,
                        previousLightSampled, areaEmission))
                    {
                        if(PathTraceIndirectClampActive(vertex - 1u) && PATH_TRACE_SHARC_NV_CLAMPS)
                        {
                            areaEmission *= PathTraceIndirectClampScale(throughput * areaEmission);
                        }

                        radiance += throughput * areaEmission;
                        PATH_TRACE_SHARC_NV(PathTraceSharcNvEmission(sharcNvPath, areaEmission));

                        if(extract)
                        {
                            extraction.diffuse += extraction.diffuseThroughput * areaEmission;
                        }

                        break;
                    }
                }

                if(extract && vertex == PATH_TRACE_EXTRACTION_VERTEX + 1u &&
                    extraction.hitDistance == PATH_TRACE_EXTRACTION_SPECULAR_PENDING)
                {
                    extraction.hitDistance = payload.hitDistance < 0.0f ? PATH_TRACE_HALF_MAXIMUM : payload.hitDistance;
                }

                if(extract && vertex == PATH_TRACE_EXTRACTION_VERTEX + 1u &&
                    extraction.diffuseHitDistance == PATH_TRACE_EXTRACTION_DIFFUSE_PENDING)
                {
                    extraction.diffuseHitDistance = payload.hitDistance < 0.0f ? PATH_TRACE_HALF_MAXIMUM :
                        payload.hitDistance;
                }

                if(payload.hitDistance < 0.0f)
                {
                    // RTXPT.3 Gate 1: after a ReSTIR DI vertex 0, RTXDI alone estimated the sun and HDRI through
                    // the non-delta lobes, so a non-delta continuation that misses adds nothing. A delta-lobe
                    // continuation keeps its full radiance, as no light sample can produce it. The indirect pass's
                    // vertex 0 is that RTXDI estimate, made by the direct pass.
                    bool directFromRtxdi = primary == PATH_TRACE_PRIMARY_RASTER_SPLIT_INDIRECT && vertex == 1u &&
                        !previousDelta;

                    if(!directFromRtxdi)
                    {
                        float3 missRadiance = PathTraceMissRadiance(ray.Origin, ray.Direction, previousDelta, previousPdf,
                            vertex == 0u);

                        // The miss of the ray leaving vertex - 1 (vertex 0's own BSDF-sampled light stays unclamped).
                        if(PathTraceIndirectClampActive(vertex - 1u) && PATH_TRACE_SHARC_NV_CLAMPS)
                        {
                            missRadiance *= PathTraceIndirectClampScale(throughput * missRadiance);
                        }

                        radiance += throughput * missRadiance;
                        PATH_TRACE_SHARC_NV(PathTraceSharcNvMiss(sharcNvPath, missRadiance));

                        if(extract)
                        {
                            extraction.diffuse += extraction.diffuseThroughput * missRadiance;
                        }
                    }
#if RTXDI_ENVIRONMENT_STRATEGY == RTXDI_ENVIRONMENT_STRATEGY_SEPARATE_MIS
                    else
                    {
                        // PT.2B Approach B: RTXDI estimated only the sun and the table lights through the non-delta lobes; the
                        // HDRI's BSDF-sampled share is this escaped continuation, power-heuristic weighted against the direct
                        // pass's HDRI light sample. It is the RTXDI vertex's direct light, so it is never clamped.
                        float3 missRadiance = PathTraceMissEnvironmentRadiance(ray.Direction, previousPdf);
                        radiance += throughput * missRadiance;
                        PATH_TRACE_SHARC_NV(PathTraceSharcNvMiss(sharcNvPath, missRadiance));

                        if(extract)
                        {
                            extraction.diffuse += extraction.diffuseThroughput * missRadiance;
                        }
                    }
#endif

                    break;
                }

                // Forward transparency F0: the hit's own emission, added like a miss's radiance (clamped as the ray
                // leaving vertex - 1 is, extracted with the diffuse signal). SHARC training propagates it to the stored
                // vertices only: a cached vertex's outgoing radiance excludes its own emission, which every reader adds
                // at the hit itself.
                {
                    float3 emission = PathTraceHitEmission(payload);

                    if(any(emission > 0.0f))
                    {
                        emission *= PathTraceMeshLightHitWeight(payload, ray.Direction, previousDelta ? 0.0f : previousPdf,
                            previousLightSampled);

                        if(PathTraceIndirectClampActive(vertex - 1u) && PATH_TRACE_SHARC_NV_CLAMPS)
                        {
                            emission *= PathTraceIndirectClampScale(throughput * emission);
                        }

                        radiance += throughput * emission;
                        PATH_TRACE_SHARC_NV(PathTraceSharcNvEmission(sharcNvPath, emission));

                        if(extract)
                        {
                            extraction.diffuse += extraction.diffuseThroughput * emission;
                        }
                    }
                }

                if(vertex == PATH_TRACE_LOOP_MAX_DEPTH)
                {
                    // p5-emissive-lights: the last hit's emissive decals, as the hit's own emission (above).
                    const float3 lastPosition = ray.Origin + ray.Direction * payload.hitDistance;
                    float3 decalEmission = PathTraceDecalEmissionAt(payload, ray.Direction, PathTraceDecalsWithLightWeight(
                        PathTraceDecalsAt(lastPosition, conePath && RayConeValid(traceCone) ?
                        RayConeWidthAt(traceCone, payload.hitDistance) : -1.0f, PathTraceDecalTier(primary)),
                        previousDelta ? 0.0f : previousPdf, previousLightSampled, payload.hitDistance)) * sceneEmissionScale;

                    if(any(decalEmission > 0.0f))
                    {
                        if(PathTraceIndirectClampActive(vertex - 1u) && PATH_TRACE_SHARC_NV_CLAMPS)
                        {
                            decalEmission *= PathTraceIndirectClampScale(throughput * decalEmission);
                        }

                        radiance += throughput * decalEmission;
                        PATH_TRACE_SHARC_NV(PathTraceSharcNvEmission(sharcNvPath, decalEmission));

                        if(extract)
                        {
                            extraction.diffuse += extraction.diffuseThroughput * decalEmission;
                        }
                    }

                    break;
                }

#if defined(PATH_TRACE_TRANSMISSION)
                // P-03: glass on a raster-primary path. Counted as a vertex here (vertex 0 is the G-buffer's); the hybrid's
                // bounce kernel has its own (RestirPtPrimaryTransmission).
                {
                    bool glassReflected;
                    const float3 throughputBefore = throughput;
                    const uint glassEvent = PathTraceGlassEvent(payload, ray, throughput, random, glassEvents, glassReflected);

                    if(glassEvent == PATH_TRACE_GLASS_STOP)
                    {
                        break;
                    }

                    if(glassEvent == PATH_TRACE_GLASS_CONTINUE)
                    {
                        previousDelta = previousDelta || glassReflected;
                        // The interface's continuation keeps the cone, from its width there.
                        traceCone.width = RayConeWidthAt(traceCone, payload.hitDistance);

                        if(extract)
                        {
                            extraction.diffuseThroughput *= throughput / max(throughputBefore, 1.0e-20f);
                        }

                        if(!all(isfinite(throughput)) || !any(throughput > 0.0f))
                        {
                            break;
                        }

                        continue;
                    }
                }
#endif

                {
                    position = ray.Origin + ray.Direction * payload.hitDistance;
                    vertexCone.width = RayConeWidthAt(traceCone, payload.hitDistance);
                    vertexCone.spread = traceCone.spread;
                    vertexCurvature = RayConeHitCurvature(payload.rayConeHit);

                    float3 decalEmission;

                    if(!PathTraceBuildSurfaceWithDecalEmission(payload, ray.Direction, PathTraceDecalsWithLightWeight(
                        PathTraceDecalsAt(position, conePath && RayConeValid(vertexCone) ? vertexCone.width : -1.0f,
                        PathTraceDecalTier(primary)), previousDelta ? 0.0f : previousPdf, previousLightSampled,
                        payload.hitDistance), surface, decalEmission))
                    {
                        break;
                    }

                    // p5-emissive-lights: the hit's emissive decals, added as its own emission is (above).
                    if(any(decalEmission > 0.0f))
                    {
                        decalEmission *= sceneEmissionScale;

                        if(PathTraceIndirectClampActive(vertex - 1u) && PATH_TRACE_SHARC_NV_CLAMPS)
                        {
                            decalEmission *= PathTraceIndirectClampScale(throughput * decalEmission);
                        }

                        radiance += throughput * decalEmission;
                        PATH_TRACE_SHARC_NV(PathTraceSharcNvEmission(sharcNvPath, decalEmission));

                        if(extract)
                        {
                            extraction.diffuse += extraction.diffuseThroughput * decalEmission;
                        }
                    }
                }
            }
        }
        else
        {
            PathTracePayload payload;
            payload.hitDistance = -1.0f;
            payload.geometricNormal = float3(0.0f, 0.0f, 1.0f);
            payload.shadingNormal = float3(0.0f, 0.0f, 1.0f);
            payload.uv = float2(0.0f, 0.0f);
            payload.materialIndex = 0u;
#ifdef PATH_TRACE_SER
            // SER S3A: of the camera primaries, Reference only (Pixel Centre keeps TraceRay). Its camera ray
            // (vertex 0) is already coherent in launch order, so only the continuation rays reorder; every vertex
            // still uses this one call site, as all lanes reach it.
            if(primary == PATH_TRACE_PRIMARY_CAMERA)
            {
                PathTraceTraceRadianceReordered(ray, SCENE_RAY_MASK, vertex > 0u, payload);
            }
            else
            {
                TraceRay(scene, RAY_FLAG_NONE, SCENE_RAY_MASK, 0, HIT_GROUP_GEOMETRY_STRIDE, PATH_TRACE_MISS_RADIANCE, ray, payload);
            }
#elif defined(PATH_TRACE_DIRECT_COMPUTE)
            // R-48: a compute build (SHARC training) has no TraceRay; training itself only runs the raster primary above.
            PathTraceCountReferenceRay(vertex == 0u ? 0u : 1u);
            PathTraceTraceRadianceInline(ray, SCENE_RAY_MASK, payload);
#else
            PathTraceCountReferenceRay(vertex == 0u ? 0u : 1u);
            TraceRay(scene, RAY_FLAG_NONE, SCENE_RAY_MASK, 0, HIT_GROUP_GEOMETRY_STRIDE, PATH_TRACE_MISS_RADIANCE, ray, payload);
#endif
            ++rayCount;

            // Area lights (AL2): a visible panel in front of the hit ends the path with its light; the camera ray sees it
            // unwindowed and unclamped.
            {
                float3 areaEmission;

                if(PathTraceAreaLightAlongRay(ray, payload.hitDistance, vertex == 0u, previousDelta ? 0.0f : previousPdf,
                    previousLightSampled, areaEmission))
                {
                    if(vertex >= 1u && PathTraceIndirectClampActive(vertex - 1u))
                    {
                        areaEmission *= PathTraceIndirectClampScale(throughput * areaEmission);
                    }

                    radiance += throughput * areaEmission;
                    break;
                }
            }

            if(payload.hitDistance < 0.0f)
            {
                float3 missRadiance = PathTraceMissRadiance(ray.Origin, ray.Direction, previousDelta, previousPdf, vertex == 0u);

                // Camera-ray misses (vertex 0) and vertex 0's BSDF-sampled light stay unclamped.
                if(vertex >= 1u && PathTraceIndirectClampActive(vertex - 1u))
                {
                    missRadiance *= PathTraceIndirectClampScale(throughput * missRadiance);
                }

                radiance += throughput * missRadiance;
                break;
            }

            // Forward transparency F0: the hit's own emission (the camera ray's unclamped, like its miss).
            {
                float3 emission = PathTraceHitEmission(payload);

                if(any(emission > 0.0f))
                {
                    emission *= PathTraceMeshLightHitWeight(payload, ray.Direction, previousDelta ? 0.0f : previousPdf,
                        previousLightSampled);

                    if(vertex >= 1u && PathTraceIndirectClampActive(vertex - 1u))
                    {
                        emission *= PathTraceIndirectClampScale(throughput * emission);
                    }

                    radiance += throughput * emission;
                }
            }

#if defined(PATH_TRACE_TRANSMISSION)
            // P-03: a glass interface is not a path vertex (P03_DESIGN.md §3.3). Refraction keeps the last vertex's MIS state
            // (its light samples pass the glass); reflection is a delta event.
            {
                bool glassReflected;
                const uint glassEvent = PathTraceGlassEvent(payload, ray, throughput, random, glassEvents, glassReflected);

                if(glassEvent == PATH_TRACE_GLASS_STOP)
                {
                    break;
                }

                if(glassEvent == PATH_TRACE_GLASS_CONTINUE)
                {
                    previousDelta = previousDelta || glassReflected;

                    if(!all(isfinite(throughput)) || !any(throughput > 0.0f))
                    {
                        break;
                    }

                    --vertex; // Wraps at the camera vertex; the loop's increment restores it.
                    continue;
                }
            }
#endif

            position = ray.Origin + ray.Direction * payload.hitDistance;
            const float decalConeWidth = conePath && RayConeValid(traceCone) ?
                RayConeWidthAt(traceCone, payload.hitDistance) : -1.0f;

            if(vertex == maxPathDepth)
            {
                // p5-emissive-lights: the last hit's emissive decals, as the hit's own emission (above).
                float3 decalEmission = PathTraceDecalEmissionAt(payload, ray.Direction, PathTraceDecalsWithLightWeight(
                    PathTraceDecalsAt(position, decalConeWidth, PathTraceDecalTier(primary)), previousDelta ? 0.0f :
                    previousPdf, previousLightSampled, payload.hitDistance)) * sceneEmissionScale;

                if(any(decalEmission > 0.0f))
                {
                    if(vertex >= 1u && PathTraceIndirectClampActive(vertex - 1u))
                    {
                        decalEmission *= PathTraceIndirectClampScale(throughput * decalEmission);
                    }

                    radiance += throughput * decalEmission;
                }

                break;
            }

            float3 decalEmission;

            if(!PathTraceBuildSurfaceWithDecalEmission(payload, ray.Direction, PathTraceDecalsWithLightWeight(
                PathTraceDecalsAt(position, decalConeWidth, PathTraceDecalTier(primary)), previousDelta ? 0.0f : previousPdf,
                previousLightSampled, payload.hitDistance), surface, decalEmission))
            {
                break;
            }

            // Decal phase P2: emissive decals at the hit (nits at the emission scale), weighted and clamped as the hit's own
            // emission is (p5-emissive-lights).
            if(any(decalEmission > 0.0f))
            {
                decalEmission *= sceneEmissionScale;

                if(vertex >= 1u && PathTraceIndirectClampActive(vertex - 1u))
                {
                    decalEmission *= PathTraceIndirectClampScale(throughput * decalEmission);
                }

                radiance += throughput * decalEmission;
            }
        }

        bool hasNonDeltaLobe = !surface.deltaSpecular || surface.deltaProbability < 1.0f;
        // Memory phase D: this vertex's shadow rays and light samples read textures with its cone. Not in SHARC training:
        // its rays run every alpha test (no OMM 2-state there), and the candidates' footprint (three position loads each)
        // measured +0.15-0.26 ms on the foliage scenes; training's alpha tests and light samples stay at level 0.
#if !defined(PATH_TRACE_SHARC_NV_TRAINING)
        g_visibilityCone = vertexCone;
#endif
        // Read by the next vertex's emissive hit (the split pass's vertex 0 is RTXDI's, which samples mesh lights too).
        previousLightSampled = hasNonDeltaLobe && PATH_TRACE_SHARC_NV_SHADES(vertex);

        if(hasNonDeltaLobe && PATH_TRACE_SHARC_NV_SHADES(vertex))
        {
            float3 direct;
            float3 directDiffuse = float3(0.0f, 0.0f, 0.0f);

            if(primary == PATH_TRACE_PRIMARY_RASTER_SPLIT_INDIRECT && vertex == 0u)
            {
                direct = PathTraceSplitDirectLighting(random);

                if(extract)
                {
                    directDiffuse = PathTraceSplitDirectDiffuse();
                }
            }
            else
            {
#ifdef PATH_TRACE_SHARC_NV_TRAINING
#ifdef PATH_TRACE_SAMPLED_NEE
                g_pathTraceNeeVertex = vertex;
#endif
                direct = PathTraceSharcNvTrainingDirectLighting(surface, position, random, rayCount, directDiffuse);
#ifdef PATH_TRACE_SAMPLED_NEE
                g_pathTraceNeeVertex = 0u;
#endif
#else
#ifdef PATH_TRACE_SAMPLED_NEE
                g_pathTraceNeeVertex = vertex;
#endif
                direct = PathTraceDirectLightingLobes(surface, position, random, rayCount, directDiffuse);
#ifdef PATH_TRACE_SAMPLED_NEE
                g_pathTraceNeeVertex = 0u;
#endif
#endif
            }

            // Indirect next-event estimation (vertex >= 1): one contribution, scaled with its diffuse share.
#ifdef PATH_TRACE_SAMPLED_NEE
            const bool clampNee = PathTraceIndirectClampActive(vertex) && PATH_TRACE_SHARC_NV_CLAMPS &&
                (sceneLightPadding.y & PATH_TRACE_SAMPLED_NEE_NO_NEE_CLAMP) == 0u;

            if(clampNee)
#else
            if(PathTraceIndirectClampActive(vertex) && PATH_TRACE_SHARC_NV_CLAMPS)
#endif
            {
                direct *= PathTraceIndirectClampScale(throughput * direct);
            }

#ifdef PATH_TRACE_SAMPLED_NEE
            // M4.2B: the sampled finite-light estimate kept apart by the exempt or separate clamp policy.
            {
                float3 sampledFinite = g_pathTraceSampledFinite;
                float3 sampledFiniteDiffuse = g_pathTraceSampledFiniteDiffuse;
                g_pathTraceSampledFinite = float3(0.0f, 0.0f, 0.0f);
                g_pathTraceSampledFiniteDiffuse = float3(0.0f, 0.0f, 0.0f);

                if(clampNee && PathTraceSampledNeeClampPolicy() == PATH_TRACE_SAMPLED_NEE_CLAMP_SEPARATE)
                {
                    const float sampledScale = PathTraceIndirectClampScale(throughput * sampledFinite);
                    sampledFinite *= sampledScale;
                    sampledFiniteDiffuse *= sampledScale;
                }

                direct += sampledFinite;
                directDiffuse += sampledFiniteDiffuse;
            }
#endif

            radiance += throughput * direct;
#ifdef PATH_TRACE_SHARC_NV_TRAINING
            if(!PathTraceSharcNvDeposit(sharcNvPath, vertex, position, surface, direct, random))
            {
                break;
            }
#endif

            // Vertex 0's direct light is split per lobe; later vertices' is carried by the diffuse throughput.
            if(extract)
            {
                extraction.diffuse += vertex == PATH_TRACE_EXTRACTION_VERTEX ? throughput * directDiffuse :
                    extraction.diffuseThroughput * direct;
            }
        }

        float3 diffuseShare;
        bool specularStrategy;
        PathTraceBSDFSample bsdfSample = PathTraceSampleBSDFLobes(surface, PathTraceNextFloat3(random), diffuseShare,
            specularStrategy);

        if(!bsdfSample.valid)
        {
            break;
        }

        if(extract)
        {
            if(vertex == PATH_TRACE_EXTRACTION_VERTEX)
            {
                // The throughput before vertex 0's sample is 1.
                extraction.diffuseThroughput = diffuseShare * bsdfSample.weight;
                extraction.hitDistance = specularStrategy ? PATH_TRACE_EXTRACTION_SPECULAR_PENDING :
                    PATH_TRACE_EXTRACTION_NO_SPECULAR;
                extraction.diffuseHitDistance = specularStrategy ? PATH_TRACE_EXTRACTION_NO_DIFFUSE :
                    PATH_TRACE_EXTRACTION_DIFFUSE_PENDING;
            }
            else
            {
                extraction.diffuseThroughput *= bsdfSample.weight;
            }
        }

        throughput *= bsdfSample.weight;
        PATH_TRACE_SHARC_NV(PathTraceSharcNvSegment(sharcNvPath, vertex, bsdfSample, specularStrategy, surface));
        previousDelta = bsdfSample.delta;
        previousPdf = bsdfSample.pdf;

        // Russian roulette before continuing to a vertex at or beyond the configured depth. NVIDIA SHARC's update pass has
        // none: a deposit's importance to the paths that later read the voxel is not this path's throughput.
        float survivalRandom = PathTraceNextFloat(random);

#ifdef PATH_TRACE_SHARC_NV_TRAINING
        if(false)
#else
        if(vertex + 1u >= russianRouletteDepth)
#endif
        {
            float survival = min(max(throughput.r, max(throughput.g, throughput.b)), 0.95f);

            if(!(survival > 0.0f) || survivalRandom >= survival)
            {
                break;
            }

            throughput /= survival;

            if(extract)
            {
                extraction.diffuseThroughput /= survival;
            }
        }

        if(!all(isfinite(throughput)) || !any(throughput > 0.0f))
        {
            break;
        }

        ray.Origin = PathTraceSurfaceRayOrigin(position, surface, bsdfSample.direction);
        ray.Direction = bsdfSample.direction;
        ray.TMin = 0.0f;
        ray.TMax = PATH_TRACE_DISTANT_LIGHT_DISTANCE;

        if(conePath)
        {
            traceCone = RayConeScatter(vertexCone, 0.0f, vertexCurvature, PathTraceConeAlpha(surface,
                !specularStrategy && !bsdfSample.delta, bsdfSample.delta));
        }
    }

#undef PATH_TRACE_EXTRACTION_VERTEX
#undef PATH_TRACE_LOOP_MAX_DEPTH
    return radiance;
}

// The reference mode's primary constructor: a jittered camera ray traced by the loop itself.
float3 PathTraceRadiance(uint2 pixel, inout PathTraceRandom random, inout uint rayCount)
{
    RayDesc ray;
    float maximumDistance;
    PathTraceCameraRay(pixel, PathTraceNextFloat2(random), ray.Origin, ray.Direction, maximumDistance);
    ray.TMin = 0.0f;
    ray.TMax = maximumDistance;

    PathTraceExtraction unusedExtraction = PathTraceEmptyExtraction();
    return PathTraceTracePath(ray, PATH_TRACE_PRIMARY_CAMERA, (PathTraceRasterFirstVertex)0, random, rayCount, false,
        unusedExtraction);
}

// RTXPT.2 R3 diagnostic primary: an unjittered camera ray through the pixel centre, the RT counterpart of
// the raster G-buffer sample. The jitter numbers are still drawn, so its random stream (and that of the
// raster primary below) stays aligned with the reference mode's.
float3 PathTracePixelCenterRadiance(uint2 pixel, inout PathTraceRandom random, inout uint rayCount)
{
    PathTraceNextFloat2(random);

    RayDesc ray;
    float maximumDistance;
    PathTraceCameraRay(pixel, float2(0.5f, 0.5f), ray.Origin, ray.Direction, maximumDistance);
    ray.TMin = 0.0f;
    ray.TMax = maximumDistance;

    PathTraceExtraction unusedExtraction = PathTraceEmptyExtraction();
    return PathTraceTracePath(ray, PATH_TRACE_PRIMARY_PIXEL_CENTER, (PathTraceRasterFirstVertex)0, random, rayCount,
        false, unusedExtraction);
}

// RTXPT.2 R3 raster primary: no camera ray; vertex 0 is the pixel's decoded G-buffer sample. The vertex-0
// TraceRay of the loop uses this well-formed, empty ray (and instance mask 0).
float3 PathTraceRasterPrimaryRadiance(PathTraceRasterFirstVertex rasterFirstVertex, inout PathTraceRandom random,
    inout uint rayCount, bool extract, inout PathTraceExtraction extraction)
{
    PathTraceNextFloat2(random);

    RayDesc emptyRay;
    emptyRay.Origin = float3(0.0f, 0.0f, 0.0f);
    emptyRay.Direction = float3(0.0f, 0.0f, 1.0f);
    emptyRay.TMin = 0.0f;
    emptyRay.TMax = 0.0f;
    return PathTraceTracePath(emptyRay, PATH_TRACE_PRIMARY_RASTER, rasterFirstVertex, random, rayCount, extract,
        extraction);
}

// RTXPT.3 ReSTIR DI indirect pass: the raster primary above, with vertex-0 direct light read from the direct pass.
float3 PathTraceRasterSplitIndirectRadiance(PathTraceRasterFirstVertex rasterFirstVertex, inout PathTraceRandom random,
    inout uint rayCount, bool extract, inout PathTraceExtraction extraction)
{
    PathTraceNextFloat2(random);

    RayDesc emptyRay;
    emptyRay.Origin = float3(0.0f, 0.0f, 0.0f);
    emptyRay.Direction = float3(0.0f, 0.0f, 1.0f);
    emptyRay.TMin = 0.0f;
    emptyRay.TMax = 0.0f;
    return PathTraceTracePath(emptyRay, PATH_TRACE_PRIMARY_RASTER_SPLIT_INDIRECT, rasterFirstVertex, random, rayCount,
        extract, extraction);
}

void PathTraceAddStatistic64(uint lowIndex, uint value)
{
    uint previous;
    InterlockedAdd(statisticsTexture[uint2(lowIndex, 0u)], value, previous);

    if(previous + value < previous)
    {
        InterlockedAdd(statisticsTexture[uint2(lowIndex + 1u, 0u)], 1u);
    }
}

float3 PathTracePrimaryRadiance(uint primary, uint2 pixel, PathTraceRasterFirstVertex rasterFirstVertex,
    inout PathTraceRandom random, inout uint rayCount, bool extract, inout PathTraceExtraction extraction)
{
    if(primary == PATH_TRACE_PRIMARY_RASTER_SPLIT_INDIRECT)
    {
        return PathTraceRasterSplitIndirectRadiance(rasterFirstVertex, random, rayCount, extract, extraction);
    }

    if(primary == PATH_TRACE_PRIMARY_RASTER)
    {
        return PathTraceRasterPrimaryRadiance(rasterFirstVertex, random, rayCount, extract, extraction);
    }

    if(primary == PATH_TRACE_PRIMARY_PIXEL_CENTER)
    {
        return PathTracePixelCenterRadiance(pixel, random, rayCount);
    }

    return PathTraceRadiance(pixel, random, rayCount);
}

// extract (a literal, as primary): RTXPT D.1B.2 signal extraction, raster primaries only. The accumulation is
// written exactly as without it; in addition the frame's own diffuse and specular means go to the extraction
// outputs (the specular mean being the frame mean minus the diffuse one), with the primary specular hit
// distance in the specular alpha and (NRD.4A) the primary diffuse hit distance in the diffuse alpha, normalized for
// REBLUR (PathTraceExtractionNormalizedHitDistance). Pixels without a vertex-0 surface write zero radiance and no hit
// distance.
// NRD.RELAX.2: when requested, the same samples' raw diffuse hit distances also go to rawDiffuseHitDistanceIndex, for
// RELAX: the mean of the diffuse-strategy samples' first continuation lengths (misses as PATH_TRACE_HALF_MAXIMUM), NRD's
// reference estimator before REBLUR normalization; -1 where no sample took the diffuse strategy or there is no surface.
// NRD.RELAX.2B: compiled only into the raw-distance libraries (PATH_TRACE_RAW_DIFFUSE_HIT_DISTANCE_LIBRARY). Every other
// library preprocesses to the pre-RELAX.2 function: the extra loop-carried sum alone changed the driver's rounding of the
// existing extraction arithmetic (NRDRelax2.md section 10).
void PathTraceRunRayGeneration(uint primary, bool extract)
{
    uint2 pixel = DispatchRaysIndex().xy;
    // Light radius plan: the points sampled on sphere lights, per pixel and frame.
    PathTraceSetLightSampleSeed(pixel, randomSeed);
    bool active = all(pixel < resolution);
    uint rayCount = 0u;
    uint rejectedSamples = 0u;
    uint completedSamples = 0u;

    if(active)
    {
        float3 sampleSum = float3(0.0f, 0.0f, 0.0f);
        float3 diffuseSum = float3(0.0f, 0.0f, 0.0f);
        // FOUNDATION.7: NRD_FrontEnd_SpecHitDistAveraging - the nearest specular hit of the frame's samples.
        float hitDistanceMinimum = PATH_TRACE_HALF_MAXIMUM;
        uint hitSamples = 0u;
        uint missSamples = 0u;
        float normalizedDiffuseHitDistanceSum = 0.0f;
#ifdef PATH_TRACE_RAW_DIFFUSE_HIT_DISTANCE_LIBRARY
        float rawDiffuseHitDistanceSum = 0.0f;
#endif
        uint diffuseHitDistanceSamples = 0u;

        // The raster primary's first vertex is decoded once for all of this pixel's samples.
        PathTraceRasterFirstVertex rasterFirstVertex = (PathTraceRasterFirstVertex)0;

        if(primary == PATH_TRACE_PRIMARY_RASTER || primary == PATH_TRACE_PRIMARY_RASTER_SPLIT_INDIRECT)
        {
            rasterFirstVertex = PathTraceDecodeRasterFirstVertex(pixel);
        }


        if(primary == PATH_TRACE_PRIMARY_RASTER_SPLIT_INDIRECT)
        {
            g_splitPixel = pixel;
        }

        float diffuseNormalization = 1.0f;

        if(extract && rasterFirstVertex.state > 0)
        {
            diffuseNormalization = PathTraceExtractionDiffuseNormalization(rasterFirstVertex.position);
        }

        for(uint sampleOffset = 0u; sampleOffset < samplesPerFrame; ++sampleOffset)
        {
            PathTraceRandom random = PathTraceCreateRandom(pixel, accumulatedSamples + sampleOffset);

            if(primary == PATH_TRACE_PRIMARY_RASTER_SPLIT_INDIRECT)
            {
                g_splitSampleOffset = sampleOffset;
            }

            PathTraceExtraction extraction = PathTraceEmptyExtraction();
            float3 sampleRadiance = PathTracePrimaryRadiance(primary, pixel, rasterFirstVertex, random, rayCount, extract,
                extraction);

            // A non-finite estimate is a defect, never silently averaged; it is counted and dropped.
            if(!all(isfinite(sampleRadiance)) || any(sampleRadiance < 0.0f))
            {
                sampleRadiance = float3(0.0f, 0.0f, 0.0f);
                extraction.diffuse = float3(0.0f, 0.0f, 0.0f);
                ++rejectedSamples;
            }

            sampleSum += sampleRadiance;
            ++completedSamples;

            if(extract)
            {
                diffuseSum += all(isfinite(extraction.diffuse)) ? extraction.diffuse : float3(0.0f, 0.0f, 0.0f);

                if(extraction.hitDistance == PATH_TRACE_HALF_MAXIMUM)
                {
                    ++missSamples;
                }
                else if(extraction.hitDistance >= 0.0f)
                {
                    hitDistanceMinimum = min(hitDistanceMinimum, extraction.hitDistance);
                    ++hitSamples;
                }

                if(extraction.diffuseHitDistance >= 0.0f)
                {
                    normalizedDiffuseHitDistanceSum += PathTraceExtractionNormalizedHitDistance(
                        extraction.diffuseHitDistance, diffuseNormalization);
#ifdef PATH_TRACE_RAW_DIFFUSE_HIT_DISTANCE_LIBRARY
                    rawDiffuseHitDistanceSum += extraction.diffuseHitDistance;
#endif
                    ++diffuseHitDistanceSamples;
                }
            }
        }

        float previousCount = float(accumulatedSamples);
        float totalCount = float(accumulatedSamples + samplesPerFrame);
        float3 mean = sampleSum / totalCount;

        if(accumulatedSamples > 0u)
        {
            mean += accumulationTexture[pixel].rgb * (previousCount / totalCount);
        }

        accumulationTexture[pixel] = float4(mean, 1.0f);
        outputTexture[pixel] = float4(min(mean, PATH_TRACE_HALF_MAXIMUM), 1.0f);

        if(extract)
        {
            float3 diffuseMean = float3(0.0f, 0.0f, 0.0f);
            float3 specularMean = float3(0.0f, 0.0f, 0.0f);
            float hitDistance = PATH_TRACE_EXTRACTION_NO_SPECULAR;
            float diffuseHitDistance = PATH_TRACE_EXTRACTION_NO_DIFFUSE;
#ifdef PATH_TRACE_RAW_DIFFUSE_HIT_DISTANCE_LIBRARY
            float rawDiffuseHitDistance = PATH_TRACE_EXTRACTION_NO_DIFFUSE;
#endif

            if(rasterFirstVertex.state > 0)
            {
                float frameSamples = float(samplesPerFrame);
                diffuseMean = diffuseSum / frameSamples;
                specularMean = (sampleSum - diffuseSum) / frameSamples;

                // NRD 4.17.3: the minimum over the samples whose specular continuation hit (misses normalize to 1, so
                // they never win while a hit exists); all-miss is "at infinity".
                if(hitSamples > 0u)
                {
                    hitDistance = hitDistanceMinimum;
                }
                else if(missSamples > 0u)
                {
                    hitDistance = PATH_TRACE_HALF_MAXIMUM;
                }

                // NRD.4A: NRD's reference estimator, the mean of the diffuse-strategy samples' normalized distances
                // (misses as 1); no such sample stays "none".
                if(diffuseHitDistanceSamples > 0u)
                {
                    diffuseHitDistance = normalizedDiffuseHitDistanceSum / float(diffuseHitDistanceSamples);
#ifdef PATH_TRACE_RAW_DIFFUSE_HIT_DISTANCE_LIBRARY
                    rawDiffuseHitDistance = rawDiffuseHitDistanceSum / float(diffuseHitDistanceSamples);
#endif
                }
            }

#ifdef PATH_TRACE_RAW_DIFFUSE_HIT_DISTANCE_LIBRARY
            if(rawDiffuseHitDistanceIndex != PATH_TRACE_NO_RAW_DIFFUSE_HIT_DISTANCE)
            {
                RWTexture2D<float> rawDiffuseHitDistanceOutput = ResourceDescriptorHeap[rawDiffuseHitDistanceIndex];
                rawDiffuseHitDistanceOutput[pixel] = min(rawDiffuseHitDistance, PATH_TRACE_HALF_MAXIMUM);
            }
#endif

            RWTexture2D<float4> diffuseOutput = ResourceDescriptorHeap[diffuseOutputIndex];
            RWTexture2D<float4> specularOutput = ResourceDescriptorHeap[specularOutputIndex];
            diffuseOutput[pixel] = float4(clamp(diffuseMean, -PATH_TRACE_HALF_MAXIMUM, PATH_TRACE_HALF_MAXIMUM),
                min(diffuseHitDistance, PATH_TRACE_HALF_MAXIMUM));
            specularOutput[pixel] = float4(clamp(specularMean, -PATH_TRACE_HALF_MAXIMUM, PATH_TRACE_HALF_MAXIMUM),
                min(hitDistance, PATH_TRACE_HALF_MAXIMUM));
        }

    }

    // One atomic per wave keeps instrumentation cheap relative to the traced work.
    uint waveRays = WaveActiveSum(rayCount);
    uint waveSamples = WaveActiveSum(completedSamples);
    uint waveRejected = WaveActiveSum(rejectedSamples);

    if(WaveIsFirstLane())
    {
        PathTraceAddStatistic64(0u, waveRays);
        PathTraceAddStatistic64(2u, waveSamples);

        if(waveRejected > 0u)
        {
            InterlockedAdd(statisticsTexture[uint2(4u, 0u)], waveRejected);
        }
    }
}

// The reference mode (RTXPT.1): jittered camera rays.
[shader("raygeneration")]
void PathTraceRayGeneration()
{
    g_referenceRayCounts = referenceRayCountIndex != 0xFFFFFFFFu;
    PathTraceRunRayGeneration(PATH_TRACE_PRIMARY_CAMERA, false);
}


#ifdef PATH_TRACE_RESTIR_DI_LIBRARY
// RTXPT.3 ReSTIR DI direct pass (DirectLighting/ only): the RTXDI work of vertex 0 for every sample of this
// dispatch, initial sampling, visibility and shading, with no path continuation. Each sample's estimate is stored for the
// indirect pass; samples whose path never reaches vertex-0 direct lighting store zero, and the indirect pass never reads
// them. Only rays are counted here; the indirect pass counts samples. extract (a literal) also stores each sample's
// diffuse-lobe part, at the same address in the splitDirectDiffuseIndex buffer (RTXPT D.1B.2).
#ifdef PATH_TRACE_DIRECT_COMPUTE
// RayQuery 2M E3: the compute direct pass's pixel, its dispatch thread (PathTraceReSTIRDIDirectCS).
static uint2 g_pathTraceDirectComputePixel = uint2(0u, 0u);
#endif

void PathTraceRunReSTIRDISplitDirect(bool extract)
{
    uint2 pixel = g_pathTraceDirectComputePixel;
    bool active = all(pixel < resolution);
    uint rayCount = 0u;

    if(active)
    {
        PathTraceRasterFirstVertex rasterFirstVertex = PathTraceDecodeRasterFirstVertex(pixel);

        // The conditions under which PathTraceTracePath calls PathTraceRtxdiDirectLighting at vertex 0: a G-buffer
        // surface, a path that continues past vertex 0, and a non-delta lobe.
        bool hasNonDeltaLobe = !rasterFirstVertex.surface.deltaSpecular ||
            rasterFirstVertex.surface.deltaProbability < 1.0f;
        bool directLighting = rasterFirstVertex.state > 0 && maxPathDepth > 0u && hasNonDeltaLobe;

        g_rtxdiPixel = pixel;
#if PATH_TRACE_RTXDI_STAGE != 1
        RWByteAddressBuffer directRadiance = ResourceDescriptorHeap[splitDirectRadianceIndex];
#endif

        for(uint sampleOffset = 0u; sampleOffset < samplesPerFrame; ++sampleOffset)
        {
            g_rtxdiSampleSeed = PathTraceHash((accumulatedSamples + sampleOffset) ^ PathTraceHash(randomSeed ^
                0x52545844u));
            float3 sampleDirect = float3(0.0f, 0.0f, 0.0f);
            float3 sampleDirectDiffuse = float3(0.0f, 0.0f, 0.0f);

            if(directLighting)
            {
                // RTXDI draws from its own sequence; the path randoms it discards are the indirect pass's.
                PathTraceRandom discardedRandom = (PathTraceRandom)0;
                sampleDirect = PathTraceRtxdiDirectLighting(rasterFirstVertex.surface, rasterFirstVertex.position,
                    discardedRandom, rayCount, sampleDirectDiffuse);
            }

            // Split stage 1 stores only the reservoir; stage 3 writes the radiance.
#if PATH_TRACE_RTXDI_STAGE != 1
            directRadiance.Store3(PathTraceSplitDirectRadianceAddress(pixel, sampleOffset), asuint(sampleDirect));

            if(extract)
            {
                RWByteAddressBuffer directDiffuse = ResourceDescriptorHeap[splitDirectDiffuseIndex];
                directDiffuse.Store3(PathTraceSplitDirectRadianceAddress(pixel, sampleOffset), asuint(sampleDirectDiffuse));
            }
#endif
        }

    }

    uint waveRays = WaveActiveSum(rayCount);

    if(WaveIsFirstLane())
    {
        PathTraceAddStatistic64(0u, waveRays);
    }
}



#if PATH_TRACE_RTXDI_STAGE == 7
// ReSTIR GI for the hybrid, step 1 (Documentation/Handoff/ReSTIR_GI_Hybrid_Design.md): the GI shading pass, after the
// ReSTIR PT kernel. The pixel's GI sample (x2, its radiance toward x1 and x1's broad-lobe density) is shaded at x1 with
// the broad lobe, as the kernel's lobe weight (value * dot(n, w) / density), after a visibility ray to x2; the result joins
// the accumulation, the output and, with extraction, the diffuse signal. No reuse yet: in expectation the image equals
// the kernel's own diffuse first bounce, which the kernel left out of its sum.
void PathTraceRunHybridGiShade(uint2 pixel, bool extract)
{
    if(!all(pixel < resolution) || hybridGiSampleIndex == 0xFFFFFFFFu)
    {
        return;
    }

    float3 secondary;
    float3 radiance;
    // The estimate's weight: 1 / density for the pixel's own sample (step 1), the reservoir's W after reuse (step 2).
    float sampleWeight;

    if(rtxdiGiReservoirIndex != 0xFFFFFFFFu)
    {
        const RTXDI_GIReservoir reservoir = RTXDI_LoadGIReservoir(rtxdiReservoirBuffer, pixel, PathTraceHybridGiFinalArray());

        if(!RTXDI_IsValidGIReservoir(reservoir) || !(reservoir.weightSum > 0.0f))
        {
            return;
        }

        secondary = reservoir.position;
        radiance = reservoir.radiance;
        sampleWeight = reservoir.weightSum;
    }
    else
    {
        RWByteAddressBuffer giSamples = ResourceDescriptorHeap[hybridGiSampleIndex];
        const uint3 meta = giSamples.Load3(PathTraceSplitDirectRadianceAddress(pixel, 3u));
        const float density = asfloat(meta.x);

        if(meta.y == 0u || !(density > 0.0f))
        {
            return;
        }

        secondary = asfloat(giSamples.Load3(PathTraceSplitDirectRadianceAddress(pixel, 0u)));
        radiance = asfloat(giSamples.Load3(PathTraceSplitDirectRadianceAddress(pixel, 2u)));
        sampleWeight = 1.0f / density;
    }

    const PathTraceRasterFirstVertex firstVertex = PathTraceDecodeRasterFirstVertex(pixel);

    if(firstVertex.state <= 0)
    {
        return;
    }

    // The direction from x1's ray origin, offset as the kernel's continuation was, so the reconstructed lobe weight matches
    // the one the kernel divided the stored radiance by (near contacts the raw position's direction differs noticeably).
    // P-13: a continuation through a translucent sheet left from its far side (PathTraceSurfaceRayOrigin), chosen by the
    // side x2 lies on.
    const PathTraceSurface surface = firstVertex.surface;
    const float3 origin = PathTraceSurfaceRayOrigin(firstVertex.position, surface, secondary - firstVertex.position);
    const float3 toSecondary = secondary - origin;
    const float distance = length(toSecondary);

    if(!(distance > 0.0f))
    {
        return;
    }

    const float3 direction = toSecondary / distance;

    if(!PathTraceDirectionOnSurface(surface, direction))
    {
        return;
    }

    uint rayCount = 0u;

    // Short of x2 by 1%: x2 lies on the first surface along this segment, so nothing nearer is x2 itself.
    if(!PathTraceSurfaceVisible(firstVertex.position, surface, direction, distance * 0.99f, rayCount))
    {
        return;
    }

    float3 diffuseValue;
    const float3 value = PathTraceEvaluateBroadLobe(surface, direction, diffuseValue);
    const float cosine = PathTraceSurfaceCosine(surface, direction);
    const float3 contribution = value * cosine * radiance * sampleWeight;
    const float3 diffuseContribution = diffuseValue * cosine * radiance * sampleWeight;

    if(!all(isfinite(contribution)) || any(contribution < 0.0f))
    {
        return;
    }

    const float totalCount = float(accumulatedSamples + samplesPerFrame);
    float4 accumulated = accumulationTexture[pixel];
    accumulated.rgb += contribution / totalCount;
    accumulationTexture[pixel] = accumulated;
    outputTexture[pixel] = float4(min(accumulated.rgb, PATH_TRACE_HALF_MAXIMUM), 1.0f);

    if(extract && all(isfinite(diffuseContribution)))
    {
        RWTexture2D<float4> diffuseOutput = ResourceDescriptorHeap[diffuseOutputIndex];
        float4 diffuseSignal = diffuseOutput[pixel];
        diffuseSignal.rgb = clamp(diffuseSignal.rgb + max(diffuseContribution, 0.0f) / float(samplesPerFrame),
            -PATH_TRACE_HALF_MAXIMUM, PATH_TRACE_HALF_MAXIMUM);
        diffuseOutput[pixel] = diffuseSignal;

        // The rest of the broad lobe (fuzz, multiple scatter) joins the specular signal, as the kernels split their own sums:
        // the denoised image is built from the two signals alone. Alpha (the specular hit distance) is kept.
        const float3 specularContribution = max(contribution - max(diffuseContribution, 0.0f), 0.0f);

        if(any(specularContribution > 0.0f))
        {
            RWTexture2D<float4> specularOutput = ResourceDescriptorHeap[specularOutputIndex];
            float4 specularSignal = specularOutput[pixel];
            specularSignal.rgb = clamp(specularSignal.rgb + specularContribution / float(samplesPerFrame),
                -PATH_TRACE_HALF_MAXIMUM, PATH_TRACE_HALF_MAXIMUM);
            specularOutput[pixel] = specularSignal;
        }
    }
}
#endif


#if PATH_TRACE_RTXDI_STAGE == 8
// The GI boiling filter's strength for a pixel whose surface is `distance` metres from the camera (2026-12-06): with
// rtxdiGiBoilingByDistance, the near strength up close (bright GI from nearby lit surfaces, such as a lit awning onto the
// wall below, survives) rising to the far strength beyond the end distance (the distant-tower noise fix keeps its 0.5);
// otherwise the fixed RTXDI_HYBRID_GI_BOILING. RTXDI's filter reads the strength per thread only (its group average is of
// the reservoir weights), so it may differ per pixel.
float PathTraceHybridGiBoilingStrength(bool valid, float3 position)
{
    if(rtxdiGiBoilingByDistance == 0u)
    {
        return RTXDI_HYBRID_GI_BOILING;
    }

    const float distance = valid ? length(position - cameraPosition) : rtxdiGiBoilingEnd;
    const float range = max(rtxdiGiBoilingEnd - rtxdiGiBoilingStart, 1.0e-3f);
    return lerp(rtxdiGiBoilingNear, rtxdiGiBoilingFar, saturate((distance - rtxdiGiBoilingStart) / range));
}

// GI step 2, temporal: the pixel's initial GI reservoir (its GI sample, or an empty one-sample reservoir when this frame's
// first bounce did not feed GI: the diffuse integrand's estimate stays unbiased with M counting that try) resampled with
// last frame's temporal output, then RTXDI's GI boiling filter over the 8 x 8 group, into this frame's temporal array.
void PathTraceRunHybridGiTemporal(uint2 pixel, uint2 localIndex)
{
    bool active = all(pixel < resolution) && rtxdiGiReservoirIndex != 0xFFFFFFFFu && hybridGiSampleIndex != 0xFFFFFFFFu;
    RTXDI_GIReservoir reservoir = RTXDI_EmptyGIReservoir();
    float boilingStrength = RTXDI_HYBRID_GI_BOILING;

    if(active)
    {
        const RAB_Surface surface = RtxdiBridgeLoadSurface(int2(pixel), false);
        active = surface.valid;
        boilingStrength = PathTraceHybridGiBoilingStrength(surface.valid, surface.position);

        if(active)
        {
            RWByteAddressBuffer giSamples = ResourceDescriptorHeap[hybridGiSampleIndex];
            const uint3 meta = giSamples.Load3(PathTraceSplitDirectRadianceAddress(pixel, 3u));
            const float density = asfloat(meta.x);

            if(meta.y != 0u && density > 0.0f)
            {
                reservoir = RTXDI_MakeGIReservoir(asfloat(giSamples.Load3(PathTraceSplitDirectRadianceAddress(pixel, 0u))),
                    asfloat(giSamples.Load3(PathTraceSplitDirectRadianceAddress(pixel, 1u))),
                    asfloat(giSamples.Load3(PathTraceSplitDirectRadianceAddress(pixel, 2u))), density);
            }
            else
            {
                reservoir.M = 1u;
            }

            if(rtxdiGiHistoryValid != 0u)
            {
                Texture2D<float4> motionTexture = ResourceDescriptorHeap[rtxdiMotionIndex];
                const float4 motion = motionTexture.Load(int3(pixel, 0));
                const float3 screenSpaceMotion = float3(-motion.xy * float2(resolution), motion.z);
                RTXDI_RandomSamplerState rng = RTXDI_InitRandomSampler(pixel, rtxdiRuntime.frameIndex,
                    RTXDI_GI_TEMPORAL_RESAMPLING_RANDOM_SEED);
                RTXDI_GITemporalResamplingParameters temporal = (RTXDI_GITemporalResamplingParameters)0;
                temporal.depthThreshold = 0.1f;
                temporal.normalThreshold = 0.6f;
                // GI fireflies (Josh, 2026-12-08): 1 (was 4; 8 before the 2026-12-05 distant-tower fix). A longer history keeps a
                // rare bright sample (a sunlit patch behind foliage) for several frames and RR shows it as detail: 1 removed about
                // 85% of DenseForest's fireflies; NeonCity's towers measured the same (build/gifirefly/RESULTS.md).
                temporal.maxHistoryLength = 1u;
                temporal.enableFallbackSampling = 1u;
                temporal.biasCorrectionMode = RTXDI_HYBRID_GI_BIAS_CORRECTION;
                temporal.maxReservoirAge = 30u;
                temporal.enablePermutationSampling = RTXDI_HYBRID_GI_PERMUTATION;
                temporal.uniformRandomNumber = rtxdiGiRandomNumber;
                reservoir = RTXDI_GITemporalResampling(pixel, surface, screenSpaceMotion,
                    1u - PathTraceHybridGiCurrentArray(), reservoir, rng, rtxdiRuntime, rtxdiReservoirBuffer, temporal);
            }
        }
    }

    RTXDI_GIBoilingFilter(localIndex, boilingStrength, reservoir);

    if(all(pixel < resolution) && rtxdiGiReservoirIndex != 0xFFFFFFFFu)
    {
        if(!active)
        {
            reservoir = RTXDI_EmptyGIReservoir();
        }

        RTXDI_StoreGIReservoir(reservoir, rtxdiReservoirBuffer, pixel, PathTraceHybridGiCurrentArray());
    }
}
#endif

#if PATH_TRACE_RTXDI_STAGE == 9
// GI step 2, spatial: this frame's temporal reservoirs resampled with their neighbours (basic bias correction, the SDK
// default) into array 2, which the GI shading pass reads.
void PathTraceRunHybridGiSpatial(uint2 pixel)
{
    if(!all(pixel < resolution) || rtxdiGiReservoirIndex == 0xFFFFFFFFu)
    {
        return;
    }

    const RTXDI_GIReservoir center = RTXDI_LoadGIReservoir(rtxdiReservoirBuffer, pixel, PathTraceHybridGiCurrentArray());
    const RAB_Surface surface = RtxdiBridgeLoadSurface(int2(pixel), false);
    RTXDI_GIReservoir reservoir = RTXDI_EmptyGIReservoir();

    if(surface.valid)
    {
        RTXDI_RandomSamplerState rng = RTXDI_InitRandomSampler(pixel, rtxdiRuntime.frameIndex,
            RTXDI_GI_SPATIAL_RESAMPLING_RANDOM_SEED);
        RTXDI_GISpatialResamplingParameters spatial = (RTXDI_GISpatialResamplingParameters)0;
        spatial.depthThreshold = 0.1f;
        spatial.normalThreshold = 0.6f;
        spatial.numSamples = RTXDI_HYBRID_GI_SPATIAL_SAMPLES;
        spatial.samplingRadius = RTXDI_HYBRID_GI_SPATIAL_RADIUS;
        spatial.biasCorrectionMode = RTXDI_HYBRID_GI_BIAS_CORRECTION;
        reservoir = RTXDI_GISpatialResampling(pixel, surface, PathTraceHybridGiCurrentArray(), center, rng, rtxdiRuntime,
            rtxdiReservoirBuffer, spatial);
    }

    RTXDI_StoreGIReservoir(reservoir, rtxdiReservoirBuffer, pixel, 2u);
}
#endif

#if PATH_TRACE_RTXDI_STAGE == 10
// Hybrid firefly clamp (designed 2026-12-01, Josh chose a local clamp; rebuilt 2026-12-03 after the original edit was lost
// uncommitted; off by default, Josh, 2026-12-03: it removed about 3.6% NeonCity / 3.9% bedroom light under RR;
// ENGINE_RESTIR_PT_HYBRID_FIREFLY=1 turns it on): extraction frames only, after the bounce kernel and the GI
// shading pass. A pixel's bounce light is this frame's extracted signals (diffuse + specular) minus the RTXDI direct
// estimate the kernel added to them. It is capped at (10 / strength - 9) = 5.29 x the average nonzero bounce luminance of
// its 8 x 8 group (plain ReSTIR PT's B1b firefly detection, RTXDI's boiling-filter rule, strength 0.7). The trimmed part
// leaves the diffuse and specular signals (by their share of the bounce light) and the accumulation; direct light is
// never touched. The hybrid has no reuse, so unlike B1b there is no fresher estimate to swap in: the clamp is the fix.
static const float PATH_TRACE_HYBRID_FIREFLY_STRENGTH = 0.7f;
static const uint PATH_TRACE_HYBRID_FIREFLY_GROUP = 8u;
groupshared float s_hybridFireflyLuminance[PATH_TRACE_HYBRID_FIREFLY_GROUP * PATH_TRACE_HYBRID_FIREFLY_GROUP];
groupshared float s_hybridFireflyAverage;

void PathTraceRunHybridFireflyClamp(uint2 pixel, uint2 localIndex)
{
    const uint lane = localIndex.y * PATH_TRACE_HYBRID_FIREFLY_GROUP + localIndex.x;
    bool active = all(pixel < resolution) && splitDirectRadianceIndex != 0xFFFFFFFFu &&
        splitDirectDiffuseIndex != 0xFFFFFFFFu;
    float3 bounceDiffuse = float3(0.0f, 0.0f, 0.0f);
    float3 bounceSpecular = float3(0.0f, 0.0f, 0.0f);
    float luminance = 0.0f;

    if(active)
    {
        const PathTraceRasterFirstVertex firstVertex = PathTraceDecodeRasterFirstVertex(pixel);
        active = firstVertex.state > 0;
#if defined(PATH_TRACE_TRANSMISSION)
        // P-03: what glass shows (the scene behind it, a delta path) is not bounce light: the trim would compare it with
        // its neighbours' indirect light and darken it. Glass pixels are neither trimmed nor part of the group average.
        active = active && !(PathTraceGlassTransmissionShare(firstVertex.surface.material) > 0.0f);
#endif
    }

    if(active)
    {
        RWTexture2D<float4> diffuseOutput = ResourceDescriptorHeap[diffuseOutputIndex];
        RWTexture2D<float4> specularOutput = ResourceDescriptorHeap[specularOutputIndex];
        RWByteAddressBuffer directRadiance = ResourceDescriptorHeap[splitDirectRadianceIndex];
        RWByteAddressBuffer directDiffuseBuffer = ResourceDescriptorHeap[splitDirectDiffuseIndex];
        float3 direct = float3(0.0f, 0.0f, 0.0f);
        float3 directDiffuse = float3(0.0f, 0.0f, 0.0f);

        // The direct light exactly as the kernel added it to its sums (RestirPtInitialBody.hlsli, "Hybrid: x1's direct light").
        for(uint sampleOffset = 0u; sampleOffset < samplesPerFrame; ++sampleOffset)
        {
            const uint address = PathTraceSplitDirectRadianceAddress(pixel, sampleOffset);
            const float3 sampleDirect = asfloat(directRadiance.Load3(address));

            if(all(isfinite(sampleDirect)) && all(sampleDirect >= 0.0f))
            {
                const float3 sampleDiffuse = asfloat(directDiffuseBuffer.Load3(address));
                direct += sampleDirect;
                directDiffuse += all(isfinite(sampleDiffuse)) ? min(max(sampleDiffuse, 0.0f), sampleDirect) :
                    float3(0.0f, 0.0f, 0.0f);
            }
        }

        const float frameSamples = float(max(samplesPerFrame, 1u));
        direct /= frameSamples;
        directDiffuse /= frameSamples;
        bounceDiffuse = max(diffuseOutput[pixel].rgb - directDiffuse, 0.0f);
        bounceSpecular = max(specularOutput[pixel].rgb - (direct - directDiffuse), 0.0f);
        luminance = PathTraceLuminance(bounceDiffuse + bounceSpecular);

        if(!isfinite(luminance) || !(luminance > 0.0f))
        {
            luminance = 0.0f;
        }
    }

    s_hybridFireflyLuminance[lane] = luminance;
    GroupMemoryBarrierWithGroupSync();

    if(lane == 0u)
    {
        float sum = 0.0f;
        float count = 0.0f;

        for(uint index = 0u; index < PATH_TRACE_HYBRID_FIREFLY_GROUP * PATH_TRACE_HYBRID_FIREFLY_GROUP; ++index)
        {
            sum += s_hybridFireflyLuminance[index];
            count += s_hybridFireflyLuminance[index] > 0.0f ? 1.0f : 0.0f;
        }

        s_hybridFireflyAverage = count > 0.0f ? sum / count : 0.0f;
    }

    GroupMemoryBarrierWithGroupSync();
    const float threshold = s_hybridFireflyAverage * (10.0f / PATH_TRACE_HYBRID_FIREFLY_STRENGTH - 9.0f);

    if(!active || !(threshold > 0.0f) || !(luminance > threshold))
    {
        return;
    }

    const float trim = 1.0f - threshold / luminance;
    const float3 trimmedDiffuse = bounceDiffuse * trim;
    const float3 trimmedSpecular = bounceSpecular * trim;

    RWTexture2D<float4> diffuseOutput = ResourceDescriptorHeap[diffuseOutputIndex];
    RWTexture2D<float4> specularOutput = ResourceDescriptorHeap[specularOutputIndex];
    float4 diffuseSignal = diffuseOutput[pixel];
    float4 specularSignal = specularOutput[pixel];
    diffuseSignal.rgb = max(diffuseSignal.rgb - trimmedDiffuse, 0.0f);
    specularSignal.rgb = max(specularSignal.rgb - trimmedSpecular, 0.0f);
    diffuseOutput[pixel] = diffuseSignal;
    specularOutput[pixel] = specularSignal;

    // The accumulation holds this frame's samples weighted samplesPerFrame / totalCount (the kernel's running mean).
    const float totalCount = float(accumulatedSamples + samplesPerFrame);
    float4 accumulated = accumulationTexture[pixel];
    accumulated.rgb = max(accumulated.rgb - (trimmedDiffuse + trimmedSpecular) * (float(samplesPerFrame) / totalCount),
        0.0f);
    accumulationTexture[pixel] = accumulated;
    outputTexture[pixel] = float4(min(accumulated.rgb, PATH_TRACE_HALF_MAXIMUM), 1.0f);
}
#endif


// The extraction wrappers (DirectLighting/*Extract.hlsl) define PATH_TRACE_RESTIR_DI_EXTRACTION_LIBRARY.
#if defined(PATH_TRACE_DIRECT_COMPUTE)
// RayQuery 2M E3: the production direct pass, compiled as a compute shader (DirectLighting/, cs_6_6) outside any DXR
// state object: a DXR direct pass's visibility depended on the library it was linked from (RayQuery 2C-2M). One thread
// per pixel in PATH_TRACE_DIRECT_COMPUTE_GROUP_SIZE squares (RayTracingPipelineDescription::computeThreadGroupSize).
static const uint PATH_TRACE_DIRECT_COMPUTE_GROUP_SIZE = 8u;

[numthreads(PATH_TRACE_DIRECT_COMPUTE_GROUP_SIZE, PATH_TRACE_DIRECT_COMPUTE_GROUP_SIZE, 1)]
void PathTraceReSTIRDIDirectCS(uint3 thread : SV_DispatchThreadID, uint3 groupThread : SV_GroupThreadID)
{
#if defined(PATH_TRACE_TRANSMISSION)
    // P-03: the direct pass's radiance retrace (the PSR chain) passes opted-in glass, as before P-03.
    g_pathTraceAdmitGlass = false;
#endif
    g_pathTraceDirectComputePixel = thread.xy;
#if PTS_DIAG == 1
    return;
#endif
#if PATH_TRACE_RTXDI_STAGE == 10
    PathTraceRunHybridFireflyClamp(g_pathTraceDirectComputePixel, groupThread.xy);
#elif PATH_TRACE_RTXDI_STAGE == 8
    PathTraceRunHybridGiTemporal(g_pathTraceDirectComputePixel, groupThread.xy);
#elif PATH_TRACE_RTXDI_STAGE == 9
    PathTraceRunHybridGiSpatial(g_pathTraceDirectComputePixel);
#elif PATH_TRACE_RTXDI_STAGE == 7
#if defined(PATH_TRACE_RESTIR_DI_EXTRACTION_LIBRARY)
    PathTraceRunHybridGiShade(g_pathTraceDirectComputePixel, true);
#else
    PathTraceRunHybridGiShade(g_pathTraceDirectComputePixel, false);
#endif
#elif defined(PATH_TRACE_RESTIR_DI_EXTRACTION_LIBRARY)
    PathTraceRunReSTIRDISplitDirect(true);
#else
    PathTraceRunReSTIRDISplitDirect(false);
#endif
}
#endif
#endif

#ifndef PATH_TRACE_RESTIR_DI_LIBRARY
#endif

// RTXPT.2 diagnostic: unjittered camera rays, for raster-primary agreement measurements.
[shader("raygeneration")]
void PathTracePixelCenterRayGeneration()
{
    PathTraceRunRayGeneration(PATH_TRACE_PRIMARY_PIXEL_CENTER, false);
}

[shader("miss")]
void PathTraceMiss(inout PathTracePayload payload)
{
    payload.hitDistance = -1.0f;
}

[shader("miss")]
void PathTraceVisibilityMiss(inout PathTraceVisibilityPayload payload)
{
    payload.visible = 1u;
}

float3 PathTraceLoadPosition(ByteAddressBuffer vertexBuffer, uint vertexIndex, uint vertexStride)
{
    // The BLAS reads R32G32B32 positions at vertex offset 0 (BottomLevelAccelerationStructure).
    return asfloat(vertexBuffer.Load3(vertexIndex * vertexStride));
}

float3 PathTraceLoadNormal(ByteAddressBuffer vertexBuffer, uint vertexIndex, RayTracingInstanceData instance)
{
    return DecodeVertexNormal(vertexBuffer.Load(vertexIndex * instance.vertexStride + instance.normalOffset));
}

float2 PathTraceLoadUV(ByteAddressBuffer vertexBuffer, uint vertexIndex, RayTracingInstanceData instance)
{
    return asfloat(vertexBuffer.Load2(vertexIndex * instance.vertexStride + instance.uvOffset));
}

float4 PathTraceLoadTangent(ByteAddressBuffer vertexBuffer, uint vertexIndex, RayTracingInstanceData instance)
{
    return DecodeVertexTangent(vertexBuffer.Load(vertexIndex * instance.vertexStride + instance.tangentOffset));
}

uint3 PathTraceTriangleIndices(RayTracingInstanceData instance, uint primitiveIndex)
{
    if(instance.indexed == 0u)
    {
        return uint3(primitiveIndex * 3u, primitiveIndex * 3u + 1u, primitiveIndex * 3u + 2u);
    }

    ByteAddressBuffer indexBuffer = ResourceDescriptorHeap[NonUniformResourceIndex(instance.indexBufferIndex)];
    return indexBuffer.Load3(primitiveIndex * 3u * 4u);
}

// Emissive mesh lights: the record layout of MeshLightBuffer (MeshLights.h). A 16-byte header, then 64 bytes per mesh light:
// the object-to-world rows (3 x float4, as the TLAS instance transform; read by the CDF pass only), then (instance =
// RayTracingInstanceData index = slot, byte offset of its area CDF, triangle count, byte offset of its triangle data). The
// CDF (RestirPtMeshLightCdf.hlsl, every frame the records change) is the inclusive running sum of the world-space areas of
// the instance's triangles that emit (zero elsewhere); its last entry is the total. The guide table follows it, then the
// triangles baked in world space (vertex 0, edge 1, edge 2, emission factor; 48 bytes each).
static const uint PATH_TRACE_MESH_LIGHT_HEADER_BYTES = 16u;
static const uint PATH_TRACE_MESH_LIGHT_RECORD_BYTES = 64u;
static const uint PATH_TRACE_MESH_LIGHT_GUIDE_ENTRIES = 64u; // MeshLightBuffer::GuideEntries
static const uint PATH_TRACE_MESH_LIGHT_TRIANGLE_BYTES = 48u;

// p5-emissive-lights: decal lights share the buffer (MeshLights.h). A decal light's record: (centre, emission r), (half the
// box's X extent, emission g), (half its Y extent, emission b), (PATH_TRACE_DECAL_LIGHT_MARKER, emission texture, signed half
// depth, color texture). The quad lies in the box's middle plane and emits on the side its decal projects from (the side of
// the receivers it lights), cross(X half, Y half) pointing there; a negative half depth says the Y half extent was negated to
// make it so. The emission factor is the material's emission x emission opacity x decal opacity (nits).
static const uint PATH_TRACE_DECAL_LIGHT_MARKER = 0xFFFFFFFFu;
// Cost pass: decal lights enter the table in groups (DecalLightGroup in DecalLights.h). A group's record: rows unused, then
// (PATH_TRACE_DECAL_LIGHT_GROUP_MARKER, member count, the members' byte offset, their power CDF's byte offset). Members are
// decal light records as above.
static const uint PATH_TRACE_DECAL_LIGHT_GROUP_MARKER = 0xFFFFFFFEu;
static const uint PATH_TRACE_DECAL_LIGHT_RECORD_BYTES = 64u;

// A point uniform in the decal light's quad at uv; its radiance is the decal's emission there (its emission texture times its
// color texture's coverage), as the decal adds it at the hits that see it.
PathTraceLightSample PathTraceSampleDecalLight(ByteAddressBuffer meshLights, uint recordOffset, uint4 info, float3 position,
    float2 uv)
{
    PathTraceLightSample result = (PathTraceLightSample)0;
    result.valid = false;
    result.direction = float3(0.0f, 1.0f, 0.0f);
    result.distance = PATH_TRACE_DISTANT_LIGHT_DISTANCE;

    const float4 row0 = asfloat(meshLights.Load4(recordOffset));
    const float4 row1 = asfloat(meshLights.Load4(recordOffset + 16u));
    const float4 row2 = asfloat(meshLights.Load4(recordOffset + 32u));
    const float3 emissionFactor = float3(row0.w, row1.w, row2.w);
    const float signedHalfDepth = asfloat(info.z);
    const float3 crossProduct = cross(row1.xyz, row2.xyz);
    const float crossLength = length(crossProduct);

    if(!(crossLength > 0.0f) || !isfinite(crossLength))
    {
        return result;
    }

    const float area = 4.0f * crossLength;
    const float3 normal = crossProduct / crossLength;
    const float3 emitterPoint = row0.xyz + row1.xyz * (2.0f * uv.x - 1.0f) + row2.xyz * (2.0f * uv.y - 1.0f);
    const float3 toPoint = emitterPoint - position;
    const float distanceSquared = dot(toPoint, toPoint);
    const float distance = sqrt(distanceSquared);
    const float2 tuning = asfloat(meshLights.Load2(4u));

    if(!(distance > 0.0f) || !(distance < PathTraceMeshLightRange(emissionFactor, tuning.x)))
    {
        return result;
    }

    const float3 direction = toPoint / distance;
    const float emitterCosine = -dot(normal, direction);

    // Only the side the decal projects from sees it.
    if(!(emitterCosine > 0.0f))
    {
        return result;
    }

    float3 emission = emissionFactor * sceneEmissionScale;

    if(!g_meshLightCandidate)
    {
        // The decal's own UV (v down its box's +Y): the stored Y half extent runs along +Y unless it was negated.
        const float2 decalUV = float2(uv.x, signedHalfDepth < 0.0f ? uv.y : 1.0f - uv.y);

        if(info.y != DECAL_TEXTURE_NONE)
        {
            Texture2D<float4> emissionTexture = ResourceDescriptorHeap[NonUniformResourceIndex(info.y)];
            emission *= WorkingFromAsset(RayConeSample(emissionTexture, materialSampler, decalUV, RAY_CONE_LEVEL_ZERO).rgb);
        }

        if(info.w != DECAL_TEXTURE_NONE)
        {
            Texture2D<float4> colorTexture = ResourceDescriptorHeap[NonUniformResourceIndex(info.w)];
            emission *= saturate(RayConeSample(colorTexture, materialSampler, decalUV, RAY_CONE_LEVEL_ZERO).a);
        }
    }

    result.radiance = max(emission, 0.0f) * (emitterCosine * area / distanceSquared);
    result.direction = direction;
    // The quad lies in its receiver: the shadow ray stops the box's half depth short of it, so the receiver (anywhere in the
    // box) never hides its own decal.
    result.distance = max(distance - abs(signedHalfDepth), 0.0f) * 0.999f;
    result.pdf = 0.0f;
    result.misDensity = PathTraceMeshLightMisDensity(distanceSquared, emitterCosine, tuning.y);
    result.valid = any(result.radiance > 0.0f) && all(isfinite(result.radiance)) && result.misDensity > 0.0f &&
        isfinite(result.misDensity);
    return result;
}

// A decal light group's point at uv: uv.x picks a member by its power (the group's CDF), its remainder and uv.y a point on that
// member's quad. The member's sample divided by its probability, as a mesh light's triangle by its CDF share.
PathTraceLightSample PathTraceSampleDecalLightGroup(ByteAddressBuffer meshLights, uint4 info, float3 position, float2 uv)
{
    PathTraceLightSample result = (PathTraceLightSample)0;
    result.valid = false;
    result.direction = float3(0.0f, 1.0f, 0.0f);
    result.distance = PATH_TRACE_DISTANT_LIGHT_DISTANCE;
    const uint memberCount = info.y;
    const uint membersOffset = info.z;
    const uint cdfOffset = info.w;

    if(memberCount == 0u)
    {
        return result;
    }

    const float total = asfloat(meshLights.Load(cdfOffset + (memberCount - 1u) * 4u));

    if(!(total > 0.0f) || !isfinite(total))
    {
        return result;
    }

    // The first member whose running sum exceeds uv.x total.
    const float target = uv.x * total;
    uint low = 0u;
    uint high = memberCount - 1u;

    [loop]
    while(low < high)
    {
        const uint middle = (low + high) >> 1u;

        if(asfloat(meshLights.Load(cdfOffset + middle * 4u)) > target)
        {
            high = middle;
        }
        else
        {
            low = middle + 1u;
        }
    }

    const float lower = low > 0u ? asfloat(meshLights.Load(cdfOffset + (low - 1u) * 4u)) : 0.0f;
    const float mass = asfloat(meshLights.Load(cdfOffset + low * 4u)) - lower;

    if(!(mass > 0.0f))
    {
        return result;
    }

    const float remainder = clamp((target - lower) / mass, 0.0f, 0.99999994f);
    const uint memberOffset = membersOffset + low * PATH_TRACE_DECAL_LIGHT_RECORD_BYTES;
    result = PathTraceSampleDecalLight(meshLights, memberOffset, meshLights.Load4(memberOffset + 48u), position,
        float2(remainder, uv.y));
    result.radiance *= total / mass;
    return result;
}

PathTraceLightSample PathTraceSampleMeshLight(GPULight light, float3 position, float2 uv)
{
    PathTraceLightSample result = (PathTraceLightSample)0;
    result.valid = false;
    result.direction = float3(0.0f, 1.0f, 0.0f);
    result.distance = PATH_TRACE_DISTANT_LIGHT_DISTANCE;

    if(!PathTraceMeshLightsActive() || sceneEmissionScale <= 0.0f)
    {
        return result;
    }

    ByteAddressBuffer meshLights = ResourceDescriptorHeap[NonUniformResourceIndex(asuint(light.padding.z))];
    const uint recordOffset = PATH_TRACE_MESH_LIGHT_HEADER_BYTES + asuint(light.cosOuterCone) *
        PATH_TRACE_MESH_LIGHT_RECORD_BYTES;
    const uint4 info = meshLights.Load4(recordOffset + 48u);

    if(info.x == PATH_TRACE_DECAL_LIGHT_MARKER)
    {
        return PathTraceSampleDecalLight(meshLights, recordOffset, info, position, uv);
    }

    if(info.x == PATH_TRACE_DECAL_LIGHT_GROUP_MARKER)
    {
        return PathTraceSampleDecalLightGroup(meshLights, info, position, uv);
    }

    const uint instanceIndex = info.x;
    const uint cdfOffset = info.y;
    const uint triangleCount = info.z;
    const uint triangleOffset = info.w;

    if(triangleCount == 0u)
    {
        return result;
    }

    const float total = asfloat(meshLights.Load(cdfOffset + (triangleCount - 1u) * 4u));
    const float2 tuning = asfloat(meshLights.Load2(4u));

    if(!(total > 0.0f) || !isfinite(total))
    {
        return result;
    }

    // The first triangle whose running sum exceeds uv.x total (never one without area), searched between the guide
    // table's entries around uv.x, then where uv.x falls inside it.
    const float target = uv.x * total;
    const uint guide = min(uint(uv.x * float(PATH_TRACE_MESH_LIGHT_GUIDE_ENTRIES)), PATH_TRACE_MESH_LIGHT_GUIDE_ENTRIES - 1u);
    const uint2 bounds = meshLights.Load2(cdfOffset + triangleCount * 4u + guide * 4u);
    uint low = bounds.x;
    uint high = min(bounds.y, triangleCount - 1u);

    [loop]
    while(low < high)
    {
        const uint middle = (low + high) >> 1u;

        if(asfloat(meshLights.Load(cdfOffset + middle * 4u)) > target)
        {
            high = middle;
        }
        else
        {
            low = middle + 1u;
        }
    }

    const uint primitive = low;
    const float lower = primitive > 0u ? asfloat(meshLights.Load(cdfOffset + (primitive - 1u) * 4u)) : 0.0f;
    const float mass = asfloat(meshLights.Load(cdfOffset + primitive * 4u)) - lower;

    if(!(mass > 0.0f))
    {
        return result;
    }

    // Uniform in the triangle: barycentrics (1 - s, s (1 - t), s t) with s = sqrt(remainder).
    const float remainder = clamp((target - lower) / mass, 0.0f, 0.99999994f);
    const float s = sqrt(remainder);
    const float3 barycentrics = float3(1.0f - s, s * (1.0f - uv.y), s * uv.y);

    const uint triangleAddress = triangleOffset + primitive * PATH_TRACE_MESH_LIGHT_TRIANGLE_BYTES;
    const float4 triangle0 = asfloat(meshLights.Load4(triangleAddress));
    const float4 triangle1 = asfloat(meshLights.Load4(triangleAddress + 16u));
    const float4 triangle2 = asfloat(meshLights.Load4(triangleAddress + 32u));
    const float3 position0 = triangle0.xyz;
    const float3 edge1 = float3(triangle0.w, triangle1.xy);
    const float3 edge2 = float3(triangle1.zw, triangle2.x);
    const float3 emissionFactor = triangle2.yzw;
    const float3 crossProduct = cross(edge1, edge2);
    const float doubleArea = length(crossProduct);

    if(!(doubleArea > 0.0f) || !isfinite(doubleArea))
    {
        return result;
    }

    const float3 normal = crossProduct / doubleArea;
    const float3 emitterPoint = position0 + edge1 * barycentrics.y + edge2 * barycentrics.z;
    const float3 toPoint = emitterPoint - position;
    const float distanceSquared = dot(toPoint, toPoint);
    const float distance = sqrt(distanceSquared);

    // Only within the material's emission range (the BSDF side's weight is 1 beyond it).
    if(!(distance > 0.0f) || !(distance < PathTraceMeshLightRange(emissionFactor, tuning.x)))
    {
        return result;
    }

    const float3 direction = toPoint / distance;
    const float emitterCosine = abs(dot(normal, direction));

    if(!(emitterCosine > 0.0f))
    {
        return result;
    }

    float3 emission;

    if(g_meshLightCandidate)
    {
        // A RIS candidate (g_meshLightCandidate): the emission factor alone, positive wherever the textured emission is.
        emission = emissionFactor * sceneEmissionScale;
    }
    else
    {
        // The full point: the triangle's material as hits read it.
        StructuredBuffer<RayTracingInstanceData> instances = ResourceDescriptorHeap[instanceDataIndex];
        const RayTracingInstanceData instance = instances[instanceIndex];
        const uint materialIndex = ResolveHitMaterial(instance, primitive);
        StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
        uint materialCount;
        uint materialStride;
        materials.GetDimensions(materialCount, materialStride);

        if(materialIndex >= materialCount)
        {
            return result;
        }

        // A masked material's cut-out points emit nothing (BSDF rays pass through them).
        // (At level 0: the emitter's instance transform is not at hand here.)
        if(!MaterialAlphaTestCandidate(instanceDataIndex, materialBufferIndex, instanceIndex, primitive, barycentrics.yz, false,
            -1.0f, (float3x3)0))
        {
            return result;
        }

        const GPUMaterial material = materials[materialIndex];
        ByteAddressBuffer vertexBuffer = ResourceDescriptorHeap[NonUniformResourceIndex(instance.vertexBufferIndex)];
        const uint3 indices = PathTraceTriangleIndices(instance, primitive);
        float2 textureUV = PathTraceLoadUV(vertexBuffer, indices.x, instance) * barycentrics.x +
            PathTraceLoadUV(vertexBuffer, indices.y, instance) * barycentrics.y +
            PathTraceLoadUV(vertexBuffer, indices.z, instance) * barycentrics.z;
        textureUV = MaterialUV(material, textureUV);
        // Memory phase D: the emission at the light sample's cone footprint (the shading vertex's cone, g_visibilityCone,
        // over the distance to the point; level 0 without one).
        float emissionFootprint = RAY_CONE_LEVEL_ZERO;

        [branch]
        if(RayConeValid(g_visibilityCone))
        {
            const float2 uv0 = PathTraceLoadUV(vertexBuffer, indices.x, instance);
            emissionFootprint = RayConeTriangleLogFootprint(RayConeWidthAt(g_visibilityCone, distance), edge1, edge2,
                MaterialUVVector(material, PathTraceLoadUV(vertexBuffer, indices.y, instance) - uv0),
                MaterialUVVector(material, PathTraceLoadUV(vertexBuffer, indices.z, instance) - uv0), direction);
        }

        emission = max(MaterialEmission(material, materialSampler, textureUV, emissionFootprint), 0.0f) * sceneEmissionScale;
    }

    // The point's area density: the triangle's share of the CDF over its own area (doubleArea / 2).
    const float areaDensity = (mass / total) * 2.0f / doubleArea;
    result.radiance = emission * (emitterCosine / (distanceSquared * areaDensity));
    result.direction = direction;
    // Shadow rays stop just short of the emitter (PathTraceVisible shortens by a further 1e-4).
    result.distance = distance * 0.999f;
    result.pdf = 0.0f;
    result.misDensity = PathTraceMeshLightMisDensity(distanceSquared, emitterCosine, tuning.y);
    result.valid = any(result.radiance > 0.0f) && all(isfinite(result.radiance)) && result.misDensity > 0.0f &&
        isfinite(result.misDensity);
    return result;
}

[shader("closesthit")]
void PathTraceClosestHit(inout PathTracePayload payload, BuiltInTriangleIntersectionAttributes attributes)
{
    // The evaluation is shared with the compute direct pass's inline radiance ray (PathTraceClosestHitBody.hlsli).
#define PATH_TRACE_HIT_INSTANCE_ID InstanceID()
#define PATH_TRACE_HIT_PRIMITIVE_INDEX HIT_TRIANGLE_INDEX()
#define PATH_TRACE_HIT_BARYCENTRICS attributes.barycentrics
#define PATH_TRACE_HIT_WORLD_TO_OBJECT WorldToObject3x4()
#define PATH_TRACE_HIT_OBJECT_TO_WORLD ObjectToWorld3x4()
#define PATH_TRACE_HIT_WORLD_RAY_DIRECTION WorldRayDirection()
#define PATH_TRACE_HIT_T RayTCurrent()
#include "PathTraceClosestHitBody.hlsli"
#undef PATH_TRACE_HIT_INSTANCE_ID
#undef PATH_TRACE_HIT_PRIMITIVE_INDEX
#undef PATH_TRACE_HIT_BARYCENTRICS
#undef PATH_TRACE_HIT_WORLD_TO_OBJECT
#undef PATH_TRACE_HIT_OBJECT_TO_WORLD
#undef PATH_TRACE_HIT_WORLD_RAY_DIRECTION
#undef PATH_TRACE_HIT_T
}

// Masked materials: the alpha test (MaterialAlphaTest.hlsli) for radiance rays (PathTraceHitGroup) and visibility rays
// (PathTraceVisibilityHitGroup, hit-group contribution 1, so each any-hit receives its own payload type). Only instances
// traced as non-opaque (masked materials) run them.
[shader("anyhit")]
void PathTraceAnyHit(inout PathTracePayload payload, BuiltInTriangleIntersectionAttributes attributes)
{
    MATERIAL_ALPHA_TEST_ANY_HIT(instanceDataIndex, materialBufferIndex, attributes)
}

[shader("anyhit")]
void PathTraceVisibilityAnyHit(inout PathTraceVisibilityPayload payload, BuiltInTriangleIntersectionAttributes attributes)
{
#if defined(PATH_TRACE_TRANSMISSION)
    {
        float3 glassTint;

        if(PathTraceGlassShadowTint(InstanceID(), HIT_TRIANGLE_INDEX(), glassTint))
        {
            payload.tint *= glassTint;
            IgnoreHit();
        }
    }
#endif
    MATERIAL_ALPHA_TEST_ANY_HIT_SHADOW(instanceDataIndex, materialBufferIndex, attributes)
}

#ifdef PATH_TRACE_DIRECT_COMPUTE
// RayQuery 2M E3: a radiance ray exactly as the DXR direct pipelines trace it (TraceRay with PATH_TRACE_MISS_RADIANCE),
// for the compute direct pass (whose only radiance ray is the two-bounce PSR chain retrace) and, R-48, SHARC training's
// compute update shader (every path segment; PathTraceSharcNvTraining.hlsli). Equivalence relies on the
// geometry contract of the direct pipelines (RayQuery_Compute_Direct_Pass_Production_Integration_2M.md):
// - radiance rays use PathTraceHitGroup (PathTraceClosestHit, any-hit PathTraceAnyHit), and hit-group contribution 0 on
//   every TLAS instance, so every hit runs PathTraceClosestHit: the shared PathTraceClosestHitBody.hlsli below;
// - triangles only: no procedural geometry. Non-opaque candidates (masked materials) are committed where
//   PathTraceAnyHit would accept them: the same MaterialAlphaTestCandidate; without ACCEPT_FIRST_HIT the committed hit
//   is the closest;
// - a miss runs PathTraceMiss, which sets only hitDistance.
// A change of the any-hit shader, another hit group for radiance rays or procedural geometry needs matching handling here.
void PathTraceTraceRadianceInline(RayDesc ray, uint instanceMask, inout PathTracePayload payload)
{
#if PTS_DIAG == 3
    ray.TMax = ray.TMin;
#endif
    RayQuery<RAY_FLAG_NONE | PTS_RQ_SKIP_PROCEDURAL> query;
    query.TraceRayInline(scene, RAY_FLAG_NONE, instanceMask, ray);

    MATERIAL_ALPHA_TEST_PROCEED(query, instanceDataIndex, materialBufferIndex)

    if(query.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
    {
#define PATH_TRACE_HIT_INSTANCE_ID query.CommittedInstanceID()
#define PATH_TRACE_HIT_PRIMITIVE_INDEX COMMITTED_TRIANGLE_INDEX(query)
#define PATH_TRACE_HIT_BARYCENTRICS query.CommittedTriangleBarycentrics()
#define PATH_TRACE_HIT_WORLD_TO_OBJECT query.CommittedWorldToObject3x4()
#define PATH_TRACE_HIT_OBJECT_TO_WORLD query.CommittedObjectToWorld3x4()
#define PATH_TRACE_HIT_WORLD_RAY_DIRECTION query.WorldRayDirection()
#define PATH_TRACE_HIT_T query.CommittedRayT()
#include "PathTraceClosestHitBody.hlsli"
#undef PATH_TRACE_HIT_INSTANCE_ID
#undef PATH_TRACE_HIT_PRIMITIVE_INDEX
#undef PATH_TRACE_HIT_BARYCENTRICS
#undef PATH_TRACE_HIT_WORLD_TO_OBJECT
#undef PATH_TRACE_HIT_OBJECT_TO_WORLD
#undef PATH_TRACE_HIT_WORLD_RAY_DIRECTION
#undef PATH_TRACE_HIT_T
    }
    else
    {
        payload.hitDistance = -1.0f;
    }
}
#endif

