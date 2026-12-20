// Occlusion culling C2/C3 (2026-11-30): GPU-driven G-buffer draws with two-pass Hi-Z occlusion culling
// (GeometryCulling.h; design: occlusion-culling/Occlusion_Culling_Design.md).
//
// The CPU writes one candidate per submesh draw that survived its frustum test (CandidateStride bytes, an upload-heap
// raw buffer bound as t0): the indirect command first (GeometryCulling::CommandStride bytes, in the command signature's
// argument order), then the slot, flags and the slot's world-space bounds. Candidates are sorted by bucket (one pipeline
// and winding each), and keep the slot order inside a bucket.
//
// Per frame:
//   TestFirst    flag = drawn in the first pass: the slot was visible last frame (its history stamp is the previous
//                frame's) or it is always drawn.
//   Compact      per bucket, in candidate order, the flagged commands into the pass's region of the command buffer, and
//                the bucket's count (ExecuteIndirect's count buffer). The order inside a bucket is the CPU's order, so
//                the draws are deterministic.
//   (first-pass draws, then the depth pyramid: HiZFirst from the depth buffer, HiZDown for each further level)
//   TestSecond   the slot's bounds against the pyramid: visible slots get this frame's stamp; flag = visible and not
//                drawn in the first pass.
//   Compact      again, into the second pass's region.
//
// The pyramid keeps the farthest depth (standard depth: near 0, far 1, cleared to 1), so a box is hidden only when its
// nearest point lies behind the farthest depth over every texel its screen rectangle touches. Boxes that reach the near
// plane are always visible. Nothing here can hide a slot that is visible this frame: anything the first pass missed is
// drawn by the second.

#include "SceneDepth.hlsli"

cbuffer CullConstants : register(b0)
{
    // The rasterization view-projection (jittered while camera jitter is active), the one the depth buffer was drawn
    // with.
    row_major float4x4 viewProjection;

    uint candidateCount;
    uint frameStamp;
    // 0: the first pass, 1: the second (Compact's region and flags).
    uint cullPass;
    uint bucketCount;

    // Candidates per pass region of the command buffer and of the flag buffer.
    uint capacity;
    uint hizLevelCount;
    uint depthWidth;
    uint depthHeight;

    uint commandBufferIndex;
    uint countBufferIndex;
    uint flagBufferIndex;
    uint historyBufferIndex;

    uint hizBufferIndex;
    uint depthIndex;
    // HiZDown: the level written.
    uint hizLevel;
    uint maximumBuckets;

    // (offset in floats, width, height, unused) per pyramid level.
    uint4 hizLevels[16];
    // (first candidate, candidate count, unused, unused) per bucket.
    uint4 buckets[64];
}

// Every buffer named by an index above is a raw UAV (read and written through RWByteAddressBuffer).
ByteAddressBuffer candidates : register(t0);

static const uint CommandDwords = 26;
static const uint CandidateStride = 160;
static const uint SlotOffset = 104;
static const uint BoundsOffset = 120;
static const uint FlagAlwaysVisible = 1u;
// A mesh shader draw: the second pass repeats it for the clusters the first one left out.
static const uint FlagMesh = 2u;
// Where a mesh shader command says whether the first pass drew the object.
static const uint MeshDrawnOffset = 44;

uint CandidateSlot(uint candidate)
{
    return candidates.Load(candidate * CandidateStride + SlotOffset);
}

uint CandidateFlags(uint candidate)
{
    return candidates.Load(candidate * CandidateStride + SlotOffset + 4);
}

[numthreads(64, 1, 1)]
void TestFirst(uint3 id : SV_DispatchThreadID)
{
    if(id.x >= candidateCount)
    {
        return;
    }

    RWByteAddressBuffer flags = ResourceDescriptorHeap[flagBufferIndex];
    RWByteAddressBuffer history = ResourceDescriptorHeap[historyBufferIndex];
    const uint slot = CandidateSlot(id.x);
    const bool always = (CandidateFlags(id.x) & FlagAlwaysVisible) != 0;
    const bool wasVisible = history.Load(slot * 4) == frameStamp - 1u;
    flags.Store(id.x * 4, (always || wasVisible) ? 1u : 0u);
}

float HiZLoad(uint level, uint x, uint y)
{
    RWByteAddressBuffer hiz = ResourceDescriptorHeap[hizBufferIndex];
    const uint4 info = hizLevels[level];
    return asfloat(hiz.Load((info.x + y * info.y + x) * 4));
}

