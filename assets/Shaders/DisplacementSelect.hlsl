// Close-range displacement: the per-frame patch selection (Close_Range_Displacement_Design.md §5.5, build/disp/PROGRESS.md
// "Implementation model"). Every displaced draw of the frame at once:
//   CornerClear, CornerHeights   each draw's corner height table (the relief at every welded base corner);
//   SelectInit                   one thread per base triangle: cull, corner states, then split / patch leaf / flat leaf;
//   SelectSplit                  one indirect dispatch per tree depth: split nodes into four, cull, classify (and the
//                                next depth's dispatch arguments, as its nodes are appended);
//   LeafPrefix                   per-draw leaf ranges and DispatchMesh arguments;
//   LeafScatter                  the leaves' indices in draw order.
// DisplacementMesh.hlsl then draws each draw's patch leaves (64 triangles) and flat leaves (one triangle).

// Every buffer the selection writes is read through its UAV.
#define DISPLACEMENT_NODE_BUFFER RWByteAddressBuffer
#include "DisplacementCommon.hlsli"
#include "HiZVisibility.hlsli"

cbuffer DisplacementFrame : register(b0)
{
    // The detail field now and a frame ago (DisplacementFieldOf): camera position and focal pixels, then T_px and A_geo.
    float4 fieldCamera;
    float4 fieldLimits;
    float4 previousFieldCamera;
    float4 previousFieldLimits;

    // World-space frustum planes (left, right, bottom, top, near, far): a point p is inside where dot(plane.xyz, p) +
    // plane.w >= 0.
    float4 frustumPlanes[6];

    // The current frame's depth pyramid (GeometryCulling's, first-pass depth), when hizValid.
    row_major float4x4 hizViewProjection;
    uint hizIndex;
    uint hizLevelCount;
    uint2 hizSize;
    uint4 hizLevels[16];
    uint hizValid;

    uint drawBufferIndex;
    uint drawCount;
    uint initThreadCount;

    uint nodeBufferIndex0;
    uint nodeBufferIndex1;
    uint leafBufferIndex;
    uint flatBufferIndex;

    uint counterBufferIndex;
    uint leafIndexBufferIndex;
    uint nodeCapacity;
    uint leafCapacity;

    uint flatCapacity;
    // The frame's corner height tables (raw UAV; each draw's starts at its cornerBase).
    uint cornerBufferIndex;
    // The indirect dispatch arguments (raw UAVs, renderer-initialised to (0, 1, 1, 0)): the split pass of depth d at d * 16
    // bytes of the first buffer for an even d, of the second for an odd one (a split pass writes the next depth's while its
    // own are read); the scatter at DisplacementScatterArgumentSlot * 16 of the first.
    uint argumentBufferIndex;
    uint oddArgumentBufferIndex;
}

cbuffer DisplacementPass : register(b1)
{
    // SelectSplit: the node list read (passDepth's parity; the other is written) and the depth.
    uint passList;
    uint passDepth;
    uint passPadding0;
    uint passPadding1;
}

#define DISPLACEMENT_CORNER_TABLE RWByteAddressBuffer
#include "DisplacementCornerTable.hlsli"

static const uint SelectGroupSize = 64u;
static const uint DisplacementScatterArgumentSlot = 24u;

static const DisplacementField field = DisplacementFieldOf(fieldCamera, fieldLimits);
static const DisplacementField previousField = DisplacementFieldOf(previousFieldCamera, previousFieldLimits);

uint NodeBufferIndex(uint list)
{
    return list == 0u ? nodeBufferIndex0 : nodeBufferIndex1;
}

DisplacementDraw LoadDraw(uint draw)
{
    StructuredBuffer<DisplacementDraw> draws = ResourceDescriptorHeap[drawBufferIndex];
    return draws[draw];
}

