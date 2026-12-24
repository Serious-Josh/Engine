#pragma once

#include <cstddef>
#include <cstdint>

// Decal phase P0 (build/decals/Decal_System_Design.md §5, §7.1; decisions DC1, DC10): the decal records, decal materials and
// world cell hash as the shaders read them. assets/Shaders/DecalShared.hlsli mirrors every layout and constant here.
namespace DecalLimits
{
    // DC10: placed decals resident at once, and the runtime ring pool (unused before phase P3). The table holds both.
    inline constexpr std::uint32_t PlacedCapacity = 16384u;
    inline constexpr std::uint32_t RuntimeCapacity = 4096u;
    // Paint canvases (2026-12-23): the canvas tiles' own range above the runtime ring (Accumulation::CanvasTileCapacity), so
    // canvases never take a placed decal's slot. Cell entries are 16-bit table indices: the table stays below 65,536.
    inline constexpr std::uint32_t CanvasCapacity = 1024u;
    inline constexpr std::uint32_t CanvasFirstSlot = PlacedCapacity + RuntimeCapacity;
    inline constexpr std::uint32_t TableCapacity = PlacedCapacity + RuntimeCapacity + CanvasCapacity;
    // Decal materials resident at once (rows of the decal material table).
    inline constexpr std::uint32_t MaterialCapacity = 1024u;
    // DC1/DC10: 1 m cells holding at most 32 decals; the Editor warns from 24.
    inline constexpr std::uint32_t DecalsPerCell = 32u;
    inline constexpr std::uint32_t DecalsPerCellWarning = 24u;
    inline constexpr float CellSize = 1.0f;
    // Hash slots (a power of two): 65,536 cells of 80 bytes, 5.2 MB of the 8 MB grid budget. Open addressing with linear
    // probing; the CPU keeps the load at most 3/4.
    inline constexpr std::uint32_t HashSlotCount = 1u << 16u;
    inline constexpr std::uint32_t HashMaximumLoadNumerator = 3u;
    inline constexpr std::uint32_t HashMaximumLoadDenominator = 4u;
    // Phase P2: the dynamic hash of decals that move (attached decals, runtime decals): 4,096 cells, 320 KB.
    inline constexpr std::uint32_t DynamicHashSlotCount = 1u << 12u;
    // A decal covering more cells than this is refused (a 16 x 16 x 16 m box; decals are surface detail, not volumes).
    inline constexpr std::uint32_t MaximumCellsPerDecal = 4096u;
    // Radiance cache regions one frame's decal changes take at most (SHARC takes 64 per frame, shared with geometry changes).
    inline constexpr std::size_t MaximumInvalidationRegions = 16u;
    // Cell coordinates are packed as 21 bits each (+-1,048 km): decals outside are refused.
    inline constexpr std::int32_t CellCoordinateBias = 1 << 20;
}

// GPUDecalRecord::flags.
namespace GpuDecalFlags
{
    // Bits 0-2: DecalBlendMode.
    inline constexpr std::uint32_t BlendModeMask = 7u;
    // Bits 8-15: the receiver mask (MaterialDecalGroup bits).
    inline constexpr std::uint32_t ReceiverShift = 8u;
    inline constexpr std::uint32_t ReceiverMask = 0xFFu << ReceiverShift;
    // The decal is drawn (phase P3 flips it with its level's reveal).
    inline constexpr std::uint32_t Visible = 1u << 16u;
    // p5-emissive-lights: the decal is one of the frame's decal lights (DecalLights.h); the path tracer weighs its emission at
    // BSDF-sampled hits against light sampling (DECAL_LIGHT in DecalShared.hlsli).
    inline constexpr std::uint32_t Light = 1u << 17u;
    // Paint canvases: the record is a canvas tile (an Accumulation decal whose texture holds the amounts). Its materialRow is
    // the texture's bindless descriptor, not a material row (DECAL_CANVAS in DecalShared.hlsli).
    inline constexpr std::uint32_t Canvas = 1u << 18u;
}

static_assert(DecalLimits::TableCapacity <= 65536u, "Cell entries hold 16-bit decal indices.");

// One decal: an oriented box projecting along its local -Z. A world point p is inside where every component of
// local = (dot(axisX, p - centre), dot(axisY, p - centre), dot(axisZ, p - centre)) is within [-0.5, 0.5]: the axes are the rows
// of the inverse of the decal's world matrix (its unit cube's), so they carry the box's size. Shaders form p - centre as the
// camera-relative position plus (camera position - centre), which keeps precision far from the origin.
struct GPUDecalRecord
{
    float centre[3] = {};
    float opacity = 1.0f;

    float axisX[3] = {};
    std::uint32_t materialRow = 0;

    float axisY[3] = {};
    std::uint32_t flags = 0;

    float axisZ[3] = {};
    // The fraction of the box's depth over which each end fades (DC7 depth fade).
    float depthFade = 0.1f;

