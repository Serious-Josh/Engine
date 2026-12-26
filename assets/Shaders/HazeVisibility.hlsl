// The haze light cache (HazeVisibilityPass.h; HazeVisibility.hlsli describes the volume): the light that reaches the air of each froxel.
//   CSTraceLight      per froxel: rays over the whole sphere and one toward the sun (or moon) from a point of the froxel. A ray that leaves
//                     the scene brings the sky's radiance, one that hits brings the light that surface sends back: Path Tracing reads the
//                     SHARC radiance cache (HazeVisibilitySharc.hlsl, HAZE_SHARC 1), Ray Tracing shades the hit as its probes do
//                     (ProbeHitShading.hlsli). Their mean over the unoccluded sky's (R) and the sun's visibility go into the reprojected
//                     history.
//   CSIntegrateLight  per column: both in each slice, and their running mean from the camera.
// No test decides between indoors and outdoors: a closed dark room, a lit room, a forest floor and open air each get the light they get.
//   CSTrace, CSIntegrate  the visibility grid before it (2026-12-19, ENGINE_HAZE_LIGHT_CACHE=0): sky openness turned into an on/off weight.

#include "SceneDepth.hlsli"
#include "SceneRayMask.hlsli"
#include "HazeVisibility.hlsli"
#include "Common.hlsli"
#include "ProbeVolume.hlsli"
#include "ProbeHitShading.hlsli"
#include "SkyFrame.hlsli"

#ifndef HAZE_SHARC
#define HAZE_SHARC 0
#endif

#if HAZE_SHARC
#include "SharcNvCommon.hlsli"
#endif

cbuffer HazeVisibilityConstants : register(b0)
{
    // The unjittered camera's, and the previous frame's world to clip.
    row_major float4x4 inverseViewProjection;
    row_major float4x4 previousViewProjection;

    float3 cameraPosition;
    uint frameIndex;

    float3 previousCameraPosition;
    uint historyValid;

    // Toward the sun, or the moon while the sun is down.
    float3 directionToLight;
    // The air's extinction per metre at the camera.
    float extinction;

    uint depthIndex;
    uint previousIndex;
    uint tracedIndex;
    uint outputIndex;

    // The sky openness from which air starts to count as outdoors, and from which it fully does.
    float openLow;
    float openHigh;

    // The light cache (CSTraceLight, CSIntegrateLight) from here on.
    // The history's length beside the traced volume, as a share of historyFrames.
    uint previousLengthIndex;
    uint lengthIndex;

    // HAZE_LIGHT_*.
    uint lightFlags;
    // Rays over the sphere per froxel and frame, and the history's length in frames.
    uint ambientRays;
    float historyFrames;
    float emissionScale;

    // The environment: its equirectangular radiance and its diffuse irradiance cube.
    uint environmentIndex;
    uint irradianceIndex;
    uint instanceDataIndex;
    uint materialBufferIndex;

    // Ray Tracing (HAZE_LIGHT_HIT_SHADING): the shadow maps, the probes (0xFFFFFFFF: none) and the Light table.
    uint shadowDataIndex;
    uint probeDataIndex;
    uint lightBufferIndex;
    uint lightCount;

    // The scene's sun, which lights the hits, and the sky's frame data for the clouds' shadow on it (0xFFFFFFFF: none).
    float3 sunDirectionToLight;
    uint skyFrameInfoIndex;
    float3 sunRadiance;
    float padding1;

    // Path Tracing (HAZE_LIGHT_SHARC): the frame's SHARC cache (SharcNvConstants' read fields) and its stable copy (0: none).
    uint sharcHashEntriesIndex;
    uint sharcAccumulationIndex;
    uint sharcResolvedIndex;
    uint sharcCapacity;
    float3 sharcCameraPosition;
    float sharcSceneScale;
    float sharcRadianceScale;
    uint sharcStableIndex;
    uint2 padding2;
}

