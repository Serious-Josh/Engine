#ifndef ENGINE_DISPLACEMENT_COMMON_HLSLI
#define ENGINE_DISPLACEMENT_COMMON_HLSLI

// Close-range displacement, GPU side: the records the patch selection (DisplacementSelect.hlsl) and the mesh shaders
// (DisplacementMesh.hlsl) share. Their C++ twins are in src/Renderer/Displacement/DisplacementGPUData.h; keep both in step.

// The min/max height pyramid (HeightPyramidBuild.hlsl): (lowest, highest) of a block of the height texture.
float2 DisplacementPyramidTexel(uint pyramidIndex, uint level, uint x, uint y)
{
    Texture2D<float2> pyramid = ResourceDescriptorHeap[NonUniformResourceIndex(pyramidIndex)];
    return pyramid.Load(int3(x, y, level));
}

// One texel of the height texture's mip `level` (normalised height, first channel): the vertices' true heights.
float DisplacementHeightTexel(uint textureIndex, uint level, uint x, uint y)
{
    Texture2D<float> heights = ResourceDescriptorHeap[NonUniformResourceIndex(textureIndex)];
    return heights.Load(int3(x, y, level));
}

// Trilinear wrap (DisplacementPass binds PathTraceMaterialSampler(9) in every displacement pipeline).
SamplerState displacementHeightSampler : register(s9);

// The height texture filtered at the fractional mip `level` (normalised height, first channel): one hardware trilinear
// sample where DisplacementReliefAt's reference reads eight texels. The texture units filter the same inputs to the same
// bits in every stage, so the selection and the mesh shader still agree on every vertex (2026-12-10, patch 16).
float DisplacementSampleHeight(uint textureIndex, float2 uv, float level)
{
    Texture2D<float> heights = ResourceDescriptorHeap[NonUniformResourceIndex(textureIndex)];
    return heights.SampleLevel(displacementHeightSampler, uv, level);
}

#define DISPLACEMENT_HARDWARE_HEIGHTS
#include "DisplacementEvaluate.hlsli"

// One displaced draw (a submesh of an object with a displaced material), per frame.
struct DisplacementDraw
{
    float4 transform[3];
    float4 previousTransform[3];

    float heightScale;
    float heightBias;
    float2 uvScale;

    float2 uvOffset;
    uint heightWidth;
    uint heightHeight;

    uint pyramidIndex;
    uint pyramidLevelCount;
    uint surfaceFlags;
    // The mesh's triangle records (DisplacementTriangleRecordBytes each, raw SRV).
    uint triangleBufferIndex;

    // The draw's corner height table: its first entry in the frame's corner buffer (one per welded vertex of the mesh).
    uint cornerBase;
    // The submesh's triangles in the mesh.
    uint firstTriangle;
    uint triangleCount;
    // The first selection-init thread of this draw (prefix of triangle counts).
    uint firstInitThread;

    // DisplacementSurface::gateHeight, edgeScale, morphSlope.
    float gateHeight;
    float edgeScale;
    float morphSlope;
    // The height texture (SRV) and its mip count (DisplacementSurface::heightTextureIndex, heightLevelCount).
    uint heightTextureIndex;

    uint heightLevelCount;
    uint padding0;
    uint padding1;
    uint padding2;
};

static const uint DisplacementTriangleRecordBytes = 336u;
// The corner table: DisplacementCornerWords uints per welded vertex. Word 0 fade flags; words 1-4 the height of each of
// the corner's sectors (the highest offer of the sector's triangles, DisplacementCornerHeight; order-preserving float bits,
// 0 = none); words 5-16 each sector's direction (written by every triangle of the sector, all with the same bits; 0 for
// none). A corner is drawn at the sum of its sectors' heights times their directions (CornerTableOffset), the same on
// every triangle around it. 17-19 spare.
static const uint DisplacementCornerFadeBit = 1u;
static const uint DisplacementCornerWords = 20u;
static const uint DisplacementCornerFlagsWord = 0u;
static const uint DisplacementCornerHeightWord = 1u;
static const uint DisplacementCornerDirectionWord = 5u;
static const uint DisplacementCornerSectors = 4u;

