// Physical sky S1 (Documentation/Rendering/Physical_Sky_Design_Proposal.md §4.1, §4.5.1): SkyAtmosphere's passes.
//   CSTransmittance       [1] transmittance LUT (atmosphere parameter changes only)
//   CSMultipleScattering  [2] multiple-scattering LUT (atmosphere parameter changes only)
//   CSEnvironment         [3] environment bake into the inactive set's equirect mip 0, sun disk excluded
//   CSImportance          [4] the importance CDFs of that equirect, with EnvironmentMap::BuildImportanceDistribution's rules
// The mips and the cubes of the inactive set ([5]) are the existing EnvironmentMip, EquirectangularToCubemap, DiffuseIrradiance and
// GGXMultiscatterIrradiance passes. Every pass reads one constant buffer, SkyAtmosphereConstants (SkyAtmosphere.cpp mirrors it).

#include "SceneDepth.hlsli"
#include "ColorSpace.hlsli"
#include "SkyAtmosphereCommon.hlsli"

cbuffer SkyAtmosphereConstants : register(b0)
{
    float bottomRadius;
    float topRadius;
    float rayleighDensityScale;
    float mieDensityScale;

    float3 rayleighScattering;
    float miePhaseG;

    float3 rayleighExtinction;
    float ozoneCenter;

    float3 mieScattering;
    float ozoneHalfWidth;

    float3 mieExtinction;
    float multipleScatteringFactor;

    float3 ozoneAbsorption;
    // Kilometres above the planet's top, at least 0.5 m.
    float cameraAltitude;

    float3 groundAlbedo;
    // 2^EV or the multiplier (PhysicalSkyLuminanceFactor).
    float skyLuminanceFactor;

    float3 directionToSun;
    uint showGroundBelowHorizon;

    // The sun above the atmosphere, in render units (unit-luminance tint x lux x the render scale).
    float3 sunIrradiance;
    uint sampleBelowHorizon;

    uint transmittanceWidth;
    uint transmittanceHeight;
    uint multipleScatteringSize;
    uint environmentWidth;

    uint environmentHeight;
    uint transmittanceIndex;
    uint transmittanceOutputIndex;
    uint multipleScatteringIndex;

    uint multipleScatteringOutputIndex;
    uint environmentIndex;
    uint environmentOutputIndex;
    uint conditionalCdfIndex;

    uint marginalCdfIndex;
    uint rowWeightsIndex;
    uint skyViewOutputIndex;
    uint skyViewWidth;

    uint skyViewHeight;
    uint aerialOutputIndex;
    // The aerial-perspective volume's far distance (kilometres) and slice count.
    float aerialMaxDistance;
    uint aerialSlices;

    // The frame's camera (aerial perspective only): world from clip space, and its position in world metres.
    row_major float4x4 aerialInverseViewProjection;

    float3 aerialCameraPosition;
    float aerialPadding;

    // S4: HDRP's artistic overrides (non-physical): neutral at saturation 1 and white tints.
    float3 horizonTint;
    float colorSaturation;

    float3 zenithTint;
    float horizonZenithShift;

    // S5 (§14.1): the moon, a second atmosphere light scattered once, and the night sky in render units.
    float3 directionToMoon;
    uint moonEnabled;

    float3 moonIrradiance;
    float airglowRadiance;

    float starMeanRadiance;
    float planetRotation;
    // S5 (§14.3): the set's cloud environment map (rgb in-scatter, a background transmittance), or 0xFFFFFFFF.
    uint cloudEnvironmentIndex;
    uint cloudEnvironmentWidth;

    uint cloudEnvironmentHeight;
    // Sun behind clouds (2026-11-25): rays within this cosine of the sun or the moon march past the clouds' early-out, so a disk
    // behind a cloud gets the cloud's true transmittance (SkyMarchClouds). Above 1: no ray does.
    float cloudDiskCosine;
    uint2 nightPadding;

    // Custom sky SK-2 (CK2): the sun's glow in the environment (radiance above the atmosphere in render units; SkyGlowRadiance).
    float3 glowRadiance;
    float glowRadius;

    float glowFalloff;
    uint glowTextureIndex;
    float glowTextureNormalization;
    // CK6: the sun's angular radius (radians); sunDiskAverage: the sun's terms average SKY_DISK_AVERAGE_SAMPLES directions over it.
    float sunAngularRadius;

    uint sunDiskAverage;
    uint glowEnabled;
    uint2 customSkyPadding;
}

// S4 (§4.12.3): HDRP's Artistic Overrides, applied to the sky's radiance toward a direction for the environment and the sky-view map
// alike, so lighting matches what is seen. The tint blends from the horizon tint to the zenith tint with height (the shift moves the
// blend: positive toward the horizon), then the saturation mixes toward luminance. Neutral settings return the radiance unchanged.
float3 SkyArtisticOverrides(float3 radiance, float3 direction)
{
    const bool tinted = any(horizonTint != 1.0f) || any(zenithTint != 1.0f);

    if(!tinted && colorSaturation == 1.0f)
    {
        return radiance;
    }

    if(tinted)
    {
        const float height = pow(saturate(direction.y), exp2(-2.0f * horizonZenithShift));
        radiance *= lerp(horizonTint, zenithTint, height);
    }

    const float luminance = dot(radiance, WorkingLuminanceWeights);
    return lerp(float3(luminance, luminance, luminance), radiance, colorSaturation);
}

// Linear, clamped: the LUT coordinates are already remapped to texel centres.
SamplerState lutSampler : register(s0);

