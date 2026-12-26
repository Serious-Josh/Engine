// Matter (build/matter/Matter_Design_MP0_Extract.md §5, §6.3-§6.6, §7; build/matter/RC_Brief_MP1.md): the simulation. One update
// kernel (CSMatterUpdate: age, eviction, Reynolds-aware drag toward AIR's wind with sub-grid turbulence, gravity and buoyancy, substeps
// with depth-buffer and AIR sub-cell collision, sliding, sleeping, the microphysics, the volume's edges), then the emit kernel, the
// splash kernel and the small bookkeeping kernels around them. Every particle dispatch is indirect, sized by the live count.
//
// Each volume owns a contiguous range [base, base + capacity) of the pool: its particles, its free stack and its two live lists all
// live in that range, so a volume that unloads frees exactly its range (no compaction elsewhere). A volume keeps its own list parity
// and the camera its particles are relative to, so a volume that skips frames (its tier) or is frozen loses nothing.
#include "Matter.hlsli"
#include "AirSample.hlsli"

StructuredBuffer<MatterSpawn> matterSpawns : register(t2);
// MP3: one row per emitter slot (MatterEmitterParamsGpu).
StructuredBuffer<MatterEmitterParams> matterEmitterParams : register(t3);

// MatterReference::ParcelMaximumAge, UnfoldRange.
static const float MATTER_PARCEL_MAXIMUM_AGE = 2.0f;
// MP3 (steam): the radius whose drag a parcel feels (MatterReference::ParcelDragRadius).
static const float MATTER_PARCEL_DRAG_RADIUS = 0.0015f;

MatterEmitterParams MatterEmitterParamsOf(uint slot)
{
    MatterEmitterParams params = (MatterEmitterParams)0;

    if(slot < matterEmitterSlots)
    {
        params = matterEmitterParams[slot];
    }

    return params;
}

// MP3 (design 8.1): a particle's mass into AIR's mist at its cell (lost without the source buffer or outside AIR's window). False for a
// substance without a fold density (it cannot become mist).
bool MatterFold(MatterParticle particle, MatterSubstance substance)
{
    if(substance.foldDensityPerKg <= 0.0f)
    {
        return false;
    }

    if(matterAirSources != 0xFFFFFFFFu && matterAir.valid != 0u)
    {
        RWByteAddressBuffer sources = ResourceDescriptorHeap[matterAirSources];
        const float quantity = particle.mass * substance.foldDensityPerKg;
        const uint key = MatterSourceKeyAt(particle.position + matterCameraPosition);
        MatterAirAdd(sources, key, substance, quantity, true);
    }

    return true;
}

// CSMatterReset: x the slot, y its base, z its capacity, w unused. Otherwise unused.
cbuffer MatterRootConstants : register(b1)
{
    uint4 matterRoot;
}

SamplerState matterLinearClamp : register(s0);

uint MatterStateAddress(uint slot, uint word)
{
    return (slot * MATTER_STATE_WORDS + word) * 4u;
}

// CSMatterReset: a volume's range taken into use (new, moved or resized): every index free, nothing live, counters cleared.
[numthreads(256, 1, 1)]
void CSMatterReset(uint3 id : SV_DispatchThreadID)
{
    const uint slot = matterRoot.x;
    const uint base = matterRoot.y;
    const uint capacity = matterRoot.z;
    RWByteAddressBuffer freeStack = ResourceDescriptorHeap[matterFreeStack];

    if(id.x < capacity)
    {
        freeStack.Store((base + id.x) * 4u, base + capacity - 1u - id.x);
    }

    if(id.x < MATTER_STATE_WORDS)
    {
        RWByteAddressBuffer state = ResourceDescriptorHeap[matterVolumeState];
        state.Store(MatterStateAddress(slot, id.x), id.x == MATTER_STATE_FREE_TOP ? capacity :
            id.x == MATTER_STATE_EVICT_BIN ? 0xFFFFFFFFu : 0u);
    }

    if(id.x < MATTER_HISTOGRAM_BINS)
    {
        RWByteAddressBuffer histogram = ResourceDescriptorHeap[matterHistogram];
        histogram.Store((slot * MATTER_HISTOGRAM_BINS + id.x) * 4u, 0u);
    }
}

groupshared uint matterPrefix[MATTER_MAXIMUM_VOLUMES];

// CSMatterArgs (one group): the live counts' prefix over the active volumes, the update's dispatch, each volume's eviction threshold
// for this frame (from last frame's importance histogram and this frame's demand), and the per-frame counters cleared.
[numthreads(MATTER_MAXIMUM_VOLUMES, 1, 1)]
void CSMatterArgs(uint3 id : SV_GroupThreadID)
{
    const uint index = id.x;
    RWByteAddressBuffer state = ResourceDescriptorHeap[matterVolumeState];
    RWByteAddressBuffer histogram = ResourceDescriptorHeap[matterHistogram];
    RWByteAddressBuffer offsets = ResourceDescriptorHeap[matterOffsets];
    RWByteAddressBuffer arguments = ResourceDescriptorHeap[matterArguments];
    uint live = 0u;

    if(index < matterVolumeCount)
    {
        const MatterVolume volume = matterVolumes[index];
        live = min(state.Load(MatterStateAddress(volume.slot, volume.parity)), volume.capacity);
        state.Store(MatterStateAddress(volume.slot, volume.parity ^ 1u), 0u);

        // Room for the new particles: evict the least important first (lowest histogram bins, the threshold bin in part).
        const int need = int(live) + int(volume.demand) - int(volume.capacity);
        uint evictBin = 0xFFFFFFFFu;
        float fraction = 0.0f;

        if(need > 0)
        {
            uint below = 0u;

            for(uint bin = 0u; bin < MATTER_HISTOGRAM_BINS; ++bin)
            {
                const uint count = histogram.Load((volume.slot * MATTER_HISTOGRAM_BINS + bin) * 4u);

                if(below + count >= uint(need))
                {
                    evictBin = bin;
                    fraction = count > 0u ? float(uint(need) - below) / float(count) : 0.0f;
                    break;
                }

                below += count;
            }
        }

        state.Store(MatterStateAddress(volume.slot, MATTER_STATE_EVICT_BIN), evictBin);
        state.Store(MatterStateAddress(volume.slot, MATTER_STATE_EVICT_FRACTION), asuint(fraction));

        for(uint word = MATTER_STATE_SPAWNED; word <= MATTER_STATE_DROPPED; ++word)
        {
            state.Store(MatterStateAddress(volume.slot, word), 0u);
        }

        // Words 16-18 (the frame list's counts) wait for the post.
        for(uint counter = MATTER_STATE_COLLIDED; counter <= MATTER_STATE_RAYS; ++counter)
        {
            state.Store(MatterStateAddress(volume.slot, counter), 0u);
        }

        // MP3a: aerosol folds and glint spawns, counted by this frame's emit.
        state.Store(MatterStateAddress(volume.slot, MATTER_STATE_AEROSOLS), 0u);
        state.Store(MatterStateAddress(volume.slot, MATTER_STATE_GLINTS), 0u);
        // MP3: folds, unfolds and two-way particles, counted by this frame's update and emit.
        state.Store(MatterStateAddress(volume.slot, MATTER_STATE_FOLDED), 0u);
        state.Store(MatterStateAddress(volume.slot, MATTER_STATE_UNFOLDED), 0u);
        state.Store(MatterStateAddress(volume.slot, MATTER_STATE_COUPLED), 0u);

        for(uint bin = 0u; bin < MATTER_HISTOGRAM_BINS; ++bin)
        {
            histogram.Store((volume.slot * MATTER_HISTOGRAM_BINS + bin) * 4u, 0u);
        }
    }

    // The emitters' live counts are recounted by the update (survivors) and the emit (new particles).
    RWByteAddressBuffer emitterCounts = ResourceDescriptorHeap[matterEmitterCounts];

    for(uint emitter = index; emitter < matterEmitterSlots; emitter += MATTER_MAXIMUM_VOLUMES)
    {
        // MP6 feedback 3: Evict oldest at cap: last frame's refusals, live count and oldest age, for this frame's update.
        const uint lastLive = emitterCounts.Load(MatterEmitterWordAddress(MATTER_EMITTER_LIVE, emitter));
        emitterCounts.Store(MatterEmitterWordAddress(MATTER_EMITTER_LAST_LIVE, emitter), lastLive);
        emitterCounts.Store(MatterEmitterWordAddress(MATTER_EMITTER_LIVE, emitter), 0u);
        emitterCounts.Store(MatterEmitterWordAddress(MATTER_EMITTER_LAST_REFUSED, emitter),
            emitterCounts.Load(MatterEmitterWordAddress(MATTER_EMITTER_REFUSED, emitter)));
        emitterCounts.Store(MatterEmitterWordAddress(MATTER_EMITTER_REFUSED, emitter), 0u);
        emitterCounts.Store(MatterEmitterWordAddress(MATTER_EMITTER_LAST_OLDEST, emitter),
            emitterCounts.Load(MatterEmitterWordAddress(MATTER_EMITTER_OLDEST, emitter)));
        emitterCounts.Store(MatterEmitterWordAddress(MATTER_EMITTER_OLDEST, emitter), 0u);
        emitterCounts.Store(MatterEmitterWordAddress(MATTER_EMITTER_LAST_TRIED, emitter),
            emitterCounts.Load(MatterEmitterWordAddress(MATTER_EMITTER_TRIED, emitter)));
        emitterCounts.Store(MatterEmitterWordAddress(MATTER_EMITTER_TRIED, emitter), 0u);
    }

    // Inclusive scan (Hillis-Steele) of the live counts.
    matterPrefix[index] = live;
    GroupMemoryBarrierWithGroupSync();

    for(uint step = 1u; step < MATTER_MAXIMUM_VOLUMES; step <<= 1u)
    {
        const uint value = index >= step ? matterPrefix[index - step] : 0u;
        GroupMemoryBarrierWithGroupSync();
        matterPrefix[index] += value;
        GroupMemoryBarrierWithGroupSync();
    }

    if(index < matterVolumeCount)
    {
        offsets.Store(index * 4u, matterPrefix[index] - live);
    }

    if(index == 0u)
    {
        const uint total = matterVolumeCount > 0u ? matterPrefix[matterVolumeCount - 1u] : 0u;
        offsets.Store(matterVolumeCount * 4u, total);
        arguments.Store3(MATTER_UPDATE_ARGUMENTS, uint3((total + MATTER_THREADS - 1u) / MATTER_THREADS, 1u, 1u));
        // The frame's hero rays and splash requests.
        arguments.Store2(MATTER_COUNTERS_OFFSET, uint2(0u, 0u));
        // MP2: the hero sun shadow rays' counter (the light pass writes it on the frame list, where the arguments are read-only).
        state.Store(MatterGlobalAddress(MATTER_GLOBAL_SUN_SHADOWS), 0u);
    }
}

// AIR's buffers as its piece-aware sampler (AirSample.hlsli) reads them, with `ambient` outside the window.
AirPathField MatterAirPath(float3 ambient)
{
    AirPathField path;
    path.field = matterAir;
    path.obstacleIndex = matterAir.obstacleIndex;
    path.pieceIndex = matterAir.pieceIndex;
    path.velocityIndex = matterAir.velocityIndex;
    path.velocityPiece1Index = matterAir.velocityPiece1Index;
    path.ambient = ambient;
    return path;
}

// The state (velocity xyz, ΔT w) of the fluid piece holding a world point in or beside a cell with solid voxels: AIR's own sampler,
// so a point next to a wall reads the air on its side of it, warm steam included, never a blend across the wall. False when the point
// lies in a solid sub-cell or outside the window.
bool MatterAirStateBesideSolid(float3 world, float3 ambient, out float4 state)
{
    state = float4(ambient, 0.0f);
    const AirPathField path = MatterAirPath(ambient);
    const float3 position = world * matterAir.inverseCellSize - float3(matterAir.minimum);
    const int3 cell = matterAir.minimum + int3(floor(position));
    const AirCell holder = AirLoadCell(path, cell);

    if(!holder.inside)
    {
        return false;
    }

    const int3 subcell = clamp(int3(floor(position * 4.0f)) - (cell - matterAir.minimum) * 4, 0, 3);
    const uint piece = AirPieceOfSubcell(holder, subcell);

    if(piece == AirNoPiece)
    {
        return false;
    }

    AirPathEnd at;
    at.position = position;
    at.stopped = false;
    at.reached = false;
    at.cell = cell;
    at.inside = true;
    at.piece = piece;
    state = AirSampleState(path, at, float3(0.0f, 0.0f, 0.0f), AirPieceState(path, cell, piece));
    return true;
}

