// Close-range displacement (Close_Range_Displacement_Design.md §5.4, §5.7): the min/max height pyramid of a height texture.
//
// Level m of the pyramid holds, per texel, the lowest (x) and highest (y) height of a block of 4 << m by 4 << m texels of
// the height texture. Block (i, j) of level m covers texels [i << (m + 2), (i + 1) << (m + 2)) on each axis, cut off at the
// texture's edge (the evaluation splits wrapped boxes into intervals inside the texture). Its level 0 has the size
// ceil(width / 4) by ceil(height / 4) rounded up to powers of two, so that the levels form an ordinary mip chain; padding
// texels hold the empty block (lowest 1, highest 0) and never win a reduction.
//
// It is built from the height texture as the GPU decodes it (BC4 included), never compressed, and stored as UNORM8 or
// UNORM16 with the lowest rounded down and the highest rounded up, so every stored block bounds the decoded heights.

cbuffer HeightPyramidConstants : register(b0)
{
    // Level 0: the height texture (SRV, first channel). Higher levels: the level below (SRV).
    uint sourceIndex;
    // The level being written (UAV).
    uint targetIndex;
    // The texels of the level being written.
    uint targetWidth;
    uint targetHeight;
    // Level 0: the height texture's size. Higher levels: the size of the level below.
    uint sourceWidth;
    uint sourceHeight;
    // 255 or 65535: the steps of the pyramid's UNORM format.
    float quantizationSteps;
    uint padding0;
}

static const uint HeightPyramidGroupSize = 8;

// The empty block.
static const float2 HeightPyramidEmpty = float2(1.0f, 0.0f);

float2 Quantize(float2 lowestHighest)
{
    // Rounded outwards by a whole step first so that the UAV store's round-to-nearest lands on the step we chose.
    const float lowest = floor(saturate(lowestHighest.x) * quantizationSteps) / quantizationSteps;
    const float highest = ceil(saturate(lowestHighest.y) * quantizationSteps) / quantizationSteps;
    return float2(lowest, highest);
}

[numthreads(HeightPyramidGroupSize, HeightPyramidGroupSize, 1)]
void BuildFirstLevel(uint3 thread : SV_DispatchThreadID)
{
    if(thread.x >= targetWidth || thread.y >= targetHeight)
    {
        return;
    }

    Texture2D<float> heights = ResourceDescriptorHeap[sourceIndex];
    RWTexture2D<float2> target = ResourceDescriptorHeap[targetIndex];
    const uint2 first = thread.xy * 4u;
    float2 block = HeightPyramidEmpty;

    [unroll]
    for(uint y = 0u; y < 4u; ++y)
    {
        [unroll]
        for(uint x = 0u; x < 4u; ++x)
        {
            const uint2 texel = first + uint2(x, y);

            if(texel.x < sourceWidth && texel.y < sourceHeight)
            {
                const float height = heights.Load(int3(texel, 0));
                block = float2(min(block.x, height), max(block.y, height));
            }
        }
    }

    target[thread.xy] = block.x <= block.y ? Quantize(block) : HeightPyramidEmpty;
}

[numthreads(HeightPyramidGroupSize, HeightPyramidGroupSize, 1)]
void BuildNextLevel(uint3 thread : SV_DispatchThreadID)
{
    if(thread.x >= targetWidth || thread.y >= targetHeight)
    {
        return;
    }

    Texture2D<float2> below = ResourceDescriptorHeap[sourceIndex];
    RWTexture2D<float2> target = ResourceDescriptorHeap[targetIndex];
    const uint2 first = thread.xy * 2u;
    float2 block = HeightPyramidEmpty;

    // Already quantized: min and max keep the steps.
    [unroll]
    for(uint y = 0u; y < 2u; ++y)
    {
        [unroll]
        for(uint x = 0u; x < 2u; ++x)
        {
            const uint2 texel = first + uint2(x, y);

            if(texel.x < sourceWidth && texel.y < sourceHeight)
            {
                const float2 child = below.Load(int3(texel, 0));
                block = float2(min(block.x, child.x), max(block.y, child.y));
            }
        }
    }

    target[thread.xy] = block;
}
