#ifndef COLOR_SPACE_HLSLI
#define COLOR_SPACE_HLSLI

// The working color space: the RGB primaries every lighting value, cache and denoiser input is in (Project Settings >
// Rendering > General > Working color space; Renderer/ColorSpace.h is the C++ side). Compiled in by the shader compiler:
//   WORKING_COLOR_SPACE 0  linear Rec.709 / sRGB primaries, D65 (the default; exactly the renderer before the setting)
//   WORKING_COLOR_SPACE 1  linear Rec.2020 primaries, D65
// Assets stay Rec.709 sRGB in both modes: color textures, vertex colors and hard-coded colors pass through
// WorkingFromAsset where the renderer first reads them (the identity in Rec.709 mode, so it compiles away there).
// Display code turns working colors back with Rec709FromWorking (or Rec2020FromWorking) before encoding.
#ifndef WORKING_COLOR_SPACE
#define WORKING_COLOR_SPACE 0
#endif

// Linear Rec.709 <-> linear Rec.2020 (ITU-R BT.2087, both D65). HLSL fills float3x3 by rows and the shaders apply
// mul(M, color), so each literal row is one output channel. Every row of Rec709ToRec2020 is positive and sums to 1: Rec.709
// colors in [0, 1] stay in [0, 1] and neutral colors stay neutral.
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

// Relative luminance Y of linear RGB in each space (ITU-R BT.709 and BT.2020). Rec2020LuminanceWeights * Rec709ToRec2020
// equals Rec709LuminanceWeights to four digits, so converting a color keeps its luminance.
static const float3 Rec709LuminanceWeights = float3(0.2126f, 0.7152f, 0.0722f);
static const float3 Rec2020LuminanceWeights = float3(0.2627f, 0.6780f, 0.0593f);

#if WORKING_COLOR_SPACE == 1
// Literal initializers only: a DXR library leaves a static initialised from another global at zero.
static const float3 WorkingLuminanceWeights = float3(0.2627f, 0.6780f, 0.0593f);

// A Rec.709 asset color (texture sample, vertex color, constant) in the working space.
float3 WorkingFromAsset(float3 color)
{
    return mul(Rec709ToRec2020, color);
}

// A working-space color as linear Rec.709 (display, previews, diagnostic views).
float3 Rec709FromWorking(float3 color)
{
    return mul(Rec2020ToRec709, color);
}

// A working-space color as linear Rec.2020 (GT7, HDR output).
float3 Rec2020FromWorking(float3 color)
{
    return color;
}
#else
static const float3 WorkingLuminanceWeights = float3(0.2126f, 0.7152f, 0.0722f);

float3 WorkingFromAsset(float3 color)
{
    return color;
}

float3 Rec709FromWorking(float3 color)
{
    return color;
}

float3 Rec2020FromWorking(float3 color)
{
    return mul(Rec709ToRec2020, color);
}
#endif

// Relative luminance of a working-space color.
float WorkingLuminance(float3 color)
{
    return dot(color, WorkingLuminanceWeights);
}

#endif
