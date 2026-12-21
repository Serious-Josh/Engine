#ifndef ENGINE_RAY_TRACING_INSTANCE_DATA
#define ENGINE_RAY_TRACING_INSTANCE_DATA

#include "VertexPacking.hlsli"

// A hit's triangle in its mesh. Only with Mega Geometry on (RayClusters.h): PrimitiveIndex() then counts from the cluster's
// first triangle, which is its geometry index (0 in a BLAS of triangles).
#ifdef RAY_CLUSTERS
#define HIT_TRIANGLE_INDEX() (PrimitiveIndex() + GeometryIndex())
#define COMMITTED_TRIANGLE_INDEX(query) ((query).CommittedPrimitiveIndex() + (query).CommittedGeometryIndex())
#define CANDIDATE_TRIANGLE_INDEX(query) ((query).CandidatePrimitiveIndex() + (query).CandidateGeometryIndex())
#else
#define HIT_TRIANGLE_INDEX() PrimitiveIndex()
#define COMMITTED_TRIANGLE_INDEX(query) (query).CommittedPrimitiveIndex()
#define CANDIDATE_TRIANGLE_INDEX(query) (query).CandidatePrimitiveIndex()
#endif

// TraceRay's geometry multiplier. Every geometry of a BLAS uses the same hit groups, and with clusters the geometry index is the
// cluster's first triangle: any other value reads a hit group far past the shader table, which hangs the GPU.
static const uint HIT_GROUP_GEOMETRY_STRIDE = 0u;

struct RayTracingInstanceData
{
    uint vertexBufferIndex;
    uint indexBufferIndex;
    uint materialIndex;
    uint vertexStride;

    uint normalOffset;
    uint uvOffset;
    uint indexed;
    uint tangentOffset;

    uint triangleSlotBufferIndex;
    uint triangleSlotOffset;
    uint slotMaterialBufferIndex;
    uint slotMaterialOffset;

    // Silhouette parallax occlusion mapping: the mesh's per-triangle silhouette edges (SurfaceDetailSilhouette.hlsli),
    // or 0xFFFFFFFF for none.
    uint silhouetteEdgeBufferIndex;
    // Vertex colours: the instance's RGBA8 colour stream, one dword per vertex, or 0xFFFFFFFF for white.
    uint vertexColorBufferIndex;
    // Close-range displacement: RAY_TRACING_DISPLACED_HEIGHTS when the vertices are a displaced ray tracing mesh's (32
    // bytes: a PackedVertex and the height g its point represents, at byte 28), else 0.
    uint displacement;
    uint padding;
};

#define RAY_TRACING_DISPLACED_HEIGHTS 1u

uint ResolveHitMaterial(RayTracingInstanceData instance, uint primitiveIndex)
{
    uint slot = 0;

    if(instance.triangleSlotBufferIndex != 0xFFFFFFFFu)
    {
        StructuredBuffer<uint> triangleSlots = ResourceDescriptorHeap[
            NonUniformResourceIndex(instance.triangleSlotBufferIndex)];
        slot = triangleSlots[instance.triangleSlotOffset + primitiveIndex];
    }

    StructuredBuffer<uint> slotMaterials = ResourceDescriptorHeap[
        NonUniformResourceIndex(instance.slotMaterialBufferIndex)];
    return slotMaterials[instance.slotMaterialOffset + slot];
}

#endif