// The draw whose init threads hold `thread` (binary search over firstInitThread).
uint FindDraw(uint thread)
{
    StructuredBuffer<DisplacementDraw> draws = ResourceDescriptorHeap[drawBufferIndex];
    uint low = 0u;
    uint high = drawCount - 1u;

    [loop]
    while(low < high)
    {
        const uint middle = (low + high + 1u) / 2u;

        if(draws[middle].firstInitThread <= thread)
        {
            low = middle;
        }
        else
        {
            high = middle - 1u;
        }
    }

    return low;
}

// --- Corner heights ---------------------------------------------------------------------------------------------------

[numthreads(SelectGroupSize, 1, 1)]
void CornerClear(uint3 thread : SV_DispatchThreadID)
{
    if(thread.x >= initThreadCount * 3u)
    {
        return;
    }

    const uint draw = FindDraw(thread.x / 3u);
    const DisplacementDraw record = LoadDraw(draw);
    const uint baseTriangle = record.firstTriangle + thread.x / 3u - record.firstInitThread;
    const DisplacementTriangleRecord base = DisplacementLoadTriangle(record.triangleBufferIndex, baseTriangle);
    const uint corner = thread.x % 3u;
    const uint welded = corner == 0u ? base.welded.x : (corner == 1u ? base.welded.y : base.welded.z);
    RWByteAddressBuffer table = ResourceDescriptorHeap[cornerBufferIndex];
    const uint address = (record.cornerBase + welded) * DisplacementCornerWords * 4u;

    [unroll]
    for(uint word = 0u; word < DisplacementCornerWords; word += 2u)
    {
        table.Store2(address + word * 4u, uint2(0u, 0u));
    }
}

// Each triangle corner offers the relief at its own UV of the corner (DisplacementCornerHeight) to its sector (the faces
// of one plane around the welded corner; MeshDisplacementSectors), writes the sector's direction, and marks the corner
// faded when an edge of this triangle that ends there fades. A sector keeps the highest offer (offers differ only across
// UV seams), and every triangle around the corner draws it at the same point (CornerTableOffset).
[numthreads(SelectGroupSize, 1, 1)]
void CornerHeights(uint3 thread : SV_DispatchThreadID)
{
    if(thread.x >= initThreadCount * 3u)
    {
        return;
    }

    const uint draw = FindDraw(thread.x / 3u);
    const DisplacementDraw record = LoadDraw(draw);
    const DisplacementSurface surface = DisplacementSurfaceOf(record);
    const uint baseTriangle = record.firstTriangle + thread.x / 3u - record.firstInitThread;
    const DisplacementTriangleRecord base = DisplacementLoadTriangle(record.triangleBufferIndex, baseTriangle);
    const uint corner = thread.x % 3u;
    const uint welded = corner == 0u ? base.welded.x : (corner == 1u ? base.welded.y : base.welded.z);
    // The two edges at this corner: the one it starts (corner) and the one it ends (corner + 2).
    const uint previousEdge = (corner + 2u) % 3u;
    uint fadeMask = 0u;

    if((surface.flags & DisplacementFadeOpenEdges) != 0u)
    {
        fadeMask |= DisplacementEdgeOpenBit * 7u;
    }

    if((surface.flags & DisplacementFadeSeams) != 0u)
    {
        fadeMask |= DisplacementEdgeSeamBit * 7u;
    }

    const uint edgeBits = (1u << corner) | (1u << previousEdge);
    const bool faded = (base.base.flags & fadeMask & (edgeBits | (edgeBits << 3u))) != 0u;
    RWByteAddressBuffer table = ResourceDescriptorHeap[cornerBufferIndex];
    const uint address = (record.cornerBase + welded) * DisplacementCornerWords * 4u;
    const uint sector = DisplacementCornerSector(base.base, corner);
    uint ignored;

    if(faded)
    {
        table.InterlockedOr(address + DisplacementCornerFlagsWord * 4u, DisplacementCornerFadeBit, ignored);
    }

    const uint offer = DisplacementOrderedFloat(DisplacementCornerHeight(field, DisplacementTransformOf(record.transform),
        surface, base.base, corner));
    table.InterlockedMax(address + (DisplacementCornerHeightWord + sector) * 4u, offer, ignored);
    table.Store3(address + (DisplacementCornerDirectionWord + sector * 3u) * 4u, asuint(base.base.direction[corner]));
}