// Whether any part of the box can be visible against the pyramid.
bool BoxVisible(float3 boundsMin, float3 boundsMax)
{
    float3 ndcMin = float3(1.0e30f, 1.0e30f, 1.0e30f);
    float3 ndcMax = float3(-1.0e30f, -1.0e30f, -1.0e30f);

    [unroll]
    for(uint corner = 0; corner < 8; ++corner)
    {
        const float3 p = float3((corner & 1) ? boundsMax.x : boundsMin.x, (corner & 2) ? boundsMax.y : boundsMin.y,
            (corner & 4) ? boundsMax.z : boundsMin.z);
        const float4 clip = mul(viewProjection, float4(p, 1.0f));

        // A corner at or behind the camera plane: the box reaches the near plane.
        if(!(clip.w > 1.0e-5f))
        {
            return true;
        }

        const float3 ndc = clip.xyz / clip.w;
        ndcMin = min(ndcMin, ndc);
        ndcMax = max(ndcMax, ndc);
    }

    if(!all(isfinite(ndcMin)) || !all(isfinite(ndcMax)) || ndcMax.z >= SCENE_DEPTH_NEAR)
    {
        return true;
    }

    // Entirely beyond the far plane or off screen: the rasterizer would clip all of it.
    if(ndcMax.z < SCENE_DEPTH_FAR || ndcMax.x < -1.0f || ndcMin.x > 1.0f || ndcMax.y < -1.0f || ndcMin.y > 1.0f)
    {
        return false;
    }

    const float2 size = float2(depthWidth, depthHeight);
    // Pixel rectangle (y down), one pixel wider on each side: jitter, the Threads minimum-width widening and rounding.
    float2 rectMin = float2(ndcMin.x * 0.5f + 0.5f, 0.5f - ndcMax.y * 0.5f) * size - 1.0f;
    float2 rectMax = float2(ndcMax.x * 0.5f + 0.5f, 0.5f - ndcMin.y * 0.5f) * size + 1.0f;
    rectMin = clamp(rectMin, float2(0.0f, 0.0f), size - 1.0f);
    rectMax = clamp(rectMax, float2(0.0f, 0.0f), size - 1.0f);

    const float extent = max(rectMax.x - rectMin.x, rectMax.y - rectMin.y) + 1.0f;
    // Level k's texels cover 2^(k+1) pixels; choose the finest level where the rectangle spans at most two texels.
    uint level = (uint)max(0.0f, ceil(log2(max(extent, 1.0f))) - 1.0f);
    level = min(level, hizLevelCount - 1u);
    uint2 texelMin;
    uint2 texelMax;

    [loop]
    for(;;)
    {
        const float texelPixels = (float)(2u << level);
        const uint2 levelSize = hizLevels[level].yz;
        texelMin = min((uint2)(rectMin / texelPixels), levelSize - 1u);
        texelMax = min((uint2)(rectMax / texelPixels), levelSize - 1u);

        if(all(texelMax - texelMin <= 1u) || level + 1u >= hizLevelCount)
        {
            break;
        }

        ++level;
    }

    float farthest = SCENE_DEPTH_NEAR;

    for(uint y = texelMin.y; y <= texelMax.y; ++y)
    {
        for(uint x = texelMin.x; x <= texelMax.x; ++x)
        {
            farthest = min(farthest, HiZLoad(level, x, y));
        }
    }

    return ndcMax.z >= farthest;
}

[numthreads(64, 1, 1)]
void TestSecond(uint3 id : SV_DispatchThreadID)
{
    if(id.x >= candidateCount)
    {
        return;
    }

    RWByteAddressBuffer flags = ResourceDescriptorHeap[flagBufferIndex];
    RWByteAddressBuffer history = ResourceDescriptorHeap[historyBufferIndex];
    const uint base = id.x * CandidateStride;
    const uint slot = candidates.Load(base + SlotOffset);
    const uint candidateFlags = candidates.Load(base + SlotOffset + 4);
    const bool always = (candidateFlags & FlagAlwaysVisible) != 0;
    const float3 boundsMin = asfloat(candidates.Load3(base + BoundsOffset));
    const float3 boundsMax = asfloat(candidates.Load3(base + BoundsOffset + 16));
    const bool visible = always || BoxVisible(boundsMin, boundsMax);

    // Every candidate of a slot has the slot's bounds, so they all store the same stamp.
    if(visible)
    {
        history.Store(slot * 4, frameStamp);
    }

    const bool drawnFirst = flags.Load(id.x * 4) != 0;

    if((candidateFlags & FlagMesh) != 0)
    {
        flags.Store((capacity + id.x) * 4, visible ? (drawnFirst ? 3u : 1u) : 0u);
        return;
    }

    flags.Store((capacity + id.x) * 4, (visible && !drawnFirst) ? 1u : 0u);
}

