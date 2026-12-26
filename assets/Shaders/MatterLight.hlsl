// Matter MP0 (build/matter/Matter_Design_MP0_Extract.md §10): lighting per particle, not per pixel, and the depth sort of the volumes
// that hold Blend particles. On the frame list, after AIR's split, before the forward transparency pass draws the sprites.
//
// The light: ambient and sky from the haze light cache at the particle's froxel (its ambient ratio R times the environment's mean
// radiance), plus the sun with the cache's shadowed sun visibility, through the substance's phase function (MP2), plus its
// blackbody emission (MP2: the working-space table times the emissivity). Large near (hero) particles trace one sun shadow ray
// instead of the cache's visibility, at most MATTER_SUN_SHADOW_BUDGET a frame (MP2). The forward pass's tile Lights are added by
// CSMatterTileLights once the forward pass built its tile lists (MatterTileLights.hlsl).
#include "Matter.hlsli"
#include "HazeVisibility.hlsli"
#include "SceneRayMask.hlsli"

SamplerState matterLinearClamp : register(s0);
// MP2: the TLAS when matterSunShadows is 1 (else t2 holds an unused buffer and no ray is traced).
RaytracingAccelerationStructure matterScene : register(t2);

// Hero particles nearer than this trace their own sun shadow ray (MP2).
static const float MATTER_SUN_SHADOW_DISTANCE = 30.0f;

// 1 when nothing opaque lies between the world point and the sun.
float MatterSunVisible(float3 origin, float3 direction)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.02f;
    ray.TMax = 1.0e4f;
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> query;
    query.TraceRayInline(matterScene, RAY_FLAG_NONE, SCENE_RAY_MASK, ray);

    while(query.Proceed())
    {
    }

    return query.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? 0.0f : 1.0f;
}

// CSMatterClearBins / CSMatterPrefix: x the sort slot's first bin offset is computed from SV_GroupID.y (the sort slot).
cbuffer MatterRootConstants : register(b1)
{
    uint4 matterRoot;
}

// The environment's mean radiance over all directions (EditorMist.hlsl EnvironmentRadiance: the irradiance cube's six axes / 6 pi).
float3 MatterEnvironmentRadiance()
{
    if(matterEnvironmentIrradiance == 0xFFFFFFFFu)
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    TextureCube<float4> irradiance = ResourceDescriptorHeap[matterEnvironmentIrradiance];
    const float3 axes[6] = {float3(1, 0, 0), float3(-1, 0, 0), float3(0, 1, 0), float3(0, -1, 0), float3(0, 0, 1), float3(0, 0, -1)};
    float3 sum = float3(0.0f, 0.0f, 0.0f);

    for(uint axis = 0u; axis < 6u; ++axis)
    {
        sum += irradiance.SampleLevel(matterLinearClamp, axes[axis], 0.0f).rgb;
    }

    return sum / (6.0f * 3.14159265f);
}

// CSMatterClearBins: Dispatch(SortBins / 256, sortedCount).
[numthreads(256, 1, 1)]
void CSMatterClearBins(uint3 id : SV_DispatchThreadID)
{
    RWByteAddressBuffer bins = ResourceDescriptorHeap[matterSortBins];
    bins.Store((id.y * MATTER_SORT_BINS + id.x) * 4u, 0u);
}

