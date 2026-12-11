#ifndef ENGINE_DISPLACEMENT_CORNER_TABLE_HLSLI
#define ENGINE_DISPLACEMENT_CORNER_TABLE_HLSLI

// DisplacementEvaluate.hlsli's DisplacementLoadCornerPlanes: a welded corner's sectors from the corner table
// (DisplacementSelect.hlsl's CornerHeights), included after the includer's constants. It reads the table through
// DISPLACEMENT_CORNER_TABLE (ByteAddressBuffer by default, the selection's RWByteAddressBuffer) at cornerBufferIndex.
#ifndef DISPLACEMENT_CORNER_TABLE
#define DISPLACEMENT_CORNER_TABLE ByteAddressBuffer
#endif

DisplacementCornerPlanes DisplacementLoadCornerPlanes(uint cornerBase, uint welded)
{
    DISPLACEMENT_CORNER_TABLE table = ResourceDescriptorHeap[cornerBufferIndex];
    const uint address = (cornerBase + welded) * DisplacementCornerWords * 4u;
    DisplacementCornerPlanes planes;
    const bool faded = (table.Load(address + DisplacementCornerFlagsWord * 4u) & DisplacementCornerFadeBit) != 0u;
    const uint4 entries = table.Load4(address + DisplacementCornerHeightWord * 4u);
    const uint heights[4] = {entries.x, entries.y, entries.z, entries.w};

    [unroll]
    for(uint slot = 0u; slot < DisplacementCornerSectors; ++slot)
    {
        planes.direction[slot] = faded ? float3(0.0f, 0.0f, 0.0f) :
            asfloat(table.Load3(address + (DisplacementCornerDirectionWord + slot * 3u) * 4u));
        planes.height[slot] = faded || heights[slot] == 0u ? 0.0f : DisplacementUnorderedFloat(heights[slot]);
    }

    return planes;
}

#endif