// The wind at a world position: AIR's (trilinear over the free cells around it, as WindAirSample.hlsl), faded to the ambient wind
// over the window's outer cells; AIR's ΔT there (weighted like the wind); and the resolved shear across the cell (the weighted
// spread of the corners' velocities around their mean), for the sub-grid turbulence.
float3 MatterAirAt(float3 world, float3 ambient, bool coupled, out float deltaTemperature, out bool inAir, out float shear)
{
    deltaTemperature = 0.0f;
    inAir = false;
    shear = 0.0f;

    if(!coupled || matterAir.valid == 0u)
    {
        return ambient;
    }

    const float3 coordinate = world * matterAir.inverseCellSize - 0.5f;
    const int3 low = int3(floor(coordinate));
    const float3 fraction = coordinate - float3(low);
    float3 velocity = float3(0.0f, 0.0f, 0.0f);
    float squares = 0.0f;
    float temperature = 0.0f;
    float weight = 0.0f;
    bool besideSolid = false;
    ByteAddressBuffer field = ResourceDescriptorHeap[NonUniformResourceIndex(matterAir.velocityIndex)];

    for(uint corner = 0u; corner < 8u; ++corner)
    {
        const int3 offset = int3(corner & 1u, (corner >> 1u) & 1u, (corner >> 2u) & 1u);
        const int3 cell = low + offset;

        if(!AirContains(matterAir, cell))
        {
            continue;
        }

        if((AirObstacle(matterAir, cell) & AirObstacleBlocked) != 0u)
        {
            besideSolid = true;
            continue;
        }

        const float3 along = lerp(1.0f - fraction, fraction, float3(offset));
        const float cornerWeight = along.x * along.y * along.z;
        const float4 value = asfloat(field.Load4(AirVelocityAddress(matterAir, AirSlotOf(matterAir, cell))));
        velocity += value.xyz * cornerWeight;
        squares += dot(value.xyz, value.xyz) * cornerWeight;
        temperature += value.w * cornerWeight;
        weight += cornerWeight;
    }

    // Beside a solid the plain trilinear above skips the solid's cells, which also hold the air next to it: there the piece-aware
    // sampler gives the point's own piece (the shear keeps the free corners' spread, or none).
    float4 split;

    if(besideSolid && MatterAirStateBesideSolid(world, ambient, split))
    {
        const float spread = weight > 1.0e-4f ? sqrt(max(squares / weight - dot(velocity / weight, velocity / weight), 0.0f)) : 0.0f;
        velocity = split.xyz;
        temperature = split.w;
        squares = dot(split.xyz, split.xyz) + spread * spread;
        weight = 1.0f;
    }

    if(weight <= 1.0e-4f)
    {
        return ambient;
    }

    const float3 mean = velocity / weight;
    const float3 fromLow = coordinate - float3(matterAir.minimum);
    const float3 fromHigh = float3(matterAir.minimum + int3(matterAir.dimensions)) - 1.0f - coordinate;
    const float depth = min(min(min(fromLow.x, fromLow.y), fromLow.z), min(min(fromHigh.x, fromHigh.y), fromHigh.z));
    const float fade = saturate(depth / MATTER_AIR_FADE_CELLS) * saturate(weight);
    deltaTemperature = temperature / weight * fade;
    inAir = fade > 0.0f;
    shear = sqrt(max(squares / weight - dot(mean, mean), 0.0f)) * fade;
    return lerp(ambient, mean, fade);
}

// A point of the depth snapshot, camera-relative (this camera), from its pixel.
float3 MatterSnapshotPoint(Texture2D<float> snapshot, int2 pixel, out bool valid)
{
    pixel = clamp(pixel, int2(0, 0), int2(matterSnapshotSize) - 1);
    const float depth = snapshot.Load(int3(pixel, 0));
    valid = depth > 0.0f;
    const float2 uv = (float2(pixel) + 0.5f) / float2(matterSnapshotSize);
    const float4 clip = mul(matterSnapshotInverseViewProjection, float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, depth, 1.0f));
    return clip.xyz / clip.w;
}

// What the depth snapshot knows of a point.
static const uint MATTER_DEPTH_SEEN = 0u;
static const uint MATTER_DEPTH_OFF_SCREEN = 1u;
static const uint MATTER_DEPTH_HIDDEN = 2u;

struct MatterDepthSample
{
    uint state;
    // Seen: the point lies behind the surface, within `thickness` (it went into it).
    bool inside;
    float3 surface;
    int2 pixel;
};

MatterDepthSample MatterSampleDepth(float3 position, float thickness)
{
    MatterDepthSample result;
    result.state = MATTER_DEPTH_OFF_SCREEN;
    result.inside = false;
    result.surface = position;
    result.pixel = int2(0, 0);

    if(matterSnapshotValid == 0u || matterDepthSnapshot == 0xFFFFFFFFu)
    {
        return result;
    }

    const float4 clip = mul(matterSnapshotViewProjection, float4(position, 1.0f));

    if(clip.w <= 1.0e-3f)
    {
        return result;
    }

    const float2 ndc = clip.xy / clip.w;

    if(any(abs(ndc) >= 1.0f))
    {
        return result;
    }

    Texture2D<float> snapshot = ResourceDescriptorHeap[matterDepthSnapshot];
    result.pixel = int2((float2(ndc.x, -ndc.y) * 0.5f + 0.5f) * float2(matterSnapshotSize));
    bool valid;
    result.surface = MatterSnapshotPoint(snapshot, result.pixel, valid);
    result.state = MATTER_DEPTH_SEEN;

    if(!valid)
    {
        // Sky behind it: nothing to meet.
        return result;
    }

    const float particleDistance = length(position - matterSnapshotCamera);
    const float surfaceDistance = length(result.surface - matterSnapshotCamera);

    if(particleDistance > surfaceDistance + thickness)
    {
        result.state = MATTER_DEPTH_HIDDEN;
    }
    else
    {
        result.inside = particleDistance > surfaceDistance;
    }

    return result;
}

// MP6 feedback 2 (Josh: landed chips crept toward the camera): a point placed on a depth-buffer surface is pushed out along the
// surface's normal, from where it went in, to `offset` above the surface's plane. (Placing it at the pixel's surface point moved it
// along the view ray: at a grazing floor, by the penetration over the angle's sine, toward the camera, at every contact.)
float3 MatterPlaceOnSurface(float3 position, float3 surface, float3 normal, float offset)
{
    return position + normal * (offset - dot(position - surface, normal));
}

// The surface's normal at a seen pixel (from the neighbouring depths, toward the snapshot camera) and its receiver class (the material
// snapshot's roughness).
float3 MatterSurfaceNormal(MatterDepthSample sample, out uint receiver)
{
    Texture2D<float> snapshot = ResourceDescriptorHeap[matterDepthSnapshot];
    bool validX;
    bool validY;
    const float3 alongX = MatterSnapshotPoint(snapshot, sample.pixel + int2(1, 0), validX) - sample.surface;
    const float3 alongY = MatterSnapshotPoint(snapshot, sample.pixel + int2(0, 1), validY) - sample.surface;
    float3 normal = normalize(cross(alongX, alongY));

    if(!validX || !validY || any(!isfinite(normal)))
    {
        normal = normalize(matterSnapshotCamera - sample.surface);
    }

    if(dot(normal, matterSnapshotCamera - sample.surface) < 0.0f)
    {
        normal = -normal;
    }

    receiver = 1u;

    if(matterMaterialSnapshot != 0xFFFFFFFFu)
    {
        Texture2D<float4> material = ResourceDescriptorHeap[matterMaterialSnapshot];
        const float4 value = material.Load(int3(clamp(sample.pixel, int2(0, 0), int2(matterSnapshotSize) - 1), 0));
        receiver = MatterReceiverClass(value.a, any(value != 0.0f));
    }

    return normal;
}

// The particle's importance (§5): substance weight x size x age term x distance falloff x the volume's bias (a cluster counts for the
// particles it stands for).
float MatterImportance(MatterParticle particle, MatterSubstance substance, MatterVolume volume)
{
    const float size = saturate(particle.radius / 0.002f) * 0.75f + 0.25f;
    const float age = 1.0f - 0.5f * saturate(particle.age / max(substance.lifetime, 1.0e-3f));
    const float distance = 1.0f / (1.0f + length(particle.position) / 20.0f);
    // MP3 (design 5.4): off screen counts a quarter; glowing (hot) particles twice.
    const float4 clip = mul(matterViewProjection, float4(particle.position, 1.0f));
    const bool onScreen = clip.w > 0.0f && all(abs(clip.xy) <= clip.w * 1.1f);
    const float screen = onScreen ? 1.0f : 0.25f;
    const float bright = particle.temperature > 800.0f ? 2.0f : 1.0f;
    return max(substance.importanceWeight, 1.0e-3f) * size * age * distance * screen * bright * volume.importanceScale *
        sqrt(float(MatterVisualMultiplicity(particle, substance.features)));
}

void MatterAppendLive(MatterVolume volume, uint index, float importance)
{
    RWByteAddressBuffer state = ResourceDescriptorHeap[matterVolumeState];
    RWByteAddressBuffer next = ResourceDescriptorHeap[MatterNextList(volume)];
    uint position;
    state.InterlockedAdd(MatterStateAddress(volume.slot, volume.parity ^ 1u), 1u, position);
    next.Store((volume.base + position) * 4u, index);
    RWByteAddressBuffer histogram = ResourceDescriptorHeap[matterHistogram];
    histogram.InterlockedAdd((volume.slot * MATTER_HISTOGRAM_BINS + MatterImportanceBin(importance)) * 4u, 1u);
}

// A shattered drop's splash request (CSMatterSplash spawns its sub-particles after the emit). False over the frame's budget.
bool MatterRequestSplash(uint volumeIndex, MatterParticle particle, float3 normal)
{
    RWByteAddressBuffer arguments = ResourceDescriptorHeap[matterArguments];
    uint request;
    arguments.InterlockedAdd(MATTER_COUNTERS_OFFSET + MATTER_COUNTER_SPLASHES * 4u, 1u, request);

    if(request >= MATTER_SPLASH_REQUESTS || matterSplashRequests == 0xFFFFFFFFu)
    {
        return false;
    }

    RWByteAddressBuffer requests = ResourceDescriptorHeap[matterSplashRequests];
    const uint address = request * MATTER_SPLASH_REQUEST_BYTES;
    const uint packed = (volumeIndex & 0xFFu) | ((matterSubstances[particle.substance].productRow & 0xFFu) << 8u) |
        (particle.emitterSlot << 16u);
    requests.Store4(address, uint4(asuint(particle.position + normal * particle.radius), packed));
    requests.Store4(address + 16u, uint4(asuint(particle.velocity), asuint(particle.radius)));
    requests.Store4(address + 32u, uint4(asuint(normal), asuint(particle.temperature)));
    return true;
}

// A hero particle's ray request (CSMatterRayCollide traces start -> its position after the update). False over the budget.
bool MatterRequestRay(uint index, float3 start)
{
    if(matterRayRequests == 0xFFFFFFFFu)
    {
        return false;
    }

    RWByteAddressBuffer arguments = ResourceDescriptorHeap[matterArguments];
    uint request;
    arguments.InterlockedAdd(MATTER_COUNTERS_OFFSET + MATTER_COUNTER_RAYS * 4u, 1u, request);

    if(request >= MATTER_RAY_BUDGET)
    {
        return false;
    }

    RWByteAddressBuffer requests = ResourceDescriptorHeap[matterRayRequests];
    requests.Store4(request * MATTER_RAY_REQUEST_BYTES, uint4(index, asuint(start)));
    return true;
}

// Hero particles (§7): sparks, embers, big grit, and rain near the camera trace rays where the depth buffer cannot see them.
bool MatterIsHero(MatterParticle particle, MatterSubstance substance)
{
    return (matterTestFlags & 1u) != 0u || (substance.features & (MATTER_FEATURE_COMBUSTION | MATTER_FEATURE_LIGHT)) != 0u ||
        particle.radius >= 1.0e-3f ||
        (substance.liquid != 0u && particle.radius >= MATTER_SHATTER_RADIUS && length(particle.position) < MATTER_HERO_RAIN_DISTANCE);
}

// A particle changes substance (frozen, melted, burned to its product): same mass, the new substance's density sets the radius.
void MatterBecome(inout MatterParticle particle, uint row)
{
    particle.substance = row;
    particle.radius = MatterRadiusOf(particle.mass / float(particle.multiplicity), matterSubstances[row].density);
    particle.aux = 0.0f;
}

