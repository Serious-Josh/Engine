// Forward transparency F0 (decision N2): the emissive pass's target (Triangle.hlsl PSEmission) added into the lit HDR scene
// colour, before exposure metering, fog and DLSS, on Legacy and Path Tracing (raster primary) frames. A full-screen
// triangle at render resolution with Pipeline's transmittanceBlend: scene x 1 + emission.

cbuffer EmissionCompositeConstants : register(b0)
{
    uint emissionIndex;
}

float4 VSComposite(uint vertex : SV_VertexID) : SV_POSITION
{
    const float2 uv = float2((vertex << 1) & 2, vertex & 2);
    return float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
}

float4 PSComposite(float4 position : SV_POSITION) : SV_Target0
{
    Texture2D<float3> emission = ResourceDescriptorHeap[emissionIndex];
    return float4(emission.Load(int3(int2(position.xy), 0)), 1.0f);
}