static const uint SKY_TRANSMITTANCE_STEPS = 128u;
static const uint SKY_MULTIPLE_SCATTERING_STEPS = 32u;
static const uint SKY_MULTIPLE_SCATTERING_DIRECTIONS = 64u;
static const uint SKY_MULTIPLE_SCATTERING_DIRECTIONS_PER_AXIS = 8u;
static const uint SKY_ENVIRONMENT_STEPS = 40u;

SkyAtmosphereParameters LoadSkyAtmosphere()
{
    SkyAtmosphereParameters atmosphere;
    atmosphere.bottomRadius = bottomRadius;
    atmosphere.topRadius = topRadius;
    atmosphere.rayleighDensityScale = rayleighDensityScale;
    atmosphere.mieDensityScale = mieDensityScale;
    atmosphere.rayleighScattering = rayleighScattering;
    atmosphere.rayleighExtinction = rayleighExtinction;
    atmosphere.mieScattering = mieScattering;
    atmosphere.mieExtinction = mieExtinction;
    atmosphere.miePhaseG = miePhaseG;
    atmosphere.ozoneAbsorption = ozoneAbsorption;
    atmosphere.ozoneCenter = ozoneCenter;
    atmosphere.ozoneHalfWidth = ozoneHalfWidth;
    atmosphere.groundAlbedo = groundAlbedo;
    atmosphere.multipleScatteringFactor = multipleScatteringFactor;
    return atmosphere;
}

float2 TransmittanceLutSize()
{
    return float2(float(transmittanceWidth), float(transmittanceHeight));
}

float3 SunTransmittanceAt(SkyAtmosphereParameters atmosphere, float radius, float rho2, float cosSunZenith)
{
    Texture2D<float4> transmittanceLut = ResourceDescriptorHeap[transmittanceIndex];
    return SkySunTransmittance(atmosphere, transmittanceLut, lutSampler, TransmittanceLutSize(), radius, rho2, cosSunZenith);
}

// The sun's zenith cosine at a distance along the ray (the zenith there is the point's direction from the planet's centre).
float CosSunZenithAt(SkyRay ray, float distance, float radiusAt, float3 sun)
{
    return clamp((ray.radius * sun.y + distance * dot(ray.direction, sun)) / radiusAt, -1.0f, 1.0f);
}

// [1] One texel: the optical depth from its (radius, zenith cosine) to the top of the atmosphere.
[numthreads(8, 8, 1)]
void CSTransmittance(uint3 dispatchThread : SV_DispatchThreadID)
{
    if(dispatchThread.x >= transmittanceWidth || dispatchThread.y >= transmittanceHeight)
    {
        return;
    }

    const SkyAtmosphereParameters atmosphere = LoadSkyAtmosphere();
    const float2 lutSize = TransmittanceLutSize();
    const float2 uv = (float2(dispatchThread.xy) + 0.5f) / lutSize;
    float radius;
    float rho2;
    float cosZenith;
    SkyTransmittanceLutParameters(atmosphere, uv, lutSize, radius, rho2, cosZenith);

    SkyRay ray;
    ray.radius = radius;
    ray.rho2 = rho2;
    ray.direction = float3(sqrt(saturate(1.0f - cosZenith * cosZenith)), cosZenith, 0.0f);

    float3 opticalDepth = float3(0.0f, 0.0f, 0.0f);
    float start;
    float end;

    if(SkyAtmosphereInterval(atmosphere, ray, start, end))
    {
        for(uint step = 0u; step < SKY_TRANSMITTANCE_STEPS; ++step)
        {
            const float segmentStart = SkyQuadraticStep(start, end, step, SKY_TRANSMITTANCE_STEPS);
            const float segmentEnd = SkyQuadraticStep(start, end, step + 1u, SKY_TRANSMITTANCE_STEPS);
            const float altitude = SkyAltitudeAt(atmosphere, ray, 0.5f * (segmentStart + segmentEnd));
            opticalDepth += SampleSkyMedium(atmosphere, altitude).extinction * (segmentEnd - segmentStart);
        }
    }

    RWTexture2D<float4> output = ResourceDescriptorHeap[transmittanceOutputIndex];
    output[dispatchThread.xy] = float4(exp(-opticalDepth), 1.0f);
}

groupshared float3 g_secondOrder[SKY_MULTIPLE_SCATTERING_DIRECTIONS];
groupshared float3 g_transfer[SKY_MULTIPLE_SCATTERING_DIRECTIONS];

