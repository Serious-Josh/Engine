// Forward transparency F1 (build/transparency/Forward_Transparency_Design.md §5, §7): the forward pass's shaders.
//
// PSForward shades one transparent fragment (Blend coverage, thin or thick transmission, or Additive) and writes, with dual-source
// blending (SrcBlend ONE, DestBlend SRC1_COLOR), src0 = the premultiplied radiance it sends toward the camera and src1 = the RGB
// transmittance of what lies behind it. The pass draws after the fog composite into the fogged scene color, so each fragment carries
// the fog between the camera and itself (in-scatter I, transmittance tau): src0 = tau R + (1 - T) I, src1 = T, which leaves
// I + tau R + T tau (background from the fragment on) for any RGB T (§5). Deterministic except F3's diffuse ray (below).
//
// Lighting (§7.1): the sun with one inline shadow ray (alpha test and opacity micromaps, SCENE_RAY_MASK, so no transparent occludes),
// the table Lights from this frame's screen-tile lists (unshadowed), the environment's irradiance and prefiltered radiance, and the
// material's emission.
//
// CSForwardLightTiles builds the tile lists before the draws: for each ForwardTileSize x ForwardTileSize tile of render pixels, the
// table Lights that can reach anything in front of the tile's farthest opaque depth (EditorMist.hlsl CSHazeLampTiles' test, so the
// list is conservative for every transparent in front of the opaque scene).
//
// The vertex shader is Triangle.hlsl's VSMain (root parameters 0-2 as the G-buffer's), compiled from that file.
//
// F2 (design §6) adds two entry points that shade the same fragment without its light:
// - PSForwardLayerOpacity (DLSS Ray Reconstruction's transparency layer, option (a)): the fragment's opacity 1 - T into render target
//   0 (opacity blend, so the layer accumulates 1 - product of T) and its motion into render target 1, the layer's motion vectors.
//   The layer's color is PSForward drawn into a target that starts black.
// - PSForwardMotion (Super Resolution frames): the fragment's motion into render target 0, a copy of DLSS's motion vectors, where it
//   hides most of what is behind it (opacity, 1 - mean T, above forwardMotionThreshold).
// The motion targets blend straight-alpha "over" with alpha 1 (write) or 0 (keep): render-target writes land in draw order, so the
// last writer, the front-most fragment (the draws go back to front), wins.
//
// F3 (design §7.1, §7.3), glass quality:
// - PSForwardFrontDepth writes each transparent fragment's depth into an R32F target with MIN blending before the light draws, so a
//   fragment knows whether it is the front layer (the nearest transparent at its pixel).
// - Path Tracing: the front layer of smooth glass (roughness below forwardMirrorRoughness) traces one mirror ray (opaque scene only),
//   and the front layer's diffuse base traces one cosine-distributed ray, a new direction every frame for Ray Reconstruction to
//   average (Josh 10:29Z). The mirror ray's hit is lit directly (emission, the sun with a shadow ray, the table Lights) plus one
//   ray along its normal for the indirect light; the diffuse ray's hit, and that indirect
//   ray's, take the SHARC radiance cache's outgoing radiance (interpolated between voxel centres, so no voxel blocks show) plus
//   their emission, or, where the cache has no entry, their emission plus their base color times the environment's irradiance; a
//   miss takes the environment. Deeper layers and Ray Tracing (no cache) keep the environment.
// - Thick transmission offsets the background lookup along the refracted ray by the material's thickness model (Box: a slab as thick
//   as the object's smallest extent; Sphere: a ball that wide) and takes Beer-Lambert over that path; frosted transmission (roughness
//   at or above forwardFrostedRoughness, thin or thick) reads a blurred level by roughness. The background is a copy of the color
//   taken just before the refracting draw (CSForwardColorDownsample builds its levels), so the transparents behind it are in it; a
//   refracted fragment sends T times the copy in src0 and lets only its uncovered part through src1.

#include "SceneDepth.hlsli"
#include "ColorSpace.hlsli"
#include "Triangle.hlsl"
#include "SceneLights.hlsli"
#include "SceneRayMask.hlsli"
#include "MaterialAlphaTest.hlsli"
#include "RayCone.hlsli"
#include "HazeVisibility.hlsli"
// Decal phase P1: the Glass tier on each fragment (ForwardShade).
#include "SurfaceAccumulation.hlsli"
// F3: PSForward's SHARC twin (ForwardTransparencySharc.hlsl) defines FORWARD_TRANSPARENCY_SHARC 1 and compiles with native 16-bit
// types, which NVIDIA's headers need (ShaderCompiler::UsesNative16BitTypes). This file compiles without them, and without the headers,
// which are optional: its SHARC lookup always misses.
#ifndef FORWARD_TRANSPARENCY_SHARC
#define FORWARD_TRANSPARENCY_SHARC 0
#endif

#if FORWARD_TRANSPARENCY_SHARC
#include "SharcNvCommon.hlsli"
#endif

// ForwardTransparencyPass.h ForwardTransparencyConstants.
cbuffer ForwardTransparencyConstants : register(b4)
{
    // The render camera (jittered, as the draws), for the tile lists' rays.
    row_major float4x4 forwardInverseViewProjection;

    float3 forwardCameraPosition;
    uint forwardFlags;

    float3 forwardSunDirectionToLight;
    uint forwardTileListIndex;

    float3 forwardSunRadiance;
    uint forwardSceneLightBufferIndex;

    uint forwardSceneLightCount;
    uint forwardTilesX;
    uint forwardDepthIndex;
    float forwardEmissionScale;

    uint forwardEnvironmentIndex;
    uint forwardIrradianceIndex;
    uint forwardBrdfLutIndex;
    uint forwardAerialVolumeIndex;

    uint2 forwardRenderSize;
    uint forwardAerialSlices;
    uint forwardAerialTiles;

    float forwardAerialMaxDistance;
    uint forwardHazeIndex;
    float forwardHazeNear;
    float forwardHazeLogPerSlice;

    uint3 forwardHazeSize;
    uint forwardTopLevelValid;

    // F2: PSForwardMotion's opacity threshold.
    float forwardMotionThreshold;
    // F3: the front-layer depth (FORWARD_FRONT_DEPTH), the mirror ray's roughness limit and the scene color's level count.
    uint forwardFrontDepthIndex;
    float forwardMirrorRoughness;
    uint forwardSceneColorLevels;

    // F3: the scene color's levels (FORWARD_REFRACTION; level 0 the copy, each next half the size) and the frosted roughness.
    uint4 forwardSceneColorIndices;
    uint2 forwardSceneColorIndicesHigh;
    float forwardFrostedRoughness;
    uint forwardFrameIndex;

    // F3: the SHARC radiance cache this frame (FORWARD_SHARC; SharcNvConstants' read fields).
    uint forwardSharcHashEntriesIndex;
    uint forwardSharcAccumulationIndex;
    uint forwardSharcResolvedIndex;
    uint forwardSharcCapacity;

    float3 forwardSharcCameraPosition;
    float forwardSharcSceneScale;

    float forwardSharcRadianceScale;
    // The SHARC stable buffer (FORWARD_STABLE_CACHE; SharcNvResolve.hlsl SharcNvResolveStable).
    uint forwardSharcStableIndex;
    // Glass diffuse smoothing's excess store (ForwardOutlierInput): the previous frame's (SRV) and this frame's (UAV).
    uint forwardDiffusePreviousExcessIndex;
    uint forwardDiffuseExcessUAV;

    // Glass diffuse smoothing (FORWARD_DIFFUSE_SMOOTHED; ForwardDiffuseHistory): the previous frame's color and position histories
    // (SRVs) and this frame's (UAVs).
    uint forwardDiffusePreviousColorIndex;
    uint forwardDiffusePreviousPositionIndex;
    uint forwardDiffuseColorUAV;
    uint forwardDiffusePositionUAV;

    // The frame's haze visibility volume (HazeVisibility.hlsli), or 0xFFFFFFFF: the air is open everywhere.
    uint forwardHazeVisibilityIndex;
    // Decal phase P1 (former padding): the decal tables' frame element (SurfaceAccumulation.hlsli), or 0xFFFFFFFF.
    uint forwardDecalFrameIndex;
    uint2 forwardHazeVisibilityPadding;
}

// Per draw: the object's thickness for thick (not thin-walled) transmission's Beer-Lambert (metres).
cbuffer ForwardDrawConstants : register(b5)
{
    float forwardThickness;
    uint forwardDrawPadding;
}

RaytracingAccelerationStructure forwardScene : register(t0);
SamplerState forwardLinearClamp : register(s1);

static const uint FORWARD_SUN_SHADOW = 1u;
static const uint FORWARD_TILE_LISTS = 2u;
static const uint FORWARD_AERIAL = 4u;
static const uint FORWARD_HAZE = 8u;
static const uint FORWARD_ENVIRONMENT = 16u;
// F3.
static const uint FORWARD_SHARC = 32u;
static const uint FORWARD_MIRROR = 64u;
static const uint FORWARD_DIFFUSE_RAY = 128u;
static const uint FORWARD_REFRACTION = 256u;
static const uint FORWARD_FRONT_DEPTH = 512u;
// F4: mirror hits outside the tile lists take the whole Light table rather than the cache.
static const uint FORWARD_MIRROR_ALL_LIGHTS = 1024u;
// Glass noise: cache reads prefer each entry's stable value (ForwardSharcRadiance).
static const uint FORWARD_STABLE_CACHE = 2048u;
// Glass noise: the front layer's diffuse irradiance is a per-pixel running mean (ForwardDiffuseHistory).
static const uint FORWARD_DIFFUSE_SMOOTHED = 4096u;
// Glass noise (20:14Z): the mirror ray's hit reads the cache (ForwardLitHitRadiance). Set only with FORWARD_SHARC's cache bound.
static const uint FORWARD_MIRROR_CACHE_LIGHTING = 8192u;
// Glass noise (Josh 20:58Z): the mirror hit is lit by its Lights and the sun plus an environment fill, no cache (the default).
static const uint FORWARD_MIRROR_DIRECT = 16384u;
// The roughness at which the frosted blur level starts (the frosted line until 2026-12-05 20:58Z).
static const float ForwardFrostedBlurStart = 0.05f;
// Glass noise measurement (ENGINE_FORWARD_MIRROR_TERMS=nolist): the mirror hit without the table Lights.
static const uint FORWARD_MIRROR_NO_LIGHTS = 32768u;
// Glass noise measurement (ENGINE_FORWARD_OUTLIER=0): the running means take samples as they come (ForwardOutlierInput off).
static const uint FORWARD_NO_OUTLIER = 65536u;
// Josh 21:58Z (compromise until path-traced transparency): every thick glass refracts, not only GPU_MATERIAL_OPACITY_SCREEN_REFRACTION
// materials; frosted glass traces the glass diffuse ray too. Both off by default.
static const uint FORWARD_THICK_REFRACTION = 131072u;
static const uint FORWARD_FROSTED_DIFFUSE_RAY = 262144u;
// Glass cost (Josh 2026-12-06, Control-style few Lights at reflection hits): CSForwardLightTiles orders each tile's list by
// ForwardTileLightImportance (strongest first) and mirror hits take only its first ForwardMirrorStrongLights.
static const uint FORWARD_MIRROR_STRONG_LIGHTS = 524288u;
static const uint ForwardMirrorStrongLights = 8u;

static const uint ForwardTileSize = 16;
static const uint ForwardTileCapacity = 255;
static const uint ForwardTileBytes = (1 + ForwardTileCapacity) * 4;
static const uint ForwardTileOverflow = 0xFFFFFFFFu;

// ------------------------------------------------------------------------------------------------------------------ the tile lists

groupshared uint g_forwardTileEnd;
groupshared uint g_forwardMask[2];
groupshared uint g_forwardCount;
// FORWARD_MIRROR_STRONG_LIGHTS: the listed Lights and their importance, for the ordering pass.
groupshared uint g_forwardSortIndex[255];
groupshared float g_forwardSortKey[255];

// The front depth target keeps the smallest value (MIN blending) and is cleared to 1; scene depth is largest at the front.
float ForwardFrontOrder(float depth)
{
    return -depth;
}

float3 ForwardWorldAt(float2 clip, float depth)
{
    const float4 world = mul(forwardInverseViewProjection, float4(clip, depth, 1.0f));
    return world.xyz / world.w;
}

