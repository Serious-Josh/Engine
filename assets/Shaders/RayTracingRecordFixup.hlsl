// ECS phase 9 (9b-4): a residency candidate's instance records are the live membership's records copied on the GPU (only the
// changed ones uploaded). Each record names the slot-material and triangle-slot tables by bindless descriptor, and the
// candidate's tables are new buffers, so this pass gives every copied record the new tables' descriptors. The record is
// RayTracingInstanceData (ShaderData.h, 16 words): triangleSlotBufferIndex is word 8 (UINT_MAX for a single-slot mesh, which
// has no triangle table), slotMaterialBufferIndex word 10.
cbuffer RecordFixupConstants : register(b0)
{
    uint recordsIndex;
    uint recordCount;
    uint triangleSlotsIndex;
    uint slotMaterialsIndex;
};

struct InstanceRecordWords
{
    uint4 words[4];
};

[numthreads(64, 1, 1)]
void main(uint3 thread : SV_DispatchThreadID)
{
    if(thread.x >= recordCount)
    {
        return;
    }

    RWStructuredBuffer<InstanceRecordWords> records = ResourceDescriptorHeap[recordsIndex];
    InstanceRecordWords record = records[thread.x];

    if(record.words[2].x != 0xFFFFFFFFu)
    {
        record.words[2].x = triangleSlotsIndex;
    }

    record.words[2].z = slotMaterialsIndex;
    records[thread.x] = record;
}
