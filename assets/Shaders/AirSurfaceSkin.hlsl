// AIR humidity H3 (build/airhumidity/RC_Brief_H3_H4.md, decision HD3 a): the surface skin. Once per mist step while humidity is on,
// after CSHumidityStep, over every cell: each fluid piece beside solid sub-cells (in its cell or a face neighbour's) keeps one skin
// temperature Ts for the solid faces it touches, and exchanges heat and water with them. Per piece, with A its solid faces' area and V
// its fluid volume (AirHumidity.h SkinStep is the CPU reference):
//   C dTs/dt = h (Tair - Ts) + L F + G (Tbase - Ts)
//   h = 5 + 4 |v| W/m^2 K (at most 25); F = h_m (rho_v - rho_s(Ts)) g/m^2 s, condensation only (H3; F > 0), h_m = h / (rho c_p) Le^(-2/3);
//   C, Tbase and G: a Matter Surface's box holding the cell (its thermal mass and temperature, held with HeldConductance), else stone at
//   the ambient behind FreeConductance (the far side's air);
//   the air piece loses h A (Tair - Ts) dt of heat and F A dt grams of vapour (never more than half its excess over rho_s(Ts) in a step),
//   and droplets (w) reach the faces at DropletSpeed.
// The water the faces take collects in the cell's film word (1e-7 g units). While deposits are on (a game session with a Matter water
// substance to receive them) a film of depositGrams or more is listed as one deposit (its face and grams) for Matter to apply
// (MatterUpdate.hlsl CSMatterSkinDeposit), at most AirSkinListCapacity per frame; a full list keeps the film for later.
// H4 (AirSkinFlagEvaporate; ENGINE_AIR_SURFACE_EVAP=0 turns it off): where the air is drier than saturation at Ts the faces evaporate,
//   F = h_m (rho_v - rho_s(Ts)) < 0, first from the film (its vapour straight back into the piece), then, while deposits are on, from
// Matter's wetness: one face voxel a step (at random in the widest direction) is read from the accumulation volume, and a wet one
// evaporates at its share of the full rate (standing water full). Its vapour goes into the piece at once, and the water accumulates
// as the drying demand (word z), listed at depositGrams as a drying entry (AirSkinEntryDrying) for Matter to erase from the wetness
// (MatterUpdate.hlsl CSMatterSkinDeposit; AirField sets depositGrams to at least one byte's worth of Matter's water). Both cool the
// skin by their latent heat; the flux half keeps the signed total (the per-face drying rate the coming wetness work reads:
// AirSkinFaceFlux).
// The skin words (AirHumidity.hlsli AirSkin*) start uninitialized, so a new face starts at its base temperature; a reset (a recentre,
// a rebuild or a mist clear) uninitializes every cell.

#define AIR_PATH_WRITABLE 1
#include "AirPath.hlsli"
#include "AirHumidity.hlsli"
#include "AccumulationShared.hlsli"

cbuffer AirSkinConstants : register(b0)
{
    AirFieldBinding field;
    uint obstacleIndex;
    uint pieceIndex;
    uint velocityIndex;
    uint velocityPiece1Index;
    // The step's humidity (CSHumidityStep's write buffers) and the skin words of each piece.
    uint humidity0Index;
    uint humidity1Index;
    uint skin0Index;
    uint skin1Index;
    // The deposit list, the boxes' count, AirSkinFlag* | (the step's seed << 8), and the step.
    uint listIndex;
    uint boxCount;
    uint flags;
    float timeStep;
    float ambientTemperature;
    float ambientVapor;
    // The field's activity word (warm air for the readback), ~0u: none; the film listed as one deposit (g).
    uint activityIndex;
    float depositGrams;
    // H4: Matter's accumulation volume (its pool and hash SRVs, longest probe and hash mask; pool ~0u: no wetness to dry).
    uint wetPoolIndex;
    uint wetHashIndex;
    uint wetProbe;
    uint wetMask;
};

// The Matter Surfaces' boxes (AirField.cpp GpuSkinBox): world bounds, temperature (K) and thermal mass (J/m^2 K).
struct AirSkinBox
{
    float3 minimum;
    float kelvin;
    float3 maximum;
    float thermalMass;
};

