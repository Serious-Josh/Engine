#ifndef ENGINE_DISPLACEMENT_EVALUATE_HLSLI
#define ENGINE_DISPLACEMENT_EVALUATE_HLSLI

// Close-range displacement: the one definition of the displaced surface (Close_Range_Displacement_Design.md §5, as
// refined in build/disp/PROGRESS.md "Implementation model"). Shared, unchanged, by the patch selection, the mesh shaders,
// the static ray tracing mesh builder and the CPU reference test, which compiles this file as C++ through a small shim
// (src/Renderer/tests/DisplacementHlslShim.h). So: no swizzles, no out parameters, no attributes (the DISPLACEMENT_*
// macros), and every value that two patches must agree on bitwise is `precise`.
//
// The includer defines, before including this file:
//   float2 DisplacementPyramidTexel(uint pyramidIndex, uint level, uint x, uint y)
// which returns (minimum, maximum) of the height texture's normalised value over one texel of the min/max pyramid
// (HeightPyramidBuild.hlsl): level 0 covers 4 x 4 texels of the height texture's mip 0, each level above twice that; and
//   float DisplacementHeightTexel(uint textureIndex, uint level, uint x, uint y)
// which returns the height texture's normalised value at one texel of its mip `level`. It defines, before or after:
//   DisplacementCornerPlanes DisplacementLoadCornerPlanes(uint cornerBase, uint welded)
// which returns a welded corner's sectors from the corner table (DisplacementSelect.hlsl's CornerHeights): each sector's
// direction and height (zero for none, and for every sector of a fading corner).
//
// The surface. A point of a base triangle has fixed-point barycentrics (i, j, k) with i + j + k = 2^24, exact in float.
// Its base position and displacement direction are the barycentric sums of the triangle's welded corners, its UV that of
// the triangle's own corners. The relief is s = heightScale * h + heightBias along the direction (the base mesh is the top
// of the relief by default). A lattice vertex v of birth depth b (the coarsest lattice that holds it) halves the edge
// between its two parents and is drawn at
//     P(v) = lerp((P(parent0) + P(parent1)) / 2, base(v) + d(v) * H(v), w(v))
// with H(v) the relief's own height at v, filtered at the drawn mesh's spacing (DisplacementPointHeight, "true heights"
// below) and w(v) its morph weight, the smaller of two ramps: the edge rule (0 while the edges v would create are shorter
// than the smallest edge drawn, T_px pixels, 1 once they are twice that) and the error rule (0 while the relief does not
// change along v's parent segment by more than the error threshold in pixels, 1 at twice that; DisplacementErrorWeight).
// The weight depends on v alone (its parent edge's length, its error and its distance from the camera), so every patch
// that holds v draws it at the same place, and the surface changes continuously as the camera moves. Flat relief draws as
// its base triangles; the drawn surface lies within the residual error of the relief, above or below it, and the residual
// march (DisplacementMesh.hlsl) covers that band.

#include "DisplacementPatchTable.hlsli"

#ifndef DISPLACEMENT_UNROLL
#define DISPLACEMENT_UNROLL [unroll]
#endif

#ifndef DISPLACEMENT_LOOP
#define DISPLACEMENT_LOOP [loop]
#endif

static const uint DisplacementLatticeBits = 24u;
static const uint DisplacementLatticeOne = 16777216u;
// 2^-24: a lattice coordinate times this is its exact barycentric weight.
static const float DisplacementLatticeUnit = 5.9604644775390625e-8f;
// Patches hold depths t to t + 3, and the lattice has 24 bits.
static const uint DisplacementMaximumTreeDepth = 21u;
// Splitting is decided over a node's bounds and must never miss a vertex whose weight is above 0: a small margin towards
// splitting covers the rounding between the two computations (over-splitting only draws a few more triangles).
static const float DisplacementSplitMargin = 0.999f;

// DisplacementSurface::flags.
static const uint DisplacementFadeOpenEdges = 1u;
static const uint DisplacementFadeSeams = 2u;
static const uint DisplacementTwoSided = 4u;

// DisplacementTriangle::flags: per base edge e (corner e to corner (e + 1) % 3), open (bit e: no neighbour, a
// non-manifold edge, or a neighbour outside the displaced submesh), UV seam (bit 3 + e) and sharp (bit 6 + e: the
// neighbour's plane turns by more than 30 degrees, Mesh.cpp's silhouette edge rule). Open and sharp edges are where a
// residual march's ray can leave the mesh (DisplacementResidualExits).
static const uint DisplacementEdgeOpenBit = 1u;
static const uint DisplacementEdgeSeamBit = 8u;
static const uint DisplacementEdgeSharpBit = 64u;

// Point kinds (DisplacementPointKind): 0-2 on base edge e, 3 interior, 4-6 corner c.
static const uint DisplacementPointInterior = 3u;
static const uint DisplacementPointCorner = 4u;

// An object-to-world transform: three rows of a 3 x 4 matrix.
struct DisplacementTransform
{
    float4 row0;
    float4 row1;
    float4 row2;
};

// The camera's half of the detail field, one per frame.
struct DisplacementField
{
    float3 cameraPosition;
    // Pixels per unit of world length at unit distance: internal height / (2 tan(fov_y / 2)).
    float focalPixels;
    // T_px: the smallest edge drawn, in pixels at the internal resolution (the quality guard scales it).
    float smallestEdgePixels;
    // A_geo: below this projected relief amplitude in pixels the surface flattens onto the base mesh (POM takes over).
    float geometryRangePixels;
    // The error rule's threshold: a vertex is drawn as geometry only where the relief's change along its parent segment
    // projects to more than this many pixels (metres of relief in a static field). 0: the edge rule alone.
    float errorThreshold;
};

// DISPLACEMENT_STATIC_FIELD (the ray tracing mesh build's own kernels, §5.10): the field has no camera,
// smallestEdgePixels is the finest edge in object units, and every vertex is drawn as geometry (the gate is 1). Only
// preprocessor blocks: even branches that fold away changed MSPatch's code and cost it about 0.2 ms.

// A displaced material on one mesh.
struct DisplacementSurface
{
    float heightScale;
    float heightBias;
    // The material's UV transform (MaterialUV): uv * scale + offset.
    float2 uvScale;
    float2 uvOffset;
    // The height texture's mip 0 and its min/max pyramid.
    uint heightWidth;
    uint heightHeight;
    uint pyramidIndex;
    uint pyramidLevelCount;
    uint flags;
    // The material's Geometry settings (phase 4): |heightScale| x geometry range (the gate's amplitude), the finest edge's
    // scale (1 / detail, or 1 / RT detail in a static field) and the morph ramp's slope (1 / morph smoothness).
    float gateHeight;
    float edgeScale;
    float morphSlope;
    // The height texture itself (its mips; DisplacementHeightTexel) for the vertices' true heights.
    uint heightTextureIndex;
    uint heightLevelCount;
    // The draw's first entry of the corner table (DisplacementLoadCornerPlanes).
    uint cornerBase;
};

// One base triangle as the evaluation reads it.
struct DisplacementTriangle
{
    // The welded corners (bitwise equal on every triangle that shares them) and their sector directions (the miter, or on
    // a hard edge this face's share of it; MeshDisplacementSectors).
    float3 position[3];
    float3 direction[3];
    // The welded corners' indices (the corner table's, DisplacementLoadCornerPlanes).
    uint welded[3];
    // This triangle's own mesh UVs.
    float2 uv[3];
    // R: the longest UV edge, in mesh UV units.
    float uvExtent;
    // DisplacementEdgeOpenBit / DisplacementEdgeSeamBit per edge.
    uint flags;
    // Per edge e, the triangle across it: its UVs at this edge's first and second corner (otherUV[2e], otherUV[2e + 1])
    // and at its corner opposite the edge (otherApex[e]), and its R. An open edge repeats this triangle's own values.
    float2 otherUV[6];
    float2 otherApex[3];
    float otherExtent[3];
    // Edge lengths (object units): this triangle's shortest and longest edge; per edge e, those of the triangle across e
    // (this one's on an open edge). Both sides of an edge read the same values for each triangle (the mesh data computes
    // them once). The true heights' UV density reads the longest edges (DisplacementUVDensity).
    float shortest;
    float longest;
    float otherShortest[3];
    float otherLongest[3];
    // Per edge e, the triangle across it: its sector directions at this edge's start and end (otherDirection[2e],
    // otherDirection[2e + 1]; this triangle's own on an open edge). Across a hard edge they differ from this triangle's,
    // and a point on it adds each side's height along its own (DisplacementPointOffset).
    float3 otherDirection[6];
    // Each corner's sector among its welded corner's (2 bits per corner; DisplacementSelect.hlsl's corner table).
    uint cornerSlots;
    // How much farther than its own directions a point of this triangle can move per unit of height (object space): the
    // other sectors' directions summed at its corners (corners and hard edges add their heights along them).
    float sectorReach;
};

