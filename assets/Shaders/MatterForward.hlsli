#ifndef MATTER_FORWARD_HLSLI
#define MATTER_FORWARD_HLSLI

// Matter MP2: the forward transparency pass's constants (b4) for the particles' draws (MatterDraw.hlsl) and their tile Lights
// (MatterTileLights.hlsl). MP0 kept this copy in MatterDraw.hlsl.
// The forward transparency pass's constants (ForwardTransparency.hlsl, ForwardTransparencyPass.h ForwardTransparencyConstants):
// copied here as declared there; keep them identical.
cbuffer ForwardTransparencyConstants : register(b4)
{
    // The render camera (jittered, as the draws), for the tile lists' rays.
    row_major float4x4 forwardInverseViewProjection;

    float3 forwardCameraPosition;
    uint forwardFlags;

    float3 forwardSunDirectionToLight;
    uint forwardTileListIndex;

    float3 forwardSunRadiance;
    uint forwardSceneLightBufferIndex;

    uint forwardSceneLightCount;
    uint forwardTilesX;
    uint forwardDepthIndex;
    float forwardEmissionScale;

    uint forwardEnvironmentIndex;
    uint forwardIrradianceIndex;
    uint forwardBrdfLutIndex;
    uint forwardAerialVolumeIndex;

    uint2 forwardRenderSize;
    uint forwardAerialSlices;
    uint forwardAerialTiles;

    float forwardAerialMaxDistance;
    uint forwardHazeIndex;
    float forwardHazeNear;
    float forwardHazeLogPerSlice;

    uint3 forwardHazeSize;
    uint forwardTopLevelValid;

    // F2: PSForwardMotion's opacity threshold.
    float forwardMotionThreshold;
    // F3: the front-layer depth (FORWARD_FRONT_DEPTH), the mirror ray's roughness limit and the scene color's level count.
    uint forwardFrontDepthIndex;
    float forwardMirrorRoughness;
    uint forwardSceneColorLevels;

    // F3: the scene color's levels (FORWARD_REFRACTION; level 0 the copy, each next half the size) and the frosted roughness.
    uint4 forwardSceneColorIndices;
    uint2 forwardSceneColorIndicesHigh;
    float forwardFrostedRoughness;
    uint forwardFrameIndex;

    // F3: the SHARC radiance cache this frame (FORWARD_SHARC; SharcNvConstants' read fields).
    uint forwardSharcHashEntriesIndex;
    uint forwardSharcAccumulationIndex;
    uint forwardSharcResolvedIndex;
    uint forwardSharcCapacity;

    float3 forwardSharcCameraPosition;
    float forwardSharcSceneScale;

    float forwardSharcRadianceScale;
    // The SHARC stable buffer (FORWARD_STABLE_CACHE; SharcNvResolve.hlsl SharcNvResolveStable).
    uint forwardSharcStableIndex;
    // Glass diffuse smoothing's excess store (ForwardOutlierInput): the previous frame's (SRV) and this frame's (UAV).
    uint forwardDiffusePreviousExcessIndex;
    uint forwardDiffuseExcessUAV;

    // Glass diffuse smoothing (FORWARD_DIFFUSE_SMOOTHED; ForwardDiffuseHistory): the previous frame's color and position histories
    // (SRVs) and this frame's (UAVs).
    uint forwardDiffusePreviousColorIndex;
    uint forwardDiffusePreviousPositionIndex;
    uint forwardDiffuseColorUAV;
    uint forwardDiffusePositionUAV;

    // The frame's haze visibility volume (HazeVisibility.hlsli), or 0xFFFFFFFF: the air is open everywhere.
    uint forwardHazeVisibilityIndex;
    // Decal phase P1 (former padding): the decal tables' frame element (SurfaceAccumulation.hlsli), or 0xFFFFFFFF.
    uint forwardDecalFrameIndex;
    uint2 forwardHazeVisibilityPadding;
}

static const uint FORWARD_TILE_LISTS = 2u;
static const uint FORWARD_AERIAL = 4u;
static const uint FORWARD_HAZE = 8u;

// ForwardTransparency.hlsl's tile lists (CSForwardLightTiles): 16 x 16 pixel tiles, each a count and up to 255 Light indices (or the
// overflow mark: walk the whole table).
static const uint ForwardTileSize = 16;
static const uint ForwardTileCapacity = 255;
static const uint ForwardTileBytes = (1 + ForwardTileCapacity) * 4;
static const uint ForwardTileOverflow = 0xFFFFFFFFu;

#endif
