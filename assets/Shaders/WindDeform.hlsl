// Foliage wind (build/wind/RC_Brief.md): one wind pose's vertices for this frame (WindPass.cpp). A pose is a copy of a
// source mesh's vertices that the wind bends: foliage bends above its base, its branches bob and its leaves flutter; cloth
// ripples away from its fixed side. Everything here is in the source mesh's own space, so a pose is shared by every instance
// of that mesh (their whole-plant sway is their transform's, RenderSlotTable's wind sway). The vertices a frame ago are kept
// for exact motion vectors, and a source's level morph moves with its leaves (MeshLevelBlend.hlsli then stays affine:
// morphing the moved point about the moved centre moves the morphed point by the same offset).
#include "VertexPacking.hlsli"

cbuffer WindDeformConstants : register(b0)
{
    // Raw SRVs of the source: PackedVertexes, the RGBA8 wind stream (MeshWind.h) and the level morph (or 0xFFFFFFFF).
    uint sourceVertices;
    uint windStream;
    uint sourceMorph;
    uint vertexCount;
    // Raw UAVs of the pose: its PackedVertexes, their positions a frame ago, its level morph (or 0xFFFFFFFF).
    uint targetVertices;
    uint targetPrevious;
    uint targetMorph;
    // MeshWindProfile: 1 foliage, 2 cloth ripple, 4 thread (a Thread Set cell).
    uint profile;
    // The wind clock (seconds), the pose's wind strength (wind speed over 10 m/s, at most 2) over the mesh's stiffness, the
    // most any vertex may move (MeshWind::Reach), and 1 where the pose has no positions of the frame before.
    float time;
    float strength;
    float reach;
    uint first;
    // Foliage: the plant's base (the centre of its bottom) and its height. Cloth: the fixed side's position along the
    // direction across the cloth (`across`, below) and the cloth's size along it.
    float3 frameBase;
    float frameHeight;
    // Foliage: the pose's own sway direction (horizontal, unit). Cloth: the unit direction away from the fixed side.
    float3 direction;
    // The pose's own phase (radians): poses of one mesh move out of step.
    float phase;
    // Cloth: the side the ripple's displacement leans to, so both faces of a two-sided cloth move together.
    float3 side;
    // Threads: the cell's minimum-width record per vertex (its outward direction and the tube's radius; raw SRV), for the
    // roll about the tube's centre line, or 0xFFFFFFFF.
    uint widening;
    // Foliage: the mesh's strengths (MeshWindParameters): the whole plant's bend, its branches' bob, its leaves' flutter.
    float bendStrength;
    float branchStrength;
    float flutterStrength;
    // Foliage: the plant's motion by its size and trunk (WindSway's PlantMotion): its trunk's frequency (Hz) and how far it
    // bends against a reference tree, its branches' frequency (Hz) and their bob as a share of its height per unit of strength.
    float trunkHertz;
    float rigidity;
    float branchHertz;
    float branchAmplitude;
    float padding;
}

// Threads (profile 4): per span of the cell, this frame (WindSway::UpdateThreads), 96 bytes: the three modes' displacements
// (its own space; the first with the roll in radians), the span's flags (1: the start is a free tip, 2: the end is), the
// span's axis, and the strand's offset from its bundle's centre line at mid-span with the bundle's winding (radians). Other
// poses bind something here they never read.
ByteAddressBuffer threadAmplitudes : register(t0);

static const float TwoPi = 6.28318530718f;

float4 UnpackWind(uint value)
{
    return float4(value & 0xFFu, (value >> 8u) & 0xFFu, (value >> 16u) & 0xFFu, value >> 24u) / 255.0f;
}

// As Vertex.cpp's PackTangent: octahedral, 16 and 15 bits, and the bitangent's sign in the top bit.
uint EncodeVertexTangent(float3 tangent, float sign)
{
    const float3 direction = tangent / (abs(tangent.x) + abs(tangent.y) + abs(tangent.z));
    const float2 outside = float2(direction.x >= 0.0f ? 1.0f - abs(direction.y) : abs(direction.y) - 1.0f,
        direction.y >= 0.0f ? 1.0f - abs(direction.x) : abs(direction.x) - 1.0f);
    const float2 octahedral = clamp(direction.z >= 0.0f ? direction.xy : outside, -1.0f, 1.0f);
    const int2 value = int2(round(octahedral * float2(32767.0f, 16383.0f)));
    return (asuint(value.x) & 0xFFFFu) | ((asuint(value.y) & 0x7FFFu) << 16u) | (sign < 0.0f ? 0x80000000u : 0u);
}

