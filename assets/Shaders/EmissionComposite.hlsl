// Forward transparency F0 (decision N2): the emissive pass's target (Triangle.hlsl PSEmission) added into the lit HDR scene
// color, before exposure metering, fog and DLSS, on Legacy and Path Tracing (raster primary) frames. A full-screen
// triangle at render resolution with Pipeline's transmittanceBlend: scene x alpha + color.
//
// Area lights (AL2): the visible Area Light panels too (AreaLightCameraPanel). A pixel a panel covers in front of its surface
// takes the panel's radiance with alpha 0, so the surface behind it is hidden; other pixels keep alpha 1.

#include "SceneLights.hlsli"

cbuffer EmissionCompositeConstants : register(b0)
{
    // 0xFFFFFFFF: no emissive target this frame (only panels).
    uint emissionIndex;
    uint depthIndex;
    // AREA_LIGHT_NO_BUFFER: no panels.
    uint areaLightBufferIndex;
    uint compositePadding;
    // The jittered viewProjection's inverse and the camera position, for the panels.
    row_major float4x4 inverseViewProjection;
    float3 cameraPosition;
}

float4 VSComposite(uint vertex : SV_VertexID) : SV_POSITION
{
    const float2 uv = float2((vertex << 1) & 2, vertex & 2);
    return float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
}

float4 PSComposite(float4 position : SV_POSITION) : SV_Target0
{
    const int2 pixel = int2(position.xy);
    float3 color = float3(0.0f, 0.0f, 0.0f);

    if(emissionIndex != 0xFFFFFFFFu)
    {
        Texture2D<float3> emission = ResourceDescriptorHeap[emissionIndex];
        color = emission.Load(int3(pixel, 0));
    }

    if(areaLightBufferIndex != AREA_LIGHT_NO_BUFFER)
    {
        Texture2D<float> depth = ResourceDescriptorHeap[depthIndex];
        uint width;
        uint height;
        depth.GetDimensions(width, height);
        const float2 ndc = float2((position.x / float(width)) * 2.0f - 1.0f, 1.0f - (position.y / float(height)) * 2.0f);
        float3 panel;

        if(AreaLightCameraPanel(areaLightBufferIndex, inverseViewProjection, cameraPosition, ndc, depth.Load(int3(pixel, 0)),
            panel))
        {
            return float4(panel, 0.0f);
        }
    }

    return float4(color, 1.0f);
}
