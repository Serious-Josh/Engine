// Post processing PP4 (build/postfx/Post_Processing_Design.md §8, D1, D2): depth of field at the output extent, before motion blur
// and the exposure meter, on HDR values (bright out-of-focus points become bokeh before bloom).
//
// Circle of confusion (signed radius in output pixels; negative in front of the focus plane): the physical thin lens (sensor,
// focal length from the vertical field of view, the camera's f-number, focus distance) or the artist ranges; both as
// DepthOfFieldMath.h. Autofocus takes the focus from a small depth probe at the image centre, smoothed over time (CSFocus).
//
//   CSFocus      1 group: the autofocus distance (a persistent 1x1 texture), eased toward the centre probe.
//   CSCoc        per output pixel: the signed CoC radius (R16F); per 16x16 tile the largest near and far radii.
//   CSDilate     per tile: the largest near and far radii of the tiles within reach (a blur reaches up to the maximum radius).
//   CSDownsample per half-resolution pixel: the 2x2 color average, near radius (largest) and far radius (smallest: edges of
//                sharp objects stay sharp), in half-resolution pixels.
//   CSGather     per half-resolution pixel: a ring kernel shaped by the aperture's blades over the tile's reach. Far field: samples
//                behind the focus whose blur covers the pixel (scatter-as-gather, weighted 1 / area so a point's energy spreads
//                over its disc). Near field: samples in front whose blur covers the pixel, with the share of the pixel they
//                cover (alpha), so the near blur spreads over the sharp layer.
//   CSComposite  per output pixel: the sharp image, the far field faded in from 1 output pixel of CoC, the near field over it.
//                Pixels with no blur (in focus, no near field over them) are copied exactly.

#include "SceneDepth.hlsli"

#define DOF_TILE 16

struct DepthOfFieldConstants
{
    uint colorIndex;            // the image (output extent)
    uint depthIndex;            // presented depth (output extent, reversed)
    uint cocIndex;              // signed CoC radius (output extent; RW in CSCoc)
    uint tileIndex;             // per-tile (near, far) largest radius (RW in CSCoc)

    uint dilatedIndex;          // per-tile radii after the neighbourhood (RW in CSDilate)
    uint halfColorIndex;        // half-resolution color (RW in CSDownsample)
    uint halfCocIndex;          // half-resolution (near, far) radius in half pixels (RW in CSDownsample)
    uint farIndex;              // half-resolution far field (rgb, weight) (RW in CSGather)

    uint nearIndex;             // half-resolution near field (rgb, alpha) (RW in CSGather)
    uint outputIndex;           // the result (UAV)
    uint focusIndex;            // the autofocus distance (1x1; RW in CSFocus)
    uint mode;                  // 0 physical lens, 1 artist ranges

    float2 outputSize;
    float2 halfSize;

    float nearPlane;
    float farPlane;
    float focusDistance;        // manual focus (metres), and autofocus's start
    uint autofocus;             // 1: read focusIndex

    // Physical: focal length (m), f-number, sensor height (m).
    float focal;
    float fNumber;
    float sensorHeight;
    float maximumRadius;        // output pixels

    // Artist ranges (metres) and their full radius (output pixels).
    float nearBlurEnd;
    float nearSharpStart;
    float farSharpEnd;
    float farBlurStart;

    float artistRadius;
    uint bladeCount;            // 0: a round aperture
    float bladeRotation;        // radians
    uint ringCount;             // least rings of the gather (8k samples on ring k)

    uint2 tileCount;
    uint tileReach;             // tiles searched in each direction by CSDilate
    float focusBlend;           // autofocus: the share of the way to the probe this frame (1: jump)
};

ConstantBuffer<DepthOfFieldConstants> constants : register(b0);
SamplerState linearClamp : register(s0);

static const float Pi = 3.14159265f;