static const uint HAZE_LIGHT_SHARC = 1u;
static const uint HAZE_LIGHT_HIT_SHADING = 2u;
// AIR humidity H0 (MistLightingModel.h; off with ENGINE_MIST_AMBIENT_LEGACY=1): R over HazeLightReference (HazeVisibility.hlsli), uncapped.
static const uint HAZE_LIGHT_REFERENCE = 4u;

RaytracingAccelerationStructure scene : register(t0);
SamplerState linearClamp : register(s0);
SamplerState materialSampler : register(s1);

// The history's length in frames, and the rays a froxel with little history takes toward the sky.
static const float HISTORY_FRAMES = 32.0f;
static const uint NEW_FROXEL_RAYS = 4u;
// The light cache's history while the view moves: in open air, and behind a surface.
static const float MOVING_FRAMES = 32.0f;
static const float MOVING_SURFACE_FRAMES = 12.0f;
// The sun's history in deep shade.
static const float SHADE_SUN_FRAMES = 16.0f;
// Its filter across the columns, by distance from the centre.
static const float LIGHT_FILTER[3] = {0.375f, 0.25f, 0.0625f};
static const float SKY_RAY_LENGTH = 300.0f;
static const float SUN_RAY_LENGTH = 2000.0f;

uint Hash(uint x)
{
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

float Unit(uint hash)
{
    return float(hash >> 8) * (1.0f / 16777216.0f);
}

float3 ViewDirection(float2 uv)
{
    const float4 world = mul(inverseViewProjection, float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, SCENE_DEPTH_FAR, 1.0f));
    return normalize(world.xyz / world.w - cameraPosition);
}

bool Open(float3 origin, float3 direction, float length)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.001f;
    ray.TMax = length;
    // As the mist's sun rays: cutouts count as solid, glass (not in the mask) lets the light in.
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
    query.TraceRayInline(scene, RAY_FLAG_NONE, SCENE_RAY_MASK, ray);
    query.Proceed();
    return query.CommittedStatus() == COMMITTED_NOTHING;
}