// The camera ray through render-image uv (not normalized).
float3 ForwardTileRay(float2 uv)
{
    return ForwardWorldAt(float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f), SCENE_DEPTH_FAR) - forwardCameraPosition;
}

float3 ForwardTilePlane(float3 a, float3 b, float3 inside)
{
    const float3 normal = normalize(cross(a, b));
    return dot(normal, inside) < 0.0f ? -normal : normal;
}

// EditorMist.hlsl HazeLampTouchesTile: whether a Light can reach anything inside the tile's side planes nearer than tileEnd.
bool ForwardLightTouchesTile(GPULight light, float3 left, float3 right, float3 top, float3 bottom, float tileEnd)
{
    if(light.type == SCENE_LIGHT_DIRECTIONAL)
    {
        return true;
    }

    float3 centre = light.position;
    float radius = SceneLightReach(light);
    const float axisLength = length(light.direction);

    if(light.type == SCENE_LIGHT_SPOT && light.cosOuterCone > 0.0f && axisLength > 0.0f)
    {
        const float3 axis = light.direction / axisLength;
        const float cosine = min(light.cosOuterCone, 1.0f);

        if(cosine >= 0.70710678f)
        {
            const float reach = radius / (2.0f * cosine);
            centre += axis * reach;
            radius = reach;
        }
        else
        {
            centre += axis * (radius * cosine);
            radius *= sqrt(1.0f - cosine * cosine);
        }
    }

    radius = radius * 1.01f + 0.01f;
    const float3 relative = centre - forwardCameraPosition;
    return !(dot(left, relative) < -radius) && !(dot(right, relative) < -radius) && !(dot(top, relative) < -radius) &&
        !(dot(bottom, relative) < -radius) && !(length(relative) - radius > tileEnd);
}

// Glass cost: how much a Light can give the tile: its radiance's luminance over the squared distance from the tile's centre ray
// (camera to tileEnd), zero beyond its range; directional Lights first. Cones are ignored (an estimate for ordering only).
float ForwardTileLightImportance(GPULight light, float3 rayDirection, float tileEnd)
{
    if(light.type == SCENE_LIGHT_DIRECTIONAL)
    {
        return 3.0e38f;
    }

    const float3 relative = light.position - forwardCameraPosition;
    const float along = clamp(dot(relative, rayDirection), 0.0f, tileEnd);
    const float3 offset = relative - rayDirection * along;
    const float distanceSquared = max(dot(offset, offset), 1.0e-4f);
    const float range = SceneLightReach(light);
    // Area lights (A4): an Area Light's radiance is per unit area; its on-axis intensity is L * A (cosInnerCone).
    const float intensity = dot(light.radiance, WorkingLuminanceWeights) * (light.type == SCENE_LIGHT_AREA ? light.cosInnerCone : 1.0f);
    return distanceSquared < range * range ? intensity / distanceSquared : 0.0f;
}

// One 8 x 8 group per 16 x 16 tile: each thread takes the farthest of its 2 x 2 pixels, then the group lists the Lights 64 at a
// time (CSHazeLampTiles' slots: ascending table order). With FORWARD_MIRROR_STRONG_LIGHTS the list is then reordered strongest
// first (ties in table order).
[numthreads(8, 8, 1)]
void CSForwardLightTiles(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID, uint threadIndex : SV_GroupIndex)
{
    if(threadIndex == 0)
    {
        g_forwardTileEnd = 0;
        g_forwardCount = 0;
        g_forwardMask[0] = 0;
        g_forwardMask[1] = 0;
    }

    GroupMemoryBarrierWithGroupSync();
    Texture2D<float> depthTexture = ResourceDescriptorHeap[forwardDepthIndex];
    float farthest = 0.0f;

    for(uint corner = 0; corner < 4; ++corner)
    {
        const uint2 pixel = group.xy * ForwardTileSize + thread.xy * 2 + uint2(corner & 1u, corner >> 1);

        if(all(pixel < forwardRenderSize))
        {
            const float depth = depthTexture.Load(int3(pixel, 0));
            const float2 uv = (float2(pixel) + 0.5f) / float2(forwardRenderSize);
            const float2 clip = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
            // The sky: the far plane.
            farthest = max(farthest, length(ForwardWorldAt(clip, SceneDepthIsSurface(depth) ? depth : SCENE_DEPTH_FAR) - forwardCameraPosition));
        }
    }

    InterlockedMax(g_forwardTileEnd, asuint(farthest));

    const float2 low = float2(group.xy * ForwardTileSize) / float2(forwardRenderSize);
    const float2 high = float2(min((group.xy + 1) * ForwardTileSize, forwardRenderSize)) / float2(forwardRenderSize);
    const float3 inside = ForwardTileRay(0.5f * (low + high));
    const float3 lowLow = ForwardTileRay(low);
    const float3 highLow = ForwardTileRay(float2(high.x, low.y));
    const float3 lowHigh = ForwardTileRay(float2(low.x, high.y));
    const float3 highHigh = ForwardTileRay(high);
    const float3 left = ForwardTilePlane(lowLow, lowHigh, inside);
    const float3 right = ForwardTilePlane(highLow, highHigh, inside);
    const float3 top = ForwardTilePlane(lowLow, highLow, inside);
    const float3 bottom = ForwardTilePlane(lowHigh, highHigh, inside);
    RWByteAddressBuffer lists = ResourceDescriptorHeap[forwardTileListIndex];
    const uint tileBase = (group.x + forwardTilesX * group.y) * ForwardTileBytes;
    GroupMemoryBarrierWithGroupSync();
    const float tileEnd = asfloat(g_forwardTileEnd) * 1.001f + 0.01f;
    const uint count = forwardSceneLightCount;

    for(uint chunk = 0; chunk < count; chunk += 64)
    {
        const uint index = chunk + threadIndex;
        const bool touches = index < count &&
            ForwardLightTouchesTile(SceneLightLoad(forwardSceneLightBufferIndex, index), left, right, top, bottom, tileEnd);

        if(touches)
        {
            InterlockedOr(g_forwardMask[threadIndex / 32], 1u << (threadIndex % 32));
        }

        GroupMemoryBarrierWithGroupSync();
        const uint mask0 = g_forwardMask[0];
        const uint mask1 = g_forwardMask[1];
        const uint below = threadIndex < 32 ? countbits(mask0 & ((1u << threadIndex) - 1u)) :
            countbits(mask0) + countbits(mask1 & ((1u << (threadIndex - 32)) - 1u));
        const uint slot = g_forwardCount + below;

        if(touches && slot < ForwardTileCapacity)
        {
            lists.Store(tileBase + 4 + slot * 4, index);
        }

        GroupMemoryBarrierWithGroupSync();

        if(threadIndex == 0)
        {
            g_forwardCount += countbits(mask0) + countbits(mask1);
            g_forwardMask[0] = 0;
            g_forwardMask[1] = 0;
        }

        GroupMemoryBarrierWithGroupSync();
    }

    if(threadIndex == 0)
    {
        lists.Store(tileBase, g_forwardCount <= ForwardTileCapacity ? g_forwardCount : ForwardTileOverflow);
    }

    const uint listed = g_forwardCount;

    if((forwardFlags & FORWARD_MIRROR_STRONG_LIGHTS) != 0u && listed > 1u && listed <= ForwardTileCapacity)
    {
        const float3 rayDirection = normalize(inside);
        DeviceMemoryBarrierWithGroupSync();

        for(uint slot = threadIndex; slot < listed; slot += 64)
        {
            const uint index = lists.Load(tileBase + 4 + slot * 4);
            g_forwardSortIndex[slot] = index;
            g_forwardSortKey[slot] = ForwardTileLightImportance(SceneLightLoad(forwardSceneLightBufferIndex, index), rayDirection,
                tileEnd);
        }

        GroupMemoryBarrierWithGroupSync();

        for(uint slot = threadIndex; slot < listed; slot += 64)
        {
            const float key = g_forwardSortKey[slot];
            uint rank = 0;

            for(uint other = 0; other < listed; ++other)
            {
                const float otherKey = g_forwardSortKey[other];
                rank += otherKey > key || (otherKey == key && other < slot) ? 1u : 0u;
            }

            lists.Store(tileBase + 4 + rank * 4, g_forwardSortIndex[slot]);
        }
    }
}

// ------------------------------------------------------------------------------------------------------------------ the fragment

struct ForwardOutput
{
    float4 radiance : SV_Target0;
    float4 transmittance : SV_Target1;
};

// The surface a fragment shades.
struct ForwardSurface
{
    float3 position;
    float3 normal;
    float3 viewDirection;
    float3 baseColor;
    float roughness;
    float metallic;
    float3 specularF0;
};

// The sun's visibility at the fragment: one ray toward it through the opaque scene (masked surfaces cut out, no transparents).
float ForwardSunVisibility(float3 position, float3 normal, float3 directionToSun)
{
    if((forwardFlags & FORWARD_SUN_SHADOW) == 0u || instanceDataIndex == 0xFFFFFFFFu)
    {
        return 1.0f;
    }

    RayDesc ray;
    // Off the surface along its normal on the sun's side (a transparent is not in the opaque scene, so this only avoids the
    // opaque surfaces it may touch).
    ray.Origin = position + normal * (dot(normal, directionToSun) >= 0.0f ? 1.0e-3f : -1.0e-3f) * max(1.0f, length(position) * 1.0e-4f);
    ray.Direction = directionToSun;
    ray.TMin = 0.0f;
    ray.TMax = 1.0e6f;
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | PTS_RQ_SKIP_PROCEDURAL> query;
    // F4 Cutout shadows: the shadow ray mask and alpha test, so Cutout transparents shadow the sun too.
    query.TraceRayInline(forwardScene, RAY_FLAG_NONE, SHADOW_RAY_MASK, ray);
    MATERIAL_ALPHA_TEST_PROCEED_SHADOW(query, instanceDataIndex, materialBufferIndex)
    return query.CommittedStatus() == COMMITTED_NOTHING ? 1.0f : 0.0f;
}

#if FORWARD_TRANSPARENCY_SHARC
// Glass noise: the entry's stable value (FORWARD_STABLE_CACHE), a running mean of its resolved radiance over more frames than the
// resolved value covers (SharcNvResolve.hlsl SharcNvResolveStable). False without the flag, without the entry, or while the slot's
// stable value belongs to another key or has not started (the caller reads the resolved value instead).
bool ForwardSharcStableRadiance(SharcParameters parameters, SharcHitData hit, out float3 radiance)
{
    radiance = float3(0.0f, 0.0f, 0.0f);

    if((forwardFlags & FORWARD_STABLE_CACHE) == 0u || forwardSharcStableIndex == 0u)
    {
        return false;
    }

    const HashGridKey key = HashGridComputeSpatialHash(hit.positionWorld, hit.normalWorld, parameters.hashGridParameters);
    const uint baseSlot = HashGridGetBaseSlot(key, parameters.hashGridData.capacity);
    HashGridIndex index;
    uint bucketOffset;

    if(!HashGridFind(parameters.hashGridData, key, baseSlot, HASH_GRID_HASH_MAP_BUCKET_SIZE, index, bucketOffset))
    {
        return false;
    }

    RWStructuredBuffer<uint4> stable = ResourceDescriptorHeap[forwardSharcStableIndex];
    const uint4 stored = stable[index];

    if((stored.y >> 16) == 0u || stored.z != uint(key) || stored.w != uint(key >> 32))
    {
        return false;
    }

    radiance = float3(f16tof32(stored.x), f16tof32(stored.x >> 16), f16tof32(stored.y));
    return all(isfinite(radiance));
}
#endif