// A drawn vertex, now and a frame ago.
struct DisplacementVertexState
{
    // Object space.
    float3 position;
    float3 previousPosition;
    // The height the vertex is drawn at (g, metres along d): the residual march's reference.
    float height;
    float previousHeight;
    // The morph weight now (0: still at its parents' midpoint).
    float weight;
    // The weight before DisplacementNeighbourCaps: above 0, the point is drawn on every patch edge that holds it.
    float activity;
};

uint DisplacementTrailingZeros(uint value)
{
    return value == 0u ? 32u : firstbitlow(value);
}

uint3 DisplacementMakeCoordinates(uint i, uint j)
{
    return uint3(i, j, DisplacementLatticeOne - i - j);
}

// The coarsest lattice depth that holds the point.
uint DisplacementBirthDepth(uint3 coordinates)
{
    const uint zeros = min(min(DisplacementTrailingZeros(coordinates.x), DisplacementTrailingZeros(coordinates.y)),
        DisplacementTrailingZeros(coordinates.z));
    return zeros >= DisplacementLatticeBits ? 0u : DisplacementLatticeBits - zeros;
}

uint DisplacementPointKind(uint3 coordinates)
{
    if(coordinates.x == DisplacementLatticeOne)
    {
        return DisplacementPointCorner;
    }

    if(coordinates.y == DisplacementLatticeOne)
    {
        return DisplacementPointCorner + 1u;
    }

    if(coordinates.z == DisplacementLatticeOne)
    {
        return DisplacementPointCorner + 2u;
    }

    if(coordinates.z == 0u)
    {
        return 0u;
    }

    if(coordinates.x == 0u)
    {
        return 1u;
    }

    if(coordinates.y == 0u)
    {
        return 2u;
    }

    return DisplacementPointInterior;
}

uint DisplacementCoordinate(uint3 coordinates, uint corner)
{
    return corner == 0u ? coordinates.x : (corner == 1u ? coordinates.y : coordinates.z);
}

// 2^-exponent, exact (no exp2 approximation): the box sizes of two patches must agree bitwise.
float DisplacementInversePowerOfTwo(uint exponent)
{
    return asfloat((127u - min(exponent, 126u)) << 23u);
}

// The barycentric sum of three corner values. A zero weight drops its term exactly and addition commutes, so the two
// triangles of an edge, whatever their corner order, compute bitwise equal points on it.
float3 DisplacementInterpolate3(float3 a, float3 b, float3 c, uint3 coordinates)
{
    precise const float weightA = float(coordinates.x) * DisplacementLatticeUnit;
    precise const float weightB = float(coordinates.y) * DisplacementLatticeUnit;
    precise const float weightC = float(coordinates.z) * DisplacementLatticeUnit;
    precise const float3 result = (a * weightA + b * weightB) + c * weightC;
    return result;
}

float2 DisplacementInterpolate2(float2 a, float2 b, float2 c, uint3 coordinates)
{
    precise const float weightA = float(coordinates.x) * DisplacementLatticeUnit;
    precise const float weightB = float(coordinates.y) * DisplacementLatticeUnit;
    precise const float weightC = float(coordinates.z) * DisplacementLatticeUnit;
    precise const float2 result = (a * weightA + b * weightB) + c * weightC;
    return result;
}

float3 DisplacementToWorld(DisplacementTransform transform, float3 position)
{
    precise const float3 world = float3(
        transform.row0.x * position.x + transform.row0.y * position.y + transform.row0.z * position.z + transform.row0.w,
        transform.row1.x * position.x + transform.row1.y * position.y + transform.row1.z * position.z + transform.row1.w,
        transform.row2.x * position.x + transform.row2.y * position.y + transform.row2.z * position.z + transform.row2.w);
    return world;
}

// The relief's extent in metres: (lowest, highest) of heightScale * h + heightBias.
float2 DisplacementReliefRange(DisplacementSurface surface)
{
    const float end = surface.heightBias + surface.heightScale;
    return float2(min(surface.heightBias, end), max(surface.heightBias, end));
}

// (lowest, highest) of the height texture's normalised value in a box of material UVs (centre `uv`, half-widths `halfU`,
// `halfV`), grown by the bilinear filter's reach. Reads 2 x 2 texels of the pyramid level whose texels span the box (more
// only where the box wraps around the texture's edge).
float2 DisplacementHeightBox(DisplacementSurface surface, float2 uv, float halfU, float halfV)
{
    const int width = int(surface.heightWidth);
    const int height = int(surface.heightHeight);

    // The texels a bilinear sample anywhere in the box reads (texel i spans [i, i + 1]). Precise: the selection and the
    // mesh shader evaluate the same vertices (a patch corner is an edge vertex of a coarser neighbour), and a multiply-add
    // fused in one and not the other moved a box edge across a texel line, a different height for the same vertex and a
    // crack of dotted pixels along the patch lines (Wood Floor; 2026-12-10).
    precise const float firstUCoordinate = (uv.x - halfU) * float(width) - 0.5f;
    precise const float lastUCoordinate = (uv.x + halfU) * float(width) - 0.5f;
    precise const float firstVCoordinate = (uv.y - halfV) * float(height) - 0.5f;
    precise const float lastVCoordinate = (uv.y + halfV) * float(height) - 0.5f;
    int firstU = int(floor(firstUCoordinate));
    int lastU = int(floor(lastUCoordinate)) + 1;
    int firstV = int(floor(firstVCoordinate));
    int lastV = int(floor(lastVCoordinate)) + 1;
    const bool wholeU = lastU - firstU + 1 >= width;
    const bool wholeV = lastV - firstV + 1 >= height;

    if(wholeU)
    {
        firstU = 0;
        lastU = width - 1;
    }

    if(wholeV)
    {
        firstV = 0;
        lastV = height - 1;
    }

    // The finest level whose blocks (4 << level texels) hold any span in at most two blocks.
    const uint span = uint(max(lastU - firstU, lastV - firstV));
    uint level = span <= 4u ? 0u : firstbithigh(span - 1u) - 1u;
    level = min(level, surface.pyramidLevelCount - 1u);
    const uint shift = level + 2u;

    // Each axis as up to two intervals of texels inside the texture (two where the box wraps around its edge).
    const int startU = ((firstU % width) + width) % width;
    const int endU = startU + (lastU - firstU);
    const int startV = ((firstV % height) + height) % height;
    const int endV = startV + (lastV - firstV);
    const uint intervalsU = endU < width ? 1u : 2u;
    const uint intervalsV = endV < height ? 1u : 2u;

    float highest = 0.0f;
    float lowest = 1.0f;

    DISPLACEMENT_LOOP
    for(uint intervalU = 0u; intervalU < intervalsU; ++intervalU)
    {
        const int fromU = intervalU == 0u ? startU : 0;
        const int toU = intervalU == 0u ? min(endU, width - 1) : endU - width;

        DISPLACEMENT_LOOP
        for(uint intervalV = 0u; intervalV < intervalsV; ++intervalV)
        {
            const int fromV = intervalV == 0u ? startV : 0;
            const int toV = intervalV == 0u ? min(endV, height - 1) : endV - height;

            DISPLACEMENT_LOOP
            for(uint blockU = uint(fromU) >> shift; blockU <= (uint(toU) >> shift); ++blockU)
            {
                DISPLACEMENT_LOOP
                for(uint blockV = uint(fromV) >> shift; blockV <= (uint(toV) >> shift); ++blockV)
                {
                    const float2 texel = DisplacementPyramidTexel(surface.pyramidIndex, level, blockU, blockV);
                    lowest = min(lowest, texel.x);
                    highest = max(highest, texel.y);
                }
            }
        }
    }

    return float2(lowest, highest);
}

// (lowest, highest) of the relief (metres) in a box of material UVs, as DisplacementHeightBox.
float2 DisplacementHeightRangeIn(DisplacementSurface surface, float2 uv, float halfU, float halfV)
{
    const float2 normalised = DisplacementHeightBox(surface, uv, halfU, halfV);
    const float lowEnd = surface.heightScale * normalised.x + surface.heightBias;
    const float highEnd = surface.heightScale * normalised.y + surface.heightBias;
    return float2(min(lowEnd, highEnd), max(lowEnd, highEnd));
}

// R of a triangle: its longest UV edge.
float DisplacementUVExtent(float2 uv0, float2 uv1, float2 uv2)
{
    return max(max(length(uv1 - uv0), length(uv2 - uv1)), length(uv0 - uv2));
}

// The deepest birth depth worth drawing for a UV extent R: a segment of about half a height texel.
uint DisplacementDepthLimit(DisplacementSurface surface, float extent)
{
    const float texels = extent * max(abs(surface.uvScale.x) * float(surface.heightWidth),
        abs(surface.uvScale.y) * float(surface.heightHeight));
    const uint limit = uint(ceil(log2(max(texels, 1.0f)))) + 1u;
    return clamp(limit, 1u, DisplacementLatticeBits);
}

