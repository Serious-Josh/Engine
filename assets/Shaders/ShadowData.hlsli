#ifndef ENGINE_SHADOW_DATA
#define ENGINE_SHADOW_DATA

// Ray Tracing mode L2/L3: the frame's shadow maps for every consumer, through one raw buffer (LocalShadowAtlas.h): the sun's
// cascades (DirectionalShadowMaps) and the point/spot Light atlas. The deferred composite filters them; ray hits (GI,
// probes, reflections) read them instead of tracing shadow rays (Metro Exodus Enhanced: no shadow rays at hits).
// Layout constants must match LocalShadowAtlas.h.
static const uint ShadowDataSunHeaderBytes = 320u;
static const uint ShadowDataTileRecordOffset = 320u;
static const uint ShadowDataTileRecordBytes = 80u;
// L9: 1184 tiles in three bands (512², 256², 128²), up to 256 shadowed Lights, then the world grid (ShadowDataCellLights).
static const uint ShadowDataLightRecordOffset = 320u + 1184u * 80u;
static const uint ShadowDataLightRecordBytes = 32u;
static const uint ShadowDataLightMapOffset = 320u + 1184u * 80u + 256u * 32u;
static const uint ShadowDataLightMapCapacity = 65536u;
static const uint ShadowDataGridHeaderOffset = ShadowDataLightMapOffset + ShadowDataLightMapCapacity * 4u;
static const uint ShadowDataGridCountOffset = ShadowDataGridHeaderOffset + 32u;
static const uint ShadowDataGridCellCount = 32u * 16u * 32u;
static const uint ShadowDataGridListOffset = ShadowDataGridCountOffset + ShadowDataGridCellCount;
static const uint ShadowDataCellLightCapacity = 64u;
static const float2 ShadowDataAtlasSize = float2(8192.0f, 4096.0f);
static const uint ShadowDataNone = 0xFFFFFFFFu;

// {cascade count, map resolution, shadowed Light count, atlas descriptor}.
uint4 ShadowDataHeader(uint dataIndex)
{
    ByteAddressBuffer data = ResourceDescriptorHeap[dataIndex];
    return data.Load4(304u);
}

float4x4 ShadowDataLoadMatrix(ByteAddressBuffer data, uint offset)
{
    return float4x4(asfloat(data.Load4(offset)), asfloat(data.Load4(offset + 16u)), asfloat(data.Load4(offset + 32u)),
        asfloat(data.Load4(offset + 48u)));
}

// Bilinear depth comparison of the four texels around uv (GatherRed): 1 lit, 0 shadowed.
float ShadowDataCompare(Texture2D<float> map, SamplerState pointOrLinearSampler, float2 uv, float receiverDepth,
    float2 resolution)
{
    const float4 depths = map.GatherRed(pointOrLinearSampler, uv);
    const float4 lit = float4(receiverDepth <= depths.x, receiverDepth <= depths.y, receiverDepth <= depths.z,
        receiverDepth <= depths.w);
    const float2 f = frac(uv * resolution - 0.5f);
    // GatherRed order: x (0, 1), y (1, 1), z (1, 0), w (0, 0).
    return lerp(lerp(lit.w, lit.z, f.x), lerp(lit.x, lit.y, f.x), f.y);
}

// The sun's visibility at a ray hit from the first cascade that holds the point: one bilinear compare after a normal offset
// of a texel and a half. 1 beyond the cascades, and 1 when the frame has none (the caller then has no sun maps: Ray
// Tracing's High setting traces the sun; hits use these maps either way only when present).
float ShadowDataSunVisibility(uint dataIndex, SamplerState mapSampler, float3 position, float3 normal,
    float3 directionToLight)
{
    if(dataIndex == ShadowDataNone)
    {
        return 1.0f;
    }

    ByteAddressBuffer data = ResourceDescriptorHeap[dataIndex];
    const uint4 header = data.Load4(304u);
    const uint4 mapIndex = data.Load4(256u);
    const float4 texelSize = asfloat(data.Load4(272u));
    const float resolution = float(header.y);
    const float NdotL = saturate(dot(normal, directionToLight));

    [loop]
    for(uint cascade = 0u; cascade < min(header.x, 4u); ++cascade)
    {
        const float3 offsetPosition = position + normal * texelSize[cascade] * (1.5f + 2.0f * (1.0f - NdotL));
        const float4 clip = mul(ShadowDataLoadMatrix(data, cascade * 64u), float4(offsetPosition, 1.0f));
        const float2 uv = float2(clip.x * 0.5f + 0.5f, 0.5f - clip.y * 0.5f);
        const float margin = 2.0f / resolution;

        if(any(uv < margin) || any(uv > 1.0f - margin) || !(clip.z >= 0.0f) || clip.z > 1.0f)
        {
            continue;
        }

        Texture2D<float> map = ResourceDescriptorHeap[NonUniformResourceIndex(mapIndex[cascade])];
        return ShadowDataCompare(map, mapSampler, uv, clip.z, float2(resolution, resolution));
    }

    return 1.0f;
}

