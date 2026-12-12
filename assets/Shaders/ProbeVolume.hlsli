#ifndef ENGINE_PROBE_VOLUME
#define ENGINE_PROBE_VOLUME

// Ray Tracing mode L3b (R-26, D4; Majercik et al. 2019 "Dynamic Diffuse Global Illumination with Ray-Traced Irradiance
// Fields", NVIDIA RTXGI): a camera-centred grid of irradiance probes in world-aligned cells. Each probe stores its
// cosine-weighted incoming radiance (octahedral, 6 x 6 texels + border) and the mean and mean square distance to what its
// rays hit (14 x 14 + border) to reject probes behind walls. ProbeVolume.hlsl updates a share of the probes each frame from
// rays shaded with the shadow maps and the previous probes, so bounces accumulate over frames. Readers take one descriptor:
// the volume's data buffer (ProbeVolume.h):
//   0: int3 grid minimum (world probe coordinates), float spacing (m)
//  16: uint3 counts, uint irradiance SRV
//  32: uint depth SRV, uint slot-coordinate SRV, uint valid (0: no volume this frame), uint generation
// A probe at world coordinate c (position c x spacing) lives in slot c mod counts; its slot record (32 bytes: int3 c, frames
// since it was reset, the volume's generation) says whether the slot holds it yet. The generation (new with every creation of
// the volume's resources) makes the uninitialized records of a new buffer read as empty without clearing them.

static const uint ProbeIrradianceInterior = 6u;
static const uint ProbeIrradianceTexels = 8u;
static const uint ProbeDepthInterior = 14u;
static const uint ProbeDepthTexels = 16u;
static const uint ProbeSlotRecordBytes = 32u;

struct ProbeVolumeHeader
{
    int3 gridMin;
    float spacing;
    uint3 counts;
    uint irradianceIndex;
    uint depthIndex;
    uint coordIndex;
    uint valid;
    uint generation;
};

ProbeVolumeHeader ProbeVolumeLoadHeader(uint dataIndex)
{
    ByteAddressBuffer data = ResourceDescriptorHeap[dataIndex];
    const uint4 a = data.Load4(0u);
    const uint4 b = data.Load4(16u);
    const uint4 c = data.Load4(32u);
    ProbeVolumeHeader header;
    header.gridMin = int3(a.xyz);
    header.spacing = asfloat(a.w);
    header.counts = b.xyz;
    header.irradianceIndex = b.w;
    header.depthIndex = c.x;
    header.coordIndex = c.y;
    header.valid = c.z;
    header.generation = c.w;
    return header;
}

float2 ProbeSignNotZero(float2 value)
{
    return float2(value.x >= 0.0f ? 1.0f : -1.0f, value.y >= 0.0f ? 1.0f : -1.0f);
}

// Octahedral mapping of a unit direction to [-1, 1]^2 and back.
float2 ProbeOctahedralEncode(float3 direction)
{
    const float l1 = abs(direction.x) + abs(direction.y) + abs(direction.z);
    float2 uv = direction.xy / max(l1, 1.0e-8f);

    if(direction.z < 0.0f)
    {
        uv = (1.0f - abs(uv.yx)) * ProbeSignNotZero(uv);
    }

    return uv;
}

float3 ProbeOctahedralDecode(float2 uv)
{
    float3 direction = float3(uv, 1.0f - abs(uv.x) - abs(uv.y));

    if(direction.z < 0.0f)
    {
        direction.xy = (1.0f - abs(direction.yx)) * ProbeSignNotZero(direction.xy);
    }

    return normalize(direction);
}

// The slot of a world probe coordinate.
uint3 ProbeSlot(int3 world, uint3 counts)
{
    const int3 count = int3(counts);
    return uint3(((world % count) + count) % count);
}

uint ProbeSlotIndex(uint3 slot, uint3 counts)
{
    return slot.x + counts.x * (slot.y + counts.y * slot.z);
}

// The top-left texel of a slot's tile in a probe texture of tileTexels per probe: columns x + y * countX, rows z.
uint2 ProbeTileOrigin(uint3 slot, uint3 counts, uint tileTexels)
{
    return uint2((slot.x + slot.y * counts.x) * tileTexels, slot.z * tileTexels);
}

// The texture uv of a direction in a slot's tile.
float2 ProbeTextureUV(uint3 slot, uint3 counts, uint tileTexels, uint interior, float3 direction, float2 textureSize)
{
    const float2 octahedral = ProbeOctahedralEncode(direction) * 0.5f + 0.5f;
    const float2 texel = float2(ProbeTileOrigin(slot, counts, tileTexels)) + 1.0f + octahedral * float(interior);
    return texel / textureSize;
}