// Node and leaf records: 36 uints.
//   0 draw, 1 triangle (in the mesh), 2 depth, 3 the leaf's index among its draw's leaves of its kind,
//   4-9 the three corners' lattice coordinates (x, y; z = 2^24 - x - y),
//   10-33 the three corners' states (position, previous position, height, previous height),
//   34 the three corners' activities as 3 x 10-bit fractions (unused by the mesh shader today), 35 spare.
static const uint DisplacementNodeBytes = 144u;

// The counters buffer (raw, uints).
static const uint DisplacementCounterLeaves = 2u;
static const uint DisplacementCounterFlats = 3u;
static const uint DisplacementCounterDroppedNodes = 4u;
static const uint DisplacementCounterDroppedLeaves = 5u;
static const uint DisplacementCounterDroppedFlats = 6u;
static const uint DisplacementCounterDeepest = 7u;
static const uint DisplacementCounterCulledTriangles = 16u;
static const uint DisplacementCounterDrawn = 17u;             // Drawn triangles estimate (patches * 64 + flats).
static const uint DisplacementCounterDepthNodes = 32u;        // 32 + d: the nodes appended for the split pass of depth d.
static const uint DisplacementCounterDraws = 64u;              // Per draw: DisplacementCounterDrawStride uints.
static const uint DisplacementCounterDrawStride = 16u;
// Per draw: 0 leaf count, 1 flat count, 2 leaf base, 3 flat base, 4-6 patch DispatchMesh arguments, 8-10 flat
// DispatchMesh arguments.
static const uint DisplacementDrawLeafCount = 0u;
static const uint DisplacementDrawFlatCount = 1u;
static const uint DisplacementDrawLeafBase = 2u;
static const uint DisplacementDrawFlatBase = 3u;
static const uint DisplacementDrawPatchArguments = 4u;
static const uint DisplacementDrawFlatArguments = 8u;

// Flat leaves per mesh shader group.
static const uint DisplacementFlatsPerGroup = 32u;
// Mesh shader groups per dispatch row: DispatchMesh's x is at most 65535.
static const uint DisplacementGroupsPerRow = 65535u;

struct DisplacementNode
{
    uint draw;
    uint triangleIndex;
    uint depth;
    uint localIndex;
    uint3 corners[3];
    DisplacementVertexState states[3];
};

DisplacementField DisplacementFieldOf(float4 camera, float4 limits)
{
    DisplacementField field;
    field.cameraPosition = camera.xyz;
    field.focalPixels = camera.w;
    field.smallestEdgePixels = limits.x;
    field.geometryRangePixels = limits.y;
    field.errorThreshold = limits.z;
    return field;
}

uint DisplacementOrderedFloat(float value)
{
    const uint bits = asuint(value);
    return (bits & 0x80000000u) != 0u ? ~bits : (bits | 0x80000000u);
}

float DisplacementUnorderedFloat(uint value)
{
    return asfloat((value & 0x80000000u) != 0u ? (value & 0x7FFFFFFFu) : ~value);
}

DisplacementSurface DisplacementSurfaceOf(DisplacementDraw draw)
{
    DisplacementSurface surface;
    surface.heightScale = draw.heightScale;
    surface.heightBias = draw.heightBias;
    surface.uvScale = draw.uvScale;
    surface.uvOffset = draw.uvOffset;
    surface.heightWidth = draw.heightWidth;
    surface.heightHeight = draw.heightHeight;
    surface.pyramidIndex = draw.pyramidIndex;
    surface.pyramidLevelCount = draw.pyramidLevelCount;
    surface.flags = draw.surfaceFlags;
    surface.gateHeight = draw.gateHeight;
    surface.edgeScale = draw.edgeScale;
    surface.morphSlope = draw.morphSlope;
    surface.heightTextureIndex = draw.heightTextureIndex;
    surface.heightLevelCount = draw.heightLevelCount;
    surface.cornerBase = draw.cornerBase;
    return surface;
}

DisplacementTransform DisplacementTransformOf(float4 rows[3])
{
    DisplacementTransform transform;
    transform.row0 = rows[0];
    transform.row1 = rows[1];
    transform.row2 = rows[2];
    return transform;
}

