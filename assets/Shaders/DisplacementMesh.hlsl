// Close-range displacement: the mesh shaders that draw the patch selection's leaves (DisplacementSelect.hlsl) into the
// G-buffer, with Triangle.hlsl's pixel shaders (TRIANGLE_DISPLACEMENT: base-frame parallax for the residual relief, the
// geomorph's own motion, the base mesh's identity).
//   MSPatch: one patch leaf per group, 45 lattice vertices and up to 64 triangles. Each vertex is geomorphed from its
//            parents (DisplacementEvaluateVertex), level by level; patch-edge vertices that are not active collapse onto
//            their neighbours exactly as on the patch across the edge, so the surface stays watertight.
//   MSFlat:  32 flat leaves per group, one triangle each (leaves with no active vertex).
// The renderer draws each displaced draw with one ExecuteIndirect of each shader, with the arguments LeafPrefix wrote.
#define TRIANGLE_DISPLACEMENT
#include "Triangle.hlsl"
#include "DisplacementCommon.hlsli"

cbuffer DisplacementMeshConstants : register(b4)
{
    float4 fieldCamera;
    float4 fieldLimits;
    float4 previousFieldCamera;
    float4 previousFieldLimits;

    uint drawBufferIndex;
    uint leafBufferIndex;
    uint flatBufferIndex;
    uint counterBufferIndex;

    uint leafIndexBufferIndex;
    // The selection's corner table (SRV; DisplacementCornerTable.hlsli).
    uint cornerBufferIndex;
    uint meshPadding1;
    uint meshPadding2;
}

#include "DisplacementCornerTable.hlsli"

static const DisplacementField field = DisplacementFieldOf(fieldCamera, fieldLimits);
static const DisplacementField previousField = DisplacementFieldOf(previousFieldCamera, previousFieldLimits);

struct DisplacementPrimitive
{
    // The base triangle within its submesh: the identity names the static ray tracing triangle it was displaced from.
    uint primitiveID : SV_PrimitiveID;
    // Its DisplacementTriangle::flags (the silhouette test's open and sharp edges, DisplacementResidualExits).
    uint edgeFlags : DISPLACEMENT_EDGES;
};

// The authored vertex data at a base triangle's corners, decoded once per group.
struct BaseCorner
{
    float3 normal;
    float4 tangent;
    float4 color;
};

DisplacementDraw LoadDraw()
{
    StructuredBuffer<DisplacementDraw> draws = ResourceDescriptorHeap[drawBufferIndex];
    return draws[displacementDraw];
}

// The residual parallax march of a displaced pixel (Triangle.hlsl). The drawn vertices sit at the relief's own (filtered)
// heights, so the drawn surface lies within the residual error of the relief, above or below it, and the view ray meets
// the relief between the local bounds of the height around the pixel: the march runs between them, from above the drawn
// point where the relief rises over it (often less than a pixel's travel, so not at all), instead of across the
// material's whole extent. The bounds come from the min/max pyramid over a box around the pixel's UV and hold only while
// the ray's UV travel between them stays inside that box: a box too small grows once to the travel, and failing that the
// march covers the material's whole extent. A hit above the drawn point shades the pixel as the relief there; its depth
// stays the drawn surface's (SV_DepthGreaterEqual: GetReliefDepth never moves a pixel forward).
static const float DisplacementResidualBoxPixels = 4.0f;

