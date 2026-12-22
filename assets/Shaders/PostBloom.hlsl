// Post processing PP1 (build/postfx/Post_Processing_Design.md §5): the energy-conserving bloom chain (Jimenez, SIGGRAPH 2014 "Next
// Generation Post Processing in Call of Duty: Advanced Warfare"), at the output extent after the exposure meter, in linear working
// color before the exposure is applied.
//   CSDownsampleFirst  scene color -> level 0 (half extent): the 13-tap filter with the partial Karis average (each of its five 2x2
//                      boxes weighted by 1 / (1 + exposed luminance)), so single bright pixels cannot flicker the bloom.
//   CSDownsample       level i -> level i + 1: the same 13-tap filter without the Karis weights.
//   CSUpsample         level i = level i * weight_i + tent(level i + 1) (in place for levels 1..n-2; level 0 writes the separate
//                      bloom target, so level 0 itself stays the tight image halation reads). The weights approximate a lens's point
//                      spread (a sharp core and a long faint tail); the tone map divides by their sum, so the bloom keeps the image's
//                      energy and lerp(image, bloom, strength) neither brightens nor darkens the frame.
#include "ColorSpace.hlsli"

struct BloomConstants
{
    uint sourceIndex;
    uint destinationIndex;
    // CSUpsample: the level being written over (its downsampled image), and the weight of the coarser level's image when it has
    // not been accumulated yet (the coarsest level's own weight; 1 otherwise).
    uint baseIndex;
    float baseWeight;
    float2 sourceTexel;
    float2 destinationTexel;
    uint2 destinationSize;
    float coarseWeight;
    // CSDownsampleFirst: the camera exposure's state (AutoExposure.hlsl; word 1 the exposure), so the Karis weights see the luminance
    // the viewer will see; 0xFFFFFFFF: exposure 1.
    uint exposureStateIndex;
};

ConstantBuffer<BloomConstants> bloomConstants : register(b0);
SamplerState linearClamp : register(s0);

// Scene values that are not finite, or beyond FP16, would spread over the whole bloom: they count as black and as 65000.
float3 SafeColor(float3 color)
{
    return all(isfinite(color)) ? min(max(color, 0.0f), 65000.0f) : 0.0f;
}

float3 Fetch(Texture2D<float4> source, float2 uv, float2 offset)
{
    return SafeColor(source.SampleLevel(linearClamp, uv + offset * bloomConstants.sourceTexel, 0.0f).rgb);
}

float KarisWeight(float3 box, float exposure)
{
    return 1.0f / (1.0f + WorkingLuminance(box) * exposure);
}

// The 13 bilinear taps around the destination pixel's centre (offsets in source texels; the destination pixel covers 2 x 2 source
// texels), as five overlapping 2x2 boxes: the centre one (weight 0.5) and four corner ones (0.125 each).
float3 Downsample13(uint2 pixel, bool karis)
{
    Texture2D<float4> source = ResourceDescriptorHeap[bloomConstants.sourceIndex];
    const float2 uv = (float2(pixel) + 0.5f) * bloomConstants.destinationTexel;

    const float3 a = Fetch(source, uv, float2(-2.0f, -2.0f));
    const float3 b = Fetch(source, uv, float2( 0.0f, -2.0f));
    const float3 c = Fetch(source, uv, float2( 2.0f, -2.0f));
    const float3 d = Fetch(source, uv, float2(-1.0f, -1.0f));
    const float3 e = Fetch(source, uv, float2( 1.0f, -1.0f));
    const float3 f = Fetch(source, uv, float2(-2.0f,  0.0f));
    const float3 g = Fetch(source, uv, float2( 0.0f,  0.0f));
    const float3 h = Fetch(source, uv, float2( 2.0f,  0.0f));
    const float3 i = Fetch(source, uv, float2(-1.0f,  1.0f));
    const float3 j = Fetch(source, uv, float2( 1.0f,  1.0f));
    const float3 k = Fetch(source, uv, float2(-2.0f,  2.0f));
    const float3 l = Fetch(source, uv, float2( 0.0f,  2.0f));
    const float3 m = Fetch(source, uv, float2( 2.0f,  2.0f));

    const float3 centre = (d + e + i + j) * 0.25f;
    const float3 topLeft = (a + b + f + g) * 0.25f;
    const float3 topRight = (b + c + g + h) * 0.25f;
    const float3 bottomLeft = (f + g + k + l) * 0.25f;
    const float3 bottomRight = (g + h + l + m) * 0.25f;

    if(!karis)
    {
        return centre * 0.5f + (topLeft + topRight + bottomLeft + bottomRight) * 0.125f;
    }

    float exposure = 1.0f;

    if(bloomConstants.exposureStateIndex != 0xFFFFFFFFu)
    {
        ByteAddressBuffer exposureState = ResourceDescriptorHeap[bloomConstants.exposureStateIndex];
        exposure = asfloat(exposureState.Load(4u));
    }

    const float wc = 0.5f * KarisWeight(centre, exposure);
    const float w0 = 0.125f * KarisWeight(topLeft, exposure);
    const float w1 = 0.125f * KarisWeight(topRight, exposure);
    const float w2 = 0.125f * KarisWeight(bottomLeft, exposure);
    const float w3 = 0.125f * KarisWeight(bottomRight, exposure);
    return (centre * wc + topLeft * w0 + topRight * w1 + bottomLeft * w2 + bottomRight * w3) / (wc + w0 + w1 + w2 + w3);
}

