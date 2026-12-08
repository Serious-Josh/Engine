// The G-buffer's mesh shader path: Triangle.hlsl's pixel shaders, with clusters (MeshClusters.h) culled one by one.
//
// Two passes, as GeometryCulling's. The first draws the clusters that last frame's depth pyramid does not hide, of the objects
// visible last frame. The second draws the rest of what the pyramid of the first pass's depth does not hide. So a visible
// cluster is drawn exactly once, whatever last frame's pyramid said.
#define TRIANGLE_MESH_SHADERS
#include "Triangle.hlsl"
#include "HiZVisibility.hlsli"

cbuffer ClusterCullConstants : register(b4)
{
    // The matrices each pyramid's depth was rasterized with.
    row_major float4x4 hizViewProjection;
    row_major float4x4 previousHizViewProjection;
    uint hizIndex;
    uint previousHizIndex;
    uint hizLevelCount;
    uint secondPass;
    uint2 hizSize;
    uint previousHizValid;
    uint clusterCullPadding;
    uint4 hizLevels[16];
}

static const uint ClusterRecordBytes = 48u;
static const uint ClustersPerGroup = 32u;

struct ClusterPayload
{
    uint clusters[ClustersPerGroup];
};

groupshared ClusterPayload sharedPayload;

bool HiddenByPyramid(uint pyramidIndex, float4x4 pyramidViewProjection, float4x4 objectToWorld, float3 centre, float radius)
{
    HiZPyramid pyramid;
    pyramid.bufferIndex = pyramidIndex;
    pyramid.levelCount = hizLevelCount;
    pyramid.size = hizSize;
    // A box around the sphere along the object's axes.
    const float4x4 objectToClip = mul(pyramidViewProjection, objectToWorld);
    const float4 clip = mul(objectToClip, float4(centre, 1.0f));
    const float4x4 columns = transpose(objectToClip);
    float4 corners[8];

    [unroll]
    for(uint corner = 0; corner < 8; ++corner)
    {
        corners[corner] = clip + radius * (((corner & 1u) ? 1.0f : -1.0f) * columns[0] +
            ((corner & 2u) ? 1.0f : -1.0f) * columns[1] + ((corner & 4u) ? 1.0f : -1.0f) * columns[2]);
    }

    return !HiZBoxVisible(pyramid, hizLevels, corners);
}

bool OutsideView(float3 centre, float radius)
{
    const float4x4 objectToClip = mul(viewProjection, model);
    const float4 planes[5] = {objectToClip[3] + objectToClip[0], objectToClip[3] - objectToClip[0],
        objectToClip[3] + objectToClip[1], objectToClip[3] - objectToClip[1], objectToClip[2]};

    [unroll]
    for(uint plane = 0; plane < 5; ++plane)
    {
        if(dot(planes[plane], float4(centre, 1.0f)) < -radius * length(planes[plane].xyz))
        {
            return true;
        }
    }

    return false;
}

bool ClusterVisible(uint cluster, bool twoSided)
{
    ByteAddressBuffer clusters = ResourceDescriptorHeap[clusterBufferIndex];
    const float4 sphere = asfloat(clusters.Load4(cluster * ClusterRecordBytes));
    const float4 cone = asfloat(clusters.Load4(cluster * ClusterRecordBytes + 16u));

    if(OutsideView(sphere.xyz, sphere.w))
    {
        return false;
    }

    const bool perspective = any(viewProjection[3].xyz != 0.0f);

    if(!twoSided && perspective)
    {
        // The normal matrix's transpose is the inverse of the model matrix.
        const float3 camera = mul(GetCameraWorldPosition() - float3(model[0][3], model[1][3], model[2][3]), (float3x3)normalMatrix);
        const float3 view = sphere.xyz - camera;

        if(dot(view, cone.xyz) >= cone.w * length(view) + sphere.w)
        {
            return false;
        }
    }

    const bool hiddenLastFrame = previousHizValid != 0u &&
        HiddenByPyramid(previousHizIndex, previousHizViewProjection, previousModel, sphere.xyz, sphere.w);

    if(secondPass == 0u)
    {
        return !hiddenLastFrame;
    }

    const bool drawnInFirstPass = clusterObjectDrawn != 0u && !hiddenLastFrame;
    return !drawnInFirstPass && !HiddenByPyramid(hizIndex, hizViewProjection, model, sphere.xyz, sphere.w);
}