// [2] One group per texel (altitude, sun zenith cosine), one thread per direction of an 8x8 stratified sphere. Each direction
// integrates the second-order light L' (isotropic phase, the sun through the transmittance LUT, plus the sunlit Lambertian ground
// where the ray ends on it) and the transfer f (the scattered fraction); the texel stores Psi_ms = mean(L') / (1 - mean(f)), the
// sum of every order >= 2 per unit sun illuminance (Hillaire 2020, eqs. 5-10).
[numthreads(64, 1, 1)]
void CSMultipleScattering(uint3 group : SV_GroupID, uint threadIndex : SV_GroupIndex)
{
    const SkyAtmosphereParameters atmosphere = LoadSkyAtmosphere();
    const float lutSize = float(multipleScatteringSize);
    const float cosSunZenith = (float(group.x) + 0.5f) / lutSize * 2.0f - 1.0f;
    const float altitude = (float(group.y) + 0.5f) / lutSize * (atmosphere.topRadius - atmosphere.bottomRadius);
    const float3 sun = float3(sqrt(saturate(1.0f - cosSunZenith * cosSunZenith)), cosSunZenith, 0.0f);

    const uint column = threadIndex % SKY_MULTIPLE_SCATTERING_DIRECTIONS_PER_AXIS;
    const uint row = threadIndex / SKY_MULTIPLE_SCATTERING_DIRECTIONS_PER_AXIS;
    const float azimuth = 2.0f * PI * (float(column) + 0.5f) / float(SKY_MULTIPLE_SCATTERING_DIRECTIONS_PER_AXIS);
    const float cosPolar = 1.0f - 2.0f * (float(row) + 0.5f) / float(SKY_MULTIPLE_SCATTERING_DIRECTIONS_PER_AXIS);
    const float sinPolar = sqrt(saturate(1.0f - cosPolar * cosPolar));
    const float3 direction = float3(cos(azimuth) * sinPolar, cosPolar, sin(azimuth) * sinPolar);
    const SkyRay ray = MakeSkyRay(atmosphere, altitude, direction);

    float3 secondOrder = float3(0.0f, 0.0f, 0.0f);
    float3 transfer = float3(0.0f, 0.0f, 0.0f);
    float start;
    float end;

    if(SkyAtmosphereInterval(atmosphere, ray, start, end))
    {
        const float groundDistance = SkyDistanceToGround(ray);
        const bool hitsGround = groundDistance >= 0.0f;

        if(hitsGround)
        {
            end = min(end, groundDistance);
        }

        float3 throughput = float3(1.0f, 1.0f, 1.0f);

        for(uint step = 0u; step < SKY_MULTIPLE_SCATTERING_STEPS; ++step)
        {
            const float segmentStart = SkyQuadraticStep(start, end, step, SKY_MULTIPLE_SCATTERING_STEPS);
            const float segmentEnd = SkyQuadraticStep(start, end, step + 1u, SKY_MULTIPLE_SCATTERING_STEPS);
            const float segmentLength = segmentEnd - segmentStart;
            const float distance = 0.5f * (segmentStart + segmentEnd);
            const float altitudeAt = SkyAltitudeAt(atmosphere, ray, distance);
            const float radiusAt = atmosphere.bottomRadius + altitudeAt;
            const float rho2At = max(SkyRadiusSquaredAboveGround(ray, distance), 0.0f);
            const SkyMediumSample medium = SampleSkyMedium(atmosphere, altitudeAt);
            const float3 segmentTransmittance = exp(-medium.extinction * segmentLength);
            const float3 segmentIntegral = SkySegmentIntegral(medium.extinction, segmentTransmittance, segmentLength);
            const float3 sunTransmittance = SunTransmittanceAt(atmosphere, radiusAt, rho2At,
                CosSunZenithAt(ray, distance, radiusAt, sun));

            secondOrder += throughput * medium.scattering * sunTransmittance * SKY_UNIFORM_PHASE * segmentIntegral;
            transfer += throughput * medium.scattering * segmentIntegral;
            throughput *= segmentTransmittance;
        }

        // The ground's Lambertian bounce of the sun where the ray ends on it.
        if(hitsGround)
        {
            const float cosSunGround = CosSunZenithAt(ray, groundDistance, atmosphere.bottomRadius, sun);
            const float3 sunAtGround = SunTransmittanceAt(atmosphere, atmosphere.bottomRadius, 0.0f, cosSunGround);
            secondOrder += throughput * sunAtGround * saturate(cosSunGround) * atmosphere.groundAlbedo / PI;
        }
    }

    g_secondOrder[threadIndex] = secondOrder;
    g_transfer[threadIndex] = transfer;
    GroupMemoryBarrierWithGroupSync();

    for(uint stride = SKY_MULTIPLE_SCATTERING_DIRECTIONS / 2u; stride > 0u; stride >>= 1u)
    {
        if(threadIndex < stride)
        {
            g_secondOrder[threadIndex] += g_secondOrder[threadIndex + stride];
            g_transfer[threadIndex] += g_transfer[threadIndex + stride];
        }

        GroupMemoryBarrierWithGroupSync();
    }

    if(threadIndex == 0u)
    {
        const float3 meanSecondOrder = g_secondOrder[0] / float(SKY_MULTIPLE_SCATTERING_DIRECTIONS);
        const float3 meanTransfer = g_transfer[0] / float(SKY_MULTIPLE_SCATTERING_DIRECTIONS);
        // The geometric series of every higher order; f_ms < 1 for any atmosphere that absorbs or lets light escape.
        const float3 infiniteOrders = meanSecondOrder / max(1.0f - meanTransfer, 1.0e-4f);
        RWTexture2D<float4> output = ResourceDescriptorHeap[multipleScatteringOutputIndex];
        output[group.xy] = float4(infiniteOrders, 1.0f);
    }
}

