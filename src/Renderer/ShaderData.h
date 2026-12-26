#pragma once

#include "Math/Matrix4.h"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

struct MaterialConstants
{
    unsigned int textureIndex;
    float roughness;
    unsigned int materialIndex;
    unsigned int materialBufferIndex;

    float baseColor[3];
    unsigned int roughnessTextureIndex;
};

struct CameraConstants
{
    // Rasterization: jittered while UPSCALING.2B camera jitter is active, otherwise unjittered.
    Matrix4 viewProjection;
    // Motion vectors: always unjittered (previous and current).
    Matrix4 previousViewProjection;
    Matrix4 view;
    Matrix4 previousView;
    Matrix4 unjitteredViewProjection;
    // UPSCALING.3D: material texture mip bias (Triangle.hlsl); non-zero only on DLSS frames.
    float textureMipBias = 0.0f;
    // PSR.2: non-zero only on Path Tracing frames with in-place replacement enabled (Triangle.hlsl marks PSR-eligible
    // mirrors in identity.x bit 31).
    std::uint32_t psrEligibility = 0;
    // The camera Triangle.hlsl measures lift scales with (PrimarySurfaceLift.hlsli), which is the path tracer's camera
    // for the decode the eligibility evaluates. Set on every frame: a parallax pixel stores its lift scale in every
    // lighting mode.
    std::uint32_t psrResolution[2] = {};
    Matrix4 psrInverseCameraRelativeViewProjection;
    float psrCameraPosition[3] = {};
    // Non-zero on Path Tracing frames with a raster primary: Triangle.hlsl stores every pixel's lift scale as the
    // geometric normal's length (PathTracePrimaryRasterLiftScale).
    std::uint32_t primarySurfaceLiftScale = 0;
    // Silhouette parallax occlusion mapping: the ray tracing instance records (RayTracingInstanceData), through which
    // Triangle.hlsl finds a parallax pixel's triangle and its silhouette edges, or 0xFFFFFFFF.
    std::uint32_t instanceDataIndex = 0xFFFFFFFFu;
    // Debug panel "Masked distant cutout" (RendererOptions::maskedDistantCutoutOverride): 0 each material's own
    // MaterialDistantCutout, else every masked material uses value - 1.
    std::uint32_t maskedDistantCutoutOverride = 0;
    std::uint32_t cameraPadding[2] = {};
};

struct ObjectConstants
{
    Matrix4 model;
    Matrix4 previousModel;
    Matrix4 normalMatrix;
    // Threads: the cell mesh's minimum-width buffer (Mesh::GetThreadWideningDescriptorIndex), or UINT_MAX for every other
    // mesh (Triangle.hlsl's VSMain).
    std::uint32_t threadWideningIndex = 0xFFFFFFFFu;
    // Vertex colors: this draw's RGBA8 color stream (Mesh::GetVertexColorDescriptorIndex), or UINT_MAX for white.
    std::uint32_t vertexColorIndex = 0xFFFFFFFFu;
    // Levels of detail (MeshLevelBlend.hlsli): the drawn level's Mesh::GetLevelMorphDescriptorIndex, or UINT_MAX, and how far it
    // has turned into the next coarser one (0 to 1).
    std::uint32_t levelMorphIndex = 0xFFFFFFFFu;
    float levelBlend = 0.0f;
    // Mesh shaders (TriangleMesh.hlsl); unused by a draw without clusters.
    std::uint32_t clusterBufferIndex = 0xFFFFFFFFu;
    std::uint32_t vertexBufferIndex = 0xFFFFFFFFu;
    std::uint32_t firstCluster = 0;
    std::uint32_t clusterCount = 0;
    // Foliage wind (TriangleWind.hlsl): a wind pose's positions a frame ago (Mesh::GetWindPreviousDescriptorIndex), or
    // UINT_MAX.
    std::uint32_t windPreviousIndex = 0xFFFFFFFFu;
};

struct ReconstructionConstants
{
    Matrix4 inverseViewProjection;

    float cameraPosition[3];
    unsigned int geometricNormalIndex;
    uint32_t motionIndex;
    // Physical sky S3: the published sky-view map for DeferredLighting's background, or 0xFFFFFFFF (the equirect).
    uint32_t skyViewIndex = 0xFFFFFFFFu;
    // S4: an HDRI sky's background slot equirect (DirectionToEquirectangularUV) for the background, or 0xFFFFFFFF.
    uint32_t backgroundEquirectIndex = 0xFFFFFFFFu;
    // S5: the physical sky's frame information (SkyFrame.hlsli: stars, the moon's disk, the cloud shadow), or 0xFFFFFFFF.
    uint32_t skyFrameInfoIndex = 0xFFFFFFFFu;
};

struct ShadowConstants
{
    Matrix4 inverseViewProjection;
    Matrix4 previousViewProjection;
    Matrix4 previousInverseViewProjection;

    float lightDirection[3];
    unsigned int depthIndex;

    unsigned int surfaceIndex;
    float lightAngularRadius;
    unsigned int frameIndex;
    unsigned int historyIndex;

    unsigned int previousDepthIndex;
    unsigned int outputDepthIndex;
    unsigned int previousHistoryLengthIndex;
    unsigned int outputHistoryLengthIndex;

    unsigned int accumulatedFrameCount;
    unsigned int geometricNormalIndex;
    // For a parallax pixel's self-shadowing (RayTracedShadow.hlsl GetReliefVisibility): the ray tracing instance
    // records and the material buffer.
    unsigned int instanceDataIndex;
    unsigned int materialBufferIndex;

    // Ray Tracing mode L2 (R-30): the sun's cascaded shadow maps (DirectionalShadowMaps); cascadeCount 0 traces the sun
    // ray instead (the High option, or no maps this frame).
    Matrix4 cascadeViewProjection[4];
    unsigned int cascadeMapIndex[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
    float cascadeTexelWorldSize[4] = {};
    float cascadeDepthRange[4] = {};
    unsigned int cascadeCount = 0;
    unsigned int shadowMapResolution = 0;
    unsigned int shadowMapPadding[2] = {};
};

struct ReflectionConstants
{
    Matrix4 inverseViewProjection;

    float cameraPosition[3];
    unsigned int depthIndex;

