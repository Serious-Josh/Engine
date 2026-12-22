#include "SceneDepth.hlsli"
#include "ColorSpace.hlsli"
#include "NRD/NRD.hlsli"

struct ToneMapConstants
{
    uint sceneColorIndex;
    // Raw camera exposure state (AutoExposure.hlsl): word 1 is the multiplier 2^(EV_ref - EV_eff) from GPU values to
    // tone-mapper input, the same value DLSS receives as its exposure texture. 0xFFFFFFFF (ToneMapPass::NoCameraExposure)
    // reads no state and keeps the reference exposure (multiplier 1): the Editor's material and mesh previews.
    uint exposureStateIndex;
    uint debugTextureIndex;
    uint debugView;
    float nrdDenoisingRange;

    uint selectionMaskIndex;
    uint outlineThickness;
    uint debugDepthIndex;
    float3 outlineColor;
    uint toneMapOperator; // ToneMapOperator: 0 Existing (AgX), 1 GT7.

    // The G-buffer's surface, material and identity targets (set for the triangle density view, 37; it reads the identity).
    uint psrSurfaceIndex;
    uint psrMaterialIndex;
    uint psrIdentityIndex;

    // F-08 HDR display output (ToneMapPass::SetDisplayOutput). 0: SDR, the image as before. 1: HDR, GT7 in its HDR mode whatever
    // toneMapOperator says, written as extended sRGB relative to UI white (above 1 for highlights, below 0 outside Rec.709).
    uint hdrOutput;
    float hdrPeak;          // the display's peak, frame-buffer units (1 = 100 cd/m^2)
    float hdrInputScale;    // paper white / 100: mid-grey sits where it does in SDR relative to paper white
    float hdrOutputScale;   // 100 / UI white (cd/m^2): frame-buffer units to UI-white-relative

    // Working color space CS11: soft gamut compression into the display's gamut (rows of Rec.2020 -> display RGB).
    uint hdrGamutCompression;
    float3 hdrTargetRow0;
    float hdrPad0;
    float3 hdrTargetRow1;
    float hdrPad1;
    float3 hdrTargetRow2;
};

ConstantBuffer<ToneMapConstants> toneMapConstants : register(b0);
#if TONEMAP_POST
#include "PostToneMap.hlsli"
#endif

// HLSL fills float3x3 by rows and the shader applies mul(M, color), so each literal row below is one output channel.
// Every row sums to 1 (neutral colors stay neutral). Published AgX sources list these coefficients column-major;
// they are transposed here (FOUNDATION.2).
static const float3x3 AgXInsetMatrix = float3x3(
    0.856627153315983, 0.095121240538159, 0.048251606145858,
    0.137318972929847, 0.761241990602591, 0.101439036467562,
    0.111898212999950, 0.076799418603190, 0.811302368396859
);

static const float3x3 AgXOutsetMatrix = float3x3(
     1.127100581814437, -0.110606643096603, -0.016493938717835,
    -0.141329763498438,  1.157823702216272, -0.016493938717835,
    -0.141329763498438, -0.110606643096603,  1.251936406595041
);

// Triangles seen per pixel, over the 8 x 8 render pixels around it: black for no surface, then blue, green, yellow and red as
// it doubles from 1/16 up to 1/2, and white at 1 (every pixel its own triangle).
float3 TriangleDensityColor(uint2 pixel)
{
    static const uint TileSize = 8;
    Texture2D<uint2> identityTexture = ResourceDescriptorHeap[toneMapConstants.psrIdentityIndex];
    Texture2D<float4> outputTexture = ResourceDescriptorHeap[toneMapConstants.sceneColorIndex];
    uint2 renderSize, outputSize;
    identityTexture.GetDimensions(renderSize.x, renderSize.y);
    outputTexture.GetDimensions(outputSize.x, outputSize.y);
    const uint2 tile = min(pixel * renderSize / max(outputSize, 1u), renderSize - 1u) / TileSize * TileSize;

    uint2 identities[TileSize * TileSize];
    uint surfacePixels = 0;
    uint triangles = 0;

    for(uint index = 0; index < TileSize * TileSize; ++index)
    {
        const uint2 source = tile + uint2(index % TileSize, index / TileSize);

        if(any(source >= renderSize))
        {
            continue;
        }

        uint2 identity = identityTexture.Load(int3(source, 0));

        // No instance: the sky, or a surface without a ray tracing instance.
        if(identity.x == 0u || identity.x == 0xFFFFFFFFu)
        {
            continue;
        }

        identity.x &= 0x7FFFFFFFu;
        bool seen = false;

        for(uint other = 0; other < surfacePixels && !seen; ++other)
        {
            seen = all(identities[other] == identity);
        }

        triangles += seen ? 0u : 1u;
        identities[surfacePixels] = identity;
        ++surfacePixels;
    }

    if(surfacePixels == 0u)
    {
        return 0.0f;
    }

    static const float3 Colors[5] = {float3(0.0f, 0.1f, 0.6f), float3(0.0f, 0.7f, 0.1f), float3(1.0f, 0.9f, 0.0f),
        float3(1.0f, 0.1f, 0.0f), float3(1.0f, 1.0f, 1.0f)};
    const float position = clamp(log2(float(triangles) / float(surfacePixels)) + 4.0f, 0.0f, 4.0f);
    const uint lower = min(uint(position), 3u);
    return lerp(Colors[lower], Colors[lower + 1u], position - float(lower));
}