// Sky radiance toward `direction` from the camera, per unit top-of-atmosphere sun illuminance (sr^-1), without the sun disk: single
// scattering of the sun (Rayleigh and Cornette-Shanks phases, the sun through the transmittance LUT and the planet's shadow),
// multiple scattering from its LUT (S5: not for the second light, the moon), and the sunlit planet ground where the ray meets it,
// attenuated by the air in front of it.
// Reference look C (2026-12-13): from any altitude (the clouds' ambient is the sky around the cloud layer, not around the camera);
// groundThroughput is the air's transmittance to the planet ground where the ray meets it (0 where it does not), so a caller can add
// light on the ground that this function leaves out (the sky's own light on it).
float3 SkyRadianceFromAltitudeFor(SkyAtmosphereParameters atmosphere, float altitude, float3 direction, float3 sun,
    bool multipleScatteringOn, out float3 groundThroughput)
{
    groundThroughput = float3(0.0f, 0.0f, 0.0f);
    const SkyRay ray = MakeSkyRay(atmosphere, altitude, direction);
    float start;
    float end;

    if(!SkyAtmosphereInterval(atmosphere, ray, start, end))
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    const float groundDistance = SkyDistanceToGround(ray);
    const bool hitsGround = groundDistance >= 0.0f;

    if(hitsGround)
    {
        end = min(end, groundDistance);
    }

    Texture2D<float4> multipleScatteringLut = ResourceDescriptorHeap[multipleScatteringIndex];
    const float cosView = dot(direction, sun);
    const float rayleighPhase = SkyRayleighPhase(cosView);
    const float miePhase = SkyCornetteShanksPhase(atmosphere.miePhaseG, cosView);
    float3 radiance = float3(0.0f, 0.0f, 0.0f);
    float3 throughput = float3(1.0f, 1.0f, 1.0f);

    for(uint step = 0u; step < SKY_ENVIRONMENT_STEPS; ++step)
    {
        const float segmentStart = SkyQuadraticStep(start, end, step, SKY_ENVIRONMENT_STEPS);
        const float segmentEnd = SkyQuadraticStep(start, end, step + 1u, SKY_ENVIRONMENT_STEPS);
        const float segmentLength = segmentEnd - segmentStart;
        const float distance = 0.5f * (segmentStart + segmentEnd);
        const float altitudeAt = SkyAltitudeAt(atmosphere, ray, distance);
        const float radiusAt = atmosphere.bottomRadius + altitudeAt;
        const float rho2At = max(SkyRadiusSquaredAboveGround(ray, distance), 0.0f);
        const float cosSunAt = CosSunZenithAt(ray, distance, radiusAt, sun);
        const SkyMediumSample medium = SampleSkyMedium(atmosphere, altitudeAt);
        const float3 segmentTransmittance = exp(-medium.extinction * segmentLength);
        const float3 sunTransmittance = SunTransmittanceAt(atmosphere, radiusAt, rho2At, cosSunAt);
        const float3 multipleScattering = multipleScatteringOn ? SampleSkyMultipleScattering(atmosphere, multipleScatteringLut,
            lutSampler, altitudeAt, cosSunAt) * atmosphere.multipleScatteringFactor : float3(0.0f, 0.0f, 0.0f);
        const float3 source = (medium.rayleighScattering * rayleighPhase + medium.mieScattering * miePhase) * sunTransmittance +
            medium.scattering * multipleScattering;

        radiance += throughput * source * SkySegmentIntegral(medium.extinction, segmentTransmittance, segmentLength);
        throughput *= segmentTransmittance;
    }

    // The planet ground: Lambertian, lit by the transmitted sun only (no sky irradiance in S1; the reference model does the same).
    if(hitsGround)
    {
        const float cosSunGround = CosSunZenithAt(ray, groundDistance, atmosphere.bottomRadius, sun);
        const float3 sunAtGround = SunTransmittanceAt(atmosphere, atmosphere.bottomRadius, 0.0f, cosSunGround);
        radiance += throughput * sunAtGround * saturate(cosSunGround) * atmosphere.groundAlbedo / PI;
        groundThroughput = throughput;
    }

    return radiance;
}

float3 SkyRadianceFromCameraFor(SkyAtmosphereParameters atmosphere, float3 direction, float3 sun, bool multipleScatteringOn)
{
    float3 groundThroughput;
    return SkyRadianceFromAltitudeFor(atmosphere, cameraAltitude, direction, sun, multipleScatteringOn, groundThroughput);
}

float3 SkyRadianceFromCamera(SkyAtmosphereParameters atmosphere, float3 direction, float3 sun)
{
    return SkyRadianceFromCameraFor(atmosphere, direction, sun, true);
}

// S5 (§14.1): the night sky's emission toward `direction` (render units): airglow, brighter toward the horizon by the van Rhijn
// factor of a thin layer at 90 km, and (includeStars) the star field's mean radiance (the equirect's; camera rays draw the stars
// per pixel, SkyFrame.hlsli), seen through the atmosphere's transmittance. Nothing below the planet's horizon.
float3 SkyNightEmission(SkyAtmosphereParameters atmosphere, float3 direction, bool includeStars)
{
    if(airglowRadiance <= 0.0f && (!includeStars || starMeanRadiance <= 0.0f))
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    const SkyRay ray = MakeSkyRay(atmosphere, cameraAltitude, direction);

    if(SkyDistanceToGround(ray) >= 0.0f)
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    const float ratio = atmosphere.bottomRadius / (atmosphere.bottomRadius + 90.0f);
    const float sinSquared = saturate(1.0f - direction.y * direction.y);
    const float vanRhijn = rsqrt(max(1.0f - ratio * ratio * sinSquared, 1.0e-4f));
    Texture2D<float4> transmittanceLut = ResourceDescriptorHeap[transmittanceIndex];
    const float3 transmittance = SampleSkyTransmittance(atmosphere, transmittanceLut, lutSampler, TransmittanceLutSize(), ray.radius,
        ray.rho2, direction.y);
    // The faint night sky is near-neutral; a slightly green airglow (the 558 nm line) on a unit-luminance tint.
    const float3 airglowColor = WorkingFromAsset(float3(0.85f, 1.05f, 0.9f));
    const float3 airglowTint = airglowColor / dot(airglowColor, WorkingLuminanceWeights);
    const float3 emission = airglowRadiance * vanRhijn * airglowTint + (includeStars ? starMeanRadiance : 0.0f);
    return emission * transmittance;
}

