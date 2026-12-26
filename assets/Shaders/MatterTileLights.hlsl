// Matter MP2 (build/matter/RC_Brief_MP2.md, design §10.4): the forward pass's table Lights on each particle. Runs once a frame
// inside the forward transparency recording, after ForwardTransparencyPass::Begin built the tile lists (CSForwardLightTiles) and
// before the first particle draw: each live particle takes the Lights of the 16 x 16 tile its centre falls in (every Light when
// the lists are off or the tile overflowed), unshadowed like glass, through its substance's phase function, and adds them to the
// radiance CSMatterLight wrote. Area Lights and the decal and mesh Lights in the table count as ordinary Lights here, as the tile
// lists include them.
#include "Matter.hlsli"
#include "MatterForward.hlsli"
#include "SceneLights.hlsli"

cbuffer MatterRootConstants : register(b1)
{
    uint4 matterRoot;
}

// CSMatterTileLights: every particle live after the emit (indirect, the light pass's dispatch).
[numthreads(MATTER_THREADS, 1, 1)]
void CSMatterTileLights(uint3 id : SV_DispatchThreadID)
{
    RWByteAddressBuffer offsets = ResourceDescriptorHeap[matterOffsets];
    const uint total = offsets.Load((MATTER_NEXT_OFFSETS + matterVolumeCount) * 4u);

    if(id.x >= total || forwardSceneLightCount == 0u)
    {
        return;
    }

    const uint volumeIndex = MatterFindVolume(id.x, MATTER_NEXT_OFFSETS, matterVolumeCount);
    const MatterVolume volume = matterVolumes[volumeIndex];
    const uint local = id.x - offsets.Load((MATTER_NEXT_OFFSETS + volumeIndex) * 4u);
    RWByteAddressBuffer next = ResourceDescriptorHeap[MatterNextList(volume)];
    const uint index = next.Load((volume.base + local) * 4u);
    const MatterParticle particle = MatterLoad(index);
    const MatterSubstance substance = matterSubstances[particle.substance];
    const float4 clip = mul(matterDrawViewProjection, float4(particle.position, 1.0f));

    if(clip.w <= 1.0e-3f)
    {
        return;
    }

    // The particle's tile (its centre on screen; off-screen particles take the nearest edge tile).
    uint count = forwardSceneLightCount;
    uint listBase = 0u;
    RWByteAddressBuffer lists = ResourceDescriptorHeap[forwardTileListIndex];

    if((forwardFlags & FORWARD_TILE_LISTS) != 0u)
    {
        const float2 uv = saturate(float2(clip.x / clip.w, -clip.y / clip.w) * 0.5f + 0.5f);
        const uint2 pixel = min(uint2(uv * float2(forwardRenderSize)), forwardRenderSize - 1u);
        const uint2 tile = pixel / ForwardTileSize;
        const uint tileBase = (tile.x + forwardTilesX * tile.y) * ForwardTileBytes;
        const uint listed = lists.Load(tileBase);

        if(listed != ForwardTileOverflow)
        {
            count = listed;
            listBase = tileBase + 4u;
        }
    }

    if(count == 0u)
    {
        return;
    }

    const float distance = max(length(particle.position), 1.0e-3f);
    const float3 toCamera = -particle.position / distance;
    const float3 world = particle.position + matterCameraPosition;
    const float variance = substance.colorVariance * (MatterUniform(particle.seed * 0x9E3779B1u + 17u) * 2.0f - 1.0f);
    const float3 albedo = saturate(substance.albedo * (1.0f + variance));
    float3 added = float3(0.0f, 0.0f, 0.0f);

    for(uint slot = 0u; slot < count; ++slot)
    {
        const uint light = listBase != 0u ? lists.Load(listBase + slot * 4u) : slot;
        float3 directionToLight;
        const float3 incidence = EvaluateSceneLightIncidence(SceneLightLoad(forwardSceneLightBufferIndex, light), world, directionToLight);
        added += MatterScattered(substance, albedo, incidence, directionToLight, toCamera);
    }

    RWByteAddressBuffer radianceBuffer = ResourceDescriptorHeap[matterRadiance];
    const uint2 packed = radianceBuffer.Load2(index * 8u);
    const float3 before = float3(f16tof32(packed.x), f16tof32(packed.x >> 16u), f16tof32(packed.y));
    const float3 radiance = MatterClampRadiance(before + added);

    // MP3a: an unlit glint mote (CSMatterLight's negative age) lives on where the tile Lights at least double its light.
    if(substance.glint != 0u && particle.age < 0.0f && dot(added, float3(0.2126f, 0.7152f, 0.0722f)) > dot(before, float3(0.2126f, 0.7152f, 0.0722f)))
    {
        RWByteAddressBuffer c = ResourceDescriptorHeap[matterParticleC];
        c.Store(index * 16u + 8u, asuint(0.0f));
    }
    radianceBuffer.Store2(index * 8u, uint2(MatterPackHalves(radiance.r, radiance.g), MatterPackHalves(radiance.b, 1.0f)));
}