static const uint CompactGroup = 256;
groupshared uint waveTotals[CompactGroup];
groupshared uint groupTotal;

// One group per bucket; the bucket's candidates in chunks of CompactGroup, in order.
[numthreads(CompactGroup, 1, 1)]
void Compact(uint3 groupId : SV_GroupID, uint thread : SV_GroupIndex)
{
    const uint bucket = groupId.x;

    if(bucket >= bucketCount)
    {
        return;
    }

    RWByteAddressBuffer flags = ResourceDescriptorHeap[flagBufferIndex];
    RWByteAddressBuffer commands = ResourceDescriptorHeap[commandBufferIndex];
    const uint first = buckets[bucket].x;
    const uint count = buckets[bucket].y;
    const uint flagBase = cullPass * capacity;
    const uint outputBase = cullPass * capacity + first;
    const uint lanes = WaveGetLaneCount();
    const uint wave = thread / lanes;
    const uint waves = (CompactGroup + lanes - 1u) / lanes;
    uint written = 0;

    for(uint chunk = 0; chunk < count; chunk += CompactGroup)
    {
        const uint local = chunk + thread;
        const uint candidate = first + local;
        const uint flag = local < count ? flags.Load((flagBase + candidate) * 4) : 0u;
        const bool keep = flag != 0;
        const uint inWave = WavePrefixCountBits(keep);
        const uint waveCount = WaveActiveCountBits(keep);

        if(WaveIsFirstLane())
        {
            waveTotals[wave] = waveCount;
        }

        GroupMemoryBarrierWithGroupSync();

        uint before = 0;
        uint total = 0;

        for(uint w = 0; w < waves; ++w)
        {
            before += w < wave ? waveTotals[w] : 0u;
            total += waveTotals[w];
        }

        if(keep)
        {
            const uint destination = (outputBase + written + before + inWave) * CommandDwords * 4;
            const uint source = candidate * CandidateStride;

            [unroll]
            for(uint word = 0; word < CommandDwords; word += 2)
            {
                commands.Store2(destination + word * 4, candidates.Load2(source + word * 4));
            }

            if((flag & 2u) != 0)
            {
                commands.Store(destination + MeshDrawnOffset, 1u);
            }
        }

        written += total;
        GroupMemoryBarrierWithGroupSync();
    }

    if(thread == 0)
    {
        RWByteAddressBuffer counts = ResourceDescriptorHeap[countBufferIndex];
        counts.Store((cullPass * maximumBuckets + bucket) * 4, written);
    }
}

// Level 0 of the pyramid: the farthest depth of each 2x2 block of the depth buffer (half size, rounded up).
[numthreads(8, 8, 1)]
void HiZFirst(uint3 id : SV_DispatchThreadID)
{
    const uint4 info = hizLevels[0];

    if(id.x >= info.y || id.y >= info.z)
    {
        return;
    }

    Texture2D<float> depth = ResourceDescriptorHeap[depthIndex];
    RWByteAddressBuffer hiz = ResourceDescriptorHeap[hizBufferIndex];
    const uint2 source = id.xy * 2u;
    const uint2 last = uint2(depthWidth, depthHeight) - 1u;
    const uint2 other = min(source + 1u, last);
    const float farthest = min(min(depth.Load(int3(source, 0)), depth.Load(int3(other.x, source.y, 0))),
        min(depth.Load(int3(source.x, other.y, 0)), depth.Load(int3(other, 0))));
    hiz.Store((info.x + id.y * info.y + id.x) * 4, asuint(farthest));
}

// Level hizLevel from level hizLevel - 1, the same way.
[numthreads(8, 8, 1)]
void HiZDown(uint3 id : SV_DispatchThreadID)
{
    const uint4 info = hizLevels[hizLevel];

    if(id.x >= info.y || id.y >= info.z)
    {
        return;
    }

    RWByteAddressBuffer hiz = ResourceDescriptorHeap[hizBufferIndex];
    const uint4 parent = hizLevels[hizLevel - 1u];
    const uint2 source = id.xy * 2u;
    const uint2 other = min(source + 1u, parent.yz - 1u);
    const float a = asfloat(hiz.Load((parent.x + source.y * parent.y + source.x) * 4));
    const float b = asfloat(hiz.Load((parent.x + source.y * parent.y + other.x) * 4));
    const float c = asfloat(hiz.Load((parent.x + other.y * parent.y + source.x) * 4));
    const float d = asfloat(hiz.Load((parent.x + other.y * parent.y + other.x) * 4));
    hiz.Store((info.x + id.y * info.y + id.x) * 4, asuint(min(min(a, b), min(c, d))));
}
