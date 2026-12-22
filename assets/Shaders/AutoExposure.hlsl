// Photographic and automatic exposure (Physical Lighting & Exposure, Checkpoint 2; CameraExposure.h). Reads the HDR
// scene color only: lighting, accumulation, SHARC and denoiser inputs never see exposure. Every lighting mode meters the tone
// mapper's input (denoised, upscaled, with fog, clouds and glass), one pixel of every 2 x 2 (FLAG_QUARTER). A frame that snaps
// first meters the render-extent color before DLSS too, for DLSS / Ray Reconstruction.
//
// CSClear:     zeroes the histogram and the state (once, after creation).
// CSHistogram: 256-bin histogram of per-pixel physical EV100, log2(L_phys * 100 / K), over [meteringMin, meteringMax].
//              L_phys = Rec.709 luminance of the GPU value / S, S = (0.18 * 100 / K) * 2^-EV_ref, so pre-scaled values
//              are never taken as nits. Pixels with a non-finite channel or negative luminance are counted as
//              invalid and excluded; black (zero) and darker-than-range pixels fall in bin 0, brighter in bin 255.
// CSAdapt:     averages the bin-centre EV of the valid pixels between the low and high percentiles (the metered
//              EV100), subtracts compensation for the target, adapts exponentially (1 - exp(-rate * dt)) at the
//              brightening rate when the target is lower (brighter image) and the darkening rate otherwise, and
//              stores the effective EV100 and the multiplier 2^(EV_ref - EV_eff). Manual mode stores the CPU's
//              effective EV100. An empty histogram holds the previous exposure (EV_ref before any frame). Reset
//              (first frame, camera cut, scene load) snaps to the target; lock holds the adapted value. Then it
//              clears the histogram for the next frame.
//
// CSDaylightProbe (indoor daylight, 2026-12-19): before CSAdapt, while the sunlight anchor and its "Ease off indoors" are on and
//              a TLAS exists. 64 cosine-weighted rays over the upper hemisphere from the camera (a golden-angle spiral, rotated and
//              re-stratified each frame) and one toward the sun. The share that escapes (no hit within rayLength) is the camera's sky
//              openness, what an upward incident meter sees of the sky dome; the sun ray adds a little (sunBoost). The daylight weight
//              smoothstep(openLow, openHigh, openness + sunBoost * sun), smoothed over daylightSeconds, scales the anchor's weight in
//              CSAdapt: a lamp-lit room under a noon sun meters as itself, the street keeps the anchor. Every instance counts (mask
//              0xFF: glass is a wall), forced opaque (a dense canopy reads partly closed).
//
// State (raw, 12 words): 0 effective EV100, 1 multiplier, 2 target EV100, 3 metered EV100, 4 valid pixels,
// 5 invalid pixels, 6 initialized, 7 the histogram's own EV100 (before the sunlight anchor), 8 the smoothed daylight weight (1 with
// the probe off), 9 the last openness, 10 the last sun visibility, 11 the probe's history valid. Histogram (raw): words 0..255 bins,
// 256 invalid pixels.
//
// Clouds (ns-look, 2026-12-18), metering before DLSS only: the physical sky's clouds are composited later (on Ray Reconstruction frames
// into another target), so that scene color is the cloud-free sky: every overcast metered as a clear day. CSHistogram applies the
// last cloud image to each pixel itself, as the composite does (color x transmittance + light). The image is a frame old, which the
// adaptation hides.

#include "SceneDepth.hlsli"
#include "ColorSpace.hlsli"

struct AutoExposureConstants
{
    uint sceneColorIndex;
    uint histogramIndex;
    uint stateIndex;
    uint width;

    uint height;
    uint mode;     // 0 Manual, 1 Auto (ExposureMode).
    uint flags;    // 1 reset, 2 locked, 4 one pixel of every 2 x 2, the place in it moving each frame.
    float referenceEV100;

    float manualEffectiveEV100;
    float compensation;
    float meteringMinEV100;
    float meteringMaxEV100;

    float lowPercentile;
    float highPercentile;
    float brighteningSpeed;
    float darkeningSpeed;

    float deltaSeconds;
    // Clouds color pass (Josh 21:36Z grey clouds; 22:00Z: anchor to the real light, as open-world games do): the incident-meter
    // EV100 of the sunlit ground-level light (sunny 16), its weight (0 off) and the band below it. The metered value is held
    // within [incident - band, incident]: a frame full of sunlit cloud or snow is exposed as the incident meter says (white stays
    // white), and a darker view (shade, a valley, under the deck) brightens by at most the band.
    float incidentEV100;
    float incidentWeight;
    float incidentBand;
    // Weather-aware exposure (Josh 03:31Z): EV added under thick cloud overhead (a storm reads darker; the clouds' undersides are lit
    // much as a sunny day's, so the metered value alone never says so).
    float incidentDarken;
    // Under thick cloud, the share of the distance below the anchor that stays dark (0: brightened fully to the metered value).
    float incidentHold;
    // The cloud image and its distance (km); 0xFFFFFFFF: no clouds this frame.
    uint cloudIndex;
    uint cloudDepthIndex;