float FocusDistance()
{
    if(constants.autofocus != 0u)
    {
        Texture2D<float> focus = ResourceDescriptorHeap[constants.focusIndex];
        return focus.Load(int3(0, 0, 0));
    }

    return constants.focusDistance;
}

// The signed CoC radius (output pixels) of a point `distance` metres away (DepthOfFieldMath.h).
float CocRadius(float distance, float focus)
{
    float radius;

    if(constants.mode == 0u)
    {
        const float focal = constants.focal;
        const float s = max(focus, focal * 1.001f);
        const float scale = focal * focal / (constants.fNumber * (s - focal));
        radius = 0.5f * scale * (1.0f - s / max(distance, 1e-4f)) / constants.sensorHeight * constants.outputSize.y;
    }
    else
    {
        const float nearRamp = saturate((constants.nearSharpStart - distance) / max(constants.nearSharpStart - constants.nearBlurEnd, 1e-4f));
        const float farRamp = saturate((distance - constants.farSharpEnd) / max(constants.farBlurStart - constants.farSharpEnd, 1e-4f));
        radius = constants.artistRadius * (farRamp - nearRamp);
    }

    return clamp(radius, -constants.maximumRadius, constants.maximumRadius);
}

float PixelDistance(uint2 pixel, Texture2D<float> depth)
{
    const float value = depth.Load(int3(pixel, 0));
    return SceneDepthIsSurface(value) ? SceneDepthToViewZ(value, constants.nearPlane, constants.farPlane) : constants.farPlane;
}

// ---------------------------------------------------------------------------------------------------------------------------------
// Autofocus: a 16x16 probe over the centre 4% of the image height; the nearest quarter of the surface distances (the subject in
// front, not the background through a gap) averaged; eased exponentially.

groupshared float probeDistance[256];
groupshared float probeSum[256];

[numthreads(16, 16, 1)]
void CSFocus(uint3 thread : SV_GroupThreadID)
{
    Texture2D<float> depth = ResourceDescriptorHeap[constants.depthIndex];
    RWTexture2D<float> focus = ResourceDescriptorHeap[constants.focusIndex];
    const uint index = thread.y * 16u + thread.x;
    const float span = 0.04f * constants.outputSize.y;
    const float2 position = 0.5f * constants.outputSize + (float2(thread.xy) - 7.5f) / 15.0f * span;
    probeDistance[index] = PixelDistance(uint2(clamp(position, 0.0f, constants.outputSize - 1.0f)), depth);
    GroupMemoryBarrierWithGroupSync();

    // The 64 nearest of 256: each thread ranks its own sample (ties by index), the nearest quarter is summed in parallel.
    const float own = probeDistance[index];
    uint rank = 0u;

    for(uint j = 0u; j < 256u; ++j)
    {
        const float other = probeDistance[j];
        rank += (other < own || (other == own && j < index)) ? 1u : 0u;
    }

    probeSum[index] = rank < 64u ? own : 0.0f;
    GroupMemoryBarrierWithGroupSync();

    [unroll]
    for(uint stride = 128u; stride > 0u; stride >>= 1u)
    {
        if(index < stride)
        {
            probeSum[index] += probeSum[index + stride];
        }

        GroupMemoryBarrierWithGroupSync();
    }

    if(index == 0u)
    {
        const float target = probeSum[0] / 64.0f;
        const float previous = focus[uint2(0, 0)];
        const bool valid = previous > 0.0f && previous == previous;
        focus[uint2(0, 0)] = valid ? lerp(previous, target, constants.focusBlend) : target;
    }
}

// ---------------------------------------------------------------------------------------------------------------------------------

groupshared float tileNear[256];
groupshared float tileFar[256];

