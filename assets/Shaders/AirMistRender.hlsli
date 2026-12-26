// AIR.4F F3: geometry-safe mist density (and, F4.1, velocity) for rendering, shared by the Editor's mist pass (EditorMist.hlsl) and
// its validation. See Documentation/Air/AirArchitecture.md, AIR.4F F3 and F4.2.
//
// A point's mist is read straight from F1's buffers (no separate render copy), from the fluid piece holding it and the pieces
// connected to it:
//   - outside the window, or in a sub-cell no piece holds (solid voxel geometry, or a piece D1 drops): exactly zero;
//   - where all 8 cells whose centres surround the point are whole (one piece filling each; unknown space is whole) or outside the
//     window: plain trilinear over piece 0, the outside counting as clear air (whole neighbours meet through whole open faces);
//   - anywhere else (F4.2): trilinear over the corners connected to the point's own piece. AirSearchCorners (D2's link search) walks
//     the 8 cells' pieces through shared open sub-faces (AirPieceLink), so a corner counts only when sub-cell connectivity within the
//     footprint joins it to the point's piece; a corner reachable through both of its pieces takes the one with fewer links, then the
//     nearer sub-cell (D2's tie rule); an unreachable corner is left out and the weights renormalized; with none left, the holding
//     piece's own value. A corner merely being fluid is never enough.
// This is D2's corner rule without its first tier (the straight-path traversal per corner), which is the costly part: a corner joined
// only by a straight line through open sub-cells, but by no link path inside the footprint, is left out. Every choice is deterministic
// and every value is a convex blend of premultiplied pieces, so color stays tied to density.

#ifndef AIR_MIST_RENDER_HLSLI
#define AIR_MIST_RENDER_HLSLI

#include "AirMistSample.hlsli"

// The corners a render sample blends near geometry: each corner's weight and piece (AirNoPiece: left out; outside the window: piece 0,
// read as clear air).
AirCornerChoice AirRenderCorners(AirPathField path, float3 position, int3 cell, uint piece, int3 base, float3 fraction)
{
    AirCell corners[8];

    for(uint corner = 0; corner < 8; ++corner)
    {
        const int3 offset = int3(corner & 1u, (corner >> 1) & 1u, (corner >> 2) & 1u);
        corners[corner] = AirLoadCell(path, path.field.minimum + base + offset);
    }

    // The point's own cell is always one of the 8 (base is the cell holding the point's position minus half a cell).
    const int3 home = cell - path.field.minimum - base;
    const uint homeCorner = uint(home.x + 2 * home.y + 4 * home.z);
    uint hops[16];
    AirSearchCorners(homeCorner, piece, corners, hops);
    AirCornerChoice choice;

    for(uint corner = 0; corner < 8; ++corner)
    {
        const int3 offset = int3(corner & 1u, (corner >> 1) & 1u, (corner >> 2) & 1u);
        const float3 axisWeight = lerp(1.0 - fraction, fraction, float3(offset));
        const float weight = axisWeight.x * axisWeight.y * axisWeight.z;
        choice.piece[corner] = AirNoPiece;
        choice.weight[corner] = 0.0;

        if(weight <= 0.0)
        {
            continue;
        }

        choice.weight[corner] = weight;

        if(!corners[corner].inside)
        {
            choice.piece[corner] = 0;
            continue;
        }

        if(corner == homeCorner)
        {
            choice.piece[corner] = piece;
            continue;
        }

        const uint hops0 = hops[corner * 2];
        const uint hops1 = hops[corner * 2 + 1];

        if(hops0 == 255 && hops1 == 255)
        {
            continue;
        }

        if(hops0 != hops1)
        {
            choice.piece[corner] = hops0 < hops1 ? 0u : 1u;
            continue;
        }

        const int3 local = base + offset;
        const float distance0 = AirNearestSubcellDistance(position, local, corners[corner].piece0);
        const float distance1 = AirNearestSubcellDistance(position, local, corners[corner].piece1);
        choice.piece[corner] = distance1 < distance0 ? 1u : 0u;
    }

    return choice;
}

// AIR.4F F4.3: no sun visibility buffer (AirRenderMistAndVelocity's visibilityIndex): every sample sees the sun.
static const uint AirNoVisibility = 0xFFFFFFFFu;

// AIR.4F.2d.3d: a piece's sun visibility (0 to 1) from its cell's visibility word (EditorMist.hlsl, CSSunVisibility): the fraction of the
// piece's samples that reached the sun, 8 bits per piece (piece 0 in bits 0 to 7, piece 1 in bits 8 to 15).
float AirUnpackSunVisibility(uint word, uint piece)
{
    return float((word >> (8u * piece)) & 0xFFu) / 255.0;
}