    unsigned int materialIndex;
    unsigned int surfaceIndex;
    unsigned int instanceDataIndex;
    unsigned int materialBufferIndex;

    unsigned int environmentIndex;
    unsigned int environmentCubemapIndex;
    unsigned int diffuseIrradianceIndex;
    unsigned int ggxMultiscatterIrradianceIndex;

    unsigned int brdfIntegrationLUTIndex;
    unsigned int ggxAverageAlbedoLUTIndex;
    unsigned int frameIndex;
    unsigned int importanceConditionalCDFIndex;

    unsigned int importanceMarginalCDFIndex;
    unsigned int importanceWidth;
    unsigned int importanceHeight;
    float importanceTotalWeight;

    unsigned int geometricNormalIndex;
    // Ray Tracing mode L4: the frame's shadow data and probe volume (UINT32_MAX for none) and the emission scale at hits.
    unsigned int shadowDataIndex = 0xFFFFFFFFu;
    unsigned int probeDataIndex = 0xFFFFFFFFu;
    float emissionScale = 0.0f;
    // L4: the scene Light table, for the shadowed Lights at hits.
    unsigned int sceneLightBufferIndex = 0xFFFFFFFFu;
    unsigned int sceneLightCount = 0;
    // Decal phase P1 (former padding): the decal tables' frame element that reflection hits read, or 0xFFFFFFFF.
    unsigned int decalFrameIndex = 0xFFFFFFFFu;
    // Area lights (A6, former padding): nonzero when the frame has Area Lights (reflection rays see their panels).
    unsigned int areaLightFlag = 0;
};

struct GIConstants
{
    Matrix4 inverseViewProjection;

    unsigned int depthIndex = 0;
    unsigned int surfaceIndex = 0;
    unsigned int frameIndex = 0;
    unsigned int instanceDataIndex = 0;

    unsigned int materialBufferIndex = 0;
    unsigned int environmentIndex = 0;
    unsigned int diffuseIrradianceIndex = 0;
    unsigned int diffuseIrradianceArrayIndex = 0;

    unsigned int geometricNormalIndex = 0;
    unsigned int fullResolution[2];
    // L7: the retired signed correction's output (RayTracedGI.hlsl reserved0).
    unsigned int reserved0 = 0xFFFFFFFFu;

    unsigned int importanceConditionalCDFIndex = 0xFFFFFFFFu;
    unsigned int importanceMarginalCDFIndex = 0xFFFFFFFFu;
    unsigned int importanceWidth = 0;
    unsigned int importanceHeight = 0;
    float importanceTotalWeight = 0.0f;
    // Ray Tracing mode L3: the frame's shadow data (ShadowData.hlsli); hits read the shadow maps instead of tracing shadow
    // rays. UINT32_MAX: trace them as before.
    unsigned int shadowDataIndex = 0xFFFFFFFFu;
    // L3: emission at GI hits (the G-buffer's emission render scale; 0 adds none).
    float emissionScale = 0.0f;
    // L3b: the probe volume's data descriptor (ProbeVolume.hlsli), UINT32_MAX for none.
    unsigned int probeDataIndex = 0xFFFFFFFFu;
    // L3c: the ambient occlusion from the GI ray's hit distance (the AO chain's raw texture UAV, UINT32_MAX for none) and its
    // radius (m).
    unsigned int aoOutputIndex = 0xFFFFFFFFu;
    float aoRadius = 0.0f;
    // Decal phase P1 (former padding): the decal tables' frame element that GI hits read, or 0xFFFFFFFF.
    unsigned int decalFrameIndex = 0xFFFFFFFFu;
    unsigned int aoPadding = 0;
};

// RTXPT.1 reference path tracer, root CBV b0 of PathTraceReference.hlsl. Layout matches the
// PathTraceConstants cbuffer field for field (16-byte rows).
struct PathTraceReferenceConstants
{
    Matrix4 inverseViewProjection;

    std::uint32_t resolution[2]{};
    std::uint32_t accumulatedSamples = 0;
    std::uint32_t samplesPerFrame = 1;

    std::uint32_t maxPathDepth = 1;
    std::uint32_t russianRouletteDepth = 1;
    std::uint32_t instanceDataIndex = 0;
    std::uint32_t materialBufferIndex = 0;

    std::uint32_t environmentTextureIndex = 0;
    std::uint32_t environmentConditionalCDFIndex = 0xFFFFFFFFu;
    std::uint32_t environmentMarginalCDFIndex = 0xFFFFFFFFu;
    std::uint32_t environmentWidth = 0;

    std::uint32_t environmentHeight = 0;
    float environmentTotalWeight = 0.0f;
    // RTXPT.1A.2 bundled GGX single-scatter complement tables (MaterialTableResources SRVs).
    std::uint32_t materialTableIndex = 0;
    std::uint32_t materialAverageTableIndex = 0;

    float sunDirectionToLight[3]{0.0f, 1.0f, 0.0f};
    float sunCosAngularRadius = 1.0f;

    float sunIrradiance[3]{};
    std::uint32_t randomSeed = 0;

    std::uint32_t materialTableCosineMapping = 0;
    // RTXPT D.1B.2 signal extraction (former padding): raw UAV indices read only by the extraction ray generations.
    std::uint32_t diffuseOutputIndex = 0;
    std::uint32_t specularOutputIndex = 0;
    std::uint32_t splitDirectDiffuseIndex = 0;

    // RTXPT.2 R3, appended after the RTXPT.1 layout: the raster-primary G-buffer reconstruction
    // (PathTracePrimarySurface.hlsli). The reference entry point does not read them.
    Matrix4 inverseCameraRelativeViewProjection;

    float cameraPosition[3]{};
    std::uint32_t gBufferDepthIndex = 0;

    std::uint32_t gBufferMaterialIndex = 0;
    std::uint32_t gBufferSurfaceIndex = 0;
    std::uint32_t gBufferGeometricNormalIndex = 0;
    // RTXPT.3 ReSTIR DI: the per-sample vertex-0 direct radiance raw UAV. Read only by the
    // split direct and indirect entry points.
    std::uint32_t splitDirectRadianceIndex = 0;

