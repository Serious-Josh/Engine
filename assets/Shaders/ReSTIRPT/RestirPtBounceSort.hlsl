// The bounce split's material sort (T4-D1). K1 (RestirPtBounceFirstCS) lists the pixels whose x1 ray hit, in screen order, and
// for each sorted class also writes every entry's key (the hit's material index & 255) and counts the keys. Screen order is
// coherent at x1 but not at x2: x1's ray leaves in a random lobe direction, so neighbouring lanes of K2 shade unrelated
// materials and their bindless reads miss the descriptor cache. These two kernels reorder a class's list by key, so K2's
// lanes shade the same material:
//   RestirPtBounceSortScanCS     one group per class: the keys' counts become offsets (exclusive prefix sums), and the
//                                counts are cleared for the next sample. When one key holds at least the dominance share of
//                                the class (a scene with few materials), it marks the class skipped instead: the scatter
//                                leaves it and K2 reads it in screen order, which is then the cheaper order.
//   RestirPtBounceSortScatterCS  K2's indirect dispatch shape (the third argument record, the larger sorted class): each
//                                entry moves to its key's next place in the sorted list.
// Each pixel's work is unchanged; only the lane that does it changes. Layout: RestirPtBounceSortLayout.hlsli.

#include "RestirPtBounceSortLayout.hlsli"

cbuffer RestirPtBounceSortConstants : register(b0)
{
    uint bounceListIndex; // RWByteAddressBuffer UAV of the bounce list.
    uint pixelCount;      // Render pixels (the list's capacity).
    uint bounceSort;      // RESTIR_PT_BOUNCE_SORT_PLAIN | RESTIR_PT_BOUNCE_SORT_FULL
    uint bounceSortDominance; // The share of a class (of 256) one key must hold to skip its sort; 0 never skips.
};

// Each wave's total and largest count, for the prefix sums and the dominance test across the group (at least 4 lanes a wave).
groupshared uint g_bounceSortWaveTotals[RESTIR_PT_BOUNCE_SORT_KEYS / 4u];
groupshared uint g_bounceSortWaveLargest[RESTIR_PT_BOUNCE_SORT_KEYS / 4u];

[numthreads(RESTIR_PT_BOUNCE_SORT_KEYS, 1, 1)]
void RestirPtBounceSortScanCS(uint3 group : SV_GroupID, uint key : SV_GroupIndex)
{
    const uint materialClass = group.x;

    // The same for the whole group.
    if((bounceSort & (1u << materialClass)) == 0u)
    {
        return;
    }

    RWByteAddressBuffer list = ResourceDescriptorHeap[bounceListIndex];
    const uint countAddress = RestirPtBounceCountAddress(pixelCount, materialClass, key);
    const uint count = list.Load(countAddress);
    const uint wavePrefix = WavePrefixSum(count);
    const uint waveLargest = WaveActiveMax(count);
    const uint wave = key / WaveGetLaneCount();

    if(WaveGetLaneIndex() == WaveGetLaneCount() - 1u)
    {
        g_bounceSortWaveTotals[wave] = wavePrefix + count;
        g_bounceSortWaveLargest[wave] = waveLargest;
    }

    GroupMemoryBarrierWithGroupSync();

    uint before = 0u;

    for(uint previous = 0u; previous < wave; ++previous)
    {
        before += g_bounceSortWaveTotals[previous];
    }

    if(key == 0u)
    {
        uint largest = 0u;

        for(uint each = 0u; each < RESTIR_PT_BOUNCE_SORT_KEYS / WaveGetLaneCount(); ++each)
        {
            largest = max(largest, g_bounceSortWaveLargest[each]);
        }

        // The class's count is the keys' total; both stay below 2^24 pixels, so the products fit.
        const uint total = list.Load(4u * materialClass);
        list.Store(RestirPtBounceSortSkipAddress(pixelCount, materialClass),
            bounceSortDominance != 0u && 256u * largest >= bounceSortDominance * total ? 1u : 0u);
    }

    list.Store(RestirPtBounceOffsetAddress(pixelCount, materialClass, key), before + wavePrefix);
    list.Store(countAddress, 0u);
}

[numthreads(RESTIR_PT_BOUNCE_LANES, 1, 1)]
void RestirPtBounceSortScatterCS(uint3 thread : SV_DispatchThreadID)
{
    const uint entry = thread.y * (RESTIR_PT_BOUNCE_GROUP_ROW * RESTIR_PT_BOUNCE_LANES) + thread.x;
    RWByteAddressBuffer list = ResourceDescriptorHeap[bounceListIndex];

    [unroll]
    for(uint materialClass = 0u; materialClass < 2u; ++materialClass)
    {
        if((bounceSort & (1u << materialClass)) == 0u)
        {
            continue;
        }

        const uint count = list.Load(4u * materialClass);

        if(entry < count && list.Load(RestirPtBounceSortSkipAddress(pixelCount, materialClass)) == 0u)
        {
            const uint address = RestirPtBounceListAddress(pixelCount, materialClass, entry);
            const uint key = list.Load(RestirPtBounceKeyAddress(pixelCount, address));
            // One atomic per key per wave: the key's first lane takes places for all of the wave's lanes of that key, which
            // follow it in lane order (a scene with few materials would otherwise serialize every lane on one offset).
            const uint4 sameKey = WaveMatch(key);
            const uint rank = WaveMultiPrefixCountBits(true, sameKey);
            uint first = 0u;

            if(rank == 0u)
            {
                list.InterlockedAdd(RestirPtBounceOffsetAddress(pixelCount, materialClass, key),
                    countbits(sameKey.x) + countbits(sameKey.y) + countbits(sameKey.z) + countbits(sameKey.w), first);
            }

            // The first lane's place reaches the others as their exclusive prefix sum (only the first lane adds it).
            const uint leaderPlace = WaveMultiPrefixSum(first, sameKey);
            const uint place = (rank == 0u ? first : leaderPlace) + rank;

            // Always below the count once the counts were clear before K1 (ReSTIRPTPass clears them on creation).
            if(place < count)
            {
                list.Store(RestirPtBounceSortedAddress(pixelCount,
                    RestirPtBounceListAddress(pixelCount, materialClass, place)), list.Load(address));
            }
        }
    }
}
