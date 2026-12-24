// Decal phase P0 (build/decals/Decal_System_Design.md §7.3, decision DC7): the decals of the raster G-buffer, after every
// G-buffer draw and before anything reads it (Renderer::EndGeometryPass).
//
// CSMain: one group per 8x8 tile. Each pixel finds its own 1 m cell in the decal hash; a tile with no pixel in a listed cell ends
// there (the common case: one depth read and one hash probe per pixel). Otherwise each pixel with a cell resolves its decals
// (SurfaceAccumulation.hlsli, Primary tier) on the surface the G-buffer holds, and writes the result to two scratch targets: base
// color and roughness, shading normal and metalness; pixels it did not change get roughness -1. A tile with a changed pixel is
// appended to the tile list, whose count is the instance count of the write-back's indirect draw.
// Phase P2: the material AO (the motion target's w) goes through a third scratch target. The specular weight goes straight to
// the SurfaceExtras target and the decals' emission straight to the emission target, when those exist this frame. Height-
// blended decals find the receiver's height-map value by an inline ray from the camera to the pixel (its triangle and UV).
//
// VSWriteBack / PSWriteBack: one quad per listed tile, drawn into the G-buffer's material, surface, geometric-normal and motion
// targets. Unchanged pixels are discarded. The surface target is written through an RGB mask and the geometric-normal and
// motion targets through alpha masks, so the material row (surface w), the geometric normal with its lift scale
// (geometric-normal xyz) and the motion (motion xyz) stay exactly as the geometry pass wrote them. The material target's sRGB encode is the hardware's, as for the geometry pass.

#include "SceneDepth.hlsli"
#include "MaterialRowChannel.hlsli"
#include "MaterialLighting.hlsli"
// Height-aware blending: DecalReceiverHeight below, fetched by the first height-blended decal at a pixel.
#define SURFACE_ACCUMULATION_HAS_RECEIVER_HEIGHT 1
// Phase P4: the cell lists are tested once per wave (SurfaceAccumulationApplyCellWave).
#define SURFACE_ACCUMULATION_WAVE_CELLS 1
#include "SurfaceAccumulation.hlsli"
#include "RayTracingInstanceData.hlsli"
#include "SceneRayMask.hlsli"

cbuffer DecalResolveConstants : register(b0)
{
    row_major float4x4 inverseCameraRelativeViewProjection;
    float3 cameraPosition;
    uint recordBufferIndex;

    uint materialBufferIndex;
    uint cellBufferIndex;
    uint hashMask;
    uint maximumProbe;

    uint2 resolution;
    uint depthIndex;
    uint gBufferMaterialIndex;

    uint gBufferSurfaceIndex;
    uint gBufferGeometricNormalIndex;
    uint materialTableIndex;
    uint outputMaterialIndex;

    uint outputSurfaceIndex;
    uint tileListIndex;
    uint tileArgumentsIndex;
    float textureMipBias;

    uint statisticsIndex;
    uint debugFlags;
    // The scratch targets' shader-resource views (the write-back reads what CSMain wrote through outputMaterialIndex and
    // outputSurfaceIndex).
    uint scratchMaterialIndex;
    uint scratchSurfaceIndex;

    // Phase P2: the material AO in (the G-buffer's motion target, w) and out (a scratch target: UAV for CSMain, SRV for the
    // write-back).
    uint gBufferMotionIndex;
    uint outputOcclusionIndex;
    uint scratchOcclusionIndex;
    // The SurfaceExtras target's UAV (specular weight in x) and the emission target's UAV, 0xFFFFFFFF when absent this frame.
    uint extrasOutputIndex;

    uint emissionOutputIndex;
    // Materials author emission in nits; the emission target holds it at the reference exposure's render scale.
    float emissionRenderScale;
    // The ray tracing instance records, for the height-blend ray; 0xFFFFFFFF without a scene.
    uint instanceDataIndex;
    uint heightBlendEnabled;

    // Phase P2: the dynamic hash (decals that move); dynamicMaximumProbe 0: none this frame.
    uint dynamicCellBufferIndex;
    uint dynamicHashMask;
    uint dynamicMaximumProbe;
    uint vertexColorIndex;

    // Phase P4: the accumulation volume; accumulationMaximumProbe 0: no brick resident.
    uint accumulationPoolIndex;
    uint accumulationHashIndex;
    uint accumulationMaximumProbe;
    uint accumulationHashMask;
}