    // NRD.RELAX.2, appended: the raw UAV of the R32F raw primary diffuse hit distance the extraction ray generations
    // write when requested (PathTraceReferencePass::EnsureRawDiffuseHitDistance); UINT32_MAX writes nothing.
    std::uint32_t rawDiffuseHitDistanceIndex = 0xFFFFFFFFu;
    // Reference-only optional raw UAV; reuses padding, preserving b0 size/prefix.
    std::uint32_t referenceRayCountIndex = 0xFFFFFFFFu;
    // PSR.1a, in the first padding word: the raw UAV of the replacement records, read only by the PSR libraries
    // (PathTraceReferencePsr*.hlsl); every other library still declares the word as padding.
    std::uint32_t psrRecordIndex = 0;
    // Layer maps (former padding): the layer map UV target's SRV (Renderer::RecordLayerMapPass), or 0xFFFFFFFF.
    std::uint32_t gBufferLayerMapUVIndex = 0xFFFFFFFFu;

    // Physical sky S3, appended: the published sky-view map for camera rays and delta-mirror misses, or 0xFFFFFFFF.
    std::uint32_t skyBackgroundIndex = 0xFFFFFFFFu;
    // S4: 1 when skyBackgroundIndex is an HDRI sky's background equirect (DirectionToEquirectangularUV), 0 for a sky-view map.
    std::uint32_t skyBackgroundEquirect = 0;
    // S5: the physical sky's frame information (SkyFrame.hlsli), or 0xFFFFFFFF.
    std::uint32_t skyFrameInfoIndex = 0xFFFFFFFFu;
    // OpenPBR path-traced AO (former padding): the G-buffer motion target (alpha = material AO) for the raster primary,
    // or 0xFFFFFFFF.
    std::uint32_t gBufferMotionIndex = 0xFFFFFFFFu;

    // ReSTIR PT brightness (2026-11-26), appended: the indirect luminance clamp's threshold in render units, 0 for none.
    // The default is the real-time modes' PATH_TRACE_INDIRECT_LUMINANCE_CLAMP; the reference mode sets 0
    // (RecordPathTraceReference).
    float indirectLuminanceClamp = 10.0f;
    // ReSTIR GI for the hybrid (step 1, former padding): the raw UAV of the per-pixel GI samples, or 0xFFFFFFFF.
    std::uint32_t hybridGiSampleIndex = 0xFFFFFFFFu;
    // Forward transparency F0 (former padding): GPU value per nit of material emission (Photometry::RenderScale of the
    // scene's reference EV100) when the published material table has an emissive material, otherwise 0.
    float sceneEmissionScale = 0.0f;
    // Emissive mesh lights (former padding): (mesh light count << 16) | their buffer's SRV index, 0 without them
    // (MeshLightFrame::PackedConstant). They follow the scene's Lights in the light table on hybrid path-traced frames.
    std::uint32_t pathTraceMeshLights = 0;

    // Vertex colors: the raster primary's vertex color target (Renderer::RecordVertexColorPass), or 0xFFFFFFFF.
    std::uint32_t vertexColorPrimaryIndex = 0xFFFFFFFFu;
    // Memory phase D (former padding): the material texture mip bias of DLSS/RR frames (CameraConstants::textureMipBias), which
    // scales the ray cones of raster-primary paths (PathTraceRasterPrimaryCone) as it scales the raster's texture reads.
    float rayConeMipBias = 0.0f;
    // Decal phase P1 (former padding): the decal tables' frame element (SurfaceAccumulation.hlsli GPUDecalFrame) that ray-traced
    // hits read, or 0xFFFFFFFF on frames without decals.
    std::uint32_t decalFrameIndex = 0xFFFFFFFFu;
    // Decal phase P2 (former padding): the SurfaceExtras target the raster primary reads the decal specular weight from, or
    // 0xFFFFFFFF.
    std::uint32_t decalExtrasIndex = 0xFFFFFFFFu;
};

static_assert(sizeof(PathTraceReferenceConstants) == 64 + 7 * 16 + 64 + 6 * 16);
static_assert(offsetof(PathTraceReferenceConstants, indirectLuminanceClamp) == 64 + 7 * 16 + 64 + 4 * 16);
static_assert(offsetof(PathTraceReferenceConstants, sunDirectionToLight) == 64 + 4 * 16);
static_assert(offsetof(PathTraceReferenceConstants, inverseCameraRelativeViewProjection) == 64 + 7 * 16);
static_assert(offsetof(PathTraceReferenceConstants, rawDiffuseHitDistanceIndex) == 272);
static_assert(offsetof(PathTraceReferenceConstants, referenceRayCountIndex) == 276);
static_assert(offsetof(PathTraceReferenceConstants, psrRecordIndex) == 280);
static_assert(offsetof(PathTraceReferenceConstants, gBufferLayerMapUVIndex) == 284);



// PSR.2 Stage 3B: the denoisers' PSR variants' constants (PsrDenoiseConstantsData, PsrDenoise.hlsli): the replacement
// pass's camera and identity target, and the path tracer's instance data, materials and material tables.
struct PsrDenoiseConstants
{
    Matrix4 cameraRelativeViewProjection;
    Matrix4 inverseCameraRelativeViewProjection;
    float cameraPosition[3]{};
    std::uint32_t identityIndex = 0;
    std::uint32_t transformCount = 0;
    std::uint32_t instanceDataIndex = 0;
    std::uint32_t materialBufferIndex = 0;
    std::uint32_t materialTableIndex = 0;
    std::uint32_t materialAverageTableIndex = 0;
    std::uint32_t materialTableCosineMapping = 0;
    std::uint32_t resolution[2]{};
    // The geometry pass's texture mip bias (PsrRecoverMirror).
    float textureMipBias = 0.0f;
    std::uint32_t padding[3]{};
};

static_assert(sizeof(PsrDenoiseConstants) == 2 * 64 + 4 * 16);


struct AOConstants
{
    Matrix4 inverseViewProjection;

    unsigned int depthIndex = 0;
    unsigned int surfaceIndex = 0;
    unsigned int frameIndex = 0;
    // The G-buffer's geometric normal, whose length is the pixel's lift scale (PrimarySurfaceLift.hlsli).
    unsigned int geometricNormalIndex = 0;