SurfaceDetailResult TriangleResidualResolve(GPUMaterial material, float2 uv, float2 uvDx, float2 uvDy, float3 positionDx,
    float3 positionDy, float3 normal, float4 tangent, float3 viewDirection, float referenceHeight)
{
    SurfaceDetailResult result;
    result.uv = uv;
    result.height = referenceHeight;
    result.viewCosine = 0.0f;
    result.fade = 0.0f;
    result.displaced = false;
    result.explicitGradients = true;
    result.uvDx = uvDx;
    result.uvDy = uvDy;
    result.heightSlope = float2(0.0f, 0.0f);
    result.wallNormal = float3(0.0f, 0.0f, 1.0f);

    float2 uvPerHeight;
    float viewCosine;

    if(!SurfaceDetailUVPerHeight(normal, tangent, viewDirection, positionDx, positionDy, uvDx, uvDy, uvPerHeight,
        viewCosine))
    {
        return result;
    }

    const float2 full = SurfaceDetailHeightRange(material);
    const DisplacementSurface surface = DisplacementSurfaceOf(LoadDraw());
    const float travelPerHeight = max(abs(uvPerHeight.x), abs(uvPerHeight.y));
    float2 range = full;
    bool bounded = false;
    float halfWidth = DisplacementResidualBoxPixels * max(length(uvDx), length(uvDy));

    [unroll]
    for(uint attempt = 0u; attempt < 2u; ++attempt)
    {
        const float2 local = DisplacementHeightRangeIn(surface, uv, halfWidth, halfWidth);
        // The band: the ray from the highest relief nearby, in front of the drawn point, to the lowest.
        const float needed = travelPerHeight * max(max(referenceHeight - local.x, local.y - referenceHeight), 0.0f);

        if(needed <= halfWidth)
        {
            range = float2(max(local.x, full.x), min(local.y, full.y));
            range.x = min(range.x, range.y);
            bounded = true;
            break;
        }

        halfWidth = needed * 1.25f;
    }

    return SurfaceDetailMarchBetween(material, sampler0, uv, uvDx, uvDy, uvPerHeight, viewCosine, referenceHeight, range,
        bounded);
}

// Silhouettes (design §5.7, as SPOM): whether a displaced pixel's view ray leaves the surface before it meets the relief,
// so the pixel must show what lies behind. The drawn surface lies within the residual band of the relief: along an
// outline, a drawn triangle above the relief covers pixels the relief itself does not. The residual march cannot see
// that: it walks the base triangle's tangent plane, where every ray that goes down far enough meets the relief. Two
// things take the surface away from under a ray:
//   - curvature: on a convex surface the base falls below the tangent plane by k s^2 / 2 after s of sideways travel (k
//     the normal curvature along the ray's travel, from the interpolated normal's screen derivatives), so the ray's
//     height over the base is h + c h^2 for a descent h < 0, c = k |W|^2 / 2. It bottoms out at -1 / (4c) and rises
//     again: above the relief's lowest point the ray can miss the relief altogether.
//   - open and sharp base edges (DisplacementEdgeOpenBit, DisplacementEdgeSharpBit): past an open edge the surface ends;
//     past a sharp edge it turns away, as SurfaceDetailLeavesSilhouette treats a parallax mesh's edges, but only below
//     the base surface. Above it, the miter directions carry the shell around the crease and fill the corner between the
//     two faces' relief, so a ray crossing a sharp edge at a hit above the base meets solid relief (the closed corner of
//     a raised box). Cutting those hits opened a see-through slit along a raised wall's vertical edges (Rusty_Metal_Grid,
//     height bias 0; 2026-12-10). A ray crossing an unmarked edge (into a neighbour) is followed in this triangle's plane.
// Only pixels where the bent ray can stay above the relief's lowest point march (on a curved surface near its outline);
// elsewhere the residual march's own hit is tested against the marked edges, and the pixel's shading keeps the residual
// march's result, so nothing changes where the ray does not leave. The curved march samples the authored relief without
// the residual march's grazing fade: the shell is real geometry at every angle, so its outline must be cut at every angle.
// normalDx/normalDy are the screen derivatives of the unit interpolated normal; positionDx/positionDy the base position's.
static const uint DisplacementExitMinimumSteps = 8u;
static const uint DisplacementExitMaximumSteps = 32u;

// Whether uv (material UV space) lies past one of the base triangle's open or sharp edges.
bool DisplacementBeyondEdge(float2 uv, float2 uv0, float2 uvEdge1, float2 uvEdge2, float area, uint edges)
{
    const float2 offset = uv - uv0;
    const float weight1 = (offset.x * uvEdge2.y - offset.y * uvEdge2.x) / area;
    const float weight2 = (uvEdge1.x * offset.y - uvEdge1.y * offset.x) / area;
    const float weight0 = 1.0f - weight1 - weight2;
    // Edge e runs from corner e to corner (e + 1) % 3: it is crossed where the opposite corner's weight turns negative.
    return ((edges & 1u) != 0u && weight2 < 0.0f) || ((edges & 2u) != 0u && weight0 < 0.0f) ||
        ((edges & 4u) != 0u && weight1 < 0.0f);
}

