// Ray Tracing mode L2b (R-30): the screen-tile light grid for the deferred composite. One 16 x 16 pixel tile per 8 x 8
// group: the group finds the tile's nearest and farthest surface (sky pixels end at the far plane) and lists the table
// Lights whose bounding sphere reaches inside the tile's side planes between those distances (ascending table order).
// DeferredLighting.hlsl then loops over its tile's list instead of the whole table. ForwardTransparency.hlsl's
// CSForwardLightTiles is the same test with only the far bound.
//
// List layout per tile (LightTileBytes): uint count, then count Light indices. A tile that touches more than
// LightTileCapacity Lights stores LightTileOverflow as its count, and its pixels walk the whole table.
#include "SceneDepth.hlsli"
#include "SceneLights.hlsli"

static const uint LightTileSize = 16u;
static const uint LightTileCapacity = 255u;
static const uint LightTileBytes = (1u + LightTileCapacity) * 4u;
static const uint LightTileOverflow = 0xFFFFFFFFu;

cbuffer LightTileConstants : register(b0)
{
    row_major float4x4 tileInverseViewProjection;
    float3 tileCameraPosition;
    uint tileDepthIndex;
    uint tileListIndex;
    uint tileLightBufferIndex;
    uint tileLightCount;
    uint tilesX;
    uint2 tileRenderSize;
    uint2 tilePadding;
};

groupshared uint g_tileNear;
groupshared uint g_tileFar;
groupshared uint g_tileMask[2];
groupshared uint g_tileCount;
// L4c (2.5D culling): which of 32 equal slices of [near, far] hold a surface of the tile; a Light must reach one of them.
groupshared uint g_tileDepthMask;

float3 TileWorldAt(float2 clip, float depth)
{
    const float4 world = mul(tileInverseViewProjection, float4(clip, depth, 1.0f));
    return world.xyz / world.w;
}

// The camera ray through render-image uv (not normalized).
float3 TileRay(float2 uv)
{
    return TileWorldAt(float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f), SCENE_DEPTH_FAR) - tileCameraPosition;
}

float3 TilePlane(float3 a, float3 b, float3 inside)
{
    const float3 normal = normalize(cross(a, b));
    return dot(normal, inside) < 0.0f ? -normal : normal;
}

// Whether a Light's bounding sphere (a spot's cone bound, as CSForwardLightTiles) reaches inside the tile's side planes,
// between tileStart and tileEnd from the camera.
// L4c: and whose distance span [distance - radius, distance + radius] meets a depth slice that holds a surface (2.5D).
bool LightTouchesTile(GPULight light, float3 left, float3 right, float3 top, float3 bottom, float tileStart, float tileEnd,
    float sliceScale, uint tileDepthMask)
{
    if(light.type == SCENE_LIGHT_DIRECTIONAL)
    {
        return true;
    }

    float3 centre = light.position;
    // Area lights: the range applies from every point of the panel (padding.y: its bounding radius).
    float radius = abs(light.range) + (light.type == SCENE_LIGHT_AREA ? max(light.padding.y, 0.0f) : 0.0f);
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
    const float3 relative = centre - tileCameraPosition;
    const float distance = length(relative);
    if(dot(left, relative) < -radius || dot(right, relative) < -radius || dot(top, relative) < -radius ||
        dot(bottom, relative) < -radius || distance - radius > tileEnd || distance + radius < tileStart)
    {
        return false;
    }

    const uint first = min((uint)max((distance - radius - tileStart) * sliceScale, 0.0f), 31u);
    const uint last = min((uint)max((distance + radius - tileStart) * sliceScale, 0.0f), 31u);
    const uint lightMask = (last >= 31u ? 0xFFFFFFFFu : ((1u << (last + 1u)) - 1u)) & ~((1u << first) - 1u);
    return (lightMask & tileDepthMask) != 0u;
}