[numthreads(DOF_TILE, DOF_TILE, 1)]
void CSCoc(uint3 pixel : SV_DispatchThreadID, uint3 thread : SV_GroupThreadID, uint3 group : SV_GroupID)
{
    Texture2D<float> depth = ResourceDescriptorHeap[constants.depthIndex];
    RWTexture2D<float> coc = ResourceDescriptorHeap[constants.cocIndex];
    RWTexture2D<float2> tiles = ResourceDescriptorHeap[constants.tileIndex];
    const bool inside = all(pixel.xy < uint2(constants.outputSize));
    float radius = 0.0f;

    if(inside)
    {
        radius = CocRadius(PixelDistance(pixel.xy, depth), FocusDistance());
        coc[pixel.xy] = radius;
    }

    const uint index = thread.y * DOF_TILE + thread.x;
    tileNear[index] = max(-radius, 0.0f);
    tileFar[index] = max(radius, 0.0f);
    GroupMemoryBarrierWithGroupSync();

    [unroll]
    for(uint stride = 128u; stride > 0u; stride >>= 1u)
    {
        if(index < stride)
        {
            tileNear[index] = max(tileNear[index], tileNear[index + stride]);
            tileFar[index] = max(tileFar[index], tileFar[index + stride]);
        }

        GroupMemoryBarrierWithGroupSync();
    }

    if(index == 0u)
    {
        tiles[group.xy] = float2(tileNear[0], tileFar[0]);
    }
}

[numthreads(8, 8, 1)]
void CSDilate(uint3 tile : SV_DispatchThreadID)
{
    if(any(tile.xy >= constants.tileCount))
    {
        return;
    }

    Texture2D<float2> tiles = ResourceDescriptorHeap[constants.tileIndex];
    RWTexture2D<float2> dilated = ResourceDescriptorHeap[constants.dilatedIndex];
    const int reach = int(constants.tileReach);
    float2 largest = 0.0f;

    for(int y = -reach; y <= reach; ++y)
    {
        for(int x = -reach; x <= reach; ++x)
        {
            const int2 other = int2(tile.xy) + int2(x, y);

            if(any(other < 0) || any(other >= int2(constants.tileCount)))
            {
                continue;
            }

            const float2 radii = tiles.Load(int3(other, 0));
            // A neighbour's blur reaches this tile only when it is longer than the gap between them (in pixels).
            const float gap = max(float(max(abs(x), abs(y))) - 1.0f, 0.0f) * DOF_TILE;
            largest = max(largest, radii * step(gap, radii));
        }
    }

    dilated[tile.xy] = largest;
}

[numthreads(8, 8, 1)]
void CSDownsample(uint3 pixel : SV_DispatchThreadID)
{
    if(any(pixel.xy >= uint2(constants.halfSize)))
    {
        return;
    }

    Texture2D<float4> color = ResourceDescriptorHeap[constants.colorIndex];
    Texture2D<float> coc = ResourceDescriptorHeap[constants.cocIndex];
    RWTexture2D<float4> halfColor = ResourceDescriptorHeap[constants.halfColorIndex];
    RWTexture2D<float2> halfCoc = ResourceDescriptorHeap[constants.halfCocIndex];
    const int2 maximum = int2(constants.outputSize) - 1;
    float3 sum = 0.0f;
    float nearRadius = 0.0f;
    float farRadius = constants.maximumRadius;

    [unroll]
    for(uint i = 0u; i < 4u; ++i)
    {
        const int2 source = min(int2(pixel.xy * 2u + uint2(i & 1u, i >> 1u)), maximum);
        sum += color.Load(int3(source, 0)).rgb;
        const float radius = coc.Load(int3(source, 0));
        nearRadius = max(nearRadius, -radius);
        farRadius = min(farRadius, max(radius, 0.0f));
    }

    halfColor[pixel.xy] = float4(sum * 0.25f, 1.0f);
    halfCoc[pixel.xy] = 0.5f * float2(nearRadius, farRadius);
}