// Trilinear clamp: a decal's texture never wraps past its box.
SamplerState decalSampler : register(s0);
// Trilinear wrap: the receiver's own textures (its height map).
SamplerState receiverSampler : register(s1);
// The ray tracing scene, for the height-blend ray (bound only while a visible decal uses height blending).
RaytracingAccelerationStructure decalScene : register(t0);

static const uint DECAL_TILE_SIZE = 8u;
static const uint DECAL_STATISTICS_NONE = 0xFFFFFFFFu;
// Roughness of a scratch pixel the resolve did not change.
static const float DECAL_UNCHANGED = -1.0f;
// The tile list's draw arguments: (vertices per instance, instance count, first vertex, first instance).
static const uint DECAL_TILE_INSTANCE_COUNT_OFFSET = 4u;

groupshared uint tileHasCandidates;
groupshared uint tileChanged;

float3 DecalUnprojectCameraRelative(uint2 pixel, float depth)
{
    const float2 uv = (float2(pixel) + 0.5f) / float2(resolution);
    const float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
    const float4 relative = mul(inverseCameraRelativeViewProjection, float4(ndc, depth, 1.0f));
    return relative.xyz / relative.w;
}

// The receiver's material flags (GPUMaterial layerFlags and lobeFlags: its decal groups, whether it accepts accumulation, its
// porosity), zero for a pixel whose stored row is not a material row (PSR-replaced pixels, invalid values).
uint2 DecalReceiverFlags(float storedRow)
{
    const uint row = MaterialRowDecode(storedRow);
    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialTableIndex];
    uint materialCount;
    uint materialStride;
    materials.GetDimensions(materialCount, materialStride);

    if(row == MATERIAL_ROW_NONE || row >= materialCount)
    {
        return uint2(0u, 0u);
    }

    return uint2(materials[row].layerFlags, materials[row].lobeFlags);
}

// Phase P4: the accumulation volume as the constants give it.
AccumulationVolume DecalAccumulationVolume()
{
    AccumulationVolume volume;
    volume.poolIndex = accumulationPoolIndex;
    volume.hashIndex = accumulationHashIndex;
    volume.maximumProbe = accumulationMaximumProbe;
    volume.hashMask = accumulationHashMask;
    return volume;
}

