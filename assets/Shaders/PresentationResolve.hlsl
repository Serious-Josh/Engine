// UPSCALING.2C diagnostic presentation resolve: render-resolution scene to output resolution, recorded only while the
// render extent differs from the output extent. Not an upscaler: it exists so the unchanged tone mapping, selection
// outline and Editor overlays can run at the output extent, and the future DLSS evaluation replaces it.
//   colour  linear HDR, bilinear (clamped at the edges), before tone mapping
//   mask    selection mask, nearest render pixel (a coverage value, never blended)
//   depth   scene depth of the nearest render pixel, carried to this output pixel's centre along that pixel's own surface
//           (written through SV_Depth). NDC depth is linear in screen space on a plane, so a planar surface gets its
//           exact depth and coplanar overlays (the grid on a floor) keep testing equal. Each axis uses the smaller
//           one-sided difference, which never steps across a silhouette onto another surface or the sky.
// Output pixel p maps to render UV (p + 0.5) / output: pixel centres align, so odd extents need no special case.
//
// UPSCALING.3C.3 jitter: under camera jitter the sample of render texel k lies at k + 0.5 + jitter (render pixels, x
// right, y down; Renderer CameraJitterStatus), while the Editor overlays drawn on the result use the unjittered camera.
// Mask and depth therefore take the texel whose sample is nearest the output pixel's unjittered position and
// extrapolate depth from that sample's true position, so overlay depth tests and outlines no longer follow the jitter
// phase. With jitter 0 every expression reduces to the unjittered one.

#include "PathTraceSharcDiagnosticConfig.hlsli"

struct PresentationResolveConstants
{
    uint sceneColorIndex;
    uint depthIndex;
    uint selectionMaskIndex;
    uint renderWidth;
    uint renderHeight;
    uint outputWidth;
    uint outputHeight;
    float jitterX;
    float jitterY;
};

ConstantBuffer<PresentationResolveConstants> resolveConstants : register(b0);

SamplerState linearClamp : register(s0);

struct VSOutput
{
    float4 position : SV_POSITION;
};

VSOutput VSMain(uint vertexID : SV_VertexID)
{
    VSOutput output;

    float2 position;

    if(vertexID == 0)
    {
        position = float2(-1.0f, -1.0f);
    }
    else if(vertexID == 1)
    {
        position = float2(-1.0f, 3.0f);
    }
    else
    {
        position = float2(3.0f, -1.0f);
    }

    output.position = float4(position, 0.0f, 1.0f);

    return output;
}


// Depth change per render pixel along axis at pixel: the smaller of the two one-sided differences whose neighbour is a
// surface (0 when neither is). At the image border the missing side is skipped.
float SurfaceSlope(Texture2D<float> depthTexture, uint2 pixel, int2 axis, uint2 lastPixel, float depth)
{
    float slope = 0.0f;
    float magnitude = 1.0e30f;
    const int2 sides[2] = {axis, -axis};

    for(uint side = 0; side < 2; ++side)
    {
        const int2 neighbour = int2(pixel) + sides[side];

        if(any(neighbour < 0) || any(neighbour > int2(lastPixel)))
        {
            continue;
        }

        const float neighbourDepth = depthTexture.Load(int3(neighbour, 0));

        if(neighbourDepth >= 1.0f)
        {
            continue;
        }

        // Per +axis pixel.
        const float difference = side == 0 ? neighbourDepth - depth : depth - neighbourDepth;

        if(abs(difference) < magnitude)
        {
            magnitude = abs(difference);
            slope = difference;
        }
    }

    return slope;
}

struct PSOutput
{
    float4 color : SV_Target0;
    float selectionMask : SV_Target1;
    float depth : SV_Depth;
};

// The render texel whose (jittered) sample is nearest the output pixel's centre.
uint2 NearestRenderPixel(uint2 outputPixel, out float2 samplePosition)
{
    const float2 outputSize = float2(resolveConstants.outputWidth, resolveConstants.outputHeight);
    const float2 renderSize = float2(resolveConstants.renderWidth, resolveConstants.renderHeight);
    const uint2 lastRenderPixel = uint2(resolveConstants.renderWidth - 1u, resolveConstants.renderHeight - 1u);
    // The output pixel's centre relative to the render texels' sample grid.
    samplePosition = (float2(outputPixel) + 0.5f) / outputSize * renderSize -
        float2(resolveConstants.jitterX, resolveConstants.jitterY);
    return min(uint2(max(samplePosition, 0.0f)), lastRenderPixel);
}

float ResolvedDepth(uint2 renderPixel, float2 samplePosition)
{
    Texture2D<float> depthTexture = ResourceDescriptorHeap[resolveConstants.depthIndex];
    const uint2 lastRenderPixel = uint2(resolveConstants.renderWidth - 1u, resolveConstants.renderHeight - 1u);
    const float depth = depthTexture.Load(int3(renderPixel, 0));

    // The sky (depth 1) has no surface to follow.
    if(depth >= 1.0f)
    {
        return depth;
    }

    // Offset of the output pixel centre from the render texel's sample, in render pixels (|offset| <= 0.5 + rounding).
    const float2 offset = samplePosition - (float2(renderPixel) + 0.5f);
    return saturate(depth + offset.x * SurfaceSlope(depthTexture, renderPixel, int2(1, 0), lastRenderPixel, depth) +
        offset.y * SurfaceSlope(depthTexture, renderPixel, int2(0, 1), lastRenderPixel, depth));
}