// CSMatterUpdate: every particle live before the update (indirect; the thread's volume from the prefix).
[numthreads(MATTER_THREADS, 1, 1)]
void CSMatterUpdate(uint3 id : SV_DispatchThreadID)
{
    RWByteAddressBuffer offsets = ResourceDescriptorHeap[matterOffsets];
    const uint total = offsets.Load(matterVolumeCount * 4u);

    if(id.x >= total)
    {
        return;
    }

    const uint volumeIndex = MatterFindVolume(id.x, 0u, matterVolumeCount);
    const MatterVolume volume = matterVolumes[volumeIndex];
    const uint local = id.x - offsets.Load(volumeIndex * 4u);
    RWByteAddressBuffer current = ResourceDescriptorHeap[MatterCurrentList(volume)];
    const uint index = current.Load((volume.base + local) * 4u);
    RWByteAddressBuffer state = ResourceDescriptorHeap[matterVolumeState];
    RWByteAddressBuffer emitterCounts = ResourceDescriptorHeap[matterEmitterCounts];

    // A frame the volume does not simulate (its tier): its particles only follow the camera and stay listed.
    if((volume.flags & MATTER_VOLUME_STEP) == 0u)
    {
        RWByteAddressBuffer a = ResourceDescriptorHeap[matterParticleA];
        RWByteAddressBuffer b = ResourceDescriptorHeap[matterParticleB];
        RWByteAddressBuffer c = ResourceDescriptorHeap[matterParticleC];
        MatterStorePosition(index, asfloat(a.Load3(index * 16u)) + volume.cameraDelta);
        const uint flags = c.Load(index * 16u);
        emitterCounts.InterlockedAdd((flags & 0xFFFFu) * 4u, 1u);

        if(((flags >> 16u) & MATTER_FLAG_RESTING) != 0u)
        {
            state.InterlockedAdd(MatterStateAddress(volume.slot, MATTER_STATE_RESTING), 1u);
        }

        MatterAppendLive(volume, index, f16tof32(b.Load(index * 16u + 4u) >> 16u));
        return;
    }

    MatterParticle particle = MatterLoad(index);
    MatterSubstance substance = matterSubstances[particle.substance];
    const float seconds = volume.deltaSeconds;
    const uint tier = volume.tier;

    particle.position += volume.cameraDelta;
    particle.age += seconds;
    particle.flags &= ~MATTER_FLAG_COLLIDED;

    // MP6 feedback 2: a resting liquid drop ends MATTER_RESTING_LIQUID_SECONDS after it came to rest (settling into the surface's
    // wetness below), not at the end of the substance's lifetime.
    if(substance.liquid != 0u && (particle.flags & MATTER_FLAG_RESTING) != 0u)
    {
        particle.age = max(particle.age, substance.lifetime - MATTER_RESTING_LIQUID_SECONDS);
    }
    bool alive = particle.age <= substance.lifetime && all(isfinite(particle.position)) && all(isfinite(particle.velocity)) &&
        particle.radius > 0.0f;

    // MP3a glint motes: their own 1-3 s lifetime; a negative age is CSMatterLight's verdict that the mote spawned unlit.
    if(substance.glint != 0u && (particle.age < 0.0f || particle.age > MatterGlintLifetime(particle.seed, substance.lifetime)))
    {
        alive = false;
    }
    bool evicted = false;
    // MP3: folds into AIR mist (design 8.1: the Fold edge, eviction in a Fold-edge volume, the fold distance, parcels) and two-way
    // coupling (design 6.7: the drag reaction's momentum and the heat the particle gives the air this frame).
    const uint edge = volume.flags & MATTER_VOLUME_EDGE_MASK;
    const MatterEmitterParams params = MatterEmitterParamsOf(particle.emitterSlot);
    bool fold = false;
    float3 impulse = float3(0.0f, 0.0f, 0.0f);
    float heat = 0.0f;
    bool coupling = false;

    // MP6 (design 12.2): a retiring volume's particles all end (its level unloaded): a Fold volume folds them into AIR's mist.
    if((volume.flags & MATTER_VOLUME_RETIRE) != 0u)
    {
        alive = false;
        fold = edge == MATTER_EDGE_FOLD;
    }

    // Eviction: the threshold bin (CSMatterArgs) and below go, the threshold bin's share at random.
    const uint evictBin = state.Load(MatterStateAddress(volume.slot, MATTER_STATE_EVICT_BIN));

    if(alive && evictBin != 0xFFFFFFFFu)
    {
        const uint bin = MatterImportanceBin(particle.importance);
        const float fraction = asfloat(state.Load(MatterStateAddress(volume.slot, MATTER_STATE_EVICT_FRACTION)));

        if(bin < evictBin || (bin == evictBin && MatterUniform(index ^ (matterFrameSeed * 2654435761u)) < fraction))
        {
            alive = false;
            evicted = true;
            fold = edge == MATTER_EDGE_FOLD;
        }
    }

    // MP6 feedback 3: an Evict oldest at cap emitter whose cap refused spawns last frame makes room for as many spawns as it tried
    // then: that many of its particles end, the oldest (past the age that share of them is older than, their ages taken as spread evenly up to its oldest; at random on the
    // first such frame, before its oldest is known). Its splash pieces are not its own.
    if(alive && (params.flags & MATTER_EMITTER_EVICT_OLDEST) != 0u && (particle.flags & MATTER_FLAG_SPLASH) == 0u)
    {
        const uint slot = particle.emitterSlot;
        emitterCounts.InterlockedMax(MatterEmitterWordAddress(MATTER_EMITTER_OLDEST, slot), asuint(max(particle.age, 0.0f)));
        const uint refused = emitterCounts.Load(MatterEmitterWordAddress(MATTER_EMITTER_LAST_REFUSED, slot));

        if(refused > 0u)
        {
            // Last frame's count includes the refused tries (the emit counts before it checks the cap).
            const uint lastLive = emitterCounts.Load(MatterEmitterWordAddress(MATTER_EMITTER_LAST_LIVE, slot));
            const uint tried = emitterCounts.Load(MatterEmitterWordAddress(MATTER_EMITTER_LAST_TRIED, slot));
            const float share = saturate(float(tried) / float(max(lastLive - min(refused, lastLive), 1u)));
            const float oldest = asfloat(emitterCounts.Load(MatterEmitterWordAddress(MATTER_EMITTER_LAST_OLDEST, slot)));
            const bool oldEnough = oldest > 0.0f ? particle.age >= oldest * (1.0f - share) :
                MatterUniform(index ^ (matterFrameSeed * 0x9E3779B9u)) < share;

            if(oldEnough)
            {
                alive = false;
                evicted = true;
                fold = edge == MATTER_EDGE_FOLD;
            }
        }
    }

    if(alive && seconds > 0.0f)
    {
        const float3 world = particle.position + matterCameraPosition;
        const bool coupled = (volume.flags & MATTER_VOLUME_AIR_COUPLING) != 0u && tier != MATTER_TIER_COAST;
        float deltaTemperature;
        bool inAir;
        float shear;
        float3 air = MatterAirAt(world, volume.ambientWind, coupled, deltaTemperature, inAir, shear);
        particle.flags = inAir ? (particle.flags | MATTER_FLAG_IN_AIR) : (particle.flags & ~MATTER_FLAG_IN_AIR);
        coupling = (particle.flags & MATTER_FLAG_TWO_WAY) != 0u && inAir && coupled && matterAirSources != 0xFFFFFFFFu;
        const float airTemperature = matterAmbientTemperature + deltaTemperature;
        const float airDensity = MatterAirDensity(airTemperature);
        const float density = max(substance.density, 0.1f);
        const float3 gravity = float3(0.0f, matterGravity, 0.0f);

        // Sub-grid turbulence (not off screen): divergence-free, as strong as the resolved shear and the gusts make it.
        if(tier != MATTER_TIER_COAST)
        {
            const float strength = MatterTurbulenceStrength(shear, volume.gustStrength, length(volume.ambientWind));

            if(strength > 0.0f)
            {
                const float scale = matterAir.valid != 0u && coupled ? matterAir.inverseCellSize : 1.0f;
                air += strength * MatterCurlField(world * scale, volume.time);
            }
        }

        // MP3a glint motes: carried by the air, nothing else (no gravity, collisions, heat or phase changes).
        if(substance.glint != 0u)
        {
            particle.velocity = air;
            particle.position += air * seconds;
        }
        else
        {
            // A resting particle wakes when its surface is gone, or (Lift) when the air at it passes its lift threshold (checked every
            // 4th frame, staggered).
            if((particle.flags & MATTER_FLAG_RESTING) != 0u)
            {
                bool wake = false;

                if(tier != MATTER_TIER_COAST)
                {
                    // MP6 feedback 2: the surface is gone when the depth under it lies MATTER_WAKE_DROP below its resting plane (along
                    // the normal it came to rest on). Measured along the view ray instead, a grazing floor's pixel footprint (and the
                    // upscaler's jitter) woke resting particles that had not moved, and each fall and landing moved them.
                    const MatterDepthSample sample = MatterSampleDepth(particle.position, MATTER_COLLISION_THICKNESS);
                    const float3 restNormal = MatterUnpackNormal(particle.slideNormal);
                    wake = sample.state == MATTER_DEPTH_SEEN && !sample.inside &&
                        dot(particle.position - sample.surface, restNormal) > particle.radius + MATTER_WAKE_DROP;
                }

                if(!wake && (substance.features & MATTER_FEATURE_LIFT) != 0u && ((index + matterFrameSeed) & 3u) == 0u)
                {
                    wake = length(air) > substance.liftThreshold;
                }

                if(wake)
                {
                    particle.flags &= ~MATTER_FLAG_RESTING;
                }
            }

            if((particle.flags & MATTER_FLAG_SLIDING) != 0u)
            {
                // Sliding (droplets on steep surfaces): gravity along the surface against a film drag; it leaves the surface at an edge
                // (the depth shows nothing under it) or where the surface turns past horizontal (a drip).
                const float3 normal = MatterUnpackNormal(particle.slideNormal);
                const float3 along = gravity - dot(gravity, normal) * normal;
                const float film = 0.03f * (1.0f - 0.5f * saturate(substance.friction));
                particle.velocity -= dot(particle.velocity, normal) * normal;
                particle.position += MatterDragStep(particle.velocity, float3(0.0f, 0.0f, 0.0f), along, film, seconds);

                // MP4 (MD16): a sliding drop leaves MATTER_TRAIL_RATE of its mass a second as a trail on a paint canvas.
                if(MatterSurfacesLive() && substance.depositChannel != 0u)
                {
                    const float trail = particle.mass * (1.0f - exp(-MATTER_TRAIL_RATE * seconds));
                    MatterCanvasDab(particle.position - normal * particle.radius + matterCameraPosition, normal, particle.radius * 1.5f,
                        substance, trail, index ^ matterFrameSeed);
                    particle.mass -= trail;
                    particle.radius = MatterRadiusOf(particle.mass / float(particle.multiplicity), max(substance.density, 0.1f));
                }

                if(tier != MATTER_TIER_COAST)
                {
                    const MatterDepthSample sample = MatterSampleDepth(particle.position - normal * 0.02f, MATTER_COLLISION_THICKNESS);

                    if(sample.state == MATTER_DEPTH_SEEN)
                    {
                        uint receiver;
                        const float3 surfaceNormal = sample.inside ? MatterSurfaceNormal(sample, receiver) : normal;

                        if(!sample.inside || surfaceNormal.y < -0.2f)
                        {
                            particle.flags &= ~MATTER_FLAG_SLIDING;
                        }
                        else
                        {
                            particle.slideNormal = MatterPackNormal(surfaceNormal);
                            particle.position = MatterPlaceOnSurface(particle.position, sample.surface, surfaceNormal,
                                particle.radius * 1.01f);
                        }
                    }
                }
            }
            else if((particle.flags & MATTER_FLAG_RESTING) == 0u)
            {
                // Free flight: gravity less the buoyancy of the displaced air, drag toward the air, in substeps that never move more than
                // half the collision thickness.
                // MP3 (steam): a parcel is a pocket of mist-laden gas, not one droplet: no net weight (AIR's heat buoyancy lifts it), and the
                // drag of a much larger body (MATTER_PARCEL_DRAG_RADIUS), so a jet carries over a metre or two.
                const bool parcelBody = (particle.flags & MATTER_FLAG_PARCEL) != 0u;
                const float dragRadius = parcelBody ? max(particle.radius, MATTER_PARCEL_DRAG_RADIUS) : particle.radius;
                const float3 acceleration = parcelBody ? float3(0.0f, 0.0f, 0.0f) : gravity * (1.0f - airDensity / density);
                const float dragScale = MatterDragScale(substance, dragRadius);
                const uint substeps = MatterSubstepCount(max(length(particle.velocity), length(air)), seconds);
                const float step = seconds / float(substeps);
                const float3 start = particle.position;
                // Hero particles the depth cannot see trace a ray (on the frame list, after the update) instead of the AIR mask.
                bool rayed = false;
                // MP6 (the Matter Collision draw mode): this step's method for surfaces the depth buffer does not show.
                particle.flags &= ~(MATTER_FLAG_COLLIDE_AIR | MATTER_FLAG_COLLIDE_RAY);

                if(tier == MATTER_TIER_FULL && MatterIsHero(particle, substance))
                {
                    const MatterDepthSample sample = MatterSampleDepth(particle.position, MATTER_COLLISION_THICKNESS);
                    particle.flags |= MATTER_FLAG_HERO;

                    if(sample.state != MATTER_DEPTH_SEEN)
                    {
                        rayed = MatterRequestRay(index, start);

                        if(rayed)
                        {
                            state.InterlockedAdd(MatterStateAddress(volume.slot, MATTER_STATE_RAYS), 1u);
                            particle.flags |= MATTER_FLAG_COLLIDE_RAY;
                        }
                    }
                }

                // MP6: a weather drop or flake falls at its measured terminal speed (Gunn-Kinzer, Locatelli-Hobbs: the spawn's), which
                // a sphere's drag does not give a snowflake: its relaxation time is that speed over gravity. Flakes are the Flake shape;
                // their wetness comes from their temperature (MatterReference::SnowWetness).
                const bool weatherFall = (substance.features & MATTER_FEATURE_WEATHER) != 0u;
                const float weatherRelaxation = weatherFall ? MatterPrecipitationSpeed(substance.shape == 1u ? MATTER_PRECIPITATION_SNOW :
                    MATTER_PRECIPITATION_RAIN, 2.0f * particle.radius, saturate((particle.temperature - 270.15f) / 4.0f)) /
                    max(length(acceleration), 1.0e-3f) : 0.0f;

                for(uint substep = 0u; substep < substeps && alive; ++substep)
                {
                    const float3 from = particle.position;
                    const float relaxation = weatherFall ? max(weatherRelaxation, 1.0e-4f) : MatterDragRelaxationTime(dragRadius, density,
                        dragScale, airDensity, length(particle.velocity - air));
                    const float3 before = particle.velocity;
                    particle.position += MatterDragStep(particle.velocity, air, acceleration, relaxation, step);
                    // MP3: the drag's share of the velocity change, pushed back on the air (equal and opposite).
                    impulse -= particle.mass * (particle.velocity - before - acceleration * step);
                    bool hit = false;
                    float3 normal = float3(0.0f, 1.0f, 0.0f);
                    uint receiver = 1u;
                    uint seen = MATTER_DEPTH_OFF_SCREEN;

                    if(tier != MATTER_TIER_COAST)
                    {
                        const float thickness = max(MATTER_COLLISION_THICKNESS, 2.0f * length(particle.position - from) + particle.radius);
                        const MatterDepthSample sample = MatterSampleDepth(particle.position, thickness);
                        seen = sample.state;

                        if(sample.state == MATTER_DEPTH_SEEN && sample.inside)
                        {
                            normal = MatterSurfaceNormal(sample, receiver);
                            particle.position = MatterPlaceOnSurface(particle.position, sample.surface, normal, particle.radius * 1.01f);
                            hit = true;
                        }
                    }

                    // Off screen or hidden: AIR's sub-cell solids (Full tier, unless a ray checks this particle).
                    if(!hit && !rayed && tier == MATTER_TIER_FULL && seen != MATTER_DEPTH_SEEN)
                    {
                        hit = MatterCollideAir(particle, from, normal);
                        particle.flags |= MATTER_FLAG_COLLIDE_AIR;
                    }

                    if(hit)
                    {
                        state.InterlockedAdd(MatterStateAddress(volume.slot, MATTER_STATE_COLLIDED), 1u);
                        const float impactSpeed = -dot(particle.velocity, normal);
                        const float3 surfacePoint = particle.position - normal * particle.radius + matterCameraPosition;
                        // MP5 (MD12): the impact's sound goes into its audio cell (drips and splash pieces included).
                        MatterAudioImpact(surfacePoint, particle.substance, substance, particle.temperature, receiver, impactSpeed,
                            particle.mass, particle.multiplicity, index ^ (matterFrameSeed * 0x165667B1u), false);

                        if(MatterRespond(particle, substance, normal, receiver) == MATTER_RESPONSE_SHATTERED)
                        {
                            // MP4: the splash pieces carry SPLASH_PIECES x 0.4^3 of the drop's mass; the rest wets the surface.
                            const bool splashed = MatterRequestSplash(volumeIndex, particle, normal);
                            MatterDeposit(surfacePoint, substance, particle.mass * (splashed ? 1.0f - float(MATTER_SPLASH_PIECES) * 0.064f : 1.0f),
                                index ^ matterFrameSeed);
                            state.InterlockedAdd(MatterStateAddress(volume.slot, MATTER_STATE_SPLASHES), 1u);
                            alive = false;
                        }

                        // MP4: a fast impact, or coming to rest, leaves the substance's mark.
                        if(impactSpeed > MATTER_MARK_IMPACT_SPEED || (particle.flags & MATTER_FLAG_RESTING) != 0u)
                        {
                            MatterMark(surfacePoint, normal, substance, particle.emitterSlot, index ^ (matterFrameSeed * 0x9E3779B9u));
                        }

                        if((particle.flags & (MATTER_FLAG_RESTING | MATTER_FLAG_SLIDING)) != 0u)
                        {
                            break;
                        }
                    }
                }
            }

            // Microphysics (not off screen).
            if(alive && tier != MATTER_TIER_COAST)
            {
                const float reynolds = MatterReynolds(particle.radius, airDensity, length(particle.velocity - air));
                const float realMass = particle.mass / float(particle.multiplicity);

                // MP3 (steam): a parcel is mist on its way to fold, not one droplet: it does not evaporate.
                if(substance.liquid != 0u && (substance.features & MATTER_FEATURE_PHASE_CHANGE) != 0u &&
                    (particle.flags & MATTER_FLAG_PARCEL) == 0u)
                {
                    // Evaporation or growth toward the saturation of the air at its local temperature; the lost mass is counted and
                    // dropped. AIR humidity H2: inside AIR's window, the air's own humidity sets the saturation and the lost mass becomes
                    // its vapour.
                    const float3 evaporationWorld = particle.position + matterCameraPosition;
                    const bool humidAir = MatterWaterInAir(substance) &&
                        AirContains(matterAir, int3(floor(evaporationWorld * matterAir.inverseCellSize)));
                    const float saturation = humidAir ? max(matterAmbientVapor + MatterHumidityAt(evaporationWorld).x, 0.0f) /
                        AirSaturationVaporDensity(airTemperature) : MatterSaturation(matterHumidity, matterAmbientTemperature, airTemperature);
                    const float radius = MatterEvaporate(particle.radius, saturation, airTemperature, reynolds, seconds);
                    const float mass = radius > 0.0f ? realMass * pow(radius / particle.radius, 3.0f) : 0.0f;
                    const float lost = (realMass - mass) * float(particle.multiplicity);

                    if(lost > 0.0f)
                    {
                        state.InterlockedAdd(MatterStateAddress(volume.slot, MATTER_STATE_EVAPORATED), uint(min(lost * 1.0e12f, 1.0e9f)));
                    }

                    if(humidAir && lost != 0.0f && matterAirSources != 0xFFFFFFFFu)
                    {
                        RWByteAddressBuffer sources = ResourceDescriptorHeap[matterAirSources];
                        MatterSourceAddWater(sources, MatterSourceKeyAt(evaporationWorld), lost * 1.0e3f, 0.0f);
                    }

                    if(radius <= 0.0f)
                    {
                        alive = false;
                    }
                    else
                    {
                        particle.radius = radius;
                        particle.mass = mass * float(particle.multiplicity);

                        // Freezing after the supercooling delay (its own temperature when Thermal, else the air's).
                        const float temperature = (substance.features & MATTER_FEATURE_THERMAL) != 0u ? particle.temperature : airTemperature;

                        if(substance.frozenRow != MATTER_NO_ROW && temperature < substance.meltingPoint)
                        {
                            particle.aux += seconds / MatterFreezeDelay(temperature, substance.meltingPoint);

                            if(particle.aux >= 1.0f)
                            {
                                MatterBecome(particle, substance.frozenRow);
                                state.InterlockedAdd(MatterStateAddress(volume.slot, MATTER_STATE_PHASE_CHANGES), 1u);
                            }
                        }
                        else
                        {
                            particle.aux = 0.0f;
                        }
                    }
                }
                else if(substance.meltedRow != MATTER_NO_ROW && (substance.features & MATTER_FEATURE_PHASE_CHANGE) != 0u &&
                    airTemperature > substance.meltingPoint && substance.latentHeatFusion > 0.0f)
                {
                    // Melting by the air's heat: the melted share grows with the convective heat over the latent heat.
                    const float area = 4.0f * MATTER_PI * particle.radius * particle.radius;
                    particle.aux += MatterHeatTransferCoefficient(particle.radius, reynolds) * area * (airTemperature - substance.meltingPoint) *
                        seconds / (substance.latentHeatFusion * max(realMass, 1.0e-30f));

                    if(particle.aux >= 1.0f)
                    {
                        MatterBecome(particle, substance.meltedRow);
                        state.InterlockedAdd(MatterStateAddress(volume.slot, MATTER_STATE_PHASE_CHANGES), 1u);
                    }
                }

                if(alive && (substance.features & (MATTER_FEATURE_THERMAL | MATTER_FEATURE_COMBUSTION)) != 0u)
                {
                    const bool combustion = (substance.features & MATTER_FEATURE_COMBUSTION) != 0u;
                    float mass = particle.mass / float(particle.multiplicity);
                    float radius = particle.radius;
                    float fraction = combustion ? particle.aux : 0.0f;
                    const float startTemperature = particle.temperature;
                    const bool burning = MatterThermalStep(particle.temperature, mass, radius, fraction, substance, airTemperature, reynolds,
                        seconds);
                    // MP3: the heat the particle gave the air (cooling; negative when it warms).
                    heat += mass * float(particle.multiplicity) * substance.specificHeat * (startTemperature - particle.temperature);

                    if(combustion)
                    {
                        particle.mass = mass * float(particle.multiplicity);
                        particle.radius = radius;
                        particle.aux = fraction;

                        // Embers turn into their product (ash) once burned through or no longer burning; sparks (no product) burn out.
                        if(!burning || fraction >= MATTER_BURNED_OUT)
                        {
                            state.InterlockedAdd(MatterStateAddress(volume.slot, MATTER_STATE_BURNED), 1u);

                            if(substance.productRow != MATTER_NO_ROW)
                            {
                                MatterBecome(particle, substance.productRow);
                            }
                            else
                            {
                                alive = false;
                            }
                        }
                    }
                }
            }
        }

        // MP3 (steam): a parcel folds once it has slowed to its emitter's fold speed against the air, or at the latest age.
        if(alive && (particle.flags & MATTER_FLAG_PARCEL) != 0u &&
            (length(particle.velocity - air) < params.parcelFoldSpeed || particle.age > MATTER_PARCEL_MAXIMUM_AGE))
        {
            alive = false;
            fold = true;
        }

        // MP3 (design 8.1): past the emitter's fold distance, a substance that can become mist does.
        if(alive && params.foldDistance > 0.0f && length(particle.position) > params.foldDistance &&
            matterSubstances[particle.substance].foldDensityPerKg > 0.0f)
        {
            alive = false;
            fold = true;
        }

        // MP6 (design §11): a weather drop ends where it comes to rest (or slides, beyond WeatherSlideRange of the camera), wetting the
        // surface; under cover (its column's roof above it: an overhang leaves a dry band, a drop never falls indoors); and at the
        // volume's floor and roof (it wraps only across x and z).
        if(alive && (substance.features & MATTER_FEATURE_WEATHER) != 0u)
        {
            const bool sliding = (particle.flags & MATTER_FLAG_SLIDING) != 0u;

            if((particle.flags & MATTER_FLAG_RESTING) != 0u || (sliding && length(particle.position) > MATTER_WEATHER_SLIDE_RANGE))
            {
                if(sliding)
                {
                    // The resting deposit below takes its surface from the slide normal.
                    particle.flags = (particle.flags | MATTER_FLAG_RESTING) & ~MATTER_FLAG_SLIDING;
                }

                alive = false;
            }
            else if((particle.flags & (MATTER_FLAG_RESTING | MATTER_FLAG_SLIDING)) == 0u &&
                particle.position.y + matterCameraPosition.y < MatterWeatherCoverHeight(particle.position + matterCameraPosition) -
                MATTER_WEATHER_COVER_MARGIN)
            {
                alive = false;
            }
            else if(abs(MatterToLocal(volume, particle.position).y) > 0.5f)
            {
                alive = false;
            }
        }

        // The volume's edges.
        if(alive)
        {
            float3 localPosition = MatterToLocal(volume, particle.position);
            float3 normals[3];

            for(uint axis = 0u; axis < 3u; ++axis)
            {
                normals[axis] = normalize(volume.worldToLocal[axis].xyz);
            }

            if(any(abs(localPosition) > 0.5f))
            {
                alive = MatterApplyEdge(edge, localPosition, particle.velocity, normals, substance.restitution);
                fold = !alive && edge == MATTER_EDGE_FOLD;

                if(alive)
                {
                    particle.position = MatterToWorld(volume, localPosition);
                }
            }
        }
    }

    // MP3 (design 6.7): a two-way particle's push and heat into its AIR cell (AIR's next step applies them).
    if(coupling && (any(impulse != 0.0f) || heat != 0.0f))
    {
        RWByteAddressBuffer sources = ResourceDescriptorHeap[matterAirSources];
        MatterSourceAddCoupling(sources, MatterSourceKeyAt(particle.position + matterCameraPosition),
            impulse, heat);
        state.InterlockedAdd(MatterStateAddress(volume.slot, MATTER_STATE_COUPLED), 1u);
    }

    if(!alive)
    {
        // A fold keeps the mass as mist (a substance without a fold density just dies).
        const bool folded = fold && MatterFold(particle, matterSubstances[particle.substance]);

        // MP4 (design §9): a particle that ends while resting settles into the surface beneath it: its mass becomes the deposit.
        if(!folded && (particle.flags & MATTER_FLAG_RESTING) != 0u)
        {
            const float3 normal = MatterUnpackNormal(particle.slideNormal);
            MatterDeposit(particle.position - normal * particle.radius + matterCameraPosition, matterSubstances[particle.substance],
                particle.mass, index ^ matterFrameSeed);
        }
        RWByteAddressBuffer freeStack = ResourceDescriptorHeap[matterFreeStack];
        uint top;
        state.InterlockedAdd(MatterStateAddress(volume.slot, MATTER_STATE_FREE_TOP), 1u, top);
        freeStack.Store((volume.base + top) * 4u, index);
        state.InterlockedAdd(MatterStateAddress(volume.slot, folded ? MATTER_STATE_FOLDED : evicted ? MATTER_STATE_EVICTED : MATTER_STATE_KILLED),
            1u);
        return;
    }

    if((particle.flags & MATTER_FLAG_RESTING) != 0u)
    {
        state.InterlockedAdd(MatterStateAddress(volume.slot, MATTER_STATE_RESTING), 1u);
    }

    substance = matterSubstances[particle.substance];
    particle.importance = MatterImportance(particle, substance, volume);
    MatterStore(index, particle);

    // MP6 feedback 2: splash pieces are not counted toward their parent emitter's capacity.
    if((particle.flags & MATTER_FLAG_SPLASH) == 0u)
    {
        emitterCounts.InterlockedAdd(particle.emitterSlot * 4u, 1u);
    }

    MatterAppendLive(volume, index, particle.importance);
}