// The traced volume: x the sky openness (cosine-weighted over the upper hemisphere), y the sun's visibility, z the history's length
// over HISTORY_FRAMES.
[numthreads(4, 4, 4)]
void CSTrace(uint3 froxel : SV_DispatchThreadID)
{
    if(any(froxel >= HAZE_VISIBILITY_SIZE))
    {
        return;
    }

    // Each froxel walks the same low-discrepancy sequences (the plastic constant's) from its own start.
    const uint seed = Hash(froxel.x + HAZE_VISIBILITY_SIZE.x * (froxel.y + HAZE_VISIBILITY_SIZE.y * froxel.z) + 1u);
    const float frame = float(frameIndex % 4096u);
    const float3 jitter = frac(float3(Unit(seed), Unit(Hash(seed)), Unit(Hash(seed + 1u))) +
        frame * float3(0.8191725134f, 0.6710436067f, 0.5497004779f));
    const float2 uv = (float2(froxel.xy) + jitter.xy) / float2(HAZE_VISIBILITY_SIZE.xy);
    const float3 direction = ViewDirection(uv);
    const float wanted = HazeVisibilityDistance(float(froxel.z) + jitter.z);
    float distance = wanted;

    // Never behind what the pixel sees: the air there is hidden, and would leak daylight from behind a wall into the room.
    Texture2D<float> depthTexture = ResourceDescriptorHeap[depthIndex];
    uint width;
    uint height;
    depthTexture.GetDimensions(width, height);
    const float depth = depthTexture.Load(int3(min(uint2(uv * float2(float(width), float(height))), uint2(width, height) - 1u), 0));

    if(SceneDepthIsSurface(depth))
    {
        const float4 world = mul(inverseViewProjection, float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, depth, 1.0f));
        const float surface = length(world.xyz / world.w - cameraPosition);
        distance = min(distance, max(surface - clamp(0.03f * surface, 0.02f, 0.25f), 0.0f));
    }

    const float3 origin = cameraPosition + direction * distance;

    // The history, at the froxel's centre.
    float3 history = float3(0.0f, 0.0f, 0.0f);

    if(historyValid != 0u)
    {
        const float2 centreUV = (float2(froxel.xy) + 0.5f) / float2(HAZE_VISIBILITY_SIZE.xy);
        const float3 centre = cameraPosition + ViewDirection(centreUV) * HazeVisibilityDistance(float(froxel.z) + 0.5f);
        const float4 clip = mul(previousViewProjection, float4(centre, 1.0f));

        if(clip.w > 0.0f)
        {
            const float2 previousUV = float2(clip.x / clip.w * 0.5f + 0.5f, 0.5f - clip.y / clip.w * 0.5f);

            if(all(previousUV >= 0.0f) && all(previousUV <= 1.0f))
            {
                Texture3D<float4> previous = ResourceDescriptorHeap[previousIndex];
                history = previous.SampleLevel(linearClamp, float3(previousUV,
                    HazeVisibilitySlice(length(centre - previousCameraPosition)) / float(HAZE_VISIBILITY_SIZE.z)), 0.0f).xyz;
            }
        }
    }

    float frames = history.z * HISTORY_FRAMES;

    // A froxel behind a surface holds the air in front of it, so what it remembers is soon wrong when the camera moves.
    if(distance < 0.8f * wanted)
    {
        frames = min(frames, 12.0f);
    }

    const uint rays = frames < 4.0f ? NEW_FROXEL_RAYS : 1u;
    float openness = 0.0f;

    for(uint index = 0u; index < rays; ++index)
    {
        // Cosine-weighted about +y.
        const float2 sequence = frac(float2(Unit(Hash(seed + 2u)), Unit(Hash(seed + 3u))) +
            (frame * float(NEW_FROXEL_RAYS) + float(index)) * float2(0.7548776662f, 0.5698402910f));
        const float sine = sqrt(sequence.x);
        const float angle = 6.2831853f * sequence.y;
        openness += Open(origin, float3(sine * cos(angle), sqrt(1.0f - sequence.x), sine * sin(angle)), SKY_RAY_LENGTH) ? 1.0f : 0.0f;
    }

    openness /= float(rays);
    const float sun = directionToLight.y > -0.05f && Open(origin, directionToLight, SUN_RAY_LENGTH) ? 1.0f : 0.0f;
    const float length = min(frames + 1.0f, HISTORY_FRAMES);
    RWTexture3D<unorm float4> traced = ResourceDescriptorHeap[tracedIndex];
    traced[froxel] = float4(lerp(history.xy, float2(openness, sun), 1.0f / length), length / HISTORY_FRAMES, 0.0f);
}

[numthreads(8, 8, 1)]
void CSIntegrate(uint3 thread : SV_DispatchThreadID)
{
    if(any(thread.xy >= HAZE_VISIBILITY_SIZE.xy))
    {
        return;
    }

    Texture3D<float4> traced = ResourceDescriptorHeap[tracedIndex];
    RWTexture3D<unorm float4> output = ResourceDescriptorHeap[outputIndex];
    const int2 last = int2(HAZE_VISIBILITY_SIZE.xy) - 1;
    float2 seen = float2(0.0f, 0.0f);
    float total = 0.0f;
    float start = 0.0f;

    for(uint slice = 0u; slice < HAZE_VISIBILITY_SIZE.z; ++slice)
    {
        // A 3 x 3 tent across the columns: the openness of few rays is noisy.
        float2 visibility = float2(0.0f, 0.0f);

        [unroll]
        for(int tap = 0; tap < 9; ++tap)
        {
            const int2 offset = int2(tap % 3, tap / 3) - 1;
            const float weight = (offset.x == 0 ? 0.5f : 0.25f) * (offset.y == 0 ? 0.5f : 0.25f);
            visibility += weight * traced.Load(int4(clamp(int2(thread.xy) + offset, int2(0, 0), last), slice, 0)).xy;
        }

        // Air that sees enough of the sky is outdoors and keeps all its haze, as without this volume; elsewhere only sunbeams do.
        const float sky = smoothstep(openLow, openHigh, visibility.x);
        const float2 weights = float2(sky, max(visibility.y, sky));
        // The slice's share of what the column scatters toward the camera.
        const float end = HazeVisibilityDistance(float(slice + 1u));
        const float share = extinction * end > 1.0e-3f ? exp(-extinction * start) - exp(-extinction * end) : extinction * (end - start);
        const float positive = max(share, 1.0e-12f * (end - start));
        seen += positive * weights;
        total += positive;
        output[uint3(thread.xy, slice)] = (seen / total).xxxy;
        output[uint3(thread.xy, slice + HAZE_VISIBILITY_SIZE.z)] = weights.xxxy;
        start = end;
    }
}