[numthreads(8, 8, 1)]
void CSDownsampleFirst(uint3 id : SV_DispatchThreadID)
{
    if(any(id.xy >= bloomConstants.destinationSize))
    {
        return;
    }

    RWTexture2D<float4> destination = ResourceDescriptorHeap[bloomConstants.destinationIndex];
    destination[id.xy] = float4(Downsample13(id.xy, true), 1.0f);
}

[numthreads(8, 8, 1)]
void CSDownsample(uint3 id : SV_DispatchThreadID)
{
    if(any(id.xy >= bloomConstants.destinationSize))
    {
        return;
    }

    RWTexture2D<float4> destination = ResourceDescriptorHeap[bloomConstants.destinationIndex];
    destination[id.xy] = float4(Downsample13(id.xy, false), 1.0f);
}

// The 3x3 tent over the coarser level (radius one coarse texel), bilinear taps.
float3 Tent(Texture2D<float4> source, float2 uv)
{
    const float2 t = bloomConstants.sourceTexel;
    float3 sum = source.SampleLevel(linearClamp, uv, 0.0f).rgb * 4.0f;
    sum += source.SampleLevel(linearClamp, uv + float2(-t.x, 0.0f), 0.0f).rgb * 2.0f;
    sum += source.SampleLevel(linearClamp, uv + float2( t.x, 0.0f), 0.0f).rgb * 2.0f;
    sum += source.SampleLevel(linearClamp, uv + float2(0.0f, -t.y), 0.0f).rgb * 2.0f;
    sum += source.SampleLevel(linearClamp, uv + float2(0.0f,  t.y), 0.0f).rgb * 2.0f;
    sum += source.SampleLevel(linearClamp, uv + float2(-t.x, -t.y), 0.0f).rgb;
    sum += source.SampleLevel(linearClamp, uv + float2( t.x, -t.y), 0.0f).rgb;
    sum += source.SampleLevel(linearClamp, uv + float2(-t.x,  t.y), 0.0f).rgb;
    sum += source.SampleLevel(linearClamp, uv + float2( t.x,  t.y), 0.0f).rgb;
    return sum * (1.0f / 16.0f);
}

[numthreads(8, 8, 1)]
void CSUpsample(uint3 id : SV_DispatchThreadID)
{
    if(any(id.xy >= bloomConstants.destinationSize))
    {
        return;
    }

    Texture2D<float4> coarse = ResourceDescriptorHeap[bloomConstants.sourceIndex];
    // The level's own image through its unordered-access view (it may be the destination itself: each thread reads, then writes,
    // only its own pixel).
    RWTexture2D<float4> base = ResourceDescriptorHeap[bloomConstants.baseIndex];
    RWTexture2D<float4> destination = ResourceDescriptorHeap[bloomConstants.destinationIndex];
    const float2 uv = (float2(id.xy) + 0.5f) * bloomConstants.destinationTexel;
    const float3 accumulated = base[id.xy].rgb * bloomConstants.baseWeight +
        Tent(coarse, uv) * bloomConstants.coarseWeight;
    destination[id.xy] = float4(accumulated, 1.0f);
}