float3 AgXContrastApprox(float3 x)
{
    float3 x2 = x * x;
    float3 x4 = x2 * x2;
    float3 x6 = x4 * x2;

    return -17.86 * x6 * x
         + 78.01 * x6
         - 126.7 * x4 * x
         + 92.06 * x4
         - 28.72 * x2 * x
         + 4.361 * x2
         - 0.1718 * x
         + 0.002857;
}

#if WORKING_COLOR_SPACE == 1
float3 SdrGamutCompress(float3 display2020);
#endif

// Rec.709 working space: Engine's AgX, the matrices applied to Rec.709 input (unchanged).
// Rec.2020 working space (CS5): three.js's AgXToneMapping (r160 and later, src/renderers/shaders/ShaderChunk/
// tonemapping_pars_fragment.glsl.js; Filament's port of Blender's AgX, google/filament#7236): the same inset and outset matrices,
// which are defined on Rec.2020 primaries, applied to Rec.2020 input; three.js then converts to Rec.709 and clamps, where this
// applies the CS9 soft gamut compression before the clip.
float3 AgX(float3 color)
{
    color = max(color, 0.0);

    color = mul(AgXInsetMatrix, color);

    color = max(color, 1e-10);
    color = log2(color);

    const float minEV = -12.47393;
    const float maxEV = 4.026069;

    color = saturate(
        (color - minEV) / (maxEV - minEV)
    );

    color = AgXContrastApprox(color);

    // Neutral/default AgX look.
    // Golden/Punchy looks can be added later as optional controls.

    color = mul(AgXOutsetMatrix, color);

    // AgX output linearization.
    color = pow(max(color, 0.0), 2.2);

#if WORKING_COLOR_SPACE == 1
    color = SdrGamutCompress(color);
#endif

    return color;
}

// -------------------------------------------------------------------------------------------------
// GT7 tone mapping: an HLSL port of Polyphony Digital's reference sample, gt7_tone_mapping.cpp v1.0 (2025-08-10,
// MIT License, Copyright (c) 2025 Polyphony Digital Inc.), from "Driving Toward Reality: Physically Based Tone Mapping
// and Perceptual Fidelity in Gran Turismo 7" (SIGGRAPH 2025 Physically Based Shading course). The sample's SDR mode
// with its default ICtCp UCS: GT Tone Mapping curve V2 (alpha 0.25, mid point 0.538, linear section 0.444, toe 1.28)
// at the 250 cd/m^2 SDR paper white, chroma fade 0.98..1.16, blend ratio 0.6. Frame-buffer 1.0 is 100 cd/m^2, as in
// the sample; Engine's linear values enter at that scale unchanged.
// -------------------------------------------------------------------------------------------------
static const float GT7ReferenceLuminance = 100.0f;  // cd/m^2 <-> frame-buffer 1.0
static const float GT7SdrPaperWhite = 250.0f;       // cd/m^2
static const float GT7Peak = GT7SdrPaperWhite / GT7ReferenceLuminance;
static const float GT7Alpha = 0.25f;
static const float GT7MidPoint = 0.538f;
static const float GT7LinearSection = 0.444f;
static const float GT7ToeStrength = 1.280f;
static const float GT7BlendRatio = 0.6f;
static const float GT7FadeStart = 0.98f;
static const float GT7FadeEnd = 1.16f;
// Exposure calibration per tone mapper (2026-12-13): the camera exposure puts a metered mid-grey at 0.18 for every operator, and
// each operator's input scale is brought to that convention here, so switching tone mappers does not shift the overall exposure.
// GT7's SDR output is 0.4x its input through the mid-tones (frame-buffer 1.0 = 100 cd/m^2 against a 250 cd/m^2 paper white), so
// without this a 0.18 mid-grey displayed at 0.072 linear, 1.32 stops darker than AgX at the same exposure (grey, dim frames).
// AgX keeps a calibration of 1 (unchanged).
static const float GT7ExposureCalibration = GT7SdrPaperWhite / GT7ReferenceLuminance;

// The GT7 operator works in linear Rec.2020 (ITU-R BT.2087); Rec709ToRec2020 / Rec2020ToRec709 are in ColorSpace.hlsli.

// The sample's smoothStep(x, edge0, edge1).
float GT7SmoothStep(float x, float edge0, float edge1)
{
    float t = (x - edge0) / (edge1 - edge0);

    if(x < edge0)
    {
        return 0.0f;
    }

    if(x > edge1)
    {
        return 1.0f;
    }

    return t * t * (3.0f - 2.0f * t);
}

// GTToneMappingCurveV2::evaluateCurve with the SDR initialisation (peak intensity = paper white).
float GT7Curve(float x)
{
    const float k = (GT7LinearSection - 1.0f) / (GT7Alpha - 1.0f);
    const float kA = GT7Peak * GT7LinearSection + GT7Peak * k;
    const float kB = -GT7Peak * k * exp(GT7LinearSection / k);
    const float kC = -1.0f / (k * GT7Peak);

    if(x < 0.0f)
    {
        return 0.0f;
    }

    float weightLinear = GT7SmoothStep(x, 0.0f, GT7MidPoint);
    float weightToe = 1.0f - weightLinear;
    float shoulder = kA + kB * exp(x * kC);

    if(x < GT7LinearSection * GT7Peak)
    {
        float toeMapped = GT7MidPoint * pow(x / GT7MidPoint, GT7ToeStrength);
        return weightToe * toeMapped + weightLinear * x;
    }

    return shoulder;
}