// ---------------------------------------------------------------------------------------------------------------- the light cache

// R is stored up to this, and a single ray counts up to twice as much (a ray that happens to find a lamp would flicker).
static const float HAZE_LIGHT_MAXIMUM = 4.0f;
// HAZE_LIGHT_REFERENCE: R is stored up to this (within half precision), and once a froxel has a history a single ray counts up to twice
// HAZE_LIGHT_MAXIMUM times the larger of 1 and that history, per channel (a room lit far above the sky's light keeps its lamps' light,
// and a ray that happens to find a lamp still does not flicker).
static const float HAZE_LIGHT_STORED_MAXIMUM = 60000.0f;
// The sky is read from the mip about this many texels wide: few rays meet a smooth sky.
static const float HAZE_SKY_TEXELS = 32.0f;

// The unoccluded sky's mean radiance over all directions, as the haze's ambient light takes it (EditorMist.hlsl EnvironmentRadiance).
float3 HazeEnvironmentRadiance()
{
    if(irradianceIndex == 0xFFFFFFFFu)
    {
        return 0.0f;
    }

    TextureCube<float4> irradiance = ResourceDescriptorHeap[irradianceIndex];
    const float3 axes[6] = {float3(1, 0, 0), float3(-1, 0, 0), float3(0, 1, 0), float3(0, -1, 0), float3(0, 0, 1), float3(0, 0, -1)};
    float3 sum = 0.0f;

    [unroll]
    for(uint axis = 0u; axis < 6u; ++axis)
    {
        sum += irradiance.SampleLevel(linearClamp, axes[axis], 0.0f).rgb;
    }

    return sum / (6.0f * PI);
}

float3 HazeSkyRadiance(float3 direction)
{
    if(environmentIndex == 0xFFFFFFFFu)
    {
        return 0.0f;
    }

    Texture2D<float4> environment = ResourceDescriptorHeap[environmentIndex];
    uint width;
    uint height;
    uint levels;
    environment.GetDimensions(0u, width, height, levels);
    const float mip = clamp(log2(float(width) / HAZE_SKY_TEXELS), 0.0f, float(levels - 1u));
    const float3 radiance = environment.SampleLevel(linearClamp, DirectionToEquirectangularUV(direction), mip).rgb;
    return all(isfinite(radiance)) ? max(radiance, 0.0f) : 0.0f;
}

