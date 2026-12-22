#ifndef POST_TONE_MAP_HLSLI
#define POST_TONE_MAP_HLSLI

// Post processing (build/postfx/Post_Processing_Design.md §4, §5, §9): the tone-map pass's post work, compiled only into the
// ToneMapPost.hlsl variant (TONEMAP_POST=1), which the renderer binds only on frames with a tone-map stage on. ToneMap.hlsl without it
// compiles exactly as before.
//   PostSceneColor(pixel)          the scene color the tone map starts from: lens distortion and lateral chromatic aberration (the
//                                  image sampled through the lens), the bloom mixed in (energy-conserving), halation, lens dirt, the
//                                  sun's diffraction star and ghosts. Linear working color, before the exposure.
//   PostAfterExposure(color, pixel) after the exposure multiply, before GT7/AgX (SDR and HDR alike): vignette (cos^4 + artistic),
//                                  sensor grain (linear, shot-noise shaped, blue noise, animated), the color grade (3D LUT).
#include "ColorSpace.hlsli"
#include "SkyCloudBlueNoise.hlsli"

// PostToneMapConstants::flags (PostProcessing.h).
#define POST_BLOOM 0x1u
#define POST_HALATION 0x2u
#define POST_LENS_DIRT 0x4u
#define POST_GLARE 0x8u
#define POST_GHOSTS 0x10u
#define POST_GRADING 0x20u
#define POST_CHROMATIC_ABERRATION 0x40u
#define POST_VIGNETTE 0x80u
#define POST_GRAIN 0x100u
#define POST_DISTORTION 0x200u

#define POST_MAXIMUM_GHOSTS 6

struct PostToneMapConstants
{
    uint flags;
    // The bloom (PostBloom.hlsl): the accumulated image at half the output extent, the tight level (halation) and a wide level (dirt).
    uint bloomIndex;
    uint tightIndex;
    uint wideIndex;

    // lerp(image, bloom * bloomScale, bloomStrength); bloomScale is 1 / (sum of the level weights). wideScale normalizes the wide
    // level the same way.
    float bloomStrength;
    float bloomScale;
    float halationAmount;
    float wideScale;

    float3 halationTint;
    float dirtIntensity;

    uint dirtIndex;
    uint starIndex;
    uint visibilityIndex;
    uint ghostCount;

    // The sun's centre in output pixels, and the output extent.
    float2 sunPixel;
    float2 outputSize;

    // The star's radiance per texel value (sun irradiance x glare fraction x strength / the texel's solid angle) and its texels per
    // output pixel.
    float3 glareRadiance;
    float starTexelsPerPixel;

    // Each ghost: centre (output pixels), radius (pixels), then its radiance (before the sun's visibility).
    float4 ghostShape[POST_MAXIMUM_GHOSTS];
    float4 ghostRadiance[POST_MAXIMUM_GHOSTS];

    uint lutIndex;
    float chromaticAberration;
    float vignetteAmount;
    float grainAmount;

    float2 tanHalfFov;
    float grainSize;
    uint frameIndex;

    float distortion;
    float distortionFit;
    float aspect;
    float padding;
};

ConstantBuffer<PostToneMapConstants> postConstants : register(b1);
SamplerState postLinearClamp : register(s0);

float PostSunVisibility()
{
    if(postConstants.visibilityIndex == 0xFFFFFFFFu)
    {
        return 0.0f;
    }

    Texture2D<float> visibility = ResourceDescriptorHeap[postConstants.visibilityIndex];
    return visibility.Load(int3(0, 0, 0));
}

// The lens's barrel (k > 0) or pincushion distortion: where the output pixel at `uv` samples the rendered image. Radii in units of the
// half diagonal (1 at the corners, as lens distortion is quoted), scaled so the corners stay inside the frame.
float2 PostDistort(float2 uv)
{
    float2 p = (uv - 0.5f) * 2.0f;
    p.x *= postConstants.aspect;
    const float radiusSquared = dot(p, p) / (postConstants.aspect * postConstants.aspect + 1.0f);
    p *= (1.0f + postConstants.distortion * radiusSquared) * postConstants.distortionFit;
    p.x /= postConstants.aspect;
    return p * 0.5f + 0.5f;
}