// Height-aware blending (phase P2): the receiver's own height-map value where the view ray meets it, from the ray tracing
// scene's copy of the triangle (its UV), at the texture level of the raster cone. Negative without a scene, a hit or a height
// map. A parallax pixel's depth lies on its relief, behind the triangle, so the ray ends a little past it.
float DecalReceiverHeight(float3 cameraRelativePosition, float coneWidth, uint receiverRow)
{
    if(heightBlendEnabled == 0u || instanceDataIndex == 0xFFFFFFFFu)
    {
        return -1.0f;
    }

    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialTableIndex];

    if(materials[receiverRow].heightTextureIndex == 0xFFFFFFFFu)
    {
        return -1.0f;
    }

    const float distance = length(cameraRelativePosition);
    RayDesc ray;
    ray.Origin = cameraPosition;
    ray.Direction = cameraRelativePosition / distance;
    ray.TMin = max(distance * 0.98f - 0.05f, 0.0f);
    ray.TMax = distance * 1.02f + 0.05f;

    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
    query.TraceRayInline(decalScene, RAY_FLAG_NONE, SCENE_RAY_MASK, ray);
    query.Proceed();

    if(query.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
    {
        return -1.0f;
    }

    StructuredBuffer<RayTracingInstanceData> instances = ResourceDescriptorHeap[instanceDataIndex];
    const RayTracingInstanceData instance = instances[query.CommittedInstanceID()];
    const uint primitive = COMMITTED_TRIANGLE_INDEX(query);
    const GPUMaterial material = materials[ResolveHitMaterial(instance, primitive)];

    if(material.heightTextureIndex == 0xFFFFFFFFu)
    {
        return -1.0f;
    }

    // The triangle's corners and UVs.
    uint3 indices = uint3(primitive * 3u, primitive * 3u + 1u, primitive * 3u + 2u);

    if(instance.indexed != 0u)
    {
        ByteAddressBuffer indexBuffer = ResourceDescriptorHeap[NonUniformResourceIndex(instance.indexBufferIndex)];
        indices = indexBuffer.Load3(primitive * 3u * 4u);
    }

    ByteAddressBuffer vertexBuffer = ResourceDescriptorHeap[NonUniformResourceIndex(instance.vertexBufferIndex)];
    const float3x4 objectToWorld = query.CommittedObjectToWorld3x4();
    const float3 position0 = mul(objectToWorld, float4(asfloat(vertexBuffer.Load3(indices.x * instance.vertexStride)), 1.0f));
    const float3 position1 = mul(objectToWorld, float4(asfloat(vertexBuffer.Load3(indices.y * instance.vertexStride)), 1.0f));
    const float3 position2 = mul(objectToWorld, float4(asfloat(vertexBuffer.Load3(indices.z * instance.vertexStride)), 1.0f));
    const float2 uv0 = asfloat(vertexBuffer.Load2(indices.x * instance.vertexStride + instance.uvOffset));
    const float2 uv1 = asfloat(vertexBuffer.Load2(indices.y * instance.vertexStride + instance.uvOffset));
    const float2 uv2 = asfloat(vertexBuffer.Load2(indices.z * instance.vertexStride + instance.uvOffset));

    const float2 barycentrics = query.CommittedTriangleBarycentrics();
    const float2 uv = uv0 * (1.0f - barycentrics.x - barycentrics.y) + uv1 * barycentrics.x + uv2 * barycentrics.y;
    const float logFootprint = RayConeTriangleLogFootprint(coneWidth, position1 - position0, position2 - position0,
        MaterialUVVector(material, uv1 - uv0), MaterialUVVector(material, uv2 - uv0), ray.Direction);

    Texture2D<float4> heightTexture = ResourceDescriptorHeap[NonUniformResourceIndex(material.heightTextureIndex)];
    return saturate(RayConeSample(heightTexture, receiverSampler, MaterialUV(material, uv), logFootprint).r);
}

// receiverHeightContext.x: the receiver's material row.
float SurfaceAccumulationReceiverHeight(SurfaceAccumulationSurface surface)
{
    return DecalReceiverHeight(surface.cameraRelativePosition, surface.coneWidth, asuint(surface.receiverHeightContext.x));
}

// Phase P4 Draw Modes (EditorViewMode.h): DECAL_DRAW_DECALS colors a pixel by its cell's decal count, DECAL_DRAW_ACCUMULATION
// by its accumulation amounts.
static const uint DECAL_DRAW_DECALS = 1u;
static const uint DECAL_DRAW_ACCUMULATION = 2u;

// Blue (low) through green and yellow to red (high), for a value 0-1.
float3 DecalHeatColor(float value)
{
    const float t = saturate(value) * 3.0f;
    return t < 1.0f ? lerp(float3(0.05f, 0.15f, 0.9f), float3(0.05f, 0.8f, 0.2f), t) :
        (t < 2.0f ? lerp(float3(0.05f, 0.8f, 0.2f), float3(0.95f, 0.85f, 0.05f), t - 1.0f) :
        lerp(float3(0.95f, 0.85f, 0.05f), float3(0.95f, 0.08f, 0.05f), t - 2.0f));
}

// 1 on the lines of a grid of `spacing` metres through the world origin (a few millimetres wide), 0 between them.
float DecalGridLine(float3 position, float3 normal, float spacing)
{
    const float3 cell = position / spacing;
    const float3 distance = abs(cell - round(cell)) * spacing;
    // Lines run across the surface: the axis the surface faces is left out.
    const float3 across = step(abs(normal), 0.9f);
    const float3 near = step(distance, 0.008f) * across;
    return saturate(near.x + near.y + near.z);
}