// SMPTE ST 2084 (PQ) EOTF: normalised signal to frame-buffer linear.
float3 GT7EotfSt2084(float3 n)
{
    const float m1 = 0.1593017578125f;
    const float m2 = 78.84375f;
    const float c1 = 0.8359375f;
    const float c2 = 18.8515625f;
    const float c3 = 18.6875f;
    const float pqC = 10000.0f;

    n = saturate(n);
    float3 np = pow(n, 1.0f / m2);
    float3 l = max(np - c1, 0.0f);
    l = l / (c2 - c3 * np);
    l = pow(l, 1.0f / m1);
    return l * pqC / GT7ReferenceLuminance;
}

// Inverse PQ EOTF: frame-buffer linear to normalised signal.
float3 GT7InverseEotfSt2084(float3 v)
{
    const float m1 = 0.1593017578125f;
    const float m2 = 78.84375f;
    const float c1 = 0.8359375f;
    const float c2 = 18.8515625f;
    const float c3 = 18.6875f;
    const float pqC = 10000.0f;

    float3 y = v * GT7ReferenceLuminance / pqC;
    float3 ym = pow(y, m1);
    return exp2(m2 * (log2(c1 + c2 * ym) - log2(1.0f + c3 * ym)));
}

// ICtCp (ITU-T T.302) from linear Rec.2020, as in the sample.
float3 GT7RgbToICtCp(float3 rgb)
{
    float3 lms = float3(
        dot(rgb, float3(1688.0f, 2146.0f, 262.0f)),
        dot(rgb, float3(683.0f, 2951.0f, 462.0f)),
        dot(rgb, float3(99.0f, 309.0f, 3688.0f))) / 4096.0f;
    float3 pq = GT7InverseEotfSt2084(lms);

    return float3(
        2048.0f * pq.x + 2048.0f * pq.y,
        6610.0f * pq.x - 13613.0f * pq.y + 7003.0f * pq.z,
        17933.0f * pq.x - 17390.0f * pq.y - 543.0f * pq.z) / 4096.0f;
}

float3 GT7ICtCpToRgb(float3 ictCp)
{
    float3 pq = float3(
        ictCp.x + 0.00860904f * ictCp.y + 0.11103f * ictCp.z,
        ictCp.x - 0.00860904f * ictCp.y - 0.11103f * ictCp.z,
        ictCp.x + 0.560031f * ictCp.y - 0.320627f * ictCp.z);
    float3 lms = GT7EotfSt2084(pq);

    return max(float3(
        3.43661f * lms.x - 2.50645f * lms.y + 0.0698454f * lms.z,
        -0.79133f * lms.x + 1.9836f * lms.y - 0.192271f * lms.z,
        -0.0259499f * lms.x - 0.0989137f * lms.y + 1.12486f * lms.z), 0.0f);
}

#if WORKING_COLOR_SPACE == 1
// Working color space CS9 (Rec.2020 working space, SDR output): hue-preserving soft gamut compression from a linear Rec.2020
// display color to linear Rec.709 in [0, 1]. In GT7's ICtCp (frame-buffer units, 1 = 100 cd/m^2) the intensity I and the hue
// (the direction of (Ct, Cp)) are kept; only the chroma moves. r is the chroma relative to the Rec.709 boundary at that I and
// hue (1 on the boundary). Below the knee (r < 0.9) the color is returned exactly as the plain conversion gives it; from the knee
// r maps through t + (r - t) / (1 + a (r - t)), slope 1 at the knee, reaching the boundary at r = 2 (beyond it, the boundary).
// The final saturate is the last safety step (intensity above display white). Rec.709 working spaces never come here: their SDR
// output stays exactly as it was.
#ifndef SDR_GAMUT_COMPRESSION
#define SDR_GAMUT_COMPRESSION 1
#endif
static const float SdrGamutKnee = 0.9f;
static const float SdrGamutLimit = 2.0f;

// GT7ICtCpToRgb without its clamp: linear Rec.2020, negative outside the Rec.2020 gamut.
float3 SdrGamutICtCpToRec709(float3 ictCp)
{
    float3 pq = float3(
        ictCp.x + 0.00860904f * ictCp.y + 0.11103f * ictCp.z,
        ictCp.x - 0.00860904f * ictCp.y - 0.11103f * ictCp.z,
        ictCp.x + 0.560031f * ictCp.y - 0.320627f * ictCp.z);
    float3 lms = GT7EotfSt2084(pq);
    const float3 rec2020 = float3(
        3.43661f * lms.x - 2.50645f * lms.y + 0.0698454f * lms.z,
        -0.79133f * lms.x + 1.9836f * lms.y - 0.192271f * lms.z,
        -0.0259499f * lms.x - 0.0989137f * lms.y + 1.12486f * lms.z);
    return mul(Rec2020ToRec709, rec2020);
}

bool SdrGamutInside(float3 rgb709)
{
    return all(rgb709 >= 0.0f) && all(rgb709 <= 1.0f);
}

