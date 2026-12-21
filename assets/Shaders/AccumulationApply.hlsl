// Decal phase P4: the accumulation volume's splat apply pass. One group per job (a brick that already had its pages and that
// this frame's splats touch), one thread per voxel. Each thread reads its voxel once, applies the job's splats in the order they
// were written with the integer math the CPU store uses (AccumulationShared.hlsli, Accumulation::Store::Apply), and writes the
// voxel once: no atomics, and the GPU pool holds the same bytes as the CPU store.

#include "AccumulationShared.hlsli"

cbuffer AccumulationApplyConstants : register(b0)
{
    uint poolIndex;
    uint jobCount;
    uint padding0;
    uint padding1;
}

StructuredBuffer<GPUAccumulationJob> jobs : register(t0);
StructuredBuffer<GPUAccumulationSplat> splats : register(t1);
StructuredBuffer<uint> jobSplats : register(t2);

[numthreads(8, 8, 8)]
void CSMain(uint3 voxel : SV_GroupThreadID, uint3 groupID : SV_GroupID)
{
    const uint jobIndex = groupID.x + groupID.y * 65535u;

    if(jobIndex >= jobCount)
    {
        return;
    }

    const GPUAccumulationJob job = jobs[jobIndex];
    const uint index = voxel.x + ACCUMULATION_BRICK_VOXELS * (voxel.y + ACCUMULATION_BRICK_VOXELS * voxel.z);
    const int3 position = job.brickVoxelOrigin + int3(voxel);
    const bool hasSnow = job.snowSlot != ACCUMULATION_SLOT_NONE;
    RWByteAddressBuffer pool = ResourceDescriptorHeap[poolIndex];
    const uint dryAddress = job.drySlot * ACCUMULATION_PAGE_BYTES + index * 4u;
    const uint snowAddress = hasSnow ? job.snowSlot * ACCUMULATION_PAGE_BYTES + index * 4u : 0u;
    uint dry = pool.Load(dryAddress);
    uint snow = hasSnow ? pool.Load(snowAddress) : 0u;

    for(uint entry = 0u; entry < job.splatCount; ++entry)
    {
        const GPUAccumulationSplat splat = splats[jobSplats[job.firstSplat + entry]];
        const uint weight = AccumulationVoxelWeight(splat, position);

        if(weight == 0u)
        {
            continue;
        }

        dry = AccumulationApplyToVoxel(dry, splat.dryAmounts, weight, splat.mode);

        if(hasSnow)
        {
            snow = AccumulationApplyToVoxel(snow, splat.snowAmounts, weight, splat.mode);
        }
    }

    pool.Store(dryAddress, dry);

    if(hasSnow)
    {
        pool.Store(snowAddress, snow);
    }
}