// CSMatterCounters (one thread, after the update): the hero rays' dispatch (CSMatterRayCollide, frame list) and the splashes'
// (CSMatterSplash, after the emit).
[numthreads(1, 1, 1)]
void CSMatterCounters(uint3 id : SV_DispatchThreadID)
{
    RWByteAddressBuffer arguments = ResourceDescriptorHeap[matterArguments];
    const uint2 counters = arguments.Load2(MATTER_COUNTERS_OFFSET);
    const uint rays = min(counters.x, MATTER_RAY_BUDGET);
    const uint splashes = min(counters.y, MATTER_SPLASH_REQUESTS) * MATTER_SPLASH_PIECES;
    arguments.Store3(MATTER_RAY_ARGUMENTS, uint3((rays + MATTER_THREADS - 1u) / MATTER_THREADS, 1u, 1u));
    arguments.Store3(MATTER_SPLASH_ARGUMENTS, uint3((splashes + MATTER_THREADS - 1u) / MATTER_THREADS, 1u, 1u));
    RWByteAddressBuffer state = ResourceDescriptorHeap[matterVolumeState];
    state.Store(MatterGlobalAddress(MATTER_GLOBAL_RAYS), rays);
    state.Store(MatterGlobalAddress(MATTER_GLOBAL_SPLASHES), min(counters.y, MATTER_SPLASH_REQUESTS));
}