    uint depthIndex;
    // Under a cumulonimbus: EV added where the metered value is near the anchor (its underside about as bright as sunlit cloud), none
    // from 2 EV below it (a dark base needs no more).
    float incidentStorm;
    // Indoor daylight: 1 when CSDaylightProbe ran this frame (CSAdapt then reads its weight), and its smoothing time (seconds).
    uint daylightFlags;
    float daylightSeconds;

    // Camera-relative (the camera at the origin), of the camera the depth was rasterized with.
    row_major float4x4 inverseViewProjection;

    // Indoor daylight probe: the camera in world space (the TLAS's space), the frame (rotates the rays), the direction toward the sun
    // and its weight (0 below the horizon), the openness ramp, the ray length (m) and the sun ray's share.
    float3 cameraPosition;
    uint frameIndex;
    float3 directionToSun;
    float sunAbove;
    float openLow;
    float openHigh;
    float rayLength;
    float sunBoost;
};

ConstantBuffer<AutoExposureConstants> constants : register(b0);

static const uint BIN_COUNT = 256u;
static const uint INVALID_WORD = 256u;
static const uint FLAG_RESET = 1u;
static const uint FLAG_LOCKED = 2u;
static const uint FLAG_QUARTER = 4u;
static const uint STATE_WORDS = 12u;
static const uint DAYLIGHT_PROBE_RAYS = 64u;
// The probe ignores the first 0.3 m (a first-person body or held item around the camera).
static const float DAYLIGHT_PROBE_TMIN = 0.3f;
// log2(100 / K) with K = 12.5, and log2(0.18 * 100 / K) = log2(1.44): the metering and pre-scale constants.
static const float LOG2_METER = 3.0f;
static const float LOG2_PRESCALE = 0.526068811667588f;

groupshared uint sharedBins[BIN_COUNT];
groupshared uint sharedOpenRays;
groupshared uint sharedSunVisible;

RaytracingAccelerationStructure daylightScene : register(t0);

// The scene color with the clouds over it: all of them over the sky, only those in front over geometry (SkyCloudComposite.hlsl's rule,
// at the nearest cloud texel).
float3 ApplyClouds(uint2 pixel, float3 color)
{
    if(constants.cloudIndex == 0xFFFFFFFFu)
    {
        return color;
    }

    Texture2D<float4> clouds = ResourceDescriptorHeap[constants.cloudIndex];
    Texture2D<float> depthTexture = ResourceDescriptorHeap[constants.depthIndex];
    uint cloudWidth;
    uint cloudHeight;
    clouds.GetDimensions(cloudWidth, cloudHeight);
    const float2 uv = (float2(pixel) + 0.5f) / float2(float(constants.width), float(constants.height));
    const int3 texel = int3(min(uint2(uv * float2(float(cloudWidth), float(cloudHeight))), uint2(cloudWidth - 1u, cloudHeight - 1u)), 0);
    const float4 cloud = clouds.Load(texel);

    if(!all(isfinite(cloud)))
    {
        return color;
    }

    const float depth = depthTexture.Load(int3(pixel, 0));
    float inFront = 1.0f;

    if(SceneDepthIsSurface(depth))
    {
        Texture2D<float> cloudDepth = ResourceDescriptorHeap[constants.cloudDepthIndex];
        const float4 world = mul(constants.inverseViewProjection, float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, depth, 1.0f));
        const float distance = length(world.xyz / world.w) / 1000.0f;
        inFront = saturate((distance - cloudDepth.Load(texel)) / (0.05f * distance + 0.02f));
    }

    return color * lerp(1.0f, saturate(cloud.a), inFront) + cloud.rgb * inFront;
}

[numthreads(1, 1, 1)]
void CSClear()
{
    RWByteAddressBuffer histogram = ResourceDescriptorHeap[constants.histogramIndex];
    RWByteAddressBuffer state = ResourceDescriptorHeap[constants.stateIndex];

    for(uint word = 0; word <= INVALID_WORD; ++word)
    {
        histogram.Store(word * 4u, 0u);
    }

    for(uint stateWord = 0; stateWord < STATE_WORDS; ++stateWord)
    {
        state.Store(stateWord * 4u, 0u);
    }
}