// F3: the SHARC cache's outgoing radiance at an opaque hit (position, geometric normal facing the ray), interpolated between the
// centres of the 2 x 2 x 2 voxels around the position at its grid level (trilinear; voxels without an entry drop out and the rest
// are renormalized), so the cache's voxels never show as blocks; false without any entry.
bool ForwardSharcRadiance(float3 position, float3 normal, out float3 radiance)
{
    radiance = float3(0.0f, 0.0f, 0.0f);

#if FORWARD_TRANSPARENCY_SHARC
    if((forwardFlags & FORWARD_SHARC) == 0u)
    {
        return false;
    }

    SharcNvConstants constants = (SharcNvConstants)0;
    constants.hashEntriesIndex = forwardSharcHashEntriesIndex;
    constants.accumulationIndex = forwardSharcAccumulationIndex;
    constants.resolvedIndex = forwardSharcResolvedIndex;
    constants.capacity = forwardSharcCapacity;
    constants.cameraPosition = forwardSharcCameraPosition;
    constants.sceneScale = forwardSharcSceneScale;
    constants.radianceScale = forwardSharcRadianceScale;
    const SharcParameters parameters = SharcNvParameters(constants);
    const HashGridParameters grid = SharcNvGridParameters(constants);

    // NVIDIA's quantization (HashGridCalculatePositionLogWithVoxelSize): floor((position + bias) / voxel size) at the level of the
    // biased position. The corners are voxel centres, given back without the bias the lookup adds.
    const float3 biased = position + HASH_GRID_POSITION_BIAS;
    const float voxelSize = HashGridGetVoxelSize(HashGridGetLevel(biased, grid), grid);
    const float3 scaled = biased / voxelSize - 0.5f;
    const float3 base = floor(scaled);
    const float3 fraction = scaled - base;
    float3 sum = float3(0.0f, 0.0f, 0.0f);
    float weightSum = 0.0f;

    for(uint corner = 0; corner < 8u; ++corner)
    {
        const float3 offset = float3(corner & 1u, (corner >> 1) & 1u, corner >> 2);
        const float3 axisWeights = lerp(1.0f - fraction, fraction, offset);
        const float weight = axisWeights.x * axisWeights.y * axisWeights.z;

        if(weight <= 0.0f)
        {
            continue;
        }

        SharcHitData hit;
        hit.positionWorld = (base + offset + 0.5f) * voxelSize - HASH_GRID_POSITION_BIAS;
        hit.normalWorld = normal;
        float3 cached;

        if(ForwardSharcStableRadiance(parameters, hit, cached) ||
            (SharcGetCachedRadiance(parameters, hit, cached, false) && all(isfinite(cached))))
        {
            sum += weight * cached;
            weightSum += weight;
        }
    }

    if(weightSum <= 1.0e-4f)
    {
        return false;
    }

    radiance = sum / weightSum;
    return true;
#else
    return false;
#endif
}

// F3: the environment's radiance along a direction at a roughness mip (black without the environment).
float3 ForwardEnvironmentRadiance(float3 direction, float mip)
{
    if((forwardFlags & FORWARD_ENVIRONMENT) == 0u)
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    TextureCube<float4> environment = ResourceDescriptorHeap[forwardEnvironmentIndex];
    return environment.SampleLevel(forwardLinearClamp, direction, mip).rgb;
}

// F3: the environment's irradiance around a normal (black without the environment).
float3 ForwardEnvironmentIrradiance(float3 normal)
{
    if((forwardFlags & FORWARD_ENVIRONMENT) == 0u)
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    TextureCube<float4> irradiance = ResourceDescriptorHeap[forwardIrradianceIndex];
    return irradiance.SampleLevel(forwardLinearClamp, normal, 0.0f).rgb;
}

// F3: an opaque surface a ray reached.
struct ForwardHit
{
    bool valid;
    float3 position;
    // The geometric normal, facing the ray.
    float3 normal;
    float3 emission;
    // The diffuse albedo (base color without the metallic share).
    float3 albedo;
};