// CSMatterLight: every particle live after the emit (indirect). Writes its radiance (half4: rgb, a = 1) and, in a sorted volume,
// its depth key and the key's count.
[numthreads(MATTER_THREADS, 1, 1)]
void CSMatterLight(uint3 id : SV_DispatchThreadID)
{
    RWByteAddressBuffer offsets = ResourceDescriptorHeap[matterOffsets];
    const uint total = offsets.Load((MATTER_NEXT_OFFSETS + matterVolumeCount) * 4u);

    if(id.x >= total)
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
    const float distance = max(length(particle.position), 1.0e-3f);

    // The haze light cache at the particle (its froxel: screen position and distance).
    float4 visibility = float4(1.0f, 1.0f, 1.0f, 1.0f);
    const float4 clip = mul(matterViewProjection, float4(particle.position, 1.0f));

    if(matterHazeVisibility != 0xFFFFFFFFu && clip.w > 1.0e-3f)
    {
        const float2 uv = saturate(float2(clip.x / clip.w, -clip.y / clip.w) * 0.5f + 0.5f);
        visibility = HazeVisibilityAt(matterHazeVisibility, matterLinearClamp, uv, distance);
    }

    // The ambient (isotropic: any normalized phase function returns albedo x L), the sun through the substance's phase function, and
    // the blackbody glow.
    const float3 toCamera = -particle.position / distance;
    const float variance = substance.colorVariance * (MatterUniform(particle.seed * 0x9E3779B1u + 17u) * 2.0f - 1.0f);
    const float3 albedo = saturate(substance.albedo * (1.0f + variance));
    // MP3c (Josh's feedback #7c): the light cache's share R counts the daylight that reaches the air, not the light the room's own
    // lamps bounce off its walls, so grains in an enclosed room away from a lamp were black whatever their albedo (dust looked like
    // soot). As the AIR mist's fill (EditorMist.hlsl MistAmbientLight, the same switch), enclosed air (R below 1) takes up to
    // MatterIndoorFloor x matterIndoorFill of the environment, fading out as the air opens (1 - R); open air keeps R exactly.
    // AIR humidity H0 (matterLightCacheReference): R is over HazeLightReference, so R times it is the mean light that arrives, indoors
    // and out; no fill (the AIR mist takes the same light).
    static const float MatterIndoorFloor = 0.25f;
    float3 ambient;

    if(matterLightCacheReference != 0u)
    {
        ambient = visibility.rgb * HazeLightReference(MatterEnvironmentRadiance());
    }
    else
    {
        const float3 share = visibility.rgb + matterIndoorFill * MatterIndoorFloor * saturate(1.0f - visibility.rgb);
        ambient = share * MatterEnvironmentRadiance();
    }
    float sunVisibility = visibility.a;

    if(matterSunShadows != 0u && (particle.flags & MATTER_FLAG_HERO) != 0u && distance < MATTER_SUN_SHADOW_DISTANCE &&
        any(matterSunRadiance > 0.0f))
    {
        RWByteAddressBuffer state = ResourceDescriptorHeap[matterVolumeState];
        uint claimed;
        state.InterlockedAdd(MatterGlobalAddress(MATTER_GLOBAL_SUN_SHADOWS), 1u, claimed);

        if(claimed < MATTER_SUN_SHADOW_BUDGET)
        {
            sunVisibility = MatterSunVisible(particle.position + matterCameraPosition, matterSunDirectionToLight);
            state.InterlockedAdd((volume.slot * MATTER_STATE_WORDS + MATTER_STATE_SUN_SHADOWS) * 4u, 1u);
        }
    }

    const float3 sun = MatterScattered(substance, albedo, matterSunRadiance * sunVisibility, matterSunDirectionToLight, toCamera);

    // MP3a: a glint mote spawned this frame survives with probability max(sun visibility, MATTER_GLINT_SHADE_FLOOR)
    // (MatterReference::GlintSpawnProbability's light term); the others are marked with a negative age, which CSMatterTileLights clears
    // when a lamp lights the mote and the update otherwise ends.
    if(substance.glint != 0u && particle.age == 0.0f &&
        MatterUniform(particle.seed * 0x27D4EB2Fu + 11u) >= max(saturate(sunVisibility), MATTER_GLINT_SHADE_FLOOR))
    {
        RWByteAddressBuffer c = ResourceDescriptorHeap[matterParticleC];
        c.Store(index * 16u + 8u, asuint(-1.0e6f));
    }
    const float3 emission = substance.emissivity * substance.glowGain * matterEmissionScale * MatterBlackbody(particle.temperature);
    const float3 radiance = MatterClampRadiance(albedo * ambient + sun + emission);
    RWByteAddressBuffer radianceBuffer = ResourceDescriptorHeap[matterRadiance];
    radianceBuffer.Store2(index * 8u, uint2(MatterPackHalves(radiance.r, radiance.g), MatterPackHalves(radiance.b, 1.0f)));

    if(volume.sortSlot != 0xFFFFFFFFu)
    {
        // Far first: the farthest particle has the smallest key.
        const float scaled = (log2(distance) - volume.keyNear) * volume.keyScale;
        const uint key = 65535u - uint(clamp(scaled, 0.0f, 65535.0f));
        RWByteAddressBuffer keys = ResourceDescriptorHeap[matterKeys];
        keys.Store(index * 4u, key);
        RWByteAddressBuffer bins = ResourceDescriptorHeap[matterSortBins];
        bins.InterlockedAdd((volume.sortSlot * MATTER_SORT_BINS + key) * 4u, 1u);
    }
}

