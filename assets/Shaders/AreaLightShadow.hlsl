// Area lights (A3, decision AL4; stochastic since A6): Ray Tracing (Legacy) mode's Area Light shadows, as a ratio (Heitz, Hill
// and McGuire 2018): the composite's unshadowed LTC light times the share of the pixel's Area Light irradiance that arrives
// unoccluded. Every Area Light is covered at a fixed cost of one shadow ray per pixel: the pixel picks one Area Light from its
// light-grid tile (all Area Lights when the grid is missing or overflowed) in proportion to a cheap unshadowed estimate of its
// irradiance (weighted reservoir sampling), then one point on that panel, and traces one ray. The ratio of the irradiance
// estimates with and without the ray's visibility (both over the selection density) is accumulated as two sums over frames
// (reprojected, depth-checked) and filtered across the screen; the composite divides them. The ratio is shared by all of the
// pixel's Area Lights (a irradiance-weighted pooled visibility, as stochastic light-grid shadows are).
// The panels are not in the scene's acceleration structure, so they never shadow themselves, each other or other lights.
// CSAreaShadowTrace: the ray, the reprojected history and its blend (R: visible estimate, G: unshadowed estimate).
// CSAreaShadowFilter: a 5 x 5 depth- and normal-aware filter of the blend, which the composite reads.
#include "SceneDepth.hlsli"
#include "SceneLights.hlsli"
#include "SceneRayMask.hlsli"
#include "MaterialAlphaTest.hlsli"

static const uint AREA_SHADOW_TILE_SIZE = 16u;
static const uint AREA_SHADOW_TILE_BYTES = 1024u;
static const uint AREA_SHADOW_TILE_OVERFLOW = 0xFFFFFFFFu;

struct AreaShadowConstants
{
    row_major float4x4 inverseViewProjection;
    row_major float4x4 previousViewProjection;

    uint depthIndex;
    uint geometricNormalIndex;
    uint lightBufferIndex;
    uint frameIndex;

    uint historyIndex;
    uint outputIndex;
    uint previousDepthIndex;
    uint outputDepthIndex;

    uint filterInputIndex;
    uint filterOutputIndex;
    uint instanceDataIndex;
    uint materialBufferIndex;

    uint width;
    uint height;
    uint areaCount;
    uint historyValid;

    // The composite's light grid (LightTiles.hlsl): its lists and tile count across (0: none), and the table's light count.
    uint tileListIndex;
    uint tilesX;
    uint lightCount;
    uint padding;
};

ConstantBuffer<AreaShadowConstants> areaShadow : register(b0);
RaytracingAccelerationStructure areaShadowScene : register(t0);

uint AreaShadowHash(uint value)
{
    value ^= value >> 16;
    value *= 0x7FEB352Du;
    value ^= value >> 15;
    value *= 0x846CA68Bu;
    value ^= value >> 16;
    return value;
}

float AreaShadowRandom(inout uint state)
{
    state = AreaShadowHash(state);
    return float(state >> 8) * (1.0f / 16777216.0f);
}

float3 AreaShadowWorldPosition(uint2 pixel, float depth)
{
    const float2 uv = (float2(pixel) + 0.5f) / float2(areaShadow.width, areaShadow.height);
    float4 world = mul(areaShadow.inverseViewProjection, float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, depth, 1.0f));
    return world.xyz / world.w;
}

bool AreaShadowOccluded(float3 origin, float3 direction, float distance)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.0f;
    ray.TMax = distance;
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | PTS_RQ_SKIP_PROCEDURAL> query;
    query.TraceRayInline(areaShadowScene, RAY_FLAG_NONE, SHADOW_RAY_MASK, ray);
    MATERIAL_ALPHA_TEST_PROCEED_SHADOW(query, areaShadow.instanceDataIndex, areaShadow.materialBufferIndex)
    return query.CommittedStatus() != COMMITTED_NOTHING;
}