// S5: the sky radiance toward a direction for both bakes: the sun (all orders), the moon (single scattering), the night sky, times
// the sky luminance factor, with the artistic overrides.
float3 SkyBakedRadiance(SkyAtmosphereParameters atmosphere, float3 direction, bool includeStars)
{
    float3 radiance;

    // Custom sky CK6: a large sun (above 1 degree in radius) lights the sky from its whole disk: the mean over directions spread
    // over it. The planet hides the samples below the horizon (their transmittance is 0), so a setting disk weights the part above.
    if(sunDiskAverage != 0u)
    {
        float3 sum = float3(0.0f, 0.0f, 0.0f);

        for(uint sample = 0u; sample < SKY_DISK_AVERAGE_SAMPLES; ++sample)
        {
            sum += SkyRadianceFromCamera(atmosphere, direction, SkyDiskSampleDirection(directionToSun, sunAngularRadius, sample));
        }

        radiance = sum * (sunIrradiance / float(SKY_DISK_AVERAGE_SAMPLES));
    }
    else
    {
        radiance = SkyRadianceFromCamera(atmosphere, direction, directionToSun) * sunIrradiance;
    }

    if(moonEnabled != 0u)
    {
        radiance += SkyRadianceFromCameraFor(atmosphere, direction, directionToMoon, false) * moonIrradiance;
    }

    radiance += SkyNightEmission(atmosphere, direction, includeStars);
    return SkyArtisticOverrides(radiance * skyLuminanceFactor, direction);
}

// S5 (§14.3): the set's cloud environment map at a direction (DirectionToEquirectangularUV; bilinear, columns wrap): in-scattered
// light reaching the camera (rgb) and the transmittance of what lies behind (a). No clouds: (0, 1).
float4 SkyCloudEnvironmentAt(float3 direction)
{
    if(cloudEnvironmentIndex == 0xFFFFFFFFu)
    {
        return float4(0.0f, 0.0f, 0.0f, 1.0f);
    }

    Texture2D<float4> clouds = ResourceDescriptorHeap[cloudEnvironmentIndex];
    const float2 texel = DirectionToEquirectangularUV(direction) * float2(float(cloudEnvironmentWidth), float(cloudEnvironmentHeight)) -
        0.5f;
    const float2 base = floor(texel);
    const float2 weight = texel - base;
    const int width = int(cloudEnvironmentWidth);
    const int column0 = (int(base.x) % width + width) % width;
    const int column1 = (column0 + 1) % width;
    const int row0 = clamp(int(base.y), 0, int(cloudEnvironmentHeight) - 1);
    const int row1 = clamp(int(base.y) + 1, 0, int(cloudEnvironmentHeight) - 1);
    const float4 top = lerp(clouds.Load(int3(column0, row0, 0)), clouds.Load(int3(column1, row0, 0)), weight.x);
    const float4 bottom = lerp(clouds.Load(int3(column0, row1, 0)), clouds.Load(int3(column1, row1, 0)), weight.x);
    return lerp(top, bottom, weight.y);
}

// [3] One equirect texel (DirectionToEquirectangularUV's convention): the sky toward its centre in render units, times the sky
// luminance factor. The lower hemisphere is black when the scene hides the planet ground.
[numthreads(8, 8, 1)]
void CSEnvironment(uint3 dispatchThread : SV_DispatchThreadID)
{
    if(dispatchThread.x >= environmentWidth || dispatchThread.y >= environmentHeight)
    {
        return;
    }

    const float2 uv = (float2(dispatchThread.xy) + 0.5f) / float2(float(environmentWidth), float(environmentHeight));
    const float3 direction = normalize(EquirectangularUVToDirection(uv));
    float3 radiance = float3(0.0f, 0.0f, 0.0f);

    if(direction.y >= 0.0f || showGroundBelowHorizon != 0u)
    {
        const SkyAtmosphereParameters atmosphere = LoadSkyAtmosphere();
        radiance = SkyBakedRadiance(atmosphere, direction, true);
    }

    // Custom sky SK-2 (CK2): the sun's glow, so it lights the scene, its reflections and the light sampling (the sky-view map leaves
    // it out: camera rays draw it per pixel). Above the atmosphere, through the air toward the texel (the sky luminance factor and
    // the artistic overrides do not apply: it is the sun's light). Texels near the glow average 4 x 4 positions over the texel, so a
    // glow a few texels wide keeps its energy.
    if(glowEnabled != 0u && direction.y > -0.5f)
    {
        const float2 texelSize = 1.0f / float2(float(environmentWidth), float(environmentHeight));
        const float reach = sunAngularRadius + glowRadius + 2.0f * PI * max(texelSize.x, texelSize.y);

        if(dot(direction, directionToSun) >= cos(min(reach, PI)))
        {
            float3 glow = float3(0.0f, 0.0f, 0.0f);

            for(uint sample = 0u; sample < 16u; ++sample)
            {
                const float2 offset = (float2(float(sample % 4u), float(sample / 4u)) + 0.5f) / 4.0f - 0.5f;
                const float3 at = normalize(EquirectangularUVToDirection(uv + offset * texelSize));
                glow += SkyGlowRadiance(glowRadiance, glowRadius, glowFalloff, glowTextureIndex, glowTextureNormalization,
                    sunAngularRadius, directionToSun, at);
            }

            const SkyAtmosphereParameters atmosphere = LoadSkyAtmosphere();
            const SkyRay ray = MakeSkyRay(atmosphere, cameraAltitude, direction);

            if(SkyDistanceToGround(ray) < 0.0f && any(glow > 0.0f))
            {
                Texture2D<float4> transmittanceLut = ResourceDescriptorHeap[transmittanceIndex];
                radiance += glow * (1.0f / 16.0f) * SampleSkyTransmittance(atmosphere, transmittanceLut, lutSampler,
                    TransmittanceLutSize(), ray.radius, ray.rho2, direction.y);
            }
        }
    }

    // S5 (§14.3): the clouds over the sky, so the CDF, the cubes and every non-delta miss see them (the sky-view map stays clear:
    // camera rays get the full-resolution camera clouds instead).
    const float4 clouds = SkyCloudEnvironmentAt(direction);
    radiance = radiance * clouds.a + clouds.rgb;

    // Never publish a texel the CDF or a sampler would turn into NaN.
    radiance = all(isfinite(radiance)) ? max(radiance, 0.0f) : float3(0.0f, 0.0f, 0.0f);
    RWTexture2D<float4> output = ResourceDescriptorHeap[environmentOutputIndex];
    output[dispatchThread.xy] = float4(radiance, 1.0f);
}