// A cell's decal count for the Decals Draw Mode: paint canvas tiles (hidden decals) are left out.
uint DecalDrawModeCellCount(StructuredBuffer<GPUDecalCell> cells, uint slot)
{
    StructuredBuffer<GPUDecalRecord> records = ResourceDescriptorHeap[recordBufferIndex];
    const uint count = cells[slot].count;
    const uint listed = min(count, DECALS_PER_CELL);
    uint canvases = 0u;

    for(uint entry = 0u; entry < listed; ++entry)
    {
        canvases += (records[SurfaceAccumulationCellEntry(cells, slot, entry)].flags & DECAL_CANVAS) != 0u ? 1u : 0u;
    }

    return count - canvases;
}

// The Draw Mode color of a surface pixel.
float3 DecalDrawModeColor(float3 position, float3 normal, float3 resolvedColor)
{
    if(debugFlags == DECAL_DRAW_DECALS)
    {
        uint count = 0u;
        uint2 key;

        if(DecalCellKey(int3(floor(position)), key))
        {
            StructuredBuffer<GPUDecalCell> cells = ResourceDescriptorHeap[cellBufferIndex];
            const uint slot = DecalCellFind(cells, key, hashMask, maximumProbe);
            count = slot != DECAL_INDEX_NONE ? DecalDrawModeCellCount(cells, slot) : 0u;

            if(dynamicMaximumProbe != 0u)
            {
                StructuredBuffer<GPUDecalCell> dynamicCells = ResourceDescriptorHeap[dynamicCellBufferIndex];
                const uint dynamicSlot = DecalCellFind(dynamicCells, key, dynamicHashMask, dynamicMaximumProbe);
                count += dynamicSlot != DECAL_INDEX_NONE ? DecalDrawModeCellCount(dynamicCells, dynamicSlot) : 0u;
            }
        }

        const float3 heat = count != 0u ? WorkingFromAsset(DecalHeatColor(float(count - 1u) / float(DECALS_PER_CELL - 1u))) : resolvedColor;
        return lerp(lerp(resolvedColor * 0.3f, heat, count != 0u ? 0.85f : 0.0f), float3(0.0f, 0.0f, 0.0f),
            count != 0u ? DecalGridLine(position, normal, 1.0f) * 0.8f : 0.0f);
    }

    float4 dry = float4(0.0f, 0.0f, 0.0f, 0.0f);
    float2 frozen = float2(0.0f, 0.0f);

    if(accumulationMaximumProbe == 0u || !AccumulationSample(DecalAccumulationVolume(), position, dry, frozen))
    {
        return resolvedColor;
    }

    // Each amount adds its color; a pixel with none stays dim grey.
    float3 color = float3(0.12f, 0.12f, 0.12f);
    color = lerp(color, float3(0.45f, 0.28f, 0.10f), saturate(dry.x));
    color = lerp(color, float3(0.01f, 0.01f, 0.01f), saturate(dry.y));
    color = lerp(color, float3(0.85f, 0.70f, 0.45f), saturate(dry.z));
    color = lerp(color, float3(0.05f, 0.25f, 0.95f), saturate(dry.w));
    color = lerp(color, float3(0.10f, 0.95f, 0.95f), saturate(frozen.y));
    color = lerp(color, float3(1.0f, 1.0f, 1.0f), saturate(frozen.x * 4.0f));
    return WorkingFromAsset(lerp(color, float3(1.0f, 0.0f, 1.0f), DecalGridLine(position, normal, 0.5f) * 0.6f));
}

float3 DecalUnit(float3 vector, float3 fallback)
{
    const float lengthSquared = dot(vector, vector);
    return lengthSquared > 1.0e-8f && isfinite(lengthSquared) ? vector * rsqrt(lengthSquared) : fallback;
}