// A corner's drawn offset (object space) and this triangle's own sector height (the residual march's reference), from
// the corner table. Faded corners stay on the base surface. A frame ago the corner reads the same (as a vertex does,
// DisplacementEvaluateVertexWeighted: its filter level a frame's motion away moves it by a hair, which only the motion
// vectors would see).
DisplacementOffset CornerTableOffset(uint cornerBase, uint welded, uint sector)
{
    const DisplacementCornerPlanes planes = DisplacementLoadCornerPlanes(cornerBase, welded);
    // In sector order, so every triangle around the corner sums the same bits (a fading corner's planes are all 0).
    precise float3 offset = float3(0.0f, 0.0f, 0.0f);

    [unroll]
    for(uint slot = 0u; slot < DisplacementCornerSectors; ++slot)
    {
        offset += planes.direction[slot] * planes.height[slot];
    }

    return DisplacementMakeOffset(offset, planes.height[sector]);
}

// --- Culling ------------------------------------------------------------------------------------------------------------

// The world box of everything a node can draw: its base corners pushed along their directions over the relief range
// (every drawn vertex is a convex combination of those six points), grown by the other sectors' reach where corners and
// hard edges add their heights along other faces' directions (DisplacementTriangle::sectorReach).
void NodeBox(DisplacementDraw record, DisplacementTriangle base, uint3 corners[3], out float3 lowest, out float3 highest)
{
    const DisplacementTransform transform = DisplacementTransformOf(record.transform);
    const DisplacementSurface surface = DisplacementSurfaceOf(record);
    const float2 range = DisplacementReliefRange(surface);
    const float low = min(range.x, 0.0f);
    const float high = max(range.y, 0.0f);
    lowest = float3(1.0e30f, 1.0e30f, 1.0e30f);
    highest = float3(-1.0e30f, -1.0e30f, -1.0e30f);

    [unroll]
    for(uint corner = 0u; corner < 3u; ++corner)
    {
        const float3 position = DisplacementInterpolate3(base.position[0], base.position[1], base.position[2],
            corners[corner]);
        const float3 direction = DisplacementInterpolate3(base.direction[0], base.direction[1], base.direction[2],
            corners[corner]);
        const float3 bottom = DisplacementToWorld(transform, position + direction * low);
        const float3 top = DisplacementToWorld(transform, position + direction * high);
        lowest = min(lowest, min(bottom, top));
        highest = max(highest, max(bottom, top));
    }

    const float extra = base.sectorReach * DisplacementScaleBounds(transform).y * max(-low, high);
    lowest -= extra;
    highest += extra;
}

bool BoxVisible(float3 lowest, float3 highest)
{
    [unroll]
    for(uint plane = 0u; plane < 6u; ++plane)
    {
        const float4 equation = frustumPlanes[plane];
        const float3 farthest = float3(equation.x >= 0.0f ? highest.x : lowest.x, equation.y >= 0.0f ? highest.y : lowest.y,
            equation.z >= 0.0f ? highest.z : lowest.z);

        if(dot(equation.xyz, farthest) + equation.w < 0.0f)
        {
            return false;
        }
    }

    if(hizValid == 0u)
    {
        return true;
    }

    HiZPyramid pyramid;
    pyramid.bufferIndex = hizIndex;
    pyramid.levelCount = hizLevelCount;
    pyramid.size = hizSize;
    float4 corners[8];

    [unroll]
    for(uint corner = 0u; corner < 8u; ++corner)
    {
        const float3 boxCorner = float3((corner & 1u) != 0u ? highest.x : lowest.x, (corner & 2u) != 0u ? highest.y : lowest.y,
            (corner & 4u) != 0u ? highest.z : lowest.z);
        corners[corner] = mul(hizViewProjection, float4(boxCorner, 1.0f));
    }

    return HiZBoxVisible(pyramid, hizLevels, corners);
}