StructuredBuffer<AirSkinBox> skinBoxes : register(t0);

AirPathField Path()
{
    AirPathField path;
    path.field = field;
    path.obstacleIndex = obstacleIndex;
    path.pieceIndex = pieceIndex;
    path.velocityIndex = velocityIndex;
    path.velocityPiece1Index = velocityPiece1Index;
    path.ambient = float3(0.0, 0.0, 0.0);
    return path;
}

// The solid sub-cells of a cell: none outside the window (open air) or in an open cell.
uint64_t AirSolidSubcells(AirCell cell)
{
    return cell.inside ? ~(cell.piece0 | cell.piece1) : uint64_t(0);
}

AirCell AirNeighbour(AirPathField path, int3 cell)
{
    AirCell result;
    result.inside = false;
    result.piece0 = AirSubcellsAll;
    result.piece1 = 0;
    if(AirCellIsOpen(path, cell))
    {
        return result;
    }

    return AirLoadCell(path, cell);
}

uint AirSkinHash(uint3 slot, uint seed)
{
    uint h = slot.x * 73856093u ^ slot.y * 19349663u ^ slot.z * 83492791u ^ seed * 2654435761u;
    h ^= h >> 16;
    h *= 0x7FEB352Du;
    h ^= h >> 15;
    h *= 0x846CA68Bu;
    return h ^ (h >> 16);
}

// A set bit of a non-zero mask, starting the search at `start` (so repeated deposits spread over the faces).
uint AirSubcellFrom(uint64_t mask, uint start)
{
    const uint64_t above = mask & (AirSubcellsAll << start);
    return AirLowestSubcell(above != 0 ? above : mask);
}

// H4: the wetness at a face voxel (bytes of Matter's water channel, 0 where no brick is resident).
float AirSkinWetBytes(int3 voxel)
{
    if(wetPoolIndex == AirHumidityNone || wetHashIndex == AirHumidityNone)
    {
        return 0.0;
    }

    AccumulationVolume volume;
    volume.poolIndex = wetPoolIndex;
    volume.hashIndex = wetHashIndex;
    volume.maximumProbe = wetProbe;
    volume.hashMask = wetMask;
    GPUAccumulationBrick brick;

    if(!AccumulationFindBrick(volume, voxel >> int(ACCUMULATION_BRICK_VOXELS_LOG2), brick))
    {
        return 0.0;
    }

    const uint3 local = uint3(voxel & int(ACCUMULATION_BRICK_VOXELS - 1u));
    const uint index = local.x + ACCUMULATION_BRICK_VOXELS * (local.y + ACCUMULATION_BRICK_VOXELS * local.z);
    ByteAddressBuffer pool = ResourceDescriptorHeap[NonUniformResourceIndex(wetPoolIndex)];
    return float((pool.Load(brick.drySlot * ACCUMULATION_PAGE_BYTES + index * 4u) >> AirSkinWetByteShift) & 0xFFu);
}