// AIR.4F.2d.3e: a piece's indirect fill I (0 to 1) from its cell's visibility word (EditorMist.hlsl, CSIndirectFill): 8 bits per piece
// (piece 0 in bits 16 to 23, piece 1 in bits 24 to 31), square-root encoded so thin fog's small values keep their precision.
float AirUnpackIndirect(uint word, uint piece)
{
    const float encoded = float((word >> (16u + 8u * piece)) & 0xFFu) / 255.0;
    return encoded * encoded;
}

// AIR.4F F4.3: a piece's sun visibility from the visibility buffer: one uint per cell slot (AirUnpackSunVisibility).
float AirPieceSunVisibility(AirPathField path, uint visibilityIndex, int3 cell, uint piece)
{
    ByteAddressBuffer visibility = ResourceDescriptorHeap[NonUniformResourceIndex(visibilityIndex)];
    return AirUnpackSunVisibility(visibility.Load(AirVelocityAddress(path.field, AirSlotOf(path.field, cell)) / 4), piece);
}

// AIR.4F.2d.3e: a piece's indirect fill from the visibility buffer (AirUnpackIndirect).
float AirPieceIndirect(AirPathField path, uint visibilityIndex, int3 cell, uint piece)
{
    ByteAddressBuffer visibility = ResourceDescriptorHeap[NonUniformResourceIndex(visibilityIndex)];
    return AirUnpackIndirect(visibility.Load(AirVelocityAddress(path.field, AirSlotOf(path.field, cell)) / 4), piece);
}

// AIR.4E.5c: an open footprint's eight corners (base + offset, `corner` = x + 2y + 4z as in AirSampleOpen), resolved once for the
// open-path gathers below: each corner's containment and slot. The +1 neighbour's slot is the base's plus one, or 0 at the window's
// size, which is exactly AirSlotOf's value; so one division per axis replaces one per axis, corner and gather. The gathers then read
// the same values, with the same weights and in the same order, as AirCornersOpen, AirSampleMistOpen, AirSampleOpen and the per-corner
// AirPieceSunVisibility: their results are bit-identical.
struct AirRenderFootprint
{
    bool inside[8];
    uint3 slot[8];
};

AirRenderFootprint AirRenderFootprintOf(AirFieldBinding field, int3 base)
{
    const int3 low = field.minimum + base;
    const int3 high = low + 1;
    const int3 end = field.minimum + int3(field.dimensions);
    const uint3 lowSlot = AirSlotOf(field, low);
    const uint3 highSlot = uint3(lowSlot.x + 1 == field.dimensions.x ? 0 : lowSlot.x + 1, lowSlot.y + 1 == field.dimensions.y ? 0 : lowSlot.y + 1,
        lowSlot.z + 1 == field.dimensions.z ? 0 : lowSlot.z + 1);
    const bool3 lowInside = and(low >= field.minimum, low < end);
    const bool3 highInside = and(high >= field.minimum, high < end);
    AirRenderFootprint footprint;

    [unroll]
    for(uint corner = 0; corner < 8; ++corner)
    {
        const bool3 upper = bool3((corner & 1u) != 0, (corner & 2u) != 0, (corner & 4u) != 0);
        footprint.inside[corner] = all(select(upper, highInside, lowInside));
        footprint.slot[corner] = select(upper, highSlot, lowSlot);
    }

    return footprint;
}

uint AirRenderSlotIndex(AirFieldBinding field, uint3 slot)
{
    return slot.x + field.dimensions.x * (slot.y + field.dimensions.y * slot.z);
}

// AIR.4E.5c: AirLoadCell for a cell inside the window whose slot is known (the same loads and result).
AirCell AirRenderLoadCell(AirPathField path, uint3 slot)
{
    AirCell result;
    result.inside = true;
    result.piece0 = 0;
    result.piece1 = 0;
    AirPathBuffer obstacles = ResourceDescriptorHeap[NonUniformResourceIndex(path.obstacleIndex)];
    const uint bits = (obstacles.Load(AirObstacleWord(path.field, slot) * 4) >> ((slot.x % AirSlotsPerObstacleWord) * 2)) & 3u;

    // CSBuildPieces settles a cell with no blocked voxel as one whole piece (AirLoadCell).
    if((bits & AirObstacleBlocked) == 0)
    {
        result.piece0 = AirSubcellsAll;
        return result;
    }

    AirPathBuffer pieces = ResourceDescriptorHeap[NonUniformResourceIndex(path.pieceIndex)];
    const uint4 words = pieces.Load4(AirRenderSlotIndex(path.field, slot) * 16);
    result.piece0 = uint64_t(words.x) | (uint64_t(words.y) << 32);
    result.piece1 = uint64_t(words.z) | (uint64_t(words.w) << 32);
    return result;
}

