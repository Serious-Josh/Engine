// Foliage wind with Mega Geometry (WindPass.cpp): a wind pose's moved positions in cluster order, for its BLAS built again
// from clusters (CLAS) each frame it moves. One thread per cluster vertex copies the position of the pose vertex it stands
// for (RayClusters::vertices).

cbuffer WindClusterGatherConstants : register(b0)
{
    // Raw SRV of the pose's PackedVertexes (28 bytes, position first).
    uint poseVertices;
    // Raw SRV of the cluster vertices' pose vertex indices.
    uint clusterVertices;
    // Raw UAV of the positions in cluster order (three floats each).
    uint clusterPositions;
    uint clusterVertexCount;
}

[numthreads(64, 1, 1)]
void CSMain(uint3 dispatchThread : SV_DispatchThreadID)
{
    const uint index = dispatchThread.x;

    if(index >= clusterVertexCount)
    {
        return;
    }

    ByteAddressBuffer vertices = ResourceDescriptorHeap[poseVertices];
    ByteAddressBuffer map = ResourceDescriptorHeap[clusterVertices];
    RWByteAddressBuffer positions = ResourceDescriptorHeap[clusterPositions];
    const uint vertex = map.Load(index * 4u);
    positions.Store3(index * 12u, vertices.Load3(vertex * 28u));
}