    float maxDistance = 1.5f;
    float originBias = 0.01f;
    float rayTMin = 0.001f;
    // Masked materials: the tables RayTracedAO.hlsl's alpha test reads (MaterialAlphaTest.hlsli).
    unsigned int instanceDataIndex = 0;

    unsigned int materialBufferIndex = 0;
    unsigned int padding2[3] = {};
};

struct DirectionalLightConstants
{
    float direction[3];
    float intensity;

    float color[3];
    float padding;
};

// LIGHT.1 deferred light record; identical layout to GPULight in DeferredLighting.hlsl.
// type: 0 Point, 1 Spot, 2 Directional (LightType). direction is the direction light travels.
// radiance is the light's value in GPU render units, built by BuildFrameLighting (PhotometricUnits.h): luminous
// intensity (Point/Spot, cd) or illuminance (Directional, lx) times the unit-luminance tint and the scene
// pre-scale. Cone cosines are used by Spot only. |range| is the Point/Spot influence radius (also the culling
// bound); its sign is the attenuation mode: positive fades to zero approaching it, negative cuts off hard there.
struct GPULight
{
    float position[3];
    std::uint32_t type;

    float direction[3];
    float range;

    float radiance[3];
    float cosOuterCone;

    float cosInnerCone;
    // Physical sky S5B: padding[0] is 1 for the physical sky's moon (a Directional the clouds' moon shadow map shadows; SceneLights.hlsli
    // SCENE_LIGHTS_MOON_CLOUD_SHADOW), else 0. Light radius plan: padding[1] is a Point or Spot light's source radius (m).
    float padding[3];

    bool operator==(const GPULight&) const = default;
};

// Area lights (2026-12-23): the GPU type of an Area Light's table record (LightType::Area is 3 on the CPU, but RTXDI's sun and
// environment kinds are 3 and 4 and mesh lights 5; SceneLights.hlsli SCENE_LIGHT_AREA). Its record: position the panel centre,
// direction the panel normal (the emitting side), range as Point/Spot, radiance the panel's average radiance (render units: the
// luminance flux / (pi area sides) times the unit-luminance tint and the source texture's average color over its average
// luminance), cosOuterCone tan(spread / 2) (0: no spread), cosInnerCone the area of one face (m^2), padding[0] the number of
// emitting faces (1 or 2), padding[1] the panel's bounding radius (m: half its diagonal, a Disk's radius) and padding[2] the light's index k in SceneLightTable::areaLights (a float, exact).
// Every consumer without the panel's frame (glass, mist, probes, Legacy hit shading) lights with a point at the centre and a
// cosine lobe from these values (AL7); the exact panel lives in the extension records below.
inline constexpr std::uint32_t GPULightTypeArea = 6u;

// Area lights: the extension records an Area Light's exact evaluation reads (path tracing, LTC, the visible panel), stored in
// the scene light buffer after the uploaded records as GPULight-sized slots (SceneLightBuffer::Record), so every shader that
// binds the light buffer reaches them without a new binding. AreaLightExtensionSlots slots per light (SceneLights.hlsli
// SceneAreaLightLoad):
//   slot 0: position centre, type AreaLightExtensionMagic | flags, direction normal, range half width (Disk: radius);
//   slot 1: position tangent (width axis), type 0, direction bitangent (height axis), range half height (Disk: radius);
//   slot 2: radiance the emission scale (render units, over the texture's average luminance when textured), cosOuterCone the
//           texture's descriptor index (a float; -1: none), cosInnerCone its largest mip level, padding tan(spread / 2) (0: no
//           spread), the spread normalization and the area of one face;
//   slot 3: position the barn door angles (right, left, top), type the bottom angle's float bits, direction the barn door
//           lengths (right, left, top), range the bottom length, radiance the panel's average radiance, cosOuterCone the
//           signed range, cosInnerCone the face count.
// The directory, the buffer's last slot (capacity - 1), says where they are: type AreaLightDirectoryMagic | count, position.x
// the first extension slot (a float, exact). Anything else in that slot (a light, stale data) reads as no Area Lights.
inline constexpr std::uint32_t AreaLightExtensionSlots = 4u;
inline constexpr std::uint32_t AreaLightExtensionMagic = 0xA7EA0000u;
inline constexpr std::uint32_t AreaLightDirectoryMagic = 0xA7ED0000u;
inline constexpr std::uint32_t AreaLightMaximumCount = 0xFFFFu;
inline constexpr std::uint32_t AreaLightFlagDisk = 1u;
inline constexpr std::uint32_t AreaLightFlagTwoSided = 2u;
inline constexpr std::uint32_t AreaLightFlagTextured = 4u;
inline constexpr std::uint32_t AreaLightFlagBarnDoors = 8u;
inline constexpr std::uint32_t AreaLightFlagSpread = 16u;

// Area lights: one Area Light of a table, as BuildFrameLighting resolved it (values only). The renderer turns it into extension
// records once the source texture is resolved (Renderer::BuildAreaLightExtensions).
struct SceneAreaLight
{
    float centre[3] = {};
    float normal[3] = {0.0f, 0.0f, 1.0f};
    float tangent[3] = {1.0f, 0.0f, 0.0f};
    float halfWidth = 0.5f;
    float halfHeight = 0.5f;
    bool disk = false;
    bool twoSided = false;
    // The untextured panel radiance (render units, tint times luminance).
    float emission[3] = {};
    float tanHalfSpread = 0.0f;
    float spreadNormalization = 1.0f;
    float faceArea = 1.0f;
    float signedRange = 10.0f;
    float barnDoorAngles[4] = {};
    float barnDoorLengths[4] = {};
    // Project-relative source texture (empty: none).
    std::string sourceTexture;

