#ifndef ENGINE_HAZE_VISIBILITY
#define ENGINE_HAZE_VISIBILITY

// Daylight haze blocked by rooms (build/haze-indoor/DESIGN.md): how much of the sky's and the sun's light reaches the air along each
// view ray, as a camera-aligned froxel volume (HazeVisibility.hlsl builds it, HazeVisibilityPass.h mirrors these constants). Slice k
// covers the camera distances [near exp(k s), near exp((k + 1) s)) metres with s = ln(far / near) / slices; slice 0 also covers the air
// before it. A texel holds (sky, sun) weights, 1 in open air:
//   xy the extinction-weighted mean from the camera to the slice's far end, zw the weights in the slice itself.
// Beyond the far distance air counts as open.
static const uint3 HAZE_VISIBILITY_SIZE = uint3(64u, 36u, 32u);
static const float HAZE_VISIBILITY_NEAR = 0.5f;
static const float HAZE_VISIBILITY_FAR = 256.0f;
// ln(far / near) / slices.
static const float HAZE_VISIBILITY_LOG_STEP = 0.194947645f;

// The slice coordinate (slices) of a distance: k at the near end of slice k.
float HazeVisibilitySlice(float distance)
{
    return log(max(distance, HAZE_VISIBILITY_NEAR) / HAZE_VISIBILITY_NEAR) / HAZE_VISIBILITY_LOG_STEP;
}

float HazeVisibilityDistance(float slice)
{
    return HAZE_VISIBILITY_NEAR * exp(slice * HAZE_VISIBILITY_LOG_STEP);
}

// The volume at (uv, slice coordinate / slices), kept between the outer texel centres so that a wrapping sampler clamps too.
float4 HazeVisibilitySample(uint volumeIndex, SamplerState linearSampler, float3 coordinate)
{
    Texture3D<float4> volume = ResourceDescriptorHeap[NonUniformResourceIndex(volumeIndex)];
    const float3 margin = 0.5f / float3(HAZE_VISIBILITY_SIZE);
    return volume.SampleLevel(linearSampler, clamp(coordinate, margin, 1.0f - margin), 0.0f);
}

// The mean (sky, sun) weights from the camera to a distance of at most HAZE_VISIBILITY_FAR.
float2 HazeVisibilityMean(uint volumeIndex, SamplerState linearSampler, float2 uv, float distance)
{
    // Texel k's centre stands for the slice's far end, slice coordinate k + 1.
    return HazeVisibilitySample(volumeIndex, linearSampler, float3(uv, (HazeVisibilitySlice(distance) - 0.5f) / float(HAZE_VISIBILITY_SIZE.z))).xy;
}

// The (sky, sun) weights of the air at a distance.
float2 HazeVisibilityAt(uint volumeIndex, SamplerState linearSampler, float2 uv, float distance)
{
    if(distance >= HAZE_VISIBILITY_FAR)
    {
        return float2(1.0f, 1.0f);
    }

    return HazeVisibilitySample(volumeIndex, linearSampler, float3(uv, HazeVisibilitySlice(distance) / float(HAZE_VISIBILITY_SIZE.z))).zw;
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

// The aerial perspective to a distance (km), without the light that rooms block: what the blocked air of the first HAZE_VISIBILITY_FAR
// metres would have scattered in is taken away, the sky's and the sun's part each by its own weight. volumeIndex 0xFFFFFFFF: all open.
float4 SkyAerialVisible(Texture2D<float4> atlas, uint volumeIndex, SamplerState linearClamp, float2 uv, float distance, float maxDistance,
    uint slices, uint tiles)
{
    float4 value = SkyAerialSample(atlas, linearClamp, uv, distance, maxDistance, slices, tiles, false);

    if(volumeIndex != 0xFFFFFFFFu)
    {
        const float reach = min(distance, HAZE_VISIBILITY_FAR / 1000.0f);
        const float2 hidden = 1.0f - HazeVisibilityMean(volumeIndex, linearClamp, uv, reach * 1000.0f);

        if(any(hidden > 0.001f))
        {
            const float3 total = reach < distance ?
                SkyAerialSample(atlas, linearClamp, uv, reach, maxDistance, slices, tiles, false).rgb : value.rgb;
            const float3 sky = SkyAerialSample(atlas, linearClamp, uv, reach, maxDistance, slices, tiles, true).rgb;
            value.rgb = max(value.rgb - max(total - sky, 0.0f) * hidden.y - sky * hidden.x, 0.0f);
        }
    }

    return value;
}

#endif