// Whether a hit at uv (material UV space) lies past one of the base triangle's marked edges (edges: bit e for edge e)
// that the drawn point (start) lies within. Near a crease the drawn point itself can lie past the edge: the miter
// directions carry the shell over the neighbouring face's plane and its attributes come from the point it lies over
// (DisplacementProjectedWeights). That overhang is the corner's own geometry, and cutting it opened a slit along the
// crease. Reads the triangle's UVs: the record's words 24-29 (DisplacementLoadTriangle's layout).
bool DisplacementHitBeyondEdge(GPUMaterial material, uint primitiveID, uint edges, float2 start, float2 uv)
{
    const DisplacementDraw draw = LoadDraw();
    ByteAddressBuffer records = ResourceDescriptorHeap[NonUniformResourceIndex(draw.triangleBufferIndex)];
    const uint address = (draw.firstTriangle + primitiveID) * DisplacementTriangleRecordBytes;
    const float4 uv01 = asfloat(records.Load4(address + 96u));
    const float2 uv2 = asfloat(records.Load2(address + 112u));
    const float2 uv0 = MaterialUV(material, uv01.xy);
    const float2 uvEdge1 = MaterialUV(material, uv01.zw) - uv0;
    const float2 uvEdge2 = MaterialUV(material, uv2) - uv0;
    const float area = uvEdge1.x * uvEdge2.y - uvEdge1.y * uvEdge2.x;
    return abs(area) > 1.0e-12f && DisplacementBeyondEdge(uv, uv0, uvEdge1, uvEdge2, area, edges) &&
        !DisplacementBeyondEdge(start, uv0, uvEdge1, uvEdge2, area, edges);
}

