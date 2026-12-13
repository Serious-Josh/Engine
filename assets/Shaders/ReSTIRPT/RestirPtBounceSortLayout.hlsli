// The bounce split's pixel list buffer (R-41) and its material sort (T4-D1), shared by the bounce kernels
// (RestirPtInitialBody.hlsli) and the sort kernels (RestirPtBounceSort.hlsl). With N = render pixels, in bytes:
//   0, 4                 the classes' counts (class 0 plain, class 1 full)
//   8 .. 8 + 4N          the list: class 0's entries from the start, class 1's from the end
//   8 + 4N .. 8 + 8N     each list position's sort key (the hit's material index & 255), written only for a sorted class
//   8 + 8N               256 key counts per class (zero between sorts: the scan clears them)
//   8 + 8N + 2048        256 key offsets per class (the scan writes them, the scatter advances them)
//   8 + 8N + 4096        the sorted list, at the same positions as the list
//   8 + 12N + 4096       per class, nonzero when the scan skipped this sample's sort (one material dominates the class)
// ReSTIRPTPass::EnsureBounceSplit allocates it (BounceListBytes).
#ifndef RESTIR_PT_BOUNCE_SORT_LAYOUT_HLSLI
#define RESTIR_PT_BOUNCE_SORT_LAYOUT_HLSLI

// K2's indirect dispatch, which the sort scatter shares: groups of 64 lanes, 128 groups a row (its groups do not fit one
// dimension at 4K).
static const uint RESTIR_PT_BOUNCE_GROUP_ROW = 128u;
static const uint RESTIR_PT_BOUNCE_LANES = 64u;

static const uint RESTIR_PT_BOUNCE_SORT_KEYS = 256u;
static const uint RESTIR_PT_BOUNCE_SORT_PLAIN = 1u;
static const uint RESTIR_PT_BOUNCE_SORT_FULL = 2u;

// Where entry n of a class's pixels is: after the two counts, class 0 from the list's start and class 1 from its end.
uint RestirPtBounceListAddress(uint pixelCount, uint materialClass, uint entry)
{
    return 8u + 4u * (materialClass == 0u ? entry : pixelCount - 1u - entry);
}

// A list position's key, from its list address.
uint RestirPtBounceKeyAddress(uint pixelCount, uint listAddress)
{
    return listAddress + 4u * pixelCount;
}

uint RestirPtBounceCountAddress(uint pixelCount, uint materialClass, uint key)
{
    return 8u + 8u * pixelCount + 4u * (RESTIR_PT_BOUNCE_SORT_KEYS * materialClass + key);
}

uint RestirPtBounceOffsetAddress(uint pixelCount, uint materialClass, uint key)
{
    return RestirPtBounceCountAddress(pixelCount, materialClass, key) + 8u * RESTIR_PT_BOUNCE_SORT_KEYS;
}

// The sorted list's position, from the list address of the same position.
uint RestirPtBounceSortedAddress(uint pixelCount, uint listAddress)
{
    return listAddress + 8u * pixelCount + 16u * RESTIR_PT_BOUNCE_SORT_KEYS;
}

// Nonzero when the scan found one key holding at least the dominance share of the class: K2 then reads the list in screen
// order (sorting would cost K2 the screen order's coherence and save it almost no divergence).
uint RestirPtBounceSortSkipAddress(uint pixelCount, uint materialClass)
{
    return 8u + 12u * pixelCount + 16u * RESTIR_PT_BOUNCE_SORT_KEYS + 4u * materialClass;
}

#endif