// A free index of a volume's range (the stack only shrinks during the emit and splash, so a failed pop is undone without races).
bool MatterPopFree(MatterVolume volume, out uint index)
{
    RWByteAddressBuffer state = ResourceDescriptorHeap[matterVolumeState];
    uint previousTop;
    state.InterlockedAdd(MatterStateAddress(volume.slot, MATTER_STATE_FREE_TOP), 0xFFFFFFFFu, previousTop);
    const int top = int(previousTop);
    index = 0u;

    if(top <= 0)
    {
        state.InterlockedAdd(MatterStateAddress(volume.slot, MATTER_STATE_FREE_TOP), 1u);
        state.InterlockedAdd(MatterStateAddress(volume.slot, MATTER_STATE_DROPPED), 1u);
        return false;
    }

    RWByteAddressBuffer freeStack = ResourceDescriptorHeap[matterFreeStack];
    index = freeStack.Load((volume.base + uint(top) - 1u) * 4u);
    return true;
}

// CSMatterEmit: one thread per new particle this frame (a direct dispatch: the CPU knows the count).
[numthreads(MATTER_THREADS, 1, 1)]
void CSMatterEmit(uint3 id : SV_DispatchThreadID)
{
    if(id.x >= matterSpawnThreads)
    {
        return;
    }

    // The thread's emitter: the last spawn entry starting at or before it.
    uint low = 0u;
    uint high = matterSpawnEntries;

    while(high - low > 1u)
    {
        const uint middle = (low + high) / 2u;

        if(matterSpawns[middle].firstThread <= id.x)
        {
            low = middle;
        }
        else
        {
            high = middle;
        }
    }

    const MatterSpawn spawn = matterSpawns[low];
    const uint k = id.x - spawn.firstThread;

    if(k >= spawn.count)
    {
        return;
    }

    const MatterVolume volume = matterVolumes[spawn.volume];
    RWByteAddressBuffer state = ResourceDescriptorHeap[matterVolumeState];
    const uint seed = MatterHash(spawn.seed ^ MatterHash(k + 0x9E3779B9u));
    const float u0 = MatterUniform(seed);
    const float u1 = MatterUniform(seed ^ 0x68E31DA4u);
    const float u2 = MatterUniform(seed ^ 0xB5297A4Du);
    const float u3 = MatterUniform(seed ^ 0x1B56C4E9u);
    const float u4 = MatterUniform(seed ^ 0x7F4A7C15u);
    const float u5 = MatterUniform(seed ^ 0x2545F491u);
    const float u6 = MatterUniform(seed ^ 0x9E3779B1u);
    const float u7 = MatterUniform(seed ^ 0x85EBCA77u);

    // MP6 (design 12.2, Save State): a saved particle comes back as it was saved (MatterSpawnFlags::Restore lists its fields).
    if((spawn.spawnFlags & MATTER_SPAWN_RESTORE) != 0u)
    {
        uint restoredIndex;

        if(!MatterPopFree(volume, restoredIndex))
        {
            return;
        }

        RWByteAddressBuffer restoreCounts = ResourceDescriptorHeap[matterEmitterCounts];
        restoreCounts.InterlockedAdd(spawn.emitterSlot * 4u, 1u);
        MatterParticle restored;
        restored.position = spawn.origin.xyz;
        restored.substance = spawn.substance;
        restored.phase = 0u;
        restored.volumeSlot = volume.slot;
        restored.velocity = spawn.direction.xyz;
        restored.radius = spawn.radiusMinimum;
        restored.multiplicity = max(spawn.multiplicity, 1u);
        restored.mass = spawn.unfoldThreshold;
        restored.temperature = spawn.temperatureMinimum;
        restored.aux = spawn.radiusMaximum;
        restored.slideNormal = asuint(spawn.speedMaximum) & 0xFFFFu;
        restored.emitterSlot = spawn.emitterSlot;
        restored.flags = spawn.shape & 0xFFFFu;
        restored.seed = spawn.seed & 0xFFFFu;
        restored.age = spawn.candidateWeight;
        restored.importance = MatterImportance(restored, matterSubstances[restored.substance], volume);
        MatterStore(restoredIndex, restored);
        MatterAppendLive(volume, restoredIndex, restored.importance);
        state.InterlockedAdd(MatterStateAddress(volume.slot, MATTER_STATE_SPAWNED), 1u);
        return;
    }

    // MP6 (design §11): the weather volume's rain or snow (MatterSpawnFlags::Weather lists the entry's fields). A point on the roof
    // (a Prime entry: anywhere in the volume), kept with its spawn weight and where its column is open to the sky; a diameter from the
    // fall's exponential distribution weighted by fall speed (the drops crossing the roof); that speed down plus the air's wind; the
    // real drops it stands for.
    const bool weather = (spawn.spawnFlags & MATTER_SPAWN_WEATHER) != 0u;
    float3 weatherPosition = float3(0.0f, 0.0f, 0.0f);
    float3 weatherVelocity = float3(0.0f, 0.0f, 0.0f);
    float weatherDiameter = 0.0f;
    uint weatherMultiplicity = 1u;
    bool weatherCluster = false;

    if(weather)
    {
        const bool prime = (spawn.spawnFlags & MATTER_SPAWN_PRIME) != 0u;
        weatherPosition = MatterToWorld(volume, float3(u0 - 0.5f, prime ? u1 - 0.5f : 0.499f, u2 - 0.5f));
        const float distance = length(weatherPosition.xz);
        const float weight = distance <= spawn.radius ? 1.0f : (spawn.radius / distance) * (spawn.radius / distance);

        if(u3 >= weight)
        {
            return;
        }

        const float3 world = weatherPosition + matterCameraPosition;

        if(world.y < MatterWeatherCoverHeight(world) - MATTER_WEATHER_COVER_MARGIN)
        {
            return;
        }

        const uint kind = spawn.shape;
        const float wetness = spawn.speedMinimum;
        const float slope = max(spawn.unfoldThreshold, 1.0f);
        const float tail = 1.0f - exp(-slope * max(spawn.radiusMaximum - spawn.radiusMinimum, 0.0f));
        bool accepted = false;

        // Drops crossing the roof go by flux (rejection by fall speed, acceptance ~ the mean speed over the fastest: 16 tries, else
        // no drop; a kept rejected draw would bias the drops toward the small slow ones, which then live far longer than the rate
        // allows). A Prime entry fills the air, where drops go by number: no rejection.
        for(uint attempt = 0u; attempt < 16u && !accepted; ++attempt)
        {
            const uint draw = MatterHash(seed ^ (0x27D4EB2Fu * (attempt + 1u)));
            weatherDiameter = spawn.radiusMinimum - log(max(1.0f - MatterUniform(draw) * tail, 1.0e-12f)) / slope;
            accepted = prime || MatterUniform(draw ^ 0x165667B1u) * max(spawn.speedMaximum, 1.0e-3f) <=
                MatterPrecipitationSpeed(kind, weatherDiameter, wetness);
        }

        if(!accepted)
        {
            return;
        }

        float deltaTemperature;
        bool inAir;
        float shear;
        const float3 air = MatterAirAt(world, volume.ambientWind, (volume.flags & MATTER_VOLUME_AIR_COUPLING) != 0u, deltaTemperature,
            inAir, shear);
        weatherVelocity = air - float3(0.0f, MatterPrecipitationSpeed(kind, weatherDiameter, wetness), 0.0f);
        const float real = spawn.candidateWeight / weight;
        weatherMultiplicity = uint(clamp(floor(real + u5), 1.0f, 65535.0f));
        weatherCluster = distance > spawn.radius;
    }

    // The position: the emitter's point, a point in its box, or a point in its ball.
    float3 offset = float3(0.0f, 0.0f, 0.0f);

    if(spawn.shape == 1u)
    {
        offset = spawn.axisX.xyz * (u0 * 2.0f - 1.0f) * spawn.axisX.w + spawn.axisY.xyz * (u1 * 2.0f - 1.0f) * spawn.axisY.w +
            spawn.axisZ.xyz * (u2 * 2.0f - 1.0f) * spawn.axisZ.w;
    }
    else if(spawn.shape == 2u)
    {
        const float cosine = u0 * 2.0f - 1.0f;
        const float sine = sqrt(saturate(1.0f - cosine * cosine));
        const float angle = u1 * 6.28318530718f;
        offset = float3(sine * cos(angle), sine * sin(angle), cosine) * spawn.radius * pow(u2, 1.0f / 3.0f);
    }

    // Log-uniform radius; a cluster's mass is its particles' together.
    const MatterSubstance substance = matterSubstances[spawn.substance];
    const float radius = weather ? 0.5f * weatherDiameter : exp2(lerp(log2(spawn.radiusMinimum), log2(spawn.radiusMaximum), u6));
    const uint multiplicity = weather ? weatherMultiplicity : max(spawn.multiplicity, 1u);
    float mass = max(substance.density, 0.1f) * 4.18879020479f * radius * radius * radius * float(multiplicity);
    const bool aerosol = substance.aerosolRadius > 0.0f && radius < substance.aerosolRadius;
    // MP3 (steam): a two-way emitter's aerosols stay particles (parcels): each carries the mass its share of the aerosol mass rate
    // gives it (so its push on the air and its later fold carry that mass), and folds when slow (CSMatterUpdate).
    const bool parcel = aerosol && (spawn.spawnFlags & MATTER_SPAWN_PARCELS) != 0u;
    uint particleFlags = parcel ? MATTER_FLAG_PARCEL : 0u;

    if(parcel)
    {
        mass *= spawn.aerosolMassScale;
    }

    // MP3 (design 8.2): an Unfold candidate: a point inside the volume within spawn.radius of the camera (spawn.origin), where the mist
    // is denser than the threshold, beads into a particle with a probability growing with the excess, and its mass leaves the mist.
    float3 unfoldPosition = float3(0.0f, 0.0f, 0.0f);
    const bool unfold = (spawn.spawnFlags & MATTER_SPAWN_UNFOLD) != 0u;

    if(unfold)
    {
        if(matterAirSources == 0xFFFFFFFFu || matterAir.valid == 0u || substance.foldDensityPerKg <= 0.0f)
        {
            return;
        }

        // Uniform in the volume's box, kept within spawn.radius of the camera.
        unfoldPosition = MatterToWorld(volume, float3(u0, u1, u2) - 0.5f);
        const float threshold = max(spawn.unfoldThreshold, 1.0e-4f);
        const float density = length(unfoldPosition - spawn.origin.xyz) > spawn.radius ? 0.0f :
            MatterAirDensityAt(unfoldPosition + matterCameraPosition, substance);

        if(density <= threshold || u3 >= 1.0f - exp(-(density - threshold) / threshold))
        {
            return;
        }
    }

    // MP4 (design §9 Lift): a candidate point in the emitter's shape finds the surface below it in AIR's solid sub-cells (up to 8
    // sub-cells down); where the air there passes the substance's lift threshold and the accumulation holds its channel, a share of
    // that voxel's amount lifts off as one particle (fine dust straight into the mist, MD21) and an erase record takes the same mass.
    const bool lift = (spawn.spawnFlags & MATTER_SPAWN_LIFT) != 0u;
    float3 liftPosition = float3(0.0f, 0.0f, 0.0f);
    float3 liftVelocity = float3(0.0f, 0.0f, 0.0f);

    if(lift)
    {
        if(!MatterSurfacesLive() || matterAir.valid == 0u || substance.depositChannel == 0u || substance.depositPerKg <= 0.0f)
        {
            return;
        }

        const float3 world = spawn.origin.xyz + offset + matterCameraPosition;
        const float subcell = 0.25f * matterAir.cellSize;

        if(MatterAirSolid(world) != 0u)
        {
            return;
        }

        float surfaceHeight = 0.0f;
        bool found = false;

        for(uint step = 1u; step <= 8u && !found; ++step)
        {
            const float3 probe = world - float3(0.0f, float(step) * subcell, 0.0f);
            const uint solid = MatterAirSolid(probe);

            if(solid == 2u)
            {
                return;
            }

            if(solid == 1u)
            {
                surfaceHeight = (floor(probe.y / subcell) + 1.0f) * subcell;
                found = true;
            }
        }

        if(!found)
        {
            return;
        }

        // The wind in the free sub-cell on the surface, piece-aware (AirSampleAt).
        const float3 surface = float3(world.x, surfaceHeight, world.z);
        const AirPathField path = MatterAirPath(volume.ambientWind);
        const AirPointSample sample = AirSampleAt(path, surface + float3(0.0f, 0.5f * subcell, 0.0f));

        if(sample.state != AirPointFluid)
        {
            return;
        }

        const float3 air = sample.velocity;
        const float speed = length(air);

        if(speed <= substance.liftThreshold)
        {
            return;
        }

        // The sub-cell's top is within a sub-cell of the true surface: the voxel holding the most from a sub-cell below to a voxel above.
        int3 bestVoxel = MatterVoxelOf(surface);
        uint bestBytes = 0u;
        const int below = int(ceil(subcell / ACCUMULATION_VOXEL_SIZE));

        for(int layer = -below; layer <= 1; ++layer)
        {
            const int3 voxel = MatterVoxelOf(surface) + int3(0, layer, 0);
            uint dry;
            uint snow;

            if(MatterVoxelAmounts(voxel, dry, snow))
            {
                const uint bytes = MatterChannelBytes(substance.depositChannel, dry, snow);

                if(bytes > bestBytes)
                {
                    bestBytes = bytes;
                    bestVoxel = voxel;
                }
            }
        }

        if(bestBytes < 2u)
        {
            return;
        }

        // A quarter of the amount per unit of excess speed (over the threshold, relative), at least one byte.
        const uint taken = clamp(uint(float(bestBytes) * saturate(0.25f * (speed / max(substance.liftThreshold, 0.01f) - 1.0f))), 1u,
            bestBytes);
        MatterSurfaceErase(bestVoxel, substance.depositChannel, taken);
        RWByteAddressBuffer surfaces = ResourceDescriptorHeap[matterSurfaces];
        surfaces.InterlockedAdd(MATTER_SURFACE_WORD_LIFTED * 4u, 1u);
        mass = float(taken) / 255.0f * ACCUMULATION_VOXEL_SIZE * ACCUMULATION_VOXEL_SIZE / substance.depositPerKg;
        liftPosition = float3(world.x, MatterVoxelCentre(bestVoxel).y + 0.5f * ACCUMULATION_VOXEL_SIZE + radius, world.z) - matterCameraPosition;
        liftVelocity = air + float3(0.0f, 0.3f, 0.0f);
    }

    // MP4 (MD17, MD21): a mist deposit candidate: a cell of the volume beside a solid face. Its mist settles onto floors (a dry deposit
    // substance: dust, soot, ash), condenses onto a surface colder than the air (a liquid one; the rate grows with the temperature gap
    // and the humidity), and a
    // wet sloped or overhanging surface beads a drop that falls (its mass erased from the wetness). Mass is kept: mist -> film -> drops.
    const bool mistDeposit = (spawn.spawnFlags & MATTER_SPAWN_MIST_DEPOSIT) != 0u;
    float3 beadPosition = float3(0.0f, 0.0f, 0.0f);

    if(mistDeposit)
    {
        if(!MatterSurfacesLive() || matterAirSources == 0xFFFFFFFFu || matterAir.valid == 0u || substance.foldDensityPerKg <= 0.0f)
        {
            return;
        }

        const float3 world = MatterToWorld(volume, float3(u0, u1, u2) - 0.5f) + matterCameraPosition;
        const float subcell = 0.25f * matterAir.cellSize;

        if(MatterAirSolid(world) != 0u)
        {
            return;
        }

        // A solid neighbour sub-cell, the six directions tried from a random one.
        const float3 directions[6] = {float3(0.0f, -1.0f, 0.0f), float3(1.0f, 0.0f, 0.0f), float3(-1.0f, 0.0f, 0.0f), float3(0.0f, 0.0f, 1.0f),
            float3(0.0f, 0.0f, -1.0f), float3(0.0f, 1.0f, 0.0f)};
        const uint first = min(uint(u3 * 6.0f), 5u);
        float3 normal = float3(0.0f, 0.0f, 0.0f);

        for(uint d = 0u; d < 6u && all(normal == 0.0f); ++d)
        {
            const float3 direction = directions[(first + d) % 6u];

            if(MatterAirSolid(world + direction * subcell) == 1u)
            {
                normal = -direction;
            }
        }

        if(all(normal == 0.0f))
        {
            return;
        }

        // The face between this sub-cell and the solid one.
        const float3 cell = floor(world / subcell);
        float3 face = world;

        [unroll]
        for(uint axis = 0u; axis < 3u; ++axis)
        {
            if(normal[axis] < 0.0f)
            {
                face[axis] = (cell[axis] + 1.0f) * subcell;
            }
            else if(normal[axis] > 0.0f)
            {
                face[axis] = cell[axis] * subcell;
            }
        }
        const float density = MatterAirDensityAt(world, substance);
        float deltaTemperature;
        bool inAir;
        float shear;
        MatterAirAt(world, volume.ambientWind, true, deltaTemperature, inAir, shear);
        const float airTemperature = matterAmbientTemperature + deltaTemperature;
        const float surfaceTemperature = MatterSurfaceTemperatureAt(face, matterEmitterParams);
        RWByteAddressBuffer surfaces = ResourceDescriptorHeap[matterSurfaces];
        // AIR humidity H3: while AIR's surface skin condenses the air's water (CSMatterSkinDeposit), a water substance's mist is its.
        const bool condenses = substance.liquid != 0u && airTemperature > surfaceTemperature + 0.5f &&
            !(matterSkinCondense != 0u && MatterWaterInAir(substance));
        // A dry substance's mist (dust, soot, ash) settles on floors; a liquid's condenses on colder surfaces only.
        float rate = substance.liquid == 0u && normal.y > 0.7f ? MATTER_MIST_SETTLE_RATE : 0.0f;

        if(condenses)
        {
            rate += MATTER_CONDENSE_RATE * min(airTemperature - surfaceTemperature, 20.0f) * (0.5f + 0.5f * saturate(matterHumidity));
        }

        if(density > 1.0e-5f && rate > 0.0f)
        {
            const float cellVolume = matterAir.cellSize * matterAir.cellSize * matterAir.cellSize;
            const float share = min(1.0f - exp(-rate * volume.deltaSeconds * spawn.candidateWeight), 0.5f);
            const float quantity = share * density * cellVolume;
            RWByteAddressBuffer sources = ResourceDescriptorHeap[matterAirSources];
            MatterAirAdd(sources, MatterSourceKeyAt(world), substance, -quantity, false);
            MatterDeposit(face, substance, quantity / substance.foldDensityPerKg, seed);
            surfaces.InterlockedAdd((condenses ? MATTER_SURFACE_WORD_CONDENSED : MATTER_SURFACE_WORD_SETTLED) * 4u, 1u);
        }

        // A bead: a wet surface that is not a floor (sloped, a wall, an overhang) past MATTER_BEAD_BYTES drips one drop.
        if(substance.liquid == 0u || normal.y > 0.5f || substance.depositChannel == 0u || substance.depositPerKg <= 0.0f)
        {
            return;
        }

        const int3 voxel = MatterVoxelOf(face - normal * (0.5f * ACCUMULATION_VOXEL_SIZE));
        uint dry;
        uint snow;

        if(!MatterVoxelAmounts(voxel, dry, snow) || MatterChannelBytes(substance.depositChannel, dry, snow) < MATTER_BEAD_BYTES)
        {
            return;
        }

        uint beads;
        surfaces.InterlockedAdd(MATTER_SURFACE_WORD_BEADS * 4u, 1u, beads);

        if(beads >= MATTER_BEADS_PER_FRAME)
        {
            return;
        }

        const uint bytes = max(uint(ceil(255.0f * substance.depositPerKg * mass / (ACCUMULATION_VOXEL_SIZE * ACCUMULATION_VOXEL_SIZE))), 1u);
        MatterSurfaceErase(voxel, substance.depositChannel, bytes);
        beadPosition = face + normal * (radius * 1.5f) - matterCameraPosition;
    }

    // Where the particle starts (camera-relative).
    const float3 spawnPosition = weather ? weatherPosition : lift ? liftPosition : mistDeposit ? beadPosition : spawn.origin.xyz + offset;

    // MP3a (MD21): an aerosol never becomes a grain: its mass goes into AIR's mist through the source buffer (lost without one).
    if(aerosol && !parcel)
    {
        state.InterlockedAdd(MatterStateAddress(volume.slot, MATTER_STATE_AEROSOLS), 1u);

        if(matterAirSources != 0xFFFFFFFFu && matterAir.valid != 0u)
        {
            RWByteAddressBuffer sources = ResourceDescriptorHeap[matterAirSources];
            // MP3c (MD22): an emitter's aerosol mass rate sets the cloud's thickness (aerosolMassScale; 1: physical).
            float quantity = mass * substance.foldDensityPerKg * spawn.aerosolMassScale;

            // MP6 feedback: the cloud density limit (spawn.unfoldThreshold on an emitter entry; 0: none). Each fold adds less the
            // denser the mist already is at its cell, nothing at the limit, so the cloud settles below it where the adds meet AIR's
            // dissipation and drift.
            const uint companions = MATTER_SPAWN_UNFOLD | MATTER_SPAWN_MIST_DEPOSIT | MATTER_SPAWN_WEATHER | MATTER_SPAWN_LIFT;

            if((spawn.spawnFlags & companions) == 0u && spawn.unfoldThreshold > 0.0f)
            {
                const float density = MatterAirDensityAt(spawnPosition + matterCameraPosition, substance);
                quantity *= saturate(1.0f - density / spawn.unfoldThreshold);
            }

            const uint key = MatterSourceKeyAt(spawnPosition + matterCameraPosition);
            // One emitter's folds mostly share a cell: a wave adds them once.
            MatterAirAdd(sources, key, substance, quantity, true);
        }

        return;
    }

    // MP3a glint motes: a candidate point within spawn.radius (MatterReference::GlintSourceRange) of its aerosol emitter, within
    // MATTER_GLINT_RANGE of the camera and inside the volume, spawns with a probability growing with the AIR mist density there
    // (MatterReference::GlintSpawnProbability; the light gate follows in CSMatterLight).
    float3 glintPosition = float3(0.0f, 0.0f, 0.0f);

    if(substance.glint != 0u)
    {
        const float cosine = u0 * 2.0f - 1.0f;
        const float sine = sqrt(saturate(1.0f - cosine * cosine));
        const float angle = u1 * 6.28318530718f;
        glintPosition = spawn.origin.xyz + float3(sine * cos(angle), sine * sin(angle), cosine) * spawn.radius * pow(u2, 1.0f / 3.0f);
        const float density = any(abs(MatterToLocal(volume, glintPosition)) > 0.5f) || length(glintPosition) > MATTER_GLINT_RANGE ? 0.0f :
            MatterMistDensityAt(glintPosition + matterCameraPosition);

        if(u3 >= 1.0f - exp(-density / MATTER_GLINT_DENSITY_SCALE))
        {
            return;
        }

        state.InterlockedAdd(MatterStateAddress(volume.slot, MATTER_STATE_GLINTS), 1u);
    }

    RWByteAddressBuffer emitterCounts = ResourceDescriptorHeap[matterEmitterCounts];
    uint emitterLive;
    emitterCounts.InterlockedAdd(spawn.emitterSlot * 4u, 1u, emitterLive);

    if((spawn.spawnFlags & MATTER_SPAWN_EVICT_OLDEST) != 0u)
    {
        emitterCounts.InterlockedAdd(MatterEmitterWordAddress(MATTER_EMITTER_TRIED, spawn.emitterSlot), 1u);
    }

    if(emitterLive >= spawn.capacity)
    {
        state.InterlockedAdd(MatterStateAddress(volume.slot, MATTER_STATE_DROPPED), 1u);

        // MP6 feedback 3: Evict oldest at cap: the next update ends as many of the emitter's oldest particles.
        if((spawn.spawnFlags & MATTER_SPAWN_EVICT_OLDEST) != 0u)
        {
            emitterCounts.InterlockedAdd(MatterEmitterWordAddress(MATTER_EMITTER_REFUSED, spawn.emitterSlot), 1u);
        }

        return;
    }

    uint index;

    if(!MatterPopFree(volume, index))
    {
        return;
    }

    // MP3: an unfolded particle's mass leaves the mist of its cell (CSMistSource keeps the mist at or above zero), and it starts with
    // the air's motion.
    float3 unfoldVelocity = float3(0.0f, 0.0f, 0.0f);

    if(unfold)
    {
        RWByteAddressBuffer sources = ResourceDescriptorHeap[matterAirSources];
        const float quantity = mass * substance.foldDensityPerKg;
        const uint key = MatterSourceKeyAt(unfoldPosition + matterCameraPosition);
        MatterAirAdd(sources, key, substance, -quantity, false);
        float deltaTemperature;
        bool inAir;
        float shear;
        unfoldVelocity = MatterAirAt(unfoldPosition + matterCameraPosition, volume.ambientWind, true, deltaTemperature, inAir, shear);
        state.InterlockedAdd(MatterStateAddress(volume.slot, MATTER_STATE_UNFOLDED), 1u);
    }

    // MP3 (design 6.7): two-way emitters' particles push the air back.
    if((MatterEmitterParamsOf(spawn.emitterSlot).flags & MATTER_EMITTER_TWO_WAY) != 0u)
    {
        particleFlags |= MATTER_FLAG_TWO_WAY;
    }

    // The velocity: uniform over the cone around the direction.
    const float3 axis = spawn.direction.xyz;
    const float3 helper = abs(axis.y) < 0.99f ? float3(0.0f, 1.0f, 0.0f) : float3(1.0f, 0.0f, 0.0f);
    const float3 tangent = normalize(cross(helper, axis));
    const float3 bitangent = cross(axis, tangent);
    const float cosine = lerp(1.0f, spawn.direction.w, u3);
    const float sine = sqrt(saturate(1.0f - cosine * cosine));
    const float angle = u4 * 6.28318530718f;
    const float3 direction = axis * cosine + (tangent * cos(angle) + bitangent * sin(angle)) * sine;

    MatterParticle particle;
    particle.position = substance.glint != 0u ? glintPosition : unfold ? unfoldPosition : spawnPosition;
    particle.substance = spawn.substance;
    particle.phase = 0u;
    particle.volumeSlot = volume.slot;
    particle.velocity = substance.glint != 0u || mistDeposit ? float3(0.0f, 0.0f, 0.0f) : unfold ? unfoldVelocity : lift ? liftVelocity :
        weather ? weatherVelocity : direction * lerp(spawn.speedMinimum, spawn.speedMaximum, u5);
    particle.radius = radius;
    // MP4: a lifted particle carries the lifted mass: it stands for as many grains of its radius as that mass makes.
    particle.multiplicity = lift ? uint(clamp(mass / max(substance.density * 4.18879020479f * radius * radius * radius, 1.0e-30f), 1.0f,
        65535.0f)) : multiplicity;
    particle.mass = mass;
    particle.temperature = lerp(spawn.temperatureMinimum, spawn.temperatureMaximum, u7);
    particle.aux = 0.0f;
    particle.slideNormal = 0u;
    particle.emitterSlot = spawn.emitterSlot;
    // MP6: a weather drop is a cluster only beyond the near range (its multiplicity is the real drops it stands for); lifted and
    // beaded particles are marked for the Matter Activity draw mode.
    particle.flags = ((weather ? weatherCluster : particle.multiplicity > 1u) ? MATTER_FLAG_CLUSTER : 0u) | particleFlags |
        (lift ? MATTER_FLAG_LIFTED : 0u) | (unfold || mistDeposit ? MATTER_FLAG_UNFOLDED : 0u);
    particle.seed = seed & 0xFFFFu;
    particle.age = 0.0f;
    particle.importance = MatterImportance(particle, substance, volume);
    MatterStore(index, particle);
    MatterAppendLive(volume, index, particle.importance);
    state.InterlockedAdd(MatterStateAddress(volume.slot, MATTER_STATE_SPAWNED), 1u);
}

