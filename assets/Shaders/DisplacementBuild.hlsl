// Close-range displacement: the static ray tracing mesh (Close_Range_Displacement_Design.md §5.10, build/disp/PROGRESS.md
// "Phase 3 plan"). DisplacementSelect.hlsl's kernels, compiled with DISPLACEMENT_STATIC_FIELD, select the patch trees of a
// mesh's displaced submeshes in object space with a camera-independent field; these kernels then write the selected
// leaves into the ray tracing mesh, exactly as DisplacementMesh.hlsl would draw them:
//   BuildEmitPatches: one patch leaf per group, 45 vertices and 64 triangles (collapsed ones degenerate);
//   BuildEmitFlats:   one flat leaf per thread, 3 vertices and 1 triangle.
// The mesh's vertices are 32 bytes: a PackedVertex (Vertex.h) and the height its point represents (g, the residual march's
// reference at a ray hit). Its first vertices and triangles are the base mesh's (uploaded by the renderer); the leaves
// follow. Triangles go to two index buffers: the instance record's and the acceleration structure's, which are the same
// here (the base triangles that leaves replace differ, and are written by the renderer).
#define DISPLACEMENT_STATIC_FIELD
#include "DisplacementCommon.hlsli"
#include "DisplacementPatchTable.hlsli"
#include "VertexPacking.hlsli"

cbuffer DisplacementBuildConstants : register(b0)
{
    // The static field (DisplacementFieldOf: x of fieldLimits is the finest edge in object units).
    float4 fieldCamera;
    float4 fieldLimits;

    // The selection's draw records (SRV), leaves and flats (SRVs).
    uint drawBufferIndex;
    uint leafBufferIndex;
    uint flatBufferIndex;
    uint baseVertexBufferIndex;

    // The ray tracing mesh's buffers (raw UAVs): vertices, the two index buffers, the material slot per triangle.
    uint vertexBufferIndex;
    uint recordIndexBufferIndex;
    uint structureIndexBufferIndex;
    uint slotBufferIndex;

    uint baseVertexCount;
    uint baseTriangleCount;
    uint leafCount;
    uint flatCount;

    // The material slot of each draw (submesh), four per element.
    uint4 drawSlots[4];

    // The selection's corner table (SRV; DisplacementCornerTable.hlsli).
    uint cornerBufferIndex;
    uint buildPadding0;
    uint buildPadding1;
    uint buildPadding2;
}

#include "DisplacementCornerTable.hlsli"

static const uint DisplacementBuildVertexBytes = 32u;
static const uint DisplacementBuildPatchVertices = 45u;
static const uint DisplacementBuildPatchTriangles = 64u;

static const DisplacementField field = DisplacementFieldOf(fieldCamera, fieldLimits);

uint DrawSlot(uint draw)
{
    return drawSlots[draw >> 2u][draw & 3u];
}

// As Vertex.cpp's PackTangent: 16 and 15 bits, the bitangent's sign on top.
uint EncodeBuildTangent(float4 tangent)
{
    const float sum = abs(tangent.x) + abs(tangent.y) + abs(tangent.z);
    const uint sign = tangent.w < 0.0f ? 0x80000000u : 0u;

    if(!(sum > 0.0f))
    {
        return 0x8000u | sign;
    }

    const float3 direction = tangent.xyz / sum;
    const float2 outside = float2(direction.x >= 0.0f ? 1.0f - abs(direction.y) : abs(direction.y) - 1.0f,
        direction.y >= 0.0f ? 1.0f - abs(direction.x) : abs(direction.x) - 1.0f);
    const float2 octahedral = clamp(direction.z >= 0.0f ? direction.xy : outside, -1.0f, 1.0f);
    const int2 value = int2(round(octahedral * float2(32767.0f, 16383.0f)));
    return (asuint(value.x) & 0xFFFFu) | ((asuint(value.y) & 0x7FFFu) << 16u) | sign;
}

uint EncodeBuildNormal(float3 normal)
{
    return abs(normal.x) + abs(normal.y) + abs(normal.z) > 0.0f ? EncodeVertexNormal(normal) : 0x8000u;
}

