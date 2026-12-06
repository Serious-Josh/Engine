// Emissive mesh lights (2026-12-05): each mesh light's triangle area CDF, which PathTraceSampleMeshLight
// (PathTraceReference.hlsl) inverts to pick a triangle by area. One group per mesh light walks its instance's triangles in
// chunks of 256: entry t of the light's CDF is the running sum of the world-space areas of triangles 0..t, where a triangle
// that cannot emit (a material without emission, a forward material no ray hits, or an invalid material) counts zero, so
// light sampling never picks it. The last entry is the light's emitting area. The same pass bakes each triangle in world
// space (vertex 0, both edges, the emission factor; zero emission for one that cannot emit) and, once the CDF is complete,
// the light's guide table. Recorded whenever MeshLightBuffer uploads new records (MeshLights.h, the layout
// PathTraceReference.hlsl reads).

#include "../MaterialAlphaTest.hlsli"

cbuffer MeshLightCdfConstants : register(b0)
{
    uint meshLightBufferIndex; // RWByteAddressBuffer UAV of the mesh light buffer.
    uint instanceDataIndex;
    uint materialBufferIndex;
    uint meshLightCount;
};

static const uint MESH_LIGHT_HEADER_BYTES = 16u;
static const uint MESH_LIGHT_RECORD_BYTES = 64u;
static const uint MESH_LIGHT_CDF_GROUP_SIZE = 256u;
static const uint MESH_LIGHT_GUIDE_ENTRIES = 64u; // MeshLightBuffer::GuideEntries
static const uint MESH_LIGHT_TRIANGLE_BYTES = 48u;

// Inclusive prefix sums across the group: each wave's own (WavePrefixSum), then the totals of the waves before it.
groupshared float g_waveTotals[MESH_LIGHT_CDF_GROUP_SIZE];

// The triangle's emitting area (0 when it cannot emit); its world-space triangle and emission factor go to the light's
// triangle data at triangleOffset.
float MeshLightTriangleEmittingArea(globallycoherent RWByteAddressBuffer meshLights, uint triangleOffset, RayTracingInstanceData instance,
    float4 row0, float4 row1, float4 row2, uint primitive, uint materialCount)
{
    const uint materialIndex = ResolveHitMaterial(instance, primitive);
    float3 emission = float3(0.0f, 0.0f, 0.0f);

    if(materialIndex < materialCount)
    {
        StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
        const GPUMaterial material = materials[materialIndex];

        if((material.lobeFlags & GPU_MATERIAL_EMISSION) != 0u && any(material.emission > 0.0f) &&
            (material.opacityFlags & GPU_MATERIAL_OPACITY_FORWARD) == 0u)
        {
            emission = max(material.emission, 0.0f);
        }
    }

    uint3 indices = uint3(primitive * 3u, primitive * 3u + 1u, primitive * 3u + 2u);

    if(instance.indexed != 0u)
    {
        ByteAddressBuffer indexBuffer = ResourceDescriptorHeap[NonUniformResourceIndex(instance.indexBufferIndex)];
        indices = indexBuffer.Load3(primitive * 3u * 4u);
    }

    // Positions are R32G32B32 at vertex offset 0 (as the BLAS reads them).
    ByteAddressBuffer vertexBuffer = ResourceDescriptorHeap[NonUniformResourceIndex(instance.vertexBufferIndex)];
    const float4 p0 = float4(asfloat(vertexBuffer.Load3(indices.x * instance.vertexStride)), 1.0f);
    const float4 p1 = float4(asfloat(vertexBuffer.Load3(indices.y * instance.vertexStride)), 1.0f);
    const float4 p2 = float4(asfloat(vertexBuffer.Load3(indices.z * instance.vertexStride)), 1.0f);
    const float3 world0 = float3(dot(row0, p0), dot(row1, p0), dot(row2, p0));
    const float3 world1 = float3(dot(row0, p1), dot(row1, p1), dot(row2, p1));
    const float3 world2 = float3(dot(row0, p2), dot(row1, p2), dot(row2, p2));
    const float3 edge1 = world1 - world0;
    const float3 edge2 = world2 - world0;
    const float area = 0.5f * length(cross(edge1, edge2));
    const bool emits = any(emission > 0.0f) && area > 0.0f && isfinite(area);
    emission = emits ? emission : float3(0.0f, 0.0f, 0.0f);
    const uint address = triangleOffset + primitive * MESH_LIGHT_TRIANGLE_BYTES;
    meshLights.Store4(address, asuint(float4(world0, edge1.x)));
    meshLights.Store4(address + 16u, asuint(float4(edge1.yz, edge2.xy)));
    meshLights.Store4(address + 32u, asuint(float4(edge2.z, emission)));
    return emits ? area : 0.0f;
}