// [3b] One sky-view texel (Common.hlsli's DirectionToSkyViewUV): the background for camera rays in every mode, at the horizon's
// resolution the equirect lacks. Same radiance as [3].
[numthreads(8, 8, 1)]
void CSSkyView(uint3 dispatchThread : SV_DispatchThreadID)
{
    if(dispatchThread.x >= skyViewWidth || dispatchThread.y >= skyViewHeight)
    {
        return;
    }

    const float2 uv = (float2(dispatchThread.xy) + 0.5f) / float2(float(skyViewWidth), float(skyViewHeight));
    const float3 direction = normalize(SkyViewUVToDirection(uv));
    float3 radiance = float3(0.0f, 0.0f, 0.0f);

    if(direction.y >= 0.0f || showGroundBelowHorizon != 0u)
    {
        const SkyAtmosphereParameters atmosphere = LoadSkyAtmosphere();
        // S5: no stars (drawn per pixel on camera rays) and no clouds (the camera clouds are composited at full resolution).
        radiance = SkyBakedRadiance(atmosphere, direction, false);
    }

    radiance = all(isfinite(radiance)) ? max(radiance, 0.0f) : float3(0.0f, 0.0f, 0.0f);
    RWTexture2D<float4> output = ResourceDescriptorHeap[skyViewOutputIndex];
    output[dispatchThread.xy] = float4(radiance, 1.0f);
}

// Physical sky S3 (§4.7): the aerial-perspective volume, per frame. One thread per screen tile column marches its view ray from
// the camera through aerialSlices slices at distances aerialMaxDistance * ((k + 1) / slices)^2 and stores, per slice, the light
// the atmosphere scatters toward the camera over that distance (render units, rgb) and the mean transmittance (alpha; a grey
// transmittance, as Unreal's volume). The volume is a 2D atlas: slice k occupies columns [k * tiles, (k + 1) * tiles).
// Rows [tiles, 2 tiles) hold the part of that light the sky scattered in (multiple scattering; the rest is the sun's and the
// moon's), so that rooms can block each by its own visibility (HazeVisibility.hlsli SkyAerialVisible).
static const uint SKY_AERIAL_TILES = 32u;
static const uint SKY_AERIAL_SUBSTEPS = 2u;

