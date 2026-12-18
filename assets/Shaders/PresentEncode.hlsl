// F-08 HDR display output: the last pass of a frame, from the display image (extended sRGB relative to UI white: the tone mapped
// scene, Editor overlays and UI) into the swap chain's back buffer.
//   mode 0 (SDR): passthrough, clamped to [0, 1] (R8G8B8A8_UNORM back buffer).
//   mode 1 (HDR): scRGB (R16G16B16A16_FLOAT, linear Rec.709, 1.0 = 80 cd/m^2): sign-preserving sRGB decode, times UI white / 80.
struct PresentEncodeConstants
{
    uint sourceIndex;
    uint mode;
    float scRgbScale;   // UI white (cd/m^2) / 80
    uint targetWidth;
    uint targetHeight;
};

ConstantBuffer<PresentEncodeConstants> presentEncodeConstants : register(b0);

struct VSOutput
{
    float4 position : SV_POSITION;
};

VSOutput VSMain(uint vertexID : SV_VertexID)
{
    VSOutput output;
    const float2 position = vertexID == 0 ? float2(-1.0, -1.0) : (vertexID == 1 ? float2(-1.0, 3.0) : float2(3.0, -1.0));
    output.position = float4(position, 0.0, 1.0);
    return output;
}

// The inverse of ToneMap.hlsl's ExtendedSRGBEncode.
float3 ExtendedSRGBDecode(float3 encoded)
{
    const float3 magnitude = abs(encoded);
    const float3 low = magnitude / 12.92;
    const float3 high = pow((magnitude + 0.055) / 1.055, 2.4);
    return sign(encoded) * lerp(high, low, step(magnitude, 0.04045));
}

float4 PSMain(VSOutput input) : SV_TARGET
{
    Texture2D<float4> source = ResourceDescriptorHeap[presentEncodeConstants.sourceIndex];
    uint sourceWidth, sourceHeight;
    source.GetDimensions(sourceWidth, sourceHeight);

    // The same extent copies pixel for pixel; another extent (a packaged game whose scene image lags a resize) is point sampled.
    const uint2 pixel = uint2(input.position.xy);
    const uint2 sourcePixel = min(pixel * uint2(sourceWidth, sourceHeight) /
        max(uint2(presentEncodeConstants.targetWidth, presentEncodeConstants.targetHeight), 1u),
        uint2(sourceWidth, sourceHeight) - 1u);
    const float3 color = source.Load(int3(sourcePixel, 0)).rgb;

    if(presentEncodeConstants.mode == 0u)
    {
        return float4(saturate(color), 1.0f);
    }

    // A NaN never reaches the display (scRGB keeps it, unlike UNORM).
    const float3 scRgb = ExtendedSRGBDecode(color) * presentEncodeConstants.scRgbScale;
    return float4(all(isfinite(scRgb)) ? scRgb : float3(0.0f, 0.0f, 0.0f), 1.0f);
}
