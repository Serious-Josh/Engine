// F-08 HDR display output with DLSS Frame Generation. DLSS-G takes no scRGB / FP16 color (it clamps it to [0, 1]); its color
// buffers must be display encoded, HDR10 PQ in R10G10B10A2 recommended. These two full-screen passes move the display image
// (extended sRGB relative to UI white, R16G16B16A16_FLOAT) into that encoding and back, so generated frames keep the highlights.
//   mode 0 (ENCODE): display image -> PQ Rec.2020 (R10G10B10A2_UNORM, alpha 1); colors outside Rec.2020 are clamped to it.
//   mode 1 (DECODE): PQ Rec.2020 -> display image (R16G16B16A16_FLOAT); negative Rec.709 components are kept.
// Same extent in and out, pixel for pixel.
struct FrameGenerationHdrConstants
{
    uint sourceIndex;
    uint mode;
    float uiWhiteNits;   // cd/m^2 of display-image 1.0 (as PresentEncode.hlsl)
};

ConstantBuffer<FrameGenerationHdrConstants> frameGenerationHdrConstants : register(b0);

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

// ToneMap.hlsl's matrices (HLSL fills float3x3 by rows; mul(M, color)).
static const float3x3 Rec709ToRec2020 = float3x3(
    0.6274038959, 0.3292830384, 0.0433130657,
    0.0690972894, 0.9195403951, 0.0113623156,
    0.0163914389, 0.0880133079, 0.8955952532
);

static const float3x3 Rec2020ToRec709 = float3x3(
     1.6604910021, -0.5876411388, -0.0728498633,
    -0.1245504745,  1.1328998971, -0.0083494226,
    -0.0181507634, -0.1005788980,  1.1187296614
);

// ToneMap.hlsl ExtendedSRGBEncode and PresentEncode.hlsl ExtendedSRGBDecode.
float3 ExtendedSRGBEncode(float3 value)
{
    const float3 magnitude = abs(value);
    const float3 low = magnitude * 12.92;
    const float3 high = 1.055 * pow(magnitude, 1.0 / 2.4) - 0.055;
    return sign(value) * lerp(high, low, step(magnitude, 0.0031308));
}

float3 ExtendedSRGBDecode(float3 encoded)
{
    const float3 magnitude = abs(encoded);
    const float3 low = magnitude / 12.92;
    const float3 high = pow((magnitude + 0.055) / 1.055, 2.4);
    return sign(encoded) * lerp(high, low, step(magnitude, 0.04045));
}

// SMPTE ST 2084 on luminance / 10000 cd/m^2.
static const float PqM1 = 2610.0 / 16384.0;
static const float PqM2 = 2523.0 / 4096.0 * 128.0;
static const float PqC1 = 3424.0 / 4096.0;
static const float PqC2 = 2413.0 / 4096.0 * 32.0;
static const float PqC3 = 2392.0 / 4096.0 * 32.0;

float3 PqInverseEotf(float3 normalized)
{
    const float3 y = pow(saturate(normalized), PqM1);
    return pow((PqC1 + PqC2 * y) / (1.0 + PqC3 * y), PqM2);
}

float3 PqEotf(float3 encoded)
{
    const float3 e = pow(saturate(encoded), 1.0 / PqM2);
    return pow(max(e - PqC1, 0.0) / (PqC2 - PqC3 * e), 1.0 / PqM1);
}

float4 PSMain(VSOutput input) : SV_TARGET
{
    Texture2D<float4> source = ResourceDescriptorHeap[frameGenerationHdrConstants.sourceIndex];
    const float3 color = source.Load(int3(uint2(input.position.xy), 0)).rgb;
    const float uiWhite = frameGenerationHdrConstants.uiWhiteNits;

    if(frameGenerationHdrConstants.mode == 0u)
    {
        const float3 nits709 = ExtendedSRGBDecode(color) * uiWhite;
        const float3 nits2020 = max(mul(Rec709ToRec2020, nits709), 0.0);
        const float3 encoded = PqInverseEotf(nits2020 / 10000.0);
        return float4(all(isfinite(encoded)) ? encoded : float3(0.0, 0.0, 0.0), 1.0);
    }

    const float3 nits2020 = PqEotf(color) * 10000.0;
    const float3 nits709 = mul(Rec2020ToRec709, nits2020);
    return float4(ExtendedSRGBEncode(nits709 / uiWhite), 1.0);
}
