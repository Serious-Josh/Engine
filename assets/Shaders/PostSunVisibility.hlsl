// Post processing PP1 (build/postfx/Post_Processing_Design.md §5): how much of the sun's disc the camera sees, for the sun glare and
// ghosts. 64 taps over the disc (a Vogel spiral at the disc's projected radius) test the depth: a tap is visible where the depth is
// the sky. The physical sky's cloud shadow at the camera dims it as clouds pass in front of the sun. One group of 64 threads writes
// one float (a 1 x 1 R32_FLOAT target) that the tone map reads.
#include "SceneDepth.hlsli"
#include "SkyFrame.hlsli"

struct SunVisibilityConstants
{
    uint depthIndex;
    uint outputIndex;
    uint skyFrameInfoIndex;
    uint padding0;
    // The sun's centre in depth-texture UV, and its disc's radius in UV (x and y: the texture's aspect).
    float2 sunUv;
    float2 discRadiusUv;
    float3 cameraPosition;
    uint padding1;
};

ConstantBuffer<SunVisibilityConstants> sunConstants : register(b0);

groupshared float g_visible[64];
groupshared float g_counted[64];

[numthreads(64, 1, 1)]
void CSMain(uint3 thread : SV_GroupThreadID)
{
    Texture2D<float> depth = ResourceDescriptorHeap[sunConstants.depthIndex];
    uint width, height;
    depth.GetDimensions(width, height);

    // Vogel spiral: even coverage of the disc with 64 taps.
    const float index = float(thread.x) + 0.5f;
    const float radius = sqrt(index / 64.0f);
    const float angle = index * 2.39996323f;
    const float2 uv = sunConstants.sunUv + float2(cos(angle), sin(angle)) * radius * sunConstants.discRadiusUv;
    float visible = 0.0f;
    float counted = 0.0f;

    // Taps outside the image are unknown and left out of the average (the sun at the frame's edge keeps its visible part's ratio).
    if(all(uv >= 0.0f) && all(uv < 1.0f))
    {
        const float value = depth.Load(int3(int2(uv * float2(width, height)), 0));
        counted = 1.0f;
        visible = SceneDepthIsSurface(value) ? 0.0f : 1.0f;
    }

    g_visible[thread.x] = visible;
    g_counted[thread.x] = counted;
    GroupMemoryBarrierWithGroupSync();

    for(uint stride = 32u; stride > 0u; stride >>= 1u)
    {
        if(thread.x < stride)
        {
            g_visible[thread.x] += g_visible[thread.x + stride];
            g_counted[thread.x] += g_counted[thread.x + stride];
        }

        GroupMemoryBarrierWithGroupSync();
    }

    if(thread.x == 0u)
    {
        float visibility = g_counted[0] > 0.0f ? g_visible[0] / g_counted[0] : 0.0f;

        if(sunConstants.skyFrameInfoIndex != 0xFFFFFFFFu)
        {
            visibility *= SkyFrameCloudShadow(sunConstants.skyFrameInfoIndex, sunConstants.cameraPosition);
        }

        RWTexture2D<float> output = ResourceDescriptorHeap[sunConstants.outputIndex];
        output[uint2(0u, 0u)] = visibility;
    }
}