    bool operator==(const SceneAreaLight&) const = default;
};

// Many-light M2: the frame's scene light table on the CPU, in shader order (BuildFrameLighting). lights holds exactly
// lightCount records; the GPU copy is SceneLightBuffer's.
// Matter MP5 (design 10.7, MD9): the ember lights' reserved block at the end of a frame's scene Lights. Its records are written on the
// GPU each frame (Matter's brightest clusters of glowing particles, MatterEmbers.hlsl) and copied over the uploaded ones; the CPU table
// holds placeholders that light nothing (zero radiance, zero range) and carry, for the light-sampling distributions that cannot read
// the GPU's values, a nominal intensity in cosInnerCone (render units; a Point's cone fields are unused). Every record carries the
// marker in padding[2] (as float bits). The light-sampling build puts marked records in its wide pool at the nominal power
// (LightSamplingData.cpp); every other consumer treats them as the Point lights they are.
inline constexpr std::uint32_t MatterEmberLightMarker = 0x4D454D42u;

inline bool IsMatterEmberLight(const GPULight& light) noexcept
{
    std::uint32_t bits = 0;
    std::memcpy(&bits, &light.padding[2], sizeof(bits));
    return light.type == 0u && bits == MatterEmberLightMarker;
}

// A placeholder record of the block (see above).
inline GPULight MatterEmberLightPlaceholder(float nominalIntensity) noexcept
{
    GPULight light{};
    light.type = 0u;
    light.direction[1] = -1.0f;
    light.cosInnerCone = nominalIntensity;
    std::memcpy(&light.padding[2], &MatterEmberLightMarker, sizeof(float));
    return light;
}

struct SceneLightTable
{
    std::uint32_t lightCount = 0;
    std::vector<GPULight> lights;
    // Area lights: one entry per Area record, in table order (record padding[2] is its index).
    std::vector<SceneAreaLight> areaLights;

    bool operator==(const SceneLightTable&) const = default;
};

// Matter MP5: the table without its ember light block (the history and accumulation keys: the block appearing or going is no lighting
// change, its CPU records are placeholders).
inline SceneLightTable WithoutMatterEmberLights(const SceneLightTable& table)
{
    std::uint32_t count = table.lightCount;

    while(count > 0 && count <= table.lights.size() && IsMatterEmberLight(table.lights[count - 1]))
    {
        --count;
    }

    if(count == table.lightCount)
    {
        return table;
    }

    SceneLightTable trimmed;
    trimmed.lightCount = count;
    trimmed.lights.assign(table.lights.begin(), table.lights.begin() + count);
    trimmed.areaLights = table.areaLights;
    return trimmed;
}

// The root constant buffer every scene-light consumer binds (deferred b3, RTGI b2, path tracing b1, mist, NRD): the light
// count and the bindless structured SRV of the scene light buffer, whose records are GPULights at a 64-byte stride
// (StructuredBuffer<GPULight>). Shaders read no record at or beyond lightCount.
// Area lights (A5): set in SceneLightConstants::padding[1] (PathTraceReference.hlsl sceneLightPadding.y) when the frame's
// light table holds Area Lights (PATH_TRACE_AREA_LIGHTS_FLAG); the sampled-NEE mode bits use 0..16.
inline constexpr std::uint32_t AreaLightFrameFlag = 1u << 31;

struct SceneLightConstants
{
    std::uint32_t lightCount;
    std::uint32_t lightBufferIndex;
    std::uint32_t padding[2];
};

// Ray Tracing mode L2b/L2c: the deferred composite's scene light constants (DeferredLighting.hlsl SceneLightConstants), the
// table plus its light grid (tilesX 0: none) and the local Lights' shadow atlas (shadowDataIndex UINT32_MAX: none).
struct CompositeLightConstants
{
    std::uint32_t lightCount = 0;
    std::uint32_t lightBufferIndex = 0;
    std::uint32_t tileListIndex = 0xFFFFFFFFu;
    std::uint32_t tilesX = 0;
    std::uint32_t shadowDataIndex = 0xFFFFFFFFu;
    std::uint32_t shadowAtlasIndex = 0xFFFFFFFFu;
    // Ray Tracing mode L4: the GI probe volume, for the environment specular's occlusion.
    std::uint32_t probeVolumeDataIndex = 0xFFFFFFFFu;
    // Decal phase P2 (former padding): the SurfaceExtras target (decal specular weight), or 0xFFFFFFFF.
    std::uint32_t decalExtrasIndex = 0xFFFFFFFFu;
    // Area lights (A3): the Area Light shadow ratios (AreaLightShadowPass), or 0xFFFFFFFF (unshadowed).
    std::uint32_t areaLightShadowIndex = 0xFFFFFFFFu;
};

static_assert(sizeof(CompositeLightConstants) == 36);

// M4.1: the shared light-sampling structures of one published light table (LightSamplingData.h), identical in layout to
// LightSamplingConstants in assets/Shaders/LightSampling.hlsli. Offsets are byte offsets into the raw buffer at
// bufferIndex: per-cell {list offset, nominal count, padded count} (12 bytes), the cell lists (light indices, 4 bytes),
// the wide and global alias tables (16-byte entries) and the directional light indices. valid = 0 means no structures
// are published for this frame: consumers must not read the buffer.
struct LightSamplingConstants
{
    float gridOrigin[3];
    float cellSize;

    std::uint32_t gridDimensions[3];
    std::uint32_t cellCount;

    float inverseCellSize;
    float paddedMargin;
    std::uint32_t bufferIndex;
    std::uint32_t valid;

    std::uint32_t cellsOffset;
    std::uint32_t listsOffset;
    std::uint32_t wideOffset;
    std::uint32_t wideCount;

    std::uint32_t globalOffset;
    std::uint32_t globalCount;
    std::uint32_t directionalOffset;
    std::uint32_t directionalCount;