// The UV extent that bounds a point's one-ring: its triangle's, the larger of both sides' on a base edge.
float DisplacementPointExtent(DisplacementTriangle base, uint kind)
{
    return kind < DisplacementPointInterior ? max(base.uvExtent, base.otherExtent[kind]) : base.uvExtent;
}

// How much of the relief is drawn as geometry at a distance: 0 where the relief's projected amplitude is under A_geo
// pixels, 1 from twice that.
float DisplacementGate(DisplacementField field, DisplacementSurface surface, float distance)
{
#ifdef DISPLACEMENT_STATIC_FIELD
    return 1.0f;
#endif

    precise const float amplitude = surface.gateHeight * field.focalPixels / max(distance, 1.0e-6f);
    precise const float gate = saturate(log2(amplitude / field.geometryRangePixels));
    return gate;
}

// The world length of 2 * T_px pixels at a distance (twice the finest edge in a static field).
float DisplacementTargetSpacing(DisplacementField field, DisplacementSurface surface, float distance)
{
#ifdef DISPLACEMENT_STATIC_FIELD
    return 2.0f * field.smallestEdgePixels * surface.edgeScale;
#endif

    return 2.0f * field.smallestEdgePixels * surface.edgeScale * max(distance, 1.0e-6f) / field.focalPixels;
}

#if defined(DISPLACEMENT_ANGLE_SPLIT)
// DISPLACEMENT_ANGLE_SPLIT (ENGINE_DISPLACEMENT_ANGLE_SPLIT=1, an experiment, off by default): a parent edge counts as
// its length x sqrt(|cos|), cos between the surface's displacement direction and the view ray at the point: the edge of
// a square with the projected area of a triangle seen at that angle, so a grazing surface draws about as many triangles
// per pixel as one seen head on. Every input is shared by the triangles on both sides of a base edge (welded directions,
// base positions), so the surface stays watertight. Floored at 1/16: edges at most 4x longer.
static const float DisplacementMinimumViewCosine = 1.0f / 16.0f;

float3 DisplacementDirectionToWorld(DisplacementTransform transform, float3 direction)
{
    return float3(dot(transform.row0.xyz, direction), dot(transform.row1.xyz, direction),
        dot(transform.row2.xyz, direction));
}

float DisplacementViewCosine(DisplacementField field, float3 worldBase, float3 worldDirection)
{
    const float3 ray = worldBase - field.cameraPosition;
    return abs(dot(worldDirection, ray)) * rsqrt(max(dot(worldDirection, worldDirection) * dot(ray, ray), 1.0e-30f));
}

float DisplacementForeshortening(float viewCosine)
{
    return sqrt(clamp(viewCosine, DisplacementMinimumViewCosine, 1.0f));
}

// The factor at a lattice point (base position and direction in object space).
float DisplacementPointForeshortening(DisplacementField field, DisplacementTransform transform, float3 basePosition,
    float3 direction)
{
    return DisplacementForeshortening(DisplacementViewCosine(field, DisplacementToWorld(transform, basePosition),
        DisplacementDirectionToWorld(transform, direction)));
}
#endif

// w(v): 0 while v's parent edge is at most 2 T_px pixels long (v would make T_px edges), 1 from 4 T_px; capped by the
// gate and by the depth limit.
float DisplacementMorphWeight(DisplacementField field, DisplacementSurface surface, float3 worldBase,
    float parentEdgeLength, uint birth, uint depthLimit)
{
    if(birth > depthLimit)
    {
        return 0.0f;
    }

    precise const float distance = length(worldBase - field.cameraPosition);
    // Morph smoothness s stretches the ramp to s octaves; where it starts (the split rule) does not move.
    precise const float weight = saturate(log2(parentEdgeLength / DisplacementTargetSpacing(field, surface, distance)) *
        surface.morphSlope);
    return min(weight, DisplacementGate(field, surface, distance));
}

// Bounds of how much a transform stretches any object-space length: (lowest, highest) singular value, from Gershgorin
// discs of M^T M (exact for a rotation with axis scales; a shear only loosens them).
float2 DisplacementScaleBounds(DisplacementTransform transform)
{
    // Precise, as every input of a height: each kernel that evaluates a point must compute the same bits.
    const float3 column0 = float3(transform.row0.x, transform.row1.x, transform.row2.x);
    const float3 column1 = float3(transform.row0.y, transform.row1.y, transform.row2.y);
    const float3 column2 = float3(transform.row0.z, transform.row1.z, transform.row2.z);
    precise const float g00 = dot(column0, column0);
    precise const float g11 = dot(column1, column1);
    precise const float g22 = dot(column2, column2);
    precise const float g01 = abs(dot(column0, column1));
    precise const float g02 = abs(dot(column0, column2));
    precise const float g12 = abs(dot(column1, column2));
    precise const float lowest = min(min(g00 - g01 - g02, g11 - g01 - g12), g22 - g02 - g12);
    precise const float highest = max(max(g00 + g01 + g02, g11 + g01 + g12), g22 + g02 + g12);
    // A little under / over, for the rounding of the products above.
    precise const float2 bounds = float2(sqrt(max(lowest, 0.0f)) * 0.999f, sqrt(max(highest, 0.0f)) * 1.001f);
    return bounds;
}

// --- True heights ---------------------------------------------------------------------------------------------------------
//
// A drawn vertex sits at the relief's own height at its point: the height texture filtered at the drawn mesh's spacing
// (DisplacementHeightLevel), not an upper bound over a box. Flat relief therefore draws flat, wherever it is, and a hard
// edge of the relief with no bar along it stays a straight edge (Rusty_Metal_Grid on the Grid Wall; 2026-12-10). The
// drawn surface lies within the residual error of the relief, above or below it; the residual march covers that band
// both ways (DisplacementMesh.hlsl).

// One bilinear sample of the height texture's mip `level` (normalised height), wrapping as the material's sampler does.
// Every input is shared by the patches that hold a point, and the arithmetic is precise, so they read the same bits.
float DisplacementBilinearHeight(DisplacementSurface surface, float2 uv, uint level)
{
    const int width = int(max(surface.heightWidth >> level, 1u));
    const int height = int(max(surface.heightHeight >> level, 1u));
    precise const float u = uv.x * float(width) - 0.5f;
    precise const float v = uv.y * float(height) - 0.5f;
    const float floorU = floor(u);
    const float floorV = floor(v);
    precise const float fractionU = u - floorU;
    precise const float fractionV = v - floorV;
    // Wrapped texel indices (any sign; a huge UV loses only its sub-texel position, as the sampler's would).
    const int firstU = ((int(fmod(floorU, float(width))) % width) + width) % width;
    const int firstV = ((int(fmod(floorV, float(height))) % height) + height) % height;
    const int nextU = firstU + 1 < width ? firstU + 1 : 0;
    const int nextV = firstV + 1 < height ? firstV + 1 : 0;
    const float h00 = DisplacementHeightTexel(surface.heightTextureIndex, level, uint(firstU), uint(firstV));
    const float h10 = DisplacementHeightTexel(surface.heightTextureIndex, level, uint(nextU), uint(firstV));
    const float h01 = DisplacementHeightTexel(surface.heightTextureIndex, level, uint(firstU), uint(nextV));
    const float h11 = DisplacementHeightTexel(surface.heightTextureIndex, level, uint(nextU), uint(nextV));
    precise const float top = h00 + (h10 - h00) * fractionU;
    precise const float bottom = h01 + (h11 - h01) * fractionU;
    precise const float result = top + (bottom - top) * fractionV;
    return result;
}

// The relief (metres) at mesh UV `meshUV`, filtered at the fractional mip `level` (trilinear).
float DisplacementReliefAt(DisplacementSurface surface, float2 meshUV, float level)
{
    precise const float2 uv = meshUV * surface.uvScale + surface.uvOffset;
    const float lastLevel = float(max(surface.heightLevelCount, 1u) - 1u);
    precise const float clamped = clamp(level, 0.0f, lastLevel);
#if defined(DISPLACEMENT_HARDWARE_HEIGHTS)
    const float normalised = DisplacementSampleHeight(surface.heightTextureIndex, uv, clamped);
#else
    // The reference (CPU tests): the same filter from the texels.
    const float coarse = floor(clamped);
    precise const float blend = clamped - coarse;
    precise float normalised = DisplacementBilinearHeight(surface, uv, uint(coarse));

    if(blend > 0.0f)
    {
        const float finer = normalised;
        const float coarser = DisplacementBilinearHeight(surface, uv, uint(coarse) + 1u);
        normalised = finer + (coarser - finer) * blend;
    }
#endif

    precise const float relief = surface.heightScale * normalised + surface.heightBias;
    return relief;
}