// A single-sided base triangle that faces away from the camera, and whose edge neighbours do too, gets no patch tree.
// "Faces away": the camera is behind the triangle's plane by more than the relief can reach (so no displaced point lies
// between the camera and the plane's back), and its direction is past the neighbours' planes too (record.neighbourSine
// bounds their tilt), so the triangle is not at a silhouette, where its relief could show past the front surface. Whatever
// such a triangle's relief draws lies behind the mesh's front surface; parallax mapping culls the same triangle whole.
bool BackFacing(DisplacementDraw record, DisplacementTriangleRecord loaded)
{
    const DisplacementSurface surface = DisplacementSurfaceOf(record);

#ifdef DISPLACEMENT_STATIC_FIELD
    return false;
#endif

    if((surface.flags & DisplacementTwoSided) != 0u || loaded.neighbourSine > 1.0f)
    {
        return false;
    }

    const DisplacementTransform transform = DisplacementTransformOf(record.transform);
    const DisplacementTriangle base = loaded.base;
    const float3 p0 = DisplacementToWorld(transform, base.position[0]);
    const float3 p1 = DisplacementToWorld(transform, base.position[1]);
    const float3 p2 = DisplacementToWorld(transform, base.position[2]);
    float3 normal = cross(p1 - p0, p2 - p0);
    const float area = length(normal);

    if(!(area > 0.0f))
    {
        return false;
    }

    normal /= area;
    // Outwards: the side the displacement directions push to (independent of winding and mirroring).
    float reach = 0.0f;
    float outward = 0.0f;

    [unroll]
    for(uint corner = 0u; corner < 3u; ++corner)
    {
        const float3 direction = DisplacementToWorld(transform, base.position[corner] + base.direction[corner]) -
            DisplacementToWorld(transform, base.position[corner]);
        outward += dot(direction, normal);
        reach = max(reach, length(direction));
    }

    normal = outward < 0.0f ? -normal : normal;
    const float2 range = DisplacementReliefRange(surface);
    reach = (reach + base.sectorReach * DisplacementScaleBounds(transform).y) * max(abs(range.x), abs(range.y));
    const float3 centre = (p0 + p1 + p2) / 3.0f;
    const float3 toCamera = field.cameraPosition - centre;
    const float distance = length(toCamera);

    return dot(field.cameraPosition - p0, normal) < -reach && distance > 0.0f &&
        dot(toCamera / distance, normal) < -(loaded.neighbourSine + 0.02f);
}

// --- Classification -----------------------------------------------------------------------------------------------------

void AppendLeaf(DisplacementNode node, bool flat)
{
    RWByteAddressBuffer counters = ResourceDescriptorHeap[counterBufferIndex];
    const uint counter = flat ? DisplacementCounterFlats : DisplacementCounterLeaves;
    const uint capacity = flat ? flatCapacity : leafCapacity;
    uint index;
    counters.InterlockedAdd(counter * 4u, 1u, index);

    if(index >= capacity)
    {
        uint ignored;
        counters.InterlockedAdd((flat ? DisplacementCounterDroppedFlats : DisplacementCounterDroppedLeaves) * 4u, 1u, ignored);
        return;
    }

    const uint drawAddress = (DisplacementCounterDraws + node.draw * DisplacementCounterDrawStride +
        (flat ? DisplacementDrawFlatCount : DisplacementDrawLeafCount)) * 4u;
    counters.InterlockedAdd(drawAddress, 1u, node.localIndex);
    DisplacementStoreNode(flat ? flatBufferIndex : leafBufferIndex, index, node);
    uint ignored;
    counters.InterlockedMax(DisplacementCounterDeepest * 4u, node.depth, ignored);
}