// MP4: CSMatterSurfaceClear (MATTER_SURFACE_CLEAR_WORDS threads, before the update): the header, mark counters and both hashes.
[numthreads(MATTER_THREADS, 1, 1)]
void CSMatterSurfaceClear(uint3 id : SV_DispatchThreadID)
{
    if(id.x < MATTER_SURFACE_CLEAR_WORDS && matterSurfaces != 0xFFFFFFFFu)
    {
        RWByteAddressBuffer surfaces = ResourceDescriptorHeap[matterSurfaces];
        surfaces.Store(id.x * 4u, 0u);
    }
}

// MP5: CSMatterAudioClear (MATTER_AUDIO_CLEAR_WORDS threads, after the frame's copy): the impact audio buffer, for the next frame.
[numthreads(MATTER_THREADS, 1, 1)]
void CSMatterAudioClear(uint3 id : SV_DispatchThreadID)
{
    if(id.x < MATTER_AUDIO_CLEAR_WORDS && matterAudio != 0xFFFFFFFFu)
    {
        RWByteAddressBuffer audio = ResourceDescriptorHeap[matterAudio];
        audio.Store(id.x * 4u, 0u);
    }
}

// AIR humidity H3: CSMatterSkinDeposit (AirSkinListCapacity threads, after the emit, before the merge): each deposit AIR's surface skin
// listed (AirSurfaceSkin.hlsl: a face and grams of water) becomes wetness of the water substance matterRoot.y at that face; matterRoot.x
// is the list. Then one thread with matterRoot.z = 1 zeroes the list's count, so AIR's next steps list afresh.
// AIR humidity H4: a drying entry (AirSkinEntryDrying) erases its grams in whole bytes (at most what the voxel holds, as the pool shows it
// a frame or two behind) from the wetness of the voxel inside the solid at the face; AIR put the vapour into the air as it evaporated.
// Deposits land in that voxel too (the one the beads and the drying read).
[numthreads(MATTER_THREADS, 1, 1)]
void CSMatterSkinDeposit(uint3 id : SV_DispatchThreadID)
{
    RWByteAddressBuffer list = ResourceDescriptorHeap[NonUniformResourceIndex(matterRoot.x)];

    if(matterRoot.z != 0u)
    {
        if(id.x == 0u)
        {
            list.Store(AirSkinListCount, 0u);
        }

        return;
    }

    const uint count = min(list.Load(AirSkinListCount), AirSkinListCapacity);

    if(id.x >= count || !MatterSurfacesLive())
    {
        return;
    }

    const float4 entry = asfloat(list.Load4(AirSkinListHeaderBytes + id.x * AirSkinListEntryBytes));

    if(!all(isfinite(entry)) || !(entry.w > 0.0f))
    {
        return;
    }

    const MatterSubstance substance = matterSubstances[matterRoot.y];
    const uint4 tail = list.Load4(AirSkinListHeaderBytes + id.x * AirSkinListEntryBytes + 16u);
    const float3 normal = asfloat(tail.xyz);
    const float3 inside = entry.xyz - normal * (0.5f * ACCUMULATION_VOXEL_SIZE);
    const uint seed = MatterHash(id.x * 9781u + asuint(entry.x) ^ asuint(entry.z));
    RWByteAddressBuffer surfaces = ResourceDescriptorHeap[matterSurfaces];

    if((tail.w & AirSkinEntryDrying) == 0u)
    {
        MatterDeposit(inside, substance, entry.w * 1.0e-3f, seed);
        surfaces.InterlockedAdd(MATTER_SURFACE_WORD_CONDENSED * 4u, 1u);
        return;
    }

    const int3 voxel = MatterVoxelOf(inside);
    uint dry;
    uint snow;

    if(substance.depositChannel == 0u || substance.depositPerKg <= 0.0f || !MatterVoxelAmounts(voxel, dry, snow))
    {
        return;
    }

    // Bytes over the voxel's face as MatterDeposit counts them (the entry holds at least one byte's worth; the rest of a byte stays
    // unerased).
    const float perByte = ACCUMULATION_VOXEL_SIZE * ACCUMULATION_VOXEL_SIZE / (255.0f * substance.depositPerKg) * 1.0e3f;
    const uint taken = min(uint(min(entry.w / perByte, 255.0f)), MatterChannelBytes(substance.depositChannel, dry, snow));

    if(taken == 0u)
    {
        return;
    }

    MatterSurfaceErase(voxel, substance.depositChannel, taken);
    surfaces.InterlockedAdd(MATTER_SURFACE_WORD_DRIED * 4u, 1u);
}