    // The receiver's geometric normal against the decal's +Z (the direction it projects from): full up to the start angle's
    // cosine, none past the end angle's.
    float angleFadeCosStart = 0.5f;
    float angleFadeCosEnd = 0.17364818f;
    // The box's world width and height (metres), for the texture footprint.
    float width = 1.0f;
    float height = 1.0f;

    // The decal's +Z in the world (unit).
    float projection[3] = {};
    std::int32_t priority = 0;
};

static_assert(sizeof(GPUDecalRecord) == 96);
static_assert(offsetof(GPUDecalRecord, materialRow) == 28);
static_assert(offsetof(GPUDecalRecord, flags) == 44);
static_assert(offsetof(GPUDecalRecord, angleFadeCosStart) == 64);
static_assert(offsetof(GPUDecalRecord, projection) == 80);

// GPUDecalMaterial::flags.
namespace GpuDecalMaterialFlags
{
    inline constexpr std::uint32_t BlendModeMask = 7u;
    inline constexpr std::uint32_t HeightBlend = 1u << 3u;
    // Phase P2: the material changes the specular weight (specularOpacity > 0 and specular < 1): the resolve writes the
    // SurfaceExtras target, which exists only while a visible decal uses such a material.
    inline constexpr std::uint32_t Specular = 1u << 4u;
    // Phase P2: the material adds emission (emission > 0 and emissionOpacity > 0): the resolve writes the emission target.
    inline constexpr std::uint32_t Emission = 1u << 5u;
    // p5-emissive-lights: the material's emissive decals may become decal lights (DecalMaterialData::castsLight).
    inline constexpr std::uint32_t CastsLight = 1u << 6u;
}

// One decal material (DecalMaterialData) as the resolve reads it. Texture indices are bindless descriptors, 0xFFFFFFFF for none.
struct GPUDecalMaterial
{
    std::uint32_t colorTexture = 0xFFFFFFFFu;
    std::uint32_t normalTexture = 0xFFFFFFFFu;
    std::uint32_t maskTexture = 0xFFFFFFFFu;
    std::uint32_t emissionTexture = 0xFFFFFFFFu;

    // Linear color tint; w: the normal strength.
    float color[3] = {1.0f, 1.0f, 1.0f};
    float normalStrength = 1.0f;

    float colorOpacity = 1.0f;
    float normalOpacity = 1.0f;
    float roughnessOpacity = 1.0f;
    float metalnessOpacity = 1.0f;

    float aoOpacity = 1.0f;
    float emissionOpacity = 1.0f;
    float roughness = 0.6f;
    float metalness = 0.0f;

    // Linear emission color times luminance (nits).
    float emission[3] = {};
    std::uint32_t flags = 0;

    // Accumulation amounts: grime, soot, dust, wet.
    float accumulation[4] = {};

    float heightBlendThreshold = 0.5f;
    float heightBlendSoftness = 0.1f;
    // Phase P2: the specular weight multiplier and its opacity.
    float specular = 1.0f;
    float specularOpacity = 0.0f;
};

static_assert(sizeof(GPUDecalMaterial) == 112);
static_assert(offsetof(GPUDecalMaterial, emission) == 64);
static_assert(offsetof(GPUDecalMaterial, accumulation) == 80);

namespace GpuDecalCellFlags
{
    // Some decal the cell lists glows (DecalShared.hlsli DECAL_CELL_EMITS): the last path-traced hit looks for emissive decals
    // only in such cells.
    inline constexpr std::uint32_t Emits = 1u;
}

// One slot of the world cell hash: the cell's packed key (both words 0xFFFFFFFF when the slot is empty), its decal count, its
// GpuDecalCellFlags and up to 32 decal table indices, 16 bits each (two per word, the lower one first), sorted by priority
// (highest first) and then by the decal's order key.
struct GPUDecalCell
{
    std::uint32_t keyLow = 0xFFFFFFFFu;
    std::uint32_t keyHigh = 0xFFFFFFFFu;
    std::uint32_t count = 0;
    std::uint32_t flags = 0;
    std::uint32_t indices[16] = {};
};

static_assert(sizeof(GPUDecalCell) == 80);

// Decal phase P1: the decal tables as the ray-traced tiers find them (SurfaceAccumulation.hlsli GPUDecalFrame): one element the
// decal pass keeps current, so a shader needs only this buffer's descriptor index.
struct GPUDecalFrame
{
    std::uint32_t recordBufferIndex = 0xFFFFFFFFu;
    std::uint32_t materialBufferIndex = 0xFFFFFFFFu;
    std::uint32_t cellBufferIndex = 0xFFFFFFFFu;
    std::uint32_t hashMask = 0;