    std::uint32_t tableLightCount;
    std::uint32_t revisionLow;
    std::uint32_t revisionHigh;
    std::uint32_t padding;
};

static_assert(sizeof(LightSamplingConstants) == 96, "LightSamplingConstants must match LightSampling.hlsli.");

// GPUMaterial::lobeFlags: which optional OpenPBR lobes a material has (assets/Shaders/MaterialLighting.hlsli mirrors
// these values), so the BSDF skips a lobe entirely where its weight is 0.
namespace GpuMaterialLobeFlags
{
    inline constexpr unsigned int Coat = 1u;
    inline constexpr unsigned int Fuzz = 2u;
    inline constexpr unsigned int ThinFilm = 4u;
    inline constexpr unsigned int Anisotropy = 8u;
    inline constexpr unsigned int CoatFollowsBaseNormal = 16u;
    inline constexpr unsigned int PathTracedAO = 32u;
    // Silhouette parallax occlusion mapping: a parallax pixel whose relief point leaves the mesh across a silhouette edge
    // is discarded (SurfaceDetailSilhouette.hlsli).
    inline constexpr unsigned int ParallaxSilhouette = 64u;
    // Forward transparency F0: the material emits (emission row non-zero). Shaders test this bit before reading the
    // emission row, so materials without emission never add a term.
    inline constexpr unsigned int Emission = 128u;
    // Thin-walled translucency (P-13): a thin-walled, non-forward material with subsurface_weight > 0, a non-black
    // subsurface_color transmits diffusely through the sheet (GPUMaterial::subsurfaceTransmission), scaled by
    // (1 - metalness) per texel in the shaders. Shaders test this bit before reading that row.
    inline constexpr unsigned int Translucent = 256u;
    // The material has subsurface (subsurface_weight > 0 and no transmission): its diffuse color is the subsurface mix,
    // (1 - w) base color + GPUMaterial::subsurfaceReflection (MaterialSubsurfaceFrontColor in MaterialLighting.hlsli).
    inline constexpr unsigned int Subsurface = 512u;
    // Engine option: the subsurface color is also multiplied by the base color texture.
    inline constexpr unsigned int SubsurfaceTint = 1024u;
    // Layer maps: the material has a specular map, or a layered lobe it has reads a layer map or tint. Shaders test these bits
    // before loading GPUMaterial's layer-map row, so materials without maps read nothing new.
    inline constexpr unsigned int SpecularMap = 2048u;
    inline constexpr unsigned int LayerMaps = 4096u;
    // Vertex colors: the material uses the mesh's vertex color at all; one of its routes scales the coat, fuzz or specular
    // weight, which the G-buffer does not hold. Shaders test these before reading the routes (GpuMaterialLayerFlags).
    inline constexpr unsigned int VertexColor = 8192u;
    inline constexpr unsigned int VertexColorLobes = 16384u;
    // Surface accumulation (decal phase P0, stored for P4 wetness): the material's porosity as unorm8 in bits 24-31. Not a lobe:
    // shaders read it only through GPU_MATERIAL_POROSITY_SHIFT, and no lobe test includes these bits.
    inline constexpr unsigned int PorosityShift = 24u;
    inline constexpr unsigned int PorosityMask = 0xFFu << PorosityShift;
}

// GPUMaterial::layerFlags (assets/Shaders/MaterialLighting.hlsli mirrors these values). The other bits are spare.
namespace GpuMaterialLayerFlags
{
    // Engine options: the base color texture also multiplies coat_color / fuzz_color.
    inline constexpr unsigned int CoatTintByBaseTexture = 1u;
    inline constexpr unsigned int FuzzTintByBaseTexture = 2u;
    // Vertex colors: RGB tints the base color; then 4 bits per channel (R, G, B, A): its MaterialVertexColorRoute, and
    // whether it is inverted.
    inline constexpr unsigned int VertexColorTint = 4u;
    inline constexpr unsigned int VertexColorRouteShift = 3u;
    inline constexpr unsigned int VertexColorChannelBits = 4u;
    inline constexpr unsigned int VertexColorRouteMask = 7u;
    inline constexpr unsigned int VertexColorInvert = 8u;
    inline constexpr unsigned int VertexColorChannelsMask = 0xFFFFu << VertexColorRouteShift;
    // Parallax relief: MaterialWallTexture in bits 19-20 (SurfaceDetailWallWalk in SurfaceDetail.hlsli).
    inline constexpr unsigned int WallTextureShift = 19u;
    inline constexpr unsigned int WallTextureMask = 3u << WallTextureShift;
    // Decals (DC7): the material's decal groups (MaterialDecalGroup bits) in bits 21-28; a decal applies where its receiver mask
    // and these share a bit. Bit 29: the surface accepts accumulation (grime, soot, dust, wet; applied from phase P4).
    inline constexpr unsigned int DecalGroupShift = 21u;
    inline constexpr unsigned int DecalGroupMask = 0xFFu << DecalGroupShift;
    inline constexpr unsigned int AcceptsAccumulation = 1u << 29u;
}

// GPUMaterial::opacityFlags (masked materials; assets/Shaders/MaterialLighting.hlsli mirrors these values). Bits 0-2 hold
// MaterialOpacityMode (Opaque 0, Masked 1, Blend 2, Additive 3; 4 unused).
namespace GpuMaterialOpacityFlags
{
    inline constexpr unsigned int ModeMask = 7u;
    // Raster renders both faces (cull none, the shading frame flipped on back faces).
    inline constexpr unsigned int TwoSided = 8u;
    // AIR treats the surface as solid even where it is masked.
    inline constexpr unsigned int AirSolid = 16u;
    // Forward transparency: OpenPBR geometry_thin_walled.
    inline constexpr unsigned int ThinWalled = 32u;
    // Forward transparency: shadow mode Cutout (MaterialShadowMode).
    inline constexpr unsigned int ShadowCutout = 64u;
    // Forward transparency: pass order After upscaling (MaterialPassOrder).
    inline constexpr unsigned int AfterUpscaling = 128u;
    // Forward transparency F0 (decision D7): the material renders forward (MaterialRendersForward): not in the G-buffer,
    // and no ray hits it (MaterialAlphaTest.hlsli; its instances are traced as non-opaque).
    inline constexpr unsigned int Forward = 256u;
    // The material's texture coordinate transform is not the identity (GPUMaterial::uvTransform), so an alpha test loads
    // that row too (identity materials keep the single-row test).
    inline constexpr unsigned int UvTransform = 512u;
    // Forward transparency F3: thick transmission's thickness model is Sphere (MaterialRefractionModel; clear: Box).
    inline constexpr unsigned int RefractionSphere = 1024u;
    // Forward transparency (Josh 21:58Z): thick transmission refracts the screen copy (MaterialAssetData::screenRefraction).
    inline constexpr unsigned int ScreenRefraction = 2048u;
    // P-03: the path tracer traces this transmissive material (MaterialAssetData::pathTracedTransmission) when the project's
    // path-traced transparency is on; the forward layer then leaves it out.
    inline constexpr unsigned int PathTraced = 4096u;
    // Masked materials: MaterialDistantCutout in bits 13-14 (Triangle.hlsl MaskedFarCutoff).
    inline constexpr unsigned int DistantCutoutShift = 13u;
    inline constexpr unsigned int DistantCutoutMask = 3u << DistantCutoutShift;
}

// One material's OpenPBR Surface parameters as the shaders read them (assets/Shaders/MaterialLighting.hlsli), in
// 16-byte rows so the same layout also packs into a constant buffer. The authored parameters keep their OpenPBR
// meaning; dielectricF0, coatF0, coatInternalReflection and lobeFlags are derived (Renderer/OpenPBRMaterialParameters.h).
struct GPUMaterial
{
    unsigned int lobeFlags;
    float roughness;
    float ior;
    float metallic;