groupshared uint matterScan[1024];

// CSMatterPrefix: Dispatch(1, sortedCount), 1024 threads, 64 bins each: the bins' exclusive prefix (each bin then holds where its
// first particle goes).
[numthreads(1024, 1, 1)]
void CSMatterPrefix(uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID)
{
    RWByteAddressBuffer bins = ResourceDescriptorHeap[matterSortBins];
    const uint first = group.y * MATTER_SORT_BINS + thread.x * 64u;
    uint sum = 0u;

    for(uint bin = 0u; bin < 64u; ++bin)
    {
        sum += bins.Load((first + bin) * 4u);
    }

    matterScan[thread.x] = sum;
    GroupMemoryBarrierWithGroupSync();

    for(uint step = 1u; step < 1024u; step <<= 1u)
    {
        const uint value = thread.x >= step ? matterScan[thread.x - step] : 0u;
        GroupMemoryBarrierWithGroupSync();
        matterScan[thread.x] += value;
        GroupMemoryBarrierWithGroupSync();
    }

    uint running = matterScan[thread.x] - sum;

    for(uint bin = 0u; bin < 64u; ++bin)
    {
        const uint count = bins.Load((first + bin) * 4u);
        bins.Store((first + bin) * 4u, running);
        running += count;
    }
}

// CSMatterScatter: every particle live after the emit (indirect); a sorted volume's go to their key's place in its sorted list.
[numthreads(MATTER_THREADS, 1, 1)]
void CSMatterScatter(uint3 id : SV_DispatchThreadID)
{
    RWByteAddressBuffer offsets = ResourceDescriptorHeap[matterOffsets];
    const uint total = offsets.Load((MATTER_NEXT_OFFSETS + matterVolumeCount) * 4u);

    if(id.x >= total)
    {
        return;
    }

    const uint volumeIndex = MatterFindVolume(id.x, MATTER_NEXT_OFFSETS, matterVolumeCount);
    const MatterVolume volume = matterVolumes[volumeIndex];

    if(volume.sortSlot == 0xFFFFFFFFu)
    {
        return;
    }

    const uint local = id.x - offsets.Load((MATTER_NEXT_OFFSETS + volumeIndex) * 4u);
    RWByteAddressBuffer next = ResourceDescriptorHeap[MatterNextList(volume)];
    const uint index = next.Load((volume.base + local) * 4u);
    RWByteAddressBuffer keys = ResourceDescriptorHeap[matterKeys];
    RWByteAddressBuffer bins = ResourceDescriptorHeap[matterSortBins];
    uint place;
    bins.InterlockedAdd((volume.sortSlot * MATTER_SORT_BINS + keys.Load(index * 4u)) * 4u, 1u, place);
    RWByteAddressBuffer sorted = ResourceDescriptorHeap[matterSorted];
    sorted.Store((volume.base + min(place, volume.capacity - 1u)) * 4u, index);
}
