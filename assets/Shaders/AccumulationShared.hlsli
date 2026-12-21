#ifndef ENGINE_ACCUMULATION_SHARED
#define ENGINE_ACCUMULATION_SHARED

// Decal phase P4 (build/decals/Decal_System_Design.md §7.2, §8): the accumulation volume as the shaders read and write it. Its
// C++ twin is src/Scene/Accumulation/AccumulationBricks.h (the splat math, bit for bit) and
// src/Renderer/Accumulation/AccumulationVolume.h (the pool, the brick hash and the apply jobs).
//
// Voxels are 6.25 cm, bricks 8^3 voxels. Each brick has a 2 KB dry page in the pool (RGBA8 per voxel: grime, soot, dust,
// wetness) and, where it has snow or ice, a second page (R snow depth, G ice). The brick hash maps a brick's key (the decal cell
// key packing, DecalShared.hlsli) to its two page slots.

#include "DecalShared.hlsli"

static const uint ACCUMULATION_SLOT_NONE = 0xFFFFFFFFu;
static const uint ACCUMULATION_BRICK_VOXELS_LOG2 = 3u;
static const uint ACCUMULATION_BRICK_VOXELS = 8u;
static const uint ACCUMULATION_PAGE_BYTES = 2048u;
static const float ACCUMULATION_VOXEL_SIZE = 0.0625f;
static const uint ACCUMULATION_SUB_VOXEL_STEPS = 16u;
static const uint ACCUMULATION_WEIGHT_ONE = 4096u;

// Accumulation::SplatMode.
static const uint ACCUMULATION_MODE_ADD = 0u;
static const uint ACCUMULATION_MODE_MAX = 1u;
static const uint ACCUMULATION_MODE_ERASE = 2u;

// A splat (Accumulation::QuantizedSplat): centre and radius in 1/16 voxels, RGBA8 amounts, hardness 0-255, mode.
struct GPUAccumulationSplat
{
    int3 center;
    uint radius;
    uint dryAmounts;
    uint snowAmounts;
    uint hardness;
    uint mode;
};

// One brick's share of a frame's splats (AccumulationVolume.h GPUAccumulationJob).
struct GPUAccumulationJob
{
    uint drySlot;
    uint snowSlot;
    uint firstSplat;
    uint splatCount;
    int3 brickVoxelOrigin;
    uint padding;
};

// A brick hash entry: the key's two words, and the dry and snow page slots. An empty entry's key is all ones.
struct GPUAccumulationBrick
{
    uint keyLow;
    uint keyHigh;
    uint drySlot;
    uint snowSlot;
};

// The splat's weight (0 to ACCUMULATION_WEIGHT_ONE) at the centre of a voxel: Accumulation::VoxelWeight.
uint AccumulationVoxelWeight(GPUAccumulationSplat splat, int3 voxel)
{
    const int radius = int(splat.radius);
    const int3 delta = voxel * int(ACCUMULATION_SUB_VOXEL_STEPS) + int(ACCUMULATION_SUB_VOXEL_STEPS / 2u) - splat.center;

    if(any(abs(delta) >= radius))
    {
        return 0u;
    }

    const uint distanceSquared = uint(dot(delta, delta));
    const uint radiusSquared = uint(radius * radius);

    if(distanceSquared >= radiusSquared)
    {
        return 0u;
    }

    const uint fraction = (distanceSquared << 12u) / radiusSquared;
    const uint base = ACCUMULATION_WEIGHT_ONE - fraction;
    return min(ACCUMULATION_WEIGHT_ONE, base * 256u / (256u - (splat.hardness & 0xFFu)));
}

// One packed RGBA8 voxel after a splat: Accumulation::ApplyToVoxel.
uint AccumulationApplyToVoxel(uint voxel, uint amounts, uint weight, uint mode)
{
    uint result = voxel;

    [unroll]
    for(uint shift = 0u; shift < 32u; shift += 8u)
    {
        const uint amount = (amounts >> shift) & 0xFFu;

        if(amount != 0u)
        {
            const uint delta = (amount * weight + ACCUMULATION_WEIGHT_ONE / 2u) >> 12u;
            const uint value = (voxel >> shift) & 0xFFu;
            uint updated = value - min(value, delta);

            if(mode == ACCUMULATION_MODE_ADD)
            {
                updated = min(255u, value + delta);
            }
            else if(mode == ACCUMULATION_MODE_MAX)
            {
                updated = max(value, delta);
            }

            result = (result & ~(0xFFu << shift)) | (updated << shift);
        }
    }

    return result;
}