// AirCornersOpen: every corner outside the window or a whole cell (its obstacle bit clear).
bool AirRenderCornersOpen(AirPathField path, AirRenderFootprint footprint)
{
    AirPathBuffer obstacles = ResourceDescriptorHeap[NonUniformResourceIndex(path.obstacleIndex)];
    bool open = true;

    [unroll]
    for(uint corner = 0; corner < 8; ++corner)
    {
        const uint3 slot = footprint.slot[corner];
        const bool cornerOpen = !footprint.inside[corner] ||
            ((obstacles.Load(AirObstacleWord(path.field, slot) * 4) >> ((slot.x % AirSlotsPerObstacleWord) * 2)) & AirObstacleBlocked) == 0;
        open = open && cornerOpen;
    }

    return open;
}

// AIR humidity H2: the field's liquid water drawn as white mist. `scale` converts g/m^3 of liquid water into mist density (the droplets'
// extinction 3 LWC / (rho_w r_eff) over the mist's extinction per density); piece0Index AirHumidityNone: no water.
struct AirRenderWater
{
    uint piece0Index;
    uint piece1Index;
    float scale;
};

AirRenderWater AirRenderNoWater()
{
    AirRenderWater water;
    water.piece0Index = 0xFFFFFFFFu;
    water.piece1Index = 0xFFFFFFFFu;
    water.scale = 0.0;
    return water;
}

// A humidity word's liquid water as white premultiplied mist.
float4 AirRenderWaterMist(uint word, float scale)
{
    const float density = max(f16tof32(word >> 16), 0.0) * scale;
    return float4(density, density, density, density);
}

// A piece's water as mist (zero outside the window).
float4 AirRenderPieceWater(AirPathField path, AirRenderWater water, int3 cell, uint piece)
{
    if(!AirContains(path.field, cell))
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }

    AirPathBuffer values = ResourceDescriptorHeap[NonUniformResourceIndex(piece == 0 ? water.piece0Index : water.piece1Index)];
    return AirRenderWaterMist(values.Load(AirRenderSlotIndex(path.field, AirSlotOf(path.field, cell)) * 4), water.scale);
}

// AirSampleMistOpen.
float4 AirRenderMistOpen(AirPathField path, AirMistField mist, AirRenderFootprint footprint, float3 fraction, float4 fallback,
    AirRenderWater water)
{
    AirPathBuffer values = ResourceDescriptorHeap[NonUniformResourceIndex(mist.piece0Index)];
    const bool withWater = water.piece0Index != 0xFFFFFFFFu;
    float4 sum = 0.0;
    float total = 0.0;

    [unroll]
    for(uint corner = 0; corner < 8; ++corner)
    {
        const int3 offset = int3(corner & 1u, (corner >> 1) & 1u, (corner >> 2) & 1u);
        const float3 axisWeight = lerp(1.0 - fraction, fraction, float3(offset));
        const float weight = axisWeight.x * axisWeight.y * axisWeight.z;

        if(weight > 0.0)
        {
            float4 value = footprint.inside[corner] ? asfloat(values.Load4(AirRenderSlotIndex(path.field, footprint.slot[corner]) * 16)) :
                float4(0.0, 0.0, 0.0, 0.0);

            if(withWater && footprint.inside[corner])
            {
                AirPathBuffer words = ResourceDescriptorHeap[NonUniformResourceIndex(water.piece0Index)];
                value += AirRenderWaterMist(words.Load(AirRenderSlotIndex(path.field, footprint.slot[corner]) * 4), water.scale);
            }

            sum += value * weight;
            total += weight;
        }
    }

    return total > 0.0 ? sum / total : fallback;
}

// AirSampleOpen (piece 0's velocity; the ambient outside the window). The fallback (no weight at all) is the velocity of piece
// `fallbackPiece` of the slot `fallbackIndex`, loaded only then: AirSampleOpen's argument was always evaluated.
float3 AirRenderVelocityOpen(AirPathField path, AirRenderFootprint footprint, float3 fraction, uint fallbackIndex, uint fallbackPiece)
{
    AirPathBuffer velocity = ResourceDescriptorHeap[NonUniformResourceIndex(path.velocityIndex)];
    float3 sum = 0.0;
    float total = 0.0;

    [unroll]
    for(uint corner = 0; corner < 8; ++corner)
    {
        const int3 offset = int3(corner & 1u, (corner >> 1) & 1u, (corner >> 2) & 1u);
        const float3 axisWeight = lerp(1.0 - fraction, fraction, float3(offset));
        const float weight = axisWeight.x * axisWeight.y * axisWeight.z;

        if(weight > 0.0)
        {
            const float3 value = footprint.inside[corner] ? asfloat(velocity.Load3(AirRenderSlotIndex(path.field, footprint.slot[corner]) * 16)) :
                path.ambient;
            sum += value * weight;
            total += weight;
        }
    }

    if(total > 0.0)
    {
        return sum / total;
    }

    AirPathBuffer own = ResourceDescriptorHeap[NonUniformResourceIndex(fallbackPiece == 0 ? path.velocityIndex : path.velocityPiece1Index)];
    return asfloat(own.Load3(fallbackIndex * 16));
}