// Splits on (next node list) or ends as a patch or flat leaf.
// outputSlot: the depth of the split pass that reads a split node (its list is the slot's parity).
void Classify(DisplacementNode node, DisplacementDraw record, DisplacementTriangle base, uint depthLimit, uint outputSlot)
{
    const DisplacementTransform transform = DisplacementTransformOf(record.transform);
    const DisplacementSurface surface = DisplacementSurfaceOf(record);
    const float3 world0 = DisplacementToWorld(transform, DisplacementInterpolate3(base.position[0], base.position[1],
        base.position[2], node.corners[0]));
    const float3 world1 = DisplacementToWorld(transform, DisplacementInterpolate3(base.position[0], base.position[1],
        base.position[2], node.corners[1]));
    const float3 world2 = DisplacementToWorld(transform, DisplacementInterpolate3(base.position[0], base.position[1],
        base.position[2], node.corners[2]));

    float foreshortening = 1.0f;
#if defined(DISPLACEMENT_ANGLE_SPLIT)
    {
        // An upper bound of the factor over the node: the largest corner cosine, plus how far the view ray (the node's
        // angular size) and the direction (twice the widest chord between corner directions, for the normalised
        // interpolation) can turn inside it.
        float3 directions[3];
        float cosine = 0.0f;
        const float3 worlds[3] = {world0, world1, world2};

        [unroll]
        for(uint corner = 0u; corner < 3u; ++corner)
        {
            const float3 direction = DisplacementDirectionToWorld(transform, DisplacementInterpolate3(base.direction[0],
                base.direction[1], base.direction[2], node.corners[corner]));
            directions[corner] = direction * rsqrt(max(dot(direction, direction), 1.0e-30f));
            cosine = max(cosine, DisplacementViewCosine(field, worlds[corner], directions[corner]));
        }

        const float chord = max(max(length(directions[1] - directions[0]), length(directions[2] - directions[1])),
            length(directions[0] - directions[2]));
        const float3 lowest = min(min(world0, world1), world2);
        const float3 highest = max(max(world0, world1), world2);
        const float nearest = max(length(clamp(field.cameraPosition, lowest, highest) - field.cameraPosition), 1.0e-6f);
        const float longestEdge = max(max(length(world1 - world0), length(world2 - world1)), length(world0 - world2));
        foreshortening = DisplacementForeshortening(cosine + 2.0f * chord + 2.0f * longestEdge / nearest);
    }
#endif

    // Hard edges are drawn finer (DisplacementHardEdgeRefinement).
    foreshortening *= DisplacementNodeEdgeRefinement(base, node.corners[0], node.corners[1], node.corners[2]);

    // The error rule's bound over everything the node's children could add (DisplacementNodeError).
    const float error = DisplacementNodeError(field, transform, surface, base, node.corners[0], node.corners[1],
        node.corners[2]);

    if(DisplacementNodeSplits(field, surface, world0, world1, world2, node.depth, depthLimit, foreshortening, error))
    {
        RWByteAddressBuffer counters = ResourceDescriptorHeap[counterBufferIndex];
        const uint outputList = outputSlot & 1u;
        uint index;
        counters.InterlockedAdd((DisplacementCounterDepthNodes + outputSlot) * 4u, 1u, index);

        if(index < nodeCapacity)
        {
            DisplacementStoreNode(NodeBufferIndex(outputList), index, node);

            // The first node of each group of the next pass raises its group count.
            if(index % SelectGroupSize == 0u)
            {
                RWByteAddressBuffer arguments = ResourceDescriptorHeap[outputList == 0u ? argumentBufferIndex :
                    oddArgumentBufferIndex];
                uint ignored;
                arguments.InterlockedMax(outputSlot * 16u, index / SelectGroupSize + 1u, ignored);
            }

            return;
        }

        // Out of node space: drawn coarser than asked (never a hole).
        uint ignored;
        counters.InterlockedAdd(DisplacementCounterDroppedNodes * 4u, 1u, ignored);
    }

    const bool flat = !DisplacementNodeHasActive(field, surface, world0, world1, world2, node.depth, depthLimit,
        foreshortening, error);
    AppendLeaf(node, flat);
}