void CullClusters(uint group, uint thread, bool twoSided)
{
    const uint index = group * ClustersPerGroup + thread;
    const bool visible = index < clusterCount && ClusterVisible(firstCluster + index, twoSided);

    if(visible)
    {
        sharedPayload.clusters[WavePrefixCountBits(visible)] = firstCluster + index;
    }

    DispatchMesh(WaveActiveCountBits(visible), 1, 1, sharedPayload);
}

// One wave holds the whole group (Renderer::InitializeGeometryMeshPipelines).
[numthreads(32, 1, 1)]
void ASMain(uint3 group : SV_GroupID, uint thread : SV_GroupThreadID)
{
    CullClusters(group.x, thread, false);
}

[numthreads(32, 1, 1)]
void ASMainTwoSided(uint3 group : SV_GroupID, uint thread : SV_GroupThreadID)
{
    CullClusters(group.x, thread, true);
}

struct ClusterPrimitive
{
    uint primitiveID : SV_PrimitiveID;
};

struct Cluster
{
    uint vertexWord;
    uint triangleWord;
    uint vertexCount;
    uint triangleCount;
    uint firstTriangle;
};

Cluster LoadCluster(uint index)
{
    ByteAddressBuffer clusters = ResourceDescriptorHeap[clusterBufferIndex];
    const uint4 words = clusters.Load4(index * ClusterRecordBytes + 32u);
    Cluster cluster;
    cluster.vertexWord = words.x;
    cluster.triangleWord = words.y;
    cluster.vertexCount = words.z & 0xFFu;
    cluster.triangleCount = words.z >> 8u;
    cluster.firstTriangle = words.w;
    return cluster;
}

VSOutput LoadVertex(Cluster cluster, uint index)
{
    ByteAddressBuffer clusters = ResourceDescriptorHeap[clusterBufferIndex];
    ByteAddressBuffer vertices = ResourceDescriptorHeap[vertexBufferIndex];
    const uint vertexId = clusters.Load((cluster.vertexWord + index) * 4u);
    const uint4 first = vertices.Load4(vertexId * 28u);
    const uint3 second = vertices.Load3(vertexId * 28u + 16u);
    VSInput input;
    input.position = asfloat(first.xyz);
    input.normal = first.w;
    input.uv = asfloat(second.xy);
    input.tangent = second.z;
    return TransformVertex(input, vertexId);
}

uint LoadTriangle(Cluster cluster, uint index)
{
    ByteAddressBuffer clusters = ResourceDescriptorHeap[clusterBufferIndex];
    return clusters.Load((cluster.triangleWord + index) * 4u);
}

[outputtopology("triangle")]
[numthreads(64, 1, 1)]
void MSMain(uint3 group : SV_GroupID, uint thread : SV_GroupThreadID, in payload ClusterPayload input,
    out vertices VSOutput outputVertices[64], out indices uint3 outputIndices[124],
    out primitives ClusterPrimitive outputPrimitives[124])
{
    const Cluster cluster = LoadCluster(input.clusters[group.x]);
    SetMeshOutputCounts(cluster.vertexCount, cluster.triangleCount);

    if(thread < cluster.vertexCount)
    {
        outputVertices[thread] = LoadVertex(cluster, thread);
    }

    for(uint index = thread; index < cluster.triangleCount; index += 64u)
    {
        const uint packed = LoadTriangle(cluster, index);
        outputIndices[index] = uint3(packed & 0xFFu, (packed >> 8u) & 0xFFu, packed >> 16u);
        outputPrimitives[index].primitiveID = cluster.firstTriangle + index;
    }
}