// AIR.4F F4.1: the mist at a point and, when asked for, the air's velocity there by the same rule, so flow-advected detail follows the
// air connected to the point and never the air beyond a wall. AIR.4F F4.3: likewise, with a visibility buffer, the sun's visibility:
// the same corners and weights as the mist, so it is blended only between connected pieces; outside the window, a corner takes the
// point's own piece's visibility. AIR.4F.2d.3e: the indirect fill likewise, from the same words (0 without a visibility buffer).
struct AirRenderSample
{
    float4 mist;
    float3 velocity;
    float sunVisibility;
    float indirect;
};

AirRenderSample AirRenderMistAndVelocity(AirPathField path, AirMistField mist, AirRenderWater water, float3 position, bool withVelocity,
    uint visibilityIndex = AirNoVisibility)
{
    const bool withWater = water.piece0Index != 0xFFFFFFFFu;
    AirRenderSample result;
    result.mist = float4(0.0, 0.0, 0.0, 0.0);
    result.velocity = float3(0.0, 0.0, 0.0);
    result.sunVisibility = 1.0;
    result.indirect = 0.0;
    const bool withVisibility = visibilityIndex != AirNoVisibility;
    const int3 cell = path.field.minimum + int3(floor(position));

    if(!AirContains(path.field, cell))
    {
        return result;
    }

    // AIR.4E.5c: the cell's slot once, for its masks, its own mist and its own visibility (AirLoadCell, AirPieceMist and
    // AirPieceSunVisibility each computed it).
    const uint3 cellSlot = AirSlotOf(path.field, cell);
    const uint cellIndex = AirRenderSlotIndex(path.field, cellSlot);
    const AirCell holder = AirRenderLoadCell(path, cellSlot);

    const int3 subcell = clamp(int3(floor(position * 4.0)) - (cell - path.field.minimum) * 4, 0, 3);
    const uint piece = AirPieceOfSubcell(holder, subcell);

    if(piece == AirNoPiece)
    {
        return result;
    }

    const float3 shifted = position - 0.5;
    const int3 base = int3(floor(shifted));
    const float3 fraction = shifted - float3(base);
    AirPathBuffer ownMist = ResourceDescriptorHeap[NonUniformResourceIndex(piece == 0 ? mist.piece0Index : mist.piece1Index)];
    float4 own = asfloat(ownMist.Load4(cellIndex * 16));

    if(withWater)
    {
        AirPathBuffer ownWater = ResourceDescriptorHeap[NonUniformResourceIndex(piece == 0 ? water.piece0Index : water.piece1Index)];
        own += AirRenderWaterMist(ownWater.Load(cellIndex * 4), water.scale);
    }
    float ownVisibility = 1.0;
    float ownIndirect = 0.0;

    if(withVisibility)
    {
        ByteAddressBuffer visibilityBits = ResourceDescriptorHeap[NonUniformResourceIndex(visibilityIndex)];
        const uint ownWord = visibilityBits.Load(cellIndex * 4);
        ownVisibility = AirUnpackSunVisibility(ownWord, piece);
        ownIndirect = AirUnpackIndirect(ownWord, piece);
    }

    // The fast path: an open footprint is plain trilinear. HLSL evaluates both sides of a conditional expression, so branches guard
    // each path. AIR.4E.5c: its eight corners are resolved once (AirRenderFootprint) for every gather.
    const AirRenderFootprint footprint = AirRenderFootprintOf(path.field, base);

    if(AirRenderCornersOpen(path, footprint))
    {
        result.mist = AirRenderMistOpen(path, mist, footprint, fraction, own, water);

        if(withVelocity && result.mist.a > 0.0)
        {
            result.velocity = AirRenderVelocityOpen(path, footprint, fraction, cellIndex, piece);
        }

        if(withVisibility && result.mist.a > 0.0)
        {
            ByteAddressBuffer visibility = ResourceDescriptorHeap[NonUniformResourceIndex(visibilityIndex)];
            float visibilitySum = 0.0;
            float indirectSum = 0.0;
            float visibilityTotal = 0.0;

            [unroll]
            for(uint corner = 0; corner < 8; ++corner)
            {
                const int3 offset = int3(corner & 1u, (corner >> 1) & 1u, (corner >> 2) & 1u);
                const float3 axisWeight = lerp(1.0 - fraction, fraction, float3(offset));
                const float weight = axisWeight.x * axisWeight.y * axisWeight.z;

                if(weight > 0.0)
                {
                    // AirPieceSunVisibility of piece 0 (every open corner inside the window is a whole cell).
                    // The coverage keeps its pre-2d.3e expression (so the direct light compiles as before); the fill reads the same word.
                    const float cornerVisibility = footprint.inside[corner] ?
                        AirUnpackSunVisibility(visibility.Load(AirRenderSlotIndex(path.field, footprint.slot[corner]) * 4), 0) : ownVisibility;
                    const float cornerIndirect = footprint.inside[corner] ?
                        AirUnpackIndirect(visibility.Load(AirRenderSlotIndex(path.field, footprint.slot[corner]) * 4), 0) : ownIndirect;
                    visibilitySum += cornerVisibility * weight;
                    indirectSum += cornerIndirect * weight;
                    visibilityTotal += weight;
                }
            }

            result.sunVisibility = visibilityTotal > 0.0 ? visibilitySum / visibilityTotal : ownVisibility;
            result.indirect = visibilityTotal > 0.0 ? indirectSum / visibilityTotal : ownIndirect;
        }

        return result;
    }

    const AirCornerChoice choice = AirRenderCorners(path, position, cell, piece, base, fraction);
    float4 mistSum = float4(0.0, 0.0, 0.0, 0.0);
    float3 velocitySum = float3(0.0, 0.0, 0.0);
    float visibilitySum = 0.0;
    float indirectSum = 0.0;
    float total = 0.0;

    for(uint corner = 0; corner < 8; ++corner)
    {
        if(choice.piece[corner] == AirNoPiece)
        {
            continue;
        }

        const int3 offset = int3(corner & 1u, (corner >> 1) & 1u, (corner >> 2) & 1u);
        const int3 cornerCell = path.field.minimum + base + offset;
        float4 cornerMist = AirPieceMist(path, mist, cornerCell, choice.piece[corner]);

        if(withWater)
        {
            cornerMist += AirRenderPieceWater(path, water, cornerCell, choice.piece[corner]);
        }

        mistSum += cornerMist * choice.weight[corner];

        // Outside the window there is no air to follow (the render path's ambient is zero).
        if(withVelocity && AirContains(path.field, cornerCell))
        {
            velocitySum += AirPieceVelocity(path, cornerCell, choice.piece[corner]) * choice.weight[corner];
        }

        if(withVisibility)
        {
            const bool inside = AirContains(path.field, cornerCell);
            visibilitySum += (inside ? AirPieceSunVisibility(path, visibilityIndex, cornerCell, choice.piece[corner]) : ownVisibility) *
                choice.weight[corner];
            indirectSum += (inside ? AirPieceIndirect(path, visibilityIndex, cornerCell, choice.piece[corner]) : ownIndirect) *
                choice.weight[corner];
        }

        total += choice.weight[corner];
    }

    result.mist = total > 0.0 ? mistSum / total : own;

    if(withVelocity && result.mist.a > 0.0)
    {
        result.velocity = total > 0.0 ? velocitySum / total : AirPieceVelocity(path, cell, piece);
    }

    if(withVisibility && result.mist.a > 0.0)
    {
        result.sunVisibility = total > 0.0 ? visibilitySum / total : ownVisibility;
        result.indirect = total > 0.0 ? indirectSum / total : ownIndirect;
    }

    return result;
}