[numthreads(SelectGroupSize, 1, 1)]
void SelectInit(uint3 thread : SV_DispatchThreadID)
{
    if(thread.x >= initThreadCount)
    {
        return;
    }

    const uint draw = FindDraw(thread.x);
    const DisplacementDraw record = LoadDraw(draw);
    const uint baseTriangle = record.firstTriangle + thread.x - record.firstInitThread;
    const DisplacementTriangleRecord loaded = DisplacementLoadTriangle(record.triangleBufferIndex, baseTriangle);
    const DisplacementTriangle base = loaded.base;

    DisplacementNode node;
    node.draw = draw;
    node.triangleIndex = baseTriangle;
    node.depth = 0u;
    node.localIndex = 0u;
    node.corners[0] = DisplacementMakeCoordinates(DisplacementLatticeOne, 0u);
    node.corners[1] = DisplacementMakeCoordinates(0u, DisplacementLatticeOne);
    node.corners[2] = DisplacementMakeCoordinates(0u, 0u);

    float3 lowest;
    float3 highest;
    NodeBox(record, base, node.corners, lowest, highest);

    if(BackFacing(record, loaded) || !BoxVisible(lowest, highest))
    {
        RWByteAddressBuffer counters = ResourceDescriptorHeap[counterBufferIndex];
        uint ignored;
        counters.InterlockedAdd(DisplacementCounterCulledTriangles * 4u, 1u, ignored);
        return;
    }

    const DisplacementTransform transform = DisplacementTransformOf(record.transform);
    const DisplacementTransform previousTransform = DisplacementTransformOf(record.previousTransform);
    const DisplacementSurface surface = DisplacementSurfaceOf(record);
    const uint welded[3] = {loaded.welded.x, loaded.welded.y, loaded.welded.z};

    [unroll]
    for(uint corner = 0u; corner < 3u; ++corner)
    {
        node.states[corner] = DisplacementEvaluateCorner(field, previousField, transform, previousTransform, surface,
            base.position[corner], CornerTableOffset(record.cornerBase, welded[corner],
            DisplacementCornerSector(base, corner)));
    }

    Classify(node, record, base, DisplacementTriangleDepthLimit(surface, base), 0u);
}