[numthreads(8, 8, 8)]
void CSSurfaceSkin(uint3 slot : SV_DispatchThreadID)
{
    if(any(slot >= field.dimensions))
    {
        return;
    }

    const AirPathField path = Path();
    const int3 cell = AirCellOfSlot(field, slot);
    static const int3 Offsets[6] = {int3(1, 0, 0), int3(-1, 0, 0), int3(0, 1, 0), int3(0, -1, 0), int3(0, 0, 1), int3(0, 0, -1)};
    const bool reset = (flags & AirSkinFlagReset) != 0;
    const bool ownOpen = AirCellIsOpen(path, cell);
    bool neighboursOpen = true;

    [unroll]
    for(uint d = 0; d < 6; ++d)
    {
        neighboursOpen = neighboursOpen && AirCellIsOpen(path, cell + Offsets[d]);
    }

    const uint address = AirVelocityAddress(field, slot);
    const uint skinAddress = AirSkinAddress(address);

    // A reset also empties the deposit list (no deposit is listed in a reset step).
    if(reset && all(slot == 0) && listIndex != AirHumidityNone)
    {
        RWByteAddressBuffer list = ResourceDescriptorHeap[NonUniformResourceIndex(listIndex)];
        list.Store(AirSkinListCount, 0u);
    }

    // No solid face here: only a reset has anything to write.
    if(ownOpen && neighboursOpen)
    {
        if(reset)
        {
            for(uint piece = 0; piece < 2; ++piece)
            {
                RWByteAddressBuffer words = ResourceDescriptorHeap[NonUniformResourceIndex(piece == 0 ? skin0Index : skin1Index)];
                words.Store4(skinAddress, uint4(AirSkinUninitialized, 0u, 0u, 0u));
            }
        }

        return;
    }

    const AirCell own = AirLoadCell(path, cell);
    const uint64_t solid = AirSolidSubcells(own);
    uint64_t neighbourSolid[6];

    [unroll]
    for(uint n = 0; n < 6; ++n)
    {
        neighbourSolid[n] = AirSolidSubcells(AirNeighbour(path, cell + Offsets[n]));
    }

    const float subcell = 0.25 * field.cellSize;
    const float3 centre = (float3(cell) + 0.5) * field.cellSize;

    // The faces' base temperature, thermal mass and back conductance: the first Matter Surface box holding the cell.
    float baseTemperature = ambientTemperature;
    float thermalMass = AirSkinDefaultThermalMass;
    float conductance = AirSkinFreeConductance;

    for(uint box = 0; box < boxCount; ++box)
    {
        const AirSkinBox row = skinBoxes[box];

        if(all(centre >= row.minimum - field.cellSize) && all(centre <= row.maximum + field.cellSize))
        {
            baseTemperature = row.kelvin;
            thermalMass = max(row.thermalMass, 1.0);
            conductance = AirSkinHeldConductance;
            break;
        }
    }

    const bool condense = (flags & AirSkinFlagCondense) != 0;
    const bool deposits = (flags & AirSkinFlagDeposits) != 0;
    const bool evaporate = (flags & AirSkinFlagEvaporate) != 0;
    const uint seed = flags >> 8;
    bool heated = false;

    for(uint piece = 0; piece < 2; ++piece)
    {
        RWByteAddressBuffer skin = ResourceDescriptorHeap[NonUniformResourceIndex(piece == 0 ? skin0Index : skin1Index)];
        const uint64_t fluid = AirPieceMask(own, piece);

        // Each direction's faces: a fluid sub-cell of this piece whose neighbour that way is solid (in this cell or the next).
        uint64_t faces[6];
        faces[0] = (fluid & (solid >> 1) & ~AirSubcellsHighX) | (fluid & (neighbourSolid[0] << 3) & AirSubcellsHighX);
        faces[1] = (fluid & (solid << 1) & ~AirSubcellsLowX) | (fluid & (neighbourSolid[1] >> 3) & AirSubcellsLowX);
        faces[2] = (fluid & (solid >> 4) & ~AirSubcellsHighY) | (fluid & (neighbourSolid[2] << 12) & AirSubcellsHighY);
        faces[3] = (fluid & (solid << 4) & ~AirSubcellsLowY) | (fluid & (neighbourSolid[3] >> 12) & AirSubcellsLowY);
        faces[4] = (fluid & (solid >> 16) & ~AirSubcellsHighZ) | (fluid & (neighbourSolid[4] << 48) & AirSubcellsHighZ);
        faces[5] = (fluid & (solid << 16) & ~AirSubcellsLowZ) | (fluid & (neighbourSolid[5] >> 48) & AirSubcellsLowZ);
        uint count = 0;
        uint widest = 0;
        uint widestCount = 0;

        [unroll]
        for(uint f = 0; f < 6; ++f)
        {
            const uint c = AirSubcellCount(faces[f]);
            count += c;

            if(c > widestCount)
            {
                widestCount = c;
                widest = f;
            }
        }

        if(count == 0)
        {
            if(reset)
            {
                skin.Store4(skinAddress, uint4(AirSkinUninitialized, 0u, 0u, 0u));
            }

            continue;
        }

        RWByteAddressBuffer humidity = ResourceDescriptorHeap[NonUniformResourceIndex(piece == 0 ? humidity0Index : humidity1Index)];
        RWByteAddressBuffer velocity = ResourceDescriptorHeap[NonUniformResourceIndex(piece == 0 ? velocityIndex : velocityPiece1Index)];
        const uint humidityAddress = AirHumidityAddress(address);
        const float4 air = asfloat(velocity.Load4(address));
        float2 water = AirHumidityUnpack(humidity.Load(humidityAddress));
        uint4 words = skin.Load4(skinAddress);

        if(reset)
        {
            words = uint4(AirSkinUninitialized, 0u, 0u, 0u);
        }

        const float area = float(count) * subcell * subcell;
        const float volume = float(AirSubcellCount(fluid)) * subcell * subcell * subcell;
        const float startSkin = AirSkinRelative(words.x, ambientTemperature, baseTemperature);
        const float skinTemperature = ambientTemperature + startSkin;
        const float airTemperature = max(ambientTemperature + air.w, 150.0);
        const float h = AirSkinHeatTransfer(length(air.xyz));
        const float vapor = max(ambientVapor + water.x, 0.0);
        const float surfaceSaturation = AirSaturationVaporDensity(max(skinTemperature, 150.0));
        // Random numbers for this piece's step: the film's rounding, the listed face, the stored halves' dithering.
        const uint hash = AirSkinHash(slot, seed + piece * 7919u);
        const uint hash2 = AirSkinHash(slot, seed * 3u + piece * 104729u + 1u);
        const float3 dither = float3(hash2 & 0x3FFu, (hash2 >> 10) & 0x3FFu, (hash2 >> 20) & 0x3FFu) / 1024.0;
        // The step's face: a face of the widest direction, from a random sub-cell on, at the boundary between the fluid and the solid
        // sub-cell (a deposit's or a drying entry's), and the accumulation voxel just inside the solid there.
        const uint faceBit = AirSubcellFrom(faces[widest], (hash >> 16) & 63u);
        const float3 faceNormal = -float3(Offsets[widest]);
        const float3 facePoint = float3(cell) * field.cellSize + (float3(AirSubcellOfBit(faceBit)) + 0.5) * subcell -
            faceNormal * (0.5 * subcell);
        float flux = 0.0;
        float droplets = 0.0;
        float drying = 0.0;
        uint film = words.y;

        if(volume > 0.0)
        {
            const float limit = 0.5 * abs(vapor - surfaceSaturation) * volume / (area * timeStep);
            const float potential = AirSkinMassTransfer(h) * (vapor - surfaceSaturation);

            if(condense && potential > 0.0)
            {
                flux = min(potential, limit);
                droplets = min(max(water.y, 0.0) * AirSkinDropletSpeed * area * timeStep, 0.5 * max(water.y, 0.0) * volume);
            }
            else if(evaporate && potential < 0.0)
            {
                // The film first (AirHumidity.h SkinStep), then Matter's wetness at the step's face.
                const float filmFlux = float(film) / AirSkinFilmUnitsPerGram / (area * timeStep);
                const float fromFilm = min(min(-potential, filmFlux), limit);
                flux = -fromFilm;

                if(deposits && !reset)
                {
                    const float wet = AirSkinWetBytes(int3(floor((facePoint - faceNormal * (0.5 * ACCUMULATION_VOXEL_SIZE)) /
                        ACCUMULATION_VOXEL_SIZE)));
                    drying = min(-potential * saturate(wet / AirSkinStandingBytes), limit - fromFilm);
                    drying = max(drying, 0.0);
                }
            }
        }

        const float grams = flux * area * timeStep;
        const float heat = h * (airTemperature - skinTemperature);
        // Ts is kept against the ambient: a step's change (stone warms by about 2e-5 K) is below a float's spacing at 293 K. The
        // drying demand cools the skin now (Matter's erase follows a frame or so later).
        const float relativeSkin = startSkin + timeStep * (heat + AirSkinLatentJoulesPerGram * (flux - drying) +
            conductance * (baseTemperature - skinTemperature)) / thermalMass;
        const float warmed = air.w - timeStep * heat * area / (AirSkinAirHeatCapacity * max(volume, 1.0e-9));

        // Air within a millionth of a kelvin of its faces is left as it is (still air at the ambient beside ambient faces stays dormant).
        if(volume > 0.0 && isfinite(warmed) && abs(warmed - air.w) > 1.0e-6)
        {
            velocity.Store(address + 12, asuint(clamp(warmed, AirMinimumTemperature, AirMaximumTemperature)));
            heated = true;
        }

        if(grams != 0.0 || droplets > 0.0 || drying > 0.0)
        {
            water.x -= (grams - drying * area * timeStep) / volume;
            water.y = max(water.y - droplets / volume, 0.0);

            if(all(isfinite(water)))
            {
                humidity.Store(humidityAddress, AirHumidityPackDithered(water, dither.xy));
            }
        }

        const float units = (grams + droplets) * AirSkinFilmUnitsPerGram;

        if(units > 0.0 && isfinite(units))
        {
            const uint added = uint(min(units, 1.0e9) + float(hash & 0xFFFFu) / 65536.0);
            film = film > 0xFFFFFFFFu - added ? 0xFFFFFFFFu : film + added;
        }
        else if(units < 0.0 && isfinite(units))
        {
            const uint taken = uint(min(-units, 1.0e9) + float(hash & 0xFFFFu) / 65536.0);
            film = taken >= film ? 0u : film - taken;
        }

        // H4: the drying demand, capped while the list is full.
        uint demand = reset ? 0u : words.z;
        const float demandUnits = drying * area * timeStep * AirSkinFilmUnitsPerGram;

        if(demandUnits > 0.0 && isfinite(demandUnits))
        {
            const uint added = uint(min(demandUnits, 1.0e9) + float(hash2 >> 30) * 0.25);
            demand = min(demand + added, uint(AirSkinDemandCap * depositGrams * AirSkinFilmUnitsPerGram));
        }

        if(deposits && !reset && float(film) >= depositGrams * AirSkinFilmUnitsPerGram && listIndex != AirHumidityNone)
        {
            RWByteAddressBuffer list = ResourceDescriptorHeap[NonUniformResourceIndex(listIndex)];
            uint entry;
            list.InterlockedAdd(AirSkinListCount, 1u, entry);

            if(entry < AirSkinListCapacity)
            {
                const uint base = AirSkinListHeaderBytes + entry * AirSkinListEntryBytes;
                list.Store4(base, uint4(asuint(facePoint), asuint(float(film) / AirSkinFilmUnitsPerGram)));
                list.Store4(base + 16, uint4(asuint(faceNormal), piece));
                film = 0u;
            }
        }

        // H4: a demand of depositGrams or more is listed where this step found the wetness (a dry step's face lists nothing).
        if(drying > 0.0 && float(demand) >= depositGrams * AirSkinFilmUnitsPerGram && listIndex != AirHumidityNone)
        {
            RWByteAddressBuffer list = ResourceDescriptorHeap[NonUniformResourceIndex(listIndex)];
            uint entry;
            list.InterlockedAdd(AirSkinListCount, 1u, entry);

            if(entry < AirSkinListCapacity)
            {
                const uint base = AirSkinListHeaderBytes + entry * AirSkinListEntryBytes;
                list.Store4(base, uint4(asuint(facePoint), asuint(float(demand) / AirSkinFilmUnitsPerGram)));
                list.Store4(base + 16, uint4(asuint(faceNormal), piece | AirSkinEntryDrying));
                demand = 0u;
            }
        }

        words.x = AirSkinPack(relativeSkin, AirSkinFaceFlux(grams, drying * area * timeStep, area, timeStep), dither.z);
        words.y = film;
        words.z = demand;
        skin.Store4(skinAddress, words);
    }

    if(WaveActiveAnyTrue(heated) && WaveIsFirstLane() && activityIndex != AirHumidityNone)
    {
        RWByteAddressBuffer activity = ResourceDescriptorHeap[NonUniformResourceIndex(activityIndex)];
        activity.InterlockedOr(0, 2u);
    }
}