// UV per object unit, as the drawn mesh's density sees it: a triangle's R over its longest edge; on a base edge the larger
// of both sides' (both compute the same pair from the shared records).
float DisplacementUVDensity(DisplacementTriangle base, uint kind)
{
    precise const float own = base.uvExtent / max(base.longest, 1.0e-30f);

    if(kind >= DisplacementPointInterior)
    {
        return own;
    }

    precise const float other = base.otherExtent[kind] / max(base.otherLongest[kind], 1.0e-30f);
    return max(own, other);
}

// The mip a drawn vertex's height reads at a distance: the height texture filtered over about one finest drawn edge (T_px
// pixels there; the finest edge in a static field), so a vertex follows the relief as the mesh around it can draw it. It
// moves with the camera continuously, so heights never pop. density: DisplacementUVDensity's.
float DisplacementHeightLevel(DisplacementField field, DisplacementSurface surface, float2 scale, float distance,
    float density)
{
    precise const float spacing = 0.5f * DisplacementTargetSpacing(field, surface, distance) / max(scale.y, 1.0e-30f);
    precise const float texels = spacing * density * max(abs(surface.uvScale.x) * float(surface.heightWidth),
        abs(surface.uvScale.y) * float(surface.heightHeight));
    precise const float level = log2(max(texels, 1.0e-30f));
    return level;
}

// How far (mesh UV, per axis) a height read at mip `level` reaches from its point: the bilinear footprint at the coarser of
// the trilinear sample's two levels, 1.5 texels of that level each way (DisplacementHeightBox adds mip 0's own reach).
float2 DisplacementLevelReach(DisplacementSurface surface, float level)
{
    const float lastLevel = float(max(surface.heightLevelCount, 1u) - 1u);
    const uint coarser = uint(ceil(clamp(level, 0.0f, lastLevel)));
    // 2^coarser, exact.
    precise const float texels = 1.5f * asfloat((127u + min(coarser, 100u)) << 23u);
    return float2(texels / max(abs(surface.uvScale.x) * float(surface.heightWidth), 1.0e-30f),
        texels / max(abs(surface.uvScale.y) * float(surface.heightHeight), 1.0e-30f));
}

// The other side's UV of a point on base edge e (DisplacementTriangle::otherUV), bitwise as that triangle interpolates it.
float2 DisplacementOtherUV(DisplacementTriangle base, uint3 coordinates, uint edge)
{
    precise const float startWeight = float(DisplacementCoordinate(coordinates, edge)) * DisplacementLatticeUnit;
    precise const float endWeight = float(DisplacementCoordinate(coordinates, (edge + 1u) % 3u)) *
        DisplacementLatticeUnit;
    precise const float2 otherUV = base.otherUV[edge * 2u] * startWeight + base.otherUV[edge * 2u + 1u] * endWeight;
    return otherUV;
}

// The sector of a triangle's corner among its welded corner's (DisplacementTriangle::cornerSlots).
uint DisplacementCornerSector(DisplacementTriangle base, uint corner)
{
    return (base.cornerSlots >> (corner * 2u)) & 3u;
}

// Whether a base edge's two sides displace along different sector directions at one of its ends (a hard edge: the faces'
// authored normals differ there). Both sides compare the same pair of directions.
bool DisplacementSameBits(float3 a, float3 b)
{
    return asuint(a.x) == asuint(b.x) && asuint(a.y) == asuint(b.y) && asuint(a.z) == asuint(b.z);
}

bool DisplacementEdgeSplit(DisplacementTriangle base, uint edge)
{
    const uint next = (edge + 1u) % 3u;
    return !DisplacementSameBits(base.direction[edge], base.otherDirection[edge * 2u]) ||
        !DisplacementSameBits(base.direction[next], base.otherDirection[edge * 2u + 1u]);
}

// Hard edges (DisplacementEdgeSplit) are drawn this much finer than the target spacing: a step in the relief at the
// edge becomes a slope one vertex spacing wide (each face's height reaches the edge only at its own vertices), and a
// finer row there keeps that slope short. Points on such an edge stretch their parent edge by it
// (DisplacementPointWeights), and a node touching one its split test (DisplacementNodeEdgeRefinement), so the node splits
// before any of its edge's points could be drawn.
static const float DisplacementHardEdgeRefinement = 2.0f;

// The factor a node's split test stretches its edges by: DisplacementHardEdgeRefinement where one of the node's edges
// lies on a hard base edge, else 1.
float DisplacementNodeEdgeRefinement(DisplacementTriangle base, uint3 corner0, uint3 corner1, uint3 corner2)
{
    DISPLACEMENT_UNROLL
    for(uint edge = 0u; edge < 3u; ++edge)
    {
        // Edge e runs from corner e to corner e + 1: its points have coordinate e + 2 at zero.
        const uint across = (edge + 2u) % 3u;
        const uint onEdge = (DisplacementCoordinate(corner0, across) == 0u ? 1u : 0u) +
            (DisplacementCoordinate(corner1, across) == 0u ? 1u : 0u) +
            (DisplacementCoordinate(corner2, across) == 0u ? 1u : 0u);

        if(onEdge >= 2u && DisplacementEdgeSplit(base, edge))
        {
            return DisplacementHardEdgeRefinement;
        }
    }

    return 1.0f;
}

// A welded corner's sectors (DisplacementLoadCornerPlanes): each one's direction and height at the corner.
struct DisplacementCornerPlanes
{
    float3 direction[4];
    float height[4];
};

DisplacementCornerPlanes DisplacementLoadCornerPlanes(uint cornerBase, uint welded);

// The clip of a point's offset against the displaced planes of the faces across hard edges (patch 17). A face's relief
// moves along its own normal, so where the neighbouring face sits lower at the edge (an inset side beside a raised top),
// the points of this face within that height difference of the edge would lie beyond the neighbour's displaced plane: a
// thin lip overhanging the edge, folded back to the crease (and, beside a raised neighbour on a concave edge, sunk behind
// it). Such a point slides along the neighbour's direction (w_B: it keeps this face's height, n_A . w_B = 0) onto the
// neighbour's plane, n_B . p = h_B, measured as s = w_B . (p - foot) / |w_B|^2; a point behind a convex edge's plane
// (s <= 0) stays at or behind it, one in front of a concave edge's at or in front. Interior points clip against this
// triangle's hard edges, at the neighbour's height across from them (the edge point on the line from the opposite
// corner). Near a corner of several sectors (within DisplacementCornerClipReach of the relief's range) every point also
// clips against the corner's other sectors at their corner heights (the corner table): faces that meet this triangle
// only at the corner, and the points on its non-hard edges, which both triangles beside them clip the same way (the
// edge's two corners, in welded order). Points farther than the relief's range from every hard edge are left alone.
static const float DisplacementCornerClipReach = 4.0f;

float3 DisplacementClipPlane(float3 offset, float3 basePosition, float3 foot, float3 direction, float height)
{
    precise const float length2 = dot(direction, direction);

    if(!(length2 > 1.0e-12f))
    {
        return offset;
    }

    precise const float s = dot(direction, (basePosition + offset) - foot) / length2;

    if(s <= 0.0f ? s > height : s < height)
    {
        precise const float3 clipped = offset + direction * (height - s);
        return clipped;
    }

    return offset;
}

float3 DisplacementClipCorner(DisplacementSurface surface, DisplacementTriangle base, uint corner, float3 basePosition,
    float3 offset, float reach)
{
    const float3 toCorner = basePosition - base.position[corner];

    if(!(dot(toCorner, toCorner) <= reach * reach))
    {
        return offset;
    }

    const DisplacementCornerPlanes planes = DisplacementLoadCornerPlanes(surface.cornerBase, base.welded[corner]);
    const uint own = DisplacementCornerSector(base, corner);
    float3 result = offset;

    DISPLACEMENT_UNROLL
    for(uint slot = 0u; slot < 4u; ++slot)
    {
        if(slot != own)
        {
            result = DisplacementClipPlane(result, basePosition, base.position[corner], planes.direction[slot],
                planes.height[slot]);
        }
    }

    return result;
}