#if HAZE_SHARC
// The cache's outgoing radiance at a hit (position, geometric normal facing the ray): the entry's stable value, else its resolved one
// (as ForwardTransparency.hlsl ForwardSharcRadiance, but the hit's own voxel only: the rays' mean hides the voxels). False without an entry.
bool HazeSharcRadiance(float3 position, float3 normal, out float3 radiance)
{
    radiance = 0.0f;
    SharcNvConstants constants = (SharcNvConstants)0;
    constants.hashEntriesIndex = sharcHashEntriesIndex;
    constants.accumulationIndex = sharcAccumulationIndex;
    constants.resolvedIndex = sharcResolvedIndex;
    constants.capacity = sharcCapacity;
    constants.cameraPosition = sharcCameraPosition;
    constants.sceneScale = sharcSceneScale;
    constants.radianceScale = sharcRadianceScale;
    const SharcParameters parameters = SharcNvParameters(constants);
    SharcHitData hit;
    hit.positionWorld = position;
    hit.normalWorld = normal;

    if(sharcStableIndex != 0u)
    {
        const HashGridKey key = HashGridComputeSpatialHash(position, normal, parameters.hashGridParameters);
        HashGridIndex index;
        uint bucketOffset;

        if(!HashGridFind(parameters.hashGridData, key, HashGridGetBaseSlot(key, parameters.hashGridData.capacity),
            HASH_GRID_HASH_MAP_BUCKET_SIZE, index, bucketOffset))
        {
            return false;
        }

        RWStructuredBuffer<uint4> stable = ResourceDescriptorHeap[sharcStableIndex];
        const uint4 stored = stable[index];

        if((stored.y >> 16) != 0u && stored.z == uint(key) && stored.w == uint(key >> 32))
        {
            radiance = float3(f16tof32(stored.x), f16tof32(stored.x >> 16), f16tof32(stored.y));

            if(all(isfinite(radiance)))
            {
                return true;
            }
        }
    }

    return SharcGetCachedRadiance(parameters, hit, radiance, false) && all(isfinite(radiance));
}
#endif

// The sun's irradiance at a hit (normal facing the ray): through the clouds, and one shadow ray.
float3 HazeSunIrradiance(float3 position, float3 normal)
{
    const float cosine = saturate(dot(normal, sunDirectionToLight));

    if(cosine <= 0.0f || !any(sunRadiance > 0.0f) || !Open(position + normal * 0.01f, sunDirectionToLight, SUN_RAY_LENGTH))
    {
        return 0.0f;
    }

    return sunRadiance * (cosine * SkyFrameCloudShadow(skyFrameInfoIndex, position));
}

// The radiance one ray over the sphere brings to the froxel's point. previousAmbient: the froxel's own mean radiance so far, which stands
// in for the light at hits nothing else knows about.
float3 HazeIncomingRadiance(float3 origin, float3 direction, float3 previousAmbient, out bool missed)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.001f;
    ray.TMax = SKY_RAY_LENGTH;
    // Cutouts count as solid and glass lets the light in, as for Open's rays.
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
    query.TraceRayInline(scene, RAY_FLAG_NONE, SCENE_RAY_MASK, ray);
    query.Proceed();
    missed = query.CommittedStatus() != COMMITTED_TRIANGLE_HIT;

    if(missed)
    {
        return HazeSkyRadiance(direction);
    }

    if(instanceDataIndex == 0xFFFFFFFFu || materialBufferIndex == 0xFFFFFFFFu)
    {
        return 0.5f * previousAmbient;
    }

    StructuredBuffer<RayTracingInstanceData> instances = ResourceDescriptorHeap[instanceDataIndex];
    const RayTracingInstanceData instance = instances[query.CommittedInstanceID()];
    const uint primitive = COMMITTED_TRIANGLE_INDEX(query);
    float3 normal = ProbeHitNormal(instance, primitive, (float3x3)query.CommittedWorldToObject3x4(), direction);
    const bool backFace = dot(normal, direction) > 0.0f;
    normal = backFace ? -normal : normal;
    const float3 position = origin + direction * query.CommittedRayT();
    float3 cached = 0.0f;
    bool found = false;

#if HAZE_SHARC
    found = HazeSharcRadiance(position, normal, cached);
