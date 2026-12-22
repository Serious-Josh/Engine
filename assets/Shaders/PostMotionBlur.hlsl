// Post processing PP3 (build/postfx/Post_Processing_Design.md §0, §7): per-object true-shutter motion blur at the output extent,
// after depth of field and before the exposure meter.
//
// What blurs (MB1, MB4): a pixel is "moving" when its G-buffer motion differs from the camera-only reprojection of its own depth
// by more than 0.25 output pixels (static world: exactly the camera's motion, so it never blurs), unless its object's Render
// Options opt out (a bitset by render slot, looked up through the raster identity). A moving pixel blurs by its full on-screen
// motion (a tracked car moves little on screen and stays sharp).
//
// The exposure window (MB2) is [t - T, t], T = shutter angle / 360 of a frame: each object point is smeared uniformly from where
// it was at t - T to where it is now. A pixel x is covered by the object points q whose path passes it (x = q - v_q s, s in
// [0, 1]); each spends 1/|v_q| of the exposure on each pixel of its path. So the trail lies behind the object, its leading edge is
// semi-transparent and nothing appears beyond its current front. The background under a leading edge (hidden now, visible when
// the exposure began) comes from the previous frame's pre-blur image (MB3), reprojected with the camera's motion.
//
//   CSVelocity  per output pixel: (moving velocity, camera velocity) in output pixels, shutter-scaled and clamped; per 16x16 tile
//               the longest moving velocity.
//   CSNeighbor  per tile: the longest velocity among the tiles whose trail can reach it (the tile itself and those it lies behind).
//   CSGather    per output pixel: 16 or 24 jittered samples along the tile's velocity; tiles without motion copy the image.

#include "SceneDepth.hlsli"
#include "SkyCloudBlueNoise.hlsli"

#define MOTION_TILE 16

struct MotionBlurConstants
{
    row_major float4x4 renderFromClipRelative;  // inverse of the jittered render view-projection (camera-relative points)
    row_major float4x4 currentRelative;         // unjittered view-projection of camera-relative points
    row_major float4x4 previousRelative;        // previous unjittered view-projection of points relative to the current camera

    uint colorIndex;            // the image (output extent)
    uint depthIndex;            // presented depth (output extent, reversed)
    uint motionIndex;           // G-buffer motion (render extent): xy = currentUV - previousUV
    uint identityIndex;         // G-buffer raster identity (render extent)

    uint renderDepthIndex;      // G-buffer depth (render extent)
    uint velocityIndex;         // output-extent velocity (RW in CSVelocity, read after)
    uint tileIndex;             // per-tile longest velocity
    uint neighborIndex;         // per-tile dominant velocity after the neighbourhood

    uint outputIndex;           // the blurred image (UAV)
    uint historyIndex;          // the previous frame's pre-blur image (0xFFFFFFFF: none)
    uint exclusionWords;        // words of the opt-out bitset (b1); 0: none
    uint trail;                 // 1: Trail style (moving pixels stay solid; streak only behind), 0: true shutter

    float2 outputSize;
    float2 renderSize;

    float shutter;              // shutter angle / 360
    float maximumLength;        // output pixels
    float nearPlane;
    float farPlane;

    uint2 tileCount;
    uint sampleCount;
    uint frameIndex;

    uint tileReach;             // tiles searched in each direction by CSNeighbor
    float movingThreshold;      // output pixels
    float2 padding;
};

ConstantBuffer<MotionBlurConstants> constants : register(b0);
SamplerState linearClamp : register(s0);

float2 ClipToUV(float4 clip)
{
    const float2 ndc = clip.xy / clip.w;
    return float2(ndc.x * 0.5f + 0.5f, 0.5f - ndc.y * 0.5f);
}

// The Render Options opt-outs: one bit per render slot (up to 524288 slots), only the words up to the highest excluded slot.
cbuffer MotionBlurExclusions : register(b1)
{
    uint4 exclusionBits[4096];
};

bool SlotExcluded(uint slot)
{
    const uint word = slot >> 5;

    if(word >= constants.exclusionWords)
    {
        return false;
    }

    return (exclusionBits[word >> 2][word & 3u] >> (slot & 31u) & 1u) != 0u;
}

float2 ClampLength(float2 v)
{
    const float speed = sqrt(dot(v, v));
    return speed > constants.maximumLength ? v * (constants.maximumLength / speed) : v;
}