float3 DisplacementClipToNeighbours(DisplacementSurface surface, DisplacementTriangle base, uint3 coordinates, uint kind,
    float level, float3 basePosition, float3 offset)
{
    if(!(base.sectorReach > 0.0f))
    {
        return offset;
    }

    const float2 range = DisplacementReliefRange(surface);
    float3 result = offset;

    if(kind == DisplacementPointInterior)
    {
        DISPLACEMENT_UNROLL
        for(uint edge = 0u; edge < 3u; ++edge)
        {
            if(!DisplacementEdgeSplit(base, edge))
            {
                continue;
            }

            const uint next = (edge + 1u) % 3u;
            precise const float start = float(DisplacementCoordinate(coordinates, edge));
            precise const float end = float(DisplacementCoordinate(coordinates, next));
            precise const float t = end / (start + end);
            precise const float3 direction = base.otherDirection[edge * 2u] * (1.0f - t) +
                base.otherDirection[edge * 2u + 1u] * t;
            precise const float3 foot = base.position[edge] * (1.0f - t) + base.position[next] * t;
            precise const float length2 = dot(direction, direction);

            if(!(length2 > 1.0e-12f))
            {
                continue;
            }

            // Only a point within the relief's range of the neighbour's plane can cross it: read its height then.
            precise const float s = dot(direction, (basePosition + result) - foot) / length2;

            if(s <= 0.0f ? s <= range.x : s >= range.y)
            {
                continue;
            }

            const bool seam = (base.flags & (DisplacementEdgeSeamBit << edge)) != 0u;
            const float2 startUV = seam ? base.otherUV[edge * 2u] : base.uv[edge];
            const float2 endUV = seam ? base.otherUV[edge * 2u + 1u] : base.uv[next];
            const float height = DisplacementReliefAt(surface, startUV * (1.0f - t) + endUV * t, level);
            result = DisplacementClipPlane(result, basePosition, foot, direction, height);
        }
    }

    const float reach = DisplacementCornerClipReach * max(abs(range.x), abs(range.y));

    if(kind == DisplacementPointInterior)
    {
        DISPLACEMENT_UNROLL
        for(uint corner = 0u; corner < 3u; ++corner)
        {
            result = DisplacementClipCorner(surface, base, corner, basePosition, result, reach);
        }
    }
    else
    {
        // A point on a non-hard edge: its two corners, in welded order (both triangles beside it agree).
        const uint first = base.welded[kind] < base.welded[(kind + 1u) % 3u] ? kind : (kind + 1u) % 3u;
        const uint second = first == kind ? (kind + 1u) % 3u : kind;
        result = DisplacementClipCorner(surface, base, first, basePosition, result, reach);
        result = DisplacementClipCorner(surface, base, second, basePosition, result, reach);
    }

    return result;
}

// A point's drawn offset from its base position (object space) and its height H(v) on its triangle.
struct DisplacementOffset
{
    float3 offset;
    float height;
};

DisplacementOffset DisplacementMakeOffset(float3 offset, float height)
{
    DisplacementOffset result;
    result.offset = offset;
    result.height = height;
    return result;
}

// The drawn offset (object space) of a point that is not a base corner (corners: DisplacementCornerHeight, through
// DisplacementSelect.hlsl's corner table), `distance` from the camera, and its height H(v) on this triangle (the
// residual march's reference): the relief at the point along the interpolated sector direction. On a base edge both
// triangles compute the same offset: across an ordinary edge the UV and directions are the same; across a UV seam H is
// the mean of both sides' (each side's own texture position); across a hard edge (DisplacementEdgeSplit) each side's
// relief moves along its own face's direction, so the edge sits where the two faces' displaced planes meet (a raised
// face beside a flat one keeps its square corner; one height along the miter pushed it out diagonally, a sloped wedge);
// an open edge and a faded seam stay on the base surface (the material's fades), so they meet whatever lies beside them.
DisplacementOffset DisplacementPointOffset(DisplacementField field, DisplacementTransform transform, DisplacementSurface surface,
    DisplacementTriangle base, uint3 coordinates, uint kind, float distance)
{
    const float level = DisplacementHeightLevel(field, surface, DisplacementScaleBounds(transform), distance,
        DisplacementUVDensity(base, kind));
    const float2 uv = DisplacementInterpolate2(base.uv[0], base.uv[1], base.uv[2], coordinates);
    const float3 basePosition = DisplacementInterpolate3(base.position[0], base.position[1], base.position[2],
        coordinates);
    const float3 direction = DisplacementInterpolate3(base.direction[0], base.direction[1], base.direction[2],
        coordinates);
    float height = 0.0f;

    if(kind < DisplacementPointInterior)
    {
        const uint edge = kind;
        const bool open = (base.flags & (DisplacementEdgeOpenBit << edge)) != 0u;
        const bool seam = (base.flags & (DisplacementEdgeSeamBit << edge)) != 0u;

        if(open)
        {
            height = (surface.flags & DisplacementFadeOpenEdges) != 0u ? 0.0f : DisplacementReliefAt(surface, uv, level);
            return DisplacementMakeOffset(direction * height, height);
        }

        if(seam && (surface.flags & DisplacementFadeSeams) != 0u)
        {
            return DisplacementMakeOffset(float3(0.0f, 0.0f, 0.0f), 0.0f);
        }

        if(DisplacementEdgeSplit(base, edge))
        {
            const uint next = (edge + 1u) % 3u;
            const float own = DisplacementReliefAt(surface, uv, level);
            const float other = seam ? DisplacementReliefAt(surface, DisplacementOtherUV(base, coordinates, edge), level) :
                own;
            precise const float startWeight = float(DisplacementCoordinate(coordinates, edge)) * DisplacementLatticeUnit;
            precise const float endWeight = float(DisplacementCoordinate(coordinates, next)) * DisplacementLatticeUnit;
            // An end where both sides share a direction (a hard edge dying out into a smooth one) splits it in halves,
            // so the two heights average there, as across an ordinary seam.
            const bool sharedStart = DisplacementSameBits(base.direction[edge], base.otherDirection[edge * 2u]);
            const bool sharedEnd = DisplacementSameBits(base.direction[next], base.otherDirection[edge * 2u + 1u]);
            const float3 ownStart = sharedStart ? base.direction[edge] * 0.5f : base.direction[edge];
            const float3 ownEnd = sharedEnd ? base.direction[next] * 0.5f : base.direction[next];
            const float3 otherStart = sharedStart ? ownStart : base.otherDirection[edge * 2u];
            const float3 otherEnd = sharedEnd ? ownEnd : base.otherDirection[edge * 2u + 1u];
            precise const float3 ownDirection = ownStart * startWeight + ownEnd * endWeight;
            precise const float3 otherDirection = otherStart * startWeight + otherEnd * endWeight;
            // Each side sums the same two products (in its own order; the sum is the same bits).
            precise const float3 offset = ownDirection * own + otherDirection * other;
            return DisplacementMakeOffset(offset, own);
        }

        if(seam)
        {
            const float own = DisplacementReliefAt(surface, uv, level);
            const float other = DisplacementReliefAt(surface, DisplacementOtherUV(base, coordinates, edge), level);
            precise const float mean = (own + other) * 0.5f;
            return DisplacementMakeOffset(DisplacementClipToNeighbours(surface, base, coordinates, kind, level,
                basePosition, direction * mean), mean);
        }
    }

    height = DisplacementReliefAt(surface, uv, level);
    return DisplacementMakeOffset(DisplacementClipToNeighbours(surface, base, coordinates, kind, level, basePosition,
        direction * height), height);
}

// A base corner's offer to its welded vertex's height (DisplacementSelect.hlsl's corner table keeps the highest offer of
// the triangles around it, so every one of them draws the corner at the same height): the relief at this triangle's UV of
// the corner.
float DisplacementCornerHeight(DisplacementField field, DisplacementTransform transform, DisplacementSurface surface,
    DisplacementTriangle base, uint corner)
{
    const float distance = length(DisplacementToWorld(transform, base.position[corner]) - field.cameraPosition);
    const float level = DisplacementHeightLevel(field, surface, DisplacementScaleBounds(transform), distance,
        DisplacementUVDensity(base, DisplacementPointInterior));
    return DisplacementReliefAt(surface, base.uv[corner], level);
}

// --- Error-driven refinement ------------------------------------------------------------------------------------------------
//
// A vertex is drawn as geometry only where the relief changes under it. Its error is the relief's range (metres; the
// min/max pyramid) over the segment between its two parents, which it halves, grown by the reach of the filtered height
// reads (DisplacementLevelReach: a vertex beside a bar reads some of the bar). A segment over flat relief has no error, so
// its vertex stays at its parents' midpoint, and a patch tree over flat relief never splits: flat regions draw as their
// base triangles, whatever the camera. Every vertex a node's children add lies on a segment inside the node, so the
// relief's range over the node's UV box, grown by the reach at the node's farthest point, bounds their errors
// (DisplacementNodeError; the pyramid's aligned blocks make a box's range at least that of any box inside it).

// A huge error: always refined (by the edge rule alone).
static const float DisplacementUnboundedError = 1.0e30f;

// The two parents of a lattice point that is not a base corner: the points one step away along the two axes whose
// coordinates are odd multiples of its step (exactly two of the three are odd).
uint3 DisplacementParent(uint3 coordinates, uint birth, bool second)
{
    const uint step = 1u << (DisplacementLatticeBits - birth);
    const uint oddX = (coordinates.x >> (DisplacementLatticeBits - birth)) & 1u;
    const uint oddZ = (coordinates.z >> (DisplacementLatticeBits - birth)) & 1u;
    const uint3 first = oddX != 0u ? uint3(step, 0u, 0u) : uint3(0u, step, 0u);
    const uint3 other = oddZ != 0u ? uint3(0u, 0u, step) : uint3(0u, step, 0u);
    return second ? coordinates - first + other : coordinates + first - other;
}