    std::uint32_t maximumProbe = 0;
    std::uint32_t decalCount = 0;
    // MaterialDecalGroup bits some visible decal receives on (DecalScene::ReceiverGroups): surfaces outside them skip the lookup.
    std::uint32_t receiverGroups = 0;
    // Phase P2: the dynamic hash (DecalScene::DynamicCells), looked up after the world hash; its decals draw over the world
    // hash's. dynamicMaximumProbe 0: no dynamic decal this frame.
    std::uint32_t dynamicCellBufferIndex = 0xFFFFFFFFu;

    std::uint32_t dynamicHashMask = 0;
    std::uint32_t dynamicMaximumProbe = 0;
    // Phase P4: the accumulation volume (AccumulationVolume.h): the brick pool's raw SRV and the brick hash's SRV, the hash's
    // longest probe and its slot mask. accumulationMaximumProbe 0: no brick resident.
    std::uint32_t accumulationPoolIndex = 0xFFFFFFFFu;
    std::uint32_t accumulationHashIndex = 0xFFFFFFFFu;

    std::uint32_t accumulationMaximumProbe = 0;
    std::uint32_t accumulationHashMask = 0;
    // Some material routes vertex colors to accumulation amounts (MaterialVertexColorRoute::Accumulation): the tiers resolve
    // accumulation on such surfaces even without decals or bricks.
    std::uint32_t vertexAmounts = 0;
    // p5-emissive-lights: some visible decal's material emits (DecalResolvePass::UsesEmission): the path tracers look decals
    // up at a path's last hit too, for their glow alone.
    std::uint32_t emittingDecals = 0;
};

static_assert(sizeof(GPUDecalFrame) == 64);

// DecalResolve.hlsl's constants.
struct DecalResolveConstants
{
    float inverseCameraRelativeViewProjection[16] = {};
    float cameraPosition[3] = {};
    std::uint32_t recordBufferIndex = 0;

    std::uint32_t materialBufferIndex = 0;
    std::uint32_t cellBufferIndex = 0;
    std::uint32_t hashMask = 0;
    std::uint32_t maximumProbe = 0;

    std::uint32_t resolution[2] = {};
    std::uint32_t depthIndex = 0;
    std::uint32_t gBufferMaterialIndex = 0;

    std::uint32_t gBufferSurfaceIndex = 0;
    std::uint32_t gBufferGeometricNormalIndex = 0;
    std::uint32_t materialTableIndex = 0;
    std::uint32_t outputMaterialIndex = 0;

    std::uint32_t outputSurfaceIndex = 0;
    std::uint32_t tileListIndex = 0;
    std::uint32_t tileArgumentsIndex = 0;
    float textureMipBias = 0.0f;

    // Diagnostics: a raw buffer counting the tiles that looked up decals and the tiles they changed; 0xFFFFFFFF for none.
    std::uint32_t statisticsIndex = 0xFFFFFFFFu;
    std::uint32_t debugFlags = 0;
    // The scratch targets' shader-resource views, for the write-back.
    std::uint32_t scratchMaterialIndex = 0;
    std::uint32_t scratchSurfaceIndex = 0;

    // Phase P2: the material AO in (the G-buffer's motion target) and out (the occlusion scratch target's UAV and SRV), and the
    // SurfaceExtras target's UAV (0xFFFFFFFF when absent).
    std::uint32_t gBufferMotionIndex = 0;
    std::uint32_t outputOcclusionIndex = 0;
    std::uint32_t scratchOcclusionIndex = 0;
    std::uint32_t extrasOutputIndex = 0xFFFFFFFFu;

    // The emission target's UAV (0xFFFFFFFF when no visible decal emits), the render scale of its nits, and the ray tracing
    // instance records with a switch for the height-blend ray.
    std::uint32_t emissionOutputIndex = 0xFFFFFFFFu;
    float emissionRenderScale = 1.0f;
    std::uint32_t instanceDataIndex = 0xFFFFFFFFu;
    std::uint32_t heightBlendEnabled = 0;

    // The dynamic hash (DecalScene::DynamicCells); dynamicMaximumProbe 0: no dynamic decal this frame.
    std::uint32_t dynamicCellBufferIndex = 0xFFFFFFFFu;
    std::uint32_t dynamicHashMask = 0;
    std::uint32_t dynamicMaximumProbe = 0;
    // Phase P4: the vertex color target's SRV (Renderer::RecordVertexColorPass) for materials routing vertex colors to
    // accumulation amounts; 0xFFFFFFFF when the frame has none.
    std::uint32_t vertexColorIndex = 0xFFFFFFFFu;

    // Phase P4: the accumulation volume (GPUDecalFrame's accumulation fields); accumulationMaximumProbe 0: no brick.
    std::uint32_t accumulationPoolIndex = 0xFFFFFFFFu;
    std::uint32_t accumulationHashIndex = 0xFFFFFFFFu;
    std::uint32_t accumulationMaximumProbe = 0;
    std::uint32_t accumulationHashMask = 0;
};

static_assert(sizeof(DecalResolveConstants) == 224);