// The irradiance (E, W/m² in render units) arriving at a surface from the probes around it, and how much of the result the
// probes cover (0 outside the volume or with no valid probe; the caller fills the rest from the unoccluded sky irradiance).
// incoming: the direction the surface was reached from (a ray's direction, or the camera's view direction).
float4 ProbeVolumeIrradiance(uint dataIndex, SamplerState linearClamp, float3 position, float3 normal, float3 incoming)
{
    if(dataIndex == 0xFFFFFFFFu)
    {
        return 0.0f;
    }

    const ProbeVolumeHeader header = ProbeVolumeLoadHeader(dataIndex);

    if(header.valid == 0u)
    {
        return 0.0f;
    }

    // RTXGI's surface bias: along the normal and back towards the viewer, scaled by the spacing.
    const float3 bias = (normal * 0.2f - incoming * 0.8f) * (0.75f * header.spacing) * 0.3f;
    const float3 biased = position + bias;
    const float3 gridPosition = biased / header.spacing;
    const int3 base = int3(floor(gridPosition));
    const float3 alpha = saturate(gridPosition - float3(base));
    const int3 gridMax = header.gridMin + int3(header.counts) - 1;

    // Outside the grid (with one cell of fade at the edges): no coverage.
    const float3 inside = min(gridPosition - float3(header.gridMin), float3(gridMax) - gridPosition);
    const float coverage = saturate(min(inside.x, min(inside.y, inside.z)));

    if(coverage <= 0.0f)
    {
        return 0.0f;
    }

    Texture2D<float4> irradianceTexture = ResourceDescriptorHeap[header.irradianceIndex];
    Texture2D<float2> depthTexture = ResourceDescriptorHeap[header.depthIndex];
    ByteAddressBuffer coords = ResourceDescriptorHeap[header.coordIndex];
    float2 irradianceSize;
    float2 depthSize;
    irradianceTexture.GetDimensions(irradianceSize.x, irradianceSize.y);
    depthTexture.GetDimensions(depthSize.x, depthSize.y);
    float3 sum = 0.0f;
    float weightSum = 0.0f;

    [unroll]
    for(uint corner = 0u; corner < 8u; ++corner)
    {
        const int3 offset = int3(corner & 1u, (corner >> 1u) & 1u, (corner >> 2u) & 1u);
        const int3 world = clamp(base + offset, header.gridMin, gridMax);
        const uint3 slot = ProbeSlot(world, header.counts);

        // A slot that does not hold this probe yet (the grid just moved there) or was never traced.
        const uint slotOffset = ProbeSlotIndex(slot, header.counts) * ProbeSlotRecordBytes;
        const int4 stored = asint(coords.Load4(slotOffset));

        if(any(stored.xyz != world) || stored.w <= 0 || coords.Load(slotOffset + 16u) != header.generation)
        {
            continue;
        }

        const float3 probePosition = float3(world) * header.spacing;
        const float3 toProbe = probePosition - position;
        const float3 biasedToProbe = probePosition - biased;
        const float distance = length(biasedToProbe);
        const float3 biasedDirection = biasedToProbe / max(distance, 1.0e-4f);
        const float3 trilinear3 = lerp(1.0f - alpha, alpha, float3(offset));
        const float trilinear = max(0.001f, trilinear3.x * trilinear3.y * trilinear3.z);

        // Smooth backface test.
        const float wrap = (dot(normalize(toProbe + 1.0e-6f), normal) + 1.0f) * 0.5f;
        float weight = wrap * wrap + 0.2f;

        // Chebyshev visibility from the probe's distance moments towards the surface.
        const float2 moments = depthTexture.SampleLevel(linearClamp,
            ProbeTextureUV(slot, header.counts, ProbeDepthTexels, ProbeDepthInterior, -biasedDirection, depthSize), 0.0f);
        const float variance = abs(moments.x * moments.x - moments.y);
        float chebyshev = 1.0f;

        if(distance > moments.x)
        {
            const float difference = distance - moments.x;
            chebyshev = variance / (variance + difference * difference);
            chebyshev = max(chebyshev * chebyshev * chebyshev, 0.0f);
        }

        weight *= max(0.05f, chebyshev);
        weight = max(1.0e-6f, weight);

        // Crush tiny weights (light leaking through thin walls).
        const float crush = 0.2f;

        if(weight < crush)
        {
            weight *= weight * weight / (crush * crush);
        }

        weight *= trilinear;
        const float3 stored3 = irradianceTexture.SampleLevel(linearClamp,
            ProbeTextureUV(slot, header.counts, ProbeIrradianceTexels, ProbeIrradianceInterior, normal, irradianceSize),
            0.0f).rgb;
        sum += stored3 * weight;
        weightSum += weight;
    }

    if(!(weightSum > 0.0f))
    {
        return 0.0f;
    }

    // Stored: the cosine-weighted mean radiance (E / pi).
    return float4(PI * sum / weightSum, coverage);
}

#endif
