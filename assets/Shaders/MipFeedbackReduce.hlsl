// Memory expansion phase E: the G-buffer's material footprints into the mip feedback (MipFeedback.hlsli). One thread per
// pixel: the footprint Triangle.hlsl wrote to G-buffer target 5 (GBuffer::MipFootprintFormat; GBuffer::MipFootprintNone where
// nothing was drawn) and the material table row the surface target keeps in w. Pixels at or below the residency floor add
// nothing; a wave of one material takes one atomic, and only when it is finer than the stored value.

#include "MipFeedback.hlsli"

cbuffer MipFeedbackReduceConstants : register(b0)
{
    uint surfaceIndex;
    uint footprintIndex;
    uint2 size;
}

[numthreads(8, 8, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    float footprint = 1000.0f;
    uint materialIndex = MIP_FEEDBACK_CAPACITY;

    if(all(id.xy < size))
    {
        Texture2D<float> footprints = ResourceDescriptorHeap[footprintIndex];
        footprint = footprints.Load(int3(id.xy, 0));

        if(footprint < MIP_FEEDBACK_FLOOR_LOG_FOOTPRINT)
        {
            Texture2D<float4> surface = ResourceDescriptorHeap[surfaceIndex];
            // Stored as float(materialIndex) in a 16-bit float channel (exact up to 2048 rows).
            materialIndex = uint(surface.Load(int3(id.xy, 0)).w + 0.5f);
        }
    }

    MipFeedbackRecord(materialIndex, footprint);
}