groupshared float4 tileBest[MOTION_TILE * MOTION_TILE];

// Per output pixel: xy = the moving velocity (0 for still pixels), zw = the camera's velocity there (output pixels, shutter-scaled);
// per tile: the longest moving velocity.
[numthreads(MOTION_TILE, MOTION_TILE, 1)]
void CSVelocity(uint3 dispatch : SV_DispatchThreadID, uint3 group : SV_GroupID, uint index : SV_GroupIndex)
{
    const uint2 pixel = dispatch.xy;
    float2 moving = 0.0f;
    float2 camera = 0.0f;

    if(all(pixel < uint2(constants.outputSize)))
    {
        Texture2D<float4> motionTexture = ResourceDescriptorHeap[constants.motionIndex];
        Texture2D<uint2> identityTexture = ResourceDescriptorHeap[constants.identityIndex];
        Texture2D<float> depthTexture = ResourceDescriptorHeap[constants.renderDepthIndex];

        // The render texel for this output pixel: the nearest of the 2x2 around it (silhouettes keep the object's motion instead
        // of bleeding the background's into it).
        const float2 renderPosition = (float2(pixel) + 0.5f) * constants.renderSize / constants.outputSize - 0.5f;
        const int2 base = int2(floor(renderPosition));
        const int2 limit = int2(constants.renderSize) - 1;
        int2 texel = clamp(int2(round(renderPosition)), 0, limit);
        float depth = depthTexture.Load(int3(texel, 0));

        if(any(constants.renderSize != constants.outputSize))
        {
            [unroll]
            for(int corner = 0; corner < 4; ++corner)
            {
                const int2 candidate = clamp(base + int2(corner & 1, corner >> 1), 0, limit);
                const float candidateDepth = depthTexture.Load(int3(candidate, 0));

                if(candidateDepth > depth)
                {
                    depth = candidateDepth;
                    texel = candidate;
                }
            }
        }

        if(SceneDepthIsSurface(depth))
        {
            const float2 motion = motionTexture.Load(int3(texel, 0)).xy;
            const float2 uv = (float2(texel) + 0.5f) / constants.renderSize;
            const float4 relative = mul(constants.renderFromClipRelative, float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, depth, 1.0f));
            const float3 position = relative.xyz / relative.w;
            const float4 currentClip = mul(constants.currentRelative, float4(position, 1.0f));
            const float4 previousClip = mul(constants.previousRelative, float4(position, 1.0f));

            if(currentClip.w > 0.0f && previousClip.w > 0.0f)
            {
                camera = (ClipToUV(currentClip) - ClipToUV(previousClip)) * constants.outputSize;
            }

            const float2 total = motion * constants.outputSize;
            const uint identity = identityTexture.Load(int3(texel, 0)).x;
            const uint instance = identity & 0x7FFFFFFFu;
            const bool excluded = identity != 0xFFFFFFFFu && instance != 0u && SlotExcluded(instance - 1u);

            if(!excluded && all(isfinite(total)) && length(total - camera) > constants.movingThreshold)
            {
                moving = ClampLength(total * constants.shutter);
            }
        }

        camera = all(isfinite(camera)) ? ClampLength(camera * constants.shutter) : 0.0f;
        RWTexture2D<float4> velocity = ResourceDescriptorHeap[constants.velocityIndex];
        velocity[pixel] = float4(moving, camera);
    }

    // The tile's longest moving velocity (xy) and its length (z).
    tileBest[index] = float4(moving, dot(moving, moving), 0.0f);
    GroupMemoryBarrierWithGroupSync();

    [unroll]
    for(uint stride = MOTION_TILE * MOTION_TILE / 2u; stride > 0u; stride >>= 1u)
    {
        if(index < stride && tileBest[index + stride].z > tileBest[index].z)
        {
            tileBest[index] = tileBest[index + stride];
        }

        GroupMemoryBarrierWithGroupSync();
    }

    if(index == 0u)
    {
        RWTexture2D<float2> tiles = ResourceDescriptorHeap[constants.tileIndex];
        tiles[group.xy] = tileBest[0].xy;
    }
}