// Whether a table Light has atlas faces this frame.
bool ShadowDataLightShadowed(uint dataIndex, uint lightIndex)
{
    if(dataIndex == ShadowDataNone || lightIndex >= ShadowDataLightMapCapacity)
    {
        return false;
    }

    ByteAddressBuffer data = ResourceDescriptorHeap[dataIndex];
    return data.Load(ShadowDataLightMapOffset + lightIndex * 4u) != ShadowDataNone;
}

// A table Light's visibility from its atlas faces (1 when it has none this frame). A point Light's face is the major axis of
// the direction from the Light (+X, -X, +Y, -Y, +Z, -Z); the receiver moves along its normal by about a texel and a half at
// its distance. filterTaps 4: four bilinear 2 x 2 compares (a smooth 3 x 3 texel filter, the composite); 1: one (ray hits);
// 0: one, from texel loads (mapSampler unused).
float ShadowDataLocalVisibility(uint dataIndex, SamplerState mapSampler, uint lightIndex, float3 lightPosition,
    float3 position, float3 normal, uint filterTaps)
{
    if(dataIndex == ShadowDataNone || lightIndex >= ShadowDataLightMapCapacity)
    {
        return 1.0f;
    }

    ByteAddressBuffer data = ResourceDescriptorHeap[dataIndex];
    const uint shadowed = data.Load(ShadowDataLightMapOffset + lightIndex * 4u);
    const uint atlasIndex = data.Load(316u);

    if(shadowed == ShadowDataNone || atlasIndex == ShadowDataNone)
    {
        return 1.0f;
    }

    const uint recordBase = ShadowDataLightRecordOffset + shadowed * ShadowDataLightRecordBytes;
    const uint faces = data.Load(recordBase + 24u);
    const float3 fromLight = position - lightPosition;
    uint face = 0u;

    if(faces == 6u)
    {
        const float3 magnitude = abs(fromLight);
        face = magnitude.x >= magnitude.y && magnitude.x >= magnitude.z ? (fromLight.x >= 0.0f ? 0u : 1u) :
            magnitude.y >= magnitude.z ? (fromLight.y >= 0.0f ? 2u : 3u) : (fromLight.z >= 0.0f ? 4u : 5u);
    }

    const uint tile = data.Load(recordBase + face * 4u);
    const uint tileBase = ShadowDataTileRecordOffset + tile * ShadowDataTileRecordBytes;
    const float4 extra = asfloat(data.Load4(tileBase + 64u));

    // About a texel and a half at the receiver's distance, more at grazing light.
    const float distance = length(fromLight);
    const float NdotL = saturate(dot(normal, -fromLight / max(distance, 1.0e-4f)));
    const float3 offsetPosition = position + normal * (extra.w * distance * (1.0f + 1.5f * (1.0f - NdotL)));
    const float4 clip = mul(ShadowDataLoadMatrix(data, tileBase), float4(offsetPosition, 1.0f));

    if(!(clip.w > 0.0f))
    {
        return 1.0f;
    }

    const float3 ndc = clip.xyz / clip.w;

    if(ndc.z >= 1.0f)
    {
        return 1.0f;
    }

    // The tile's interior: the frustum's border keeps the filter's texels inside the tile (extra.z: its size in texels).
    const float border = 1.5f / extra.z;
    const float2 local = clamp(float2(ndc.x * 0.5f + 0.5f, 0.5f - ndc.y * 0.5f), border, 1.0f - border);
    const float2 uv = extra.xy + local * extra.z / ShadowDataAtlasSize;
    Texture2D<float> atlas = ResourceDescriptorHeap[NonUniformResourceIndex(atlasIndex)];

    // filterTaps 0 (L7, the mist): the same bilinear compare from four texel loads, for pipelines that bind no sampler.
    if(filterTaps == 0u)
    {
        const float2 texelPosition = uv * ShadowDataAtlasSize - 0.5f;
        const int2 base = int2(floor(texelPosition));
        const float2 f = texelPosition - float2(base);
        const float4 lit = float4(ndc.z <= atlas.Load(int3(base, 0)), ndc.z <= atlas.Load(int3(base + int2(1, 0), 0)),
            ndc.z <= atlas.Load(int3(base + int2(0, 1), 0)), ndc.z <= atlas.Load(int3(base + int2(1, 1), 0)));
        return lerp(lerp(lit.x, lit.y, f.x), lerp(lit.z, lit.w, f.x), f.y);
    }

    if(filterTaps <= 1u)
    {
        return ShadowDataCompare(atlas, mapSampler, uv, ndc.z, ShadowDataAtlasSize);
    }

    const float2 texel = 1.0f / ShadowDataAtlasSize;
    float visibility = 0.0f;

    [unroll]
    for(uint tap = 0u; tap < 4u; ++tap)
    {
        visibility += ShadowDataCompare(atlas, mapSampler, uv + (float2(tap & 1u, tap >> 1u) - 0.5f) * texel, ndc.z,
            ShadowDataAtlasSize);
    }

    return visibility * 0.25f;
}