// F3: one ray through the opaque scene (masked surfaces cut out, no transparents).
ForwardHit ForwardTraceOpaque(float3 origin, float3 direction)
{
    ForwardHit result = (ForwardHit)0;
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.0f;
    ray.TMax = 1.0e6f;
    RayQuery<RAY_FLAG_NONE | PTS_RQ_SKIP_PROCEDURAL> query;
    query.TraceRayInline(forwardScene, RAY_FLAG_NONE, SCENE_RAY_MASK, ray);
    MATERIAL_ALPHA_TEST_PROCEED(query, instanceDataIndex, materialBufferIndex)

    if(query.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
    {
        return result;
    }

    result.valid = true;
    StructuredBuffer<RayTracingInstanceData> instances = ResourceDescriptorHeap[instanceDataIndex];
    const RayTracingInstanceData instance = instances[query.CommittedInstanceID()];
    const uint primitive = COMMITTED_TRIANGLE_INDEX(query);
    uint3 indices = uint3(primitive * 3u, primitive * 3u + 1u, primitive * 3u + 2u);

    if(instance.indexed != 0u)
    {
        ByteAddressBuffer indexBuffer = ResourceDescriptorHeap[NonUniformResourceIndex(instance.indexBufferIndex)];
        indices = indexBuffer.Load3(primitive * 3u * 4u);
    }

    ByteAddressBuffer vertexBuffer = ResourceDescriptorHeap[NonUniformResourceIndex(instance.vertexBufferIndex)];
    const float3 position0 = asfloat(vertexBuffer.Load3(indices.x * instance.vertexStride));
    const float3 position1 = asfloat(vertexBuffer.Load3(indices.y * instance.vertexStride));
    const float3 position2 = asfloat(vertexBuffer.Load3(indices.z * instance.vertexStride));
    // Normals use the inverse transpose of object-to-world (row vector times world-to-object), as PathTraceClosestHitBody does.
    float3 normal = mul(cross(position1 - position0, position2 - position0), (float3x3)query.CommittedWorldToObject3x4());
    const float lengthSquared = dot(normal, normal);
    normal = lengthSquared > 1.0e-30f && isfinite(lengthSquared) ? normal * rsqrt(lengthSquared) : -direction;
    result.normal = dot(normal, direction) > 0.0f ? -normal : normal;
    result.position = origin + direction * query.CommittedRayT();

    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    uint materialCount;
    uint materialStride;
    materials.GetDimensions(materialCount, materialStride);
    const uint hitMaterial = ResolveHitMaterial(instance, primitive);
    result.emission = float3(0.0f, 0.0f, 0.0f);
    result.albedo = float3(0.5f, 0.5f, 0.5f);

    if(hitMaterial < materialCount)
    {
        result.emission = max(materials[hitMaterial].emission, 0.0f) * forwardEmissionScale;
        result.albedo = saturate(materials[hitMaterial].baseColor) * (1.0f - saturate(materials[hitMaterial].metallic));
    }

    return result;
}

// F3: a cosine-distributed direction around `normal` for a pixel and frame (PCG hash of both; a new direction every frame).
uint ForwardHash(uint value)
{
    const uint state = value * 747796405u + 2891336453u;
    const uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

float3 ForwardCosineDirection(float3 normal, uint2 pixel, uint frame)
{
    const uint seed = ForwardHash(pixel.x + ForwardHash(pixel.y + ForwardHash(frame)));
    const float u1 = float(seed & 0xFFFFu) / 65536.0f;
    const float u2 = float(ForwardHash(seed) & 0xFFFFu) / 65536.0f;
    const float radius = sqrt(u1);
    const float angle = 2.0f * PI * u2;
    // A frame around the normal (Duff et al. 2017).
    const float side = normal.z >= 0.0f ? 1.0f : -1.0f;
    const float a = -1.0f / (side + normal.z);
    const float b = normal.x * normal.y * a;
    const float3 tangent = float3(1.0f + side * normal.x * normal.x * a, side * b, -side * normal.x);
    const float3 bitangent = float3(b, side + normal.y * normal.y * a, -normal.y);
    return normalize(radius * cos(angle) * tangent + radius * sin(angle) * bitangent + sqrt(max(1.0f - u1, 0.0f)) * normal);
}

// Glass noise (Josh 21:27Z: specks stayed in the smoothed refraction and on the frosted doors): outlier-aware input for the running
// means. A sample brighter than ForwardOutlierScale times the reference (the history's mean, and for the refraction also the
// neighbours' mean) keeps only the reference's share; the rest goes into an excess store that feeds back 1/ForwardExcessFrames of
// itself each frame. So a single spike is spread over many frames instead of showing as a speck for the mean's whole window, and
// no energy is lost (the excess is released, not dropped; only a disocclusion discards it). Ordinary samples pass unchanged, and a
// lasting brighter value is reached as the mean, and with it the cap, rises.
static const float ForwardOutlierScale = 4.0f;
static const float ForwardExcessFrames = 8.0f;

float3 ForwardOutlierInput(float3 sample, float reference, inout float3 excess)
{
    if((forwardFlags & FORWARD_NO_OUTLIER) != 0u)
    {
        excess = float3(0.0f, 0.0f, 0.0f);
        return sample;
    }

    const float3 release = excess / ForwardExcessFrames;
    excess -= release;
    float3 input = sample + release;
    const float cap = ForwardOutlierScale * max(reference, 0.0f) + 1.0e-4f;
    const float luminance = dot(input, WorkingLuminanceWeights);

    if(reference > 0.0f && luminance > cap)
    {
        const float3 kept = input * (cap / luminance);
        excess += input - kept;
        input = kept;
    }

    return input;
}

// Glass noise (19:42Z, "Glass diffuse: smoothed"): the front layer's diffuse irradiance (one cosine ray per pixel and frame) as a
// running mean over up to ForwardDiffuseHistoryFrames frames, kept per pixel by the front-layer fragments themselves (the glass is
// not in the G-buffer): color history (rgb mean irradiance, a frames) and position history (xyz the fragment's world position, w
// the frame it was written). The previous frame's mean is fetched at the fragment's previous screen position (its previous clip
// position, so camera and object motion are followed) from the bilinear taps whose stored position lies within 1% of the distance
// (+2 cm) of this fragment and that were written the previous frame; none restarts the mean. Plain averaging of the unbiased
// per-frame estimate, no clamp: the result does not darken. Returns this frame's mean and writes it at the fragment's pixel.
static const float ForwardDiffuseHistoryFrames = 12.0f;

float3 ForwardDiffuseHistory(VSOutput input, float3 position, float3 incoming)
{
    const uint2 pixel = min(uint2(input.position.xy), forwardRenderSize - 1u);
    const uint frame = forwardFrameIndex;
    float4 previous = float4(0.0f, 0.0f, 0.0f, 0.0f);
    float3 excess = float3(0.0f, 0.0f, 0.0f);

    const float4 previousClipPosition = GetMotionInputs(input).previousClipPosition;

    if(previousClipPosition.w > 1.0e-4f && all(isfinite(incoming)))
    {
        Texture2D<float4> previousColor = ResourceDescriptorHeap[forwardDiffusePreviousColorIndex];
        Texture2D<float4> previousPosition = ResourceDescriptorHeap[forwardDiffusePreviousPositionIndex];
        Texture2D<float4> previousExcess = ResourceDescriptorHeap[forwardDiffusePreviousExcessIndex];
        float3 excessSum = float3(0.0f, 0.0f, 0.0f);
        const float2 previousUV = previousClipPosition.xy / previousClipPosition.w * float2(0.5f, -0.5f) + 0.5f;
        const float2 texel = previousUV * float2(forwardRenderSize) - 0.5f;
        const int2 base = int2(floor(texel));
        const float2 fraction = texel - float2(base);
        const int2 last = int2(forwardRenderSize) - 1;
        const float tolerance = 0.01f * length(position - forwardCameraPosition) + 0.02f;
        float4 sum = float4(0.0f, 0.0f, 0.0f, 0.0f);
        float weightSum = 0.0f;

        if(all(previousUV >= 0.0f) && all(previousUV <= 1.0f))
        {
            for(uint corner = 0; corner < 4u; ++corner)
            {
                const int2 offset = int2(corner & 1u, corner >> 1);
                const int2 tap = clamp(base + offset, 0, last);
                const float2 axis = lerp(1.0f - fraction, fraction, float2(offset));
                const float weight = axis.x * axis.y;
                const float4 stored = previousPosition.Load(int3(tap, 0));

                if(weight > 0.0f && asuint(stored.w) == frame - 1u && length(stored.xyz - position) <= tolerance)
                {
                    sum += weight * previousColor.Load(int3(tap, 0));
                    excessSum += weight * previousExcess.Load(int3(tap, 0)).rgb;
                    weightSum += weight;
                }
            }
        }

        if(weightSum > 0.25f)
        {
            previous = sum / weightSum;
            excess = excessSum / weightSum;
        }
    }

    float frames = 1.0f;
    float3 mean = all(isfinite(incoming)) ? max(incoming, 0.0f) : float3(0.0f, 0.0f, 0.0f);

    if(previous.a > 0.0f && all(isfinite(previous)) && all(isfinite(excess)))
    {
        // Josh 21:27Z (frosted door specks): a ray that finds a bright emitter is spread over frames (ForwardOutlierInput).
        frames = min(floor(previous.a + 0.5f) + 1.0f, ForwardDiffuseHistoryFrames);
        mean = lerp(previous.rgb, ForwardOutlierInput(mean, dot(previous.rgb, WorkingLuminanceWeights), excess), 1.0f / frames);
    }
    else
    {
        excess = float3(0.0f, 0.0f, 0.0f);
    }

    RWTexture2D<float4> colorOut = ResourceDescriptorHeap[forwardDiffuseColorUAV];
    RWTexture2D<float4> positionOut = ResourceDescriptorHeap[forwardDiffusePositionUAV];
    RWTexture2D<float4> excessOut = ResourceDescriptorHeap[forwardDiffuseExcessUAV];
    colorOut[pixel] = float4(min(mean, 65504.0f), frames);
    positionOut[pixel] = float4(position, asfloat(frame));
    excessOut[pixel] = float4(min(excess, 65504.0f), 0.0f);
    return mean;
}

// F3: a point just off an opaque hit on the ray's side.
float3 ForwardHitRayOrigin(ForwardHit hit)
{
    return hit.position + hit.normal * 1.0e-3f * max(1.0f, length(hit.position) * 1.0e-4f);
}

// F3: what a hit sends back from the cache: its emission plus the SHARC cache's (filtered) outgoing radiance, or, without an entry,
// its base color lit by the environment's irradiance.
float3 ForwardCachedHitRadiance(ForwardHit hit)
{
    float3 cached;

    if(ForwardSharcRadiance(hit.position, hit.normal, cached))
    {
        return hit.emission + cached;
    }

    return hit.emission + hit.albedo * INV_PI * ForwardEnvironmentIrradiance(hit.normal);
}

// F3: the irradiance the table Lights give a mirror hit (Lambert, unshadowed, as the forward fragments take them). The Lights come
// from the tile list of the pixel the hit projects to when the hit is visible there (no farther than that pixel's opaque depth, so
// inside the volume the list was built for), or from the whole table when it has at most ForwardMirrorTableLights Lights or
// FORWARD_MIRROR_ALL_LIGHTS is set (F4, ENGINE_FORWARD_MIRROR_ALL_LIGHTS=1: the cache flickers in reflections). False when neither
// applies (the caller lights the hit from the cache instead).
static const uint ForwardMirrorTableLights = 64u;

bool ForwardHitTableLights(ForwardHit hit, out float3 irradiance)
{
    irradiance = float3(0.0f, 0.0f, 0.0f);
    uint count = forwardSceneLightCount;
    uint listBase = 0;

    if(count > ForwardMirrorTableLights && (forwardFlags & FORWARD_MIRROR_ALL_LIGHTS) == 0u)
    {
        if((forwardFlags & FORWARD_TILE_LISTS) == 0u)
        {
            return false;
        }

        const float4 clip = mul(viewProjection, float4(hit.position, 1.0f));

        if(clip.w <= 1.0e-4f)
        {
            return false;
        }

        const float2 uv = clip.xy / clip.w * float2(0.5f, -0.5f) + 0.5f;

        if(any(uv < 0.0f) || any(uv >= 1.0f))
        {
            return false;
        }

        const uint2 pixel = min(uint2(uv * float2(forwardRenderSize)), forwardRenderSize - 1);
        Texture2D<float> depthTexture = ResourceDescriptorHeap[forwardDepthIndex];
        const float depth = depthTexture.Load(int3(pixel, 0));
        const float2 centre = (float2(pixel) + 0.5f) / float2(forwardRenderSize);
        const float opaqueDistance = length(ForwardWorldAt(float2(centre.x * 2.0f - 1.0f, 1.0f - centre.y * 2.0f),
            SceneDepthIsSurface(depth) ? depth : SCENE_DEPTH_FAR) - forwardCameraPosition);

        // CSForwardLightTiles' tile end is at least this pixel's distance times 1.001 plus 0.01.
        if(length(hit.position - forwardCameraPosition) > opaqueDistance * 1.001f + 0.01f)
        {
            return false;
        }

        RWByteAddressBuffer lists = ResourceDescriptorHeap[forwardTileListIndex];
        const uint2 tile = pixel / ForwardTileSize;
        const uint tileBase = (tile.x + forwardTilesX * tile.y) * ForwardTileBytes;
        const uint listed = lists.Load(tileBase);

        if(listed == ForwardTileOverflow)
        {
            return false;
        }

        count = listed;
        listBase = tileBase + 4;

        // Glass cost: the list is strongest first; the hit takes its first few Lights.
        if((forwardFlags & FORWARD_MIRROR_STRONG_LIGHTS) != 0u)
        {
            count = min(count, ForwardMirrorStrongLights);
        }
    }

    for(uint slot = 0; slot < count; ++slot)
    {
        uint index = slot;

        if(listBase != 0)
        {
            RWByteAddressBuffer lists = ResourceDescriptorHeap[forwardTileListIndex];
            index = lists.Load(listBase + slot * 4);
        }

        float3 directionToLight;
        const float3 incidence = EvaluateSceneLightIncidence(SceneLightLoad(forwardSceneLightBufferIndex, index), hit.position,
            directionToLight);
        irradiance += max(incidence, 0.0f) * saturate(dot(hit.normal, directionToLight));
    }

    return true;
}

// How much of the sky a mirror hit sees: shadow rays in fixed directions around its normal, tilted up (the sky's side), so the
// answer is the same every frame and adds no noise. Indoors it is 0: without it the sky's light on every reflected surface turned
// glass in closed rooms white (Josh 2026-12-18).
float ForwardSkyVisibility(float3 position, float3 normal)
{
    const float3 up = float3(0.0f, 1.0f, 0.0f);
    const float3 side = abs(normal.y) < 0.99f ? normalize(cross(up, normal)) : float3(1.0f, 0.0f, 0.0f);
    float visible = ForwardSunVisibility(position, normal, normalize(normal + 0.7f * up));
    visible += ForwardSunVisibility(position, normal, normalize(normal + 0.35f * up + 0.9f * side));
    visible += ForwardSunVisibility(position, normal, normalize(normal + 0.35f * up - 0.9f * side));
    return visible / 3.0f;
}

// A point of a fixed spiral over the unit disc, turned by `turn` (radians).
float2 ForwardDiscPoint(uint index, uint count, float turn)
{
    const float angle = 2.39996323f * float(index) + turn;
    return sqrt((float(index) + 0.5f) / float(count)) * float2(cos(angle), sin(angle));
}

// Frosted glass turns the spiral by a random angle at each pixel and frame, which Ray Reconstruction averages to a smooth gradient:
// fixed rays showed their edges as bands, and a regular pattern of turns showed as a weave.
float ForwardFrostedTurn(uint2 pixel)
{
    return 2.0f * PI * float(ForwardHash(pixel.x + ForwardHash(pixel.y + ForwardHash(forwardFrameIndex))) & 0xFFFFu) / 65536.0f;
}

// How much of the environment's reflection reaches glass too rough for the mirror ray: shadow rays around the reflected
// direction, as wide as the roughness blurs it (what blocks the sky is left out of the reflection). Frosted glass takes more rays:
// its wide cone would show each of a few as a hard-edged band.
float ForwardReflectionSkyVisibility(float3 position, float3 normal, float3 reflected, float roughness, uint2 pixel)
{
    const float3 side = normalize(cross(reflected, abs(reflected.y) < 0.99f ? float3(0.0f, 1.0f, 0.0f) : float3(1.0f, 0.0f, 0.0f)));
    const float3 over = cross(side, reflected);
    const float spread = 3.0f * roughness * roughness;
    const bool frosted = roughness >= forwardFrostedRoughness;
    const uint count = frosted ? 16u : 4u;
    const float turn = frosted ? ForwardFrostedTurn(pixel) : 0.0f;
    float visible = 0.0f;

    for(uint index = 0; index < count; ++index)
    {
        const float2 offset = spread * ForwardDiscPoint(index, count, turn);
        visible += ForwardSunVisibility(position, normal, normalize(reflected + offset.x * side + offset.y * over));
    }

    return visible / float(count);
}

// The sky's share of the light on frosted glass's diffuse base: cosine-distributed shadow rays.
float ForwardDiffuseSkyVisibility(float3 position, float3 normal, uint2 pixel)
{
    const float3 side = normalize(cross(normal, abs(normal.y) < 0.99f ? float3(0.0f, 1.0f, 0.0f) : float3(1.0f, 0.0f, 0.0f)));
    const float3 over = cross(side, normal);
    const uint count = 16u;
    const float turn = ForwardFrostedTurn(pixel);
    float visible = 0.0f;

    for(uint index = 0; index < count; ++index)
    {
        const float2 disc = ForwardDiscPoint(index, count, turn);
        visible += ForwardSunVisibility(position, normal, normalize(disc.x * side + disc.y * over +
            sqrt(max(1.0f - dot(disc, disc), 0.0f)) * normal));
    }

    return visible / float(count);
}

// F3: what a mirror ray's hit sends back, lit directly so the reflection stays sharp: its emission, the sun with one shadow ray and
// the table Lights (ForwardHitTableLights), plus the indirect light from one ray along its normal whose hit reads the cache
// (ForwardCachedHitRadiance, irradiance pi L; a miss takes the environment's irradiance). Where the table Lights are not available
// the hit takes the cache's outgoing radiance instead (filtered, so smooth but soft).
float3 ForwardLitHitRadiance(ForwardHit hit)
{
    // Glass noise (Josh 20:14Z: the mirror ray still sparkled): the table-Light path below switches to the cache wherever the hit
    // is hidden on screen, pixel by pixel, and its Lights are unshadowed, so neighbouring reflected pixels got very different light.
    // With the flag every hit reads the cache's stable radiance, as the diffuse ray's hits do (Josh: those show no noise).
    if((forwardFlags & FORWARD_MIRROR_CACHE_LIGHTING) != 0u)
    {
        return ForwardCachedHitRadiance(hit);
    }

    float3 lights = float3(0.0f, 0.0f, 0.0f);

    if((forwardFlags & FORWARD_MIRROR_NO_LIGHTS) == 0u && !ForwardHitTableLights(hit, lights) &&
        (forwardFlags & FORWARD_MIRROR_DIRECT) == 0u)
    {
        return ForwardCachedHitRadiance(hit);
    }

    float3 irradiance = lights;
    const float sunCosine = dot(hit.normal, forwardSunDirectionToLight);

    if(any(forwardSunRadiance > 0.0f) && sunCosine > 0.0f)
    {
        irradiance += forwardSunRadiance * sunCosine * ForwardSunVisibility(hit.position, hit.normal, forwardSunDirectionToLight);
    }

    if((forwardFlags & FORWARD_MIRROR_DIRECT) != 0u)
    {
        // Glass noise (Josh 20:58Z): no cache at the hit (its bounce and fallback were the mirror's noise and most of its cost).
        // The environment's irradiance, as far as the hit sees the sky, stands in for the bounce as a cheap, steady fill (a hit
        // hidden on screen keeps only the sun and this fill).
        irradiance += ForwardEnvironmentIrradiance(hit.normal) * ForwardSkyVisibility(hit.position, hit.normal);
    }
    else
    {
        const ForwardHit bounce = ForwardTraceOpaque(ForwardHitRayOrigin(hit), hit.normal);
        irradiance += bounce.valid ? PI * ForwardCachedHitRadiance(bounce) : ForwardEnvironmentIrradiance(hit.normal);
    }
    return hit.emission + hit.albedo * INV_PI * irradiance;
}

// F3: the radiance one ray brings back from the opaque scene. lightHit: the hit is lit directly (ForwardLitHitRadiance, the mirror
// ray); otherwise it reads the cache (ForwardCachedHitRadiance, the diffuse ray). A miss: the environment. hit is false for a miss.
float3 ForwardRayRadiance(float3 origin, float3 direction, bool lightHit, out bool hit)
{
    // Phase D ray cones: the ray leaves the transparent fragment with the camera pixel's cone there (a mirror ray keeps its
    // spread, a diffuse ray widens by a cosine lobe), so alpha tests at its hit pick their mip; a bounce from that hit widens again.
    const RayCone fragmentCone = RayConeRasterPrimary(forwardInverseViewProjection, forwardRenderSize, origin - forwardCameraPosition,
        0.0f);
    g_visibilityCone = RayConeNone();

    if(RayConeValid(fragmentCone))
    {
        g_visibilityCone = RayConeScatter(fragmentCone, 0.0f, 0.0f, lightHit ? 0.0f : 1.0f);
    }
    const ForwardHit traced = ForwardTraceOpaque(origin, direction);
    hit = traced.valid;

    if(traced.valid && RayConeValid(g_visibilityCone))
    {
        g_visibilityCone = RayConeScatter(g_visibilityCone, length(traced.position - origin), 0.0f, 1.0f);
    }

    if(!traced.valid)
    {
        return ForwardEnvironmentRadiance(direction, 0.0f);
    }

    return lightHit ? ForwardLitHitRadiance(traced) : ForwardCachedHitRadiance(traced);
}

// F3: one level of the scene color at uv: the copy itself (level 0, one bilinear tap) or, for a blurred level, a 3 x 3 tent of
// bilinear taps one texel apart (weights 1 2 1 per axis), so the low-resolution levels read as a smooth blur rather than blocks.
float3 ForwardSceneColorLevel(uint level, float2 uv)
{
    const uint index = level < 4u ? forwardSceneColorIndices[level] : forwardSceneColorIndicesHigh[level - 4u];
    Texture2D<float4> levelTexture = ResourceDescriptorHeap[NonUniformResourceIndex(index)];

    if(level == 0u)
    {
        return levelTexture.SampleLevel(forwardLinearClamp, uv, 0.0f).rgb;
    }

    float2 size;
    levelTexture.GetDimensions(size.x, size.y);
    const float2 texel = 1.0f / size;
    float3 sum = float3(0.0f, 0.0f, 0.0f);

    for(int y = -1; y <= 1; ++y)
    {
        for(int x = -1; x <= 1; ++x)
        {
            const float weight = (x == 0 ? 2.0f : 1.0f) * (y == 0 ? 2.0f : 1.0f);
            sum += weight * levelTexture.SampleLevel(forwardLinearClamp, uv + float2(x, y) * texel, 0.0f).rgb;
        }
    }

    return sum / 16.0f;
}

// F3: the scene color behind refracting glass at uv, blurred to `level` (fractional; 0 the copy itself).
float3 ForwardSceneColor(float2 uv, float level)
{
    const float clamped = clamp(level, 0.0f, float(forwardSceneColorLevels) - 1.0f);
    const uint lower = uint(clamped);
    const uint upper = min(lower + 1u, forwardSceneColorLevels - 1u);
    const float2 inside = saturate(uv);
    const float blend = clamped - float(lower);
    const float3 a = ForwardSceneColorLevel(lower, inside);
    return blend > 0.0f ? lerp(a, ForwardSceneColorLevel(upper, inside), blend) : a;
}

// GGX specular and Lambert diffuse for one light direction: the specular term (Fresnel included) and the diffuse term (not yet
// weighted by the transmission), both times N.L.
void ForwardDirectLight(ForwardSurface surface, float3 directionToLight, float3 incidence, inout float3 specular, inout float3 diffuse)
{
    const float NdotL = saturate(dot(surface.normal, directionToLight));
    const float NdotV = saturate(dot(surface.normal, surface.viewDirection));

    if(NdotL <= 0.0f || NdotV <= 0.0f || all(incidence <= 0.0f))
    {
        return;
    }

    const float3 halfVector = normalize(directionToLight + surface.viewDirection);
    const float NdotH = saturate(dot(surface.normal, halfVector));
    const float VdotH = saturate(dot(surface.viewDirection, halfVector));
    const float alpha = max(surface.roughness * surface.roughness, 1.0e-3f);
    const float alphaSquared = alpha * alpha;
    const float denominator = NdotH * NdotH * (alphaSquared - 1.0f) + 1.0f;
    const float distribution = alphaSquared / (PI * denominator * denominator);
    const float k = alpha * 0.5f;
    const float visibility = 0.25f / max((NdotL * (1.0f - k) + k) * (NdotV * (1.0f - k) + k), 1.0e-6f);
    const float3 fresnel = surface.specularF0 + (1.0f - surface.specularF0) * pow(1.0f - VdotH, 5.0f);
    specular += distribution * visibility * fresnel * incidence * NdotL;
    diffuse += (1.0f - fresnel) * (1.0f - surface.metallic) * surface.baseColor * INV_PI * incidence * NdotL;
}

// The table Lights through the fragment's tile list (every Light without one).
void ForwardTableLights(ForwardSurface surface, uint2 pixel, inout float3 specular, inout float3 diffuse)
{
    uint count = forwardSceneLightCount;
    uint listBase = 0;

    if((forwardFlags & FORWARD_TILE_LISTS) != 0u)
    {
        RWByteAddressBuffer lists = ResourceDescriptorHeap[forwardTileListIndex];
        const uint2 tile = min(pixel, forwardRenderSize - 1) / ForwardTileSize;
        const uint tileBase = (tile.x + forwardTilesX * tile.y) * ForwardTileBytes;
        const uint listed = lists.Load(tileBase);

        if(listed != ForwardTileOverflow)
        {
            count = listed;
            listBase = tileBase + 4;
        }
    }

    for(uint slot = 0; slot < count; ++slot)
    {
        uint index = slot;

        if(listBase != 0)
        {
            RWByteAddressBuffer lists = ResourceDescriptorHeap[forwardTileListIndex];
            index = lists.Load(listBase + slot * 4);
        }

        float3 directionToLight;
        const float3 incidence = EvaluateSceneLightIncidence(SceneLightLoad(forwardSceneLightBufferIndex, index), surface.position,
            directionToLight);
        ForwardDirectLight(surface, directionToLight, incidence, specular, diffuse);
    }
}

// The fog between the camera and the fragment, as the composites apply it to geometry at that distance: aerial perspective first,
// then the haze (I = I_haze + tau_haze I_aerial, tau = tau_haze tau_aerial). x = in-scatter, w = transmittance.
float4 ForwardFog(float2 uv, float distance)
{
    float3 inScatter = float3(0.0f, 0.0f, 0.0f);
    float transmittance = 1.0f;

    // SkyAerialPerspective.hlsl PSComposite at this distance (its 2D atlas, quadratic slices, kilometres).
    if((forwardFlags & FORWARD_AERIAL) != 0u)
    {
        Texture2D<float4> volume = ResourceDescriptorHeap[forwardAerialVolumeIndex];
        const float4 value = SkyAerialVisible(volume, forwardHazeVisibilityIndex, forwardLinearClamp, uv, distance / 1000.0f,
            forwardAerialMaxDistance, forwardAerialSlices, forwardAerialTiles);

        // The composite skips a negligible blend (alpha <= 1e-4).
        if(saturate(1.0f - value.a) > 1.0e-4f)
        {
            inScatter = value.rgb;
            transmittance = value.a;
        }
    }

    // EditorMist.hlsl CSTransparentHazeVolume: slice k holds the haze over [0, near exp(k logPerSlice)); in front of the first
    // slice the haze fades in from none.
    if((forwardFlags & FORWARD_HAZE) != 0u)
    {
        Texture3D<float4> haze = ResourceDescriptorHeap[forwardHazeIndex];
        const float slice = log(max(distance, forwardHazeNear) / forwardHazeNear) / forwardHazeLogPerSlice;
        const float3 coordinate = float3(uv, (min(slice, float(forwardHazeSize.z) - 1.0f) + 0.5f) / float(forwardHazeSize.z));
        float4 value = haze.SampleLevel(forwardLinearClamp, coordinate, 0.0f);

        if(distance < forwardHazeNear)
        {
            value = lerp(float4(0.0f, 0.0f, 0.0f, 1.0f), value, distance / forwardHazeNear);
        }

        inScatter = value.rgb + value.a * inScatter;
        transmittance *= value.a;
    }

    return float4(inScatter, transmittance);
}

// What a fragment sends toward the camera (src0, the fog in front of it included) and lets through (src1). lit = false skips the light
// (the opacity and motion entry points need only the transmittance): it is a literal at every call, so the compiler drops that code.
struct ForwardFragment
{
    float3 radiance;
    float3 transmittance;
    bool valid;
    // The fragment refracts the scene color copy (thick, or frosted).
    bool refracts;
};

ForwardFragment ForwardShade(VSOutput input, bool isFrontFace, const bool lit)
{
    ForwardFragment fragment;
    fragment.radiance = float3(0.0f, 0.0f, 0.0f);
    fragment.transmittance = float3(1.0f, 1.0f, 1.0f);
    fragment.valid = false;
    fragment.refracts = false;

    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    const GPUMaterial material = materials[materialIndex];
    const bool twoSided = (material.opacityFlags & GPU_MATERIAL_OPACITY_TWO_SIDED) != 0u;

    // A two-sided material's back face: the surface frame mirrored through the surface, as ResolveGBuffer does.
    if(twoSided && !isFrontFace)
    {
        input.worldNormal = -input.worldNormal;
        input.worldTangent.w = -input.worldTangent.w;
    }

    const float2 uvDx = ddx(input.uv);
    const float2 uvDy = ddy(input.uv);
    SurfaceDetailResult detail;
    detail.uv = input.uv;
    detail.height = 0.0f;
    detail.viewCosine = 0.0f;
    detail.fade = 0.0f;
    detail.displaced = false;
    detail.explicitGradients = false;
    detail.uvDx = uvDx;
    detail.uvDy = uvDy;
    detail.heightSlope = float2(0.0f, 0.0f);
    detail.wallNormal = float3(0.0f, 0.0f, 1.0f);

    // Memory expansion phase E: the material's finest footprint (MipFeedback.hlsli).
    MipFeedbackRecord(materialIndex, MipFeedbackRasterLogFootprint(uvDx, uvDy, textureMipBias));

    // Coverage: geometry_opacity times the opacity texture.
    float coverage = saturate(material.geometryOpacity);

    if(material.opacityTextureIndex != 0xFFFFFFFFu)
    {
        Texture2D<float4> opacityTexture = ResourceDescriptorHeap[NonUniformResourceIndex(material.opacityTextureIndex)];
        coverage *= saturate(SurfaceDetailSample(opacityTexture, sampler0, detail, textureMipBias).r);
    }

    // Emission (MaterialEmission's terms at the flat UV, the G-buffer's mip bias).
    float3 emission = material.emission;

    if(material.emissionTextureIndex != 0xFFFFFFFFu)
    {
        Texture2D<float4> emissionTexture = ResourceDescriptorHeap[NonUniformResourceIndex(material.emissionTextureIndex)];
        const float gradientScale = exp2(textureMipBias);
        emission *= WorkingFromAsset(emissionTexture.SampleGrad(sampler0, input.uv, uvDx * gradientScale, uvDy * gradientScale).rgb);
    }

    emission = max(emission, 0.0f) * forwardEmissionScale;
    const uint mode = material.opacityFlags & GPU_MATERIAL_OPACITY_MODE_MASK;
    const float3 worldPosition = GetWorldPosition(input);
    const float3 toCamera = forwardCameraPosition - worldPosition;
    const float distance = length(toCamera);
    float3 radiance;
    float3 transmittance;
    // F3: the refracted background (already fogged) and the share of the fragment it covers.
    float3 refractedBackground = float3(0.0f, 0.0f, 0.0f);
    float3 refractedShare = float3(0.0f, 0.0f, 0.0f);

    if(mode == GPU_MATERIAL_OPACITY_MODE_ADDITIVE)
    {
        // Additive (an Engine extension): only the emission, nothing behind is dimmed.
        radiance = emission * coverage;
        transmittance = float3(1.0f, 1.0f, 1.0f);
    }
    else
    {
        // The surface: ResolveGBuffer's base color, ARM / roughness / metallic and normal map at the flat UV.
        Texture2D<float4> baseColorTexture = ResourceDescriptorHeap[textureIndex];
        ForwardSurface surface;
        surface.position = worldPosition;
        surface.viewDirection = distance > 0.0f ? toCamera / distance : float3(0.0f, 0.0f, 1.0f);
        float3 baseTexel = WorkingFromAsset(SurfaceDetailSample(baseColorTexture, sampler0, detail, textureMipBias).rgb);

        // Vertex colors: the tint only, as part of the base color texture.
        if((material.lobeFlags & GPU_MATERIAL_VERTEX_COLOR) != 0u)
        {
            baseTexel *= MaterialVertexColorTint(materials[materialIndex].layerFlags, input.vertexColor);
        }

        surface.baseColor = baseColor * baseTexel;

        // P-13: a subsurface material's diffuse color is its front color (not thin-walled here: forward materials are
        // never translucent, so this is the lerp(base_color, S, w) diffuse).
        if(MaterialHasSubsurface(material))
        {
            float3 subsurfaceTextureValue = float3(1.0f, 1.0f, 1.0f);

            if(material.subsurfaceTextureIndex != 0xFFFFFFFFu)
            {
                Texture2D<float4> subsurfaceTexture =
                    ResourceDescriptorHeap[NonUniformResourceIndex(material.subsurfaceTextureIndex)];
                subsurfaceTextureValue = WorkingFromAsset(SurfaceDetailSample(subsurfaceTexture, sampler0, detail, textureMipBias).rgb);
            }

            surface.baseColor = MaterialSubsurfaceFrontColor(material, surface.baseColor,
                MaterialSubsurfaceTexel(material, baseTexel, subsurfaceTextureValue));
        }
        const bool useARM = material.armTextureIndex != 0xFFFFFFFFu && material.preferARM != 0u;
        float2 armRoughnessMetallic = float2(1.0f, 1.0f);

        if(useARM)
        {
            Texture2D<float4> armTexture = ResourceDescriptorHeap[NonUniformResourceIndex(material.armTextureIndex)];
            armRoughnessMetallic = SurfaceDetailSample(armTexture, sampler0, detail, textureMipBias).gb;
        }

        surface.roughness = roughness;

        if(useARM)
        {
            surface.roughness = saturate(roughness * armRoughnessMetallic.x);
        }
        else if(roughnessTextureIndex != 0xFFFFFFFFu)
        {
            Texture2D<float4> roughnessTexture = ResourceDescriptorHeap[roughnessTextureIndex];
            surface.roughness = saturate(roughness * SurfaceDetailSample(roughnessTexture, sampler0, detail, textureMipBias).r);
        }

        surface.metallic = saturate(material.metallic);

        if(useARM)
        {
            surface.metallic = saturate(surface.metallic * armRoughnessMetallic.y);
        }
        else if(material.metallicTextureIndex != 0xFFFFFFFFu)
        {
            Texture2D<float4> metallicTexture = ResourceDescriptorHeap[NonUniformResourceIndex(material.metallicTextureIndex)];
            surface.metallic = saturate(surface.metallic * SurfaceDetailSample(metallicTexture, sampler0, detail, textureMipBias).r);
        }

        float3 N = normalize(input.worldNormal);
        surface.normal = N;

        if(material.normalTextureIndex != 0xFFFFFFFFu)
        {
            Texture2D<float4> normalTexture = ResourceDescriptorHeap[material.normalTextureIndex];
            const float2 normalXY = SurfaceDetailSample(normalTexture, sampler0, detail, textureMipBias).rg * 2.0f - 1.0f;
            const float3 sampledNormal = float3(normalXY, sqrt(saturate(1.0f - dot(normalXY, normalXY))));
            const float3 tangent = input.worldTangent.xyz - N * dot(N, input.worldTangent.xyz);

            if(dot(tangent, tangent) > 1.0e-8f && abs(input.worldTangent.w) > 1.0e-8f && all(isfinite(tangent)))
            {
                const float3 T = normalize(tangent);
                const float3 B = cross(N, T) * input.worldTangent.w;
                const float3 mapped = T * sampledNormal.x + B * sampledNormal.y + N * sampledNormal.z;

                if(dot(mapped, mapped) > 1.0e-8f && all(isfinite(mapped)))
                {
                    surface.normal = normalize(mapped);
                }
            }
        }

        // Seen from behind (a one-sided transparent's back is culled; a normal map can still tip it away): face the viewer.
        if(dot(surface.normal, surface.viewDirection) < 0.0f)
        {
            surface.normal = normalize(surface.normal - 1.01f * dot(surface.normal, surface.viewDirection) * surface.viewDirection);
        }

        // Decal phase P1: the Glass tier. Glass is in no group but Glass, so only decals aimed at it land here.
        float decalSpecularWeight = 1.0f;
        float decalTransmission = 1.0f;
        SurfaceAccumulationTables decalTables;
        const uint decalGroups = (materials[materialIndex].layerFlags >> GPU_MATERIAL_LAYER_DECAL_GROUP_SHIFT) &
            GPU_MATERIAL_LAYER_DECAL_GROUP_MASK;

        [branch]
        if(SurfaceAccumulationLoadTables(forwardDecalFrameIndex, decalTables) &&
            SurfaceAccumulationReceives(decalTables, decalGroups, materials[materialIndex].layerFlags))
        {
            SurfaceAccumulationSurface decalSurface = SurfaceAccumulationEmptySurface();
            decalSurface.cameraRelativePosition = -toCamera;
            decalSurface.cameraPosition = forwardCameraPosition;
            decalSurface.geometricNormal = dot(N, surface.viewDirection) < 0.0f ? -N : N;
            decalSurface.shadingNormal = surface.normal;
            decalSurface.baseColor = surface.baseColor;
            decalSurface.roughness = surface.roughness;
            decalSurface.metalness = surface.metallic;
            decalSurface.decalGroups = decalGroups;
            decalSurface.accumulationInputs = SurfaceAccumulationMaterialInputs(materials[materialIndex].layerFlags,
                materials[materialIndex].lobeFlags);
            decalSurface.coneWidth = distance * RayConeCameraPixelAngle(forwardInverseViewProjection, forwardRenderSize,
                -toCamera);

            if(SurfaceAccumulationResolve(SURFACE_ACCUMULATION_TIER_GLASS, decalTables, sampler0, decalSurface))
            {
                surface.baseColor = max(decalSurface.baseColor, 0.0f);
                surface.roughness = saturate(decalSurface.roughness);
                surface.metallic = saturate(decalSurface.metalness);
                decalSpecularWeight = decalSurface.specularWeight;
                decalTransmission = decalSurface.transmission;
            }
        }

        // The base dielectric's Schlick F0 (derived on the CPU from specular_ior and specular_weight) tinted by specular_color;
        // metals reflect their base color.
        float3 dielectricF0 = material.dielectricF0 * material.specularColor * decalSpecularWeight;

        // The Specular map: specular_color and, in alpha, specular_weight (the dielectric F0 is linear in it).
        [branch]
        if((material.lobeFlags & GPU_MATERIAL_SPECULAR_MAP) != 0u)
        {
            Texture2D<float4> specularTexture =
                ResourceDescriptorHeap[NonUniformResourceIndex(materials[materialIndex].specularTextureIndex)];
            const float4 specularTexel = SurfaceDetailSample(specularTexture, sampler0, detail, textureMipBias);
            dielectricF0 *= WorkingFromAsset(specularTexel.rgb) * specularTexel.a;
        }

        surface.specularF0 = lerp(dielectricF0, surface.baseColor, surface.metallic);
        const float NdotV = saturate(dot(surface.normal, surface.viewDirection));

        float3 specular = float3(0.0f, 0.0f, 0.0f);
        float3 diffuse = float3(0.0f, 0.0f, 0.0f);
        // F3: whether this fragment is the front layer (the nearest transparent at its pixel; the same draw's depth, bit for bit).
        bool frontLayer = false;

        if(lit && (forwardFlags & FORWARD_FRONT_DEPTH) != 0u)
        {
            Texture2D<float> frontDepth = ResourceDescriptorHeap[forwardFrontDepthIndex];
            frontLayer = ForwardFrontOrder(input.position.z) <= frontDepth.Load(int3(uint2(input.position.xy), 0));
        }

        // F3: the rays leave on the viewer's side of the surface (a transparent is not in the opaque scene, so this only avoids the
        // opaque surfaces it may touch).
        float3 viewerNormal = normalize(input.worldNormal);
        viewerNormal = dot(viewerNormal, surface.viewDirection) < 0.0f ? -viewerNormal : viewerNormal;
        const float3 rayOrigin = surface.position + viewerNormal * 1.0e-3f * max(1.0f, length(surface.position) * 1.0e-4f);

        // The sun (and moon: the frame's directional light), shadowed.
        if(lit && any(forwardSunRadiance > 0.0f) && dot(surface.normal, forwardSunDirectionToLight) > 0.0f)
        {
            const float visibility = ForwardSunVisibility(surface.position, normalize(input.worldNormal), forwardSunDirectionToLight);
            ForwardDirectLight(surface, forwardSunDirectionToLight, forwardSunRadiance * visibility, specular, diffuse);
        }

        if(lit)
        {
            ForwardTableLights(surface, uint2(input.position.xy), specular, diffuse);
        }

        // The environment: prefiltered radiance by roughness with the split-sum BRDF, irradiance for the diffuse.
        float3 directionalAlbedo = surface.specularF0;

        if((forwardFlags & FORWARD_ENVIRONMENT) != 0u)
        {
            TextureCube<float4> environment = ResourceDescriptorHeap[forwardEnvironmentIndex];
            TextureCube<float4> irradiance = ResourceDescriptorHeap[forwardIrradianceIndex];
            Texture2D<float2> brdfLut = ResourceDescriptorHeap[forwardBrdfLutIndex];
            const float2 integrated = brdfLut.SampleLevel(forwardLinearClamp, float2(NdotV, surface.roughness), 0.0f).rg;
            directionalAlbedo = surface.specularF0 * integrated.x + integrated.y;

            if(lit)
            {
                const float3 reflected = reflect(-surface.viewDirection, surface.normal);
                const float mip = surface.roughness * EnvironmentCubeMaximumMip(environment);
                float3 prefiltered = environment.SampleLevel(forwardLinearClamp, reflected, mip).rgb;

                // F3: smooth front-layer glass reflects the scene (full weight below half the limit, fading to the environment at it).
                if(frontLayer && (forwardFlags & FORWARD_MIRROR) != 0u && dot(reflected, viewerNormal) > 0.0f)
                {
                    const float mirrorWeight = saturate(2.0f - 2.0f * surface.roughness / forwardMirrorRoughness);

                    if(mirrorWeight < 1.0f)
                    {
                        prefiltered *= ForwardReflectionSkyVisibility(surface.position, viewerNormal, reflected, surface.roughness,
                            uint2(input.position.xy));
                    }

                    if(mirrorWeight > 0.0f)
                    {
                        bool hit;
                        prefiltered = lerp(prefiltered, ForwardRayRadiance(rayOrigin, reflected, true, hit), mirrorWeight);
                    }
                }

                specular += prefiltered * directionalAlbedo;
                const float3 diffuseWeight = (1.0f - directionalAlbedo) * (1.0f - surface.metallic) * surface.baseColor * INV_PI;
                float3 incoming = irradiance.SampleLevel(forwardLinearClamp, surface.normal, 0.0f).rgb;

                // F3: the front layer's diffuse base (what transmission and coverage leave of it) is lit by one cosine-distributed
                // ray per pixel, its direction new every frame (Josh 10:29Z: Ray Reconstruction averages the noise): irradiance pi L
                // of what it brings back (a hit's cache radiance, or the environment along it).
                // Decal phase P1: paint on glass is diffuse base too (decalTransmission).
                const float diffuseShare = coverage * (1.0f - saturate(material.transmissionWeight) * decalTransmission) *
                    dot(diffuseWeight, PI / 3.0f);

                // Josh 21:58Z: not on frosted glass (the doors sparkled; it takes the environment's irradiance above instead),
                // unless FORWARD_FROSTED_DIFFUSE_RAY.
                // Decal phase P1: rough paint on glass is not frosted glass (decalTransmission).
                const bool frostedSurface = material.transmissionWeight * decalTransmission > 0.0f &&
                    surface.roughness >= forwardFrostedRoughness;

                if(frontLayer && (forwardFlags & FORWARD_DIFFUSE_RAY) != 0u && diffuseShare > 1.0e-3f &&
                    (!frostedSurface || (forwardFlags & FORWARD_FROSTED_DIFFUSE_RAY) != 0u))
                {
                    bool hit;
                    const float3 around = dot(surface.normal, viewerNormal) > 0.0f ? surface.normal : viewerNormal;
                    const float3 direction = ForwardCosineDirection(around, uint2(input.position.xy), forwardFrameIndex);
                    incoming = PI * ForwardRayRadiance(rayOrigin, direction, false, hit);

                    if((forwardFlags & FORWARD_DIFFUSE_SMOOTHED) != 0u)
                    {
                        incoming = ForwardDiffuseHistory(input, surface.position, incoming);
                    }
                }
                else if(frontLayer && (forwardFlags & FORWARD_MIRROR) != 0u && diffuseShare > 1.0e-3f)
                {
                    incoming *= ForwardDiffuseSkyVisibility(surface.position, viewerNormal, uint2(input.position.xy));
                }

                diffuse += diffuseWeight * incoming;
            }
        }

        // OpenPBR's dielectric base: transmission_weight of it transmits, the rest is the diffuse base; metals transmit nothing.
        const float transmissionWeight = saturate(material.transmissionWeight) * (1.0f - surface.metallic) * decalTransmission;
        float3 tint = saturate(material.transmissionColor);

        // F3 (design §7.3): thick or frosted transmission reads its background from the scene color copy instead of the blend.
        const bool thick = (material.opacityFlags & GPU_MATERIAL_OPACITY_THIN_WALLED) == 0u;
        // Josh 21:58Z: thick glass refracts only with screen refraction (material opt-in, or every thick glass with
        // FORWARD_THICK_REFRACTION); otherwise it blends like thin glass (tint and Beer-Lambert kept) over the denoised frame.
        const bool thickRefracts = thick && ((material.opacityFlags & GPU_MATERIAL_OPACITY_SCREEN_REFRACTION) != 0u ||
            (forwardFlags & FORWARD_THICK_REFRACTION) != 0u);
        const bool refracts = (forwardFlags & FORWARD_REFRACTION) != 0u && transmissionWeight > 0.0f &&
            (thickRefracts || surface.roughness >= forwardFrostedRoughness);
        fragment.refracts = refracts;
        float pathLength = max(forwardThickness, 0.0f);
        float2 backgroundUV = input.position.xy / float2(forwardRenderSize);

        if(refracts && thick)
        {
            // The refracted ray (the shading normal; total internal reflection cannot happen entering a denser medium) and how far
            // it runs inside: Box, a slab of the object's smallest extent; Sphere, the chord of a ball that wide.
            float3 refracted = refract(-surface.viewDirection, surface.normal, 1.0f / max(material.ior, 1.0f));
            refracted = dot(refracted, refracted) > 1.0e-6f ? normalize(refracted) : -surface.viewDirection;
            const float cosine = saturate(-dot(refracted, surface.normal));
            pathLength = (material.opacityFlags & GPU_MATERIAL_OPACITY_REFRACTION_SPHERE) != 0u ? pathLength * cosine :
                pathLength / max(cosine, 0.2f);
            const float4 exitClip = mul(viewProjection, float4(surface.position + refracted * pathLength, 1.0f));

            if(exitClip.w > 1.0e-4f)
            {
                backgroundUV = exitClip.xy / exitClip.w * float2(0.5f, -0.5f) + 0.5f;
            }
        }

        // Thick (not thin-walled) transmission: Beer-Lambert through the object (F3: along the refracted path), transmission_color
        // being the color after transmission_depth (centimetres); depth 0 makes the color a surface tint.
        if(thick && material.transmissionDepth > 0.0f)
        {
            const float3 extinction = -log(max(tint, 1.0e-4f)) / (material.transmissionDepth * 0.01f);
            tint = exp(-extinction * pathLength);
        }

        radiance = coverage * (specular + (1.0f - transmissionWeight) * diffuse + emission);
        const float3 transmitted = coverage * transmissionWeight * saturate(1.0f - directionalAlbedo) * tint;
        transmittance = (1.0f - coverage) + transmitted;

        // The refracted share comes from the copy, which already holds the fog to the background: src0 gains T times it and the
        // fog's in-scatter for that share is not added again below; src1 keeps only the uncovered part.
        if(refracts)
        {
            transmittance = 1.0f - coverage;

            if(lit)
            {
                // The blur starts at ForwardFrostedBlurStart, not the frosted line (raised to 0.2 at 20:58Z), so frosted glass
                // keeps the blur it had.
                const float level = saturate((surface.roughness - ForwardFrostedBlurStart) / (1.0f - ForwardFrostedBlurStart));
                refractedBackground = transmitted * ForwardSceneColor(backgroundUV, sqrt(level) * float(forwardSceneColorLevels));
                refractedShare = transmitted;
            }
        }
    }

    // The fog in front of the fragment (§5): src0 = tau R + (1 - T) I, src1 = T.
    if(lit)
    {
        const float2 uv = input.position.xy / float2(forwardRenderSize);
        const float4 fog = ForwardFog(uv, distance);
        radiance = fog.w * radiance + (1.0f - transmittance - refractedShare) * fog.rgb + refractedBackground;
    }

    if(any(!isfinite(radiance)) || any(!isfinite(transmittance)))
    {
        return fragment;
    }

    fragment.radiance = max(radiance, 0.0f);
    fragment.transmittance = saturate(transmittance);
    fragment.valid = true;
    return fragment;
}

ForwardOutput PSForward(VSOutput input, bool isFrontFace : SV_IsFrontFace)
{
    const ForwardFragment fragment = ForwardShade(input, isFrontFace, true);

    // Glass order (Josh 21:27Z: the farther of two overlapping bottles showed on top). A refracting fragment behind the nearest
    // refracting fragment at its pixel (the front depth's y) is hidden: the nearer one replaces the background with its refracted
    // copy, in which the farther glass already shows when a copy was taken between them. Within one draw (a shop's goods are one
    // mesh per material) no copy can be taken, and triangle order used to decide which bottle covered the other.
    if(fragment.refracts && (forwardFlags & FORWARD_FRONT_DEPTH) != 0u)
    {
        Texture2D<float2> frontDepth = ResourceDescriptorHeap[forwardFrontDepthIndex];

        if(ForwardFrontOrder(input.position.z) > frontDepth.Load(int3(uint2(input.position.xy), 0)).y)
        {
            discard;
        }
    }
    ForwardOutput output;
    output.radiance = float4(fragment.radiance, 1.0f);
    output.transmittance = float4(fragment.transmittance, 1.0f);
    return output;
}

// F3: the front layer's depth (MIN blending into an RG32F target cleared to 1): every fragment that covers anything writes its depth
// into x; refracting fragments also into y (the nearest refracting glass, which hides the refracting glass behind it in PSForward).
float2 PSForwardFrontDepth(VSOutput input, bool isFrontFace : SV_IsFrontFace) : SV_Target0
{
    const ForwardFragment fragment = ForwardShade(input, isFrontFace, false);

    if(!fragment.valid || all(fragment.transmittance >= 0.999f))
    {
        discard;
    }

    const float order = ForwardFrontOrder(input.position.z);
    return float2(order, fragment.refracts ? order : 1.0f);
}

// Glass noise (Josh 18:57Z, option a): the smoothed background refraction reads. Refraction used to read a copy of Ray
// Reconstruction's raw input (one path per pixel), so the background through thick and frosted glass showed the path tracer's
// fast noise, which RR cannot remove there (its guides describe the surface behind the glass, not the refracted one).
// Once per frame, before the light draws, this kernel:
// - keeps a running mean of the pre-glass color (up to refractionMaxFrames frames), reprojected with the G-buffer motion
//   (current UV - previous UV, unjittered) and bilinear taps whose stored view depth matches the expected previous depth (a
//   disoccluded tap drops out; no tap restarts the mean), so objects moving behind the glass leave no trail.
// - (darkening fix, 19:07Z) never clamps the mean to the current neighbourhood: on one path per pixel the 3 x 3 neighbourhood
//   rarely holds the rare bright samples, so a clamp cut them out of the mean every frame and the background went dark. Lighting
//   changes the depth test cannot see (a moving shadow, a light switched) are caught instead by comparing the mean's luminance with
//   a fast one (4 frames): when they differ by more than three of the fast mean's expected deviations (from the luminance's own
//   temporal moments), the mean drops to a 4-frame window and catches up. Both means are plain averages of the raw samples, so
//   the steady state keeps all the energy.
// - Never touched by glass: it is built from the color before any light draw.
// - writes the background refraction reads (composed): the smoothed background where a transparent covers the pixel or one within
//   8 pixels (the front-layer depth; refraction reads around the glass), the raw color elsewhere; and a copy of the raw color.
// - (20:14Z, Josh: the smoothed background brought back fine noise on the clear panes) The recording's color, which Ray
//   Reconstruction denoises, is never replaced: a blending pane draws over the raw frame as with the smoothed background off (RR
//   cannot denoise a 16-frame mean; its fireflies stayed). Only the refraction copies use it: each copy is built by the select mode
//   below, taking the composed background where no glass has been drawn yet (the color still equals the raw copy) and the color
//   where glass was (glass behind glass).
// The history is two RGBA16F textures: color (rgb mean, a frames) and statistics (x view depth, y fast luminance, z and w the
// luminance's first and second temporal moments).
// Root constants b7; forwardDepthIndex, forwardFrontDepthIndex and the camera come from ForwardTransparencyConstants (b4).
cbuffer ForwardRefractionHistoryConstants : register(b7)
{
    uint refractionRawIndex;
    uint refractionMotionIndex;
    uint refractionPreviousColorIndex;
    uint refractionPreviousStatisticsIndex;

    uint refractionColorUAV;
    uint refractionStatisticsUAV;
    uint refractionComposedUAV;
    // Bit 0: the previous history is valid (same extent, the previous frame, no history reset).
    uint refractionFlags;

    uint refractionMaxFrames;
    // The select mode's region origin (level-0 pixels).
    uint refractionOriginX;
    uint refractionOriginY;
    // The raw color's copy (history mode: written).
    uint refractionRawUAV;

    // The excess store (ForwardOutlierInput): the previous frame's (SRV) and this frame's (UAV).
    uint refractionPreviousExcessIndex;
    uint refractionExcessUAV;
}

// refractionFlags bit 1: the select mode (one refraction copy's level 0, over its region). Constants then: refractionRawIndex = the
// recording's color (glass drawn so far), refractionPreviousColorIndex = composed, refractionPreviousStatisticsIndex = the raw copy,
// refractionColorUAV = level 0 of the scene color chain, refractionStatisticsUAV / refractionComposedUAV = the region's end (x, y).
static const uint ForwardRefractionSelectMode = 2u;

void ForwardRefractionSelect(uint2 thread)
{
    const uint2 pixel = uint2(refractionOriginX, refractionOriginY) + thread;

    if(any(pixel >= uint2(refractionStatisticsUAV, refractionComposedUAV)) || any(pixel >= forwardRenderSize))
    {
        return;
    }

    Texture2D<float4> colorTexture = ResourceDescriptorHeap[refractionRawIndex];
    Texture2D<float4> composedTexture = ResourceDescriptorHeap[refractionPreviousColorIndex];
    Texture2D<float4> rawTexture = ResourceDescriptorHeap[refractionPreviousStatisticsIndex];
    const float4 color = colorTexture.Load(int3(pixel, 0));
    const float4 raw = rawTexture.Load(int3(pixel, 0));
    RWTexture2D<float4> level = ResourceDescriptorHeap[refractionColorUAV];
    // Bit-equal to the raw copy: no glass drawn here yet.
    level[pixel] = all(asuint(color.rgb) == asuint(raw.rgb)) ? composedTexture.Load(int3(pixel, 0)) : color;
}

// The sky's view depth (fp16-safe).
static const float ForwardRefractionSky = 60000.0f;
static const float ForwardRefractionFastFrames = 4.0f;

// The pixel's view depth (along the camera's centre ray; sky: ForwardRefractionSky).
float ForwardRefractionViewDepth(uint2 pixel)
{
    Texture2D<float> depthTexture = ResourceDescriptorHeap[forwardDepthIndex];
    const float depth = depthTexture.Load(int3(pixel, 0));

    if(!SceneDepthIsSurface(depth))
    {
        return ForwardRefractionSky;
    }

    const float2 uv = (float2(pixel) + 0.5f) / float2(forwardRenderSize);
    const float3 world = ForwardWorldAt(float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f), depth);
    const float3 forward = normalize(ForwardWorldAt(float2(0.0f, 0.0f), 0.5f) - forwardCameraPosition);
    return min(dot(world - forwardCameraPosition, forward), ForwardRefractionSky);
}

[numthreads(8, 8, 1)]
void CSForwardRefractionHistory(uint3 dispatchThread : SV_DispatchThreadID)
{
    if((refractionFlags & ForwardRefractionSelectMode) != 0u)
    {
        ForwardRefractionSelect(dispatchThread.xy);
        return;
    }

    const uint2 pixel = dispatchThread.xy;

    if(any(pixel >= forwardRenderSize))
    {
        return;
    }

    Texture2D<float4> raw = ResourceDescriptorHeap[refractionRawIndex];
    const int2 last = int2(forwardRenderSize) - 1;
    const float4 current = raw.Load(int3(pixel, 0));
    const float3 sample = all(isfinite(current.rgb)) ? max(current.rgb, 0.0f) : float3(0.0f, 0.0f, 0.0f);
    const float luminance = dot(sample, WorkingLuminanceWeights);
    const float viewDepth = ForwardRefractionViewDepth(pixel);
    float4 history = float4(0.0f, 0.0f, 0.0f, 0.0f);
    float4 statistics = float4(0.0f, 0.0f, 0.0f, 0.0f);
    float3 excess = float3(0.0f, 0.0f, 0.0f);

    if((refractionFlags & 1u) != 0u)
    {
        Texture2D<float4> motionTexture = ResourceDescriptorHeap[refractionMotionIndex];
        Texture2D<float4> previousColor = ResourceDescriptorHeap[refractionPreviousColorIndex];
        Texture2D<float4> previousStatistics = ResourceDescriptorHeap[refractionPreviousStatisticsIndex];
        Texture2D<float4> previousExcess = ResourceDescriptorHeap[refractionPreviousExcessIndex];
        const float4 motion = motionTexture.Load(int3(pixel, 0));
        const float2 previousUV = (float2(pixel) + 0.5f) / float2(forwardRenderSize) - motion.xy;
        // The G-buffer motion's z is the view-depth change (previous minus current, RTXDI's convention).
        const float expected = viewDepth >= ForwardRefractionSky ? ForwardRefractionSky : viewDepth + motion.z;
        const float tolerance = 0.1f * abs(expected) + 0.05f;

        if(all(previousUV >= 0.0f) && all(previousUV <= 1.0f))
        {
            const float2 position = previousUV * float2(forwardRenderSize) - 0.5f;
            const int2 base = int2(floor(position));
            const float2 fraction = position - float2(base);
            float4 colorSum = float4(0.0f, 0.0f, 0.0f, 0.0f);
            float4 statisticsSum = float4(0.0f, 0.0f, 0.0f, 0.0f);
            float3 excessSum = float3(0.0f, 0.0f, 0.0f);
            float weightSum = 0.0f;

            for(uint corner = 0; corner < 4u; ++corner)
            {
                const int2 offset = int2(corner & 1u, corner >> 1);
                const int2 tap = clamp(base + offset, 0, last);
                const float2 axis = lerp(1.0f - fraction, fraction, float2(offset));
                const float weight = axis.x * axis.y;
                const float4 tapStatistics = previousStatistics.Load(int3(tap, 0));

                if(weight > 0.0f && abs(tapStatistics.x - expected) <= tolerance)
                {
                    colorSum += weight * previousColor.Load(int3(tap, 0));
                    statisticsSum += weight * tapStatistics;
                    excessSum += weight * previousExcess.Load(int3(tap, 0)).rgb;
                    weightSum += weight;
                }
            }

            if(weightSum > 0.25f)
            {
                history = colorSum / weightSum;
                statistics = statisticsSum / weightSum;
                excess = excessSum / weightSum;
            }
        }
    }

    // Josh 21:27Z (specks in the smoothed background): the sample, outlier-aware (ForwardOutlierInput). The reference is the larger of
    // the history's mean and the 8 neighbours' raw mean, so a lone spike is spread over frames while an edge or a bright area passes.
    const bool historyValid = history.a > 0.0f && all(isfinite(history)) && all(isfinite(statistics)) && all(isfinite(excess));
    float neighbours = 0.0f;

    for(int y = -1; y <= 1; ++y)
    {
        for(int x = -1; x <= 1; ++x)
        {
            if(x != 0 || y != 0)
            {
                const float3 neighbour = raw.Load(int3(clamp(int2(pixel) + int2(x, y), 0, last), 0)).rgb;
                neighbours += all(isfinite(neighbour)) ? dot(max(neighbour, 0.0f), WorkingLuminanceWeights) : 0.0f;
            }
        }
    }

    excess = historyValid ? excess : float3(0.0f, 0.0f, 0.0f);
    const float reference = max(neighbours / 8.0f, historyValid ? dot(history.rgb, WorkingLuminanceWeights) : 0.0f);
    const float3 input = ForwardOutlierInput(sample, reference, excess);
    const float inputLuminance = dot(input, WorkingLuminanceWeights);

    const float maxFrames = float(max(refractionMaxFrames, 1u));
    float frames = 1.0f;
    float3 smoothed = input;
    float fast = inputLuminance;
    float moment1 = inputLuminance;
    float moment2 = inputLuminance * inputLuminance;

    if(historyValid)
    {
        frames = min(floor(history.a + 0.5f) + 1.0f, maxFrames);
        fast = lerp(statistics.y, inputLuminance, 1.0f / min(frames, ForwardRefractionFastFrames));
        moment1 = lerp(statistics.z, inputLuminance, 1.0f / frames);
        moment2 = lerp(statistics.w, inputLuminance * inputLuminance, 1.0f / frames);
        // The fast mean's expected deviation: an exponential mean over n frames has variance sigma^2 / (2n - 1).
        const float sigma = sqrt(max(moment2 - moment1 * moment1, 0.0f));
        const float fastDeviation = sigma * rsqrt(2.0f * ForwardRefractionFastFrames - 1.0f);
        const float slow = dot(history.rgb, WorkingLuminanceWeights);

        if(abs(fast - slow) > 3.0f * fastDeviation + 0.02f * max(slow, fast) + 1.0e-4f)
        {
            // A change the depth test cannot see: the mean restarts over a short window (and the moments with it).
            frames = min(frames, ForwardRefractionFastFrames);
            moment1 = lerp(moment1, inputLuminance, 1.0f / frames);
            moment2 = lerp(moment2, inputLuminance * inputLuminance, 1.0f / frames);
        }

        smoothed = lerp(history.rgb, input, 1.0f / frames);
    }

    if(!all(isfinite(smoothed)) || !all(isfinite(excess)))
    {
        smoothed = sample;
        frames = 1.0f;
        excess = float3(0.0f, 0.0f, 0.0f);
    }

    RWTexture2D<float4> colorOut = ResourceDescriptorHeap[refractionColorUAV];
    RWTexture2D<float4> statisticsOut = ResourceDescriptorHeap[refractionStatisticsUAV];
    colorOut[pixel] = float4(min(smoothed, 65504.0f), frames);
    statisticsOut[pixel] = float4(viewDepth, min(fast, 65504.0f), min(moment1, 65504.0f), min(moment2, 65504.0f));

    // Under (or within 8 pixels of) a transparent: the smoothed background.
    bool covered = false;

    if((forwardFlags & FORWARD_FRONT_DEPTH) != 0u)
    {
        Texture2D<float> frontDepth = ResourceDescriptorHeap[forwardFrontDepthIndex];

        for(int y = -1; y <= 1 && !covered; ++y)
        {
            for(int x = -1; x <= 1 && !covered; ++x)
            {
                covered = frontDepth.Load(int3(clamp(int2(pixel) + 8 * int2(x, y), 0, last), 0)) < 1.0f;
            }
        }
    }

    RWTexture2D<float4> composed = ResourceDescriptorHeap[refractionComposedUAV];
    composed[pixel] = covered ? float4(smoothed, current.a) : current;
    RWTexture2D<float4> rawOut = ResourceDescriptorHeap[refractionRawUAV];
    rawOut[pixel] = current;
    RWTexture2D<float4> excessOut = ResourceDescriptorHeap[refractionExcessUAV];
    excessOut[pixel] = float4(min(excess, 65504.0f), 0.0f);
}

// F3: one level of the scene color copy's chain from the level above: a 4 x 4 tent around the destination texel's 2 x 2 footprint
// (weights 1 3 3 1 per axis, edge texels clamped), which keeps the blurred levels free of the blocks a 2 x 2 box leaves. Root
// constants b6: source SRV, destination UAV, the region's end and (transparency perf) its start, in destination texels.
cbuffer ForwardDownsampleConstants : register(b6)
{
    uint downsampleSourceIndex;
    uint downsampleDestinationIndex;
    uint2 downsampleSize;
    uint2 downsampleOffset;
}

[numthreads(8, 8, 1)]
void CSForwardColorDownsample(uint3 dispatchThread : SV_DispatchThreadID)
{
    const uint2 texel = dispatchThread.xy + downsampleOffset;

    if(any(texel >= downsampleSize))
    {
        return;
    }

    Texture2D<float4> source = ResourceDescriptorHeap[downsampleSourceIndex];
    RWTexture2D<float4> destination = ResourceDescriptorHeap[downsampleDestinationIndex];
    uint2 sourceSize;
    source.GetDimensions(sourceSize.x, sourceSize.y);
    const int2 base = int2(texel * 2u) - 1;
    const float weights[4] = {1.0f, 3.0f, 3.0f, 1.0f};
    float4 sum = float4(0.0f, 0.0f, 0.0f, 0.0f);

    for(int y = 0; y < 4; ++y)
    {
        for(int x = 0; x < 4; ++x)
        {
            const int2 sourceTexel = clamp(base + int2(x, y), int2(0, 0), int2(sourceSize) - 1);
            sum += weights[x] * weights[y] * source.Load(int3(sourceTexel, 0));
        }
    }

    destination[texel] = sum / 64.0f;
}

// ------------------------------------------------------------------------------------------------------------------ F2 motion

// The fragment's motion in DLSS's convention (DlssInputPreparation.hlsl): previous = current + vector, render pixels, no jitter.
bool ForwardMotion(VSOutput input, out float2 motion)
{
    motion = float2(0.0f, 0.0f);
    const MotionInputs motionInputs = GetMotionInputs(input);
    const float4 current = motionInputs.currentClipPosition;
    const float4 previous = motionInputs.previousClipPosition;

    if(!all(isfinite(current)) || !all(isfinite(previous)) || abs(current.w) <= 1.0e-6f || abs(previous.w) <= 1.0e-6f)
    {
        return false;
    }

    const float2 currentUV = current.xy / current.w * float2(0.5f, -0.5f) + 0.5f;
    const float2 previousUV = previous.xy / previous.w * float2(0.5f, -0.5f) + 0.5f;
    motion = (previousUV - currentUV) * float2(forwardRenderSize);
    return all(isfinite(motion));
}

// The RR transparency layer's opacity (render target 0, opacity blend) and front-layer motion (render target 1, alpha selects).
// Every fragment of the layer writes its motion: the last one in draw order is the front-most, whose surface the layer's content
// mostly belongs to.
struct ForwardLayerOutput
{
    float4 opacity : SV_Target0;
    float4 motion : SV_Target1;
    // The layer color's alpha (coverage, 1 - mean T; the color's RGB is write-masked off).
    float4 coverage : SV_Target2;
};

ForwardLayerOutput PSForwardLayerOpacity(VSOutput input, bool isFrontFace : SV_IsFrontFace)
{
    const ForwardFragment fragment = ForwardShade(input, isFrontFace, false);
    float2 motion;
    const bool moving = ForwardMotion(input, motion);
    ForwardLayerOutput output;
    output.opacity = float4(fragment.valid ? 1.0f - fragment.transmittance : 0.0f, 1.0f);
    output.motion = float4(motion, 0.0f, fragment.valid && moving ? 1.0f : 0.0f);
    output.coverage = float4(0.0f, 0.0f, 0.0f, fragment.valid ? 1.0f - dot(fragment.transmittance, 1.0f / 3.0f) : 0.0f);
    return output;
}

// Super Resolution frames: the fragment's motion replaces the background's where it hides most of it.
float4 PSForwardMotion(VSOutput input, bool isFrontFace : SV_IsFrontFace) : SV_Target0
{
    const ForwardFragment fragment = ForwardShade(input, isFrontFace, false);
    float2 motion;
    const bool moving = ForwardMotion(input, motion);
    const bool hides = fragment.valid && 1.0f - dot(fragment.transmittance, 1.0f / 3.0f) > forwardMotionThreshold;
    return float4(motion, 0.0f, hides && moving ? 1.0f : 0.0f);
}