float3 PostSceneColor(uint2 pixel)
{
    Texture2D<float4> sceneColor = ResourceDescriptorHeap[toneMapConstants.sceneColorIndex];
    float2 uv = (float2(pixel) + 0.5f) / postConstants.outputSize;
    const uint flags = postConstants.flags;
    float3 color;

    if((flags & (POST_DISTORTION | POST_CHROMATIC_ABERRATION)) == 0u)
    {
        color = sceneColor.Load(int3(pixel, 0)).rgb;
    }
    else
    {
        if((flags & POST_DISTORTION) != 0u)
        {
            uv = PostDistort(uv);
        }

        color = sceneColor.SampleLevel(postLinearClamp, uv, 0.0f).rgb;

        // Lateral chromatic aberration: red magnified and blue shrunk about the centre (zero there, growing to the edges); amount 1
        // shifts them by 0.4% of the radius each.
        if((flags & POST_CHROMATIC_ABERRATION) != 0u)
        {
            const float scale = postConstants.chromaticAberration * 0.004f;
            color.r = sceneColor.SampleLevel(postLinearClamp, 0.5f + (uv - 0.5f) * (1.0f + scale), 0.0f).r;
            color.b = sceneColor.SampleLevel(postLinearClamp, 0.5f + (uv - 0.5f) * (1.0f - scale), 0.0f).b;
        }
    }

    // Halation: a tinted share of each channel replaced by the tight blur (lerp per channel, so the energy is kept and nothing goes
    // negative): bright edges spill their red-orange into their surroundings.
    if((flags & POST_HALATION) != 0u)
    {
        Texture2D<float4> tight = ResourceDescriptorHeap[postConstants.tightIndex];
        const float3 blurred = tight.SampleLevel(postLinearClamp, uv, 0.0f).rgb;
        color = lerp(color, blurred, saturate(postConstants.halationAmount * 0.25f * postConstants.halationTint));
    }

    if((flags & POST_BLOOM) != 0u)
    {
        Texture2D<float4> bloom = ResourceDescriptorHeap[postConstants.bloomIndex];
        const float3 bloomColor = bloom.SampleLevel(postLinearClamp, uv, 0.0f).rgb * postConstants.bloomScale;
        color = lerp(color, bloomColor, postConstants.bloomStrength);
    }

    // Lens dirt: light the wide bloom brings to the lens, scattered by the dirt (added: dirt scatters light that missed the image).
    if((flags & POST_LENS_DIRT) != 0u)
    {
        Texture2D<float4> wide = ResourceDescriptorHeap[postConstants.wideIndex];
        Texture2D<float4> dirt = ResourceDescriptorHeap[postConstants.dirtIndex];
        const float3 wideColor = wide.SampleLevel(postLinearClamp, uv, 0.0f).rgb * postConstants.wideScale;
        color += wideColor * dirt.SampleLevel(postLinearClamp, uv, 0.0f).rgb * postConstants.dirtIntensity;
    }

    if((flags & (POST_GLARE | POST_GHOSTS)) != 0u)
    {
        const float visibility = PostSunVisibility();

        if(visibility > 0.0f)
        {
            const float2 offset = float2(pixel) + 0.5f - postConstants.sunPixel;

            if((flags & POST_GLARE) != 0u)
            {
                Texture2D<float4> star = ResourceDescriptorHeap[postConstants.starIndex];
                uint starSize, starHeight;
                star.GetDimensions(starSize, starHeight);
                // The star's centre is texel (size / 2, size / 2).
                const float2 starUv = (float(starSize / 2u) + 0.5f + offset * postConstants.starTexelsPerPixel) / float(starSize);

                if(all(starUv > 0.0f) && all(starUv < 1.0f))
                {
                    color += star.SampleLevel(postLinearClamp, starUv, 0.0f).rgb * postConstants.glareRadiance * visibility;
                }
            }

            if((flags & POST_GHOSTS) != 0u)
            {
                for(uint ghost = 0u; ghost < min(postConstants.ghostCount, (uint)POST_MAXIMUM_GHOSTS); ++ghost)
                {
                    const float4 shape = postConstants.ghostShape[ghost];
                    const float distance = length(float2(pixel) + 0.5f - shape.xy) / max(shape.z, 1.0f);
                    // A soft-edged disc, slightly brighter at its rim (as real aperture ghosts).
                    const float disc = (1.0f - smoothstep(0.85f, 1.0f, distance)) * (0.75f + 0.25f * smoothstep(0.4f, 0.95f, distance));
                    color += postConstants.ghostRadiance[ghost].rgb * (disc * visibility);
                }
            }
        }
    }

    return color;
}

// Engine's log shaper (ColorGrading.h): 0 at black, 1 at 2949 (exposed linear).
static const float PostShaperToe = 0.18f / 4096.0f;
static const float PostShaperBase = log2(0.18f / 4096.0f);
static const float PostShaperRange = log2(0.18f * 16384.0f + 0.18f / 4096.0f) - log2(0.18f / 4096.0f);

float3 PostShaperEncode(float3 value)
{
    return saturate((log2(max(value, 0.0f) + PostShaperToe) - PostShaperBase) / PostShaperRange);
}

float3 PostShaperDecode(float3 encoded)
{
    return max(exp2(PostShaperBase + saturate(encoded) * PostShaperRange) - PostShaperToe, 0.0f);
}