// MP4: CSMatterSurfaceMerge (MATTER_SURFACE_DEPOSIT_SLOTS threads, after the update, emit and splash): each touched voxel's sums
// become one splat record (whole bytes, the remainder rounded at random). Dust and snow stop at their ceilings: the amount the pool
// already holds (a frame or two behind) is taken off, so they settle (capped Add: a Max splat would drop the deposits made while
// earlier splats are still on their way through the readback).
[numthreads(MATTER_THREADS, 1, 1)]
void CSMatterSurfaceMerge(uint3 id : SV_DispatchThreadID)
{
    if(id.x >= MATTER_SURFACE_DEPOSIT_SLOTS || matterSurfaces == 0xFFFFFFFFu)
    {
        return;
    }

    RWByteAddressBuffer surfaces = ResourceDescriptorHeap[matterSurfaces];
    const uint address = MATTER_SURFACE_DEPOSITS + id.x * MATTER_SURFACE_DEPOSIT_STRIDE;
    const uint tag = surfaces.Load(address);

    if(tag == 0u)
    {
        return;
    }

    const int3 voxel = asint(surfaces.Load3(address + 4u));
    const uint4 sumsDry = surfaces.Load4(address + 16u);
    const uint2 sumsSnow = surfaces.Load2(address + 32u);
    const uint sums[6] = {sumsDry.x, sumsDry.y, sumsDry.z, sumsDry.w, sumsSnow.x, sumsSnow.y};
    uint currentDry;
    uint currentSnow;
    MatterVoxelAmounts(voxel, currentDry, currentSnow);
    uint dry = 0u;
    uint snow = 0u;

    [unroll]
    for(uint channel = 1u; channel <= 6u; ++channel)
    {
        float bytes = floor(float(sums[channel - 1u]) / 256.0f + MatterUniform(tag ^ (matterFrameSeed * 0x9E3779B9u) ^ (channel * 0x85EBCA6Bu)));

        if(channel == MATTER_CHANNEL_DUST || channel == MATTER_CHANNEL_SNOW)
        {
            const float ceiling = channel == MATTER_CHANNEL_DUST ? MATTER_DUST_CEILING : MATTER_SNOW_CEILING;
            bytes = min(bytes, max(ceiling - float(MatterChannelBytes(channel, currentDry, currentSnow)), 0.0f));
        }

        MatterPackChannel(channel, uint(bytes), dry, snow);
    }

    if(dry != 0u || snow != 0u)
    {
        MatterSurfaceAppend(MatterVoxelCentre(voxel), ACCUMULATION_VOXEL_SIZE, dry, snow, 0u, 255u | (ACCUMULATION_MODE_ADD << MATTER_RECORD_MODE_SHIFT));
    }
}