// The authored frame at a base triangle's corners.
struct BuildCorner
{
    float3 normal;
    float4 tangent;
};

BuildCorner LoadBuildCorner(uint vertexId)
{
    ByteAddressBuffer vertices = ResourceDescriptorHeap[baseVertexBufferIndex];
    const uint4 first = vertices.Load4(vertexId * 28u);
    const uint3 second = vertices.Load3(vertexId * 28u + 16u);
    BuildCorner corner;
    corner.normal = DecodeVertexNormal(first.w);
    corner.tangent = DecodeVertexTangent(second.z);
    return corner;
}

void WriteBuildVertex(uint vertex, DisplacementTriangle base, BuildCorner corners[3], uint3 coordinates,
    DisplacementVertexState state)
{
    const float3 weights = float3(coordinates) * DisplacementLatticeUnit;
    const float3 normal = corners[0].normal * weights.x + corners[1].normal * weights.y + corners[2].normal * weights.z;
    const float3 tangent = corners[0].tangent.xyz * weights.x + corners[1].tangent.xyz * weights.y +
        corners[2].tangent.xyz * weights.z;
    const float2 uv = DisplacementInterpolate2(base.uv[0], base.uv[1], base.uv[2], coordinates);

    RWByteAddressBuffer vertices = ResourceDescriptorHeap[vertexBufferIndex];
    const uint address = vertex * DisplacementBuildVertexBytes;
    vertices.Store4(address, uint4(asuint(state.position), EncodeBuildNormal(normal)));
    vertices.Store4(address + 16u, uint4(asuint(uv), EncodeBuildTangent(float4(tangent, corners[0].tangent.w)),
        asuint(state.height)));
}

void WriteBuildTriangle(uint triangleIndex, uint3 indices, uint slot)
{
    RWByteAddressBuffer recordIndices = ResourceDescriptorHeap[recordIndexBufferIndex];
    RWByteAddressBuffer structureIndices = ResourceDescriptorHeap[structureIndexBufferIndex];
    RWByteAddressBuffer slots = ResourceDescriptorHeap[slotBufferIndex];
    recordIndices.Store3(triangleIndex * 12u, indices);
    structureIndices.Store3(triangleIndex * 12u, indices);
    slots.Store(triangleIndex * 4u, slot);
}

DisplacementDraw LoadBuildDraw(uint draw)
{
    StructuredBuffer<DisplacementDraw> draws = ResourceDescriptorHeap[drawBufferIndex];
    return draws[draw];
}

// --- Patch leaves -------------------------------------------------------------------------------------------------------

groupshared DisplacementVertexState buildStates[45];
groupshared uint3 buildCoordinates[45];
groupshared uint buildRemap[45];

