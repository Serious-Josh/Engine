#ifndef ENGINE_DECAL_SHARED
#define ENGINE_DECAL_SHARED

// Decal phase P0 (build/decals/Decal_System_Design.md §5, §7.1): the decal table, the decal material table and the world cell
// hash as every renderer path reads them. src/Renderer/Decals/DecalGpuTypes.h is the C++ twin of every layout and constant here;
// DecalCellHash.cpp is the CPU half of the hash (the same keys, hash function and probing).

static const uint DECAL_INDEX_NONE = 0xFFFFFFFFu;
static const uint DECALS_PER_CELL = 32u;
static const int DECAL_CELL_COORDINATE_BIAS = 1 << 20;

// GPUDecalRecord::flags.
static const uint DECAL_BLEND_MODE_MASK = 7u;
static const uint DECAL_RECEIVER_SHIFT = 8u;
static const uint DECAL_VISIBLE = 1u << 16u;
// p5-emissive-lights: the decal is one of the frame's decal lights (MeshLights.h), so the path tracer weighs its emission at
// BSDF-sampled hits against light sampling (SurfaceAccumulationDecalLightWeight).
static const uint DECAL_LIGHT = 1u << 17u;
// Paint canvases: a tile of the Accumulation Paint brush's paint. materialRow is then the tile texture's descriptor index (RGBA8:
// grime, soot, dust, wetness in the volume's dry-page units); the record has no material row.
static const uint DECAL_CANVAS = 1u << 18u;

// DecalBlendMode (src/assets/DecalMaterialAsset.h).
static const uint DECAL_BLEND_PAINT = 0u;
static const uint DECAL_BLEND_MULTIPLY = 1u;
static const uint DECAL_BLEND_NORMAL_ONLY = 2u;
static const uint DECAL_BLEND_EMISSIVE = 3u;
static const uint DECAL_BLEND_ACCUMULATION = 4u;

// GPUDecalMaterial::flags.
static const uint DECAL_MATERIAL_HEIGHT_BLEND = 1u << 3u;
static const uint DECAL_MATERIAL_SPECULAR = 1u << 4u;
static const uint DECAL_MATERIAL_EMISSION = 1u << 5u;
// p5-emissive-lights: the material's decals may become decal lights ("Casts light"; read on the CPU only).
static const uint DECAL_MATERIAL_CASTS_LIGHT = 1u << 6u;

static const uint DECAL_TEXTURE_NONE = 0xFFFFFFFFu;

// One decal: a box whose local position is (dot(axisX, d), dot(axisY, d), dot(axisZ, d)) for d = p - centre, inside where every
// component is within [-0.5, 0.5]; it projects along its local -Z (projection is its +Z in the world, unit).
struct GPUDecalRecord
{
    float3 centre;
    float opacity;

    float3 axisX;
    uint materialRow;

    float3 axisY;
    uint flags;

    float3 axisZ;
    float depthFade;

    float angleFadeCosStart;
    float angleFadeCosEnd;
    float width;
    float height;

    float3 projection;
    int priority;
};

struct GPUDecalMaterial
{
    uint colorTexture;
    uint normalTexture;
    uint maskTexture;
    uint emissionTexture;

    float3 color;
    float normalStrength;

    float colorOpacity;
    float normalOpacity;
    float roughnessOpacity;
    float metalnessOpacity;

    float aoOpacity;
    float emissionOpacity;
    float roughness;
    float metalness;

    float3 emission;
    uint flags;

    float4 accumulation;

    float heightBlendThreshold;
    float heightBlendSoftness;
    float specular;
    float specularOpacity;
};

// GPUDecalCell.flags: some decal the cell lists glows (DecalGpuTypes.h GpuDecalCellFlags::Emits).
static const uint DECAL_CELL_EMITS = 1u;

// One hash slot: its packed cell key (both words 0xFFFFFFFF when empty), its decal count, its flags (DECAL_CELL_EMITS) and 32
// sixteen-bit decal indices.
struct GPUDecalCell
{
    uint keyLow;
    uint keyHigh;
    uint count;
    uint flags;
    uint4 indices[4];
};

uint DecalHashMix(uint value)
{
    value ^= value >> 16u;
    value *= 0x7FEB352Du;
    value ^= value >> 15u;
    value *= 0x846CA68Bu;
    value ^= value >> 16u;
    return value;
}

// The cell of a world point: floor(p) per axis (1 m cells), biased into 21 bits each and packed into two words.
bool DecalCellKey(int3 cell, out uint2 key)
{
    const int3 biased = cell + DECAL_CELL_COORDINATE_BIAS;
    key = uint2(0xFFFFFFFFu, 0xFFFFFFFFu);

    if(any(biased < 0) || any(biased >= 2 * DECAL_CELL_COORDINATE_BIAS))
    {
        return false;
    }

    const uint3 coordinate = uint3(biased);
    // 64-bit key x | y << 21 | z << 42 as two words.
    key.x = coordinate.x | (coordinate.y << 21u);
    key.y = (coordinate.y >> 11u) | (coordinate.z << 10u);
    return true;
}

uint DecalCellHashOf(uint2 key, uint hashMask)
{
    return DecalHashMix(key.x * 0x9E3779B1u ^ DecalHashMix(key.y + 0x7F4A7C15u)) & hashMask;
}

// The slot holding a cell, or DECAL_INDEX_NONE: the walk from the cell's home slot to the key or an empty slot, never longer
// than the hash's longest probe.
uint DecalCellFind(StructuredBuffer<GPUDecalCell> cells, uint2 key, uint hashMask, uint maximumProbe)
{
    uint slot = DecalCellHashOf(key, hashMask);

    for(uint step = 0u; step < maximumProbe; ++step)
    {
        const uint2 stored = uint2(cells[slot].keyLow, cells[slot].keyHigh);

        if(all(stored == key))
        {
            return slot;
        }

        if(all(stored == uint2(0xFFFFFFFFu, 0xFFFFFFFFu)))
        {
            return DECAL_INDEX_NONE;
        }

        slot = (slot + 1u) & hashMask;
    }

    return DECAL_INDEX_NONE;
}

// The entry'th decal index of a cell (entries are sorted: highest priority first).
uint DecalCellEntry(GPUDecalCell cell, uint entry)
{
    const uint4 row = cell.indices[entry >> 3u];
    const uint pair = (entry & 4u) != 0u ? ((entry & 2u) != 0u ? row.w : row.z) : ((entry & 2u) != 0u ? row.y : row.x);
    return (entry & 1u) != 0u ? (pair >> 16u) : (pair & 0xFFFFu);
}

// The decal's local position of a point given relative to the camera: d = cameraRelative + (cameraPosition - centre), formed so
// that both terms stay small near the camera far from the origin.
float3 DecalLocalPosition(GPUDecalRecord decal, float3 cameraRelativePosition, float3 cameraPosition)
{
    const float3 offset = cameraRelativePosition + (cameraPosition - decal.centre);
    return float3(dot(decal.axisX, offset), dot(decal.axisY, offset), dot(decal.axisZ, offset));
}

#endif