[numthreads(8, 8, 1)]
void CSLightTiles(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID, uint threadIndex : SV_GroupIndex)
{
    if(threadIndex == 0)
    {
        g_tileNear = 0x7F7FFFFFu;
        g_tileFar = 0u;
        g_tileCount = 0u;
        g_tileMask[0] = 0u;
        g_tileMask[1] = 0u;
        g_tileDepthMask = 0u;
    }

    GroupMemoryBarrierWithGroupSync();
    Texture2D<float> depthTexture = ResourceDescriptorHeap[tileDepthIndex];
    float nearest = 3.0e38f;
    float farthest = 0.0f;
    float distances[4] = {-1.0f, -1.0f, -1.0f, -1.0f};

    for(uint corner = 0; corner < 4; ++corner)
    {
        const uint2 pixel = group.xy * LightTileSize + thread.xy * 2 + uint2(corner & 1u, corner >> 1);

        if(all(pixel < tileRenderSize))
        {
            const float depth = depthTexture.Load(int3(pixel, 0));

            // The sky has no surface to light.
            if(SceneDepthIsSurface(depth))
            {
                const float2 uv = (float2(pixel) + 0.5f) / float2(tileRenderSize);
                const float2 clip = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
                const float distance = length(TileWorldAt(clip, depth) - tileCameraPosition);
                distances[corner] = distance;
                nearest = min(nearest, distance);
                farthest = max(farthest, distance);
            }
        }
    }

    // Distances are positive, so their bit patterns order as the floats do.
    InterlockedMin(g_tileNear, asuint(nearest));
    InterlockedMax(g_tileFar, asuint(farthest));

    const float2 low = float2(group.xy * LightTileSize) / float2(tileRenderSize);
    const float2 high = float2(min((group.xy + 1) * LightTileSize, tileRenderSize)) / float2(tileRenderSize);
    const float3 inside = TileRay(0.5f * (low + high));
    const float3 lowLow = TileRay(low);
    const float3 highLow = TileRay(float2(high.x, low.y));
    const float3 lowHigh = TileRay(float2(low.x, high.y));
    const float3 highHigh = TileRay(high);
    const float3 left = TilePlane(lowLow, lowHigh, inside);
    const float3 right = TilePlane(highLow, highHigh, inside);
    const float3 top = TilePlane(lowLow, highLow, inside);
    const float3 bottom = TilePlane(lowHigh, highHigh, inside);
    RWByteAddressBuffer lists = ResourceDescriptorHeap[tileListIndex];
    const uint tileBase = (group.x + tilesX * group.y) * LightTileBytes;
    GroupMemoryBarrierWithGroupSync();

    // An all-sky tile lists nothing.
    if(g_tileFar == 0u)
    {
        if(threadIndex == 0)
        {
            lists.Store(tileBase, 0u);
        }

        return;
    }

    const float tileStart = asfloat(g_tileNear) * 0.999f - 0.01f;
    const float tileEnd = asfloat(g_tileFar) * 1.001f + 0.01f;
    const float sliceScale = 32.0f / max(tileEnd - tileStart, 1.0e-4f);
    uint depthMask = 0u;

    for(uint corner = 0; corner < 4; ++corner)
    {
        if(distances[corner] >= 0.0f)
        {
            depthMask |= 1u << min((uint)max((distances[corner] - tileStart) * sliceScale, 0.0f), 31u);
        }
    }

    InterlockedOr(g_tileDepthMask, depthMask);
    GroupMemoryBarrierWithGroupSync();
    const uint tileDepthMask = g_tileDepthMask;
    const uint count = tileLightCount;

    for(uint chunk = 0; chunk < count; chunk += 64)
    {
        const uint index = chunk + threadIndex;
        const bool touches = index < count && LightTouchesTile(SceneLightLoad(tileLightBufferIndex, index), left, right,
            top, bottom, tileStart, tileEnd, sliceScale, tileDepthMask);

        if(touches)
        {
            InterlockedOr(g_tileMask[threadIndex / 32], 1u << (threadIndex % 32));
        }

        GroupMemoryBarrierWithGroupSync();
        const uint mask0 = g_tileMask[0];
        const uint mask1 = g_tileMask[1];
        const uint below = threadIndex < 32 ? countbits(mask0 & ((1u << threadIndex) - 1u)) :
            countbits(mask0) + countbits(mask1 & ((1u << (threadIndex - 32)) - 1u));
        const uint slot = g_tileCount + below;

        if(touches && slot < LightTileCapacity)
        {
            lists.Store(tileBase + 4 + slot * 4, index);
        }

        GroupMemoryBarrierWithGroupSync();

        if(threadIndex == 0)
        {
            g_tileCount += countbits(mask0) + countbits(mask1);
            g_tileMask[0] = 0u;
            g_tileMask[1] = 0u;
        }

        GroupMemoryBarrierWithGroupSync();
    }

    if(threadIndex == 0)
    {
        lists.Store(tileBase, g_tileCount > LightTileCapacity ? LightTileOverflow : g_tileCount);
    }
}