// AIR.4F F4.1: the two flow phases of the Worley detail (EditorMistPass::DetailPhasesAt).
struct AirMistDetail
{
    float3 offsetA;
    float strength;
    float3 offsetB;
    // 1 / the noise tile's size in metres.
    float inverseScale;
    // Seconds since each phase restarted, and phase A's weight (phase B's is 1 - it).
    float timeA;
    float timeB;
    float weightA;
    // 1 / the texture's mean, so noise / mean averages 1.
    float meanInverse;
};

// The detail's density factor at a world point carried by `velocity`: lerp(1, noise / mean, strength), where noise blends the two
// phases' samples at (world - velocity * tau) / scale + offset. `valueA` and `valueB` return each phase's raw sample.
float AirMistDetailFactor(Texture3D<float> noise, SamplerState noiseSampler, AirMistDetail detail, float3 world, float3 velocity,
    out float valueA, out float valueB)
{
    valueA = noise.SampleLevel(noiseSampler, (world - velocity * detail.timeA) * detail.inverseScale + detail.offsetA, 0.0);
    valueB = noise.SampleLevel(noiseSampler, (world - velocity * detail.timeB) * detail.inverseScale + detail.offsetB, 0.0);
    const float value = detail.weightA * valueA + (1.0 - detail.weightA) * valueB;
    return lerp(1.0, value * detail.meanInverse, detail.strength);
}

