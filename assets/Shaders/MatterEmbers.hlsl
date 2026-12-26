// Matter MP5 (design 10.7, MD9): ember lights. Glowing particles become a few sphere lights the whole renderer samples like any Light,
// so sparks and embers light their surroundings. On the simulation's list after the post, on simulated frames whose light table
// reserves an ember block (MatterGlobalsGpu::emberLights > 0):
//   CSMatterEmberClear   the cluster buffer (MatterGpu::Ember: header and the 1 m cell hash);
//   CSMatterEmberBin     every particle live after the emit (indirect): a glowing one adds its luminous intensity and its position to
//                        the cluster of its 1 m world cell;
//   CSMatterEmberSelect  one group: the brightest matterEmberLights clusters (by luminous intensity; ties by hash slot) become GPULight
//                        records in the record set (root constant x: its UAV), the rest zero records. The next frame's light table
//                        publication copies the set into the reserved block (Renderer::PublishMatterEmberLights).
// A record is a Point light (SceneLights.hlsli) with the cluster's source radius: position the particles' mean, radiance the summed
// intensity in render units, range where the light falls to MATTER_EMBER_CUTOFF_LUX (clamped), padding.y the radius and padding.z the
// marker (ShaderData.h MatterEmberLightMarker). Zero records have zero radiance and zero range: every light loop skips them.
#include "Matter.hlsli"

cbuffer MatterRootConstants : register(b1)
{
    uint4 matterRoot;
}

static const uint MATTER_EMBER_SLOTS = 4096u;
static const uint MATTER_EMBER_STRIDE = 64u;
static const uint MATTER_EMBER_CLUSTERS = 16u;
static const uint MATTER_EMBER_CLEAR_WORDS = (MATTER_EMBER_CLUSTERS + MATTER_EMBER_SLOTS * MATTER_EMBER_STRIDE) / 4u;
static const uint MATTER_EMBER_PROBES = 16u;
static const uint MATTER_EMBER_RECORD_BYTES = 64u;
static const uint MATTER_EMBER_WORD_CLUSTERS = 0u;
static const uint MATTER_EMBER_WORD_DROPPED = 1u;
static const uint MATTER_EMBER_WORD_SELECTED = 2u;
// ShaderData.h MatterEmberLightMarker (GPULight::padding[2] as float bits).
static const uint MATTER_EMBER_MARKER = 0x4D454D42u;
// Intensity sums are in this many candela (rounded at random: many faint embers keep their sum).
static const float MATTER_EMBER_INTENSITY_UNIT = 1.0f / 4096.0f;
// Offsets inside the 1 m cell are summed in 1/64 m.
static const float MATTER_EMBER_OFFSET_STEPS = 64.0f;
// MatterGpu::Ember range rule.
static const float MATTER_EMBER_CUTOFF_LUX = 0.05f;
static const float MATTER_EMBER_MINIMUM_REACH = 0.25f;
static const float MATTER_EMBER_MAXIMUM_RANGE = 6.0f;
static const float MATTER_EMBER_MINIMUM_RADIUS = 0.05f;
static const float MATTER_EMBER_MAXIMUM_RADIUS = 0.75f;
// The selection's histogram: 4 bins an octave of luminous intensity from 2^-20 cd.
static const uint MATTER_EMBER_BINS = 256u;

float MatterEmberLuminance(float3 value)
{
    return dot(value, float3(0.2126f, 0.7152f, 0.0722f));
}

// CSMatterEmberClear: Dispatch(ceil(MATTER_EMBER_CLEAR_WORDS / 64)).
[numthreads(MATTER_THREADS, 1, 1)]
void CSMatterEmberClear(uint3 id : SV_DispatchThreadID)
{
    if(id.x < MATTER_EMBER_CLEAR_WORDS)
    {
        RWByteAddressBuffer embers = ResourceDescriptorHeap[matterEmbers];
        embers.Store(id.x * 4u, 0u);
    }
}