bool DisplacementResidualExits(GPUMaterial material, uint primitiveID, uint edgeFlags, SurfaceDetailResult residual,
    float2 uv, float2 uvDx, float2 uvDy, float3 positionDx, float3 positionDy, float3 normal, float3 normalDx, float3 normalDy,
    float4 tangent, float3 viewDirection, float referenceHeight)
{
    const float normalLengthSquared = dot(normal, normal);

    if(!(normalLengthSquared > 1.0e-12f))
    {
        return false;
    }

    const float3 N = normal * rsqrt(normalLengthSquared);
    const float viewCosine = dot(viewDirection, N);
    const float2 full = SurfaceDetailHeightRange(material);
    // The relief's extent relative to the drawn point (the drawn point may lie above or below the relief).
    const float lowest = min(full.x - referenceHeight, 0.0f);
    const float highest = full.y - referenceHeight;

    // A tangent frame for the curvature (any orthonormal pair in N's plane).
    float3 T = tangent.xyz - N * dot(N, tangent.xyz);
    T = dot(T, T) > 1.0e-12f ? normalize(T) : normalize(abs(N.x) < 0.9f ? cross(N, float3(1.0f, 0.0f, 0.0f)) :
        cross(N, float3(0.0f, 1.0f, 0.0f)));
    const float3 B = cross(N, T);

    // The view ray's sideways travel per unit of descent. A ray along or below the tangent plane (the outline itself)
    // leaves at once unless the relief reaches the drawn point.
    const bool descends = viewCosine > 1.0e-3f;
    const float3 W = descends ? viewDirection / viewCosine - N : float3(0.0f, 0.0f, 0.0f);

    // The normal curvature along the travel: the shape operator S (dN = S dP in the tangent frame) from the screen
    // derivatives, symmetrised. Concave curvature only brings the relief closer, so it counts as flat.
    float c = 1.0e30f;

    if(descends)
    {
        c = 0.0f;
        const float2x2 position = float2x2(dot(positionDx, T), dot(positionDy, T), dot(positionDx, B), dot(positionDy, B));
        const float2x2 turn = float2x2(dot(normalDx, T), dot(normalDy, T), dot(normalDx, B), dot(normalDy, B));
        const float positionDeterminant = determinant(position);

        if(abs(positionDeterminant) > 1.0e-6f * (dot(positionDx, positionDx) + dot(positionDy, positionDy)))
        {
            const float2x2 inverse = float2x2(position._22, -position._12, -position._21, position._11) /
                positionDeterminant;
            const float2x2 shape = mul(turn, inverse);
            const float shear = 0.5f * (shape._12 + shape._21);
            const float travel = length(W);
            const float2 direction = travel > 1.0e-6f ? float2(dot(W, T), dot(W, B)) / travel : float2(0.0f, 0.0f);
            const float curvature = shape._11 * direction.x * direction.x + 2.0f * shear * direction.x * direction.y +
                shape._22 * direction.y * direction.y;
            c = isfinite(curvature) ? max(curvature, 0.0f) * 0.5f * travel * travel : 0.0f;
        }
    }

    // Curvature: the ray's lowest point over the base stays above the relief's lowest point.
    const bool curved = c > 0.0f && -0.25f / c > lowest;

    // The base triangle's marked edges (the mesh shader passes its flags per primitive). Sharp edges cut only hits below
    // the base surface (see above).
    const uint openEdges = edgeFlags & 7u;
    const uint edges = (edgeFlags | (edgeFlags / DisplacementEdgeSharpBit)) & 7u;

    // Not curved, the residual march's hit decides (below); a hit less than a pixel's footprint from the drawn point
    // could only cross an edge within a pixel of it, so only longer travel reads the triangle's UVs.
    const float hitTravel = length(residual.uv - uv);

    [branch]
    if(!curved && (edges == 0u || !residual.displaced || !(hitTravel > min(length(uvDx), length(uvDy)))))
    {
        return false;
    }

    // Not curved: the residual march has already followed the straight ray to the relief, and a ray from inside the
    // triangle to a hit inside it stays inside (the hit where the march found one; at the grazing fade, the march's
    // own faded hit, which is what the pixel shows).
    [branch]
    if(!curved)
    {
        // Only a hit inside the relief's range is one: on some pixels along patch lines the march returns a hit
        // outside it, and cutting at it put dotted see-through lines across a flat floor beside its open edges (Wood
        // Floor; 2026-12-10).
        const uint cutEdges = residual.height < 0.0f ? edges : (residual.fade < 1.0f ? 0u : openEdges);

        // A hit above the drawn point lies in front of it along the ray, on the camera's side: the drawn surface is
        // there whatever lies beyond an edge, so it never cuts (cutting at it put a see-through line along the near
        // open edge of a floor beside another floor; 2026-12-10, patch 15).
        if(residual.height < full.x - 1.0e-4f || residual.height > referenceHeight + 1.0e-4f ||
            !all(isfinite(residual.uv)))
        {
            return false;
        }
        return cutEdges != 0u && DisplacementHitBeyondEdge(material, primitiveID, cutEdges, uv, residual.uv);
    }

    // Curved: march the bent ray from the drawn point past its turn, back up to the relief's top (the far root of
    // h + c h^2 = highest). A hit past a marked edge also leaves (the edge is tested at the hit only, which keeps the
    // loop small; a ray that crosses an edge and comes back inside the triangle cannot happen on a straight edge).
    float2 uvPerHeight = float2(0.0f, 0.0f);
    const bool mapped = descends && SurfaceDetailUVPerTravel(N, tangent, positionDx, positionDy, uvDx, uvDy, W,
        uvPerHeight);
    float end = 0.0f;

    if(mapped)
    {
        end = (-1.0f - sqrt(max(1.0f + 4.0f * c * min(highest, 0.0f), 0.0f))) / (2.0f * c);
        end = min(end, -0.5f / c);
    }

    Texture2D<float4> heightTexture = ResourceDescriptorHeap[NonUniformResourceIndex(material.heightTextureIndex)];
    uint width;
    uint height;
    heightTexture.GetDimensions(width, height);
    const float footprint = max(max(length(uvDx), length(uvDy)), 1.0f / float(max(max(width, height), 1u)));
    const float texelTravel = length(uvPerHeight) * abs(end) / footprint;
    const uint stepCount = end == 0.0f ? 0u : clamp(uint(ceil(texelTravel)), DisplacementExitMinimumSteps,
        DisplacementExitMaximumSteps);

    [loop]
    for(uint step = 0u; step <= stepCount; ++step)
    {
        const float descent = stepCount == 0u ? 0.0f : end * float(step) / float(stepCount);
        const float2 marchUV = uv + uvPerHeight * descent;
        const float surface = material.heightScale * heightTexture.SampleGrad(sampler0, marchUV, uvDx, uvDy).r +
            material.heightBias - referenceHeight;

        if(descent + c * descent * descent <= surface)
        {
            const uint cutEdges = surface + referenceHeight < 0.0f ? edges : openEdges;
            return cutEdges != 0u && DisplacementHitBeyondEdge(material, primitiveID, cutEdges, uv, marchUV);
        }
    }

    // Past the turn and back above the relief without meeting it.
    return true;
}