[numthreads(SelectGroupSize, 1, 1)]
void SelectSplit(uint3 thread : SV_DispatchThreadID)
{
    RWByteAddressBuffer counters = ResourceDescriptorHeap[counterBufferIndex];
    const uint count = min(counters.Load((DisplacementCounterDepthNodes + passDepth) * 4u), nodeCapacity);

    if(thread.x >= count)
    {
        return;
    }

    const DisplacementNode node = DisplacementLoadNode(NodeBufferIndex(passList), thread.x);
    const DisplacementDraw record = LoadDraw(node.draw);
    const DisplacementTriangle base = DisplacementLoadTriangle(record.triangleBufferIndex, node.triangleIndex).base;
    const DisplacementTransform transform = DisplacementTransformOf(record.transform);
    const DisplacementTransform previousTransform = DisplacementTransformOf(record.previousTransform);
    const DisplacementSurface surface = DisplacementSurfaceOf(record);
    const uint depthLimit = DisplacementTriangleDepthLimit(surface, base);
    const uint outputSlot = passDepth + 1u;

    // The midpoints of the node's edges (birth depth + 1), from the node's corners, and their weights before the
    // neighbours' cap (DisplacementPointWeights).
    uint3 middle[3];
    float2 middleWeights[3];
    DisplacementVertexState middleStates[3];

    [unroll]
    for(uint edge = 0u; edge < 3u; ++edge)
    {
        middle[edge] = (node.corners[edge] + node.corners[(edge + 1u) % 3u]) / 2u;
        middleWeights[edge] = DisplacementPointWeights(field, previousField, transform, previousTransform, surface, base,
            middle[edge]);
    }

    [unroll]
    for(uint edge = 0u; edge < 3u; ++edge)
    {
        const uint next = (edge + 1u) % 3u;
        const uint last = (edge + 2u) % 3u;
        const float2 weights = middleWeights[edge];
        float2 cap = float2(1.0f, 1.0f);

        // DisplacementVertexCap: two of a middle's four neighbours are the node's other middles, whose weights are above.
        if(DisplacementPointKind(middle[edge]) == DisplacementPointInterior && (weights.x > 0.0f || weights.y > 0.0f))
        {
            const uint step = 1u << (DisplacementLatticeBits - DisplacementBirthDepth(middle[edge]));

            // A loop, not unrolled, as the children below.
            [loop]
            for(uint neighbour = 0u; neighbour < 4u; ++neighbour)
            {
                const uint3 other = DisplacementNeighbour(middle[edge], step, neighbour);

                if(all(other == middle[next]))
                {
                    cap = min(cap, middleWeights[next]);
                }
                else if(all(other == middle[last]))
                {
                    cap = min(cap, middleWeights[last]);
                }
                else if(cap.x > 0.0f || cap.y > 0.0f)
                {
                    cap = min(cap, DisplacementPointWeights(field, previousField, transform, previousTransform, surface,
                        base, other));
                }
            }
        }

        middleStates[edge] = DisplacementEvaluateVertexWeighted(field, previousField, transform, previousTransform,
            surface, base, middle[edge], node.states[edge], node.states[next], weights, cap);
    }

    // Children keep the node's winding: three at its corners, and the middle one (as the CPU reference). A loop, not
    // unrolled: Classify inlined four times made the pass slower (its registers; 2026-12-10, patch 16).
    [loop]
    for(uint child = 0u; child < 4u; ++child)
    {
        DisplacementNode next;
        next.draw = node.draw;
        next.triangleIndex = node.triangleIndex;
        next.depth = node.depth + 1u;
        next.localIndex = 0u;

        if(child == 0u)
        {
            next.corners[0] = node.corners[0];
            next.corners[1] = middle[0];
            next.corners[2] = middle[2];
            next.states[0] = node.states[0];
            next.states[1] = middleStates[0];
            next.states[2] = middleStates[2];
        }
        else if(child == 1u)
        {
            next.corners[0] = middle[0];
            next.corners[1] = node.corners[1];
            next.corners[2] = middle[1];
            next.states[0] = middleStates[0];
            next.states[1] = node.states[1];
            next.states[2] = middleStates[1];
        }
        else if(child == 2u)
        {
            next.corners[0] = middle[2];
            next.corners[1] = middle[1];
            next.corners[2] = node.corners[2];
            next.states[0] = middleStates[2];
            next.states[1] = middleStates[1];
            next.states[2] = node.states[2];
        }
        else
        {
            next.corners[0] = middle[1];
            next.corners[1] = middle[2];
            next.corners[2] = middle[0];
            next.states[0] = middleStates[1];
            next.states[1] = middleStates[2];
            next.states[2] = middleStates[0];
        }

        float3 lowest;
        float3 highest;
        NodeBox(record, base, next.corners, lowest, highest);

        if(BoxVisible(lowest, highest))
        {
            Classify(next, record, base, depthLimit, outputSlot);
        }
    }
}

// --- Leaves in draw order -----------------------------------------------------------------------------------------------

uint3 MeshArguments(uint groups)
{
    if(groups == 0u)
    {
        return uint3(0u, 1u, 1u);
    }

    const uint rows = (groups + DisplacementGroupsPerRow - 1u) / DisplacementGroupsPerRow;
    return uint3(rows > 1u ? DisplacementGroupsPerRow : groups, rows, 1u);
}

// LeafPrefix's wave totals in group order (waves of at least 32 lanes: at most 8).
groupshared uint waveLeafTotals[8];
groupshared uint waveFlatTotals[8];