// The blue-noise tile (SkyCloudBlueNoise.hlsli) at a texel, in [0, 1).
float PostBlueNoise(int2 texel)
{
    const uint2 wrapped = uint2(texel) & 63u;
    const uint index = wrapped.y * 64u + wrapped.x;
    return (float((SKY_CLOUD_BLUE_NOISE[index >> 2] >> ((index & 3u) * 8u)) & 0xFFu) + 0.5f) / 256.0f;
}

float3 PostAfterExposure(float3 color, uint2 pixel)
{
    const uint flags = postConstants.flags;
    const float2 uv = (float2(pixel) + 0.5f) / postConstants.outputSize;

    // Vignette: the lens's natural cos^4 falloff from the view's angle off the axis, blended in by the amount (1 = the physical falloff).
    if((flags & POST_VIGNETTE) != 0u)
    {
        const float2 tangent = (uv * 2.0f - 1.0f) * postConstants.tanHalfFov;
        const float cosine2 = 1.0f / (1.0f + dot(tangent, tangent));
        color *= lerp(1.0f, cosine2 * cosine2, saturate(postConstants.vignetteAmount));
    }

    // Sensor grain in linear light: shot noise (its spread grows with the square root of the signal, so it is relatively stronger in
    // the shadows) plus a small read-noise floor; blue noise, a new offset every frame, its texels `grainSize` pixels across.
    if((flags & POST_GRAIN) != 0u)
    {
        const float2 grainPosition = (float2(pixel) + 0.5f) / postConstants.grainSize;
        const uint frame = postConstants.frameIndex;
        const int2 offset = int2(float2(frac(float(frame) * 0.7548777f), frac(float(frame) * 0.5698403f)) * 64.0f);
        const int2 base = int2(floor(grainPosition - 0.5f));
        const float2 f = grainPosition - 0.5f - float2(base);
        const float noise =
            lerp(lerp(PostBlueNoise(base + offset), PostBlueNoise(base + offset + int2(1, 0)), f.x),
                 lerp(PostBlueNoise(base + offset + int2(0, 1)), PostBlueNoise(base + offset + int2(1, 1)), f.x), f.y);
        // Unit variance (uniform: sqrt(12)); bilinear filtering lowers it for larger grain, as film's larger grain is smoother.
        const float unit = (noise - 0.5f) * 3.4641016f;
        const float luminance = max(WorkingLuminance(color), 1.0e-6f);
        const float sigma = postConstants.grainAmount * (0.042f * sqrt(luminance) + 0.002f);
        color *= max(1.0f + unit * min(sigma / luminance, 1.0f), 0.0f);
    }

    if((flags & POST_GRADING) != 0u)
    {
        // The LUT works in Rec.2020 (ColorGrading.h): Rec.709 colors it grades outside Rec.709 come back negative, as the tone map
        // expects. Tetrahedral interpolation (4 texels, as DaVinci Resolve): a grey only ever blends graded greys, where trilinear
        // would mix in the cell's colored corners.
        Texture3D<float4> lut = ResourceDescriptorHeap[postConstants.lutIndex];
        // 65^3 texels (ColorGrading::LutSize), the shaper's 0..1 over texel centres 0..64.
        const float3 position = PostShaperEncode(Rec2020FromWorking(color)) * 64.0f;
        const int3 base = min(int3(position), 63);
        const float3 f = position - float3(base);
        // The cell's tetrahedron: from the base corner along the largest fraction's axis, then the middle's, then to the far corner.
        int3 first;
        int3 second;
        float3 sorted;

        if(f.r >= f.g)
        {
            if(f.g >= f.b)
            {
                first = int3(1, 0, 0); second = int3(1, 1, 0); sorted = f.rgb;
            }
            else if(f.r >= f.b)
            {
                first = int3(1, 0, 0); second = int3(1, 0, 1); sorted = f.rbg;
            }
            else
            {
                first = int3(0, 0, 1); second = int3(1, 0, 1); sorted = f.brg;
            }
        }
        else
        {
            if(f.r >= f.b)
            {
                first = int3(0, 1, 0); second = int3(1, 1, 0); sorted = f.grb;
            }
            else if(f.g >= f.b)
            {
                first = int3(0, 1, 0); second = int3(0, 1, 1); sorted = f.gbr;
            }
            else
            {
                first = int3(0, 0, 1); second = int3(0, 1, 1); sorted = f.bgr;
            }
        }

        const float3 encoded = lut.Load(int4(base, 0)).rgb * (1.0f - sorted.x) + lut.Load(int4(base + first, 0)).rgb * (sorted.x - sorted.y) +
            lut.Load(int4(base + second, 0)).rgb * (sorted.y - sorted.z) + lut.Load(int4(base + 1, 0)).rgb * sorted.z;
        const float3 graded = PostShaperDecode(encoded);
#if WORKING_COLOR_SPACE == 1
        color = graded;
#else
        color = mul(Rec2020ToRec709, graded);
#endif
    }

    return color;
}

#endif