// AIR.4F F4.4: curl-warped Worley detail (EditorMist.hlsl's curl constants). Each phase's Worley coordinate is moved by the curl field
// before it is looked up: world + strength x C(curl coordinate), where C is the tileable divergence-free field (unit RMS length after
// rmsInverse) sampled at (world - flow x velocity x tau) / scale + the phase's offset. The curl pattern thus rides the local air like
// the Worley pattern (flow 1) and restarts with its phase, unseen; only the detail's lookup moves, never the mist's density.
struct AirMistCurl
{
    // Metres of displacement per unit of the field's RMS length (strength x rmsInverse), 1 / the curl tile's size in metres, and how
    // far the curl pattern follows the air (0: fixed in the world, 1: with the air).
    float displacement;
    float inverseScale;
    float flow;
    float curlPadding;
};

// One phase's Worley coordinate, warped by the curl field.
float3 AirCurledDetailCoordinate(Texture3D<float4> curl, SamplerState noiseSampler, AirMistDetail detail, AirMistCurl curlField, float3 world,
    float3 velocity, float time, float3 offset)
{
    const float3 curlCoordinate = (world - velocity * (curlField.flow * time)) * curlField.inverseScale + offset;
    const float3 warp = curl.SampleLevel(noiseSampler, curlCoordinate, 0.0).xyz * curlField.displacement;
    return (world + warp - velocity * time) * detail.inverseScale + offset;
}

// AirMistDetailFactor with each phase's Worley coordinate warped by the curl field.
float AirMistCurledDetailFactor(Texture3D<float> noise, Texture3D<float4> curl, SamplerState noiseSampler, AirMistDetail detail,
    AirMistCurl curlField, float3 world, float3 velocity, out float valueA, out float valueB)
{
    valueA = noise.SampleLevel(noiseSampler, AirCurledDetailCoordinate(curl, noiseSampler, detail, curlField, world, velocity, detail.timeA,
        detail.offsetA), 0.0);
    valueB = noise.SampleLevel(noiseSampler, AirCurledDetailCoordinate(curl, noiseSampler, detail, curlField, world, velocity, detail.timeB,
        detail.offsetB), 0.0);
    const float value = detail.weightA * valueA + (1.0 - detail.weightA) * valueB;
    return lerp(1.0, value * detail.meanInverse, detail.strength);
}

// AIR.4F F4.4.2: wisps. The filament mask (tools/GenerateMistFilaments.py) holds sparse strands drawn along the curl field's
// streamlines; it rides the air with the detail's two flow phases and multiplies the detail factor by lerp(1, mask / mean, strength).
// Each phase moves the mask by a fraction of its cycle offset that grows with the local speed (smoothstep from 0 to 1 m/s): in still air
// both phases read the same strands, so they stay crisp instead of a blend of two patterns; in wind the phases differ and a restart
// shows other strands. The offsets are a small part of the tile (WispOffsetShare), so a change of speed across space only bends strands.
struct AirMistWisps
{
    float strength;
    // 1 / the mask tile's size in metres, and 1 / the mask's mean.
    float inverseScale;
    float meanInverse;
    // AIR.4F F4.4.2e: 1 / the mean of the mask's square.
    float squareMeanInverse;
};

static const float WispOffsetShare = 0.12;
static const float WispOffsetSpeed = 1.0;

// The two phases' mask samples, crossfaded: x the mask, y its square (each phase squared before the crossfade, so it averages
// mean(mask^2) at every point of the cycle).
float2 AirMistWispValues(Texture3D<float> filaments, SamplerState noiseSampler, AirMistDetail detail, AirMistWisps wisps, float3 world,
    float3 velocity)
{
    const float offsetWeight = WispOffsetShare * smoothstep(0.0, WispOffsetSpeed, length(velocity));
    const float valueA = filaments.SampleLevel(noiseSampler, (world - velocity * detail.timeA) * wisps.inverseScale +
        detail.offsetA * offsetWeight, 0.0);
    const float valueB = filaments.SampleLevel(noiseSampler, (world - velocity * detail.timeB) * wisps.inverseScale +
        detail.offsetB * offsetWeight, 0.0);
    // The detail's own linear crossfade. (F4.4.2's sharper smoothstep(0.25, 0.75) crossfade held each pattern for 0.5 s and then
    // replaced it within 0.5 s, which showed as abrupt switches in wind; F4.4.2a removed it.)
    const float value = detail.weightA * valueA + (1.0 - detail.weightA) * valueB;
    const float square = detail.weightA * valueA * valueA + (1.0 - detail.weightA) * valueB * valueB;
    return float2(value, square);
}