// Per tile: the longest velocity whose trail reaches this tile. A tile N's moving points smear backwards along -v_N over |v_N|, so
// this tile receives N's velocity when it lies behind N within that length (one tile of slack each side).
[numthreads(8, 8, 1)]
void CSNeighbor(uint3 dispatch : SV_DispatchThreadID)
{
    const int2 tile = int2(dispatch.xy);

    if(any(dispatch.xy >= constants.tileCount))
    {
        return;
    }

    Texture2D<float2> tiles = ResourceDescriptorHeap[constants.tileIndex];
    float2 best = tiles.Load(int3(tile, 0));
    float bestLength = dot(best, best);
    const int reach = int(constants.tileReach);

    for(int y = -reach; y <= reach; ++y)
    {
        for(int x = -reach; x <= reach; ++x)
        {
            const int2 other = tile + int2(x, y);

            if((x == 0 && y == 0) || any(other < 0) || any(other >= int2(constants.tileCount)))
            {
                continue;
            }

            const float2 v = tiles.Load(int3(other, 0));
            const float lengthSquared = dot(v, v);

            if(lengthSquared <= bestLength || lengthSquared < 0.25f)
            {
                continue;
            }

            // This tile's centre relative to the other's, in pixels, along the trail direction (-v) and across it.
            const float speed = sqrt(lengthSquared);
            const float2 direction = -v / speed;
            const float2 offset = float2(-x, -y) * MOTION_TILE;
            const float along = dot(offset, direction);
            const float across = abs(dot(offset, float2(-direction.y, direction.x)));

            if(along >= -MOTION_TILE && along <= speed + MOTION_TILE && across <= MOTION_TILE * 1.5f)
            {
                best = v;
                bestLength = lengthSquared;
            }
        }
    }

    RWTexture2D<float2> neighbors = ResourceDescriptorHeap[constants.neighborIndex];
    neighbors[tile] = best;
}

float PostBlueNoise(uint2 texel)
{
    const uint index = (texel.y & 63u) * 64u + (texel.x & 63u);
    return (float((SKY_CLOUD_BLUE_NOISE[index >> 2] >> ((index & 3u) * 8u)) & 0xFFu) + 0.5f) / 256.0f;
}

