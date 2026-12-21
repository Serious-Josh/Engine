#ifndef ENGINE_MIP_FEEDBACK
#define ENGINE_MIP_FEEDBACK

// Memory expansion phase E (decision MS6): texture mip streaming feedback. Every material read site that knows its material
// reports the finest texture footprint it samples the material at, as logFootprint: log2 of the footprint's width in the
// material's (transformed) UV, the convention of the ray cones (RayCone.hlsli) and the layer maps. All textures of a material
// share that UV, so one value per material serves every texture: the CPU (FileSceneMipStreaming.cpp) turns it into a mip per
// texture, logFootprint + log2 of the texture's smaller side.
//
// The values go into one uint per material table row with InterlockedMin (finest wins), in a buffer at a reserved descriptor
// (Renderer::MipFeedbackDescriptor, the bindless heap's last index), so no pass carries a new constant. Cleared to
// MIP_FEEDBACK_UNSEEN each frame; read back once per frame. Compiled out with MIP_STREAMING_OFF (ENGINE_MIP_STREAMING=0).
// Ray hits and forward transparency record directly. The G-buffer writes its footprints to a render target instead
// (GBuffer::GetMipFootprint; a UAV write in its pixel shaders would turn off early depth testing), which MipFeedbackReduce.hlsl
// reduces per material after the pass.
//
// Reads at or below the residency floor never write: a footprint of at least 1/128 of the UV range reads a level at most 128
// texels wide, which with the CPU's margin of one kept level (ENGINE_MIP_STREAMING_MARGIN, default 1) is the 256-texel level,
// and those levels are always resident (MIP_FEEDBACK_FLOOR_LOG_FOOTPRINT).

#define MIP_FEEDBACK_DESCRIPTOR 65535u
#define MIP_FEEDBACK_CAPACITY 4096u
// Decal phase P2: decal material rows (1,024) follow the material rows in the same buffer (MipFeedbackRecordDecal).
#define MIP_FEEDBACK_DECAL_BASE 4096u
#define MIP_FEEDBACK_DECAL_ROWS 1024u
#define MIP_FEEDBACK_UNSEEN 0xFFFFFFFFu

// Fixed point: (logFootprint + 64) * 64, so 1/64 of a level.
static const float MIP_FEEDBACK_OFFSET = 64.0f;
static const float MIP_FEEDBACK_SCALE = 64.0f;
// log2(1 / 128): the floor's footprint (one level finer than the floor is kept as margin).
static const float MIP_FEEDBACK_FLOOR_LOG_FOOTPRINT = -7.0f;

uint MipFeedbackEncode(float logFootprint)
{
    return uint(clamp((logFootprint + MIP_FEEDBACK_OFFSET) * MIP_FEEDBACK_SCALE, 0.0f, 16777215.0f));
}

// The material's finest footprint this frame. Wave-uniform materials (most waves) take one atomic per wave, and only when the
// stored value is coarser: every wave of a material would otherwise hit the same address, and those atomics serialize in L2
// (the G-buffer reduction, MipFeedbackReduce.hlsl, covers every pixel). The check reads through L2 (globallycoherent), never a stale L1
// line, so a skipped atomic always had a finer or equal value already stored this frame.
// slot: a feedback element (a material row, or MIP_FEEDBACK_DECAL_BASE + a decal material row); valid: the slot is in range.
void MipFeedbackRecordSlot(uint materialIndex, bool valid, float logFootprint)
{
#if !defined(MIP_STREAMING_OFF)
    const bool candidate = valid && isfinite(logFootprint) && logFootprint < MIP_FEEDBACK_FLOOR_LOG_FOOTPRINT;

    if(WaveActiveAnyTrue(candidate))
    {
        globallycoherent RWStructuredBuffer<uint> feedback = ResourceDescriptorHeap[MIP_FEEDBACK_DESCRIPTOR];
        const uint code = candidate ? MipFeedbackEncode(logFootprint) : MIP_FEEDBACK_UNSEEN;
        const uint firstMaterial = WaveActiveMin(candidate ? materialIndex : MIP_FEEDBACK_UNSEEN);
        // Lanes without a candidate join with the lowest candidate material (they add nothing to the minimum).
        const uint laneMaterial = candidate ? materialIndex : firstMaterial;

        if(WaveActiveAllTrue(laneMaterial == firstMaterial))
        {
            const uint finest = WaveActiveMin(code);

            if(WaveIsFirstLane() && finest < feedback[firstMaterial])
            {
                InterlockedMin(feedback[firstMaterial], finest);
            }
        }
        else if(candidate && code < feedback[materialIndex])
        {
            InterlockedMin(feedback[materialIndex], code);
        }
    }
#endif
}

void MipFeedbackRecord(uint materialIndex, float logFootprint)
{
    MipFeedbackRecordSlot(materialIndex, materialIndex < MIP_FEEDBACK_CAPACITY, logFootprint);
}

// Decal phase P2: a decal material's finest footprint (in the decal's box UV), for its textures' mip streaming.
void MipFeedbackRecordDecal(uint decalMaterialRow, float logFootprint)
{
    MipFeedbackRecordSlot(MIP_FEEDBACK_DECAL_BASE + decalMaterialRow, decalMaterialRow < MIP_FEEDBACK_DECAL_ROWS, logFootprint);
}

// A ray hit's footprint (ray hit shaders and path walks): lanes are divergent there and few hits read finer than the floor, so
// no wave reduction, only a per-lane check before the atomic.
void MipFeedbackRecordHit(uint materialIndex, float logFootprint)
{
#if !defined(MIP_STREAMING_OFF)
    if(materialIndex < MIP_FEEDBACK_CAPACITY && isfinite(logFootprint) && logFootprint < MIP_FEEDBACK_FLOOR_LOG_FOOTPRINT)
    {
        globallycoherent RWStructuredBuffer<uint> feedback = ResourceDescriptorHeap[MIP_FEEDBACK_DESCRIPTOR];
        const uint code = MipFeedbackEncode(logFootprint);

        if(code < feedback[materialIndex])
        {
            InterlockedMin(feedback[materialIndex], code);
        }
    }
#endif
}

// A raster read's footprint from its UV screen derivatives (already in the material's transformed UV) and the frame's texture
// mip bias, as 16x anisotropic filtering picks the level: log2 of max(minor axis, major axis / 16).
float MipFeedbackRasterLogFootprint(float2 uvDx, float2 uvDy, float mipBias)
{
    const float lengthX = dot(uvDx, uvDx);
    const float lengthY = dot(uvDy, uvDy);
    const float minor = min(lengthX, lengthY);
    const float major = max(lengthX, lengthY);
    // Squared lengths: 0.5 * log2, and /16 is /256 squared.
    return 0.5f * log2(max(max(minor, major * (1.0f / 256.0f)), 1.0e-30f)) + mipBias;
}

#endif