// CSMatterEmberBin: every particle live after the emit (indirect, as CSMatterLight).
[numthreads(MATTER_THREADS, 1, 1)]
void CSMatterEmberBin(uint3 id : SV_DispatchThreadID)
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

    if(substance.glint != 0u || particle.age > substance.lifetime)
    {
        return;
    }

    // Its luminous intensity (cd): the glow's luminance (cd/m^2, working-space RGB) times its projected area, for every real particle
    // it stands for (times the substance's glow multiplier, 1 when physical).
    const float3 glow = substance.emissivity * substance.glowGain * MatterBlackbody(particle.temperature);

    if(!any(glow > 0.0f))
    {
        return;
    }

    const float3 intensity = glow * (MATTER_PI * particle.radius * particle.radius * float(max(particle.multiplicity, 1u)));
    const uint seed = index ^ (matterFrameSeed * 0x2545F491u);
    const uint3 units = uint3(min(intensity / MATTER_EMBER_INTENSITY_UNIT, 1.0e9f) +
        float3(MatterUniform(seed), MatterUniform(seed + 1u), MatterUniform(seed + 2u)));

    if(all(units == 0u))
    {
        return;
    }

    const float3 world = particle.position + matterCameraPosition;
    const int3 cell = int3(floor(world));
    const uint tag = MatterHash(uint(cell.x) * 73856093u ^ MatterHash(uint(cell.y) * 19349663u ^ MatterHash(uint(cell.z) * 83492791u))) |
        1u;
    RWByteAddressBuffer embers = ResourceDescriptorHeap[matterEmbers];
    uint slot = tag & (MATTER_EMBER_SLOTS - 1u);

    for(uint probe = 0u; probe < MATTER_EMBER_PROBES; ++probe)
    {
        const uint address = MATTER_EMBER_CLUSTERS + slot * MATTER_EMBER_STRIDE;
        uint previous;
        embers.InterlockedCompareExchange(address, 0u, tag, previous);

        if(previous == 0u || previous == tag)
        {
            if(previous == 0u)
            {
                embers.Store3(address + 4u, asuint(cell));
                embers.InterlockedAdd(MATTER_EMBER_WORD_CLUSTERS * 4u, 1u);
            }

            const float3 offset = saturate(world - float3(cell)) * MATTER_EMBER_OFFSET_STEPS;
            embers.InterlockedAdd(address + 16u, 1u);
            embers.InterlockedAdd(address + 20u, units.r);
            embers.InterlockedAdd(address + 24u, units.g);
            embers.InterlockedAdd(address + 28u, units.b);
            embers.InterlockedAdd(address + 32u, uint(offset.x));
            embers.InterlockedAdd(address + 36u, uint(offset.y));
            embers.InterlockedAdd(address + 40u, uint(offset.z));
            embers.InterlockedAdd(address + 44u, uint(dot(offset, offset)));
            return;
        }

        slot = (slot + 1u) & (MATTER_EMBER_SLOTS - 1u);
    }

    embers.InterlockedAdd(MATTER_EMBER_WORD_DROPPED * 4u, 1u);
}

groupshared uint matterEmberHistogram[MATTER_EMBER_BINS];
groupshared uint matterEmberScan[1024];
groupshared uint matterEmberThreshold;
groupshared uint matterEmberQuota;
groupshared uint matterEmberSelected;

uint MatterEmberBin(float candela)
{
    return uint(clamp(floor((log2(max(candela, 1.0e-30f)) + 20.0f) * 4.0f), 0.0f, float(MATTER_EMBER_BINS - 1u)));
}

void MatterEmberStoreZero(RWByteAddressBuffer records, uint light)
{
    const uint address = light * MATTER_EMBER_RECORD_BYTES;
    records.Store4(address, uint4(0u, 0u, 0u, 0u));
    records.Store4(address + 16u, uint4(0u, asuint(-1.0f), 0u, 0u));
    records.Store4(address + 32u, uint4(0u, 0u, 0u, 0u));
    records.Store4(address + 48u, uint4(asuint(1.0f), 0u, 0u, MATTER_EMBER_MARKER));
}