[numthreads(MESH_LIGHT_CDF_GROUP_SIZE, 1, 1)]
void main(uint3 group : SV_GroupID, uint thread : SV_GroupIndex)
{
    const uint light = group.x;

    if(light >= meshLightCount)
    {
        return;
    }

    globallycoherent RWByteAddressBuffer meshLights = ResourceDescriptorHeap[meshLightBufferIndex];
    const uint recordOffset = MESH_LIGHT_HEADER_BYTES + light * MESH_LIGHT_RECORD_BYTES;
    const float4 row0 = asfloat(meshLights.Load4(recordOffset));
    const float4 row1 = asfloat(meshLights.Load4(recordOffset + 16u));
    const float4 row2 = asfloat(meshLights.Load4(recordOffset + 32u));
    const uint4 info = meshLights.Load4(recordOffset + 48u);
    const uint instanceIndex = info.x;
    const uint cdfOffset = info.y;
    const uint triangleCount = info.z;
    const uint triangleOffset = info.w;

    StructuredBuffer<RayTracingInstanceData> instances = ResourceDescriptorHeap[instanceDataIndex];
    const RayTracingInstanceData instance = instances[instanceIndex];
    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    uint materialCount;
    uint materialStride;
    materials.GetDimensions(materialCount, materialStride);

    const uint laneCount = WaveGetLaneCount();
    const uint wave = thread / laneCount;
    const uint waveCount = (MESH_LIGHT_CDF_GROUP_SIZE + laneCount - 1u) / laneCount;
    float running = 0.0f;

    for(uint chunk = 0u; chunk < triangleCount; chunk += MESH_LIGHT_CDF_GROUP_SIZE)
    {
        const uint primitive = chunk + thread;
        const float area = primitive < triangleCount ?
            MeshLightTriangleEmittingArea(meshLights, triangleOffset, instance, row0, row1, row2, primitive, materialCount) :
            0.0f;
        const float wavePrefix = WavePrefixSum(area) + area;
        const float waveTotal = WaveActiveSum(area);

        if(WaveIsFirstLane())
        {
            g_waveTotals[wave] = waveTotal;
        }

        GroupMemoryBarrierWithGroupSync();

        float before = 0.0f;
        float chunkTotal = 0.0f;

        for(uint other = 0u; other < waveCount; ++other)
        {
            const float total = g_waveTotals[other];
            before += other < wave ? total : 0.0f;
            chunkTotal += total;
        }

        if(primitive < triangleCount)
        {
            meshLights.Store(cdfOffset + primitive * 4u, asuint(running + before + wavePrefix));
        }

        running += chunkTotal;
        // g_waveTotals is rewritten by the next chunk.
        GroupMemoryBarrierWithGroupSync();
    }

    // The guide table (after the CDF): entry g is the first triangle whose running sum exceeds g / G of the total, so the
    // triangle for uv.x in [g / G, (g + 1) / G) lies between entries g and g + 1; entry G is the last triangle.
    DeviceMemoryBarrierWithGroupSync();

    if(thread <= MESH_LIGHT_GUIDE_ENTRIES && triangleCount != 0u)
    {
        const float total = asfloat(meshLights.Load(cdfOffset + (triangleCount - 1u) * 4u));
        const float target = float(thread) / float(MESH_LIGHT_GUIDE_ENTRIES) * total;
        uint low = 0u;
        uint high = triangleCount - 1u;

        [loop]
        while(low < high && thread < MESH_LIGHT_GUIDE_ENTRIES)
        {
            const uint middle = (low + high) >> 1u;

            if(asfloat(meshLights.Load(cdfOffset + middle * 4u)) > target)
            {
                high = middle;
            }
            else
            {
                low = middle + 1u;
            }
        }

        meshLights.Store(cdfOffset + triangleCount * 4u + thread * 4u,
            thread < MESH_LIGHT_GUIDE_ENTRIES ? low : triangleCount - 1u);
    }
}