[numthreads(8, 8, 1)]
void CSMain(uint3 pixelID : SV_DispatchThreadID, uint3 groupID : SV_GroupID, uint threadIndex : SV_GroupIndex)
{
    if(threadIndex == 0u)
    {
        tileHasCandidates = 0u;
        tileChanged = 0u;
    }

    GroupMemoryBarrierWithGroupSync();

    // Stage 1: the pixel's cell.
    const uint2 pixel = pixelID.xy;
    const bool inside = all(pixel < resolution);
    float depth = SCENE_DEPTH_FAR;
    float3 cameraRelativePosition = float3(0.0f, 0.0f, 0.0f);
    bool candidate = false;

    if(inside)
    {
        Texture2D<float> depthTexture = ResourceDescriptorHeap[depthIndex];
        depth = depthTexture.Load(int3(pixel, 0));
    }

    if(SceneDepthIsSurface(depth))
    {
        cameraRelativePosition = DecalUnprojectCameraRelative(pixel, depth);
        uint2 key;

        if(all(isfinite(cameraRelativePosition)) && DecalCellKey(int3(floor(cameraPosition + cameraRelativePosition)), key))
        {
            StructuredBuffer<GPUDecalCell> cells = ResourceDescriptorHeap[cellBufferIndex];
            candidate = DecalCellFind(cells, key, hashMask, maximumProbe) != DECAL_INDEX_NONE;

            if(!candidate && dynamicMaximumProbe != 0u)
            {
                StructuredBuffer<GPUDecalCell> dynamicCells = ResourceDescriptorHeap[dynamicCellBufferIndex];
                candidate = DecalCellFind(dynamicCells, key, dynamicHashMask, dynamicMaximumProbe) != DECAL_INDEX_NONE;
            }
        }

        // Phase P4: or the pixel's accumulation brick exists.
        if(!candidate && accumulationMaximumProbe != 0u && all(isfinite(cameraRelativePosition)))
        {
            const int3 voxel = int3(floor((cameraPosition + cameraRelativePosition) / ACCUMULATION_VOXEL_SIZE));
            GPUAccumulationBrick brick;
            candidate = AccumulationFindBrick(DecalAccumulationVolume(), voxel >> int(ACCUMULATION_BRICK_VOXELS_LOG2), brick);
        }

        // Or its material routes vertex colors to accumulation amounts.
        if(!candidate && vertexColorIndex != DECAL_INDEX_NONE)
        {
            Texture2D<float4> surfaceTarget = ResourceDescriptorHeap[gBufferSurfaceIndex];
            const uint layerFlags = DecalReceiverFlags(surfaceTarget.Load(int3(pixel, 0)).w).x;
            candidate = (layerFlags & (1u << 29u)) != 0u && SurfaceAccumulationHasVertexAmounts(layerFlags);
        }
    }

    if(WaveActiveAnyTrue(candidate) && WaveIsFirstLane())
    {
        InterlockedOr(tileHasCandidates, 1u);
    }

    GroupMemoryBarrierWithGroupSync();

    if(tileHasCandidates == 0u)
    {
        return;
    }

    // Stage 2: the candidate pixels' decals on the G-buffer surface.
    bool changed = false;
    float4 outputMaterial = float4(0.0f, 0.0f, 0.0f, DECAL_UNCHANGED);
    float4 outputSurface = float4(0.0f, 0.0f, 0.0f, 0.0f);
    float outputOcclusion = 1.0f;

    if(candidate)
    {
        Texture2D<float4> materialTarget = ResourceDescriptorHeap[gBufferMaterialIndex];
        Texture2D<float4> surfaceTarget = ResourceDescriptorHeap[gBufferSurfaceIndex];
        Texture2D<float4> geometricNormalTarget = ResourceDescriptorHeap[gBufferGeometricNormalIndex];
        const float4 storedMaterial = materialTarget.Load(int3(pixel, 0));
        const float4 storedSurface = surfaceTarget.Load(int3(pixel, 0));
        const float4 storedGeometricNormal = geometricNormalTarget.Load(int3(pixel, 0));
        Texture2D<float4> motionTarget = ResourceDescriptorHeap[gBufferMotionIndex];

        SurfaceAccumulationSurface surface = SurfaceAccumulationEmptySurface();
        surface.cameraRelativePosition = cameraRelativePosition;
        surface.cameraPosition = cameraPosition;
        surface.geometricNormal = DecalUnit(storedGeometricNormal.xyz, float3(0.0f, 1.0f, 0.0f));
        surface.shadingNormal = DecalUnit(storedSurface.xyz, surface.geometricNormal);
        surface.baseColor = storedMaterial.rgb;
        surface.roughness = storedMaterial.a;
        surface.metalness = storedGeometricNormal.w;
        surface.occlusion = saturate(motionTarget.Load(int3(pixel, 0)).w);
        const uint2 receiverFlags = DecalReceiverFlags(storedSurface.w);
        surface.decalGroups = (receiverFlags.x >> GPU_MATERIAL_LAYER_DECAL_GROUP_SHIFT) & GPU_MATERIAL_LAYER_DECAL_GROUP_MASK;
        surface.accumulationInputs = SurfaceAccumulationMaterialInputs(receiverFlags.x, receiverFlags.y);

        if(vertexColorIndex != DECAL_INDEX_NONE)
        {
            Texture2D<float4> vertexColors = ResourceDescriptorHeap[vertexColorIndex];
            surface.decalAmounts = SurfaceAccumulationVertexAmounts(receiverFlags.x, vertexColors.Load(int3(pixel, 0)));
        }

        const RayCone cone = RayConeRasterPrimary(inverseCameraRelativeViewProjection, resolution, cameraRelativePosition,
            textureMipBias);
        surface.coneWidth = RayConeValid(cone) ? RayConeWidthAt(cone, 0.0f) : -1.0f;

        surface.receiverHeightContext.x = asfloat(MaterialRowDecode(storedSurface.w));

        SurfaceAccumulationTables tables;
        tables.recordBufferIndex = recordBufferIndex;
        tables.materialBufferIndex = materialBufferIndex;
        tables.cellBufferIndex = cellBufferIndex;
        tables.hashMask = hashMask;
        tables.maximumProbe = maximumProbe;
        tables.receiverGroups = 0xFFFFFFFFu;
        tables.dynamicCellBufferIndex = dynamicCellBufferIndex;
        tables.dynamicHashMask = dynamicHashMask;
        tables.dynamicMaximumProbe = dynamicMaximumProbe;
        tables.decalCount = 1u;
        tables.accumulation = DecalAccumulationVolume();
        tables.vertexAmounts = vertexColorIndex != DECAL_INDEX_NONE ? 1u : 0u;
        const float3 baseColorBefore = surface.baseColor;

        if((surface.decalGroups != 0u || (surface.accumulationInputs & SURFACE_ACCUMULATION_ACCEPTS) != 0u) &&
            SurfaceAccumulationResolve(SURFACE_ACCUMULATION_TIER_PRIMARY, tables, decalSampler,
            surface))
        {
            changed = true;
            outputMaterial = float4(saturate(surface.baseColor), saturate(surface.roughness));
            outputSurface = float4(surface.shadingNormal, saturate(surface.metalness));
            outputOcclusion = saturate(surface.occlusion);

            // Pixels no decal dulls keep the target's clear value (1).
            if(extrasOutputIndex != 0xFFFFFFFFu && surface.specularWeight < 1.0f)
            {
                RWTexture2D<unorm float4> extrasOutput = ResourceDescriptorHeap[extrasOutputIndex];
                extrasOutput[pixel] = float4(saturate(surface.specularWeight), 0.0f, 0.0f, 0.0f);
            }

            // The emission target holds only decal emission yet (the emissive pass draws over it later).
            if(emissionOutputIndex != 0xFFFFFFFFu && any(surface.emission > 0.0f))
            {
                RWTexture2D<float3> emissionOutput = ResourceDescriptorHeap[emissionOutputIndex];
                emissionOutput[pixel] = surface.emission * emissionRenderScale;
            }
        }

        // Phase P4: the Editor's Decals and Accumulation Draw Modes replace the color with their view: matte and unoccluded,
        // and mostly emitted (in GPU units at the reference exposure, near mid grey to white) so dark rooms still show it.
        if(debugFlags != 0u)
        {
            const float3 shown = outputMaterial.a >= 0.0f ? outputMaterial.rgb : baseColorBefore;
            const float3 view = DecalDrawModeColor(cameraPosition + cameraRelativePosition, surface.geometricNormal,
                saturate(shown));
            changed = true;
            outputMaterial = float4(view * 0.25f, 1.0f);
            outputSurface = float4(surface.shadingNormal, 0.0f);
            outputOcclusion = 1.0f;

            if(emissionOutputIndex != 0xFFFFFFFFu)
            {
                RWTexture2D<float3> emissionOutput = ResourceDescriptorHeap[emissionOutputIndex];
                emissionOutput[pixel] = view * view * 0.2f;
            }
        }
    }

    // Stage 3: every pixel of a candidate tile writes its scratch texels (the write-back reads the whole tile).
    if(inside)
    {
        RWTexture2D<float4> materialOutput = ResourceDescriptorHeap[outputMaterialIndex];
        RWTexture2D<float4> surfaceOutput = ResourceDescriptorHeap[outputSurfaceIndex];
        RWTexture2D<unorm float> occlusionOutput = ResourceDescriptorHeap[outputOcclusionIndex];
        materialOutput[pixel] = outputMaterial;
        surfaceOutput[pixel] = outputSurface;
        occlusionOutput[pixel] = outputOcclusion;
    }

    if(WaveActiveAnyTrue(changed) && WaveIsFirstLane())
    {
        InterlockedOr(tileChanged, 1u);
    }

    GroupMemoryBarrierWithGroupSync();

    if(threadIndex != 0u)
    {
        return;
    }

    if(statisticsIndex != DECAL_STATISTICS_NONE)
    {
        RWByteAddressBuffer statistics = ResourceDescriptorHeap[statisticsIndex];
        statistics.InterlockedAdd(0u, 1u);

        if(tileChanged != 0u)
        {
            statistics.InterlockedAdd(4u, 1u);
        }
    }

    if(tileChanged != 0u)
    {
        RWByteAddressBuffer tileArguments = ResourceDescriptorHeap[tileArgumentsIndex];
        RWStructuredBuffer<uint> tileList = ResourceDescriptorHeap[tileListIndex];
        uint tileSlot;
        tileArguments.InterlockedAdd(DECAL_TILE_INSTANCE_COUNT_OFFSET, 1u, tileSlot);
        tileList[tileSlot] = groupID.x | (groupID.y << 16u);
    }
}