// The volume as a shader finds it (GPUDecalFrame's accumulation fields).
struct AccumulationVolume
{
    uint poolIndex;
    uint hashIndex;
    uint maximumProbe;
    uint hashMask;
};

// The brick's hash entry, or false: the walk from the key's home slot to the key or an empty slot.
bool AccumulationFindBrick(AccumulationVolume volume, int3 brick, out GPUAccumulationBrick found)
{
    found = (GPUAccumulationBrick)0;
    uint2 key;

    if(!DecalCellKey(brick, key))
    {
        return false;
    }

    StructuredBuffer<GPUAccumulationBrick> hash = ResourceDescriptorHeap[volume.hashIndex];
    uint slot = DecalCellHashOf(key, volume.hashMask);

    for(uint step = 0u; step < volume.maximumProbe; ++step)
    {
        const GPUAccumulationBrick entry = hash[slot];

        if(entry.keyLow == key.x && entry.keyHigh == key.y)
        {
            found = entry;
            return true;
        }

        if(entry.keyLow == 0xFFFFFFFFu && entry.keyHigh == 0xFFFFFFFFu)
        {
            return false;
        }

        slot = (slot + 1u) & volume.hashMask;
    }

    return false;
}

// The amounts at a point, trilinear between voxel centres (Accumulation::Store::Read): dry = (grime, soot, dust, wetness) with
// wetness 0-2 (above 1: standing water), snow = (snow depth 0-1 = 0-25 cm, ice). False where no brick is near.
bool AccumulationSample(AccumulationVolume volume, float3 position, out float4 dry, out float2 snow)
{
    dry = float4(0.0f, 0.0f, 0.0f, 0.0f);
    snow = float2(0.0f, 0.0f);
    const float3 voxelPosition = position / ACCUMULATION_VOXEL_SIZE - 0.5f;

    if(any(!isfinite(voxelPosition)) || any(abs(voxelPosition) > 1.0e7f))
    {
        return false;
    }

    const float3 floored = floor(voxelPosition);
    const int3 base = int3(floored);
    const float3 fraction = voxelPosition - floored;
    ByteAddressBuffer pool = ResourceDescriptorHeap[volume.poolIndex];

    // The corners' bricks: one lookup per distinct brick (most points need one).
    int3 cachedBrick = int3(0x7FFFFFFF, 0, 0);
    bool cachedFound = false;
    GPUAccumulationBrick cachedEntry = (GPUAccumulationBrick)0;
    bool nearBrick = false;
    float4 drySum = float4(0.0f, 0.0f, 0.0f, 0.0f);
    float2 snowSum = float2(0.0f, 0.0f);

    [loop]
    for(uint corner = 0u; corner < 8u; ++corner)
    {
        const int3 offset = int3(corner & 1u, (corner >> 1u) & 1u, (corner >> 2u) & 1u);
        const int3 voxel = base + offset;
        const int3 brick = voxel >> int(ACCUMULATION_BRICK_VOXELS_LOG2);

        if(any(brick != cachedBrick))
        {
            cachedBrick = brick;
            cachedFound = AccumulationFindBrick(volume, brick, cachedEntry);
        }

        if(!cachedFound)
        {
            continue;
        }

        const float3 axisWeights = lerp(1.0f - fraction, fraction, float3(offset));
        const float weight = axisWeights.x * axisWeights.y * axisWeights.z;
        const uint3 local = uint3(voxel & int(ACCUMULATION_BRICK_VOXELS - 1u));
        const uint index = local.x + ACCUMULATION_BRICK_VOXELS * (local.y + ACCUMULATION_BRICK_VOXELS * local.z);
        const uint packedDry = pool.Load(cachedEntry.drySlot * ACCUMULATION_PAGE_BYTES + index * 4u);
        drySum += weight * float4(packedDry & 0xFFu, (packedDry >> 8u) & 0xFFu, (packedDry >> 16u) & 0xFFu, packedDry >> 24u);

        if(cachedEntry.snowSlot != ACCUMULATION_SLOT_NONE)
        {
            const uint packedSnow = pool.Load(cachedEntry.snowSlot * ACCUMULATION_PAGE_BYTES + index * 4u);
            snowSum += weight * float2(packedSnow & 0xFFu, (packedSnow >> 8u) & 0xFFu);
        }

        nearBrick = true;
    }

    dry = drySum / float4(255.0f, 255.0f, 255.0f, 127.5f);
    snow = snowSum / 255.0f;
    return nearBrick;
}

#endif