#endif

    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    uint materialCount;
    uint materialStride;
    materials.GetDimensions(materialCount, materialStride);
    const uint hitMaterial = ResolveHitMaterial(instance, primitive);
    float3 albedo;
    float3 emission;
    ProbeHitMaterial(materials, materialCount, hitMaterial, materialSampler, emissionScale, albedo, emission);

    if(found)
    {
        // The cache holds reflected light only. Its training caps each sample's luminance (Renderer's SharcReSTIRPTDepositLimit), far below
        // what ground in full daylight sends back, so it counts as at least the sunlight the hit reflects.
        return max(cached, albedo * INV_PI * HazeSunIrradiance(position, normal)) + emission;
    }

#if !HAZE_SHARC
    if((lightFlags & HAZE_LIGHT_HIT_SHADING) != 0u)
    {
        // The back of a one-sided surface is dark, as for the probes' rays.
        if(backFace && !(hitMaterial < materialCount && (materials[hitMaterial].opacityFlags & GPU_MATERIAL_OPACITY_TWO_SIDED) != 0u))
        {
            return 0.0f;
        }

        const float4 probes = ProbeVolumeIrradiance(probeDataIndex, linearClamp, position, normal, direction);
        float3 sun = sunRadiance * SkyFrameCloudShadow(skyFrameInfoIndex, position);

        // Past the probes the hit may lie past the cascades too, which count as lit there: ask the scene.
        if(probes.w < 1.0f && any(sun > 0.0f) && dot(normal, sunDirectionToLight) > 0.0f)
        {
            sun = Open(position + normal * 0.01f, sunDirectionToLight, SUN_RAY_LENGTH) ? sun : 0.0f;
        }

        float3 irradiance = ProbeHitLightIrradiance(scene, linearClamp, shadowDataIndex, instanceDataIndex, materialBufferIndex,
            lightBufferIndex, lightCount, sunDirectionToLight, sun, position, normal);
        // What the probes do not cover: the sky's irradiance, as far as this froxel sees of it (a room far away stays dark).
        float3 sky = 0.0f;

        if(probes.w < 1.0f && irradianceIndex != 0xFFFFFFFFu)
        {
            TextureCube<float4> environment = ResourceDescriptorHeap[irradianceIndex];
            sky = min(environment.SampleLevel(linearClamp, normal, 0.0f).rgb, PI * previousAmbient);
        }

        irradiance += lerp(sky, probes.rgb, probes.w);
        return albedo * INV_PI * irradiance + emission;
    }
#endif

    // Nothing knows this hit's light: the froxel's own mean light, and the sun. Open sunlit ground needs the latter: paths rarely meet a
    // second surface there, so the cache has few entries, and its air would lose the light the ground sends up.
    return albedo * INV_PI * (PI * previousAmbient + HazeSunIrradiance(position, normal)) + emission;
}

