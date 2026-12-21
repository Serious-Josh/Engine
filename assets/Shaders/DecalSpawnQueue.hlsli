#ifndef DECAL_SPAWN_QUEUE_HLSLI
#define DECAL_SPAWN_QUEUE_HLSLI

// Decal phase P4: the GPU spawn append queue (src/Renderer/Decals/DecalSpawnQueue.h). A pass that wants runtime decals (impacts,
// particles landing) gets the queue's raw UAV index from Renderer::GetDecalSpawnQueueIndex and a template ID from
// Engine::RegisterDecalSpawnTemplate, and calls DecalSpawnAppend per decal. At most 256 appends a frame are kept (the rest are
// counted and dropped); Engine spawns them a few frames later, each in the level holding its position.

static const uint DECAL_SPAWN_CAPACITY = 256u;
static const uint DECAL_SPAWN_HEADER_BYTES = 16u;
static const uint DECAL_SPAWN_STRIDE = 48u;

// position: world space; normal: the surface's, towards the viewer of the decal (it projects along -normal); size: metres
// across; rotation: radians about the normal; lifetimeScale: a factor on the template's lifetime. False past the frame's cap.
bool DecalSpawnAppend(uint queueIndex, float3 position, float3 normal, uint templateID, float size, float rotation,
    float lifetimeScale)
{
    RWByteAddressBuffer queue = ResourceDescriptorHeap[queueIndex];
    uint slot;
    queue.InterlockedAdd(0u, 1u, slot);

    if(slot >= DECAL_SPAWN_CAPACITY)
    {
        return false;
    }

    const uint offset = DECAL_SPAWN_HEADER_BYTES + slot * DECAL_SPAWN_STRIDE;
    queue.Store4(offset, uint4(asuint(position), templateID));
    queue.Store4(offset + 16u, uint4(asuint(normal), asuint(size)));
    queue.Store4(offset + 32u, uint4(asuint(rotation), asuint(lifetimeScale), 0u, 0u));
    return true;
}

#endif