// One group of up to 256 draws: each draw's leaf and flat ranges and DispatchMesh arguments.
[numthreads(256, 1, 1)]
void LeafPrefix(uint3 thread : SV_GroupThreadID)
{
    RWByteAddressBuffer counters = ResourceDescriptorHeap[counterBufferIndex];
    const uint draw = thread.x;
    const uint address = (DisplacementCounterDraws + draw * DisplacementCounterDrawStride) * 4u;
    uint leaves = 0u;
    uint flats = 0u;

    if(draw < drawCount)
    {
        leaves = counters.Load(address + DisplacementDrawLeafCount * 4u);
        flats = counters.Load(address + DisplacementDrawFlatCount * 4u);
    }

    const uint leafBase = WavePrefixSum(leaves);
    const uint flatBase = WavePrefixSum(flats);
    const uint waveLeaves = WaveActiveSum(leaves);
    const uint waveFlats = WaveActiveSum(flats);

    const uint wave = thread.x / WaveGetLaneCount();

    if(WaveIsFirstLane())
    {
        waveLeafTotals[wave] = waveLeaves;
        waveFlatTotals[wave] = waveFlats;
    }

    GroupMemoryBarrierWithGroupSync();
    uint leafOffset = 0u;
    uint flatOffset = 0u;

    for(uint earlier = 0u; earlier < wave; ++earlier)
    {
        leafOffset += waveLeafTotals[earlier];
        flatOffset += waveFlatTotals[earlier];
    }

    if(draw < drawCount)
    {
        const uint patchLeaves = min(leaves, leafCapacity);
        const uint flatGroups = (flats + DisplacementFlatsPerGroup - 1u) / DisplacementFlatsPerGroup;
        counters.Store(address + DisplacementDrawLeafBase * 4u, leafOffset + leafBase);
        counters.Store(address + DisplacementDrawFlatBase * 4u, leafCapacity + flatOffset + flatBase);
        counters.Store3(address + DisplacementDrawPatchArguments * 4u, MeshArguments(patchLeaves));
        counters.Store3(address + DisplacementDrawFlatArguments * 4u, MeshArguments(flatGroups));
    }

    if(thread.x == 0u)
    {
        const uint total = min(counters.Load(DisplacementCounterLeaves * 4u), leafCapacity) +
            min(counters.Load(DisplacementCounterFlats * 4u), flatCapacity);
        RWByteAddressBuffer arguments = ResourceDescriptorHeap[argumentBufferIndex];
        arguments.Store3(DisplacementScatterArgumentSlot * 16u, uint3((total + SelectGroupSize - 1u) / SelectGroupSize, 1u,
            1u));
    }
}

[numthreads(SelectGroupSize, 1, 1)]
void LeafScatter(uint3 thread : SV_DispatchThreadID)
{
    RWByteAddressBuffer counters = ResourceDescriptorHeap[counterBufferIndex];
    const uint leaves = min(counters.Load(DisplacementCounterLeaves * 4u), leafCapacity);
    const uint flats = min(counters.Load(DisplacementCounterFlats * 4u), flatCapacity);

    if(thread.x >= leaves + flats)
    {
        return;
    }

    const bool flat = thread.x >= leaves;
    const uint index = flat ? thread.x - leaves : thread.x;
    RWByteAddressBuffer records = ResourceDescriptorHeap[flat ? flatBufferIndex : leafBufferIndex];
    const uint4 header = records.Load4(index * DisplacementNodeBytes);
    const uint draw = header.x;
    const uint base = counters.Load((DisplacementCounterDraws + draw * DisplacementCounterDrawStride +
        (flat ? DisplacementDrawFlatBase : DisplacementDrawLeafBase)) * 4u);
    RWByteAddressBuffer order = ResourceDescriptorHeap[leafIndexBufferIndex];
    order.Store((base + header.w) * 4u, index);
}