float AirMistWispFactor(Texture3D<float> filaments, SamplerState noiseSampler, AirMistDetail detail, AirMistWisps wisps, float3 world,
    float3 velocity)
{
    const float value = AirMistWispValues(filaments, noiseSampler, detail, wisps, world, velocity).x;
    return lerp(1.0, value * wisps.meanInverse, wisps.strength);
}

// AIR.4F F4.4.2e: density-dependent detail, after Nubis 3's profile-blended noise (high frequency where thin, broad where dense).
// thickness is n = 1 - exp(-density x extinction x 1 m), the opacity of a metre of the simulated mist (0 to 1), and strength s (0 to 1).
// Thin mist sharpens the strands toward mask^2 / mean(mask^2); dense mist weakens them and strengthens the broad Worley detail. Every
// factor still averages 1 over the textures, so the mist's mean density is unchanged.
static const float DensityDetailWorleyGain = 0.5;
static const float DensityDetailReferenceLength = 1.0;

float AirMistDensityDetailThickness(float density, float extinction)
{
    return 1.0 - exp(-density * extinction * DensityDetailReferenceLength);
}

float AirMistDensityDetailStrength(float detailStrength, float thickness, float strength)
{
    return min(1.0, detailStrength * (1.0 + DensityDetailWorleyGain * strength * thickness));
}

float AirMistDensityWispFactor(Texture3D<float> filaments, SamplerState noiseSampler, AirMistDetail detail, AirMistWisps wisps, float3 world,
    float3 velocity, float thickness, float strength)
{
    const float2 values = AirMistWispValues(filaments, noiseSampler, detail, wisps, world, velocity);
    const float value = lerp(values.x * wisps.meanInverse, values.y * wisps.squareMeanInverse, strength * (1.0 - thickness));
    return lerp(1.0, value, wisps.strength * (1.0 - strength * thickness));
}

// AIR humidity H1 (RC_Brief_H1.md, decision BD1): billows. Cloud-style erosion of the mist's thin edges by the sky's billowy detail
// noise (SkyAtmosphere's cloud detail volume: r/g inverted-Worley fBm, b/a curl-warped fBm), stronger where the air turns. With
// n = 1 - exp(-density x extinction x thicknessLength), the opacity across one billow tile of the simulated mist, and D the noise:
// n' = saturate((n - e D) / (1 - e D)) and the density is scaled by n' / n, so thin edges are eaten into lobes while cores (n near 1)
// keep their density. e = lerp(still, maximum, saturate(|curl v| x cell / U0)) (turbulenceInverse = 1 / U0). The noise rides the air
// with its own two flow phases (EditorMistPass::BillowPhasesAt), its coordinate warped by the noise's curly b/a channels so lobes roll.
struct AirMistBillows
{
    float3 offsetA;
    // 1 / the billow tile in metres.
    float inverseScale;
    float3 offsetB;
    float timeA;
    float timeB;
    float weightA;
    float still;
    float maximum;
    float turbulenceInverse;
    float thicknessLength;
    uint noiseIndex;
    uint enabled;
};

// H1b: the activity a kelvin of warmth counts as, in m/s (a plume 5 K over the ambient saturates the default 0.5 m/s threshold).
static const float AirBillowWarmthSpeed = 0.1;
// H1b: the share of the erosion length a dense cloud's erosion depth shrinks to (AirMistBillowFactor).
static const float AirBillowDenseThickness = 0.05;

// How far, in tile units, the curly channels move each billow lookup.
static const float BillowWarp = 0.35;

float AirMistBillowNoise(Texture3D<float4> noise, SamplerState noiseSampler, float3 coordinate)
{
    const float2 curl = noise.SampleLevel(noiseSampler, coordinate * 0.5 + 0.37, 0.0).ba * 2.0 - 1.0;
    const float3 warped = coordinate + BillowWarp * float3(curl.x, curl.y, curl.y - curl.x);
    return dot(noise.SampleLevel(noiseSampler, warped, 0.0).rg, float2(0.625, 0.375));
}

float AirMistBillowErosion(float thickness, float threshold)
{
    return saturate((thickness - threshold) / max(1.0 - threshold, 1.0e-3)) / thickness;
}