// A triangle record (written by DisplacementMeshData.cpp):
//   0-2 position0, 3 uvExtent, 4-6 position1, 7 flags, 8-10 position2, 11 welded0, 12-14 direction0, 15 welded1,
//   16-18 direction1, 19 welded2, 20-22 direction2, 23 vertex0, 24-25 uv0, 26-27 uv1, 28-29 uv2, 30 vertex1,
//   31 vertex2, 32-43 otherUV[6], 44-46 otherExtent[3], 47 neighbourSine, 48-50 otherShortest[3], 51-53 otherLongest[3],
//   54-62 otherDirection at each edge's start, 63 shortest, 64 longest, 65-70 otherApex[3], 71 cornerSlots,
//   72-80 otherDirection at each edge's end, 81 sectorReach, 82-83 spare.
struct DisplacementTriangleRecord
{
    DisplacementTriangle base;
    uint3 welded;
    uint3 vertices;
    // The sine of the largest angle between the triangle's plane and an edge neighbour's (2 when some edge has no
    // neighbour, or a neighbour turns by more than 90 degrees): the back-face rule's silhouette margin (SelectInit).
    float neighbourSine;
};

DisplacementTriangleRecord DisplacementLoadTriangle(uint bufferIndex, uint baseTriangle)
{
    ByteAddressBuffer records = ResourceDescriptorHeap[NonUniformResourceIndex(bufferIndex)];
    const uint address = baseTriangle * DisplacementTriangleRecordBytes;
    const uint4 a = records.Load4(address);
    const uint4 b = records.Load4(address + 16u);
    const uint4 c = records.Load4(address + 32u);
    const uint4 d = records.Load4(address + 48u);
    const uint4 e = records.Load4(address + 64u);
    const uint4 f = records.Load4(address + 80u);
    const uint4 g = records.Load4(address + 96u);
    const uint4 h = records.Load4(address + 112u);
    const uint4 i = records.Load4(address + 128u);
    const uint4 j = records.Load4(address + 144u);
    const uint4 k = records.Load4(address + 160u);
    const uint4 l = records.Load4(address + 176u);
    const uint4 m = records.Load4(address + 192u);
    const uint4 n = records.Load4(address + 208u);
    const uint4 o = records.Load4(address + 224u);
    const uint4 p = records.Load4(address + 240u);
    const uint4 q = records.Load4(address + 256u);
    const uint4 r = records.Load4(address + 272u);
    const uint4 t = records.Load4(address + 288u);
    const uint4 u = records.Load4(address + 304u);
    const uint4 v = records.Load4(address + 320u);

    DisplacementTriangleRecord record;
    record.base.position[0] = asfloat(a.xyz);
    record.base.uvExtent = asfloat(a.w);
    record.base.position[1] = asfloat(b.xyz);
    record.base.flags = b.w;
    record.base.position[2] = asfloat(c.xyz);
    record.welded.x = c.w;
    record.base.welded[0] = c.w;
    record.base.direction[0] = asfloat(d.xyz);
    record.welded.y = d.w;
    record.base.welded[1] = d.w;
    record.base.direction[1] = asfloat(e.xyz);
    record.welded.z = e.w;
    record.base.welded[2] = e.w;
    record.base.direction[2] = asfloat(f.xyz);
    record.vertices.x = f.w;
    record.base.uv[0] = asfloat(g.xy);
    record.base.uv[1] = asfloat(g.zw);
    record.base.uv[2] = asfloat(h.xy);
    record.vertices.y = h.z;
    record.vertices.z = h.w;
    record.base.otherUV[0] = asfloat(i.xy);
    record.base.otherUV[1] = asfloat(i.zw);
    record.base.otherUV[2] = asfloat(j.xy);
    record.base.otherUV[3] = asfloat(j.zw);
    record.base.otherUV[4] = asfloat(k.xy);
    record.base.otherUV[5] = asfloat(k.zw);
    record.base.otherExtent[0] = asfloat(l.x);
    record.base.otherExtent[1] = asfloat(l.y);
    record.base.otherExtent[2] = asfloat(l.z);
    record.neighbourSine = asfloat(l.w);
    record.base.otherShortest[0] = asfloat(m.x);
    record.base.otherShortest[1] = asfloat(m.y);
    record.base.otherShortest[2] = asfloat(m.z);
    record.base.otherLongest[0] = asfloat(m.w);
    record.base.otherLongest[1] = asfloat(n.x);
    record.base.otherLongest[2] = asfloat(n.y);
    record.base.otherDirection[0] = asfloat(uint3(n.zw, o.x));
    record.base.otherDirection[2] = asfloat(o.yzw);
    record.base.otherDirection[4] = asfloat(p.xyz);
    record.base.shortest = asfloat(p.w);
    record.base.longest = asfloat(q.x);
    record.base.otherApex[0] = asfloat(q.yz);
    record.base.otherApex[1] = asfloat(uint2(q.w, r.x));
    record.base.otherApex[2] = asfloat(r.yz);
    record.base.cornerSlots = r.w;
    record.base.otherDirection[1] = asfloat(t.xyz);
    record.base.otherDirection[3] = asfloat(uint3(t.w, u.xy));
    record.base.otherDirection[5] = asfloat(uint3(u.zw, v.x));
    record.base.sectorReach = asfloat(v.y);
    return record;
}