uint DrawCounter(uint word)
{
    ByteAddressBuffer counters = ResourceDescriptorHeap[counterBufferIndex];
    return counters.Load((DisplacementCounterDraws + displacementDraw * DisplacementCounterDrawStride + word) * 4u);
}

BaseCorner LoadBaseCorner(uint vertexId, bool useColor)
{
    ByteAddressBuffer vertices = ResourceDescriptorHeap[vertexBufferIndex];
    const uint4 first = vertices.Load4(vertexId * 28u);
    const uint3 second = vertices.Load3(vertexId * 28u + 16u);
    BaseCorner corner;
    corner.normal = DecodeVertexNormal(first.w);
    corner.tangent = DecodeVertexTangent(second.z);
    corner.color = float4(1.0f, 1.0f, 1.0f, 1.0f);

    if(useColor)
    {
        ByteAddressBuffer colors = ResourceDescriptorHeap[vertexColorIndex];
        corner.color = VertexColorUnpack(colors.Load(vertexId * 4u));
    }

    return corner;
}

// Where a drawn vertex lies over its base triangle: the barycentric weights of its position's projection onto the base
// plane, along the plane's normal. The vertices move along the interpolated miter directions, which lean sideways
// wherever the corners meet other faces (a box face leans towards its edges everywhere but its centre), so a vertex lies
// over a point beside its lattice point, the further the higher it is. Its texture must come from the point it lies
// over, as parallax occlusion mapping's does: the lattice point's UV slid the texture sideways by height, and rust
// streaks over fine relief bent into waves and folds (Grid Wall, height bias 0; 2026-12-10). The geometry keeps its
// positions, so it stays watertight; only the attributes move (they may differ across a crease, as UVs do at a seam).
float3 DisplacementProjectedWeights(DisplacementTriangle base, float3 position, float3 latticeWeights)
{
    const float3 edge1 = base.position[1] - base.position[0];
    const float3 edge2 = base.position[2] - base.position[0];
    const float3 plane = cross(edge1, edge2);
    const float area = dot(plane, plane);

    if(!(area > 1.0e-20f))
    {
        return latticeWeights;
    }

    const float3 offset = position - base.position[0];
    const float weight1 = dot(cross(offset, edge2), plane) / area;
    const float weight2 = dot(cross(edge1, offset), plane) / area;
    return float3(1.0f - weight1 - weight2, weight1, weight2);
}