[numthreads(MOTION_TILE, MOTION_TILE, 1)]
void CSGather(uint3 dispatch : SV_DispatchThreadID, uint3 group : SV_GroupID)
{
    const uint2 pixel = dispatch.xy;

    if(any(pixel >= uint2(constants.outputSize)))
    {
        return;
    }

    Texture2D<float4> color = ResourceDescriptorHeap[constants.colorIndex];
    RWTexture2D<float4> output = ResourceDescriptorHeap[constants.outputIndex];
    Texture2D<float2> neighbors = ResourceDescriptorHeap[constants.neighborIndex];
    const float4 center = color.Load(int3(pixel, 0));
    const float2 dominant = neighbors.Load(int3(group.xy, 0));
    const float dominantLength = length(dominant);

    // Still tiles (no moving object's trail reaches them): the image as is.
    if(dominantLength < 0.5f)
    {
        output[pixel] = center;
        return;
    }

    Texture2D<float4> velocityTexture = ResourceDescriptorHeap[constants.velocityIndex];
    Texture2D<float> depthTexture = ResourceDescriptorHeap[constants.depthIndex];
    const float4 centerVelocity = velocityTexture.Load(int3(pixel, 0));
    bool centerMoving = dot(centerVelocity.xy, centerVelocity.xy) >= 0.25f;
    const float centerZ = SceneDepthToViewZ(depthTexture.Load(int3(pixel, 0)), constants.nearPlane, constants.farPlane);

    // Trail: a moving object is solid where it is now. The streak behind it comes from the gather below on the still pixels it
    // has left (covered for the share of the shutter it spent over them: a linear fade over its travel), and nothing lies ahead
    // of it (paths only run backwards). A pixel just outside the object's silhouette can carry its velocity (CSVelocity takes
    // the nearest of the 2x2 render texels around it): it is the object only if its own (closest) render texel is that near
    // surface and the pixel behind it moves too, else it is a still pixel.
    if(constants.trail != 0u && centerMoving)
    {
        Texture2D<float> renderDepth = ResourceDescriptorHeap[constants.renderDepthIndex];
        const float2 renderPosition = (float2(pixel) + 0.5f) * constants.renderSize / constants.outputSize - 0.5f;
        const int2 base = int2(floor(renderPosition));
        const int2 limit = int2(constants.renderSize) - 1;
        const float own = renderDepth.Load(int3(clamp(int2(round(renderPosition)), 0, limit), 0));
        float nearest = own;

        [unroll]
        for(int corner = 0; corner < 4; ++corner)
        {
            nearest = max(nearest, renderDepth.Load(int3(clamp(base + int2(corner & 1, corner >> 1), 0, limit), 0)));
        }

        const float ownZ = SceneDepthToViewZ(own, constants.nearPlane, constants.farPlane);
        const float nearestZ = SceneDepthToViewZ(nearest, constants.nearPlane, constants.farPlane);

        // The upscaler's edge and the render texels can still disagree by a pixel, so on the trailing side the solid object ends
        // one pixel inside the velocity's silhouette (that pixel takes the streak, which starts with the object's own color).
        const int2 behind = clamp(int2(floor(float2(pixel) + 0.5f - 1.5f * normalize(centerVelocity.xy))), 0, int2(constants.outputSize) - 1);
        const float2 behindVelocity = velocityTexture.Load(int3(behind, 0)).xy;
        const bool behindMoving = dot(behindVelocity, behindVelocity) >= 0.25f;

        if(behindMoving && (!SceneDepthIsSurface(nearest) || ownZ <= nearestZ * 1.05f))
        {
            output[pixel] = center;
            return;
        }

        centerMoving = false;
    }

    // Samples along the tile's velocity ahead of this pixel (towards where the objects whose paths pass it are now), jittered per
    // pixel and frame. Each stands for dominantLength / N pixels of positions.
    const uint frame = constants.frameIndex;
    const float jitter = frac(PostBlueNoise(pixel + uint2(frame * 37u, frame * 61u)) + float(frame) * 0.6180339f);
    const float step = 1.0f / float(constants.sampleCount);
    float coverage = 0.0f;
    float3 covered = 0.0f;

    for(uint i = 0u; i < constants.sampleCount; ++i)
    {
        const float t = (float(i) + jitter) * step;
        const int2 q = int2(floor(float2(pixel) + 0.5f + dominant * t));

        if(any(q < 0) || any(q >= int2(constants.outputSize)))
        {
            break;
        }

        const float2 v = velocityTexture.Load(int3(q, 0)).xy;
        const float lengthSquared = dot(v, v);

        if(lengthSquared < 0.25f)
        {
            continue;
        }

        // Does q's path (q - v s, s in [0, 1]) pass this pixel? Soft by a pixel across and at both ends.
        const float2 d = float2(q) - float2(pixel);
        const float s = dot(d, v) / lengthSquared;
        const float speed = sqrt(lengthSquared);
        const float across = length(d - v * s);
        const float along = saturate(1.0f + min(s * speed, (1.0f - s) * speed));
        const float pathWeight = saturate(1.0f - across) * along;

        if(pathWeight <= 0.0f)
        {
            continue;
        }

        // A moving point behind this pixel's still surface is hidden by it (soft over 2% of the depth).
        float inFront = 1.0f;

        if(!centerMoving)
        {
            const float z = SceneDepthToViewZ(depthTexture.Load(int3(q, 0)), constants.nearPlane, constants.farPlane);
            inFront = saturate(1.0f - (z - centerZ) / (0.02f * centerZ));
        }

        const float weight = pathWeight * inFront * dominantLength * step / speed;
        coverage += weight;
        covered += weight * color.Load(int3(q, 0)).rgb;
    }

    if(coverage > 1.0f)
    {
        covered /= coverage;
        coverage = 1.0f;
    }

    // What the moving objects cover lets through the background: a still pixel's own; under a moving pixel the previous frame's
    // pre-blur image where the camera saw this point then (the object had not reached it yet at the exposure's start), else the
    // pixel itself (an opaque leading edge, as without history).
    float3 background = center.rgb;

    if(centerMoving && constants.historyIndex != 0xFFFFFFFFu)
    {
        Texture2D<float4> history = ResourceDescriptorHeap[constants.historyIndex];
        const float2 previousUv = (float2(pixel) + 0.5f - centerVelocity.zw / max(constants.shutter, 1.0e-3f)) / constants.outputSize;

        if(all(previousUv >= 0.0f) && all(previousUv <= 1.0f))
        {
            background = history.SampleLevel(linearClamp, previousUv, 0.0f).rgb;
        }
    }

    output[pixel] = float4(covered + (1.0f - coverage) * background, center.a);
}