// Foliage: the plant bends along the pose's direction, more towards its top (height squared); branches away from the
// trunk bob, in step along each branch (the phase follows position); leaves flutter along their normals. Only the
// position moves: leaf normals stay, which keeps the lighting calm. The rates never depend on the wind's strength: a
// promoted plant's strength changes every frame, and a rate times the wind clock would jump its phase.
float3 FoliageOffset(float3 rest, float3 normal, float4 wind)
{
    const float height = max(frameHeight, 0.1f);
    const float up = saturate((rest.y - frameBase.y) / height);

    // The whole plant: slow, at its trunk's frequency, as far as its trunk lets it.
    const float trunkTime = time * TwoPi * trunkHertz + phase;
    const float trunk = (sin(trunkTime) + 0.35f * sin(2.37f * trunkTime + 1.3f)) * 0.012f * height * strength * up * up *
        bendStrength * rigidity;
    float3 offset = direction * trunk;

    // Branches: out from the plant's axis (by position, so a split plant's parts bob together), weighted by the stream's
    // red (the import's bend weight), bobbing up and down and a little sideways.
    const float2 radial = rest.xz - frameBase.xz;
    const float radius = length(radial);
    const float spread = saturate(radius / (0.45f * height));
    const float branchPhase = dot(rest - frameBase, float3(0.37f, 0.21f, 0.29f)) * TwoPi / max(0.35f * height, 0.1f);
    const float branchTime = time * TwoPi * branchHertz + branchPhase + 1.7f * phase;
    const float branchSway = sin(branchTime) + 0.3f * sin(1.71f * branchTime + 0.9f);
    const float bob = branchSway * branchAmplitude * height * strength * wind.r * spread * (0.3f + 0.7f * up) * branchStrength;
    const float2 outward = radius > 1.0e-4f ? radial / radius : float2(0.0f, 0.0f);
    offset += float3(outward.x * 0.3f * bob, bob, outward.y * 0.3f * bob);

    // Leaves: fast, each piece at its own phase (the stream's blue), more the further a vertex is from where its piece is
    // attached (the stream's green). By leaf size, not the plant's: as lively on a big tree, and stronger with the wind.
    const float leafTime = time * TwoPi * 3.4f * (0.8f + 0.4f * wind.b) + TwoPi * wind.b + phase;
    const float flutter = 0.6f * sin(leafTime) + 0.4f * sin(1.93f * leafTime + 2.1f);
    offset += normal * flutter * 0.03f * wind.g * saturate(strength) * flutterStrength;

    return offset;
}

// Cloth: travelling waves away from the fixed side, weighted by the stream's red (0 at the fixed side). The displacement
// is along the normal turned to `side`; the normal tilts with the wave's slope.
float3 ClothOffset(float3 rest, inout float3 normal, inout float3 tangent, float4 wind)
{
    const float size = max(frameHeight, 0.01f);
    const float across = wind.a;
    const float gentle = min(strength, 1.5f);
    const float amplitude = 0.05f * size * gentle * wind.r;
    const float waves = TwoPi * 1.3f;
    const float waveTime = time * TwoPi * (0.8f + 1.2f * saturate(gentle)) + phase;
    const float longWave = waves * across - waveTime;
    const float shortWave = 2.1f * waves * across - 1.7f * waveTime + 0.8f;
    const float height = (0.6f * sin(longWave) + 0.4f * sin(shortWave)) * amplitude;
    const float slope = (0.6f * waves * cos(longWave) + 0.4f * 2.1f * waves * cos(shortWave)) * amplitude / size;
    const float lean = dot(normal, side) < 0.0f ? -1.0f : 1.0f;

    const float3 tilted = normal - lean * slope * direction;
    const float lengthSquared = dot(tilted, tilted);

    if(lengthSquared > 1.0e-12f && dot(normal, normal) > 0.0f)
    {
        normal = tilted * rsqrt(lengthSquared);
        const float3 projected = tangent - normal * dot(tangent, normal);
        const float tangentLength = dot(projected, projected);
        tangent = tangentLength > 1.0e-12f ? projected * rsqrt(tangentLength) : tangent;
    }

    return lean * normal * height;
}