// The relief's range (metres) over a box of mesh UVs (lowest corner `low`, highest `high`), grown by a hair for the
// rounding of interpolated UVs (a box must hold every box inside it).
float DisplacementRangeOver(DisplacementSurface surface, float2 low, float2 high)
{
    precise const float2 centre = (low + high) * 0.5f;
    precise const float2 halfSize = (high - low) * 0.5f;
    precise const float2 margin = float2(abs(centre.x), abs(centre.y)) * 4.0e-7f + float2(1.0e-9f, 1.0e-9f) +
        halfSize * 1.0e-4f;
    precise const float2 uv = centre * surface.uvScale + surface.uvOffset;
    precise const float halfU = (halfSize.x + margin.x) * abs(surface.uvScale.x);
    precise const float halfV = (halfSize.y + margin.y) * abs(surface.uvScale.y);
    const float2 range = DisplacementHeightRangeIn(surface, uv, halfU, halfV);
    return range.y - range.x;
}

// Whether a base edge's points take both sides' relief (a UV seam whose relief is not faded): their errors are unbounded,
// so the edge refines by the edge rule alone and its two sides need not agree on a range in two different UV charts.
bool DisplacementEdgeUnbounded(DisplacementSurface surface, DisplacementTriangle base, uint edge)
{
    return (base.flags & (DisplacementEdgeOpenBit << edge)) == 0u &&
        (base.flags & (DisplacementEdgeSeamBit << edge)) != 0u && (surface.flags & DisplacementFadeSeams) == 0u;
}

// A lattice point's error (metres) at `distance` from the camera. Shared by both sides of a base edge (the same UVs and
// density across an ordinary edge; points on an open edge or a faded seam stay on the base surface and have none).
float DisplacementPointError(DisplacementField field, DisplacementSurface surface, float2 scale, DisplacementTriangle base,
    uint3 coordinates, uint birth, uint kind, float distance)
{
    if(kind < DisplacementPointInterior)
    {
        const uint edge = kind;

        if(DisplacementEdgeUnbounded(surface, base, edge))
        {
            return DisplacementUnboundedError;
        }

        const bool open = (base.flags & (DisplacementEdgeOpenBit << edge)) != 0u;
        const bool seam = (base.flags & (DisplacementEdgeSeamBit << edge)) != 0u;

        if((open && (surface.flags & DisplacementFadeOpenEdges) != 0u) || (!open && seam))
        {
            return 0.0f;
        }
    }

    const float2 reach = DisplacementLevelReach(surface, DisplacementHeightLevel(field, surface, scale, distance,
        DisplacementUVDensity(base, kind)));
    const float2 uv0 = DisplacementInterpolate2(base.uv[0], base.uv[1], base.uv[2],
        DisplacementParent(coordinates, birth, false));
    const float2 uv1 = DisplacementInterpolate2(base.uv[0], base.uv[1], base.uv[2],
        DisplacementParent(coordinates, birth, true));
    return DisplacementRangeOver(surface, min(uv0, uv1) - reach, max(uv0, uv1) + reach);
}

// A node's error bound (metres): the relief's range over its UV box grown by the reach at its farthest point (the largest
// density of its triangle's points), unbounded where one of its edges lies on a base edge whose points are unbounded
// (DisplacementEdgeUnbounded).
float DisplacementNodeError(DisplacementField field, DisplacementTransform transform, DisplacementSurface surface,
    DisplacementTriangle base, uint3 corner0, uint3 corner1, uint3 corner2)
{
    // Base edge e runs from corner e to corner e + 1; its points have coordinate (e + 2) % 3 at 0.
    const uint3 onEdge = uint3((corner0.z == 0u ? 1u : 0u) + (corner1.z == 0u ? 1u : 0u) + (corner2.z == 0u ? 1u : 0u),
        (corner0.x == 0u ? 1u : 0u) + (corner1.x == 0u ? 1u : 0u) + (corner2.x == 0u ? 1u : 0u),
        (corner0.y == 0u ? 1u : 0u) + (corner1.y == 0u ? 1u : 0u) + (corner2.y == 0u ? 1u : 0u));

    if((onEdge.x >= 2u && DisplacementEdgeUnbounded(surface, base, 0u)) ||
        (onEdge.y >= 2u && DisplacementEdgeUnbounded(surface, base, 1u)) ||
        (onEdge.z >= 2u && DisplacementEdgeUnbounded(surface, base, 2u)))
    {
        return DisplacementUnboundedError;
    }

    // The distance is convex: its largest value over the node is at a corner (a little more for rounding).
    const float3 world0 = DisplacementToWorld(transform, DisplacementInterpolate3(base.position[0], base.position[1],
        base.position[2], corner0));
    const float3 world1 = DisplacementToWorld(transform, DisplacementInterpolate3(base.position[0], base.position[1],
        base.position[2], corner1));
    const float3 world2 = DisplacementToWorld(transform, DisplacementInterpolate3(base.position[0], base.position[1],
        base.position[2], corner2));
    const float farthest = max(max(length(world0 - field.cameraPosition), length(world1 - field.cameraPosition)),
        length(world2 - field.cameraPosition)) * 1.001f + 1.0e-6f;
    const float density = max(max(DisplacementUVDensity(base, 0u), DisplacementUVDensity(base, 1u)),
        DisplacementUVDensity(base, 2u)) * 1.001f;
    const float2 reach = DisplacementLevelReach(surface, DisplacementHeightLevel(field, surface,
        DisplacementScaleBounds(transform), farthest, density));

    const float2 uv0 = DisplacementInterpolate2(base.uv[0], base.uv[1], base.uv[2], corner0);
    const float2 uv1 = DisplacementInterpolate2(base.uv[0], base.uv[1], base.uv[2], corner1);
    const float2 uv2 = DisplacementInterpolate2(base.uv[0], base.uv[1], base.uv[2], corner2);
    return DisplacementRangeOver(surface, min(min(uv0, uv1), uv2) - reach, max(max(uv0, uv1), uv2) + reach);
}

// How much of a vertex's error ramp it has reached: 0 while its error projects to at most the threshold (pixels at the
// internal resolution; metres in a static field), 1 from twice that (with the morph slope, as the edge rule). A field
// without a threshold (0) refines by the edge rule alone.
float DisplacementErrorWeight(DisplacementField field, DisplacementSurface surface, float error, float distance)
{
    if(!(field.errorThreshold > 0.0f))
    {
        return 1.0f;
    }

#ifdef DISPLACEMENT_STATIC_FIELD
    precise const float projected = error;
#else
    precise const float projected = error * field.focalPixels / max(distance, 1.0e-6f);
#endif
    precise const float weight = saturate(log2(max(projected, 1.0e-30f) / field.errorThreshold) * surface.morphSlope);
    return weight;
}

// Whether some vertex of a node with error bound `error` (metres) at distance `distance` could have an error weight
// above 0 (with the split margin).
bool DisplacementNodeErrorReaches(DisplacementField field, float error, float distance)
{
    if(!(field.errorThreshold > 0.0f))
    {
        return true;
    }

#ifdef DISPLACEMENT_STATIC_FIELD
    const float projected = error;
#else
    const float projected = error * field.focalPixels / max(distance, 1.0e-6f);
#endif
    return projected > field.errorThreshold * DisplacementSplitMargin;
}