[numthreads(16, 16, 1)]
void CSHistogram(uint3 id : SV_DispatchThreadID, uint groupIndex : SV_GroupIndex)
{
    sharedBins[groupIndex] = 0u;
    GroupMemoryBarrierWithGroupSync();
    RWByteAddressBuffer histogram = ResourceDescriptorHeap[constants.histogramIndex];

    const bool quarter = (constants.flags & FLAG_QUARTER) != 0u;
    const uint2 pixel = quarter ? id.xy * 2u + uint2(constants.frameIndex & 1u, (constants.frameIndex >> 1u) & 1u) : id.xy;

    if(pixel.x < constants.width && pixel.y < constants.height)
    {
        Texture2D<float4> sceneColor = ResourceDescriptorHeap[constants.sceneColorIndex];
        float3 color = ApplyClouds(pixel, sceneColor.Load(int3(pixel, 0)).rgb);
        float luminance = dot(color, WorkingLuminanceWeights);

        if(!all(isfinite(color)) || !isfinite(luminance) || luminance < 0.0f)
        {
            histogram.InterlockedAdd(INVALID_WORD * 4u, 1u);
        }
        else
        {
            uint bin = 0u;

            if(luminance > 0.0f)
            {
                float ev = log2(luminance) + constants.referenceEV100 - LOG2_PRESCALE + LOG2_METER;
                float position = (ev - constants.meteringMinEV100) / (constants.meteringMaxEV100 - constants.meteringMinEV100);
                bin = uint(clamp(position * float(BIN_COUNT), 0.0f, float(BIN_COUNT - 1u)));
            }

            InterlockedAdd(sharedBins[bin], 1u);
        }
    }

    GroupMemoryBarrierWithGroupSync();

    if(sharedBins[groupIndex] != 0u)
    {
        histogram.InterlockedAdd(groupIndex * 4u, sharedBins[groupIndex]);
    }
}

[numthreads(64, 1, 1)]
void CSDaylightProbe(uint index : SV_GroupIndex)
{
    if(index == 0u)
    {
        sharedOpenRays = 0u;
        sharedSunVisible = 0u;
    }

    GroupMemoryBarrierWithGroupSync();

    // Cosine-weighted over the upper hemisphere (+y up): sin(theta) = sqrt(u), stratified in u, spread in azimuth by the golden angle;
    // the frame moves both offsets, so the smoothed weight sees many more directions than 64.
    const float frameShift = frac(float(constants.frameIndex % 4096u) * 0.618033989f);
    const float u = (float(index) + frameShift) / float(DAYLIGHT_PROBE_RAYS);
    const float sinTheta = sqrt(u);
    const float phi = float(index) * 2.39996323f + frameShift * 6.28318531f;
    const float3 direction = float3(sinTheta * cos(phi), sqrt(saturate(1.0f - u)), sinTheta * sin(phi));

    RayDesc ray;
    ray.Origin = constants.cameraPosition;
    ray.Direction = direction;
    ray.TMin = DAYLIGHT_PROBE_TMIN;
    ray.TMax = constants.rayLength;
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
    query.TraceRayInline(daylightScene, RAY_FLAG_NONE, 0xFFu, ray);
    query.Proceed();

    if(query.CommittedStatus() == COMMITTED_NOTHING)
    {
        InterlockedAdd(sharedOpenRays, 1u);
    }

    if(index == 0u && constants.sunAbove > 0.0f)
    {
        RayDesc sunRay;
        sunRay.Origin = constants.cameraPosition;
        sunRay.Direction = constants.directionToSun;
        sunRay.TMin = DAYLIGHT_PROBE_TMIN;
        sunRay.TMax = max(constants.rayLength * 4.0f, 2000.0f);
        RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> sunQuery;
        sunQuery.TraceRayInline(daylightScene, RAY_FLAG_NONE, 0xFFu, sunRay);
        sunQuery.Proceed();
        sharedSunVisible = sunQuery.CommittedStatus() == COMMITTED_NOTHING ? 1u : 0u;
    }

    GroupMemoryBarrierWithGroupSync();

    if(index == 0u)
    {
        RWByteAddressBuffer state = ResourceDescriptorHeap[constants.stateIndex];
        const float openness = float(sharedOpenRays) / float(DAYLIGHT_PROBE_RAYS);
        const float sun = float(sharedSunVisible) * saturate(constants.sunAbove);
        const float daylight = smoothstep(constants.openLow, constants.openHigh, openness + constants.sunBoost * sun);
        const bool history = state.Load(6u * 4u) != 0u && state.Load(11u * 4u) != 0u && (constants.flags & FLAG_RESET) == 0u;
        float smoothed = daylight;

        if(history)
        {
            const float previous = saturate(asfloat(state.Load(8u * 4u)));
            smoothed = previous + (daylight - previous) *
                (1.0f - exp(-max(constants.deltaSeconds, 0.0f) / max(constants.daylightSeconds, 1.0e-3f)));
        }

        state.Store(8u * 4u, asuint(smoothed));
        state.Store(9u * 4u, asuint(openness));
        state.Store(10u * 4u, asuint(sun));
        state.Store(11u * 4u, 1u);
    }
}