// The traced volume: rgb R, the froxel's mean incoming radiance over the unoccluded sky's (HAZE_LIGHT_REFERENCE: over HazeLightReference),
// a the sun's visibility; beside it the history's length over historyFrames.
[numthreads(4, 4, 4)]
void CSTraceLight(uint3 froxel : SV_DispatchThreadID)
{
    if(any(froxel >= HAZE_VISIBILITY_SIZE))
    {
        return;
    }

    // The froxel's point this frame, as in CSTrace.
    const uint seed = Hash(froxel.x + HAZE_VISIBILITY_SIZE.x * (froxel.y + HAZE_VISIBILITY_SIZE.y * froxel.z) + 1u);
    const float frame = float(frameIndex % 4096u);
    const float3 jitter = frac(float3(Unit(seed), Unit(Hash(seed)), Unit(Hash(seed + 1u))) +
        frame * float3(0.8191725134f, 0.6710436067f, 0.5497004779f));
    const float2 uv = (float2(froxel.xy) + jitter.xy) / float2(HAZE_VISIBILITY_SIZE.xy);
    const float3 direction = ViewDirection(uv);
    const float wanted = HazeVisibilityDistance(float(froxel.z) + jitter.z);
    float distance = wanted;

    // Never behind what the pixel sees: the air there is hidden, and would leak daylight from behind a wall into the room.
    Texture2D<float> depthTexture = ResourceDescriptorHeap[depthIndex];
    uint width;
    uint height;
    depthTexture.GetDimensions(width, height);
    const float depth = depthTexture.Load(int3(min(uint2(uv * float2(float(width), float(height))), uint2(width, height) - 1u), 0));

    if(SceneDepthIsSurface(depth))
    {
        const float4 world = mul(inverseViewProjection, float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, depth, 1.0f));
        const float surface = length(world.xyz / world.w - cameraPosition);
        distance = min(distance, max(surface - clamp(0.03f * surface, 0.02f, 0.25f), 0.0f));
    }

    const float3 origin = cameraPosition + direction * distance;

    // The history, at the froxel's centre.
    float4 history = 0.0f;
    float frames = 0.0f;
    // How far the view moved the froxel since the last frame, in froxels.
    float moved = 1.0f;

    if(historyValid != 0u)
    {
        const float2 centreUV = (float2(froxel.xy) + 0.5f) / float2(HAZE_VISIBILITY_SIZE.xy);
        const float3 centre = cameraPosition + ViewDirection(centreUV) * HazeVisibilityDistance(float(froxel.z) + 0.5f);
        const float4 clip = mul(previousViewProjection, float4(centre, 1.0f));

        if(clip.w > 0.0f)
        {
            const float2 previousUV = float2(clip.x / clip.w * 0.5f + 0.5f, 0.5f - clip.y / clip.w * 0.5f);

            if(all(previousUV >= 0.0f) && all(previousUV <= 1.0f))
            {
                Texture3D<float4> previous = ResourceDescriptorHeap[previousIndex];
                Texture3D<float> previousLength = ResourceDescriptorHeap[previousLengthIndex];
                const float3 coordinate = float3(previousUV,
                    HazeVisibilitySlice(length(centre - previousCameraPosition)) / float(HAZE_VISIBILITY_SIZE.z));
                moved = length(coordinate * float3(HAZE_VISIBILITY_SIZE) - (float3(froxel) + 0.5f));
                history = previous.SampleLevel(linearClamp, coordinate, 0.0f);
                frames = previousLength.SampleLevel(linearClamp, coordinate, 0.0f) * historyFrames;
            }
        }
    }

    // A moving view keeps less history, so that the light does not trail; least behind a surface, where the froxel holds the air in front
    // of it and what it remembers is soon wrong. A still view keeps all of it: there the haze's noise shows most.
    const float movingFrames = distance < 0.8f * wanted ? MOVING_SURFACE_FRAMES : MOVING_FRAMES;
    frames = min(frames, lerp(historyFrames, movingFrames, saturate(moved * 20.0f)));

    float3 environment = 0.0f;

    if(WaveIsFirstLane())
    {
        environment = HazeEnvironmentRadiance();
    }

    environment = WaveReadLaneFirst(environment);
    const bool reference = (lightFlags & HAZE_LIGHT_REFERENCE) != 0u;

    if(reference)
    {
        environment = HazeLightReference(environment);
    }

    const float3 previousAmbient = history.rgb * environment;
    const uint rays = frames < 4.0f ? max(ambientRays, NEW_FROXEL_RAYS) : ambientRays;
    // HAZE_LIGHT_REFERENCE: a new froxel (few frames, several rays) takes its rays as they are.
    const float3 rayMaximum = frames < 4.0f ? HAZE_LIGHT_STORED_MAXIMUM : 2.0f * HAZE_LIGHT_MAXIMUM * max(history.rgb, 1.0f);
    float3 light = 0.0f;
    float open = 0.0f;

    for(uint index = 0u; index < rays; ++index)
    {
        // Uniform over the sphere.
        const float2 sequence = frac(float2(Unit(Hash(seed + 2u)), Unit(Hash(seed + 3u))) +
            (frame * float(NEW_FROXEL_RAYS) + float(index)) * float2(0.7548776662f, 0.5698402910f));
        const float cosine = 1.0f - 2.0f * sequence.x;
        const float sine = sqrt(saturate(1.0f - cosine * cosine));
        const float angle = 2.0f * PI * sequence.y;
        bool missed;
        const float3 radiance = HazeIncomingRadiance(origin, float3(sine * cos(angle), cosine, sine * sin(angle)), previousAmbient, missed);
        if(reference)
        {
            light += clamp(radiance / environment, 0.0f, rayMaximum);
        }
        else
        {
            light += clamp(radiance / max(environment, 1.0e-6f), 0.0f, 2.0f * HAZE_LIGHT_MAXIMUM);
        }

        open += missed ? 1.0f : 0.0f;
    }

    light = min(light / float(rays), reference ? HAZE_LIGHT_STORED_MAXIMUM : HAZE_LIGHT_MAXIMUM);
    light = all(isfinite(light)) ? light : history.rgb;
    // The sun below the horizon still lights high air: that light takes the air's openness (open ground sees half the sphere).
    const float sun = directionToLight.y > 0.0f ? (Open(origin, directionToLight, SUN_RAY_LENGTH) ? 1.0f : 0.0f) : 2.0f * open / float(rays);
    const float length = min(frames + 1.0f, historyFrames);
    RWTexture3D<float4> traced = ResourceDescriptorHeap[tracedIndex];
    RWTexture3D<unorm float> tracedLength = ResourceDescriptorHeap[lengthIndex];
    // Deep shade remembers the sun for fewer frames: there a ray reaches it only now and then, and a long history would draw each such hit
    // out into a slow flicker.
    const float sunFrames = min(length, lerp(SHADE_SUN_FRAMES, historyFrames, saturate((history.a - 0.1f) * 5.0f)));
    traced[froxel] = lerp(history, float4(light, sun), 1.0f / float4(length.xxx, sunFrames));
    tracedLength[froxel] = length / historyFrames;
}

