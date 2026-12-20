// Boxes against a farthest-depth pyramid (GeometryCulling.hlsl).
#ifndef HIZ_VISIBILITY_HLSLI
#define HIZ_VISIBILITY_HLSLI

#include "SceneDepth.hlsli"

struct HiZPyramid
{
    uint bufferIndex;
    uint levelCount;
    uint2 size;
};

// Whether any part of a box (its corners in clip space) can be visible. `levels`: (offset in floats, width, height) each.
bool HiZBoxVisible(HiZPyramid pyramid, uint4 levels[16], float4 corners[8])
{
    float3 ndcMin = 1.0e30f;
    float3 ndcMax = -1.0e30f;

    [unroll]
    for(uint corner = 0; corner < 8; ++corner)
    {
        if(!(corners[corner].w > 1.0e-5f))
        {
            return true;
        }

        const float3 ndc = corners[corner].xyz / corners[corner].w;
        ndcMin = min(ndcMin, ndc);
        ndcMax = max(ndcMax, ndc);
    }

    if(!all(isfinite(ndcMin)) || !all(isfinite(ndcMax)) || ndcMax.z >= SCENE_DEPTH_NEAR)
    {
        return true;
    }

    if(ndcMax.z < SCENE_DEPTH_FAR || ndcMax.x < -1.0f || ndcMin.x > 1.0f || ndcMax.y < -1.0f || ndcMin.y > 1.0f)
    {
        return false;
    }

    const float2 size = float2(pyramid.size);
    float2 rectMin = float2(ndcMin.x * 0.5f + 0.5f, 0.5f - ndcMax.y * 0.5f) * size - 1.0f;
    float2 rectMax = float2(ndcMax.x * 0.5f + 0.5f, 0.5f - ndcMin.y * 0.5f) * size + 1.0f;
    rectMin = clamp(rectMin, 0.0f, size - 1.0f);
    rectMax = clamp(rectMax, 0.0f, size - 1.0f);
    const float extent = max(rectMax.x - rectMin.x, rectMax.y - rectMin.y) + 1.0f;
    uint level = min((uint)max(0.0f, ceil(log2(max(extent, 1.0f))) - 1.0f), pyramid.levelCount - 1u);
    uint2 texelMin;
    uint2 texelMax;

    [loop]
    for(;;)
    {
        const float texelPixels = (float)(2u << level);
        texelMin = min((uint2)(rectMin / texelPixels), levels[level].yz - 1u);
        texelMax = min((uint2)(rectMax / texelPixels), levels[level].yz - 1u);

        if(all(texelMax - texelMin <= 1u) || level + 1u >= pyramid.levelCount)
        {
            break;
        }

        ++level;
    }

    RWByteAddressBuffer hiz = ResourceDescriptorHeap[pyramid.bufferIndex];
    float farthest = SCENE_DEPTH_NEAR;

    for(uint y = texelMin.y; y <= texelMax.y; ++y)
    {
        for(uint x = texelMin.x; x <= texelMax.x; ++x)
        {
            farthest = min(farthest, asfloat(hiz.Load((levels[level].x + y * levels[level].y + x) * 4u)));
        }
    }

    return ndcMax.z >= farthest;
}

#endif