struct OverlayHistoryConstants
{
    // RWTexture2D<float2>: the depth kept for each output pixel, and (PackHistory) how far from the pixel's centre it was
    // sampled and for how many frames in a row it has not been seen.
    uint historyIndex;
    // 0 while the camera moves: the history is for another view.
    uint historyValid;
    // A kept depth is dropped after this many frames without it. Thin geometry is hit in only some jitter phases.
    uint allowedMisses;
};

ConstantBuffer<OverlayHistoryConstants> overlayHistory : register(b1);

float PackHistory(float distanceSquared, uint misses)
{
    return distanceSquared + float(misses);
}

// Whether any render pixel around this one shows about this depth.
bool DepthSeenNear(uint2 renderPixel, float depth)
{
    // Relative to the distance from the far plane, since depth values crowd together there.
    static const float Tolerance = 0.002f;
    Texture2D<float> depthTexture = ResourceDescriptorHeap[resolveConstants.depthIndex];
    const int2 lastRenderPixel = int2(resolveConstants.renderWidth - 1u, resolveConstants.renderHeight - 1u);
    float nearest = 1.0f;
    float farthest = 0.0f;

    for(int y = -1; y <= 1; ++y)
    {
        for(int x = -1; x <= 1; ++x)
        {
            const float neighbour = depthTexture.Load(int3(clamp(int2(renderPixel) + int2(x, y), 0, lastRenderPixel), 0));
            nearest = min(nearest, neighbour);
            farthest = max(farthest, neighbour);
        }
    }

    const float fromFar = 1.0f - depth;
    return fromFar <= (1.0f - nearest) * (1.0f + Tolerance) && fromFar >= (1.0f - farthest) * (1.0f - Tolerance);
}

// Depth alone, for the Editor overlays. Under a still camera each pixel keeps the sample nearest its centre out of all the
// jitter phases, so the overlays' occlusion does not flicker from phase to phase.
float PSDepth(VSOutput input) : SV_Depth
{
    const uint2 outputPixel = uint2(input.position.xy);
    float2 samplePosition;
    const uint2 renderPixel = NearestRenderPixel(outputPixel, samplePosition);
    const float depth = ResolvedDepth(renderPixel, samplePosition);
    const float2 offset = samplePosition - (float2(renderPixel) + 0.5f);
    // In steps that survive packing exactly, or a kept sample could lose to itself.
    const float distanceSquared = floor(min(dot(offset, offset), 0.99f) * 1024.0f) / 1024.0f;

    RWTexture2D<float2> history = ResourceDescriptorHeap[overlayHistory.historyIndex];

    if(overlayHistory.historyValid != 0u)
    {
        const float2 kept = history[outputPixel];
        const uint misses = DepthSeenNear(renderPixel, kept.x) ? 0u : uint(kept.y) + 1u;

        if(frac(kept.y) <= distanceSquared && misses <= overlayHistory.allowedMisses)
        {
            history[outputPixel] = float2(kept.x, PackHistory(frac(kept.y), misses));
            return kept.x;
        }
    }

    history[outputPixel] = float2(depth, PackHistory(distanceSquared, 0u));
    return depth;
}

PSOutput PSMain(VSOutput input)
{
    Texture2D<float4> sceneColor = ResourceDescriptorHeap[resolveConstants.sceneColorIndex];
    Texture2D<float> selectionMask = ResourceDescriptorHeap[resolveConstants.selectionMaskIndex];

    const uint2 outputPixel = uint2(input.position.xy);
    const float2 uv = (float2(outputPixel) + 0.5f) / float2(resolveConstants.outputWidth, resolveConstants.outputHeight);
    float2 samplePosition;
    const uint2 renderPixel = NearestRenderPixel(outputPixel, samplePosition);

    PSOutput output;
    output.color = sceneColor.SampleLevel(linearClamp, uv, 0.0f);
    output.selectionMask = selectionMask.Load(int3(renderPixel, 0));
    output.depth = ResolvedDepth(renderPixel, samplePosition);
    return output;
}

#if PATH_TRACE_SHARC_SPATIAL_DIAGNOSTIC != 0
// Same depth/mask/overlay mapping as the existing resolve, but categorical RGB is never linearly filtered.
PSOutput PSSharcDiagnostic(VSOutput input)
{
    PSOutput output = PSMain(input);
    Texture2D<float4> sceneColor = ResourceDescriptorHeap[resolveConstants.sceneColorIndex];
    float2 uv = input.position.xy / float2(resolveConstants.outputWidth, resolveConstants.outputHeight);
    float2 samplePosition = uv * float2(resolveConstants.renderWidth, resolveConstants.renderHeight) -
        float2(resolveConstants.jitterX, resolveConstants.jitterY);
    uint2 lastPixel = uint2(resolveConstants.renderWidth - 1u, resolveConstants.renderHeight - 1u);
    uint2 renderPixel = min(uint2(max(samplePosition, 0.0f)), lastPixel);
    output.color = sceneColor.Load(int3(renderPixel, 0));
    return output;
}
#endif