// Threads: the vertex moves with its span's modes at how far along the span it is (the stream: span << 16 | position); a
// held span's modes are the string's (half, one and one and a half waves), a free tip's swing from its hold. Every piece of a
// span, in whatever cell, reads the same span values, so cell cuts never crack. The tube rolls about its own centre line.
float3 ThreadOffset(uint value, uint vertex, inout float3 normal, inout float3 tangent)
{
    const uint span = value >> 16u;

    if(span == 0xFFFFu)
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    const float s = (float)(value & 0xFFFFu) / 65535.0f;
    const uint record = span * 96u;
    const float4 first = asfloat(threadAmplitudes.Load4(record));
    const uint4 second = threadAmplitudes.Load4(record + 16u);
    const float3 third = asfloat(threadAmplitudes.Load3(record + 32u));
    const float3 axis = asfloat(threadAmplitudes.Load3(record + 48u));
    const uint flags = second.w;
    const float Pi = 0.5f * TwoPi;
    float3 shape;

    if((flags & 3u) != 0u)
    {
        const float u = (flags & 2u) != 0u ? s : 1.0f - s;
        shape = float3(u, sin(0.75f * Pi * u), sin(1.25f * Pi * u));
    }
    else
    {
        shape = float3(sin(Pi * s), sin(2.0f * Pi * s), sin(3.0f * Pi * s));
    }

    float3 offset = first.xyz * shape.x + asfloat(second.xyz) * shape.y + third * shape.z;

    // Bundle winding: the strand turns about the bundle's centre line, most at mid-span (its offset from it tapers to the
    // pins), so a loose bundle winds and unwinds.
    const float4 bundle = asfloat(threadAmplitudes.Load4(record + 64u));

    if(bundle.w != 0.0f && (flags & 3u) == 0u)
    {
        const float taper = sin(Pi * s);
        const float3 across = bundle.xyz * taper;
        const float angle = bundle.w * taper;
        const float c = cos(angle);
        const float r = sin(angle);
        offset += (c - 1.0f) * across + r * cross(axis, across) + (1.0f - c) * dot(axis, across) * axis;
    }
    const float roll = first.w * shape.x;

    if(widening != 0xFFFFFFFFu && roll != 0.0f)
    {
        ByteAddressBuffer records = ResourceDescriptorHeap[widening];
        const float4 outward = asfloat(records.Load4(vertex * 16u));
        const float c = cos(roll);
        const float r = sin(roll);
        // Rodrigues about the axis: the vertex turns about the centre line, its normal and tangent with it.
        offset += outward.w * ((c - 1.0f) * outward.xyz + r * cross(axis, outward.xyz) +
            (1.0f - c) * dot(axis, outward.xyz) * axis);
        normal = normal * c + cross(axis, normal) * r + axis * dot(axis, normal) * (1.0f - c);
        tangent = tangent * c + cross(axis, tangent) * r + axis * dot(axis, tangent) * (1.0f - c);
    }

    return offset;
}

[numthreads(64, 1, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    const uint vertex = id.x;

    if(vertex >= vertexCount)
    {
        return;
    }

    ByteAddressBuffer source = ResourceDescriptorHeap[sourceVertices];
    const uint4 head = source.Load4(vertex * 28u);
    const uint3 tail = source.Load3(vertex * 28u + 16u);
    const float3 rest = asfloat(head.xyz);
    // A part of a plant without its own stream (a split tree's trunk or branches, adopted by its leaves' group): it bends
    // and bobs as a whole branch does (red 1), without leaves (green 0).
    uint windValue = 0xFF8000FFu;

    if(windStream != 0xFFFFFFFFu)
    {
        ByteAddressBuffer stream = ResourceDescriptorHeap[windStream];
        windValue = stream.Load(vertex * 4u);
    }

    const float4 wind = UnpackWind(windValue);
    float3 normal = DecodeVertexNormal(head.w);
    const float4 restTangent = DecodeVertexTangent(tail.z);
    float3 tangent = restTangent.xyz;
    uint normalBits = head.w;
    uint tangentBits = tail.z;
    float3 offset = float3(0.0f, 0.0f, 0.0f);

    if(profile == 1u)
    {
        offset = FoliageOffset(rest, normal, wind);
    }
    else if(profile == 2u || profile == 4u)
    {
        offset = profile == 2u ? ClothOffset(rest, normal, tangent, wind) : ThreadOffset(windValue, vertex, normal, tangent);

        // A direction of length 0 keeps its packed form (the -32768 marker).
        if(dot(normal, normal) > 0.0f)
        {
            normalBits = EncodeVertexNormal(normal);
        }

        if(dot(tangent, tangent) > 0.0f)
        {
            tangentBits = EncodeVertexTangent(tangent, restTangent.w);
        }
    }

    const float distance = length(offset);

    if(distance > reach)
    {
        offset *= reach / distance;
    }

    const float3 position = rest + offset;
    RWByteAddressBuffer target = ResourceDescriptorHeap[targetVertices];
    RWByteAddressBuffer previous = ResourceDescriptorHeap[targetPrevious];
    const float3 before = first != 0u ? position : asfloat(target.Load3(vertex * 28u));
    previous.Store3(vertex * 12u, asuint(before));
    target.Store4(vertex * 28u, uint4(asuint(position), normalBits));
    target.Store3(vertex * 28u + 16u, uint3(tail.xy, tangentBits));

    if(targetMorph != 0xFFFFFFFFu)
    {
        ByteAddressBuffer morph = ResourceDescriptorHeap[sourceMorph];
        RWByteAddressBuffer moved = ResourceDescriptorHeap[targetMorph];
        float4 record = asfloat(morph.Load4(vertex * 16u));
        record.xyz += offset;
        moved.Store4(vertex * 16u, asuint(record));
    }
}