// A cheap unshadowed irradiance estimate of an Area Light record at a surface point, for selection only: the panel's
// luminance times its face area over the squared distance (no closer than the panel's bounding radius), with cosines widened
// by the panel's angular radius so that any panel partly above either horizon keeps a positive weight, and the range window.
float AreaShadowSelectionWeight(GPULight light, float3 position, float3 normal)
{
    const float3 toCentre = light.position - position;
    const float distanceSquared = dot(toCentre, toCentre);
    const float radius = max(light.padding.y, 1.0e-4f);
    const float distance = sqrt(max(distanceSquared, 1.0e-12f));
    const float3 direction = toCentre / distance;
    const float sine = min(radius / distance, 1.0f);
    const float receiver = saturate((dot(normal, direction) + sine) / (1.0f + sine));
    float emitterCosine = -dot(light.direction, direction);
    emitterCosine = light.padding.x > 1.5f ? abs(emitterCosine) : emitterCosine;
    const float emitter = saturate((emitterCosine + sine) / (1.0f + sine));
    const float window = AreaLightRangeWindow(light.range, distance);
    const float luminance = dot(max(light.radiance, 0.0f), float3(0.2126f, 0.7152f, 0.0722f));
    return luminance * light.cosInnerCone * receiver * emitter * window / max(distanceSquared, radius * radius);
}

// One stochastic estimate pair at a surface point: the selected panel's irradiance through one point, with (x) and without (y)
// the ray's visibility, both over the selection density and in units of the selection weights' sum (so near 1 where the
// estimate is good). (0, 0) where no Area Light reaches the point.
float2 AreaShadowEstimate(float3 position, float3 normal, uint2 pixel, inout uint state)
{
    bool tileList = false;
    uint tileBase = 0u;
    uint candidates = areaShadow.areaCount;

    if(areaShadow.tilesX != 0u && areaShadow.lightCount != 0u)
    {
        ByteAddressBuffer tileLists = ResourceDescriptorHeap[areaShadow.tileListIndex];
        const uint2 tile = pixel / AREA_SHADOW_TILE_SIZE;
        tileBase = (tile.x + areaShadow.tilesX * tile.y) * AREA_SHADOW_TILE_BYTES;
        const uint tileCount = tileLists.Load(tileBase);

        if(tileCount != AREA_SHADOW_TILE_OVERFLOW)
        {
            tileList = true;
            candidates = min(tileCount, areaShadow.lightCount);
        }
    }

    // Weighted reservoir sampling over the candidates: the selected light ends with probability weight / total.
    float total = 0.0f;
    float selectedWeight = 0.0f;
    GPULight selected = (GPULight)0;
    StructuredBuffer<GPULight> lights = ResourceDescriptorHeap[areaShadow.lightBufferIndex];
    SceneLightSetBufferIndex(areaShadow.lightBufferIndex);

    [loop]
    for(uint candidate = 0u; candidate < candidates; ++candidate)
    {
        GPULight light = (GPULight)0;

        if(tileList)
        {
            ByteAddressBuffer tileLists = ResourceDescriptorHeap[areaShadow.tileListIndex];
            light = lights[tileLists.Load(tileBase + 4u + candidate * 4u)];

            if(light.type != SCENE_LIGHT_AREA)
            {
                continue;
            }
        }
        else
        {
            const AreaLight area = SceneAreaLightLoad(areaShadow.lightBufferIndex, candidate);

            if(!area.valid)
            {
                continue;
            }

            // The record's fields the weight reads, from the extension (the table index is not kept there).
            light.type = SCENE_LIGHT_AREA;
            light.position = area.centre;
            light.direction = area.normal;
            light.radiance = area.averageRadiance;
            light.range = area.signedRange;
            light.cosInnerCone = area.faceArea;
            light.padding = float3((area.flags & AREA_LIGHT_FLAG_TWO_SIDED) != 0u ? 2.0f : 1.0f,
                sqrt(area.halfWidth * area.halfWidth + area.halfHeight * area.halfHeight), float(candidate));
        }

        const float weight = AreaShadowSelectionWeight(light, position, normal);

        if(!(weight > 0.0f) || !isfinite(weight))
        {
            continue;
        }

        total += weight;

        if(AreaShadowRandom(state) * total < weight)
        {
            selected = light;
            selectedWeight = weight;
        }
    }

    if(!(total > 0.0f) || !(selectedWeight > 0.0f))
    {
        return float2(0.0f, 0.0f);
    }

    const AreaLight area = SceneAreaLightLoad(areaShadow.lightBufferIndex, uint(selected.padding.z));

    if(!area.valid)
    {
        return float2(0.0f, 0.0f);
    }

    // One point on the panel, uniform in area.
    const float2 square = float2(AreaShadowRandom(state), AreaShadowRandom(state));
    float2 local;

    if((area.flags & AREA_LIGHT_FLAG_DISK) != 0u)
    {
        local = AreaLightSquareToDisk(square) * area.halfWidth;
    }
    else
    {
        local = (square * 2.0f - 1.0f) * float2(area.halfWidth, area.halfHeight);
    }

    const float3 target = area.centre + area.tangent * local.x + area.bitangent * local.y;
    const float3 toTarget = target - position;
    const float distanceSquared = dot(toTarget, toTarget);

    if(!(distanceSquared > 1.0e-10f))
    {
        return float2(0.0f, 0.0f);
    }

    const float distance = sqrt(distanceSquared);
    const float3 direction = toTarget / distance;
    const float receiverCosine = dot(normal, direction);
    const float facing = -dot(area.normal, direction);
    const float emitterCosine = (area.flags & AREA_LIGHT_FLAG_TWO_SIDED) != 0u ? abs(facing) : facing;

    if(receiverCosine <= 0.0f || emitterCosine <= 0.0f)
    {
        return float2(0.0f, 0.0f);
    }

    // Light a barn door hides has no weight: the flaps are the composite's (clipped polygon), not shadows.
    if((area.flags & AREA_LIGHT_FLAG_BARN_DOORS) != 0u && facing > 0.0f &&
        AreaLightBarnDoorsBlock(area, local, float3(-dot(direction, area.tangent), -dot(direction, area.bitangent), facing)))
    {
        return float2(0.0f, 0.0f);
    }

    // Irradiance through this point (luminance), over the selection probability selectedWeight / total, in units of total.
    const float luminance = dot(max(area.averageRadiance, 0.0f), float3(0.2126f, 0.7152f, 0.0722f));
    const float window = AreaLightRangeWindow(area.signedRange, length(area.centre - position));
    const float unshadowed = luminance * window * area.faceArea * receiverCosine * emitterCosine / distanceSquared /
        selectedWeight;

    if(!(unshadowed > 0.0f) || !isfinite(unshadowed))
    {
        return float2(0.0f, 0.0f);
    }

    const float scale = max(1.0f, length(position) * 1.0e-4f);
    const float3 origin = position + normal * (1.0e-3f * scale);
    const bool occluded = AreaShadowOccluded(origin, direction, max(distance * (1.0f - 1.0e-3f) - 1.0e-3f * scale, 0.0f));
    // Bounded so one unlucky sample (a grazing selection weight) cannot dominate the accumulated sums.
    const float bounded = min(unshadowed, 16.0f);
    return float2(occluded ? 0.0f : bounded, bounded);
}