[numthreads(256, 1, 1)]
void CSAdapt(uint groupIndex : SV_GroupIndex)
{
    RWByteAddressBuffer histogram = ResourceDescriptorHeap[constants.histogramIndex];
    RWByteAddressBuffer state = ResourceDescriptorHeap[constants.stateIndex];
    sharedBins[groupIndex] = histogram.Load(groupIndex * 4u);
    GroupMemoryBarrierWithGroupSync();

    if(groupIndex == 0u)
    {
        uint total = 0u;

        for(uint bin = 0; bin < BIN_COUNT; ++bin)
        {
            total += sharedBins[bin];
        }

        const bool initialized = state.Load(6u * 4u) != 0u;
        const float previous = initialized ? asfloat(state.Load(0u)) : constants.referenceEV100;
        // The last histogram's own value: word 3 already holds the anchored one, which an empty histogram would anchor again.
        float metered = asfloat(state.Load(7u * 4u));
        const float range = constants.meteringMaxEV100 - constants.meteringMinEV100;

        if(total > 0u)
        {
            // Percentile band average in pixel counts, splitting the bins at the band edges.
            const float low = constants.lowPercentile * float(total);
            const float high = constants.highPercentile * float(total);
            float cumulative = 0.0f;
            float weighted = 0.0f;
            float weight = 0.0f;

            for(uint index = 0; index < BIN_COUNT; ++index)
            {
                const float count = float(sharedBins[index]);
                const float overlap = max(min(cumulative + count, high) - max(cumulative, low), 0.0f);
                weighted += overlap * (constants.meteringMinEV100 + (float(index) + 0.5f) * range / float(BIN_COUNT));
                weight += overlap;
                cumulative += count;
            }

            if(weight > 0.0f)
            {
                metered = weighted / weight;
            }
        }
        else if(!initialized)
        {
            metered = constants.referenceEV100;
        }

        const float histogramEV100 = metered;
        // Indoor daylight: the probe's smoothed weight (CSDaylightProbe, this frame), else the anchor applies in full as before.
        const bool daylightProbe = (constants.daylightFlags & 1u) != 0u;
        const float daylight = daylightProbe ? saturate(asfloat(state.Load(8u * 4u))) : 1.0f;
        const float incidentWeight = saturate(constants.incidentWeight) * daylight;

        if(incidentWeight > 0.0f)
        {
            const float anchored = clamp(metered, constants.incidentEV100 - constants.incidentBand, constants.incidentEV100);
            const float held = lerp(anchored, constants.incidentEV100, saturate(constants.incidentHold)) + constants.incidentDarken +
                constants.incidentStorm * smoothstep(-2.0f, 0.0f, anchored - constants.incidentEV100);
            metered = lerp(metered, held, incidentWeight);
        }

        float target = metered - constants.compensation;
        float effective = previous;

        if(constants.mode == 0u)
        {
            target = constants.manualEffectiveEV100;
            effective = target;
        }
        else if((constants.flags & FLAG_LOCKED) != 0u && initialized)
        {
            effective = previous;
        }
        else if(total == 0u)
        {
            effective = previous;
        }
        else if(!initialized || (constants.flags & FLAG_RESET) != 0u)
        {
            effective = target;
        }
        else
        {
            const float rate = target < previous ? constants.brighteningSpeed : constants.darkeningSpeed;
            effective = previous + (target - previous) * (1.0f - exp(-rate * max(constants.deltaSeconds, 0.0f)));
        }

        state.Store(0u, asuint(effective));
        state.Store(1u * 4u, asuint(exp2(constants.referenceEV100 - effective)));
        state.Store(2u * 4u, asuint(target));
        state.Store(3u * 4u, asuint(metered));
        state.Store(4u * 4u, total);
        state.Store(5u * 4u, histogram.Load(INVALID_WORD * 4u));
        state.Store(6u * 4u, 1u);
        state.Store(7u * 4u, asuint(histogramEV100));

        if(!daylightProbe)
        {
            // Off: report full daylight, and the probe snaps when it runs again.
            state.Store(8u * 4u, asuint(1.0f));
            state.Store(11u * 4u, 0u);
        }
    }

    // Every bin was read above (the barrier), so the clear for the next frame cannot race the read.
    GroupMemoryBarrierWithGroupSync();
    histogram.Store(groupIndex * 4u, 0u);

    if(groupIndex == 0u)
    {
        histogram.Store(INVALID_WORD * 4u, 0u);
    }
}