float3 SdrGamutCompress(float3 display2020)
{
    const float3 plain = mul(Rec2020ToRec709, display2020);
    const float3 ictCp = GT7RgbToICtCp(max(display2020, 0.0f));

#if SDR_GAMUT_COMPRESSION
    // Neutral, or a neutral of this intensity already above display white: the plain conversion and the clip.
    if(!(dot(ictCp.yz, ictCp.yz) > 1.0e-12f) || !SdrGamutInside(SdrGamutICtCpToRec709(float3(ictCp.x, 0.0f, 0.0f))))
    {
        return saturate(plain);
    }

    // Below the knee (the boundary lies beyond 1 / knee times this chroma): unchanged.
    if(SdrGamutInside(SdrGamutICtCpToRec709(float3(ictCp.x, ictCp.yz / SdrGamutKnee))))
    {
        return saturate(plain);
    }
#else
    // ENGINE_SDR_GAMUT_COMPRESSION=0 (A/B): the plain clip.
    return saturate(plain);
#endif

    // The boundary's chroma scale s (the color's chroma times s lies on it), by bisection between an inside and an outside scale.
    float inside = 0.0f;
    float outside = 1.0f / SdrGamutKnee;

    [unroll]
    for(uint iteration = 0u; iteration < 12u; ++iteration)
    {
        const float middle = 0.5f * (inside + outside);

        if(SdrGamutInside(SdrGamutICtCpToRec709(float3(ictCp.x, ictCp.yz * middle))))
        {
            inside = middle;
        }
        else
        {
            outside = middle;
        }
    }

    const float boundary = max(inside, 1.0e-6f);
    const float r = 1.0f / boundary;
    const float a = 1.0f / (1.0f - SdrGamutKnee) - 1.0f / (SdrGamutLimit - SdrGamutKnee);
    const float excess = min(r, SdrGamutLimit) - SdrGamutKnee;
    const float compressed = SdrGamutKnee + excess / (1.0f + a * excess);
    return saturate(SdrGamutICtCpToRec709(float3(ictCp.x, ictCp.yz * (compressed * boundary))));
}
#endif

// GT7ToneMapping::applyToneMapping in SDR mode. Input: linear Rec.709 scene color (frame-buffer scale). Output: linear
// Rec.709 display color in [0, 1], ready for the sRGB encoding.
float3 GT7(float3 color)
{
    // Negative, NaN and infinite input (max/min return the non-NaN operand) become finite before the PQ transforms;
    // 65504 lies far beyond the curve's convergence, so it does not change finite results.
    float3 rgb = min(max(Rec2020FromWorking(max(color, 0.0f)), 0.0f), 65504.0f);

    float3 ucs = GT7RgbToICtCp(rgb);
    float3 skewedRgb = float3(GT7Curve(rgb.r), GT7Curve(rgb.g), GT7Curve(rgb.b));
    float3 skewedUcs = GT7RgbToICtCp(skewedRgb);

    const float targetUcs = GT7RgbToICtCp(GT7Peak.xxx).x;
    float chromaScale = 1.0f - GT7SmoothStep(ucs.x / targetUcs, GT7FadeStart, GT7FadeEnd);
    float3 scaledRgb = GT7ICtCpToRgb(float3(skewedUcs.x, ucs.y * chromaScale, ucs.z * chromaScale));

    float3 blended = (1.0f - GT7BlendRatio) * skewedRgb + GT7BlendRatio * scaledRgb;
    const float sdrCorrectionFactor = GT7ReferenceLuminance / GT7SdrPaperWhite;
    float3 display2020 = sdrCorrectionFactor * min(blended, GT7Peak);

#if WORKING_COLOR_SPACE == 1
    // CS9: hue-preserving soft gamut compression into Rec.709, then the clip.
    return SdrGamutCompress(display2020);
#else
    // Back to the Rec.709 display primaries; out-of-gamut Rec.2020 colors are clipped to the sRGB cube.
    return saturate(mul(Rec2020ToRec709, display2020));
#endif
}

// F-08: GT7ToneMapping::applyToneMapping in the sample's HDR mode: the curve initialised for the display's peak (frame-buffer
// units), SDR correction 1 and the chroma fade towards that peak. Input: linear Rec.709 scene color already scaled by
// hdrInputScale. Output: linear Rec.2020 display color in frame-buffer units (1 = 100 cd/m^2), not clipped to Rec.709. GT7 above
// is the SDR mode, kept separate so SDR output stays exactly as it was.
float GT7CurveHdr(float x, float peak)
{
    const float k = (GT7LinearSection - 1.0f) / (GT7Alpha - 1.0f);
    const float kA = peak * GT7LinearSection + peak * k;
    const float kB = -peak * k * exp(GT7LinearSection / k);
    const float kC = -1.0f / (k * peak);

    if(x < 0.0f)
    {
        return 0.0f;
    }

    float weightLinear = GT7SmoothStep(x, 0.0f, GT7MidPoint);
    float weightToe = 1.0f - weightLinear;
    float shoulder = kA + kB * exp(x * kC);

    if(x < GT7LinearSection * peak)
    {
        float toeMapped = GT7MidPoint * pow(x / GT7MidPoint, GT7ToeStrength);
        return weightToe * toeMapped + weightLinear * x;
    }

    return shoulder;
}

