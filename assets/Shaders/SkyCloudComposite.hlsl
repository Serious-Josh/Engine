// Physical sky S5 (Physical_Sky_Design_Proposal.md §14.3): the camera clouds over the frame. A full-screen triangle into the HDR scene
// colour at output resolution, after the aerial perspective and before haze, mist and tone mapping, in every lighting mode. Each pixel
// reads the quarter-resolution cloud image (SkyAtmosphere.hlsl's CSCloudReproject: in-scattered light through the air in front, and
// the clouds' transmittance of the background) and its cloud depth. Geometry nearer than the clouds is untouched; the sky and farther
// geometry become scene * T + light. The camera background itself is the cloud-free sky-view map, so the clouds are applied once.
// Sun behind clouds (2026-11-25): the blend multiplies the scene by T itself (ONE, SRC_ALPHA: Pipeline's transmittanceBlend), not by
// 1 - (1 - T), so a small T (a disk behind a thick cloud: 60,000 x T against a cloud near 1) keeps its value instead of rounding
// to 1 - alpha in the blender, and thin clouds need no light / (1 - T) division.

#include "SceneDepth.hlsli"
#include "Common.hlsli"

cbuffer CloudCompositeConstants : register(b0)
{
    row_major float4x4 inverseViewProjection;

    float3 cameraPosition;
    uint depthIndex;

    uint cloudIndex;
    uint cloudDepthIndex;
    // Clouds pass 2: where a pixel of the (jittered) render camera lies in the unjittered cloud image, relative to its own uv.
    float2 cloudUvOffset;
}

SamplerState linearClamp : register(s0);

struct CompositeVertex
{
    float4 position : SV_POSITION;
    float2 uv : TEXCOORD0;
};

CompositeVertex VSComposite(uint vertex : SV_VertexID)
{
    CompositeVertex output;
    output.uv = float2((vertex << 1) & 2, vertex & 2);
    output.position = float4(output.uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    return output;
}

// K3: geometry pixels take the four cloud texels around them one by one: each adds its clouds in front of the geometry, faded in over
// the last few percent of the distance (a soft intersection where a cloud meets terrain, a tower or the window frame instead of a
// half-resolution stair step), and none from behind it (the depth-aware upsample: a skyline no longer smears the clouds over itself).
float4 PSComposite(CompositeVertex input) : SV_Target0
{
    Texture2D<float> depthTexture = ResourceDescriptorHeap[depthIndex];
    Texture2D<float4> clouds = ResourceDescriptorHeap[cloudIndex];
    Texture2D<float> cloudDepth = ResourceDescriptorHeap[cloudDepthIndex];
    const float depth = depthTexture.Load(int3(int2(input.position.xy), 0));

    // Clouds pass 2: the cloud image is traced without the camera's jitter. Read where the jittered pixel's own direction lies in it,
    // or Ray Reconstruction gets the clouds without the jitter it expects: they stepped once per jitter cycle (32 frames).
    // (Josh 15:00Z: the offset is 0 by default now, SkyAtmosphere.cpp: applied, RR bounced a whole-screen deck after camera moves.)
    const float2 cloudUv = input.uv + cloudUvOffset;

    if(!SceneDepthIsSurface(depth))
    {
        // Clouds pass 2: Catmull-Rom (five bilinear taps) instead of bilinear: the cloud image is coarser than the render
        // resolution, and bilinear's blur stacked on the reconstruction's left every deck soft. Clamped to the four nearest texels'
        // range (no ringing at bright rims).
        uint cloudWidth;
        uint cloudHeight;
        clouds.GetDimensions(cloudWidth, cloudHeight);
        const float2 size = float2(float(cloudWidth), float(cloudHeight));
        const float2 position = cloudUv * size;
        const float2 centre = floor(position - 0.5f) + 0.5f;
        const float2 f = position - centre;
        const float2 w0 = f * (-0.5f + f * (1.0f - 0.5f * f));
        const float2 w1 = 1.0f + f * f * (-2.5f + 1.5f * f);
        const float2 w2 = f * (0.5f + f * (2.0f - 1.5f * f));
        const float2 w3 = f * f * (-0.5f + 0.5f * f);
        const float2 w12 = w1 + w2;
        const float2 t0 = (centre - 1.0f) / size;
        const float2 t3 = (centre + 2.0f) / size;
        const float2 t12 = (centre + w2 / w12) / size;
        float4 value = clouds.SampleLevel(linearClamp, float2(t12.x, t0.y), 0.0f) * (w12.x * w0.y) +
            clouds.SampleLevel(linearClamp, float2(t0.x, t12.y), 0.0f) * (w0.x * w12.y) +
            clouds.SampleLevel(linearClamp, t12, 0.0f) * (w12.x * w12.y) +
            clouds.SampleLevel(linearClamp, float2(t3.x, t12.y), 0.0f) * (w3.x * w12.y) +
            clouds.SampleLevel(linearClamp, float2(t12.x, t3.y), 0.0f) * (w12.x * w3.y);
        value /= w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
        const int2 base = clamp(int2(centre - 0.5f), int2(0, 0), int2(int(cloudWidth) - 2, int(cloudHeight) - 2));
        const float4 a = clouds.Load(int3(base, 0));
        const float4 b = clouds.Load(int3(base + int2(1, 0), 0));
        const float4 c = clouds.Load(int3(base + int2(0, 1), 0));
        const float4 d = clouds.Load(int3(base + int2(1, 1), 0));
        value = clamp(value, min(min(a, b), min(c, d)), max(max(a, b), max(c, d)));
        return float4(value.rgb, saturate(value.a));
    }

    // Geometry: only clouds in front of it (km).
    const float4 world = mul(inverseViewProjection, float4(input.uv.x * 2.0f - 1.0f, 1.0f - input.uv.y * 2.0f, depth, 1.0f));
    const float distance = length(world.xyz / world.w - cameraPosition) / 1000.0f;
    uint width;
    uint height;
    clouds.GetDimensions(width, height);
    const float2 texel = cloudUv * float2(float(width), float(height)) - 0.5f;
    const int2 base = int2(floor(texel));
    const float2 weight = texel - float2(base);
    const int2 last = int2(int(width) - 1, int(height) - 1);
    float4 result = float4(0.0f, 0.0f, 0.0f, 0.0f);

    [unroll]
    for(uint corner = 0u; corner < 4u; ++corner)
    {
        const int2 offset = int2(corner & 1u, corner >> 1u);
        const int2 at = clamp(base + offset, int2(0, 0), last);
        const float bilinear = (offset.x != 0 ? weight.x : 1.0f - weight.x) * (offset.y != 0 ? weight.y : 1.0f - weight.y);
        const float4 value = clouds.Load(int3(at, 0));
        const float front = cloudDepth.Load(int3(at, 0));
        const float inFront = saturate((distance - front) / (0.05f * distance + 0.02f));
        result += bilinear * float4(value.rgb * inFront, lerp(1.0f, saturate(value.a), inFront));
    }

    return result;
}