// CSMatterEmberSelect: Dispatch(1); 1024 threads, 4 hash slots each.
[numthreads(1024, 1, 1)]
void CSMatterEmberSelect(uint3 thread : SV_GroupThreadID)
{
    RWByteAddressBuffer embers = ResourceDescriptorHeap[matterEmbers];
    RWByteAddressBuffer records = ResourceDescriptorHeap[matterRoot.x];
    const uint lights = min(matterEmberLights, 128u);

    if(thread.x < MATTER_EMBER_BINS)
    {
        matterEmberHistogram[thread.x] = 0u;
    }

    GroupMemoryBarrierWithGroupSync();

    // Each slot's bin (MATTER_EMBER_BINS: empty).
    uint bins[4];

    for(uint k = 0u; k < 4u; ++k)
    {
        const uint address = MATTER_EMBER_CLUSTERS + (thread.x * 4u + k) * MATTER_EMBER_STRIDE;
        bins[k] = MATTER_EMBER_BINS;

        if(embers.Load(address) != 0u)
        {
            const float3 candela = float3(embers.Load3(address + 20u)) * MATTER_EMBER_INTENSITY_UNIT;
            bins[k] = MatterEmberBin(MatterEmberLuminance(candela));
            InterlockedAdd(matterEmberHistogram[bins[k]], 1u);
        }
    }

    GroupMemoryBarrierWithGroupSync();

    // The threshold bin: every cluster above it is taken, and `quota` of the clusters in it (in slot order). Fewer clusters than lights:
    // all of them (threshold 0, quota the whole bin).
    if(thread.x == 0u)
    {
        uint above = 0u;
        uint threshold = 0u;
        uint quota = matterEmberHistogram[0];

        for(int bin = int(MATTER_EMBER_BINS) - 1; bin >= 0; --bin)
        {
            const uint count = matterEmberHistogram[bin];

            if(above + count >= lights)
            {
                threshold = uint(bin);
                quota = lights - above;
                break;
            }

            above += count;
        }

        matterEmberThreshold = threshold;
        matterEmberQuota = quota;
    }

    GroupMemoryBarrierWithGroupSync();

    // Per thread: its slots above the threshold (low 16 bits) and in it (high 16 bits), then the exclusive scan over the threads.
    uint aboveCount = 0u;
    uint tieCount = 0u;

    for(uint k = 0u; k < 4u; ++k)
    {
        aboveCount += bins[k] != MATTER_EMBER_BINS && bins[k] > matterEmberThreshold ? 1u : 0u;
        tieCount += bins[k] == matterEmberThreshold ? 1u : 0u;
    }

    const uint packed = aboveCount | (tieCount << 16u);
    matterEmberScan[thread.x] = packed;
    GroupMemoryBarrierWithGroupSync();

    for(uint step = 1u; step < 1024u; step <<= 1u)
    {
        const uint value = thread.x >= step ? matterEmberScan[thread.x - step] : 0u;
        GroupMemoryBarrierWithGroupSync();
        matterEmberScan[thread.x] += value;
        GroupMemoryBarrierWithGroupSync();
    }

    const uint exclusive = matterEmberScan[thread.x] - packed;
    uint aboveBefore = exclusive & 0xFFFFu;
    uint tieBefore = exclusive >> 16u;

    for(uint k = 0u; k < 4u; ++k)
    {
        const uint bin = bins[k];

        if(bin == MATTER_EMBER_BINS || bin < matterEmberThreshold)
        {
            continue;
        }

        const bool tie = bin == matterEmberThreshold;
        const bool selected = !tie || tieBefore < matterEmberQuota;
        const uint place = aboveBefore + min(tieBefore, matterEmberQuota);
        aboveBefore += tie ? 0u : 1u;
        tieBefore += tie ? 1u : 0u;

        if(!selected || place >= lights)
        {
            continue;
        }

        const uint address = MATTER_EMBER_CLUSTERS + (thread.x * 4u + k) * MATTER_EMBER_STRIDE;
        const int3 cell = asint(embers.Load3(address + 4u));
        const float count = float(max(embers.Load(address + 16u), 1u));
        const float3 candela = float3(embers.Load3(address + 20u)) * MATTER_EMBER_INTENSITY_UNIT;
        const float3 mean = float3(embers.Load3(address + 32u)) / (count * MATTER_EMBER_OFFSET_STEPS);
        const float meanSquare = float(embers.Load(address + 44u)) / (count * MATTER_EMBER_OFFSET_STEPS * MATTER_EMBER_OFFSET_STEPS);
        // The cluster's extent: 1.5 standard deviations of its particles about their mean.
        const float radius = clamp(1.5f * sqrt(max(meanSquare - dot(mean, mean), 0.0f)), MATTER_EMBER_MINIMUM_RADIUS,
            MATTER_EMBER_MAXIMUM_RADIUS);
        const float luminous = MatterEmberLuminance(candela);
        const float range = clamp(sqrt(max(luminous, 0.0f) / MATTER_EMBER_CUTOFF_LUX), radius + MATTER_EMBER_MINIMUM_REACH,
            MATTER_EMBER_MAXIMUM_RANGE);
        const float3 position = float3(cell) + mean;
        const float3 radiance = candela * matterEmissionScale;
        const uint record = place * MATTER_EMBER_RECORD_BYTES;
        records.Store4(record, uint4(asuint(position), 0u));
        records.Store4(record + 16u, uint4(0u, asuint(-1.0f), 0u, asuint(range)));
        records.Store4(record + 32u, uint4(asuint(radiance), 0u));
        records.Store4(record + 48u, uint4(asuint(1.0f), 0u, asuint(radius), MATTER_EMBER_MARKER));
    }

    if(thread.x == 0u)
    {
        const uint above = matterEmberScan[1023] & 0xFFFFu;
        matterEmberSelected = min(above + min(matterEmberScan[1023] >> 16u, matterEmberQuota), lights);
    }

    GroupMemoryBarrierWithGroupSync();

    for(uint light = matterEmberSelected + thread.x; light < lights; light += 1024u)
    {
        MatterEmberStoreZero(records, light);
    }

    // MP6 feedback 3: every record's padding.x holds the live count (the selected records come first), so RTXDI's uniform local
    // candidates leave the empty slots out (RtxdiApplicationBridge.hlsli RtxdiBridgeSampleLocalLightsSkippingEmbers).
    AllMemoryBarrierWithGroupSync();

    for(uint slot = thread.x; slot < lights; slot += 1024u)
    {
        records.Store(slot * MATTER_EMBER_RECORD_BYTES + 52u, matterEmberSelected);
    }

    if(thread.x == 0u)
    {
        embers.Store(MATTER_EMBER_WORD_SELECTED * 4u, matterEmberSelected);
    }
}