float3 GT7Hdr(float3 color, float peak)
{
    float3 rgb = min(max(Rec2020FromWorking(max(color, 0.0f)), 0.0f), 65504.0f);

    float3 ucs = GT7RgbToICtCp(rgb);
    float3 skewedRgb = float3(GT7CurveHdr(rgb.r, peak), GT7CurveHdr(rgb.g, peak), GT7CurveHdr(rgb.b, peak));
    float3 skewedUcs = GT7RgbToICtCp(skewedRgb);

    const float targetUcs = GT7RgbToICtCp(peak.xxx).x;
    float chromaScale = 1.0f - GT7SmoothStep(ucs.x / targetUcs, GT7FadeStart, GT7FadeEnd);
    float3 scaledRgb = GT7ICtCpToRgb(float3(skewedUcs.x, ucs.y * chromaScale, ucs.z * chromaScale));

    float3 blended = (1.0f - GT7BlendRatio) * skewedRgb + GT7BlendRatio * scaledRgb;
    return min(blended, peak);
}

// F-08: sRGB encoding extended to any value: odd-symmetric, linear below 0.0031308, the power curve above (also above 1).
float3 ExtendedSRGBEncode(float3 color)
{
    float3 magnitude = abs(color);
    float3 low = magnitude * 12.92;
    float3 high = 1.055 * pow(magnitude, 1.0 / 2.4) - 0.055;
    return sign(color) * lerp(high, low, step(magnitude, 0.0031308));
}

float3 LinearToSRGB(float3 color)
{
    color = max(color, 0.0);

    float3 low = color * 12.92;

    float3 high =
        1.055 * pow(color, 1.0 / 2.4) - 0.055;

    return lerp(
        high,
        low,
        step(color, 0.0031308)
    );
}

struct VSOutput
{
    float4 position : SV_POSITION;
    float2 uv : TEXCOORD0;
};

VSOutput VSMain(uint vertexID : SV_VertexID)
{
    VSOutput output;

    float2 position;

    if(vertexID == 0){
        position = float2(-1.0, -1.0);
    }
    else if(vertexID == 1){
        position = float2(-1.0, 3.0);
    }
    else{
        position = float2(3.0, -1.0);
    }

    output.position = float4(position, 0.0, 1.0);

    output.uv = float2(
        position.x * 0.5 + 0.5,
        0.5 - position.y * 0.5
    );

    return output;
}

// The selection outline: the outline color (display-encoded, UI-white-relative) on the selection's edge pixels.
bool IsSelectionOutline(uint2 pixel)
{
    Texture2D<float> selectionMask =
        ResourceDescriptorHeap[toneMapConstants.selectionMaskIndex];

    uint width, height;
    selectionMask.GetDimensions(width, height);

    int2 position = int2(pixel);

    if(selectionMask.Load(int3(position, 0)) <= 0.5f)
    {
        return false;
    }

    int radius = int(min(toneMapConstants.outlineThickness, 8u));

    for(int y = -radius; y <= radius; ++y)
    {
        for(int x = -radius; x <= radius; ++x)
        {
            // Use a circular neighborhood.

            if(x * x + y * y > radius * radius)
            {
                continue;
            }

            int2 neighbor = position + int2(x, y);

            if(any(neighbor < int2(0, 0)) ||
            any(neighbor >= int2(width, height)) ||
            selectionMask.Load(int3(neighbor, 0)) <= 0.5f)
            {
                return true;
            }
        }
    }

    return false;
}

// Working color space CS11 (HDR output, both working spaces): hue-preserving soft gamut compression of GT7's Rec.2020 display
// color into the display's gamut (its reported primaries; Display P3 when it reports none). The method is CS9's: in GT7's ICtCp
// (frame-buffer units) the intensity and hue stay and only the chroma moves. r is the chroma relative to the display's boundary at
// that I and hue, L the Rec.2020 boundary relative to it. Below the knee t = clamp(1 - (L - 1) / 4, 0.8, 1) the color is
// unchanged; from the knee r maps through t + (r - t) / (1 + a (r - t)), so the Rec.2020 edge lands on the display's edge.
// ColorSpace::Purity::CompressToDisplayGamut (ColorPurity.h) is the CPU reference.
float3 HdrGamutRec2020FromICtCp(float3 ictCp)
{
    float3 pq = float3(
        ictCp.x + 0.00860904f * ictCp.y + 0.11103f * ictCp.z,
        ictCp.x - 0.00860904f * ictCp.y - 0.11103f * ictCp.z,
        ictCp.x + 0.560031f * ictCp.y - 0.320627f * ictCp.z);
    float3 lms = GT7EotfSt2084(pq);
    return float3(
        3.43661f * lms.x - 2.50645f * lms.y + 0.0698454f * lms.z,
        -0.79133f * lms.x + 1.9836f * lms.y - 0.192271f * lms.z,
        -0.0259499f * lms.x - 0.0989137f * lms.y + 1.12486f * lms.z);
}

bool HdrGamutInsideDisplay(float3 rec2020)
{
    const float3 rgb = float3(dot(toneMapConstants.hdrTargetRow0, rec2020), dot(toneMapConstants.hdrTargetRow1, rec2020),
        dot(toneMapConstants.hdrTargetRow2, rec2020));
    return all(rgb >= -1.0e-6f);
}