// CSMatterSplash: MATTER_SPLASH_PIECES threads per splash request (indirect, CSMatterCounters): a shattered drop's sub-particles of
// its product substance, thrown up and out of the surface.
[numthreads(MATTER_THREADS, 1, 1)]
void CSMatterSplash(uint3 id : SV_DispatchThreadID)
{
    // The arguments buffer is this dispatch's indirect-argument source: the count comes from the state buffer (CSMatterCounters).
    RWByteAddressBuffer counts = ResourceDescriptorHeap[matterVolumeState];
    const uint requests = min(counts.Load(MatterGlobalAddress(MATTER_GLOBAL_SPLASHES)), MATTER_SPLASH_REQUESTS);
    const uint request = id.x / MATTER_SPLASH_PIECES;
    const uint piece = id.x % MATTER_SPLASH_PIECES;

    if(request >= requests || matterSplashRequests == 0xFFFFFFFFu)
    {
        return;
    }

    RWByteAddressBuffer buffer = ResourceDescriptorHeap[matterSplashRequests];
    const uint address = request * MATTER_SPLASH_REQUEST_BYTES;
    const uint4 word0 = buffer.Load4(address);
    const float4 word1 = asfloat(buffer.Load4(address + 16u));
    const float4 word2 = asfloat(buffer.Load4(address + 32u));
    const uint volumeIndex = word0.w & 0xFFu;
    const uint row = (word0.w >> 8u) & 0xFFu;

    if(volumeIndex >= matterVolumeCount || row == MATTER_NO_ROW)
    {
        return;
    }

    const MatterVolume volume = matterVolumes[volumeIndex];
    uint index;

    if(!MatterPopFree(volume, index))
    {
        return;
    }

    const float3 normal = word2.xyz;
    const float3 incoming = word1.xyz;
    const float speed = length(incoming);
    const uint seed = MatterHash(index ^ MatterHash(request * 4u + piece + matterFrameSeed * 0x9E3779B9u));
    const float u0 = MatterUniform(seed);
    const float u1 = MatterUniform(seed ^ 0x68E31DA4u);
    const float u2 = MatterUniform(seed ^ 0xB5297A4Du);
    // Out of the surface: a cone around the normal, a share of the impact speed, plus some of the drop's motion along the surface.
    const float3 helper = abs(normal.y) < 0.99f ? float3(0.0f, 1.0f, 0.0f) : float3(1.0f, 0.0f, 0.0f);
    const float3 tangent = normalize(cross(helper, normal));
    const float3 bitangent = cross(normal, tangent);
    const float angle = (float(piece) + u0) * (6.28318530718f / float(MATTER_SPLASH_PIECES));
    const float spread = 0.6f + 0.3f * u1;
    const float3 direction = normalize(normal + (tangent * cos(angle) + bitangent * sin(angle)) * spread);
    const float3 slide = incoming - dot(incoming, normal) * normal;
    const MatterSubstance substance = matterSubstances[row];

    MatterParticle particle;
    particle.position = asfloat(word0.xyz);
    particle.substance = row;
    particle.phase = 0u;
    particle.volumeSlot = volume.slot;
    particle.velocity = direction * speed * (0.15f + 0.15f * u2) + slide * 0.3f;
    particle.radius = word1.w * 0.4f;
    particle.multiplicity = 1u;
    particle.mass = max(substance.density, 0.1f) * 4.18879020479f * particle.radius * particle.radius * particle.radius;
    particle.temperature = word2.w;
    particle.aux = 0.0f;
    particle.slideNormal = 0u;
    particle.emitterSlot = word0.w >> 16u;
    // MP6 feedback 2: marked as a splash piece, so neither this spawn nor the update's recount puts it toward the emitter's capacity
    // (a drop's pieces filling the capacity stopped the emitter's rain until they expired).
    particle.flags = MATTER_FLAG_SPLASH;
    particle.seed = seed & 0xFFFFu;
    particle.age = 0.0f;
    particle.importance = MatterImportance(particle, substance, volume);
    MatterStore(index, particle);
    MatterAppendLive(volume, index, particle.importance);
    RWByteAddressBuffer state = ResourceDescriptorHeap[matterVolumeState];
    state.InterlockedAdd(MatterStateAddress(volume.slot, MATTER_STATE_SPAWNED), 1u);
}

// CSMatterPost (one group): the live counts' prefix after the emit (light, sort), the dispatch over them, each volume's draw
// arguments and its statistics.
[numthreads(MATTER_MAXIMUM_VOLUMES, 1, 1)]
void CSMatterPost(uint3 id : SV_GroupThreadID)
{
    const uint index = id.x;
    RWByteAddressBuffer state = ResourceDescriptorHeap[matterVolumeState];
    RWByteAddressBuffer offsets = ResourceDescriptorHeap[matterOffsets];
    RWByteAddressBuffer arguments = ResourceDescriptorHeap[matterArguments];
    uint live = 0u;

    // MP3a: the AIR source buffer's header for the statistics; this frame's touched cells and dropped folds start over.
    if(index == 0u)
    {
        uint4 header = uint4(0u, 0u, 0u, 0u);

        if(matterAirSources != 0xFFFFFFFFu)
        {
            RWByteAddressBuffer sources = ResourceDescriptorHeap[matterAirSources];
            header = sources.Load4(0u);
            sources.Store2(0u, uint2(0u, 0u));
        }

        arguments.Store4(MATTER_SOURCE_STATISTICS_OFFSET, header);
    }

    if(index < matterVolumeCount)
    {
        const MatterVolume volume = matterVolumes[index];
        live = min(state.Load(MatterStateAddress(volume.slot, volume.parity ^ 1u)), volume.capacity);
        arguments.Store4(MATTER_DRAW_ARGUMENTS + volume.slot * MATTER_DRAW_STRIDE, uint4(6u, live, 0u, 0u));
        const uint statistics = MATTER_STATISTICS_OFFSET + volume.slot * MATTER_STATISTICS_WORDS * 4u;
        arguments.Store4(statistics, uint4(live, state.Load(MatterStateAddress(volume.slot, MATTER_STATE_SPAWNED)),
            state.Load(MatterStateAddress(volume.slot, MATTER_STATE_KILLED)),
            state.Load(MatterStateAddress(volume.slot, MATTER_STATE_EVICTED))));
        // MP2: the last frame-list counts (hero ray hits and splashes, sun shadow rays) join this frame's and are cleared.
        const uint rayCollided = state.Load(MatterStateAddress(volume.slot, MATTER_STATE_RAY_COLLIDED));
        const uint raySplashes = state.Load(MatterStateAddress(volume.slot, MATTER_STATE_RAY_SPLASHES));
        const uint sunShadows = state.Load(MatterStateAddress(volume.slot, MATTER_STATE_SUN_SHADOWS));
        state.Store(MatterStateAddress(volume.slot, MATTER_STATE_RAY_COLLIDED), 0u);
        state.Store(MatterStateAddress(volume.slot, MATTER_STATE_RAY_SPLASHES), 0u);
        state.Store(MatterStateAddress(volume.slot, MATTER_STATE_SUN_SHADOWS), 0u);
        arguments.Store4(statistics + 16u, uint4(state.Load(MatterStateAddress(volume.slot, MATTER_STATE_DROPPED)),
            state.Load(MatterStateAddress(volume.slot, MATTER_STATE_COLLIDED)) + rayCollided,
            state.Load(MatterStateAddress(volume.slot, MATTER_STATE_RESTING)), 1u));
        arguments.Store4(statistics + 32u, uint4(state.Load(MatterStateAddress(volume.slot, MATTER_STATE_EVAPORATED)),
            state.Load(MatterStateAddress(volume.slot, MATTER_STATE_PHASE_CHANGES)),
            state.Load(MatterStateAddress(volume.slot, MATTER_STATE_BURNED)),
            state.Load(MatterStateAddress(volume.slot, MATTER_STATE_SPLASHES)) + raySplashes));
        arguments.Store4(statistics + 48u, uint4(state.Load(MatterStateAddress(volume.slot, MATTER_STATE_RAYS)), sunShadows,
            state.Load(MatterStateAddress(volume.slot, MATTER_STATE_AEROSOLS)), state.Load(MatterStateAddress(volume.slot, MATTER_STATE_GLINTS))));
        arguments.Store4(statistics + 64u, uint4(state.Load(MatterStateAddress(volume.slot, MATTER_STATE_FOLDED)),
            state.Load(MatterStateAddress(volume.slot, MATTER_STATE_UNFOLDED)), state.Load(MatterStateAddress(volume.slot, MATTER_STATE_COUPLED)), 0u));
    }

    // MP3: the emitters' air heating (a brazier's, a vent's): the AIR cells over each heating emitter's footprint (at most 3 x 3 x 3)
    // approach its temperature (CSMistSource applies it). Inside AIR's window only.
    if(matterAirSources != 0xFFFFFFFFu && matterAir.valid != 0u)
    {
        RWByteAddressBuffer sources = ResourceDescriptorHeap[matterAirSources];

        for(uint slot = index; slot < matterEmitterSlots; slot += MATTER_MAXIMUM_VOLUMES)
        {
            const MatterEmitterParams emitter = matterEmitterParams[slot];

            if(emitter.airHeating <= 0.0f)
            {
                continue;
            }

            const float3 world = emitter.origin + matterCameraPosition;
            const int3 centre = int3(floor(world * matterAir.inverseCellSize));
            const int reach = emitter.heatExtent * matterAir.inverseCellSize > 0.5f ? 1 : 0;

            for(int z = -reach; z <= reach; ++z)
            {
                for(int y = -reach; y <= reach; ++y)
                {
                    for(int x = -reach; x <= reach; ++x)
                    {
                        const int3 cell = centre + int3(x, y, z);

                        if(AirContains(matterAir, cell))
                        {
                            MatterSourceAddHeating(sources, MatterSourceKey(cell), emitter.airHeating, 1.0f);
                        }
                    }
                }
            }
        }
    }

    matterPrefix[index] = live;
    GroupMemoryBarrierWithGroupSync();

    for(uint step = 1u; step < MATTER_MAXIMUM_VOLUMES; step <<= 1u)
    {
        const uint value = index >= step ? matterPrefix[index - step] : 0u;
        GroupMemoryBarrierWithGroupSync();
        matterPrefix[index] += value;
        GroupMemoryBarrierWithGroupSync();
    }

    if(index < matterVolumeCount)
    {
        offsets.Store((MATTER_NEXT_OFFSETS + index) * 4u, matterPrefix[index] - live);
    }

    if(index == 0u)
    {
        const uint total = matterVolumeCount > 0u ? matterPrefix[matterVolumeCount - 1u] : 0u;
        offsets.Store((MATTER_NEXT_OFFSETS + matterVolumeCount) * 4u, total);
        arguments.Store3(MATTER_NEXT_ARGUMENTS, uint3((total + MATTER_THREADS - 1u) / MATTER_THREADS, 1u, 1u));
    }
}