// One drawn vertex: its drawn state, and the base mesh's frame and UV at the base point it lies over.
VSOutput DisplacementVertex(DisplacementTriangle base, BaseCorner corners[3], uint3 coordinates,
    DisplacementVertexState state)
{
    const float3 weights = DisplacementProjectedWeights(base, state.position,
        float3(coordinates) * DisplacementLatticeUnit);
    VSOutput output;

    precise const float4 worldPosition = mul(model, float4(state.position, 1.0f));
    output.position = mul(viewProjection, worldPosition);
    output.objectPosition = state.position;
    output.previousObjectPosition = state.previousPosition;
    output.baseObjectPosition = base.position[0] * weights.x + base.position[1] * weights.y +
        base.position[2] * weights.z;
    output.referenceHeight = state.height;

    const float3 normal = corners[0].normal * weights.x + corners[1].normal * weights.y + corners[2].normal * weights.z;
    const float3 tangent = corners[0].tangent.xyz * weights.x + corners[1].tangent.xyz * weights.y +
        corners[2].tangent.xyz * weights.z;
    output.worldNormal = mul((float3x3)normalMatrix, normal);
    const float modelOrientation = determinant((float3x3)model) < 0.0f ? -1.0f : 1.0f;
    output.worldTangent = float4(mul((float3x3)model, tangent), corners[0].tangent.w * modelOrientation);

    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    output.uv = MaterialUV(materials[materialIndex], base.uv[0] * weights.x + base.uv[1] * weights.y +
        base.uv[2] * weights.z);
    output.vertexColor = corners[0].color * weights.x + corners[1].color * weights.y + corners[2].color * weights.z;
    return output;
}

bool UsesVertexColor()
{
    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    return vertexColorIndex != VERTEX_COLOR_NONE && (materials[materialIndex].lobeFlags & GPU_MATERIAL_VERTEX_COLOR) != 0u;
}

// --- Patch leaves ---------------------------------------------------------------------------------------------------------

groupshared DisplacementVertexState patchStates[45];
groupshared uint3 patchCoordinates[45];
// Each vertex's weights now and a frame ago, before its neighbours' cap (DisplacementPointWeights), and the vertex at each
// local position (l0 * 9 + l1): an interior vertex's cap reads the neighbours the patch holds from here.
groupshared float2 patchWeights[45];
groupshared uint patchLocalVertex[81];
groupshared uint patchRemap[45];
groupshared BaseCorner patchCorners[3];
// Which of the 64 table triangles remain (bit t of word t / 32).
groupshared uint patchKept[2];