    float baseColor[3];
    unsigned int textureIndex;

    float specularColor[3];
    unsigned int roughnessTextureIndex;

    float coatColor[3];
    unsigned int metallicTextureIndex;

    float fuzzColor[3];
    unsigned int normalTextureIndex;

    unsigned int armTextureIndex;
    unsigned int preferARM;
    uint32_t aoTextureIndex;
    uint32_t surfaceDetailMode;

    uint32_t heightTextureIndex;
    float heightScale;
    float heightBias;
    float baseWeight;

    float diffuseRoughness;
    float specularWeight;
    float dielectricF0;
    float anisotropy;

    float anisotropyRotation;
    float coatWeight;
    float coatRoughness;
    float coatIor;

    float coatDarkening;
    float coatF0;
    float coatInternalReflection;
    float fuzzWeight;

    float fuzzRoughness;
    float thinFilmWeight;
    float thinFilmThickness;
    float thinFilmIor;

    float aoDiffuse;
    float aoSpecularWeight;
    // 1 in the table; the path tracer's surface builders replace it by the AO-to-diffuse factor (MaterialLighting.hlsli
    // OpenPBRApplyOcclusion).
    float diffuseOcclusion;
    // OpenPBR transmission_depth in centimetres (forward transparency F0; was reserved, 0).
    float transmissionDepth;

    // Masked materials (2026-12-03): one row holds everything an alpha test reads, so a ray's candidate test is a single
    // 16-byte load (MaterialAlphaTest.hlsli). opacityTextureIndex is UINT_MAX for none (opaque, or masked by
    // geometry_opacity alone).
    uint32_t opacityTextureIndex;
    float opacityCutoff;
    float geometryOpacity;
    uint32_t opacityFlags;

    // Forward transparency F0 (2026-12-04): OpenPBR transmission_color and transmission_weight.
    float transmissionColor[3];
    float transmissionWeight;

    // Emission (decision N2): emission_luminance (nits) x emission_color, and the emission color texture (UINT_MAX for
    // none) that multiplies it. Read only where lobeFlags has GpuMaterialLobeFlags::Emission.
    float emission[3];
    uint32_t emissionTextureIndex;

    // Engine extension: the texture coordinate transform, (tiling u, tiling v, offset u, offset v). Every texture of the
    // material is sampled at uv * tiling + offset; (1, 1, 0, 0) is the identity (MaterialUV in MaterialLighting.hlsli),
    // also the default of a value-initialized record.
    float uvTransform[4] = {1.0f, 1.0f, 0.0f, 0.0f};

    // Subsurface (P-13; read only where lobeFlags has GpuMaterialLobeFlags::Subsurface or Translucent), derived on the
    // CPU from OpenPBR subsurface_weight w, subsurface_color S and subsurface_scatter_anisotropy g (Material::WriteParameters):
    // the reflected subsurface albedo (thin-walled: w S (1 - g) / 2, otherwise w S) and w, which leaves (1 - w) of the base
    // color; then the transmitted albedo (thin-walled translucency: w S (1 + g) / 2, otherwise 0) and the subsurface color
    // texture (UINT_MAX for none). The path tracer's surface builders replace subsurfaceTransmission by its textured value.
    float subsurfaceReflection[3];
    float subsurfaceWeight;

    float subsurfaceTransmission[3];
    uint32_t subsurfaceTextureIndex = 0xFFFFFFFFu;

    // Layer maps (UINT_MAX for none), each multiplying its constants. Layers: R coat_weight, G coat_roughness, B fuzz_weight,
    // A thin_film_thickness. Specular: RGB specular_color (sRGB), A specular_weight. Anisotropy: RG the tangent-space
    // direction, B specular_roughness_anisotropy. Read only where lobeFlags has SpecularMap or LayerMaps.
    uint32_t layersTextureIndex = 0xFFFFFFFFu;
    uint32_t specularTextureIndex = 0xFFFFFFFFu;
    uint32_t anisotropyTextureIndex = 0xFFFFFFFFu;
    uint32_t layerFlags = 0u;
};

struct RayTracingInstanceData
{
    unsigned int vertexBufferIndex;
    unsigned int indexBufferIndex;
    unsigned int materialIndex;
    unsigned int vertexStride;

    unsigned int normalOffset;
    unsigned int uvOffset;
    unsigned int indexed;
    unsigned int tangentOffset;

    unsigned int triangleSlotBufferIndex;
    unsigned int triangleSlotOffset;
    unsigned int slotMaterialBufferIndex;
    unsigned int slotMaterialOffset;