[numthreads(8, 8, 1)]
void CSAerialPerspective(uint3 dispatchThread : SV_DispatchThreadID)
{
    if(dispatchThread.x >= SKY_AERIAL_TILES || dispatchThread.y >= SKY_AERIAL_TILES)
    {
        return;
    }

    // The tile centre's view direction.
    const float2 uv = (float2(dispatchThread.xy) + 0.5f) / float(SKY_AERIAL_TILES);
    const float4 farPoint = mul(aerialInverseViewProjection, float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, SCENE_DEPTH_FAR, 1.0f));
    const float3 direction = normalize(farPoint.xyz / farPoint.w - aerialCameraPosition);
    const SkyAtmosphereParameters atmosphere = LoadSkyAtmosphere();
    const SkyRay ray = MakeSkyRay(atmosphere, cameraAltitude, direction);
    Texture2D<float4> multipleScatteringLut = ResourceDescriptorHeap[multipleScatteringIndex];
    RWTexture2D<float4> output = ResourceDescriptorHeap[aerialOutputIndex];
    const float cosView = dot(direction, directionToSun);
    const float rayleighPhase = SkyRayleighPhase(cosView);
    const float miePhase = SkyCornetteShanksPhase(atmosphere.miePhaseG, cosView);
    // Custom sky CK6: a large sun's terms average SKY_DISK_AVERAGE_SAMPLES directions over its disk (as SkyBakedRadiance).
    const bool diskAverage = sunDiskAverage != 0u;
    float3 diskSun[SKY_DISK_AVERAGE_SAMPLES];
    float diskRayleighPhase[SKY_DISK_AVERAGE_SAMPLES];
    float diskMiePhase[SKY_DISK_AVERAGE_SAMPLES];

    [unroll]
    for(uint diskSample = 0u; diskSample < SKY_DISK_AVERAGE_SAMPLES; ++diskSample)
    {
        diskSun[diskSample] = diskAverage ? SkyDiskSampleDirection(directionToSun, sunAngularRadius, diskSample) : directionToSun;
        const float diskCosView = dot(direction, diskSun[diskSample]);
        diskRayleighPhase[diskSample] = SkyRayleighPhase(diskCosView);
        diskMiePhase[diskSample] = SkyCornetteShanksPhase(atmosphere.miePhaseG, diskCosView);
    }

    // S5B: the moon's single scattering (as the sky-view map and the equirect carry it: no multiple scattering, Unreal's rule for
    // the second atmosphere light), with its own phase and transmittance.
    const bool moon = moonEnabled != 0u;
    const float cosMoonView = dot(direction, directionToMoon);
    const float moonRayleighPhase = SkyRayleighPhase(cosMoonView);
    const float moonMiePhase = SkyCornetteShanksPhase(atmosphere.miePhaseG, cosMoonView);
    float3 scattered = float3(0.0f, 0.0f, 0.0f);
    float3 skyScattered = float3(0.0f, 0.0f, 0.0f);
    float3 moonScattered = float3(0.0f, 0.0f, 0.0f);
    float3 throughput = float3(1.0f, 1.0f, 1.0f);
    float previous = 0.0f;

    for(uint slice = 0u; slice < aerialSlices; ++slice)
    {
        const float fraction = float(slice + 1u) / float(aerialSlices);
        const float sliceEnd = aerialMaxDistance * fraction * fraction;
        const float step = (sliceEnd - previous) / float(SKY_AERIAL_SUBSTEPS);

        for(uint substep = 0u; substep < SKY_AERIAL_SUBSTEPS; ++substep)
        {
            const float distance = previous + (float(substep) + 0.5f) * step;
            const float altitudeAt = max(SkyAltitudeAt(atmosphere, ray, distance), 0.0f);
            const float radiusAt = atmosphere.bottomRadius + altitudeAt;
            const float rho2At = max(SkyRadiusSquaredAboveGround(ray, distance), 0.0f);
            const float cosSunAt = CosSunZenithAt(ray, distance, radiusAt, directionToSun);
            const SkyMediumSample medium = SampleSkyMedium(atmosphere, altitudeAt);
            const float3 segmentTransmittance = exp(-medium.extinction * step);
            float3 sunTransmittance = SunTransmittanceAt(atmosphere, radiusAt, rho2At, cosSunAt);
            float3 multipleScattering = SampleSkyMultipleScattering(atmosphere, multipleScatteringLut, lutSampler, altitudeAt,
                cosSunAt) * atmosphere.multipleScatteringFactor;
            float3 source = (medium.rayleighScattering * rayleighPhase + medium.mieScattering * miePhase) * sunTransmittance +
                medium.scattering * multipleScattering;

            if(diskAverage)
            {
                float3 sunSum = float3(0.0f, 0.0f, 0.0f);
                float3 multipleSum = float3(0.0f, 0.0f, 0.0f);

                [unroll]
                for(uint diskSample = 0u; diskSample < SKY_DISK_AVERAGE_SAMPLES; ++diskSample)
                {
                    const float diskCosSun = CosSunZenithAt(ray, distance, radiusAt, diskSun[diskSample]);
                    sunSum += (medium.rayleighScattering * diskRayleighPhase[diskSample] + medium.mieScattering *
                        diskMiePhase[diskSample]) * SunTransmittanceAt(atmosphere, radiusAt, rho2At, diskCosSun);
                    multipleSum += SampleSkyMultipleScattering(atmosphere, multipleScatteringLut, lutSampler, altitudeAt, diskCosSun);
                }

                multipleScattering = multipleSum * (atmosphere.multipleScatteringFactor / float(SKY_DISK_AVERAGE_SAMPLES));
                source = sunSum / float(SKY_DISK_AVERAGE_SAMPLES) + medium.scattering * multipleScattering;
            }

            const float3 segment = SkySegmentIntegral(medium.extinction, segmentTransmittance, step);
            scattered += throughput * source * segment;
            skyScattered += throughput * medium.scattering * multipleScattering * segment;

            if(moon)
            {
                const float cosMoonAt = CosSunZenithAt(ray, distance, radiusAt, directionToMoon);
                const float3 moonTransmittance = SunTransmittanceAt(atmosphere, radiusAt, rho2At, cosMoonAt);
                moonScattered += throughput * (medium.rayleighScattering * moonRayleighPhase + medium.mieScattering * moonMiePhase) *
                    moonTransmittance * segment;
            }

            throughput *= segmentTransmittance;
        }

        previous = sliceEnd;
        float3 light = (scattered * sunIrradiance + moonScattered * moonIrradiance) * skyLuminanceFactor;
        light = all(isfinite(light)) ? max(light, 0.0f) : float3(0.0f, 0.0f, 0.0f);
        const float transmittance = saturate(dot(throughput, float3(1.0f, 1.0f, 1.0f) / 3.0f));
        output[uint2(slice * SKY_AERIAL_TILES + dispatchThread.x, dispatchThread.y)] = float4(light, transmittance);
        float3 sky = skyScattered * sunIrradiance * skyLuminanceFactor;
        sky = all(isfinite(sky)) ? max(sky, 0.0f) : float3(0.0f, 0.0f, 0.0f);
        output[uint2(slice * SKY_AERIAL_TILES + dispatchThread.x, SKY_AERIAL_TILES + dispatchThread.y)] = float4(sky, 1.0f);
    }
}

// [4] The row-conditional and marginal CDFs of the baked equirect, following EnvironmentMap::BuildImportanceDistribution's rules:
// weight = Rec.709 luminance x sin(theta) (theta at the row centre, computed in float as the CPU does); each row's running sum in
// double, stored as float and divided by the row total as float; a zero row is uniform; the marginal accumulated in double and
// normalized by the total; a zero total is uniform; the last entry of every row and of the marginal is exactly 1. Rows below the
// horizon keep their radiance but get no weight unless the sky samples below the horizon (§4.5.2). The CPU total weight is the
// constant 1 for the sky, so a black sky samples uniformly and contributes nothing.
// The sums are parallel: one group per row (each thread sums a run of consecutive columns, then the group scans the runs), then
// one group scans the row totals. Their rounding order differs from the CPU's sequential sum by double rounding only, so the
// stored floats match the CPU's except at rare rounding ties (the GPU check compares them).
static const uint SKY_IMPORTANCE_ROW_THREADS = 256u;
static const uint SKY_IMPORTANCE_MAXIMUM_COLUMNS_PER_THREAD = 8u;
static const uint SKY_IMPORTANCE_MAXIMUM_ROWS = 1024u;
// EnvironmentMap.cpp's float pi.
static const float SKY_IMPORTANCE_PI = 3.14159265358979323846f;