[outputtopology("triangle")]
[numthreads(64, 1, 1)]
void MSPatch(uint3 group : SV_GroupID, uint thread : SV_GroupThreadID, out vertices VSOutput outputVertices[45],
    out indices uint3 outputIndices[64], out primitives DisplacementPrimitive outputPrimitives[64])
{
    const uint groupIndex = group.x + group.y * DisplacementGroupsPerRow;
    // A group past the draw's last leaf (the last dispatch row's tail) evaluates the last leaf again and draws nothing:
    // one SetMeshOutputCounts call in uniform flow. A draw without leaves dispatches no groups.
    const uint leafCount = DrawCounter(DisplacementDrawLeafCount);
    const bool active = groupIndex < leafCount;
    DisplacementTriangle base;
    uint primitiveID;
    uint3 drawnTriangle;
    bool kept;
    uint triangleIndex;
    uint triangleCount;

    {
        ByteAddressBuffer order = ResourceDescriptorHeap[leafIndexBufferIndex];
        const uint leaf = order.Load((DrawCounter(DisplacementDrawLeafBase) + min(groupIndex, leafCount - 1u)) * 4u);
        const DisplacementNode node = DisplacementLoadNode(leafBufferIndex, leaf);
        const DisplacementDraw record = LoadDraw();
        const DisplacementTriangleRecord loaded = DisplacementLoadTriangle(record.triangleBufferIndex, node.triangleIndex);
        base = loaded.base;
        primitiveID = node.triangleIndex - record.firstTriangle;
        const DisplacementTransform transform = DisplacementTransformOf(record.transform);
        const DisplacementTransform previousTransform = DisplacementTransformOf(record.previousTransform);
        const DisplacementSurface surface = DisplacementSurfaceOf(record);

        if(thread < 3u)
        {
            patchCoordinates[thread] = node.corners[thread];
            patchStates[thread] = node.states[thread];
            patchStates[thread].activity = 1.0f;
            patchCorners[thread] = LoadBaseCorner(thread == 0u ? loaded.vertices.x : (thread == 1u ? loaded.vertices.y :
                loaded.vertices.z), UsesVertexColor());
        }

        if(thread < 45u)
        {
            const uint word = DisplacementPatchVertex[thread];
            patchRemap[thread] = thread;
            patchLocalVertex[(word & 0xFu) * 9u + ((word >> 4u) & 0xFu)] = thread;

            // Every vertex's weights at once (each reads the relief's range): the levels below only combine them.
            if(thread >= 3u)
            {
                const uint3 coordinates = DisplacementPatchCoordinates(node.corners[0], node.corners[1], node.corners[2],
                    word);
                patchCoordinates[thread] = coordinates;
                patchWeights[thread] = DisplacementPointWeights(field, previousField, transform, previousTransform,
                    surface, base, coordinates);
            }
        }

        if(thread < 2u)
        {
            patchKept[thread] = 0u;
        }

        GroupMemoryBarrierWithGroupSync();

        // Levels 1 to 3 in turn: every vertex's parents are a level above it. A loop, not unrolled: three copies of the
        // evaluation cost the shader its occupancy (NeonCity street 2.9 -> 2.3 ms; 2026-12-10, patch 16).
        [loop]
        for(uint level = 1u; level <= 3u; ++level)
        {
            const uint vertex = DisplacementPatchLevelStart[level] + thread;

            if(vertex < DisplacementPatchLevelStart[level + 1u])
            {
                const uint word = DisplacementPatchVertex[vertex];
                const uint3 coordinates = patchCoordinates[vertex];
                const float2 weights = patchWeights[vertex];
                float2 cap = float2(1.0f, 1.0f);

                // DisplacementVertexCap, with the neighbours inside the patch read from patchWeights.
                if(DisplacementPointKind(coordinates) == DisplacementPointInterior &&
                    (weights.x > 0.0f || weights.y > 0.0f))
                {
                    const uint3 local = uint3(word & 0xFu, (word >> 4u) & 0xFu, (word >> 8u) & 0xFu);

                    DISPLACEMENT_LOOP
                    for(uint neighbour = 0u; neighbour < 4u && (cap.x > 0.0f || cap.y > 0.0f); ++neighbour)
                    {
                        const uint3 other = DisplacementNeighbour(local, 8u >> level, neighbour);

                        if(all(other <= 8u))
                        {
                            cap = min(cap, patchWeights[patchLocalVertex[other.x * 9u + other.y]]);
                        }
                        else
                        {
                            // Off the patch: the neighbour's lattice coordinates (local coordinates below 0 wrap; the
                            // weighted sum is exact in int).
                            const int3 signedLocal = int3(other);
                            const int3 lattice = (int3(node.corners[0]) * signedLocal.x +
                                int3(node.corners[1]) * signedLocal.y + int3(node.corners[2]) * signedLocal.z) >> 3;
                            cap = min(cap, DisplacementPointWeights(field, previousField, transform, previousTransform,
                                surface, base, uint3(lattice)));
                        }
                    }
                }

                patchStates[vertex] = DisplacementEvaluateVertexWeighted(field, previousField, transform,
                    previousTransform, surface, base, coordinates, patchStates[DisplacementPatchVertexParent0(word)],
                    patchStates[DisplacementPatchVertexParent1(word)], weights, cap);
            }

            GroupMemoryBarrierWithGroupSync();
        }

        // Patch edges: inactive vertices collapse as on the neighbouring patch.
        if(thread < 3u)
        {
            const uint row = thread * 9u;
            const uint targets = DisplacementEdgeCollapse(patchStates[DisplacementPatchEdgeVertex[row + 1u]].activity,
                patchStates[DisplacementPatchEdgeVertex[row + 2u]].activity,
                patchStates[DisplacementPatchEdgeVertex[row + 3u]].activity,
                patchStates[DisplacementPatchEdgeVertex[row + 4u]].activity,
                patchStates[DisplacementPatchEdgeVertex[row + 5u]].activity,
                patchStates[DisplacementPatchEdgeVertex[row + 6u]].activity,
                patchStates[DisplacementPatchEdgeVertex[row + 7u]].activity);

            for(uint position = 1u; position < 8u; ++position)
            {
                patchRemap[DisplacementPatchEdgeVertex[row + position]] =
                    DisplacementPatchEdgeVertex[row + ((targets >> (position * 4u)) & 0xFu)];
            }
        }

        GroupMemoryBarrierWithGroupSync();

        // The triangles that remain after the collapses, compacted in table order. (A group-wide mask rather than wave
        // intrinsics: how a mesh shader group's threads map to waves is not specified.)
        const uint word = DisplacementPatchTriangle[thread];
        drawnTriangle = uint3(patchRemap[word & 0xFFu], patchRemap[(word >> 8u) & 0xFFu], patchRemap[(word >> 16u) & 0xFFu]);
        kept = drawnTriangle.x != drawnTriangle.y && drawnTriangle.y != drawnTriangle.z && drawnTriangle.z != drawnTriangle.x;

        if(kept)
        {
            InterlockedOr(patchKept[thread >> 5u], 1u << (thread & 31u));
        }

        GroupMemoryBarrierWithGroupSync();
        const uint low = patchKept[0];
        const uint high = patchKept[1];
        triangleCount = countbits(low) + countbits(high);
        const uint below = (1u << (thread & 31u)) - 1u;
        triangleIndex = thread < 32u ? countbits(low & below) : countbits(low) + countbits(high & below);
    }

    SetMeshOutputCounts(active ? 45u : 0u, active ? triangleCount : 0u);

    if(active && thread < 45u)
    {
        BaseCorner corners[3] = {patchCorners[0], patchCorners[1], patchCorners[2]};
        outputVertices[thread] = DisplacementVertex(base, corners, patchCoordinates[thread], patchStates[thread]);
    }

    if(active && kept)
    {
        outputIndices[triangleIndex] = drawnTriangle;
        outputPrimitives[triangleIndex].primitiveID = primitiveID;
        outputPrimitives[triangleIndex].edgeFlags = base.flags;
    }
}