float3 HdrGamutCompress(float3 display2020)
{
    if(toneMapConstants.hdrGamutCompression == 0u)
    {
        return display2020;
    }

    display2020 = max(display2020, 0.0f);
    const float3 ictCp = GT7RgbToICtCp(display2020);

    // Neutral, or inside the display's gamut with room to the lowest knee: unchanged (most pixels stop here).
    if(!(dot(ictCp.yz, ictCp.yz) > 1.0e-12f) || HdrGamutInsideDisplay(HdrGamutRec2020FromICtCp(float3(ictCp.x, ictCp.yz / 0.8f))))
    {
        return display2020;
    }

    float inside = 0.0f;
    float outside = 1.0f / 0.8f;

    [unroll]
    for(uint iteration = 0u; iteration < 12u; ++iteration)
    {
        const float middle = 0.5f * (inside + outside);
        const bool within = HdrGamutInsideDisplay(HdrGamutRec2020FromICtCp(float3(ictCp.x, ictCp.yz * middle)));
        inside = within ? middle : inside;
        outside = within ? outside : middle;
    }

    const float boundary = max(inside, 1.0e-6f);
    float inside2020 = 1.0f;
    float outside2020 = 8.0f;

    [unroll]
    for(uint step = 0u; step < 12u; ++step)
    {
        const float middle = 0.5f * (inside2020 + outside2020);
        const bool within = all(HdrGamutRec2020FromICtCp(float3(ictCp.x, ictCp.yz * middle)) >= -1.0e-6f);
        inside2020 = within ? middle : inside2020;
        outside2020 = within ? outside2020 : middle;
    }

    const float limit = inside2020 / boundary;
    const float r = 1.0f / boundary;
    const float knee = clamp(1.0f - 0.25f * (limit - 1.0f), 0.8f, 1.0f);

    if(limit <= 1.001f || r <= knee)
    {
        return display2020;
    }

    const float a = 1.0f / (1.0f - knee) - 1.0f / (limit - knee);
    const float excess = min(r, limit) - knee;
    const float compressed = knee + excess / (1.0f + a * excess);
    return max(HdrGamutRec2020FromICtCp(float3(ictCp.x, ictCp.yz * (compressed * boundary))), 0.0f);
}

// F-08: the normal image in HDR output. Scene color through GT7's HDR mode, then extended sRGB relative to UI white for the
// display image (PresentEncode turns it into scRGB). Diagnostic views do not come here: they stay SDR (PSMain).
float4 ToneMapHdr(uint2 pixel)
{
#if TONEMAP_POST
    float3 hdrColor = PostSceneColor(pixel);
#else
    Texture2D<float4> sceneColor = ResourceDescriptorHeap[toneMapConstants.sceneColorIndex];
    float3 hdrColor = sceneColor.Load(int3(pixel, 0)).rgb;
#endif

    if(toneMapConstants.exposureStateIndex != 0xFFFFFFFFu)
    {
        ByteAddressBuffer exposureState = ResourceDescriptorHeap[toneMapConstants.exposureStateIndex];
        hdrColor *= asfloat(exposureState.Load(4u));
    }

#if TONEMAP_POST
    hdrColor = PostAfterExposure(hdrColor, pixel);
#endif

    const float3 display2020 = HdrGamutCompress(GT7Hdr(hdrColor * toneMapConstants.hdrInputScale, toneMapConstants.hdrPeak));
    // H5: GT7's Rec.2020 colors are kept; outside Rec.709 they become negative scRGB, which Windows shows on wide-gamut displays.
    const float3 display709 = mul(Rec2020ToRec709, display2020) * toneMapConstants.hdrOutputScale;
    float3 displaySRGB = ExtendedSRGBEncode(display709);

    if(toneMapConstants.outlineThickness > 0 && IsSelectionOutline(pixel))
    {
        displaySRGB = toneMapConstants.outlineColor;
    }

    return float4(displaySRGB, 1.0f);
}