// The aperture polygon's radius in direction `angle`, for a polygon of the unit disc's area.
float BladeRadius(float angle)
{
    if(constants.bladeCount < 3u)
    {
        return 1.0f;
    }

    const float sector = 2.0f * Pi / float(constants.bladeCount);
    const float local = angle - constants.bladeRotation;
    const float within = local - sector * floor(local / sector) - 0.5f * sector;
    // Scaled to the disc's area (the f-number sets the pupil's area): a polygon of n blades with corners at radius 1 has area
    // (n / 2) sin(2 pi / n).
    const float areaScale = sqrt(Pi / (0.5f * float(constants.bladeCount) * sin(sector)));
    return areaScale * cos(0.5f * sector) / cos(within);
}

[numthreads(8, 8, 1)]
void CSGather(uint3 pixel : SV_DispatchThreadID)
{
    if(any(pixel.xy >= uint2(constants.halfSize)))
    {
        return;
    }

    Texture2D<float4> halfColor = ResourceDescriptorHeap[constants.halfColorIndex];
    Texture2D<float2> halfCoc = ResourceDescriptorHeap[constants.halfCocIndex];
    Texture2D<float2> dilated = ResourceDescriptorHeap[constants.dilatedIndex];
    RWTexture2D<float4> farField = ResourceDescriptorHeap[constants.farIndex];
    RWTexture2D<float4> nearField = ResourceDescriptorHeap[constants.nearIndex];
    const float4 center = halfColor.Load(int3(pixel.xy, 0));
    const float2 centerCoc = halfCoc.Load(int3(pixel.xy, 0));
    const uint2 tile = min(pixel.xy * 2u / DOF_TILE, constants.tileCount - 1u);
    // The reach of this tile's blurs, in half-resolution pixels.
    const float2 reach = 0.5f * dilated.Load(int3(tile, 0));
    const float radius = max(reach.x, reach.y);

    if(radius < 0.5f)
    {
        farField[pixel.xy] = float4(center.rgb, 0.0f);
        nearField[pixel.xy] = 0.0f;
        return;
    }

    const int2 maximum = int2(constants.halfSize) - 1;
    // Ring k of K sits at radius (k - 1/2) R / K with 8k samples, so each sample stands for an equal share of its annulus
    // [(k - 1) R / K, k R / K]: area pi (k - 1/2) (R / K)^2 / (4 k). A covering sample of blur radius r adds its area / (pi r^2)
    // (the share of its light that lands on this pixel); the near weights then sum to the share of this pixel the near blurs cover.
    float4 farSum = 0.0f;
    float4 nearSum = 0.0f;
    // At least the quality's rings, more for large blurs (rings at most 2 half-resolution pixels apart, up to 2 more than the quality's
    // count), so a large bokeh's edge is not built from a few coarse rings. The rings shift by up to a quarter step per pixel
    // (interleaved gradient noise) so their radii never line up into visible concentric edges.
    const uint rings = clamp(uint(ceil(radius / 2.0f)), constants.ringCount, constants.ringCount + 2u);
    const float ringStep = radius / float(rings);
    const float ringShift = 0.5f * (frac(52.9829189f * frac(dot(float2(pixel.xy), float2(0.06711056f, 0.00583715f)))) - 0.5f);
    // Near centres: the background behind them (seen through their blurred edge) comes from the far samples around them.
    const bool centerNear = centerCoc.x >= 0.5f;

    for(uint ring = 1u; ring <= rings; ++ring)
    {
        const float distance = (float(ring) - 0.5f + ringShift) * ringStep;
        const uint count = 8u * ring;
        const float area = Pi * (float(ring) - 0.5f) * ringStep * ringStep / (4.0f * float(ring));
        // Alternate rings start half a step apart (no radial lines).
        const float offset = (ring & 1u) != 0u ? 0.5f : 0.0f;

        for(uint index = 0u; index < count; ++index)
        {
            const float angle = 2.0f * Pi * (float(index) + offset) / float(count);
            const float2 direction = float2(cos(angle), sin(angle)) * BladeRadius(angle);
            const int2 source = clamp(int2(round(float2(pixel.xy) + direction * distance)), 0, maximum);
            const float3 color = halfColor.Load(int3(source, 0)).rgb;
            const float2 sampleCoc = halfCoc.Load(int3(source, 0));

            // Far: the sample's blur (behind the focus plane) covers this pixel. A farther, blurrier surface never spreads over a
            // nearer, sharper far surface (it is hidden behind it): the coverage reaches no further than the centre's own radius.
            // Behind a near centre, any far sample within reach estimates the background its blurred edge lets through (an
            // average: the near blur, not the background's own, sets how far that is). A sample behind a far centre is background
            // seen past the centre's surface: its share is the centre's disc's.
            const float farRadius = sampleCoc.y;
            const float farLimit = centerNear ? radius : min(farRadius, centerCoc.y);
            const float farCover = saturate((farLimit - distance) / ringStep + 0.5f) * step(0.5f, farRadius);
            const float farNormal = centerNear ? radius : farLimit;
            farSum += float4(color, 1.0f) * (farCover * area / (Pi * max(farNormal * farNormal, 0.25f)));

            // Near: the sample's blur (in front) covers this pixel. Coverage is the share of the sample's annulus (one ring step
            // wide) inside the blur radius, so the disc's edge does not snap to the rings.
            const float nearRadius = sampleCoc.x;
            const float nearCover = saturate((nearRadius - distance) / ringStep + 0.5f) * step(0.5f, nearRadius);
            nearSum += float4(color, 1.0f) * (nearCover * area / (Pi * max(nearRadius * nearRadius, 0.25f)));
        }
    }

    farField[pixel.xy] = farSum.w > 0.0f ? float4(farSum.rgb / farSum.w, 1.0f) : float4(center.rgb, 0.0f);
    nearField[pixel.xy] = nearSum.w > 0.0f ? float4(nearSum.rgb / nearSum.w, saturate(nearSum.w)) : 0.0f;
}