// --- Flat leaves ----------------------------------------------------------------------------------------------------------

[outputtopology("triangle")]
[numthreads(96, 1, 1)]
void MSFlat(uint3 group : SV_GroupID, uint thread : SV_GroupThreadID, out vertices VSOutput outputVertices[96],
    out indices uint3 outputIndices[32], out primitives DisplacementPrimitive outputPrimitives[32])
{
    const uint groupIndex = group.x + group.y * DisplacementGroupsPerRow;
    const uint flatCount = DrawCounter(DisplacementDrawFlatCount);
    const uint first = groupIndex * DisplacementFlatsPerGroup;

    const uint count = first < flatCount ? min(flatCount - first, DisplacementFlatsPerGroup) : 0u;
    SetMeshOutputCounts(count * 3u, count);
    const uint flat = thread / 3u;
    const uint corner = thread % 3u;

    if(flat >= count)
    {
        return;
    }

    ByteAddressBuffer order = ResourceDescriptorHeap[leafIndexBufferIndex];
    const uint leaf = order.Load((DrawCounter(DisplacementDrawFlatBase) + first + flat) * 4u);
    const DisplacementNode node = DisplacementLoadNode(flatBufferIndex, leaf);
    const DisplacementDraw record = LoadDraw();
    const DisplacementTriangleRecord loaded = DisplacementLoadTriangle(record.triangleBufferIndex, node.triangleIndex);
    const bool useColor = UsesVertexColor();
    BaseCorner corners[3] = {LoadBaseCorner(loaded.vertices.x, useColor), LoadBaseCorner(loaded.vertices.y, useColor),
        LoadBaseCorner(loaded.vertices.z, useColor)};
    outputVertices[thread] = DisplacementVertex(loaded.base, corners, node.corners[corner], node.states[corner]);

    if(corner == 0u)
    {
        outputIndices[flat] = uint3(thread, thread + 1u, thread + 2u);
        outputPrimitives[flat].primitiveID = node.triangleIndex - record.firstTriangle;
        outputPrimitives[flat].edgeFlags = loaded.base.flags;
    }
}