struct DecalWriteBackVertex
{
    float4 position : SV_Position;
};

// One quad (two triangles, six vertices) per listed tile; the viewport clips tiles at the image's right and bottom edges.
DecalWriteBackVertex VSWriteBack(uint vertexID : SV_VertexID, uint instanceID : SV_InstanceID)
{
    StructuredBuffer<uint> tileList = ResourceDescriptorHeap[tileListIndex];
    const uint tile = tileList[instanceID];
    static const uint2 corners[6] = {uint2(0u, 0u), uint2(1u, 0u), uint2(0u, 1u), uint2(0u, 1u), uint2(1u, 0u), uint2(1u, 1u)};
    const uint2 pixel = (uint2(tile & 0xFFFFu, tile >> 16u) + corners[vertexID]) * DECAL_TILE_SIZE;
    const float2 uv = float2(pixel) / float2(resolution);

    DecalWriteBackVertex output;
    output.position = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 0.0f, 1.0f);
    return output;
}

struct DecalWriteBackTargets
{
    // Base color and roughness (all channels).
    float4 material : SV_Target0;
    // The shading normal (RGB only: w keeps the material row).
    float4 surface : SV_Target1;
    // Metalness (alpha only: xyz keep the geometric normal and its lift scale).
    float4 geometricNormal : SV_Target2;
    // Phase P2: the material AO (alpha only: xyz keep the motion).
    float4 motion : SV_Target3;
};

DecalWriteBackTargets PSWriteBack(DecalWriteBackVertex input)
{
    const int3 pixel = int3(input.position.xy, 0);
    Texture2D<float4> materialScratch = ResourceDescriptorHeap[scratchMaterialIndex];
    const float4 material = materialScratch.Load(pixel);

    if(material.a < 0.0f)
    {
        discard;
    }

    Texture2D<float4> surfaceScratch = ResourceDescriptorHeap[scratchSurfaceIndex];
    const float4 surface = surfaceScratch.Load(pixel);

    DecalWriteBackTargets output;
    output.material = material;
    output.surface = float4(surface.xyz, 0.0f);
    output.geometricNormal = float4(0.0f, 0.0f, 0.0f, surface.w);
    Texture2D<float> occlusionScratch = ResourceDescriptorHeap[scratchOcclusionIndex];
    output.motion = float4(0.0f, 0.0f, 0.0f, occlusionScratch.Load(pixel));
    return output;
}