[numthreads(16, 16, 1)]
void CSComposite(uint3 pixel : SV_DispatchThreadID)
{
    if(any(pixel.xy >= uint2(constants.outputSize)))
    {
        return;
    }

    Texture2D<float4> color = ResourceDescriptorHeap[constants.colorIndex];
    Texture2D<float> coc = ResourceDescriptorHeap[constants.cocIndex];
    Texture2D<float2> dilated = ResourceDescriptorHeap[constants.dilatedIndex];
    Texture2D<float4> farField = ResourceDescriptorHeap[constants.farIndex];
    Texture2D<float4> nearField = ResourceDescriptorHeap[constants.nearIndex];
    RWTexture2D<float4> output = ResourceDescriptorHeap[constants.outputIndex];
    const float4 sharp = color.Load(int3(pixel.xy, 0));
    const float2 reach = dilated.Load(int3(pixel.xy / DOF_TILE, 0));

    // Tiles no blur reaches: an exact copy.
    if(max(reach.x, reach.y) < 1.0f)
    {
        output[pixel.xy] = sharp;
        return;
    }

    const float2 uv = (float2(pixel.xy) + 0.5f) / constants.outputSize;
    const float radius = coc.Load(int3(pixel.xy, 0));
    float3 result = sharp.rgb;
    // The far field from 1 output pixel of blur (full at 2); the half-resolution image only where the blur hides its softness.
    const float farBlend = saturate(radius - 1.0f);

    const float4 far = farField.SampleLevel(linearClamp, uv, 0.0f);
    // A blurred near pixel shows the background behind it through its edge: the far field gathered around it.
    const float behindBlend = saturate(-radius - 1.0f);
    result = lerp(result, far.rgb, max(farBlend, behindBlend) * saturate(far.w * 4.0f));

    const float4 near = nearField.SampleLevel(linearClamp, uv, 0.0f);
    // A near alpha below a few percent of a pixel is the gather's noise floor: none.
    const float nearAlpha = saturate((near.a - 0.02f) / 0.98f);
    result = lerp(result, near.rgb, nearAlpha);
    output[pixel.xy] = float4(result, sharp.a);
}