[numthreads(64, 1, 1)]
void BuildEmitPatches(uint3 group : SV_GroupID, uint thread : SV_GroupThreadID)
{
    const uint leaf = group.x + group.y * DisplacementGroupsPerRow;

    // Uniform per group.
    if(leaf >= leafCount)
    {
        return;
    }

    const DisplacementNode node = DisplacementLoadNode(leafBufferIndex, leaf);
    const DisplacementDraw record = LoadBuildDraw(node.draw);
    const DisplacementTriangleRecord loaded = DisplacementLoadTriangle(record.triangleBufferIndex, node.triangleIndex);
    const DisplacementTriangle base = loaded.base;
    const DisplacementTransform transform = DisplacementTransformOf(record.transform);
    const DisplacementSurface surface = DisplacementSurfaceOf(record);

    if(thread < 3u)
    {
        buildCoordinates[thread] = node.corners[thread];
        buildStates[thread] = node.states[thread];
        buildStates[thread].activity = 1.0f;
    }

    if(thread < 45u)
    {
        buildRemap[thread] = thread;
    }

    GroupMemoryBarrierWithGroupSync();

    [unroll]
    for(uint level = 1u; level <= 3u; ++level)
    {
        const uint vertex = DisplacementPatchLevelStart[level] + thread;

        if(vertex < DisplacementPatchLevelStart[level + 1u])
        {
            const uint word = DisplacementPatchVertex[vertex];
            const uint parent0 = DisplacementPatchVertexParent0(word);
            const uint parent1 = DisplacementPatchVertexParent1(word);
            const uint3 coordinates = DisplacementPatchCoordinates(node.corners[0], node.corners[1], node.corners[2], word);
            buildCoordinates[vertex] = coordinates;
            buildStates[vertex] = DisplacementEvaluateVertex(field, field, transform, transform, surface, base, coordinates,
                buildStates[parent0], buildStates[parent1]);
        }

        GroupMemoryBarrierWithGroupSync();
    }

    if(thread < 3u)
    {
        const uint row = thread * 9u;
        const uint targets = DisplacementEdgeCollapse(buildStates[DisplacementPatchEdgeVertex[row + 1u]].activity,
            buildStates[DisplacementPatchEdgeVertex[row + 2u]].activity,
            buildStates[DisplacementPatchEdgeVertex[row + 3u]].activity,
            buildStates[DisplacementPatchEdgeVertex[row + 4u]].activity,
            buildStates[DisplacementPatchEdgeVertex[row + 5u]].activity,
            buildStates[DisplacementPatchEdgeVertex[row + 6u]].activity,
            buildStates[DisplacementPatchEdgeVertex[row + 7u]].activity);

        for(uint position = 1u; position < 8u; ++position)
        {
            buildRemap[DisplacementPatchEdgeVertex[row + position]] =
                DisplacementPatchEdgeVertex[row + ((targets >> (position * 4u)) & 0xFu)];
        }
    }

    GroupMemoryBarrierWithGroupSync();

    const uint firstVertex = baseVertexCount + leaf * DisplacementBuildPatchVertices;

    if(thread < 45u)
    {
        BuildCorner corners[3] = {LoadBuildCorner(loaded.vertices.x), LoadBuildCorner(loaded.vertices.y),
            LoadBuildCorner(loaded.vertices.z)};
        WriteBuildVertex(firstVertex + thread, base, corners, buildCoordinates[thread], buildStates[thread]);
    }

    // Every table triangle keeps its place; one the collapses removed is degenerate (never hit).
    const uint word = DisplacementPatchTriangle[thread];
    const uint3 drawn = uint3(buildRemap[word & 0xFFu], buildRemap[(word >> 8u) & 0xFFu], buildRemap[(word >> 16u) & 0xFFu]);
    const bool kept = drawn.x != drawn.y && drawn.y != drawn.z && drawn.z != drawn.x;
    WriteBuildTriangle(baseTriangleCount + leaf * DisplacementBuildPatchTriangles + thread,
        kept ? drawn + firstVertex : uint3(firstVertex, firstVertex, firstVertex), DrawSlot(node.draw));
}

// --- Flat leaves --------------------------------------------------------------------------------------------------------

[numthreads(64, 1, 1)]
void BuildEmitFlats(uint3 dispatch : SV_DispatchThreadID)
{
    const uint flat = dispatch.x;

    if(flat >= flatCount)
    {
        return;
    }

    const DisplacementNode node = DisplacementLoadNode(flatBufferIndex, flat);
    const DisplacementDraw record = LoadBuildDraw(node.draw);
    const DisplacementTriangleRecord loaded = DisplacementLoadTriangle(record.triangleBufferIndex, node.triangleIndex);
    BuildCorner corners[3] = {LoadBuildCorner(loaded.vertices.x), LoadBuildCorner(loaded.vertices.y),
        LoadBuildCorner(loaded.vertices.z)};
    const uint firstVertex = baseVertexCount + leafCount * DisplacementBuildPatchVertices + flat * 3u;

    [unroll]
    for(uint corner = 0u; corner < 3u; ++corner)
    {
        WriteBuildVertex(firstVertex + corner, loaded.base, corners, node.corners[corner], node.states[corner]);
    }

    WriteBuildTriangle(baseTriangleCount + leafCount * DisplacementBuildPatchTriangles + flat,
        uint3(firstVertex, firstVertex + 1u, firstVertex + 2u), DrawSlot(node.draw));
}
