// Levels of detail. The renderer chooses a level per object and says how far it has turned into the next coarser one: 0 up
// close, 1 where the next level takes over (MeshLevelSelection.cpp). Both levels look the same there, so the change is smooth.
#ifndef MESH_LEVEL_BLEND_HLSLI
#define MESH_LEVEL_BLEND_HLSLI

// Foliage: the leaves the next level lacks shrink to nothing while the others grow in their place. `morphIndex` is a raw
// buffer of four floats per vertex (the leaf's centre, then its size in the next level), or 0xFFFFFFFF.
float3 MeshLevelMorph(float3 position, uint vertexId, uint morphIndex, float blend)
{
    if(morphIndex == 0xFFFFFFFFu || !(blend > 0.0f))
    {
        return position;
    }

    ByteAddressBuffer morph = ResourceDescriptorHeap[morphIndex];
    const float4 record = asfloat(morph.Load4(vertexId * 16u));
    return record.xyz + (position - record.xyz) * lerp(1.0f, record.w, blend);
}

#endif