groupshared double g_importanceScan[SKY_IMPORTANCE_MAXIMUM_ROWS];

// Inclusive prefix sum of g_importanceScan[0, count) in place; count is the group's thread count.
void SkyInclusiveScan(uint threadIndex, uint count)
{
    for(uint offset = 1u; offset < count; offset <<= 1u)
    {
        GroupMemoryBarrierWithGroupSync();
        const double addend = threadIndex >= offset ? g_importanceScan[threadIndex - offset] : 0.0;
        GroupMemoryBarrierWithGroupSync();
        g_importanceScan[threadIndex] += addend;
    }

    GroupMemoryBarrierWithGroupSync();
}

// One group per row: the row's conditional CDF and its total weight (rowWeights, a double as two words).
[numthreads(SKY_IMPORTANCE_ROW_THREADS, 1, 1)]
void CSImportanceRows(uint3 group : SV_GroupID, uint threadIndex : SV_GroupIndex)
{
    Texture2D<float4> environment = ResourceDescriptorHeap[environmentIndex];
    RWStructuredBuffer<float> conditional = ResourceDescriptorHeap[conditionalCdfIndex];
    RWStructuredBuffer<uint2> rowWeights = ResourceDescriptorHeap[rowWeightsIndex];
    const uint width = environmentWidth;
    const uint height = min(environmentHeight, SKY_IMPORTANCE_MAXIMUM_ROWS);
    const uint row = group.x;

    if(row >= height)
    {
        return;
    }

    const float theta = SKY_IMPORTANCE_PI * (float(row) + 0.5f) / float(height);
    const float solidAngleWeight = sin(theta);
    const bool weighted = sampleBelowHorizon != 0u || row < height / 2u;
    const uint columnsPerThread = (width + SKY_IMPORTANCE_ROW_THREADS - 1u) / SKY_IMPORTANCE_ROW_THREADS;
    const uint firstColumn = threadIndex * columnsPerThread;
    const uint rowStart = row * width;

    // This thread's run of consecutive columns, summed in the CPU's order.
    double running[SKY_IMPORTANCE_MAXIMUM_COLUMNS_PER_THREAD];
    double runTotal = 0.0;

    [unroll]
    for(uint step = 0u; step < SKY_IMPORTANCE_MAXIMUM_COLUMNS_PER_THREAD; ++step)
    {
        const uint column = firstColumn + step;

        if(step < columnsPerThread && column < width)
        {
            const float3 radiance = environment.Load(int3(int(column), int(row), 0)).rgb;
            const float luminance = max(WorkingLuminanceWeights.r * radiance.r + WorkingLuminanceWeights.g * radiance.g + WorkingLuminanceWeights.b * radiance.b, 0.0f);
            runTotal += double(weighted ? luminance * solidAngleWeight : 0.0f);
        }

        running[step] = runTotal;
    }

    g_importanceScan[threadIndex] = runTotal;
    SkyInclusiveScan(threadIndex, SKY_IMPORTANCE_ROW_THREADS);
    const double rowWeight = g_importanceScan[SKY_IMPORTANCE_ROW_THREADS - 1u];
    const double before = threadIndex > 0u ? g_importanceScan[threadIndex - 1u] : 0.0;
    const float rowTotal = float(rowWeight);

    [unroll]
    for(uint entry = 0u; entry < SKY_IMPORTANCE_MAXIMUM_COLUMNS_PER_THREAD; ++entry)
    {
        const uint column = firstColumn + entry;

        if(entry < columnsPerThread && column < width)
        {
            const float value = rowWeight > 0.0 ? float(before + running[entry]) / rowTotal : (float(column) + 1.0f) / float(width);
            conditional[rowStart + column] = column == width - 1u ? 1.0f : value;
        }
    }

    if(threadIndex == 0u)
    {
        uint low;
        uint high;
        asuint(rowWeight, low, high);
        rowWeights[row] = uint2(low, high);
    }
}

// One group: the marginal CDF from the row totals.
[numthreads(SKY_IMPORTANCE_MAXIMUM_ROWS, 1, 1)]
void CSImportanceMarginal(uint threadIndex : SV_GroupIndex)
{
    RWStructuredBuffer<float> marginal = ResourceDescriptorHeap[marginalCdfIndex];
    RWStructuredBuffer<uint2> rowWeights = ResourceDescriptorHeap[rowWeightsIndex];
    const uint height = min(environmentHeight, SKY_IMPORTANCE_MAXIMUM_ROWS);
    double weight = 0.0;

    if(threadIndex < height)
    {
        const uint2 words = rowWeights[threadIndex];
        weight = asdouble(words.x, words.y);
    }

    g_importanceScan[threadIndex] = weight;
    SkyInclusiveScan(threadIndex, SKY_IMPORTANCE_MAXIMUM_ROWS);
    const double totalWeight = g_importanceScan[height - 1u];

    if(threadIndex >= height)
    {
        return;
    }

    const float value = totalWeight > 0.0 ? float(g_importanceScan[threadIndex] / totalWeight) :
        (float(threadIndex) + 1.0f) / float(height);
    marginal[threadIndex] = threadIndex == height - 1u ? 1.0f : value;
}

// Clouds: cloud rebuild K1-K3 moved them to SkyClouds.hlsli.
#include "SkyClouds.hlsli"