// The density factor (0 to 1) at a world point carried by `velocity`; `turbulence` is |curl v| in metres per second per cell.
float AirMistBillowFactor(Texture3D<float4> noise, SamplerState noiseSampler, AirMistBillows billows, float3 world, float3 velocity,
    float density, float extinction, float turbulence, float warmth)
{
    // H1b: the denseness, the opacity across the erosion length (thicknessLength, 3 m). A cloud you cannot see through (steam, a
    // condensed plume) is eroded over AirBillowDenseThickness of it (15 cm) and at full strength wherever it is, so its edges break into
    // lobes; thin haze, still fog and faint smoke keep the whole length and the still-air erosion (as H1), so they stay soft instead of
    // being eaten away.
    const float denseness = 1.0 - exp(-density * extinction * billows.thicknessLength);
    const float thickness = 1.0 - exp(-density * extinction * billows.thicknessLength * lerp(1.0, AirBillowDenseThickness, denseness));

    if(thickness <= 0.0)
    {
        return 1.0;
    }

    // H1b: the air's activity is the largest of its turning, its speed (half weight) and its warmth (AirBillowWarmthSpeed m/s per K over
    // the ambient), so a warm convecting plume (steam, smoke over a fire) or a blown bank billows, not only where the air shears; still
    // fog at the ambient temperature keeps the still-air erosion.
    const float activity = max(max(turbulence, 0.5 * length(velocity)), AirBillowWarmthSpeed * max(warmth, 0.0));
    const float erosion = lerp(billows.still, billows.maximum, saturate(max(activity * billows.turbulenceInverse, denseness)));
    const float valueA = AirMistBillowNoise(noise, noiseSampler, (world - velocity * billows.timeA) * billows.inverseScale + billows.offsetA);
    const float valueB = AirMistBillowNoise(noise, noiseSampler, (world - velocity * billows.timeB) * billows.inverseScale + billows.offsetB);
    // Each phase eroded on its own and then crossfaded, so the crossfade never flattens the lobes into a half-contrast pattern.
    return billows.weightA * AirMistBillowErosion(thickness, erosion * valueA) +
        (1.0 - billows.weightA) * AirMistBillowErosion(thickness, erosion * valueB);
}

// |curl v| at a point (cell units from the window minimum), in metres per second per cell, from the trilinear gradient of the eight
// corner velocities (AirRenderVelocityOpen's corners). 0 outside the window and where a corner is blocked (the air beside walls counts
// as still for the billows).
// H1b: `warmth` returns the corners' blended temperature excess over the ambient (K; the velocity words' w); 0 outside the window and
// beside walls, like the curl.
float AirRenderTurbulence(AirPathField path, float3 position, out float warmth)
{
    warmth = 0.0;
    const int3 cell = path.field.minimum + int3(floor(position));

    if(!AirContains(path.field, cell))
    {
        return 0.0;
    }

    const float3 shifted = position - 0.5;
    const int3 base = int3(floor(shifted));
    const float3 fraction = shifted - float3(base);
    const AirRenderFootprint footprint = AirRenderFootprintOf(path.field, base);

    if(!AirRenderCornersOpen(path, footprint))
    {
        return 0.0;
    }

    AirPathBuffer velocity = ResourceDescriptorHeap[NonUniformResourceIndex(path.velocityIndex)];
    float3 alongX = 0.0;
    float3 alongY = 0.0;
    float3 alongZ = 0.0;

    [unroll]
    for(uint corner = 0; corner < 8; ++corner)
    {
        const float3 upper = float3(corner & 1u, (corner >> 1) & 1u, (corner >> 2) & 1u);
        const float3 weight = lerp(1.0 - fraction, fraction, upper);
        const float3 slope = upper * 2.0 - 1.0;
        const float4 word = footprint.inside[corner] ? asfloat(velocity.Load4(AirRenderSlotIndex(path.field, footprint.slot[corner]) * 16)) :
            float4(path.ambient, 0.0);
        const float3 value = word.xyz;
        warmth += word.w * (weight.x * weight.y * weight.z);
        alongX += value * (slope.x * weight.y * weight.z);
        alongY += value * (slope.y * weight.x * weight.z);
        alongZ += value * (slope.z * weight.x * weight.y);
    }

    return length(float3(alongY.z - alongZ.y, alongZ.x - alongX.z, alongX.y - alongY.x));
}

// `position` in cell units from the window minimum.
// Without water (the mist alone, as before H2).
AirRenderSample AirRenderMistAndVelocity(AirPathField path, AirMistField mist, float3 position, bool withVelocity,
    uint visibilityIndex = AirNoVisibility)
{
    return AirRenderMistAndVelocity(path, mist, AirRenderNoWater(), position, withVelocity, visibilityIndex);
}

float4 AirRenderMist(AirPathField path, AirMistField mist, float3 position)
{
    return AirRenderMistAndVelocity(path, mist, position, false).mist;
}

#endif