[numthreads(8, 8, 1)]
void CSIntegrateLight(uint3 thread : SV_DispatchThreadID)
{
    if(any(thread.xy >= HAZE_VISIBILITY_SIZE.xy))
    {
        return;
    }

    Texture3D<float4> traced = ResourceDescriptorHeap[tracedIndex];
    RWTexture3D<float4> output = ResourceDescriptorHeap[outputIndex];
    const int2 last = int2(HAZE_VISIBILITY_SIZE.xy) - 1;
    float4 seen = 0.0f;
    float total = 0.0f;
    float start = 0.0f;

    for(uint slice = 0u; slice < HAZE_VISIBILITY_SIZE.z; ++slice)
    {
        // A 5 x 5 binomial filter across the columns: the light of few rays is noisy.
        float4 weights = 0.0f;

        [unroll]
        for(int tap = 0; tap < 25; ++tap)
        {
            const int2 offset = int2(tap % 5, tap / 5) - 2;
            const float weight = LIGHT_FILTER[abs(offset.x)] * LIGHT_FILTER[abs(offset.y)];
            weights += weight * traced.Load(int4(clamp(int2(thread.xy) + offset, int2(0, 0), last), slice, 0));
        }

        weights.a = saturate(weights.a);
        // The slice's share of what the column scatters toward the camera.
        const float end = HazeVisibilityDistance(float(slice + 1u));
        const float share = extinction * end > 1.0e-3f ? exp(-extinction * start) - exp(-extinction * end) : extinction * (end - start);
        const float positive = max(share, 1.0e-12f * (end - start));
        seen += positive * weights;
        total += positive;
        output[uint3(thread.xy, slice)] = seen / total;
        output[uint3(thread.xy, slice + HAZE_VISIBILITY_SIZE.z)] = weights;
        start = end;
    }
}