// DISPLACEMENT_NODE_BUFFER: ByteAddressBuffer (an SRV index) by default; the selection reads through its UAVs.
#ifndef DISPLACEMENT_NODE_BUFFER
#define DISPLACEMENT_NODE_BUFFER ByteAddressBuffer
#endif

DisplacementNode DisplacementLoadNode(uint bufferIndex, uint index)
{
    DISPLACEMENT_NODE_BUFFER nodes = ResourceDescriptorHeap[bufferIndex];
    const uint address = index * DisplacementNodeBytes;
    const uint4 header = nodes.Load4(address);
    const uint4 cornersA = nodes.Load4(address + 16u);
    const uint2 cornersB = nodes.Load2(address + 32u);
    DisplacementNode node;
    node.draw = header.x;
    node.triangleIndex = header.y;
    node.depth = header.z;
    node.localIndex = header.w;
    node.corners[0] = DisplacementMakeCoordinates(cornersA.x, cornersA.y);
    node.corners[1] = DisplacementMakeCoordinates(cornersA.z, cornersA.w);
    node.corners[2] = DisplacementMakeCoordinates(cornersB.x, cornersB.y);

    [unroll]
    for(uint corner = 0u; corner < 3u; ++corner)
    {
        const uint stateAddress = address + 40u + corner * 32u;
        const uint4 first = nodes.Load4(stateAddress);
        const uint4 second = nodes.Load4(stateAddress + 16u);
        node.states[corner].position = asfloat(first.xyz);
        node.states[corner].previousPosition = float3(asfloat(first.w), asfloat(second.x), asfloat(second.y));
        node.states[corner].height = asfloat(second.z);
        node.states[corner].previousHeight = asfloat(second.w);
        node.states[corner].weight = 0.0f;
        node.states[corner].activity = 0.0f;
    }

    return node;
}

void DisplacementStoreNode(uint bufferIndex, uint index, DisplacementNode node)
{
    RWByteAddressBuffer nodes = ResourceDescriptorHeap[bufferIndex];
    const uint address = index * DisplacementNodeBytes;
    nodes.Store4(address, uint4(node.draw, node.triangleIndex, node.depth, node.localIndex));
    nodes.Store4(address + 16u, uint4(node.corners[0].x, node.corners[0].y, node.corners[1].x, node.corners[1].y));
    nodes.Store2(address + 32u, uint2(node.corners[2].x, node.corners[2].y));

    [unroll]
    for(uint corner = 0u; corner < 3u; ++corner)
    {
        const uint stateAddress = address + 40u + corner * 32u;
        const DisplacementVertexState state = node.states[corner];
        nodes.Store4(stateAddress, uint4(asuint(state.position), asuint(state.previousPosition.x)));
        nodes.Store4(stateAddress + 16u, uint4(asuint(state.previousPosition.y), asuint(state.previousPosition.z),
            asuint(state.height), asuint(state.previousHeight)));
    }
}

#endif