// The activity of a lattice point that is not a base corner, from its coordinates alone, now (x) and a frame ago (y): the
// edge rule's weight (DisplacementMorphWeight) capped by the error rule's (DisplacementErrorWeight). The previous frame's
// weight reuses this frame's error, at its own distance (as DisplacementEvaluateVertex). DisplacementEvaluateVertex
// computes the same values from the patch table's parents.
float2 DisplacementPointWeights(DisplacementField field, DisplacementField previousField, DisplacementTransform transform,
    DisplacementTransform previousTransform, DisplacementSurface surface, DisplacementTriangle base, uint3 coordinates)
{
    const uint birth = DisplacementBirthDepth(coordinates);
    const float3 parentBase0 = DisplacementInterpolate3(base.position[0], base.position[1], base.position[2],
        DisplacementParent(coordinates, birth, false));
    const float3 parentBase1 = DisplacementInterpolate3(base.position[0], base.position[1], base.position[2],
        DisplacementParent(coordinates, birth, true));
    const float3 basePosition = DisplacementInterpolate3(base.position[0], base.position[1], base.position[2],
        coordinates);
    const uint kind = DisplacementPointKind(coordinates);
    const uint depthLimit = DisplacementDepthLimit(surface, DisplacementPointExtent(base, kind));
    float parentEdge = length(DisplacementToWorld(transform, parentBase0) -
        DisplacementToWorld(transform, parentBase1));
    float previousParentEdge = length(DisplacementToWorld(previousTransform, parentBase0) -
        DisplacementToWorld(previousTransform, parentBase1));
#if defined(DISPLACEMENT_ANGLE_SPLIT)
    const float3 direction = DisplacementInterpolate3(base.direction[0], base.direction[1], base.direction[2],
        coordinates);
    parentEdge *= DisplacementPointForeshortening(field, transform, basePosition, direction);
    previousParentEdge *= DisplacementPointForeshortening(previousField, previousTransform, basePosition, direction);
#endif
    if(kind < DisplacementPointInterior && DisplacementEdgeSplit(base, kind))
    {
        parentEdge *= DisplacementHardEdgeRefinement;
        previousParentEdge *= DisplacementHardEdgeRefinement;
    }

    const float3 worldBase = DisplacementToWorld(transform, basePosition);
    const float3 previousWorldBase = DisplacementToWorld(previousTransform, basePosition);
    float2 weights = float2(DisplacementMorphWeight(field, surface, worldBase, parentEdge, birth, depthLimit),
        DisplacementMorphWeight(previousField, surface, previousWorldBase, previousParentEdge, birth, depthLimit));

    // Without a threshold (ENGINE_DISPLACEMENT_ERROR=0) the error weight is 1: skip the error's pyramid reads.
    if((weights.x > 0.0f || weights.y > 0.0f) && field.errorThreshold > 0.0f)
    {
        const float distance = length(worldBase - field.cameraPosition);
        const float error = DisplacementPointError(field, surface, DisplacementScaleBounds(transform), base, coordinates,
            birth, kind, distance);
        weights.x = min(weights.x, DisplacementErrorWeight(field, surface, error, distance));
        weights.y = min(weights.y, DisplacementErrorWeight(previousField, surface, error,
            length(previousWorldBase - previousField.cameraPosition)));
    }

    return weights;
}

// This frame's activity of a lattice point that is not a base corner (DisplacementPointWeights).
float DisplacementPointWeight(DisplacementField field, DisplacementTransform transform, DisplacementSurface surface,
    DisplacementTriangle base, uint3 coordinates)
{
    return DisplacementPointWeights(field, field, transform, transform, surface, base, coordinates).x;
}

// Neighbour `neighbour` (0-3) of a point that is two odd multiples of `step` (DisplacementNeighbourCaps): the two odd axes
// (a, b) and the even one (c) trade a step, c with a or b. Any lattice whose points have this parity works: the base
// triangle's (DisplacementLatticeBits), or a patch's local coordinates (DisplacementMesh.hlsl; there a neighbour off the
// patch wraps below 0).
uint3 DisplacementNeighbour(uint3 coordinates, uint step, uint neighbour)
{
    const bool oddX = (coordinates.x & step) != 0u;
    const bool oddY = (coordinates.y & step) != 0u;
    const bool oddZ = (coordinates.z & step) != 0u;
    const uint3 a = oddX ? uint3(step, 0u, 0u) : uint3(0u, step, 0u);
    const uint3 b = oddZ ? uint3(0u, 0u, step) : uint3(0u, step, 0u);
    const uint3 c = !oddX ? uint3(step, 0u, 0u) : (!oddY ? uint3(0u, step, 0u) : uint3(0u, 0u, step));
    const uint3 traded = neighbour < 2u ? a : b;
    return (neighbour & 1u) == 0u ? coordinates + traded - c : coordinates - traded + c;
}

// An interior point morphs no further than the four points of its own birth depth beside it (the neighbours that are not
// its parents) are active, now (x) and a frame ago (y). Any patch edge may leave out a point whose activity is 0
// (DisplacementEdgeCollapse), which triangulates its neighbourhood differently; while that neighbourhood is still flat
// (every point at its parents' midpoint) both triangulations draw the same surface, so the point appears without a pop.
// The cap only lowers weights (the split rule still covers every active point), and interior points belong to one base
// triangle, so it needs no agreement across a base edge. Stops at the first neighbour inactive in both frames (weights
// are never below 0).
float2 DisplacementNeighbourCaps(DisplacementField field, DisplacementField previousField, DisplacementTransform transform,
    DisplacementTransform previousTransform, DisplacementSurface surface, DisplacementTriangle base, uint3 coordinates,
    uint birth)
{
    const uint step = 1u << (DisplacementLatticeBits - birth);
    float2 cap = DisplacementPointWeights(field, previousField, transform, previousTransform, surface, base,
        DisplacementNeighbour(coordinates, step, 0u));

    DISPLACEMENT_LOOP
    for(uint neighbour = 1u; neighbour < 4u; ++neighbour)
    {
        if(cap.x > 0.0f || cap.y > 0.0f)
        {
            cap = min(cap, DisplacementPointWeights(field, previousField, transform, previousTransform, surface, base,
                DisplacementNeighbour(coordinates, step, neighbour)));
        }
    }

    return cap;
}

// A base corner (birth depth 0): it morphs from the base position by the gate alone. corner: its drawn offset (the sum
// of its sectors' heights along their directions) and this triangle's own sector height, from
// DisplacementSelect.hlsl's corner table (CornerTableOffset); the same a frame ago.
DisplacementVertexState DisplacementEvaluateCorner(DisplacementField field, DisplacementField previousField,
    DisplacementTransform transform, DisplacementTransform previousTransform, DisplacementSurface surface,
    float3 base, DisplacementOffset corner)
{
    const float weight = DisplacementGate(field, surface, length(DisplacementToWorld(transform, base) -
        field.cameraPosition));
    const float previousWeight = DisplacementGate(previousField, surface,
        length(DisplacementToWorld(previousTransform, base) - previousField.cameraPosition));

    DisplacementVertexState state;
    state.position = base + corner.offset * weight;
    state.previousPosition = base + corner.offset * previousWeight;
    state.height = corner.height * weight;
    state.previousHeight = corner.height * previousWeight;
    state.weight = weight;
    state.activity = weight;
    return state;
}

// A lattice vertex that is not a base corner, from its parents' drawn states, its weights now (x) and a frame ago (y)
// (DisplacementPointWeights) and its neighbours' cap on them (DisplacementVertexCap). The mesh shader computes the weights
// of a patch's vertices once and caps them from those it holds (DisplacementMesh.hlsl); the selection through
// DisplacementEvaluateVertex.
DisplacementVertexState DisplacementEvaluateVertexWeighted(DisplacementField field, DisplacementField previousField,
    DisplacementTransform transform, DisplacementTransform previousTransform, DisplacementSurface surface,
    DisplacementTriangle base, uint3 coordinates, DisplacementVertexState parent0, DisplacementVertexState parent1,
    float2 weights, float2 cap)
{
    const uint kind = DisplacementPointKind(coordinates);
    const float3 basePosition = DisplacementInterpolate3(base.position[0], base.position[1], base.position[2],
        coordinates);
    const float activity = weights.x;
    const float weight = min(weights.x, cap.x);
    const float previousWeight = min(weights.y, cap.y);

    // A vertex that is not drawn as geometry needs no offset.
    DisplacementOffset offset = DisplacementMakeOffset(float3(0.0f, 0.0f, 0.0f), 0.0f);
    DisplacementOffset previousOffset = offset;

    if(weight > 0.0f)
    {
        offset = DisplacementPointOffset(field, transform, surface, base, coordinates, kind,
            length(DisplacementToWorld(transform, basePosition) - field.cameraPosition));
    }

    // A frame ago the point reads the same offset (its filter level a frame's motion away moves it by a hair, which only
    // the motion vectors would see); it reads its own only when it was drawn then and not now.
    if(previousWeight > 0.0f)
    {
        const float previousDistance = length(DisplacementToWorld(previousTransform, basePosition) -
            previousField.cameraPosition);
        // (No conditional operator: HLSL's takes no structures.)
        previousOffset = offset;

        if(!(weight > 0.0f))
        {
            previousOffset = DisplacementPointOffset(previousField, previousTransform, surface, base, coordinates, kind,
                previousDistance);
        }
    }

    const float height = offset.height;
    const float previousHeight = previousOffset.height;
    precise const float3 target = basePosition + offset.offset;
    precise const float3 previousTarget = basePosition + previousOffset.offset;
    precise const float3 middle = (parent0.position + parent1.position) * 0.5f;
    precise const float3 previousMiddle = (parent0.previousPosition + parent1.previousPosition) * 0.5f;
    precise const float middleHeight = (parent0.height + parent1.height) * 0.5f;
    precise const float previousMiddleHeight = (parent0.previousHeight + parent1.previousHeight) * 0.5f;

    DisplacementVertexState state;
    // Precise: the selection and the mesh shader evaluate the same vertices and must compute the same bits (see
    // DisplacementHeightBox).
    precise const float3 position = middle + (target - middle) * weight;
    precise const float3 previousPosition = previousMiddle + (previousTarget - previousMiddle) * previousWeight;
    precise const float drawnHeight = middleHeight + (height - middleHeight) * weight;
    precise const float previousDrawnHeight = previousMiddleHeight + (previousHeight - previousMiddleHeight) *
        previousWeight;
    state.position = position;
    state.previousPosition = previousPosition;
    state.height = drawnHeight;
    state.previousHeight = previousDrawnHeight;
    state.weight = weight;
    state.activity = activity;
    return state;
}