    // Silhouette parallax occlusion mapping: the mesh's per-triangle silhouette edges
    // (Mesh::GetSilhouetteEdgeDescriptorIndex), or UINT_MAX for none.
    unsigned int silhouetteEdgeBufferIndex = 0xFFFFFFFFu;
    // Vertex colors: this instance's RGBA8 color stream (Mesh::GetVertexColorDescriptorIndex), or UINT_MAX for white.
    unsigned int vertexColorBufferIndex = 0xFFFFFFFFu;
    // Close-range displacement (§5.10): RayTracingDisplacedHeights when the vertices are a displaced ray tracing mesh's
    // (32 bytes: a PackedVertex and the height g its point represents, at byte 28), else 0.
    unsigned int displacement = 0;
    unsigned int padding = 0;
};
constexpr unsigned int RayTracingDisplacedHeights = 1u;

static_assert(sizeof(MaterialConstants) == 32);
static_assert(sizeof(Matrix4) == 64);
static_assert(sizeof(CameraConstants) == 432);
static_assert(sizeof(ObjectConstants) == 228);
static_assert(sizeof(ReconstructionConstants) == 96);
static_assert(offsetof(ReconstructionConstants, inverseViewProjection) == 0);
static_assert(offsetof(ReconstructionConstants, cameraPosition) == 64);
static_assert(offsetof(ReconstructionConstants, geometricNormalIndex) == 76);
static_assert(offsetof(ReconstructionConstants, motionIndex) == 80);
static_assert(offsetof(ReconstructionConstants, skyViewIndex) == 84);
static_assert(offsetof(ReconstructionConstants, backgroundEquirectIndex) == 88);
static_assert(offsetof(ReconstructionConstants, skyFrameInfoIndex) == 92);
static_assert(sizeof(GPUMaterial) == 304);
static_assert(offsetof(GPUMaterial, lobeFlags) == 0);
static_assert(offsetof(GPUMaterial, roughness) == 4);
static_assert(offsetof(GPUMaterial, ior) == 8);
static_assert(offsetof(GPUMaterial, metallic) == 12);
static_assert(offsetof(GPUMaterial, baseColor) == 16);
static_assert(offsetof(GPUMaterial, textureIndex) == 28);
static_assert(offsetof(GPUMaterial, specularColor) == 32);
static_assert(offsetof(GPUMaterial, roughnessTextureIndex) == 44);
static_assert(offsetof(GPUMaterial, coatColor) == 48);
static_assert(offsetof(GPUMaterial, metallicTextureIndex) == 60);
static_assert(offsetof(GPUMaterial, fuzzColor) == 64);
static_assert(offsetof(GPUMaterial, normalTextureIndex) == 76);
static_assert(offsetof(GPUMaterial, armTextureIndex) == 80);
static_assert(offsetof(GPUMaterial, preferARM) == 84);
static_assert(offsetof(GPUMaterial, aoTextureIndex) == 88);
static_assert(offsetof(GPUMaterial, surfaceDetailMode) == 92);
static_assert(offsetof(GPUMaterial, heightTextureIndex) == 96);
static_assert(offsetof(GPUMaterial, heightScale) == 100);
static_assert(offsetof(GPUMaterial, heightBias) == 104);
static_assert(offsetof(GPUMaterial, baseWeight) == 108);
static_assert(offsetof(GPUMaterial, diffuseRoughness) == 112);
static_assert(offsetof(GPUMaterial, specularWeight) == 116);
static_assert(offsetof(GPUMaterial, dielectricF0) == 120);
static_assert(offsetof(GPUMaterial, anisotropy) == 124);
static_assert(offsetof(GPUMaterial, anisotropyRotation) == 128);
static_assert(offsetof(GPUMaterial, coatWeight) == 132);
static_assert(offsetof(GPUMaterial, coatRoughness) == 136);
static_assert(offsetof(GPUMaterial, coatIor) == 140);
static_assert(offsetof(GPUMaterial, coatDarkening) == 144);
static_assert(offsetof(GPUMaterial, coatF0) == 148);
static_assert(offsetof(GPUMaterial, coatInternalReflection) == 152);
static_assert(offsetof(GPUMaterial, fuzzWeight) == 156);
static_assert(offsetof(GPUMaterial, fuzzRoughness) == 160);
static_assert(offsetof(GPUMaterial, thinFilmWeight) == 164);
static_assert(offsetof(GPUMaterial, thinFilmThickness) == 168);
static_assert(offsetof(GPUMaterial, thinFilmIor) == 172);
static_assert(offsetof(GPUMaterial, aoDiffuse) == 176);
static_assert(offsetof(GPUMaterial, aoSpecularWeight) == 180);
static_assert(offsetof(GPUMaterial, diffuseOcclusion) == 184);
static_assert(offsetof(GPUMaterial, transmissionDepth) == 188);
static_assert(offsetof(GPUMaterial, opacityTextureIndex) == 192);
static_assert(offsetof(GPUMaterial, opacityCutoff) == 196);
static_assert(offsetof(GPUMaterial, geometryOpacity) == 200);
static_assert(offsetof(GPUMaterial, opacityFlags) == 204);
static_assert(offsetof(GPUMaterial, transmissionColor) == 208);
static_assert(offsetof(GPUMaterial, transmissionWeight) == 220);
static_assert(offsetof(GPUMaterial, emission) == 224);
static_assert(offsetof(GPUMaterial, emissionTextureIndex) == 236);
static_assert(offsetof(GPUMaterial, uvTransform) == 240);
static_assert(offsetof(GPUMaterial, subsurfaceReflection) == 256);
static_assert(offsetof(GPUMaterial, subsurfaceWeight) == 268);
static_assert(offsetof(GPUMaterial, subsurfaceTransmission) == 272);
static_assert(offsetof(GPUMaterial, subsurfaceTextureIndex) == 284);
static_assert(offsetof(GPUMaterial, layersTextureIndex) == 288);
static_assert(offsetof(GPUMaterial, specularTextureIndex) == 292);
static_assert(offsetof(GPUMaterial, anisotropyTextureIndex) == 296);
static_assert(offsetof(GPUMaterial, layerFlags) == 300);
static_assert(sizeof(ShadowConstants) == 576);
static_assert(sizeof(GPULight) == 64);
static_assert(offsetof(GPULight, direction) == 16);
static_assert(offsetof(GPULight, radiance) == 32);
static_assert(offsetof(GPULight, cosInnerCone) == 48);
static_assert(offsetof(GPULight, type) == 12);
static_assert(offsetof(GPULight, range) == 28);
static_assert(offsetof(GPULight, cosOuterCone) == 44);
static_assert(sizeof(SceneLightConstants) == 16);
static_assert(sizeof(ReflectionConstants) == 176);
static_assert(sizeof(RayTracingInstanceData) == 64);
static_assert(offsetof(RayTracingInstanceData, silhouetteEdgeBufferIndex) == 48);
static_assert(offsetof(RayTracingInstanceData, vertexColorBufferIndex) == 52);
static_assert(offsetof(RayTracingInstanceData, triangleSlotBufferIndex) == 32);
static_assert(offsetof(RayTracingInstanceData, slotMaterialBufferIndex) == 40);
static_assert(offsetof(GIConstants, importanceConditionalCDFIndex) == 112);
static_assert(sizeof(GIConstants) == 160);
static_assert(sizeof(AOConstants) == 112);