float4 ToneMapSdr(VSOutput input)
{
    uint2 pixel = uint2(input.position.xy);

    if(toneMapConstants.debugView == 37u)
    {
        return float4(TriangleDensityColor(pixel), 1.0f);
    }

    if(toneMapConstants.debugView == 17 || toneMapConstants.debugView == 18)
    {
        Texture2D<float> depthTexture = ResourceDescriptorHeap[toneMapConstants.debugDepthIndex];
        float depth = depthTexture.Load(int3(pixel, 0));

        if(!isfinite(depth) || depth < 0.0f)
        {
            return float4(1.0f, 0.0f, 1.0f, 1.0f);
        }

        if(!SceneDepthIsSurface(depth))
        {
            return float4(0.0f, 0.0f, 0.0f, 1.0f);
        }

        Texture2D<float4> gBufferTexture = ResourceDescriptorHeap[toneMapConstants.debugTextureIndex];
        float3 value = gBufferTexture.Load(int3(pixel, 0)).rgb;

        if(!all(isfinite(value)))
        {
            return float4(1.0f, 0.0f, 1.0f, 1.0f);
        }

        if(toneMapConstants.debugView == 17)
        {
            // The surface target stores signed world-space XYZ.
            float lengthSquared = dot(value, value);

            if(!isfinite(lengthSquared) || lengthSquared < 1.0e-8f)
            {
                return float4(1.0f, 0.0f, 1.0f, 1.0f);
            }

            return float4(normalize(value) * 0.5f + 0.5f, 1.0f);
        }
        // G-buffer RGB is linear after sRGB albedo sampling, in the working color space. Encode only for display.
        return float4(LinearToSRGB(Rec709FromWorking(value)), 1.0f);
    }
    if(toneMapConstants.debugView == 1)
    {
        Texture2D<float> trackingDistance =
            ResourceDescriptorHeap[toneMapConstants.debugTextureIndex];
        float distance = trackingDistance.Load(int3(uint2(input.position.xy), 0));

        if(distance == -1.0f)
        {
            return float4(0.0f, 0.0f, 1.0f, 1.0f);
        }

        if(distance > 0.0f)
        {
            float gray = distance / (distance + 5.0f);
            return float4(gray, gray, gray, 1.0f);
        }
        return float4(1.0f, 0.0f, 1.0f, 1.0f);
    }

    if(toneMapConstants.debugView == 2)
    {
        Texture2D<float> viewZTexture = ResourceDescriptorHeap[toneMapConstants.debugTextureIndex];
        float z = viewZTexture.Load(int3(pixel, 0));

        if(!isfinite(z) || z <= 0.0f)
        {
            return float4(1, 0, 0, 1); // Invalid depth.
        }

        if(z > toneMapConstants.nrdDenoisingRange)
        {
            return float4(1, 0, 1, 1);
        }

        float gray = z / (z + 10.0f);
        return float4(gray.xxx, 1);
    }
    if(toneMapConstants.debugView >= 3 && toneMapConstants.debugView <= 7)
    {
        Texture2D<float4> preparedTexture = ResourceDescriptorHeap[toneMapConstants.debugTextureIndex];
        float4 prepared = preparedTexture.Load(int3(pixel, 0));

        if(!all(isfinite(prepared)))
        {
            return float4(1, 0, 1, 1);
        }

        if(toneMapConstants.debugView == 3 || toneMapConstants.debugView == 4)
        {
            float4 decoded = NRD_FrontEnd_UnpackNormalAndRoughness(prepared);
            return float4(toneMapConstants.debugView == 3 ? decoded.xyz * 0.5f + 0.5f : decoded.www, 1);
        }
        if(toneMapConstants.debugView == 5)
        {
            // Exact zero is black. Amplify absolute world-space XYZ components;
            // any nonzero component gets a visible minimum intensity.
            float3 components = abs(prepared.xyz);
            float3 display = max(saturate(components * 100.0f), step(1.0e-30f, components) * 0.25f);
            return float4(display, 1);
        }
        // The preparation helper stores YCoCg, not ordinary RGB. The REBLUR
        // backend unpack helper is also the inverse for this frontend packing.
        float4 decoded = REBLUR_BackEnd_UnpackRadianceAndNormHitDist(prepared);

        if(toneMapConstants.debugView == 7)
        {
            return float4(saturate(decoded.www), 1);
        }

        return float4(LinearToSRGB(AgX(max(decoded.xyz, 0.0f))), 1);
    }

    if(toneMapConstants.debugView == 9)
    {
        Texture2D<float4> motionTexture = ResourceDescriptorHeap[toneMapConstants.debugTextureIndex];
        float3 motion = motionTexture.Load(int3(pixel, 0)).xyz;
        float3 display = saturate(0.5f + motion * float3(2000.0f, 2000.0f, 10.0f));
        return float4(display, 1.0f);
    }

    if(toneMapConstants.debugView == 10)
    {
        Texture2D<float> selectionMask =
            ResourceDescriptorHeap[toneMapConstants.debugTextureIndex];

        float mask = selectionMask.Load(int3(pixel, 0));

        return float4(mask, mask, mask, 1.0f);
    }

    if(toneMapConstants.debugView == 11 || toneMapConstants.debugView == 13)
    {
        Texture2D<float4> rawGI =
            ResourceDescriptorHeap[toneMapConstants.debugTextureIndex];
        uint sourceWidth, sourceHeight;
        rawGI.GetDimensions(sourceWidth, sourceHeight);

        if(sourceWidth == 0u || sourceHeight == 0u)
        {
            return float4(0.0f, 0.0f, 0.0f, 1.0f);
        }

        // Raw GI represents full-resolution pixels (2*x, 2*y).
        // Denoised GI has already been reconstructed to full resolution.
        uint2 sourcePixel = toneMapConstants.debugView == 13 ? pixel : pixel / 2u;
        sourcePixel = min(sourcePixel, uint2(sourceWidth, sourceHeight) - 1u);
        float4 giValue = rawGI.Load(int3(sourcePixel, 0));
        // Primary visibility is already normalized; bypass HDR mapping and color conversion.

        if(toneMapConstants.debugView == 11 && giValue.a == -2.0f)
        {
            return float4(all(isfinite(giValue.rgb)) ? giValue.rgb : float3(1, 0, 1), 1.0f);
        }

        // Negative alpha identifies pre-encoded RTGI diagnostics, excluded from NRD.

        if(toneMapConstants.debugView == 11 && giValue.a < 0.0f)
        {
            return float4(all(isfinite(giValue.rgb)) ? LinearToSRGB(giValue.rgb) : float3(1, 0, 1), 1.0f);
        }

        float3 irradiance = giValue.rgb;

        if(!all(isfinite(irradiance)))
        {
            return float4(1.0f, 0.0f, 1.0f, 1.0f);
        }

        // Fixed diagnostic scale: 1 irradiance unit maps to 0.5.
        // All three views bypass exposure and AgX, then encode identically for display.
        float3 color = max(Rec709FromWorking(irradiance), 0.0f);
        float3 displayLinear = color / (1.0f + color);
        return float4(LinearToSRGB(displayLinear), 1.0f);
    }

    if(toneMapConstants.debugView == 12)
    {
        Texture2D<float> giHitDistance =
            ResourceDescriptorHeap[toneMapConstants.debugTextureIndex];
        float distance = giHitDistance.Load(int3(pixel, 0));

        if(distance == -1.0f)
        {
            return float4(0.0f, 0.0f, 1.0f, 1.0f);
        }

        if(isfinite(distance) && distance > 0.0f)
        {
            float gray = distance / (distance + 5.0f);
            return float4(gray, gray, gray, 1.0f);
        }
        return float4(1.0f, 0.0f, 1.0f, 1.0f);
    }

    if(toneMapConstants.debugView == 14 ||
       toneMapConstants.debugView == 15 ||
       toneMapConstants.debugView == 16)
    {
        Texture2D<float> aoTexture =
            ResourceDescriptorHeap[toneMapConstants.debugTextureIndex];
        float visibility = aoTexture.Load(int3(pixel, 0));
        return float4(visibility, visibility, visibility, 1.0f);
    }

    Texture2D<float4> sceneColor =
        // Mode 8 is already unpacked, remodulated linear HDR reflection RGB.
        ResourceDescriptorHeap[toneMapConstants.debugView == 8
            ? toneMapConstants.debugTextureIndex : toneMapConstants.sceneColorIndex];

    float3 hdrColor =
        sceneColor.Load(int3(pixel, 0)).rgb;
#if TONEMAP_POST
    // The post pipeline is bound only for the normal image (no diagnostic view).
    hdrColor = PostSceneColor(pixel);
#endif

    if(toneMapConstants.debugView == 24u || toneMapConstants.debugView == 25u ||
       toneMapConstants.debugView == 27u || toneMapConstants.debugView == 32u || toneMapConstants.debugView == 33u)
    {
        return float4(all(isfinite(hdrColor)) ? hdrColor : float3(1.0f, 0.0f, 1.0f), 1.0f);
    }

    // Camera exposure applies to the normal image only; diagnostic lighting views stay at the reference exposure.
    if(toneMapConstants.debugView == 0u && toneMapConstants.exposureStateIndex != 0xFFFFFFFFu)
    {
        ByteAddressBuffer exposureState = ResourceDescriptorHeap[toneMapConstants.exposureStateIndex];
        hdrColor *= asfloat(exposureState.Load(4u));
    }

#if TONEMAP_POST
    hdrColor = PostAfterExposure(hdrColor, pixel);
#endif

    if(((toneMapConstants.debugView >= 19u && toneMapConstants.debugView <= 23u) || toneMapConstants.debugView == 26u ||
        (toneMapConstants.debugView >= 28u && toneMapConstants.debugView <= 30u)) && !all(isfinite(hdrColor)))
    {
        return float4(1.0f, 0.0f, 1.0f, 1.0f);
    }

    float3 displayLinear;

    if(toneMapConstants.toneMapOperator == 1u)
    {
        displayLinear = GT7(hdrColor * GT7ExposureCalibration);
    }
    else
    {
        displayLinear = AgX(hdrColor);
    }

    float3 displaySRGB = LinearToSRGB(displayLinear);

    if(toneMapConstants.debugView == 0 && toneMapConstants.outlineThickness > 0)
    {
        Texture2D<float> selectionMask =
            ResourceDescriptorHeap[toneMapConstants.selectionMaskIndex];

        uint width, height;
        selectionMask.GetDimensions(width, height);

        int2 position = int2(pixel);

        if(selectionMask.Load(int3(position, 0)) > 0.5f)
        {
            bool isOutline = false;
            int radius = int(min(toneMapConstants.outlineThickness, 8u));

            for(int y = -radius; y <= radius && !isOutline; ++y)
            {
                for(int x = -radius; x <= radius; ++x)
                {
                    // Use a circular neighborhood.

                    if(x * x + y * y > radius * radius)
                    {
                        continue;
                    }

                    int2 neighbor = position + int2(x, y);

                    if(any(neighbor < int2(0, 0)) ||
                    any(neighbor >= int2(width, height)) ||
                    selectionMask.Load(int3(neighbor, 0)) <= 0.5f)
                    {
                        isOutline = true;
                        break;
                    }
                }
            }

            if(isOutline)
            {
                displaySRGB = toneMapConstants.outlineColor;
            }
        }
    }

    return float4(displaySRGB, 1.0f);
}

float4 PSMain(VSOutput input) : SV_TARGET
{
    if(toneMapConstants.hdrOutput == 0u)
    {
        return ToneMapSdr(input);
    }

    // F-08: diagnostic views and the triangle density view stay SDR in HDR output: [0, 1], shown at UI white.
    if(toneMapConstants.debugView != 0u)
    {
        return saturate(ToneMapSdr(input));
    }

    return ToneMapHdr(uint2(input.position.xy));
}
