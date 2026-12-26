#ifndef ENGINE_HAZE_VISIBILITY
#define ENGINE_HAZE_VISIBILITY

// The haze light cache (build/haze-lighting/DESIGN.md): how much light reaches the air along each view ray, as a camera-aligned froxel
// volume (HazeVisibility.hlsl builds it, HazeVisibilityPass.h mirrors these constants). Slice k covers the camera distances
// [near exp(k s), near exp((k + 1) s)) metres with s = ln(far / near) / slices; slice 0 also covers the air before it. A texel holds
//   rgb  R: the ambient light that arrives (sky and bounced light) over the unoccluded sky's, per channel. 1 in open air, 0 in a closed
//        dark room, above 1 beside sunlit surfaces (at most 4). AIR humidity H0 (MistLightingModel.h): over HazeLightReference, the
//        sky's own wherever there is a sky, without the cap, so that R x HazeLightReference is the mean light that arrives (absolute)
//        also at night, without an environment and in a lamp-lit room brighter than the sky;
//   a    the sun's visibility.
// The texture has two halves of HAZE_VISIBILITY_SIZE.z slices: first the extinction-weighted means from the camera to each slice's far
// end, then the values in the slices themselves. Beyond the far distance air counts as open.
static const uint3 HAZE_VISIBILITY_SIZE = uint3(64u, 36u, 32u);
static const float HAZE_VISIBILITY_NEAR = 0.5f;
static const float HAZE_VISIBILITY_FAR = 256.0f;
// ln(far / near) / slices.
static const float HAZE_VISIBILITY_LOG_STEP = 0.194947645f;

// AIR humidity H0: the light R is a share of (render units, per channel): the unoccluded sky's mean radiance, but never below a floor, so
// that a black or missing sky still gives a finite R. Render units are pre-exposed to the scene's reference EV, so with a black sky R stays
// within half precision for light up to about 6 units (a lit room at the reference exposure is far below that).
static const float HAZE_LIGHT_REFERENCE_FLOOR = 1.0e-4f;

float3 HazeLightReference(float3 environmentRadiance)
{
    return max(environmentRadiance, HAZE_LIGHT_REFERENCE_FLOOR);
}

// The slice coordinate (slices) of a distance: k at the near end of slice k.
float HazeVisibilitySlice(float distance)
{
    return log(max(distance, HAZE_VISIBILITY_NEAR) / HAZE_VISIBILITY_NEAR) / HAZE_VISIBILITY_LOG_STEP;
}

float HazeVisibilityDistance(float slice)
{
    return HAZE_VISIBILITY_NEAR * exp(slice * HAZE_VISIBILITY_LOG_STEP);
}

// One half of the volume (0: the means, 1: the slices' own values) at (uv, slice coordinate / slices), kept between the half's outer texel
// centres so that neither the halves mix nor a wrapping sampler wraps.
float4 HazeVisibilitySample(uint volumeIndex, SamplerState linearSampler, float3 coordinate, float half)
{
    Texture3D<float4> volume = ResourceDescriptorHeap[NonUniformResourceIndex(volumeIndex)];
    const float3 margin = 0.5f / float3(HAZE_VISIBILITY_SIZE);
    coordinate = clamp(coordinate, margin, 1.0f - margin);
    coordinate.z = 0.5f * (coordinate.z + half);
    return volume.SampleLevel(linearSampler, coordinate, 0.0f);
}

// The mean (R, sun visibility) from the camera to a distance of at most HAZE_VISIBILITY_FAR.
float4 HazeVisibilityMean(uint volumeIndex, SamplerState linearSampler, float2 uv, float distance)
{
    // Texel k's centre stands for the slice's far end, slice coordinate k + 1.
    return HazeVisibilitySample(volumeIndex, linearSampler, float3(uv, (HazeVisibilitySlice(distance) - 0.5f) / float(HAZE_VISIBILITY_SIZE.z)), 0.0f);
}

// (R, sun visibility) of the air at a distance.
float4 HazeVisibilityAt(uint volumeIndex, SamplerState linearSampler, float2 uv, float distance)
{
    if(distance >= HAZE_VISIBILITY_FAR)
    {
        return float4(1.0f, 1.0f, 1.0f, 1.0f);
    }

    return HazeVisibilitySample(volumeIndex, linearSampler, float3(uv, HazeVisibilitySlice(distance) / float(HAZE_VISIBILITY_SIZE.z)), 1.0f);
}

// One value of the aerial-perspective atlas (SkyAtmosphere.hlsl CSAerialPerspective) at a distance (km): rgb the in-scattered light and
// a the transmittance (skyPart false), or rgb the part of that light that the sky, not the sun or moon, scattered in (skyPart true).
float4 SkyAerialSample(Texture2D<float4> atlas, SamplerState linearClamp, float2 uv, float distance, float maxDistance, uint slices,
    uint tiles, bool skyPart)
{
    // Slice k ends at maxDistance ((k + 1) / slices)^2; before the first slice, blend from nothing.
    const float position = sqrt(saturate(distance / maxDistance)) * float(slices) - 1.0f;
    const float2 inside = clamp(uv * float(tiles), 0.5f, float(tiles) - 0.5f) + float2(0.0f, skyPart ? float(tiles) : 0.0f);
    const float2 scale = 1.0f / float2(float(slices * tiles), float(2u * tiles));
    const uint lower = min(uint(max(position, 0.0f)), slices - 1u);
    const float4 first = atlas.SampleLevel(linearClamp, float2(float(lower * tiles) + inside.x, inside.y) * scale, 0.0f);

    if(position < 0.0f)
    {
        return lerp(float4(0.0f, 0.0f, 0.0f, 1.0f), first, saturate(position + 1.0f));
    }

    const uint upper = min(lower + 1u, slices - 1u);
    return lerp(first, atlas.SampleLevel(linearClamp, float2(float(upper * tiles) + inside.x, inside.y) * scale, 0.0f), frac(position));
}

// The aerial perspective to a distance (km), with the light that reaches the air of the first HAZE_VISIBILITY_FAR metres in place of open
// air's: the sky's part times the mean R, the sun's times its mean visibility. volumeIndex 0xFFFFFFFF: all open.
float4 SkyAerialVisible(Texture2D<float4> atlas, uint volumeIndex, SamplerState linearClamp, float2 uv, float distance, float maxDistance,
    uint slices, uint tiles)
{
    float4 value = SkyAerialSample(atlas, linearClamp, uv, distance, maxDistance, slices, tiles, false);

    if(volumeIndex != 0xFFFFFFFFu)
    {
        const float reach = min(distance, HAZE_VISIBILITY_FAR / 1000.0f);
        // Negative where the air gets more light than under the open sky.
        const float4 hidden = 1.0f - HazeVisibilityMean(volumeIndex, linearClamp, uv, reach * 1000.0f);

        if(any(abs(hidden) > 0.001f))
        {
            const float3 total = reach < distance ?
                SkyAerialSample(atlas, linearClamp, uv, reach, maxDistance, slices, tiles, false).rgb : value.rgb;
            const float3 sky = SkyAerialSample(atlas, linearClamp, uv, reach, maxDistance, slices, tiles, true).rgb;
            value.rgb = max(value.rgb - max(total - sky, 0.0f) * hidden.a - sky * hidden.rgb, 0.0f);
        }
    }

    return value;
}

#endif