// The neighbours' cap on a vertex's weights (DisplacementNeighbourCaps): interior points that are active now or a frame
// ago; 1 for the rest.
float2 DisplacementVertexCap(DisplacementField field, DisplacementField previousField, DisplacementTransform transform,
    DisplacementTransform previousTransform, DisplacementSurface surface, DisplacementTriangle base, uint3 coordinates,
    float2 weights)
{
    if(DisplacementPointKind(coordinates) != DisplacementPointInterior || !(weights.x > 0.0f || weights.y > 0.0f))
    {
        return float2(1.0f, 1.0f);
    }

    return DisplacementNeighbourCaps(field, previousField, transform, previousTransform, surface, base, coordinates,
        DisplacementBirthDepth(coordinates));
}

// A lattice vertex that is not a base corner, from its parents' drawn states (DisplacementEvaluateVertexWeighted).
DisplacementVertexState DisplacementEvaluateVertex(DisplacementField field, DisplacementField previousField,
    DisplacementTransform transform, DisplacementTransform previousTransform, DisplacementSurface surface,
    DisplacementTriangle base, uint3 coordinates, DisplacementVertexState parent0, DisplacementVertexState parent1)
{
    const float2 weights = DisplacementPointWeights(field, previousField, transform, previousTransform, surface, base,
        coordinates);
    return DisplacementEvaluateVertexWeighted(field, previousField, transform, previousTransform, surface, base,
        coordinates, parent0, parent1, weights, DisplacementVertexCap(field, previousField, transform, previousTransform,
        surface, base, coordinates, weights));
}

// Whether some lattice vertex of a node (world base corners) whose parent edge is at most `edgeScale` times the node's
// longest edge could be active. Conservative: the nearest point of the node, its longest edge, its error bound `error`
// (DisplacementNodeError).
bool DisplacementNodeReaches(DisplacementField field, DisplacementSurface surface, float3 world0, float3 world1,
    float3 world2, float edgeScale, float foreshortening, float error)
{
    const float3 lowest = min(min(world0, world1), world2);
    const float3 highest = max(max(world0, world1), world2);
    const float3 nearest = clamp(field.cameraPosition, lowest, highest);
    const float distance = max(length(nearest - field.cameraPosition), 1.0e-6f);
    const float longestEdge = max(max(length(world1 - world0), length(world2 - world1)), length(world0 - world2));

    if(!(longestEdge * edgeScale * foreshortening > DisplacementTargetSpacing(field, surface, distance) *
        DisplacementSplitMargin))
    {
        return false;
    }

    if(!DisplacementNodeErrorReaches(field, error, distance))
    {
        return false;
    }

#ifdef DISPLACEMENT_STATIC_FIELD
    return true;
#endif

    const float amplitude = surface.gateHeight * field.focalPixels / distance;
    return amplitude > field.geometryRangePixels * DisplacementSplitMargin;
}

// Whether a node of the patch tree at `depth` must split: some vertex its children add (birth depth + 4 or deeper)
// could have a weight above 0.
// foreshortening: an upper bound of the factor on any of the node's points (1 without DISPLACEMENT_ANGLE_SPLIT).
bool DisplacementNodeSplits(DisplacementField field, DisplacementSurface surface, float3 world0, float3 world1,
    float3 world2, uint depth, uint depthLimit, float foreshortening, float error)
{
    if(depth >= DisplacementMaximumTreeDepth || depth + 4u > depthLimit)
    {
        return false;
    }

    return DisplacementNodeReaches(field, surface, world0, world1, world2, 0.125f, foreshortening, error);
}

// Whether a leaf patch at `depth` could draw any active vertex (births depth + 1 to depth + 3). A leaf that cannot is
// flat: exactly the triangle between its corners, drawn as one triangle.
bool DisplacementNodeHasActive(DisplacementField field, DisplacementSurface surface, float3 world0, float3 world1,
    float3 world2, uint depth, uint depthLimit, float foreshortening, float error)
{
    if(depth + 1u > depthLimit)
    {
        return false;
    }

    return DisplacementNodeReaches(field, surface, world0, world1, world2, 1.0f, foreshortening, error);
}

// The deepest depth limit anywhere on a base triangle (its interior and its three edges): bounds the patch tree.
uint DisplacementTriangleDepthLimit(DisplacementSurface surface, DisplacementTriangle base)
{
    const float extent = max(max(base.uvExtent, base.otherExtent[0]), max(base.otherExtent[1], base.otherExtent[2]));
    return DisplacementDepthLimit(surface, extent);
}

// A patch vertex's lattice coordinates from the patch corners' (exact: the corners of a node at depth <= 21 differ by
// multiples of 8 lattice units).
uint3 DisplacementPatchCoordinates(uint3 corner0, uint3 corner1, uint3 corner2, uint vertexWord)
{
    const uint l0 = vertexWord & 0xFu;
    const uint l1 = (vertexWord >> 4u) & 0xFu;
    const uint l2 = (vertexWord >> 8u) & 0xFu;
    return uint3((corner0.x * l0 + corner1.x * l1 + corner2.x * l2) >> 3u,
        (corner0.y * l0 + corner1.y * l1 + corner2.y * l2) >> 3u,
        (corner0.z * l0 + corner1.z * l1 + corner2.z * l2) >> 3u);
}

uint DisplacementPatchVertexLevel(uint vertexWord)
{
    return (vertexWord >> 12u) & 3u;
}

uint DisplacementPatchVertexParent0(uint vertexWord)
{
    return (vertexWord >> 20u) & 0x3Fu;
}

uint DisplacementPatchVertexParent1(uint vertexWord)
{
    return vertexWord >> 26u;
}

// Edge vertices: which patch vertex each one is drawn as. weights[position] are the activities of the 9 vertices along one
// patch edge (positions 0 and 8 are its corners). A vertex is drawn where its weight is above 0 or where a drawn finer
// vertex on the edge needs it as a parent; the rest collapse onto the previous drawn vertex along the edge. Returns the
// drawn position each position collapses onto, packed 4 bits per position.
uint DisplacementEdgeCollapse(float weight1, float weight2, float weight3, float weight4, float weight5, float weight6,
    float weight7)
{
    // Positions 1, 3, 5, 7 are level 3; 2 and 6 level 2; 4 level 1.
    uint drawn = 1u | (1u << 8u);
    drawn |= weight1 > 0.0f ? (1u << 1u) : 0u;
    drawn |= weight3 > 0.0f ? (1u << 3u) : 0u;
    drawn |= weight5 > 0.0f ? (1u << 5u) : 0u;
    drawn |= weight7 > 0.0f ? (1u << 7u) : 0u;
    drawn |= (weight2 > 0.0f || (drawn & ((1u << 1u) | (1u << 3u))) != 0u) ? (1u << 2u) : 0u;
    drawn |= (weight6 > 0.0f || (drawn & ((1u << 5u) | (1u << 7u))) != 0u) ? (1u << 6u) : 0u;
    drawn |= (weight4 > 0.0f || (drawn & ((1u << 2u) | (1u << 6u))) != 0u) ? (1u << 4u) : 0u;

    uint targets = 0u;
    uint previous = 0u;

    DISPLACEMENT_UNROLL
    for(uint position = 0u; position <= 8u; ++position)
    {
        if((drawn & (1u << position)) != 0u)
        {
            previous = position;
        }

        targets |= previous << (position * 4u);
    }

    return targets;
}

// The geometric normal a displaced pixel stores (Triangle.hlsl): its base triangle's plane, spanned by the screen
// derivatives of the base position, oriented like the interpolated (base-frame) normal, which also stands in where the
// derivatives are degenerate. A parallax pixel keeps its mesh triangle's plane the same way. Not the drawn triangle's
// plane: the drawn triangles approximate the relief only to within the residual error, and along steep relief (a bar's
// side) they tilt steeply. The path tracer reads the stored normal as the surface's hemisphere; a drawn triangle's plane
// put light from above the surface under it, rows of black triangles that moved whenever the tessellation changed
// (2026-12-10). The shaded point is the residual march's, measured in the base frame.
float3 DisplacementPixelGeometricNormal(float3 basePositionDx, float3 basePositionDy, float3 interpolatedNormal)
{
    float3 normal = cross(basePositionDx, basePositionDy);
    const float lengthSquared = dot(normal, normal);

    if(!(lengthSquared > 1.0e-30f) || !isfinite(lengthSquared))
    {
        return interpolatedNormal;
    }

    normal = normal * rsqrt(lengthSquared);
    return dot(normal, interpolatedNormal) < 0.0f ? normal * -1.0f : normal;
}

#endif