// The shadowed Lights of this frame (at most 256): their count and table indices.
uint ShadowDataShadowedLightCount(uint dataIndex)
{
    return dataIndex == ShadowDataNone ? 0u : ShadowDataHeader(dataIndex).z;
}

uint ShadowDataShadowedLightIndex(uint dataIndex, uint shadowed)
{
    ByteAddressBuffer data = ResourceDescriptorHeap[dataIndex];
    return data.Load(ShadowDataLightRecordOffset + shadowed * ShadowDataLightRecordBytes + 28u);
}

// L9 (Metro's world-space Light clusters): the grid cell holding a ray hit, for hit shading that loops over only the point and
// spot Lights whose range reaches it (brightest first; shadowed through ShadowDataLocalVisibility where they have maps).
// Returns {first list byte, count}; a point outside the grid uses the nearest cell.
uint2 ShadowDataCellLights(uint dataIndex, float3 position)
{
    if(dataIndex == ShadowDataNone)
    {
        return uint2(0u, 0u);
    }

    ByteAddressBuffer data = ResourceDescriptorHeap[dataIndex];
    const float4 origin = asfloat(data.Load4(ShadowDataGridHeaderOffset));
    const uint4 dims = data.Load4(ShadowDataGridHeaderOffset + 16u);

    if(!(origin.w > 0.0f) || dims.x == 0u)
    {
        return uint2(0u, 0u);
    }

    const int3 cell = clamp(int3(floor((position - origin.xyz) / origin.w)), int3(0, 0, 0), int3(dims.xyz) - 1);
    const uint index = (uint(cell.z) * dims.y + uint(cell.y)) * dims.x + uint(cell.x);
    const uint countWord = data.Load(ShadowDataGridCountOffset + (index & ~3u));
    const uint count = (countWord >> ((index & 3u) * 8u)) & 0xFFu;
    return uint2(ShadowDataGridListOffset + index * ShadowDataCellLightCapacity * 2u, count);
}

// The slot-th Light of a cell's list (ShadowDataCellLights): its table index.
uint ShadowDataCellLight(uint dataIndex, uint2 cell, uint slot)
{
    ByteAddressBuffer data = ResourceDescriptorHeap[dataIndex];
    const uint byteOffset = cell.x + slot * 2u;
    return (data.Load(byteOffset & ~3u) >> ((byteOffset & 2u) * 8u)) & 0xFFFFu;
}

#endif