[numthreads(8, 8, 1)]
void CSAreaShadowTrace(uint3 thread : SV_DispatchThreadID)
{
    const uint2 pixel = thread.xy;

    if(pixel.x >= areaShadow.width || pixel.y >= areaShadow.height)
    {
        return;
    }

    Texture2D<float> depthTexture = ResourceDescriptorHeap[areaShadow.depthIndex];
    Texture2D<float4> normalTexture = ResourceDescriptorHeap[areaShadow.geometricNormalIndex];
    Texture2D<float4> history = ResourceDescriptorHeap[areaShadow.historyIndex];
    Texture2D<float> previousDepth = ResourceDescriptorHeap[areaShadow.previousDepthIndex];
    RWTexture2D<float4> output = ResourceDescriptorHeap[areaShadow.outputIndex];
    RWTexture2D<float> outputDepth = ResourceDescriptorHeap[areaShadow.outputDepthIndex];
    const float depth = depthTexture.Load(int3(pixel, 0));
    outputDepth[pixel] = depth;

    if(!SceneDepthIsSurface(depth))
    {
        output[pixel] = float4(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }

    const float3 position = AreaShadowWorldPosition(pixel, depth);
    const float3 normal = normalize(normalTexture.Load(int3(pixel, 0)).xyz);
    uint state = AreaShadowHash(pixel.x * 0x8DA6B343u ^ pixel.y * 0xD8163841u ^ areaShadow.frameIndex * 0xCB1AB31Fu);
    const float4 current = float4(AreaShadowEstimate(position, normal, pixel, state), 0.0f, 0.0f);

    // The history where this point was last frame, if that pixel saw the same surface.
    float4 blended = current;

    if(areaShadow.historyValid != 0u)
    {
        const float4 previousClip = mul(areaShadow.previousViewProjection, float4(position, 1.0f));

        if(previousClip.w > 0.0f)
        {
            const float3 previousNdc = previousClip.xyz / previousClip.w;
            const float2 previousUv = float2(previousNdc.x * 0.5f + 0.5f, 0.5f - previousNdc.y * 0.5f);
            const int2 previousPixel = int2(floor(previousUv * float2(areaShadow.width, areaShadow.height)));

            if(all(previousPixel >= 0) && all(previousPixel < int2(areaShadow.width, areaShadow.height)))
            {
                const float storedDepth = previousDepth.Load(int3(previousPixel, 0));

                // The reprojected point's depth must match the stored one within about 2%.
                if(SceneDepthIsSurface(storedDepth) && abs(previousNdc.z - storedDepth) <= max(abs(storedDepth) * 0.02f, 1.0e-5f))
                {
                    const float4 previous = history.Load(int3(previousPixel, 0));
                    blended = lerp(previous, current, 0.1f);
                }
            }
        }
    }

    output[pixel] = max(blended, 0.0f);
}

[numthreads(8, 8, 1)]
void CSAreaShadowFilter(uint3 thread : SV_DispatchThreadID)
{
    const int2 pixel = int2(thread.xy);

    if(pixel.x >= int(areaShadow.width) || pixel.y >= int(areaShadow.height))
    {
        return;
    }

    Texture2D<float> depthTexture = ResourceDescriptorHeap[areaShadow.depthIndex];
    Texture2D<float4> normalTexture = ResourceDescriptorHeap[areaShadow.geometricNormalIndex];
    Texture2D<float4> input = ResourceDescriptorHeap[areaShadow.filterInputIndex];
    RWTexture2D<float4> output = ResourceDescriptorHeap[areaShadow.filterOutputIndex];
    const float depth = depthTexture.Load(int3(pixel, 0));

    if(!SceneDepthIsSurface(depth))
    {
        output[pixel] = float4(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }

    const float3 position = AreaShadowWorldPosition(uint2(pixel), depth);
    const float3 normal = normalize(normalTexture.Load(int3(pixel, 0)).xyz);
    const float pixelSize = length(AreaShadowWorldPosition(uint2(pixel) + uint2(1u, 0u), depth) - position);
    float4 sum = float4(0.0f, 0.0f, 0.0f, 0.0f);
    float weightSum = 0.0f;

    [unroll]
    for(int y = -2; y <= 2; ++y)
    {
        [unroll]
        for(int x = -2; x <= 2; ++x)
        {
            const int2 tap = clamp(pixel + int2(x, y) * 2, int2(0, 0), int2(areaShadow.width, areaShadow.height) - 1);
            const float tapDepth = depthTexture.Load(int3(tap, 0));

            if(!SceneDepthIsSurface(tapDepth))
            {
                continue;
            }

            const float3 tapPosition = AreaShadowWorldPosition(uint2(tap), tapDepth);
            const float3 tapNormal = normalize(normalTexture.Load(int3(tap, 0)).xyz);
            const float plane = abs(dot(tapPosition - position, normal)) / max(pixelSize * 4.0f, 1.0e-6f);
            const float weight = exp(-0.25f * float(x * x + y * y)) * exp(-plane * plane) *
                pow(saturate(dot(normal, tapNormal)), 16.0f);
            sum += input.Load(int3(tap, 0)) * weight;
            weightSum += weight;
        }
    }

    output[pixel] = weightSum > 0.0f ? sum / weightSum : input.Load(int3(pixel, 0));
}
