// =====================================================================================================================================
// Clouds (cloud rebuild K1-K3, build/clouds/DESIGN.md; first written for Physical sky S5, Physical_Sky_Design_Proposal.md §14.3).
// Included by SkyAtmosphere.hlsl after the atmosphere's functions. One ray marcher for every pass, on spherical shells around the
// planet's centre (the same frame as the atmosphere: the camera on +Y), so the camera may be below, inside or above a layer.
//   CSCloudShapeNoise, CSCloudDetailNoise   the 128^3 Perlin-Worley shape and 64^3 billowy/curly detail volumes, every mip (start-up)
//   CSCloudCurlNoise, CSCloudWeather        the 128^2 curl field and the 512^2 procedural weather map, every mip (start-up)
//   CSCloudTypeLut                          the 64x16 type profiles (start-up)
//   CSCloudAmbient                          the clear sky's mean radiance above and below (the clouds' ambient light), per rebuild
//   CSCloudEnvironment                      the set's cloud map (rebuild stage 0), composited by CSEnvironment
//   CSCloudShadow                           the sun's transmittance through the clouds on a plane around the camera, per frame
//   CSCloudLightVolume                      K2: the camera-centred optical depth toward the sun, a slice range per frame
//   CSCloudTrace, CSCloudReproject          the camera clouds (half resolution, an interleave of the image traced per frame,
//                                           reconstructed with history; SkyCloudComposite.hlsl draws them over the frame)
// Units: kilometres; radiance in render units. A cloud map texel holds the in-scattered light that reaches the camera through the air
// in front of the cloud (rgb) and the transmittance of whatever lies behind (a): background * a + rgb.
// =====================================================================================================================================

struct SkyCloudLayer
{
    float bottomRadius;
    float topRadius;
    float coverage;
    // Volumetric: extinction per km at full density. Layer: optical depth at full density.
    float density;

    float shapeFrequency;
    float detailFrequency;
    float erosion;
    float shapeFactor;

    float3 albedo;
    float multipleScattering;

    float phaseForward;
    float phaseBackward;
    float phaseBlend;
    float ambientStrength;

    // km, added to world x and z.
    float2 windOffset;
    // 0: a 2D Layer at bottomRadius; 1: Volumetric.
    uint kind;
    uint castShadows;

    // K1: the wind's unit direction (x, z), its speed (km/s) and the layer's type row in the type LUT ((type + 0.5) / 16).
    float2 windDirection;
    float windSpeed;
    float typeRow;

    // K1: per type: the anvil (Cumulonimbus), the wind skew of the tops (km of lean over the layer), the curl distortion of the detail,
    // the weight of the weather map's island channel (separate cumulus puffs).
    float anvil;
    float skew;
    float curlStrength;
    float islandWeight;

    // K1/K2: the streak factor of the shape along the wind (cirrus), the dark-edge strength (K2), the weather's coverage swing and the
    // powder floor (K2).
    float streak;
    float darkEdge;
    float weatherSwing;
    // K2: 1 / the integral of the first octave's max-of-lobes phase (SkyCloudPhase).
    float phaseNormalization;

    // Atmosphere S-20 (build/atmosphere/DESIGN.md §5.1): the layer's index in the Weather Field (0xFFFFFFFF: the layer's own values
    // everywhere), whether the field's form drives the type within the slot family (simulated slots; pinned stacks keep their type),
    // and the log2 of the envelope's cumulus size factor (the field's columns are sized against it).
    uint fieldLayer;
    uint fieldForm;
    float fieldEnvelopeSize;
    // Ten types T3: the species (bits 0-7, CloudSpecies) and variety (bits 8-15, CloudVariety); 0 where they do not apply. Bits 16-23:
    // a deck's nominal top in its shell (x/255); bits 24-31: how smooth the type's deck is (x/255, SkyCloudDensityEdge).
    uint speciesVariety;
};

// Ten layers (2026-12-16, Josh: local and regional weather stacks; every loop runs to cloudLayerCount, so unused ones cost nothing).
// The Weather Field drives at most SKY_CLOUD_FIELD_LAYERS of them, one per simulated slot (2026-12-18: every slot, was 4; its atlas
// rows and means; Weather::RenderLayerCount).
static const uint SKY_CLOUD_MAXIMUM_LAYERS = 10u;
static const uint SKY_CLOUD_FIELD_LAYERS = 8u;
// A ray crosses each layer at most twice (in and out past the horizon from above), so ten layers need 20 spans (it was 8 for 4).
static const uint SKY_CLOUD_MAXIMUM_SPANS = SKY_CLOUD_MAXIMUM_LAYERS * 2u;
static const uint SKY_CLOUD_NO_FIELD = 0xFFFFFFFFu;
static const uint SKY_CLOUD_KIND_LAYER = 0u;
// The renderer writes 0 (2D sheet) or 1 (volumetric); the march sets this on volumetric layers so DXC folds the sheet paths away.
static const uint SKY_CLOUD_KIND_VOLUME = 1u;

cbuffer SkyCloudConstants : register(b1)
{
    SkyCloudLayer cloudLayers[SKY_CLOUD_MAXIMUM_LAYERS];

    uint cloudLayerCount;
    uint shapeNoiseIndex;
    uint detailNoiseIndex;
    uint cloudAmbientIndex;

    // The camera's world x and z in km (cloud noise coordinates follow the world).
    float2 cloudCameraWorldKm;
    uint cloudFrame;
    uint cloudHistoryValid;

    // Sparse fix (2026-11-25): camera-relative matrices (the camera at the origin). With world matrices the far-plane inverse lost
    // the view direction to float precision a few km from the origin: a still camera 7 km out reprojected its history 3.2-3.5
    // cloud pixels a frame (0.04 near the origin), so the 15 history pixels of each block drifted, and holes opened in clouds.
    row_major float4x4 cloudInverseViewProjection;
    row_major float4x4 cloudPreviousViewProjection;

    // World metres: the camera's move since the previous frame (this position minus the previous one).
    float3 cloudCameraMove;
    // 2^(previous EV_ref - this frame's): the history's render units to this frame's.
    float cloudHistoryScale;

    uint cloudTraceWidth;
    uint cloudTraceHeight;
    uint cloudWidth;
    uint cloudHeight;

    uint cloudTraceOutputIndex;
    uint cloudTraceDepthOutputIndex;
    uint cloudHistoryIndex;
    uint cloudHistoryDepthIndex;

    uint cloudOutputIndex;
    uint cloudDepthOutputIndex;
    uint cloudTraceIndex;
    uint cloudTraceDepthIndex;

    // The shadow plane: its centre's world x and z, its extent (metres) and its world y.
    float2 cloudShadowOrigin;
    float cloudShadowExtent;
    float cloudShadowReferenceY;

    uint cloudShadowOutputIndex;
    uint cloudShadowSize;
    uint cloudNoiseOutputIndex;
    uint cloudNoiseSize;

    uint cloudEnvironmentOutputIndex;
    uint cloudEnvironmentOutputWidth;
    uint cloudEnvironmentOutputHeight;
    // World y of sea level, metres.
    float cloudSeaLevel;

    // K1: the curl field, the weather map and the type LUT.
    uint curlNoiseIndex;
    uint weatherIndex;
    uint typeLutIndex;
    // Diagnostics: bit 0 marches every camera pixel with jitter 0.5.
    uint cloudDebugFlags;

    // K1: generation: the mip being written and mip 0's size.
    uint cloudNoiseMip;
    uint cloudNoiseBaseSize;
    // K1: the wind time (seconds; the weather drifts with the wind of each layer) and the march's step budget scale.
    float cloudTimeSeconds;
    float cloudStepScale;

    // K2: the light volume (SRV, UAV, the first slice this dispatch writes) and the cloud environment map's first row.
    uint lightVolumeIndex;
    uint lightVolumeOutputIndex;
    uint lightVolumeSliceStart;
    uint environmentRowStart;

    // World km of the volume's (min x, min z) corner, its extent, and the altitude of its bottom (km).
    float2 lightVolumeOrigin;
    float lightVolumeExtent;
    float lightVolumeBottom;

    float lightVolumeHeight;
    uint lightVolumeSize;
    uint lightVolumeSlices;
    uint lightVolumeValid;

    // K3: the scene depth's camera-relative inverse view-projection (rays only where the sky can show).
    row_major float4x4 cloudDepthInverseViewProjection;

    // The scene depth (0xFFFFFFFF: none) and its size; the traced block's size (4: one ray per 16 pixels a frame, 2: per 4).
    uint cloudSceneDepthIndex;
    uint cloudSceneWidth;
    uint cloudSceneHeight;
    uint cloudBlockSize;

    // Seconds since the history's frame (the wind's move), the quality tier's step budget, and whether the jitter moves every frame
    // (only with the camera within 250 m of a volumetric layer; farther, a fixed pattern the history keeps still).
    float cloudTimeDelta;
    uint cloudMaxSteps;
    uint cloudAnimatedJitter;
    uint cloudQualityTier;

    // K3b: the revealed pixels' trace (pixels without a usable history, traced in full this frame: off screen a frame ago, or
    // behind geometry nearer than the cloud), its depth, the per-frame counter (1x1) and the cap on the pixels it traces.
    uint cloudRevealedOutputIndex;
    uint cloudRevealedDepthOutputIndex;
    uint cloudRevealedIndex;
    uint cloudRevealedDepthIndex;
    uint cloudRevealCounterIndex;
    uint cloudRevealCap;
    // Clouds pass 2: the DLSS motion vectors CSCloudMotion adds the clouds' wind to (render extent, UAV).
    uint cloudMotionOutputIndex;
    // Clouds pass 2: experiment switches past the debug flags' 32 bits (bit 0: cumulonimbus towers, ENGINE_CLOUDS_CB_TOWERS=1).
    uint cloudExperimentFlags;

    // Atmosphere S-20: the Weather Field (SkyCloudFieldColumn). Two atlases (Local, Regional) of width x (width x 16) RGBA16F texels:
    // per state (2) per layer (4) two parts, each a width x width slice. The older and newer states' first slices, the blend between
    // them, and per grid its world-km corner, texel size and width; the mean column beyond the Regional grid per layer and part.
    uint fieldLocalIndex;
    uint fieldRegionalIndex;
    uint fieldOlderState;
    uint fieldNewerState;

    float2 fieldLocalOrigin;
    float fieldLocalCell;
    uint fieldLocalSize;

    float2 fieldRegionalOrigin;
    float fieldRegionalCell;
    uint fieldRegionalSize;

    float fieldBlend;
    uint fieldActive;
    uint fieldPad0;
    uint fieldPad1;

    float4 fieldMean[SKY_CLOUD_FIELD_LAYERS * 2u];

    // Clouds pass 2 (Josh 18:25Z): the older state's own grids and mean (the fields above are the newer state's).
    float2 fieldOlderLocalOrigin;
    float fieldOlderLocalCell;
    uint fieldOlderLocalSize;

    float2 fieldOlderRegionalOrigin;
    float fieldOlderRegionalCell;
    uint fieldOlderRegionalSize;

    float4 fieldOlderMean[SKY_CLOUD_FIELD_LAYERS * 2u];
}

// Linear, wrapping (the noise volumes tile).
SamplerState cloudNoiseSampler : register(s1);

// ---- Hashes and tileable noise (generation; CloudNoise.cpp mirrors these exactly) ---------------------------------------------------

uint SkyCloudHash(uint x)
{
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

float3 SkyCloudHash3(uint3 cell, uint seed)
{
    const uint h = SkyCloudHash(cell.x ^ SkyCloudHash(cell.y ^ SkyCloudHash(cell.z ^ seed)));
    const uint h1 = SkyCloudHash(h);
    const uint h2 = SkyCloudHash(h1);
    return float3(float(h >> 8), float(h1 >> 8), float(h2 >> 8)) * (1.0f / 16777216.0f);
}

uint3 SkyCloudWrap(int3 cell, uint period)
{
    const int p = int(period);
    return uint3((cell % p + p) % p);
}

// Inverted F1 Worley noise, tileable with `period` cells over p in [0, period).
float SkyCloudWorley(float3 p, uint period, uint seed)
{
    const float3 cell = floor(p);
    const float3 fraction = p - cell;
    float best = 1.0e9f;

    [unroll]
    for(int z = -1; z <= 1; ++z)
    {
        [unroll]
        for(int y = -1; y <= 1; ++y)
        {
            [unroll]
            for(int x = -1; x <= 1; ++x)
            {
                const int3 offset = int3(x, y, z);
                const float3 feature = float3(offset) + SkyCloudHash3(SkyCloudWrap(int3(cell) + offset, period), seed);
                const float3 delta = feature - fraction;
                best = min(best, dot(delta, delta));
            }
        }
    }

    return saturate(1.0f - sqrt(best));
}

// Gradient (Perlin) noise in about [-1, 1], tileable with `period` lattice cells.
float SkyCloudPerlin(float3 p, uint period, uint seed)
{
    const float3 cell = floor(p);
    const float3 f = p - cell;
    const float3 u = f * f * f * (f * (f * 6.0f - 15.0f) + 10.0f);
    float corners[8];

    [unroll]
    for(uint index = 0u; index < 8u; ++index)
    {
        const int3 corner = int3(index & 1u, (index >> 1u) & 1u, (index >> 2u) & 1u);
        const float3 gradient = normalize(SkyCloudHash3(SkyCloudWrap(int3(cell) + corner, period), seed) * 2.0f - 1.0f + 1.0e-4f);
        corners[index] = dot(gradient, f - float3(corner));
    }

    const float x0 = lerp(corners[0], corners[1], u.x);
    const float x1 = lerp(corners[2], corners[3], u.x);
    const float x2 = lerp(corners[4], corners[5], u.x);
    const float x3 = lerp(corners[6], corners[7], u.x);
    return lerp(lerp(x0, x1, u.y), lerp(x2, x3, u.y), u.z) * 1.4f;
}

// Perlin fBm over `octaves` octaves from `period` cells, in about [0, 1].
float SkyCloudPerlinFbm(float3 p, uint period, uint octaves, uint seed)
{
    float sum = 0.0f;
    float amplitude = 1.0f;
    float total = 0.0f;

    for(uint octave = 0u; octave < octaves; ++octave)
    {
        const uint octavePeriod = period << octave;
        sum += amplitude * SkyCloudPerlin(p * float(octavePeriod), octavePeriod, seed + octave);
        total += amplitude;
        amplitude *= 0.5f;
    }

    return saturate(sum / total * 0.5f + 0.5f);
}

float SkyCloudRemap(float value, float oldMinimum, float oldMaximum, float newMinimum, float newMaximum)
{
    return newMinimum + (value - oldMinimum) / max(oldMaximum - oldMinimum, 1.0e-5f) * (newMaximum - newMinimum);
}

// The 3D curl of three tileable Perlin fields (period cells over the unit tile), by central differences; about unit scale.
float3 SkyCloudCurl3(float3 p, uint period, uint seed)
{
    const float e = 0.25f / float(period);
    const float3 scaled = p * float(period);
    const float s = float(period);
    const float3 dx = float3(e, 0.0f, 0.0f) * s;
    const float3 dy = float3(0.0f, e, 0.0f) * s;
    const float3 dz = float3(0.0f, 0.0f, e) * s;
    // Fields A (seed), B (seed + 1), C (seed + 2); curl = (dC/dy - dB/dz, dA/dz - dC/dx, dB/dx - dA/dy).
    const float dCdy = SkyCloudPerlin(scaled + dy, period, seed + 2u) - SkyCloudPerlin(scaled - dy, period, seed + 2u);
    const float dBdz = SkyCloudPerlin(scaled + dz, period, seed + 1u) - SkyCloudPerlin(scaled - dz, period, seed + 1u);
    const float dAdz = SkyCloudPerlin(scaled + dz, period, seed) - SkyCloudPerlin(scaled - dz, period, seed);
    const float dCdx = SkyCloudPerlin(scaled + dx, period, seed + 2u) - SkyCloudPerlin(scaled - dx, period, seed + 2u);
    const float dBdx = SkyCloudPerlin(scaled + dx, period, seed + 1u) - SkyCloudPerlin(scaled - dx, period, seed + 1u);
    const float dAdy = SkyCloudPerlin(scaled + dy, period, seed) - SkyCloudPerlin(scaled - dy, period, seed);
    return float3(dCdy - dBdz, dAdz - dCdx, dBdx - dAdy) / (2.0f * e * s) * 0.25f;
}

// ---- Generation: every mip is the mean of stratified evaluations over its texel (at most 4 per axis) ---------------------------------

// The shape volume's texel at p in [0, 1)^3: r a Perlin-Worley base spread to about uniform on [0, 1], gba inverted Worley at 4, 8 and 16
// cells per tile.
float4 SkyCloudShapeTexel(float3 p)
{
    const float perlin = SkyCloudPerlinFbm(p, 4u, 4u, 17u);
    const float worley4 = SkyCloudWorley(p * 4.0f, 4u, 101u);
    const float worley8 = SkyCloudWorley(p * 8.0f, 8u, 202u);
    const float worley16 = SkyCloudWorley(p * 16.0f, 16u, 303u);
    const float worleyFbm = worley4 * 0.625f + worley8 * 0.25f + worley16 * 0.125f;
    const float perlinWorley = saturate(SkyCloudRemap(perlin, 0.0f, 1.0f, worleyFbm, 1.0f));
    // The Perlin-Worley field spans about 0.61 to 0.86 between its 5th and 95th percentiles (a CPU replica, S5 report §12).
    return float4(saturate((perlinWorley - 0.6f) / 0.28f), worley4, worley8, worley16);
}

// The detail volume's texel: r, g billowy inverted Worley fBm (2-4-8 and 4-8-16 cells), b, a curly: the same Worley fBm at 2 and 4
// cells evaluated on a curl-distorted position (wisps).
float4 SkyCloudDetailTexel(float3 p)
{
    const float billow0 = SkyCloudWorley(p * 2.0f, 2u, 404u) * 0.625f + SkyCloudWorley(p * 4.0f, 4u, 505u) * 0.25f +
        SkyCloudWorley(p * 8.0f, 8u, 606u) * 0.125f;
    const float billow1 = SkyCloudWorley(p * 4.0f, 4u, 707u) * 0.625f + SkyCloudWorley(p * 8.0f, 8u, 808u) * 0.25f +
        SkyCloudWorley(p * 16.0f, 16u, 909u) * 0.125f;
    const float3 curled = p + SkyCloudCurl3(p, 2u, 1101u) * 0.18f;
    const float curly0 = SkyCloudWorley(curled * 2.0f, 2u, 1201u) * 0.7f + SkyCloudWorley(curled * 4.0f, 4u, 1301u) * 0.3f;
    const float3 curled1 = p + SkyCloudCurl3(p, 4u, 1401u) * 0.09f;
    const float curly1 = SkyCloudWorley(curled1 * 4.0f, 4u, 1501u) * 0.7f + SkyCloudWorley(curled1 * 8.0f, 8u, 1601u) * 0.3f;
    return float4(billow0, billow1, curly0, curly1);
}

// The 2D curl field's texel (x, z in about [-1, 1]): the curl of a tileable Perlin fBm in the plane.
float2 SkyCloudCurlTexel(float2 p)
{
    const float e = 0.5f / 128.0f;
    const float dndx = SkyCloudPerlinFbm(float3(p.x + e, p.y, 0.25f), 4u, 3u, 2101u) -
        SkyCloudPerlinFbm(float3(p.x - e, p.y, 0.25f), 4u, 3u, 2101u);
    const float dndy = SkyCloudPerlinFbm(float3(p.x, p.y + e, 0.25f), 4u, 3u, 2101u) -
        SkyCloudPerlinFbm(float3(p.x, p.y - e, 0.25f), 4u, 3u, 2101u);
    return clamp(float2(dndy, -dndx) / (2.0f * e) * 0.08f, -1.0f, 1.0f);
}

// The weather map's texel (each channel is sampled at its own scale, so their sum repeats far beyond any view):
//   r  large-scale coverage (Perlin fBm from 2 cells: weather systems), g  mid-scale coverage (Perlin fBm from 4 cells),
//   b  islands (Perlin-Worley: separate cumulus puffs), a  precipitation (K6; Perlin fBm from 3 cells).
float4 SkyCloudWeatherTexel(float2 p)
{
    const float3 q = float3(p, 0.5f);
    const float large = SkyCloudPerlinFbm(q, 2u, 3u, 3101u);
    const float mid = SkyCloudPerlinFbm(q, 4u, 3u, 3201u);
    const float perlin = SkyCloudPerlinFbm(q, 4u, 3u, 3301u);
    const float worley = SkyCloudWorley(q * 8.0f, 8u, 3401u) * 0.7f + SkyCloudWorley(q * 16.0f, 16u, 3501u) * 0.3f;
    const float island = saturate(SkyCloudRemap(perlin, 0.0f, 1.0f, worley, 1.0f));
    const float rain = SkyCloudPerlinFbm(q, 3u, 2u, 3601u);
    // Spread the Perlin fBm (about 0.3-0.7) to about uniform on [0, 1].
    return float4(saturate((large - 0.5f) * 2.6f + 0.5f), saturate((mid - 0.5f) * 2.6f + 0.5f),
        saturate((island - 0.55f) / 0.4f), saturate((rain - 0.5f) * 2.6f + 0.5f));
}

uint SkyCloudGenerationSamples()
{
    return min(1u << min(cloudNoiseMip, 2u), 4u);
}

[numthreads(4, 4, 4)]
void CSCloudShapeNoise(uint3 dispatchThread : SV_DispatchThreadID)
{
    if(any(dispatchThread >= cloudNoiseSize))
    {
        return;
    }

    const uint samples = SkyCloudGenerationSamples();
    float4 sum = float4(0.0f, 0.0f, 0.0f, 0.0f);

    for(uint index = 0u; index < samples * samples * samples; ++index)
    {
        const float3 sub = (float3(index % samples, (index / samples) % samples, index / (samples * samples)) + 0.5f) / float(samples);
        sum += SkyCloudShapeTexel((float3(dispatchThread) + sub) / float(cloudNoiseSize));
    }

    RWTexture3D<unorm float4> output = ResourceDescriptorHeap[cloudNoiseOutputIndex];
    output[dispatchThread] = sum / float(samples * samples * samples);
}

[numthreads(4, 4, 4)]
void CSCloudDetailNoise(uint3 dispatchThread : SV_DispatchThreadID)
{
    if(any(dispatchThread >= cloudNoiseSize))
    {
        return;
    }

    const uint samples = SkyCloudGenerationSamples();
    float4 sum = float4(0.0f, 0.0f, 0.0f, 0.0f);

    for(uint index = 0u; index < samples * samples * samples; ++index)
    {
        const float3 sub = (float3(index % samples, (index / samples) % samples, index / (samples * samples)) + 0.5f) / float(samples);
        sum += SkyCloudDetailTexel((float3(dispatchThread) + sub) / float(cloudNoiseSize));
    }

    RWTexture3D<unorm float4> output = ResourceDescriptorHeap[cloudNoiseOutputIndex];
    output[dispatchThread] = sum / float(samples * samples * samples);
}

[numthreads(8, 8, 1)]
void CSCloudCurlNoise(uint3 dispatchThread : SV_DispatchThreadID)
{
    if(any(dispatchThread.xy >= cloudNoiseSize))
    {
        return;
    }

    const uint samples = SkyCloudGenerationSamples();
    float2 sum = float2(0.0f, 0.0f);

    for(uint index = 0u; index < samples * samples; ++index)
    {
        const float2 sub = (float2(index % samples, index / samples) + 0.5f) / float(samples);
        sum += SkyCloudCurlTexel((float2(dispatchThread.xy) + sub) / float(cloudNoiseSize));
    }

    RWTexture2D<float2> output = ResourceDescriptorHeap[cloudNoiseOutputIndex];
    output[dispatchThread.xy] = sum / float(samples * samples);
}

[numthreads(8, 8, 1)]
void CSCloudWeather(uint3 dispatchThread : SV_DispatchThreadID)
{
    if(any(dispatchThread.xy >= cloudNoiseSize))
    {
        return;
    }

    const uint samples = SkyCloudGenerationSamples();
    float4 sum = float4(0.0f, 0.0f, 0.0f, 0.0f);

    for(uint index = 0u; index < samples * samples; ++index)
    {
        const float2 sub = (float2(index % samples, index / samples) + 0.5f) / float(samples);
        sum += SkyCloudWeatherTexel((float2(dispatchThread.xy) + sub) / float(cloudNoiseSize));
    }

    RWTexture2D<unorm float4> output = ResourceDescriptorHeap[cloudNoiseOutputIndex];
    output[dispatchThread.xy] = sum / float(samples * samples);
}

// ---- Types ---------------------------------------------------------------------------------------------------------------------------
// The type LUT: one row per type (CloudTypes in SkyAtmosphere.cpp, the same order), 64 heights across the layer:
//   r  the density profile (a base half rising from the layer's bottom, a top half falling to its top)
//   g  the erosion strength (times the layer's erosion)
//   b  wispy (0) to billowy (1) detail
//   a  ambient occlusion (the share of the sky's ambient light reaching that height)
static const uint SKY_CLOUD_TYPE_STRATUS = 0u;
static const uint SKY_CLOUD_TYPE_STRATOCUMULUS = 1u;
static const uint SKY_CLOUD_TYPE_CUMULUS = 2u;
static const uint SKY_CLOUD_TYPE_CUMULONIMBUS = 3u;
static const uint SKY_CLOUD_TYPE_ALTOCUMULUS = 4u;
static const uint SKY_CLOUD_TYPE_CIRRUS = 5u;
// Ten types (2026-12-16): the CloudType order less Automatic (rows 6-9 of the type LUT).
static const uint SKY_CLOUD_TYPE_NIMBOSTRATUS = 6u;
static const uint SKY_CLOUD_TYPE_ALTOSTRATUS = 7u;
static const uint SKY_CLOUD_TYPE_CIRROSTRATUS = 8u;
static const uint SKY_CLOUD_TYPE_CIRROCUMULUS = 9u;

// Ten types T3: the species and varieties (CloudSpecies, CloudVariety; a layer's speciesVariety).
static const uint SKY_CLOUD_SPECIES_HUMILIS = 1u;
static const uint SKY_CLOUD_SPECIES_MEDIOCRIS = 2u;
static const uint SKY_CLOUD_SPECIES_CONGESTUS = 3u;
static const uint SKY_CLOUD_SPECIES_FRACTUS = 4u;
static const uint SKY_CLOUD_SPECIES_NEBULOSUS = 5u;
static const uint SKY_CLOUD_SPECIES_STRATIFORMIS = 6u;
static const uint SKY_CLOUD_SPECIES_CASTELLANUS = 7u;
static const uint SKY_CLOUD_SPECIES_FLOCCUS = 8u;
static const uint SKY_CLOUD_SPECIES_LENTICULARIS = 9u;
static const uint SKY_CLOUD_SPECIES_FIBRATUS = 10u;
static const uint SKY_CLOUD_SPECIES_UNCINUS = 11u;
static const uint SKY_CLOUD_SPECIES_SPISSATUS = 12u;
static const uint SKY_CLOUD_SPECIES_CALVUS = 13u;
static const uint SKY_CLOUD_SPECIES_CAPILLATUS = 14u;
static const uint SKY_CLOUD_VARIETY_UNDULATUS = 1u;
static const uint SKY_CLOUD_VARIETY_RADIATUS = 2u;
static const uint SKY_CLOUD_VARIETY_LACUNOSUS = 3u;
static const uint SKY_CLOUD_VARIETY_TRANSLUCIDUS = 4u;
static const uint SKY_CLOUD_VARIETY_OPACUS = 5u;

// The cumulus look (Reference look, 2026-12-13): Cumulus layers get pillows added to the shape, billows eroded with the Worley
// distance, erosion that carves the gaps between the billows (not the billows themselves) and a density that reaches full a short way
// inside the cut. The other types keep the shared detail: stratus and stratocumulus decks really are diffuse at their boundaries, and
// cumulonimbus keeps its tuning until it gets its own pass.
// Clouds pass 2, volume look (Josh 20:08-20:12Z, "painted look", experimental, off by default; ENGINE_CLOUDS_VOLUME_LOOK=1 or the
// Editor's Sky > Clouds checkbox): cumulus read as smooth painted putty because every visible point was at the surface. The density
// reached full within a few tens of metres of the eroded surface (an optical depth of ~5 inside ~25 m at the Cloudy preset's 120/km),
// the light was evaluated once per ~26 m (a quarter coarse step) and the ambient saw no local geometry, so a pixel showed one light
// sample on a thresholded surface. Six parts, each its own bit (ENGINE_CLOUDS_VOLUME_LOOK=<mask of 1 2 4 8 16 32> picks them):
//   RAMP   the density builds up over the outer half of the eroded range (a translucent outer layer tens to ~150 m deep) instead of a
//          quarter of it: the eye sees into the cloud and the light there falls off with depth (bits 24-31: the ramp's slope x32)
//   LIGHT  the light is evaluated every half fine step inside the cloud (was reused over a quarter coarse step)
//   AO     a near full-detail sample 40 m straight up occludes the sky's light: crevices and undersides lose the blue sky, tops keep it
//   CAULI  a cauliflower octave: inverted Worley at 4x the detail frequency (30-125 m balls) carving the outer part of every billow
static const uint SKY_CLOUD_VOLUME_RAMP = 131072u;
static const uint SKY_CLOUD_VOLUME_LIGHT = 262144u;
static const uint SKY_CLOUD_VOLUME_AO = 524288u;
static const uint SKY_CLOUD_VOLUME_CAULI = 1048576u;
//   NEAR   three near sun samples over 0-10, 10-40 and 40-160 m (was 0-40 and 40-160): the mean free path is 4-8 m, so billows of
//          tens of metres shadow themselves only with a sample a few metres out
static const uint SKY_CLOUD_VOLUME_NEAR = 2097152u;
//   GLOW   Nubis Cubed's inner glow (p139/142): looking toward the sun, the multiple scattering's attenuation by the sun-ward depth
//          relaxes with depth inside the cloud (to a fifth at the eroded shape 0.3 and deeper): thin edges stay dark, the body
//          behind them glows
static const uint SKY_CLOUD_VOLUME_GLOW = 4194304u;
// TYPES (Josh 21:36Z: the toggle changed nothing on the other types; on with the look, ENGINE_CLOUDS_VOLUME_TYPES=0 off):
// stratocumulus decks get the cauliflower octave at half strength. Cumulonimbus was tried (the octave plus the billow erosion's gaps)
// and dropped (Ultra A/B 22:30Z, CloudTest_Storm: the deck's holes filled in and straight seams ran across it); the Cb towers plan
// reshapes it. The other parts (LIGHT, AO, NEAR, GLOW) already apply to every volumetric
// type; their density already builds up linearly from the edge (no RAMP needed); cirrus and altocumulus sheets are 2.5D.
static const uint SKY_CLOUD_VOLUME_TYPES = 8388608u;

bool SkyCloudVolumeLook(uint part)
{
    return (cloudDebugFlags & part) != 0u;
}

// The RAMP part's slope: the eroded shape at which a strong cell reaches full density is 1 / slope: 4 by default (Ultra sweep 20:55Z:
// 1.5 and 2.5 blurred the billows; the old crisp ramp also reached full at a quarter, but without the squared start or the margin),
// divided by the Editor's density falloff (Josh 21:38Z; the flags' top byte, the multiple x32) for strong cells only: weak cells
// (small cumulus) never reach full density and a shallower ramp would fade them away.
float SkyCloudVolumeRampSlope(float strength)
{
    // Bits 24-30: the multiple x16 (bit 31: the stratocumulus relief switch).
    const uint code = (cloudDebugFlags >> 24u) & 127u;
    const float falloff = code != 0u ? float(code) / 16.0f : 3.0f;
    return 4.0f / lerp(1.0f, falloff, strength);
}

bool SkyCloudCumulusLook(SkyCloudLayer layer)
{
    const uint type = uint(layer.typeRow * 16.0f);
    return layer.kind != SKY_CLOUD_KIND_LAYER && type == SKY_CLOUD_TYPE_CUMULUS;
}

float4 SkyCloudTypeProfile(uint type, float h)
{
    // Base half: smoothstep from 0 to its end; top half: smoothstep down from its start to 1 (raised by the top's exponent).
    float baseEnd = 0.1f;
    float topStart = 0.6f;
    float topPower = 1.0f;
    float2 erosion = float2(0.6f, 0.9f);
    float2 billow = float2(0.4f, 0.9f);
    float2 occlusion = float2(0.45f, 1.0f);

    if(type == SKY_CLOUD_TYPE_STRATUS)
    {
        baseEnd = 0.12f; topStart = 0.7f; erosion = float2(0.35f, 0.45f); billow = float2(0.25f, 0.4f); occlusion = float2(0.6f, 1.0f);
    }
    else if(type == SKY_CLOUD_TYPE_STRATOCUMULUS)
    {
        baseEnd = 0.07f; topStart = 0.45f; topPower = 1.3f; erosion = float2(0.5f, 0.85f); billow = float2(0.35f, 0.95f);
        occlusion = float2(0.45f, 1.0f);
    }
    else if(type == SKY_CLOUD_TYPE_CUMULUS)
    {
        baseEnd = 0.05f; topStart = 0.15f; topPower = 1.6f; erosion = float2(0.55f, 1.0f); billow = float2(0.2f, 1.0f);
        occlusion = float2(0.3f, 1.0f);
    }
    else if(type == SKY_CLOUD_TYPE_CUMULONIMBUS)
    {
        baseEnd = 0.04f; topStart = 0.82f; topPower = 1.0f; erosion = float2(0.5f, 0.9f); billow = float2(0.3f, 0.9f);
        occlusion = float2(0.2f, 1.0f);
    }
    else if(type == SKY_CLOUD_TYPE_ALTOCUMULUS)
    {
        baseEnd = 0.2f; topStart = 0.55f; erosion = float2(0.7f, 0.9f); billow = float2(0.85f, 1.0f); occlusion = float2(0.7f, 1.0f);
    }
    else if(type == SKY_CLOUD_TYPE_CIRRUS)
    {
        baseEnd = 0.3f; topStart = 0.6f; erosion = float2(0.9f, 1.0f); billow = float2(0.0f, 0.1f); occlusion = float2(0.9f, 1.0f);
    }
    // Ten types (Josh's chart 2026-12-16). Nimbostratus: one deep, dark, uniform mass from near the ground to the mid levels (a sharp
    // base; little erosion or billowing; deep occlusion). Altostratus: a smooth, slightly lumpy mid sheet. Cirrostratus: a smooth thin
    // veil (little erosion, no billows). Cirrocumulus: tiny billowed cells (Altocumulus's profile, more eroded).
    else if(type == SKY_CLOUD_TYPE_NIMBOSTRATUS)
    {
        baseEnd = 0.03f; topStart = 0.75f; erosion = float2(0.3f, 0.5f); billow = float2(0.2f, 0.4f); occlusion = float2(0.4f, 1.0f);
    }
    else if(type == SKY_CLOUD_TYPE_ALTOSTRATUS)
    {
        baseEnd = 0.15f; topStart = 0.65f; erosion = float2(0.4f, 0.55f); billow = float2(0.2f, 0.35f); occlusion = float2(0.7f, 1.0f);
    }
    else if(type == SKY_CLOUD_TYPE_CIRROSTRATUS)
    {
        baseEnd = 0.3f; topStart = 0.6f; erosion = float2(0.3f, 0.4f); billow = float2(0.0f, 0.05f); occlusion = float2(0.95f, 1.0f);
    }
    else if(type == SKY_CLOUD_TYPE_CIRROCUMULUS)
    {
        baseEnd = 0.25f; topStart = 0.5f; erosion = float2(0.75f, 0.9f); billow = float2(0.9f, 1.0f); occlusion = float2(0.85f, 1.0f);
    }

    const float base = smoothstep(0.0f, baseEnd, h);
    const float top = pow(saturate(1.0f - smoothstep(topStart, 1.0f, h)), topPower);
    return float4(base * top, lerp(erosion.x, erosion.y, h), lerp(billow.x, billow.y, saturate(h * 1.4f)),
        lerp(occlusion.x, occlusion.y, pow(saturate(h), 0.6f)));
}

[numthreads(8, 8, 1)]
void CSCloudTypeLut(uint3 dispatchThread : SV_DispatchThreadID)
{
    if(dispatchThread.x >= 64u || dispatchThread.y >= 16u)
    {
        return;
    }

    RWTexture2D<float4> output = ResourceDescriptorHeap[cloudNoiseOutputIndex];
    output[dispatchThread.xy] = SkyCloudTypeProfile(dispatchThread.y, (float(dispatchThread.x) + 0.5f) / 64.0f);
}

// ---- Density ------------------------------------------------------------------------------------------------------------------

// The noise mip for a footprint (km) and a texture's texels per km.
float SkyCloudMip(float footprintKm, float texelsPerKm)
{
    return max(log2(max(footprintKm * texelsPerKm, 1.0f)), 0.0f);
}

// ---- Weather Field (atmosphere S-20, build/atmosphere/DESIGN.md §5.1) ---------------------------------------------------------------
// A layer driven by the field reads its column per world position instead of its own constant base, depth and cover: the field's Local
// grid (2 km texels around the World) over its Regional grid (20 km) over the mean column, each blended into the next over its outer
// two texels, interpolated in time between the field's older and newer state. The renderer keeps everything below a texel.

struct SkyCloudColumn
{
    // km above sea level, km, 0-1, the type within the slot family (0-1).
    float base;
    float depth;
    float cover;
    float form;
    // 0-1, mm/h, 0-1, and the density relative to the layer's (part 1).
    float instability;
    float precipitation;
    float anvil;
    float densityScale;
};

// Lossless candidate L1 (2026-12-17): true only in CSCloudTraceLean, the trace the CPU picks when no two volumetric shells overlap and
// no layer has Cb towers. Each entry point is compiled on its own, so the merged-span paths (overlapping layers) and the storm-cell
// code below fold away in that kernel (their cost was code size and registers, not work: a runtime branch around them gained nothing).
static bool g_skyCloudLean = false;
// Compile time (2026-12-18): Reference's light columns (SkyCloudColumnDepths at full detail, inlined at every light-volume read)
// were ~90% of the trace kernels' DXC time (CSCloudTrace 32-40 s). Only CSCloudTraceReference, the trace the renderer binds at
// Reference, compiles them; every other kernel runs below Reference (the environment, shadow and light-volume passes at tier 0).
static bool g_skyCloudReferenceKernel = false;

// The weight of a grid at a world position: 1 inside, 0 outside, a smoothstep over its outer two texels.
float SkyCloudFieldGridWeight(float2 xz, float2 origin, float cell, uint size)
{
    const float2 texel = (xz - origin) / cell;
    const float inset = min(min(texel.x, texel.y), min(float(size) - texel.x, float(size) - texel.y));
    return smoothstep(0.0f, 1.0f, inset * 0.5f);
}

// One part of one layer of one state (its first slice in the atlases) from a grid's atlas. The texel position is clamped inside
// its slice so the bilinear filter never reads the neighbouring slice.
float4 SkyCloudFieldTexel(uint atlasIndex, float2 xz, float2 origin, float cell, uint size, uint state, uint layerPart)
{
    Texture2D<float4> atlas = ResourceDescriptorHeap[atlasIndex];
    const float2 texel = clamp((xz - origin) / cell, 0.5f, float(size) - 0.5f);
    const float sliceHeight = float(size);
    const float atlasHeight = sliceHeight * float(SKY_CLOUD_FIELD_LAYERS * 2u * 2u);
    const float row = float(state * SKY_CLOUD_FIELD_LAYERS * 2u + layerPart) * sliceHeight + texel.y;
    return atlas.SampleLevel(lutSampler, float2(texel.x / float(size), row / atlasHeight), 0.0f);
}

// One part of a layer's column at world xz (km) in one state: its mean, its Regional grid over it, its Local grid over that.
float4 SkyCloudFieldStatePart(uint layerPart, float2 xz, uint state, float4 mean, float2 localOrigin, float localCell, uint localSize,
    float2 regionalOrigin, float regionalCell, uint regionalSize)
{
    float4 value = mean;
    // A state without the grid (the provisional start's Local grid) has size 0 (and no cell).
    const float regionalWeight = regionalSize > 0u ?
        SkyCloudFieldGridWeight(xz, regionalOrigin, regionalCell, regionalSize) : 0.0f;

    if(regionalWeight > 0.0f)
    {
        value = lerp(value, SkyCloudFieldTexel(fieldRegionalIndex, xz, regionalOrigin, regionalCell, regionalSize, state, layerPart),
            regionalWeight);
    }

    const float localWeight = localSize > 0u ? SkyCloudFieldGridWeight(xz, localOrigin, localCell, localSize) : 0.0f;

    if(localWeight > 0.0f)
    {
        value = lerp(value, SkyCloudFieldTexel(fieldLocalIndex, xz, localOrigin, localCell, localSize, state, layerPart), localWeight);
    }

    return value;
}

// One part of a layer's column at world xz (km): the two states, each on its own grids, blended (Clouds pass 2, Josh 18:25Z: a
// state on other grids, the provisional simulated start's, draws exactly as it did when the full start's arrives).
float4 SkyCloudFieldPart(uint fieldLayer, uint part, float2 xz)
{
    const uint layerPart = fieldLayer * 2u + part;
    float4 older = 0.0f;
    float4 newer = 0.0f;

    if(fieldBlend < 1.0f)
    {
        older = SkyCloudFieldStatePart(layerPart, xz, fieldOlderState, fieldOlderMean[layerPart], fieldOlderLocalOrigin,
            fieldOlderLocalCell, fieldOlderLocalSize, fieldOlderRegionalOrigin, fieldOlderRegionalCell, fieldOlderRegionalSize);
    }

    if(fieldBlend > 0.0f)
    {
        newer = SkyCloudFieldStatePart(layerPart, xz, fieldNewerState, fieldMean[layerPart], fieldLocalOrigin, fieldLocalCell,
            fieldLocalSize, fieldRegionalOrigin, fieldRegionalCell, fieldRegionalSize);
    }

    return lerp(older, newer, fieldBlend);
}

bool SkyCloudUsesField(SkyCloudLayer layer)
{
    return fieldActive != 0u && layer.fieldLayer != SKY_CLOUD_NO_FIELD;
}

// The layer's column at world xz (km). Without the field: the layer's own values (its whole shell, its cover).
SkyCloudColumn SkyCloudFieldColumn(SkyCloudLayer layer, float2 xz)
{
    SkyCloudColumn column;
    column.base = layer.bottomRadius - bottomRadius;
    column.depth = layer.topRadius - layer.bottomRadius;
    column.cover = layer.coverage;
    column.form = 0.0f;
    column.instability = 0.0f;
    column.precipitation = 0.0f;
    column.anvil = layer.anvil;
    column.densityScale = 1.0f;

    if(!SkyCloudUsesField(layer))
    {
        return column;
    }

    const float4 part0 = SkyCloudFieldPart(layer.fieldLayer, 0u, xz);
    column.base = part0.x;
    column.depth = part0.y;
    column.cover = saturate(part0.z);
    column.form = saturate(part0.w);

    // A simulated convective slot's anvil follows its form (congestus 0.5: none, cumulonimbus 1: full), so the cheap and the full
    // density agree on it.
    if(layer.fieldForm != 0u)
    {
        column.anvil = saturate(column.form * 2.0f - 1.0f);
    }

    // Part 1 in the cheap density too, so the empty-space skipping and the light samples see the same density scale.
    const float4 part1 = SkyCloudFieldPart(layer.fieldLayer, 1u, xz);
    column.instability = saturate(part1.x);
    column.precipitation = max(part1.y, 0.0f);
    column.densityScale = max(part1.w, 0.0f);
    return column;
}

// Clouds pass 2: how far (km, vertically) a point of a field-driven layer lies outside its column's base and top: 0 inside, 1e3 where
// the column is empty. depthKm: the column's depth (within the shell), for the march's coarse step.
float SkyCloudMarchColumnGap(SkyCloudLayer layer, float3 worldKm, out float depthKm)
{
    const float4 part0 = SkyCloudFieldPart(layer.fieldLayer, 0u, worldKm.xz);
    depthKm = clamp(part0.y, 0.1f, layer.topRadius - layer.bottomRadius);

    if(part0.z <= 0.0f || part0.y <= 0.0f)
    {
        return 1.0e3f;
    }

    return max(max(part0.x - worldKm.y, worldKm.y - (part0.x + part0.y)), 0.0f);
}

// Clouds pass 2 (Josh 14:51Z, SunsetDeck's upper layer: 'opaque flat orange blobs with darker centres'): a 2D layer stands for
// a sheet a few hundred metres thick of cells about a kilometre across, so a slant path through it is bounded by the cells'
// width, not by 1 / cos: at most 4x the vertical depth (was 20x at the horizon and at a setting sun). Seen low, every thin edge
// had gone opaque, and a sun at the horizon left the cells' centres no direct light (the dark centres, no glow toward the sun).
static const float SKY_CLOUD_SHEET_MAX_SLANT = 4.0f;

float SkyCloudSheetSlant(float cosine)
{
    return min(1.0f / max(abs(cosine), 0.05f), SKY_CLOUD_SHEET_MAX_SLANT);
}

// A 2D layer's vertical optical depth at a point of normalized density: the sheet thins toward a cell's edge as well as thinning
// out (thickness x extinction), so the edges are translucent and the cores keep the layer's full depth (was linear in density).
float SkyCloudSheetDepth(float density, float layerDensity)
{
    return layerDensity * density * (0.25f + 0.75f * saturate(density));
}

// Clouds pass 2: a field-driven layer's light takes the height fraction within the column at worldKm and the column's cover (its
// shell is the whole field's envelope: the shell's height fraction and the layer's mean cover lit the column's base and top anywhere).
// Other layers: their own.
void SkyCloudLightColumn(SkyCloudLayer layer, float3 worldKm, inout float heightFraction, out float cover)
{
    cover = layer.coverage;

    if(SkyCloudUsesField(layer))
    {
        const float4 part0 = SkyCloudFieldPart(layer.fieldLayer, 0u, worldKm.xz);
        cover = saturate(part0.z);

        if(layer.kind != SKY_CLOUD_KIND_LAYER)
        {
            heightFraction = saturate((worldKm.y - part0.x) / max(part0.y, 1.0e-3f));
        }
    }
}

// The weather at world xz (km): the local coverage (0-1) of a layer and its precipitation. The large and mid channels move with the
// layer's wind at a fifth of its speed (weather systems drift slower than the puffs), each sampled at its own scale. baseCoverage: the
// layer's own coverage, or the Weather Field's column cover.
float SkyCloudCoverage(SkyCloudLayer layer, float baseCoverage, float2 xz, float footprintKm)
{
    Texture2D<float4> weather = ResourceDescriptorHeap[weatherIndex];
    const float2 drift = layer.windOffset * 0.2f;
    const float large = weather.SampleLevel(cloudNoiseSampler, (xz + drift) / 97.0f, SkyCloudMip(footprintKm, 512.0f / 97.0f)).r;
    const float mid = weather.SampleLevel(cloudNoiseSampler, (xz + drift) / 13.7f + 0.37f, SkyCloudMip(footprintKm, 512.0f / 13.7f)).g;
    float coverage = baseCoverage + ((large - 0.5f) * 0.75f + (mid - 0.5f) * 0.35f) * layer.weatherSwing;

    // Real-world presets follow-up (Cloudy: the altocumulus at 0.3 cover read as evenly scattered popcorn): the cellular mid and high
    // types (altocumulus, cirrocumulus) come in patches. At partial cover their cells are gathered into ~6-period patches (~18 km
    // for a 3 km Ac) where the cover is nearly doubled, with clear sky between, instead of every cell thinned alike (the island
    // field at 1.6 periods only thinned each cell). The mean cover stays about the same.
    const uint coverageType = uint(layer.typeRow * 16.0f);

    if((coverageType == SKY_CLOUD_TYPE_ALTOCUMULUS || coverageType == SKY_CLOUD_TYPE_CIRROCUMULUS) && baseCoverage < 0.7f)
    {
        const float patchScale = 6.0f / layer.shapeFrequency;
        const float patch = weather.SampleLevel(cloudNoiseSampler, (xz + layer.windOffset) / patchScale + 0.29f,
            SkyCloudMip(footprintKm, 512.0f / patchScale)).b;
        const float gather = 1.0f - smoothstep(0.4f, 0.7f, baseCoverage);
        coverage *= lerp(1.0f, smoothstep(0.3f, 0.65f, patch) * 1.9f, gather);
    }

    if(layer.islandWeight > 0.0f)
    {
        const float islandScale = 1.6f / layer.shapeFrequency;
        const float island = weather.SampleLevel(cloudNoiseSampler, (xz + layer.windOffset) / islandScale + 0.61f,
            SkyCloudMip(footprintKm, 512.0f / islandScale)).b;
        coverage *= lerp(1.0f, saturate(island * 1.5f + 0.15f), layer.islandWeight);
    }

    return saturate(coverage);
}

// Normalized density (0-1) at world position (km: x, altitude, z) and height fraction in the layer, at the noise mip of a footprint
// (km). Cheap: the shape only (empty-space skipping and the long light samples); full: eroded by the curl-distorted detail.
//   base     = remap(PerlinWorley, -(1 - Worley fBm), 1, 0, 1) x profile(type, h)
//   coverage = the weather's local coverage, raised toward an anvil near the top (Cumulonimbus)
//   density  = remap(base, 1 - coverage, 1, 0, 1) x coverage, then eroded: remap(density, detail x erosion(type, h), 1, 0, 1)
// Reference look E (2026-12-13), Cumulus: wisps, a thin torn skirt just outside the cloud's surface (and in the gaps the erosion
// carved), so edges thin out into see-through shreds without rippling the surface itself (a curl-distorted fringe on the surface
// did). skirt: 1 at the surface, 0 a short way outside. The shreds are the curled detail's cell walls (filaments, not balls),
// stretched along the wind, at 1.5x the detail frequency; at most an eighth of the cloud's full density.
float SkyCloudWispDensity(SkyCloudLayer layer, float2 xz, float altitude, float footprintKm, float skirt);

// Cumulonimbus towers (PLAN_SC_CB C1-C3, Josh 18:21Z / AC8 reference; ENGINE_CLOUDS_CB_TOWERS=1): a Cb layer as discrete storm cells
// instead of a noise field. One candidate cell per 24 km grid square (present by the layer's coverage, its centre jittered over the
// middle 60%), each with a core radius of 3-6 km and a top at 75-100% of the layer. Its tower is a stack of turrets (the shape
// volume's 4-cell Worley over a 10 km tile: ~2.5 km turrets, each its own top, skewed so a few reach the cell top) under a radius
// that tapers to a rounded head, leaning downwind with height; from 80% of its top a flat anvil spreads to 2.6x the core radius,
// stretched 1.8x downwind. Returns the cell shape (0 outside, 1 inside, a 0.4 km soft edge), the caller's noise carving it.
// Pass 10: 24 km again (a wide cell's anvil reaches ~19 km downwind; a 12 km grid's 3x3 neighbourhood cut it off in a straight line).
static const float SKY_CLOUD_STORM_GRID_KM = 24.0f;

// The storm cell at a grid square: its presence (by the layer's coverage, thinned in clusters: smooth value noise over 5x5 squares,
// ALU only, so every query of a square agrees and no texture is read for it), centre jitter, core radius and top.
bool SkyCloudStormCell(int2 cell, float presence, float layerDepthKm, out float2 centre, out float radius, out float top)
{
    const float3 random = SkyCloudHash3(uint3(uint2(cell + 32768), 977u), 4111u);
    // Pass 19 (cost): the region is one hash per 3x3 block of squares (72 km), not interpolated value noise (four hashes per cell
    // per sample, 36 of the ~54 hashes a sample spent finding its cells). Cells are sparse, so the blocks' edges do not show.
    const float region = SkyCloudHash3(uint3(uint2(int2(floor((float2(cell) + 0.5f) / 3.0f)) + 32768), 31u), 701u).x;
    const float clustered = presence * 1.6f * smoothstep(0.4f, 0.85f, region);
    const float3 random2 = SkyCloudHash3(uint3(uint2(cell + 32768), 1999u), 5323u);
    // Pass 4: the core radius from the layer's depth, so towers stand taller than they are wide; pass 7: 20-55% of the depth,
    // skewed small, and tops from 55% (young towers, congestus: no anvil below 80%) to the layer top.
    // Pass 10: wider (35-70% of the depth: a mature Cb is about as wide as it is tall; the 20-55% columns read as pillars).
    // Pass 12: sizes from congestus (20%) to wide mature cells (60%), and the top follows the size (small cells are young towers):
    // the distant field read as one repeated mushroom.
    const float size = random2.x * random2.x;
    // Pass 17: the width from at most a 6 km depth, so a real-depth Cb layer (1-11 km, the Stormy preset since 02:35Z) gets towers
    // twice as tall as wide, not the same squat shape scaled up (the 6 km preset drew 4-7 km wide stumps under plates).
    radius = lerp(0.28f, 0.6f, size) * min(layerDepthKm, 6.0f);
    // Pass 17: young towers from 30% (in a 10 km layer, 50% stood 5 km pillars without anvils).
    // Pass 18: about one cell in five mature (top above 80%, an anvil), the rest growing towers (every second cell had an anvil at the
    // same tropopause height: a field of tables to the horizon).
    top = lerp(0.3f, 1.0f, saturate(0.5f * random2.y * random2.y + 0.6f * random2.x));
    centre = (float2(cell) + 0.1f + 0.8f * random.xy) * SKY_CLOUD_STORM_GRID_KM;
    return random.z <= clustered;
}

// Cb cost pass 1: how far (km, horizontally) a point lies from the nearest storm cell's reach (0 inside one): every present cell of
// the 3x3 neighbourhood bounded by a circle around its tower and downwind anvil (centred 2 radii downwind, 3.3 radii + 1.2 km across:
// the tower's widest bulge, 1.46 radii + 0.3 km, and the anvil's ellipse, 1.2 + 4 radii downwind and 2 across, both inside it), plus
// the tower's lean. Cells beyond the neighbourhood are at least ~10 km off (24 km squares, a bound at most 13.4 km): the gap is capped
// there. The march jumps empty space between the storms by it instead of probing every coarse step.
float SkyCloudStormGap(SkyCloudLayer layer, float2 worldXz)
{
    const float layerDepthKm = layer.topRadius - layer.bottomRadius;
    const float2 drifted = worldXz + layer.windOffset;
    const float presence = 0.55f * saturate((layer.coverage - 0.2f) / 0.6f);
    const int2 home = int2(floor(drifted / SKY_CLOUD_STORM_GRID_KM));
    const float leanKm = abs(layer.skew) * 0.25f;
    float gap = 10.0f;

    [unroll]
    for(int index = 0; index < 9; ++index)
    {
        float2 centre;
        float radius;
        float top;

        if(SkyCloudStormCell(home + int2(index % 3 - 1, index / 3 - 1), presence, layerDepthKm, centre, radius, top))
        {
            // The base skirt (1.9 radii + 0.6 km upwind at most) needs 3.9 radii around the bound's downwind centre.
            const float reach = radius * 3.9f + 1.2f + leanKm;
            gap = min(gap, max(length(drifted - centre - layer.windDirection * (radius * 2.0f)) - reach, 0.0f));
        }
    }

    return gap;
}

// Pass 12: anvilShare (out) is how much of the shape is anvil rather than tower (0-1): the caller smooths the anvil's top.
float SkyCloudStormShape(SkyCloudLayer layer, float2 worldXz, float altitudeKm, float h, float footprintKm, out float anvilShare)
{
    anvilShare = 0.0f;
    const float layerDepthKm = layer.topRadius - layer.bottomRadius;
    Texture3D<float4> shapeNoise = ResourceDescriptorHeap[shapeNoiseIndex];
    const float2 drifted = worldXz + layer.windOffset;
    const float2 along = layer.windDirection;
    const float2 across = float2(-along.y, along.x);
    // Pass 2: storms are sparse; pass 10 (Josh 00:50Z: a regular field of mushrooms to the horizon): sparser still.
    const float presence = 0.55f * saturate((layer.coverage - 0.2f) / 0.6f);
    // Pass 7 (variety): a 12 km grid of candidates thinned by a regional field over ~60 km (clusters and lines with clear gaps).
    const int2 home = int2(floor(drifted / SKY_CLOUD_STORM_GRID_KM));
    // Pass 10: the tower leans downwind by a quarter of the layer's skew (the full Cb skew, 2 km over 6, drew tilted pillars).
    const float2 lean = along * (layer.skew * 0.25f * h);
    // Pass 9/10 (cost): the cells once (hashes only), kept for the shape loop; no noise is read where no cell's tower or anvil can
    // reach (a bound on the anvil's downwind ellipse, not a circle around it: the circle covered nearly every point).
    float2 cellCentres[9];
    float cellRadii[9];
    float cellTops[9];
    bool cellPresent[9];
    bool reached = false;

    [unroll]
    for(int index = 0; index < 9; ++index)
    {
        cellPresent[index] = SkyCloudStormCell(home + int2(index % 3 - 1, index / 3 - 1), presence, layerDepthKm, cellCentres[index],
            cellRadii[index], cellTops[index]);
        const float2 offset = drifted - cellCentres[index] - lean;
        const float downwind = dot(offset, along);
        const float sideways = abs(dot(offset, across));
        const float r = cellRadii[index];
        cellPresent[index] = cellPresent[index] && h <= cellTops[index] * 1.04f && sideways < r * 2.1f + 0.8f &&
            downwind > -r * 2.0f - 0.8f && downwind < r * 5.3f + 0.8f;
        reached = reached || cellPresent[index];
    }

    if(!reached)
    {
        return 0.0f;
    }

    // Turrets: the 4-cell Worley (1 at a turret's centre) and each turret's own top from the Perlin-Worley at the same scale.
    const float turretScale = 1.0f / 10.0f;
    const float4 turretNoise = shapeNoise.SampleLevel(cloudNoiseSampler, float3(drifted.x * turretScale, 0.61f, drifted.y * turretScale),
        max(SkyCloudMip(footprintKm, turretScale * 128.0f), 0.0f));
    const float turretTop = lerp(0.55f, 1.0f, pow(saturate(turretNoise.r), 1.5f));
    // Bulges in 3D (1.5 km cells, heights at 1.3x) and stacked turrets (0.75 km cells): the silhouette steps in and out up the tower.
    const float bulgeScale = 1.0f / 6.0f;
    const float4 bulgeNoise = shapeNoise.SampleLevel(cloudNoiseSampler, float3(drifted.x * bulgeScale, altitudeKm * bulgeScale * 1.3f + 0.17f,
        drifted.y * bulgeScale), max(SkyCloudMip(footprintKm, bulgeScale * 128.0f), 0.0f));
    const float stackScale = 1.0f / 3.0f;
    const float4 stackNoise = shapeNoise.SampleLevel(cloudNoiseSampler, float3(drifted.x * stackScale, altitudeKm * stackScale * 1.3f + 0.53f,
        drifted.y * stackScale), max(SkyCloudMip(footprintKm, stackScale * 128.0f), 0.0f));
    // Pass 14: the small octave as Perlin-Worley (.r, continuous lobes); its Worley (.g, isolated balls of one size) dotted the big
    // bodies with polka-dot spheres.
    const float turretBulge = turretNoise.g * 0.45f + bulgeNoise.g * 0.35f + stackNoise.r * 0.2f;
    // Fibrous anvil: the Worley stretched 4x along the wind tears the anvil's edge into streaks.
    const float2 streakXz = along * (dot(drifted, along) * 0.25f) + across * dot(drifted, across);
    const float streak = shapeNoise.SampleLevel(cloudNoiseSampler, float3(streakXz.x / 4.0f, altitudeKm / 4.0f + 0.81f, streakXz.y / 4.0f),
        max(SkyCloudMip(footprintKm, 32.0f), 0.0f)).g;
    float best = 0.0f;

    [unroll]
    for(int cell = 0; cell < 9; ++cell)
    {
        if(!cellPresent[cell])
        {
            continue;
        }

        const float radius = cellRadii[cell];
        const float top = cellTops[cell];
        const float2 offset = drifted - cellCentres[cell] - lean;
        const float hc = h / top;
        const float distance = length(offset);
        const float outer = saturate(distance / radius);
        // The body (pass 10): a massive column as wide as it is tall, its turrets stepping down toward the edge to their own heights,
        // a lumpy head, and the silhouette bulging in and out (the 3D Worley octaves) instead of a smooth trapezoid.
        // Pass 13: the turrets step down only near the edge (from 35%: small towers read as cones).
        const float ownTop = lerp(1.0f, turretTop * 0.85f, smoothstep(0.35f, 0.95f, outer));
        const float lumpyTop = ownTop * lerp(0.92f, 1.05f, stackNoise.g);
        const float headStart = lumpyTop * 0.8f;
        const float head = hc > headStart ? sqrt(saturate(1.0f - pow((hc - headStart) / max(lumpyTop - headStart, 0.02f), 2.0f))) : 1.0f;
        // A slightly wider base (the rain-free base spreads) and the turret bulges (55-125%).
        // Pass 12: the sides bulge in cauliflower lobes all the way down (the averaged octaves kept the radius near its middle, so
        // the lower bodies had straight box walls): the 0.75 km stack octave leads, the 1.5 km bulges under it. Pass 13: -12..+6%
        // (-25..+15% threw off detached balls).
        const float sideBulge = saturate(0.45f * bulgeNoise.r + 0.75f * stackNoise.r - 0.1f);
        // Base (Josh 19:09Z: the towers stood on the deck with no base, unconnected): over the lowest ~0.8 km the tower spreads into a
        // lumpy skirt (up to 30% wider, by the bulges) with a softer edge, so it merges into the deck's tops below the layer instead
        // of ending in a column foot on them.
        const float skirt = 1.0f - smoothstep(0.0f, 0.8f, h * layerDepthKm);
        // Item 3 (2026-12-18; ENGINE_CLOUDS_TOWER_LOBES=0, experiment bit 24, off): the tower as stacked heaps, readable at any distance
        // (the detail and the shape noise's fine octaves fade out with distance, which left far towers as smooth thumbs): its radius
        // swells and pinches over heaps ~0.75 radii tall whose phase wanders around the tower (lumps, not rings), and its head is a
        // crown of four domes (below). ALU only, geometry rather than noise, so no mip fades it.
        const bool towerLobes = (cloudExperimentFlags & 16777216u) == 0u;
        const float3 lobeRandom = SkyCloudHash3(uint3(uint2(home + int2(cell % 3 - 1, cell / 3 - 1) + 32768), 5113u), 907u);
        float lobeFactor = 1.0f;

        if(towerLobes)
        {
            const float angle = atan2(offset.y, offset.x);
            const float lobeHeight = max(radius * 0.75f, 0.4f);
            const float lobePhase = h * layerDepthKm / lobeHeight + lobeRandom.x + 0.3f * sin(angle * 3.0f + lobeRandom.y * 6.2832f) +
                0.15f * sin(angle * 5.0f + lobeRandom.z * 6.2832f);
            const float lobeT = frac(lobePhase) * 2.0f - 1.0f;
            // Full heaps up the body, fading out into the skirt below and the crown above.
            lobeFactor = lerp(1.0f, lerp(0.8f, 1.08f, sqrt(saturate(1.0f - lobeT * lobeT))),
                smoothstep(0.0f, 0.15f, hc) * (1.0f - smoothstep(0.6f, 0.8f, hc)));
        }

        const float towerRadius = radius * lerp(1.1f, 0.9f, saturate(hc)) * head * lerp(0.6f, 1.25f, turretBulge) *
            lerp(0.88f, 1.06f, sideBulge) * (1.0f + 0.3f * skirt * saturate(0.4f + bulgeNoise.g)) * lobeFactor;
        // Pass 13: a narrower soft edge (-0.5..+0.3 km; the 1.4 km band left the erosion islands that read as detached balls on
        // the big bodies).
        float tower = 1.0f - smoothstep(towerRadius - 0.5f, towerRadius + 0.3f + 0.3f * skirt, distance);

        // The crown: four domes over the head, 40-55% of the radius, ~0.4 radii out from the axis, their tops 86-100% of the
        // cell's, with a tighter edge than the body's so the cauliflower outline holds at distance.
        if(towerLobes && hc > 0.55f)
        {
            const float altitudeInLayerKm = h * layerDepthKm;

            [loop]
            for(uint dome = 0u; dome < 4u; ++dome)
            {
                const float3 domeRandom = SkyCloudHash3(uint3(uint2(home + int2(cell % 3 - 1, cell / 3 - 1) + 32768), 6007u + dome), 613u);
                const float domeAngle = (float(dome) + domeRandom.x * 0.6f) * 1.5708f + lobeRandom.y * 6.2832f;
                const float2 domeCentre = float2(cos(domeAngle), sin(domeAngle)) * radius * lerp(0.3f, 0.5f, domeRandom.y);
                const float domeRadius = radius * lerp(0.4f, 0.55f, domeRandom.z);
                const float domeTopKm = top * lumpyTop * lerp(0.86f, 1.0f, domeRandom.x) * layerDepthKm;
                const float3 domeOffset = float3(offset - domeCentre, (altitudeInLayerKm - (domeTopKm - domeRadius * 0.9f)) / 0.9f);
                const float domeEdge = clamp(domeRadius * 0.15f, 0.08f, 0.25f);
                tower = max(tower, 1.0f - smoothstep(domeRadius - domeEdge, domeRadius + domeEdge, length(domeOffset)));
            }
        }

        // Ten types T4 (multicell storms, cloudExperimentFlags bit 3, on by default): a developed cell (top above 55% of the layer)
        // is the mature member of a cluster: four daughter towers on its upwind side (the flanking line where new cells grow), 1.3-1.6
        // radii out, 20-40% of its radius, their tops from 12% of the layer (cumulus, ~1 km in a 10 km layer) to 60% (congestus), the
        // bigger ones taller. ALU only (hashes), inside the cell's bound; the turret and bulge noise shape them as they do the body.
        if((cloudExperimentFlags & 8u) != 0u && top > 0.55f)
        {
            const uint2 cellKey = uint2(home + int2(cell % 3 - 1, cell / 3 - 1) + 32768);

            [loop]
            for(uint daughter = 0u; daughter < 4u; ++daughter)
            {
                const float3 daughterRandom = SkyCloudHash3(uint3(cellKey, 7001u + daughter), 1777u);
                const float angle = PI + lerp(-2.2f, 2.2f, (float(daughter) + daughterRandom.x) * 0.25f);
                // Stormy look (Josh 22:41Z: the daughters read as smooth sausages and hemispheres standing apart): closer in (0.85-1.25
                // radii, so their skirts join the mother's), each a tapering heap (wider at the foot, a lumpy head from 70% up) whose
                // radius the same 3D octaves bulge as hard as the body's (stacked lobes up the side, not a capsule), its top lumped too,
                // and a soft edge scaled to its size (+-0.3 km made a 1 km tower one smooth gradient).
                const float2 daughterOffset = offset - (along * cos(angle) + across * sin(angle)) * (radius * lerp(0.85f, 1.25f,
                    daughterRandom.y));
                const float daughterTop = lerp(0.12f, 0.6f, daughterRandom.z) * lerp(0.85f, 1.1f, stackNoise.g);
                const float hd = h / daughterTop;

                if(hd <= 1.0f)
                {
                    const float daughterHead = hd > 0.7f ? sqrt(saturate(1.0f - pow((hd - 0.7f) / 0.3f, 2.0f))) : 1.0f;
                    const float daughterRadius = radius * lerp(0.22f, 0.42f, daughterRandom.z) * daughterHead * lerp(1.25f, 0.8f, hd) *
                        lerp(0.55f, 1.3f, turretBulge) * lerp(0.75f, 1.15f, sideBulge) * (1.0f + 0.5f * skirt);
                    const float daughterEdge = clamp(daughterRadius * 0.25f, 0.06f, 0.3f);
                    tower = max(tower, 1.0f - smoothstep(daughterRadius - daughterEdge, daughterRadius + daughterEdge, length(daughterOffset)));
                }
            }
        }
        // The anvil (pass 10): grows out of the body's upper part as one flare, not a plate on a stump. Its ellipse (2 radii
        // across, 2x that downwind, centred 1.2 radii downwind) is reached through the body; its underside rises from 62% of the top at
        // the body to 90% at the rim, so it thins outward into a wedge, its top domed a little over the core; the rim torn by the
        // bulges and into downwind streaks. Only mature cells (tops above 80% of the layer) have one.
        // (The noise only shrinks the ellipse, so it stays inside the cell bound above.)
        // Pass 16: each cell's own anvil (the distant field repeated one disc): 1.5-2x downwind stretch, 1.5-2 radii across, its
        // underside starting 52-66% up at the body (lower: the anvil hangs down into the tower's head) and its rim 86-92%.
        const float3 anvilRandom = SkyCloudHash3(uint3(uint2(home + int2(cell % 3 - 1, cell / 3 - 1) + 32768), 4441u), 811u);
        const float stretch = lerp(1.5f, 2.0f, anvilRandom.x);
        const float2 anvilOffset = offset - along * (radius * 1.2f);
        const float anvilDistance = length(float2(dot(anvilOffset, along) / stretch, dot(anvilOffset, across))) *
            lerp(1.0f, 1.3f, bulgeNoise.r) * lerp(1.0f, 1.4f, streak);
        const float anvilReach = saturate(anvilDistance / (radius * lerp(1.5f, 2.0f, anvilRandom.y)));
        const float underside = lerp(lerp(0.52f, 0.66f, anvilRandom.z), lerp(0.86f, 0.92f, anvilRandom.y), smoothstep(0.0f, 1.0f, anvilReach));
        const float anvilTop = lerp(1.02f, 0.97f, anvilReach);
        const float anvilBand = smoothstep(underside, underside + 0.05f, hc) * (1.0f - smoothstep(anvilTop - 0.04f, anvilTop + 0.02f, hc));
        const float anvil = anvilBand * (1.0f - smoothstep(0.65f, 1.0f, anvilReach)) * smoothstep(0.78f, 0.86f, top);
        const float anvilPart = anvil * layer.anvil;

        if(max(tower, anvilPart) > best)
        {
            best = max(tower, anvilPart);
            anvilShare = saturate(anvilPart - tower);
        }
    }

    return best;
}

float SkyCloudWispDensity(SkyCloudLayer layer, float2 xz, float altitude, float footprintKm, float skirt)
{
    if(skirt <= 0.0f)
    {
        return 0.0f;
    }

    const float2 along = layer.windDirection;
    const float2 across = float2(-along.y, along.x);
    const float2 stretched = along * (dot(xz, along) * 0.5f) + across * dot(xz, across);
    float3 q = float3(stretched.x, altitude, stretched.y) * layer.detailFrequency * 1.5f + 0.27f;

    if(layer.curlStrength > 0.0f)
    {
        Texture2D<float2> curl = ResourceDescriptorHeap[curlNoiseIndex];
        q.xz += curl.SampleLevel(cloudNoiseSampler, xz * layer.detailFrequency * 0.5f, 0.0f) * layer.curlStrength;
    }

    Texture3D<float4> detailNoise = ResourceDescriptorHeap[detailNoiseIndex];
    const float mip = SkyCloudMip(footprintKm, layer.detailFrequency * 1.5f * 64.0f);
    const float4 fine = detailNoise.SampleLevel(cloudNoiseSampler, q, mip);
    const float filaments = 1.0f - (fine.b * 0.6f + fine.a * 0.4f);
    // Fade where the shreds are below a pixel (their mean is a haze).
    const float visible = saturate(1.0f - (mip - 3.0f) * 0.5f);
    return smoothstep(0.58f, 0.85f, filaments) * skirt * skirt * 0.09f * visible;
}

// Atmosphere S-20: precipitating columns are optically thicker (rain and the larger drops around it): up to 1.6x the extinction at
// 4 mm/h and more, so rain shafts' clouds have dark bases. 1 without the field.
float SkyCloudRainDarkening(SkyCloudColumn column)
{
    return (1.0f + 0.6f * saturate(column.precipitation * 0.25f)) * column.densityScale;
}

//   edge     = the eroded shape (0 at the surface, rising inward): how deep the point lies inside the cloud, for the ambient's
//              occlusion (Reference look C: the cumulus density reaches full a few metres inside the surface, so the density itself no
//              longer says how far inside a point is).
// Item 3 (2026-12-18; ENGINE_CLOUDS_FRACTUS_SHREDS=0, experiment bit 25, off): stratus fractus as torn shreds. The fractus tear
// below works at the detail's scale (~1 km cells: it left smooth lenses at 0.4 km thick); this cuts the sheet into ragged pieces a
// few hundred metres across, stretched 2.5x downwind (torn by the wind), with a second, finer cut fraying their rims. A 0-1 mask
// for the coverage; the shape volume's Worley at 0.8 km and 0.27 km, so it holds at distance (mip-limited, not faded).
float SkyCloudFractusShreds(SkyCloudLayer layer, float2 xz, float altitudeKm, float footprintKm)
{
    Texture3D<float4> shapeNoise = ResourceDescriptorHeap[shapeNoiseIndex];
    const float2 along = layer.windDirection;
    const float2 across = float2(-along.y, along.x);
    const float2 torn = float2(dot(xz, along) / 2.5f, dot(xz, across));
    const float coarseScale = 1.0f / 0.8f;
    const float4 coarse = shapeNoise.SampleLevel(cloudNoiseSampler, float3(torn * coarseScale, altitudeKm * 0.7f + 0.29f).xzy,
        SkyCloudMip(footprintKm, coarseScale * 128.0f));
    const float fineScale = 1.0f / 0.27f;
    const float4 fine = shapeNoise.SampleLevel(cloudNoiseSampler, float3(torn * fineScale, altitudeKm * 2.0f + 0.71f).xzy,
        SkyCloudMip(footprintKm, fineScale * 128.0f));
    const float pieces = coarse.g * 0.75f + coarse.b * 0.25f;
    return smoothstep(0.3f, 0.6f, pieces - (fine.g - 0.5f) * 0.35f);
}

// ns-look: how smooth the deck was at the last density sample (0-1), and at the point being lit (its near light samples read the shape
// only: a smooth deck has no billows to shadow themselves).
static float g_skyCloudSampleSmooth = 0.0f;
static float g_skyCloudPointSmooth = 0.0f;

float SkyCloudDensityEdge(SkyCloudLayer layer, float3 worldKm, float heightFraction, bool detail, float footprintKm, out float edge)
{
    edge = 0.0f;
    g_skyCloudSampleSmooth = 0.0f;
    // Atmosphere S-20: a field-driven layer's column decides where in the layer's shell (its envelope) the clouds are: the height
    // fraction is taken within the column's own base and depth, and outside them there is nothing. A 2D Layer stays at its sheet and
    // takes only the column's cover.
    const bool field = SkyCloudUsesField(layer);
    SkyCloudColumn column = SkyCloudFieldColumn(layer, worldKm.xz);

    if(field)
    {
        if(column.cover <= 0.0f)
        {
            return 0.0f;
        }

        if(layer.kind != SKY_CLOUD_KIND_LAYER)
        {
            if(column.depth <= 0.0f)
            {
                return 0.0f;
            }

            heightFraction = (worldKm.y - column.base) / column.depth;

            if(heightFraction < 0.0f || heightFraction > 1.0f)
            {
                return 0.0f;
            }
        }
    }

    const float h = saturate(heightFraction);
    // Ten types T3 (Josh 20:24Z, per-layer species): the species and variety, reusing the existing paths (coverage, stretch, profile
    // row, erosion): no new noise.
    const uint species = layer.speciesVariety & 0xFFu;
    const uint variety = (layer.speciesVariety >> 8u) & 0xFFu;
    // Calvus: a Cb without its fibrous anvil (capillatus, the default).
    if(species == SKY_CLOUD_SPECIES_CALVUS)
    {
        layer.anvil = 0.0f;
    }
    // Castellanus (volumetric): turrets rising from the layer: the cumulus height profile and cauliflower billows.
    const bool castellanus = species == SKY_CLOUD_SPECIES_CASTELLANUS && layer.kind != SKY_CLOUD_KIND_LAYER;
    // Cumulonimbus towers (experiment, cloudExperimentFlags bit 0): a preset Cb layer's storm cells (SkyCloudStormShape); the
    // field-driven layers keep their columns for now.
    const bool cbTowers = !g_skyCloudLean && (cloudExperimentFlags & 1u) != 0u && layer.kind != SKY_CLOUD_KIND_LAYER &&
        uint(layer.typeRow * 16.0f) == SKY_CLOUD_TYPE_CUMULONIMBUS && !SkyCloudUsesField(layer);
    // Pass 12: how much of a storm cell's shape here is anvil (SkyCloudStormShape); 0 elsewhere.
    float stormAnvil = 0.0f;
    float2 xz = worldKm.xz + layer.windOffset;
    // Wind skew: the tops lean downwind (the top at x shows the pattern of the base upwind of it).
    xz -= layer.windDirection * (layer.skew * max(h - 0.1f, 0.0f));
    float coverage = SkyCloudCoverage(layer, column.cover, worldKm.xz, footprintKm);

    // T3: stratiformis joins the cells into a sheet, floccus and lenticularis thin them into tufts and lenses, spissatus thickens a
    // cirrus; opacus thickens and translucidus thins any type; lacunosus is a net of holes (most of the sky covered).
    if(species == SKY_CLOUD_SPECIES_STRATIFORMIS || species == SKY_CLOUD_SPECIES_SPISSATUS || variety == SKY_CLOUD_VARIETY_OPACUS)
    {
        // (+0.18 barely changed an altocumulus field, T3 stills.)
        coverage = saturate(coverage + 0.3f);
    }
    else if(species == SKY_CLOUD_SPECIES_FLOCCUS || species == SKY_CLOUD_SPECIES_LENTICULARIS || species == SKY_CLOUD_SPECIES_FRACTUS)
    {
        coverage = saturate(coverage - 0.12f);
    }

    // Stratus fractus torn into shreds (SkyCloudFractusShreds).
    const bool fractusShreds = (cloudExperimentFlags & 33554432u) == 0u;

    if(fractusShreds && species == SKY_CLOUD_SPECIES_FRACTUS && uint(layer.typeRow * 16.0f) == SKY_CLOUD_TYPE_STRATUS)
    {
        coverage *= SkyCloudFractusShreds(layer, xz, worldKm.y, footprintKm);
    }

    if(variety == SKY_CLOUD_VARIETY_LACUNOSUS)
    {
        coverage = saturate(coverage + 0.3f);
    }

    if(coverage <= 0.0f && !cbTowers)
    {
        return 0.0f;
    }

    Texture2D<float4> typeLut = ResourceDescriptorHeap[typeLutIndex];
    const float profileRow = castellanus ? (float(SKY_CLOUD_TYPE_CUMULUS) + 0.5f) / 16.0f : layer.typeRow;
    // Stormy look (Josh 22:41Z, the stratocumulus deck "sitting under a glass ceiling": every cell topped out at the layer's top, a
    // flat lid). Each column of a volumetric stratocumulus deck gets its own top: a slow regional swell (~24 km), a cell height from
    // the shape volume's Perlin-Worley at ~6 km (skewed low: most cells well under the nominal top, some at it, a few bulging into the
    // shell's headroom above it, SkyAtmosphere.cpp), higher toward the centres of the ~1.5 km Worley cells. The type profile is then
    // read over that column's own height (hProfile), so the column's whole vertical structure (the underside, the billows, the
    // rounded fall to the top) follows its top; nothing clips at the layer's top. A simulated slot's form scales it (stratus: flat).
    float hProfile = h;
    // Nimbostratus takes the same (its top is lumpy too, Josh 22:45Z), over a narrower range and larger cells.
    const bool nsDeck = layer.kind != SKY_CLOUD_KIND_LAYER && uint(layer.typeRow * 16.0f) == SKY_CLOUD_TYPE_NIMBOSTRATUS;
    const bool scDeck = nsDeck || (layer.kind != SKY_CLOUD_KIND_LAYER && uint(layer.typeRow * 16.0f) == SKY_CLOUD_TYPE_STRATOCUMULUS &&
        !castellanus && (cloudDebugFlags & 0x80000000u) == 0u);
    // Weather species (2026-12-18; ENGINE_WEATHER_SPECIES=0, experiment bit 23, off): a simulated low deck's stratus columns (form
    // near 0) tear into stratus fractus where the sim's cover is broken or rain falls through them, per column (the layer's species
    // applies to the whole layer).
    float fieldFractus = 0.0f;
    // ns-look (2026-12-18; ENGINE_CLOUDS_SMOOTH_DECKS=0, experiment bit 28, off): stratus, nimbostratus and altostratus decks are smooth
    // and diffuse: no cells, no billowed underside. By the layer's type (CloudTypeShapes); a simulated low slot's per column, by its form
    // (stratus and nimbostratus 0, stratocumulus 1), whichever type the slot's layer has.
    const bool smoothDecks = (cloudExperimentFlags & 268435456u) == 0u && layer.kind != SKY_CLOUD_KIND_LAYER;
    float smoothDeck = smoothDecks ? float(layer.speciesVariety >> 24u) / 255.0f : 0.0f;
    // The share of a nimbostratus' scud: a deep raining column's lowest few hundred metres (0 elsewhere).
    float scudShare = 0.0f;

    if(field && layer.fieldForm != 0u && scDeck)
    {
        const float stratusShare = 1.0f - smoothstep(0.2f, 0.5f, column.form);
        // Nimbostratus shares form 0 with stratus: only a shallow column is stratus. A raining 2-3 km nimbostratus was torn into
        // stratus fractus through its whole depth (a lumpy, cumulus-like underside, at twice the trace cost).
        const float deep = smoothDecks ? smoothstep(0.8f, 1.4f, column.depth) : 0.0f;
        const float raining = smoothstep(0.1f, 1.0f, column.precipitation);

        if((cloudExperimentFlags & 8388608u) == 0u)
        {
            fieldFractus = stratusShare * (1.0f - deep) * max(1.0f - smoothstep(0.45f, 0.85f, column.cover), raining);
        }

        smoothDeck = smoothDecks ? stratusShare * (1.0f - fieldFractus) : 0.0f;
        scudShare = fractusShreds ? stratusShare * deep * raining : 0.0f;
        coverage = saturate(coverage - 0.12f * fieldFractus);

        if(fractusShreds && fieldFractus > 0.0f)
        {
            coverage *= lerp(1.0f, SkyCloudFractusShreds(layer, xz, worldKm.y, footprintKm), fieldFractus);
        }
    }

    if(scDeck)
    {
        const uint nominalBits = (layer.speciesVariety >> 16u) & 0xFFu;
        const float nominal = nominalBits != 0u && !field ? float(nominalBits) / 255.0f : 1.0f;
        const float deckCells = field && layer.fieldForm != 0u ? column.form : 1.0f;
        Texture2D<float4> swellNoise = ResourceDescriptorHeap[weatherIndex];
        const float swell = swellNoise.SampleLevel(cloudNoiseSampler, xz / 24.0f + 0.17f, SkyCloudMip(footprintKm, 512.0f / 24.0f)).g;
        Texture3D<float4> cellNoise = ResourceDescriptorHeap[shapeNoiseIndex];
        const float cellScale = nsDeck ? 1.0f / 20.0f : 1.0f / 10.0f;
        const float4 cell = cellNoise.SampleLevel(cloudNoiseSampler, float3(xz.x * cellScale, 0.61f, xz.y * cellScale),
            max(SkyCloudMip(footprintKm, cellScale * 128.0f), 1.0f));
        const float tall = pow(saturate(cell.r * 1.15f), 1.6f);
        const float centre = smoothstep(0.3f, 0.9f, cell.g * 0.75f + cell.b * 0.25f);
        const float topNominal = lerp(0.85f, 1.05f, smoothstep(0.25f, 0.75f, swell)) * (nsDeck ? lerp(0.8f, 1.15f, tall) * lerp(0.9f, 1.0f, centre) : lerp(0.35f, 1.45f, tall) * lerp(0.6f, 1.0f, centre));
        const float columnTop = min(lerp(1.0f, topNominal, deckCells) * nominal, 1.0f);

        if(h >= columnTop)
        {
            return 0.0f;
        }

        hProfile = h / columnTop;
    }

    // Nimbostratus scud (pannus): under rain the deck's own soft base lies up to 300 m above the column's, with torn shreds of stratus
    // fractus hanging in between (below).
    float scud = 0.0f;

    if(scudShare > 0.0f)
    {
        const float scudBand = min(0.3f * scudShare / max(column.depth, 0.1f), 0.3f);
        const float within = h / max(scudBand, 1.0e-4f);

        if(within < 1.3f)
        {
            // In groups a few km across with bare base between them, the pieces twice the fractus layer's size (evenly spread small
            // shreds read as a dappled altocumulus).
            Texture2D<float4> groupNoise = ResourceDescriptorHeap[weatherIndex];
            const float group = smoothstep(0.48f, 0.68f, groupNoise.SampleLevel(cloudNoiseSampler, xz / 14.0f + 0.43f,
                SkyCloudMip(footprintKm, 512.0f / 14.0f)).g);

            if(group > 0.0f)
            {
                scud = SkyCloudFractusShreds(layer, xz * 0.5f, worldKm.y, footprintKm * 0.5f) * group * scudShare * 0.5f *
                    smoothstep(0.0f, 0.35f, within) * (1.0f - smoothstep(0.9f, 1.3f, within));
            }
        }

        hProfile = saturate((hProfile - scudBand) / (1.0f - scudBand));
    }

    g_skyCloudSampleSmooth = smoothDeck;
    const float4 profile = typeLut.SampleLevel(lutSampler, float2(hProfile, profileRow), 0.0f);
    // Anvil: the coverage rises toward 1 near the top (a simulated convective slot's anvil comes from its column: cumulonimbus).
    coverage = pow(coverage, SkyCloudRemap(saturate((h - 0.7f) / 0.1f), 0.0f, 1.0f, 1.0f, lerp(1.0f, 0.5f, column.anvil)));

    // Streaks (cirrus): the shape stretched along the wind.
    float2 shapeXz = xz;
    // T3: radiatus and lenticularis are drawn out along the wind (bands, lenses), undulatus across it (waves: rolls lying across
    // the wind).
    const float alongStretch = max(layer.streak, variety == SKY_CLOUD_VARIETY_RADIATUS ? 3.0f :
        (species == SKY_CLOUD_SPECIES_LENTICULARIS ? 2.5f : 1.0f));
    const float acrossStretch = variety == SKY_CLOUD_VARIETY_UNDULATUS ? 3.0f : 1.0f;

    if(alongStretch > 1.0f || acrossStretch > 1.0f)
    {
        const float2 along = layer.windDirection;
        const float2 across = float2(-along.y, along.x);
        shapeXz = along * (dot(xz, along) / alongStretch) + across * (dot(xz, across) / acrossStretch);
    }

    // Ten types T2: the cellular types (altocumulus, cirrocumulus) have periods of a few km, so toward the horizon the shape volume's
    // tiles lined up into rows converging on the vanishing point (Ultra stills 2026-12-16). Their shape is warped by a smooth field
    // (the weather texture at ~53 km, two mips smoother, up to
    // three quarters of a period either way; at 23 km and a full period the cells smeared into streaks), which breaks the long-range alignment without changing the cells.
    const uint shapeType = uint(layer.typeRow * 16.0f);

    // Real-world presets (2026-12-16): fair-weather cumulus too (Sparse from above: the small cells in rows to the horizon).
    if(shapeType == SKY_CLOUD_TYPE_ALTOCUMULUS || shapeType == SKY_CLOUD_TYPE_CIRROCUMULUS || shapeType == SKY_CLOUD_TYPE_CUMULUS)
    {
        Texture2D<float4> warpNoise = ResourceDescriptorHeap[weatherIndex];
        const float2 warp = warpNoise.SampleLevel(cloudNoiseSampler, xz / 53.3f + 0.71f, SkyCloudMip(footprintKm, 512.0f / 53.3f) + 2.0f).rg -
            0.5f;
        // (Cumulus: at most 4.5 km, the altocumulus amount: big cumulus periods would be sheared into streaks.)
        shapeXz += warp * (shapeType == SKY_CLOUD_TYPE_CUMULUS ? min(1.5f / layer.shapeFrequency, 4.5f) : 1.5f / layer.shapeFrequency);
    }

    Texture3D<float4> shapeNoise = ResourceDescriptorHeap[shapeNoiseIndex];
    const float shapeMip = SkyCloudMip(footprintKm, layer.shapeFrequency * 128.0f);
    const bool cumulus = SkyCloudCumulusLook(layer);
    // Reference look G (2026-12-13, Josh 23:36Z): stratocumulus decks get relief: rolling cells with creases between them (softer
    // than cumulus: no crisp edge, no wisps), so the sun can shade them (a smooth deck lit evenly read as a flat beige fog).
    const bool rolling = layer.kind != SKY_CLOUD_KIND_LAYER && uint(layer.typeRow * 16.0f) == SKY_CLOUD_TYPE_STRATOCUMULUS;
    // Cumulonimbus towers take the cumulus billow gaps too (the generic erosion, up to 0.9 of the shape at the top, ate the towers'
    // upper half: squat blobs under a floating anvil).
    const bool lumpy = cumulus || rolling || cbTowers || castellanus;
    // Stratocumulus relief (PLAN_SC_CB S1-S3, Josh 18:20Z: the overcast deck wants height variation; ENGINE_CLOUDS_SC_RELIEF=1, bit
    // 31): the deck as a field of cloud elements ~2 km across, each domed to its own top with creases between them, the billows on
    // the upper part only. A simulated slot's form scales it (stratus 0: the smooth deck).
    const bool scRelief = rolling && (cloudDebugFlags & 0x80000000u) != 0u;
    const float scCells = scRelief ? (field && layer.fieldForm != 0u ? column.form : 1.0f) : 0.0f;
    // Reference look F (2026-12-13, after Josh's 22:20-22:34Z notes), Cumulus: the 3D shape noise under a height taper, with a
    // smooth regional field for the size range (look D's column cells had steep 2D edges: extruded walls and pillars).
    //   region   the shape volume's Perlin-Worley at a quarter of the shape frequency (16 km at the 4 km Cloudy preset) as a smooth
    //            horizontal field M: where M is high the local coverage and the clouds' height grow (bigger, taller clouds), where it
    //            is low they shrink (small, shallow ones); M changes over kilometres, so no cloud is cut by it
    //   height   the clouds there reach 40-100% of the layer (1-2.5 km in 2.5 km); the shape tapers
    //            over the upper four fifths of that height, so only the strongest noise reaches the top (rounded tops, tapered sides)
    //   base     a level at 4% of the layer, +-4% over ~9 km and +-1% over ~5 km (gently uneven, no shared plane), a 40-50 m soft
    //            ramp above it: clouds whose noise already exceeds the cut there get flat bottoms near the level, blobs that start
    //            higher keep rounded undersides; nothing clips at the layer's floor
    //   noise    the shape volume sampled with heights at 1.5x the frequency (features wider than tall); the range at least 0.6, so
    //            big clouds' interiors build slowly and the detail erosion carves their surfaces (cauliflower, not dough)
    float cut = 1.0f - coverage;
    float range = coverage;
    float strength = 1.0f;
    float baseRamp = 1.0f;
    float base;

    if(cumulus)
    {
        const float scaleA = layer.shapeFrequency * 0.25f;
        const float4 region = shapeNoise.SampleLevel(cloudNoiseSampler, float3(xz.x * scaleA, 0.37f, xz.y * scaleA),
            max(SkyCloudMip(footprintKm, scaleA * 128.0f), 2.0f));
        float M = smoothstep(0.3f, 0.75f, region.r);
        // T3: the cumulus species narrow the regional size range: humilis (flat, fair weather) small and shallow, mediocris the
        // middle, congestus big and towering; Automatic keeps the whole mix (by the local depth).
        if(species == SKY_CLOUD_SPECIES_HUMILIS)
        {
            M *= 0.35f;
        }
        else if(species == SKY_CLOUD_SPECIES_MEDIOCRIS)
        {
            M = 0.3f + 0.4f * M;
        }
        else if(species == SKY_CLOUD_SPECIES_CONGESTUS)
        {
            M = 0.6f + 0.4f * M;
        }

        // Atmosphere S-20: the Look G size law per column. The noise's period is the layer's (fixed: a period varying by position would
        // shear the pattern), so a column deeper or more covered than the envelope's reference gets more of the regional field's big,
        // tall cells and a shallower or sparser one more small ones: half a step of M per doubling of the size factor.
        if(field)
        {
            const float columnSize = log2(clamp(column.depth / 2.5f, 0.25f, 4.0f)) + 3.0f * (column.cover - 0.45f);
            M = saturate(M + clamp(0.5f * (columnSize - layer.fieldEnvelopeSize), -0.5f, 0.5f));
        }
        strength = smoothstep(0.0f, 0.4f, M);

        // Clouds pass 2 (Weather Field fit): the column's instability (CAPE / 2500 J/kg) decides how crisp the cells are: unstable
        // air builds hard-edged towers, stable air soft fragments. A pinned cumulus stack's 0.3 is the authored look (no change).
        if(field)
        {
            strength = saturate(strength + (column.instability - 0.3f) * 0.6f);
        }
        const float localCoverage = saturate(coverage * lerp(0.75f, 1.3f, M));

        Texture2D<float4> weather = ResourceDescriptorHeap[weatherIndex];
        const float levelNoise = weather.SampleLevel(cloudNoiseSampler, xz / 9.0f + 0.71f, SkyCloudMip(footprintKm, 512.0f / 9.0f)).g;
        const float levelNoise2 = weather.SampleLevel(cloudNoiseSampler, xz / 5.0f + 0.29f, SkyCloudMip(footprintKm, 512.0f / 5.0f)).b;
        const float level = max(0.04f + (levelNoise - 0.5f) * 0.08f + (levelNoise2 - 0.5f) * 0.02f, 0.01f);
        // Look 3a (pass 2): each cell's top from a skewed distribution: most cells well below the regional height, a few reaching it,
        // the tall ones among the big cells. The cell value is the shape volume's Perlin-Worley (about uniform on [0, 1]) at 0.7x the
        // shape frequency, moving with the wind, its mip at a sixteenth of the footprint (a footprint-wide mip averaged the far
        // cells to one height); raised to 1.6 it puts the median cell at ~65% of the regional height. One height per region put
        // every top of a field at one level seen from above.
        const float cellScale = layer.shapeFrequency * 0.7f;
        const float2 cellXz = (worldKm.xz + layer.windOffset) * cellScale;
        const float cellNoise = shapeNoise.SampleLevel(cloudNoiseSampler, float3(cellXz.x, 0.71f, cellXz.y),
            max(SkyCloudMip(footprintKm * 0.0625f, cellScale * 128.0f), 1.0f)).r;
        const float cellTop = pow(saturate(cellNoise + 0.15f * (M - 0.5f)), 1.6f);
        const float cloudHeight = lerp(0.4f, 1.0f, M) * lerp(0.45f, 1.0f, cellTop);
        const float hh = (h - level) / cloudHeight;
        const float taper = 1.0f - smoothstep(0.15f, 1.0f, hh);

        baseRamp = smoothstep(level - 0.005f, level + 0.02f, h);
        cut = 1.0f - localCoverage;
        range = max(localCoverage, 0.6f);
        base = 0.0f;

        // Performance pass P3: no fetches where the result is empty whatever the noise says: under the base ramp, or where even the
        // full shape (at most the taper) plus the pillows (at most a quarter of the taper) cannot reach the cut (softened by half the
        // footprint's softness; the wisps' skirt starts 8% of the range below it).
        const float reach = cut - max(0.5f * min(footprintKm * layer.shapeFrequency, 0.5f), 0.08f * range) - 1.0e-3f;

        if(baseRamp > 0.0f && 1.25f * taper > reach)
        {
            const float4 tall = shapeNoise.SampleLevel(cloudNoiseSampler,
                float3(shapeXz.x * layer.shapeFrequency, worldKm.y * layer.shapeFrequency * 1.5f, shapeXz.y * layer.shapeFrequency),
                shapeMip);
            const float tallFbm = dot(tall.gba, float3(0.625f, 0.25f, 0.125f));
            base = saturate(SkyCloudRemap(tall.r, -(1.0f - tallFbm), 1.0f, 0.0f, 1.0f)) * taper;
        }

        if(baseRamp > 0.0f && taper > 0.0f && base + 0.25f * taper > reach)
        {
            // Reference look P: pillows, rounded lobes bulging out of the surface (inverted Worley fBm from the detail volume at a
            // third of its frequency), +-0.25.
            Texture3D<float4> pillowNoise = ResourceDescriptorHeap[detailNoiseIndex];
            const float pillowMip = SkyCloudMip(footprintKm, layer.detailFrequency * (64.0f / 3.0f));
            const float4 pillow = pillowNoise.SampleLevel(cloudNoiseSampler,
                float3(xz.x, worldKm.y, xz.y) * layer.detailFrequency / 3.0f + 0.43f, pillowMip);
            base = saturate(base + ((pillow.r * 0.7f + pillow.g * 0.3f) - 0.5f) * 0.5f * taper);
        }
    }
    else
    {
        // The other types' shape (cumulus reads its own, with stretched heights, above: fetched here only, performance pass P3).
        base = 0.0f;

        // Performance pass P3: outside the type's height profile the shape is empty; the deck's pillows add at most a quarter where
        // they could lift it over the cut (softened by half the footprint's softness).
        // Stratocumulus relief: over the upper part the type profile's long fall (every top a gradient, no surface) gives way to
        // full density, the elements' domes below setting the tops; the lower part keeps the profile (the underside's texture).
        const float typeProfile = scRelief ? max(profile.r, scCells * smoothstep(0.25f, 0.5f, h)) : profile.r;

        if(cbTowers)
        {
            // The storm cells' shape, its interior and surface lumped by the shape noise (+-30%); the cells decide where cloud is,
            // so the coverage no longer cuts it.
            const float storm = SkyCloudStormShape(layer, worldKm.xz, worldKm.y, h, footprintKm, stormAnvil);

            if(storm > 0.0f)
            {
                const float4 shape = shapeNoise.SampleLevel(cloudNoiseSampler,
                    float3(shapeXz.x, worldKm.y, shapeXz.y) * layer.shapeFrequency * 2.0f, shapeMip);
                const float worleyFbm = dot(shape.gba, float3(0.625f, 0.25f, 0.125f));
                const float noise = saturate(SkyCloudRemap(shape.r, -(1.0f - worleyFbm), 1.0f, 0.0f, 1.0f));
                // Pass 12: the anvil lumped less (+-10%: a smooth spreading sheet, not the towers' boiling lumps).
                base = saturate(storm * lerp(lerp(0.9f, 1.5f, noise), lerp(1.1f, 1.3f, noise), stormAnvil) * smoothstep(0.0f, 0.03f, h));

                // Item 4 (2026-12-18; ENGINE_CLOUDS_SCUD=0, experiment bit 27, off): dark scud under the storm's base. The body's lowest
                // ~2-6% of the layer (200-600 m in a 10 km layer) breaks into ragged, wind-torn fragments (the fractus shreds) hanging
                // under it; the light volume darkens them under the storm.
                if((cloudExperimentFlags & 134217728u) == 0u && h < 0.07f)
                {
                    const float scud = saturate(storm * 2.0f) * SkyCloudFractusShreds(layer, xz, worldKm.y, footprintKm) *
                        (1.0f - smoothstep(0.035f, 0.07f, h)) * 0.9f;
                    base = max(base * smoothstep(0.02f, 0.06f, h), scud);
                }
            }

            coverage = 1.0f;
            cut = 0.25f;
            range = 0.75f;
        }
        else if(typeProfile > 0.0f)
        {
            const float4 shape = shapeNoise.SampleLevel(cloudNoiseSampler,
                float3(shapeXz.x, worldKm.y, shapeXz.y) * layer.shapeFrequency, shapeMip);
            const float worleyFbm = dot(shape.gba, float3(0.625f, 0.25f, 0.125f));
            const float noise = saturate(SkyCloudRemap(shape.r, -(1.0f - worleyFbm), 1.0f, 0.0f, 1.0f));
            // T3 lacunosus: a net of cloud around round holes: the Worley octaves inverted (1 at the cells' centres, so the holes are
            // the cells; the Perlin-Worley inverted was mostly below the cut: an empty sky).
            base = (variety == SKY_CLOUD_VARIETY_LACUNOSUS ? saturate((1.0f - worleyFbm) * 1.6f) : noise) * typeProfile;
            // ns-look: an overcast smooth deck keeps 60% of the shape's contrast (its breaks and thin spots where the cover is broken).
            base = lerp(base, lerp(1.0f, noise, 0.6f) * typeProfile, smoothDeck * smoothstep(0.6f, 0.9f, coverage));
        }

        base = max(base, scud);

        const float reach = cut - 0.5f * min(footprintKm * layer.shapeFrequency, 0.5f) - 1.0e-3f;

        if(rolling && base > 0.0f && base + 0.25f > reach)
        {
            // Look G: the deck's cells: the pillow noise (inverted Worley, a third of the detail frequency) raised toward the top, +-0.25.
            Texture3D<float4> pillowNoise = ResourceDescriptorHeap[detailNoiseIndex];
            const float pillowMip = SkyCloudMip(footprintKm, layer.detailFrequency * (64.0f / 3.0f));
            const float4 pillow = pillowNoise.SampleLevel(cloudNoiseSampler,
                float3(xz.x, worldKm.y, xz.y) * layer.detailFrequency / 3.0f + 0.43f, pillowMip);
            // Atmosphere S-20: a simulated low slot's form fades the cells from stratus (0, a smooth deck) to stratocumulus (1).
            const float cells = field && layer.fieldForm != 0u ? column.form : 1.0f;
            base = saturate(base + ((pillow.r * 0.7f + pillow.g * 0.3f) - 0.5f) * 0.5f * smoothstep(0.2f, 0.8f, hProfile) * cells);
            // Tops vary by up to a quarter of the layer (~400-500 m in a 1.5-2 km deck) over a few km: real stratocumulus tops
            // rise and fall under the inversion (Josh 00:10Z, SunsetDeck: every top at one height read as a lid).
            Texture2D<float4> deckWeather = ResourceDescriptorHeap[weatherIndex];
            const float topNoise = deckWeather.SampleLevel(cloudNoiseSampler, xz / 6.0f + 0.53f, SkyCloudMip(footprintKm, 512.0f / 6.0f)).g;
            const float topLevel = lerp(0.72f, 1.0f, smoothstep(0.3f, 0.7f, topNoise));

            if(scRelief)
            {
                // S1 elements: the shape volume's 4-cell Worley (1 at a cell's centre) over an 8.8 km tile (~2.2 km elements; a 2D
                // slice of 3D cells varies their size), its 8-cell octave a quarter; each element's own top from the Perlin-Worley
                // at the same scale (60-100% of the regional top, skewed low); S2: a dome over each element, falling ~35% to the
                // creases, and a short ramp (7% of the layer) at the dome instead of the 30% gradient.
                // Storm field A (Josh 20:14Z, packed cells and rolls; cloudExperimentFlags bit 1, ENGINE_CLOUDS_SC_CELLS=1): closed
                // cells ~0.8 km across (the 4-cell Worley over a 3.2 km tile), drawn out up to 2.2x across the wind where the regional
                // top noise is high (undulatus rows: rolls lying across the wind), each a full dome falling to ~60% at its walls (dark
                // creases between packed cells) with smaller billows; the 2.2 km elements below stay the default.
                const bool packedCells = (cloudExperimentFlags & 2u) != 0u;
                const float elementScale = packedCells ? 1.0f / 3.2f : 1.0f / 8.8f;
                float2 elementXz = xz;

                if(packedCells)
                {
                    const float2 along = layer.windDirection;
                    const float2 across = float2(-along.y, along.x);
                    const float rows = lerp(1.0f, 2.2f, smoothstep(0.35f, 0.65f, topNoise));
                    elementXz = along * dot(xz, along) + across * (dot(xz, across) / rows);
                }

                const float4 element = shapeNoise.SampleLevel(cloudNoiseSampler, float3(elementXz.x * elementScale, 0.23f, elementXz.y * elementScale),
                    max(SkyCloudMip(footprintKm, elementScale * 128.0f), 1.0f));
                const float worley = element.g * 0.75f + element.b * 0.25f;
                // (Pass 2, coordinator 23:58Z: keep the underside: tops 70-100%, creases down 20% and thinned only above 40% of the
                // layer; the first pass cut creases to 28% of the layer and opened the deck from below.)
                const float elementTop = topLevel * lerp(0.7f, 1.0f, pow(saturate(element.r), 1.3f));
                // A round dome: the height over a hemisphere of 0.6 cell distances (the Worley's own cone made peaks).
                const float centre = saturate((1.0f - worley) / (packedCells ? 0.7f : 0.6f));
                float dome = elementTop * lerp(packedCells ? 0.6f : 0.8f, 1.0f, sqrt(saturate(1.0f - centre * centre)));
                // S3 billows on the domes: the detail volume's billowy Worley (2-4-8 cells over the detail scale: ~200-750 m lobes)
                // raises and lowers the dome by up to +-8% of the layer (+-160 m in 2 km), so the tops are lumpy, not dough.
                if(h > dome - 0.2f)
                {
                    Texture3D<float4> domeNoise = ResourceDescriptorHeap[detailNoiseIndex];
                    const float lobeFrequency = layer.detailFrequency * (packedCells ? 1.5f : 1.0f);
                    const float4 lobes = domeNoise.SampleLevel(cloudNoiseSampler,
                        float3(xz.x, worldKm.y * 0.5f, xz.y) * lobeFrequency + 0.37f, SkyCloudMip(footprintKm, lobeFrequency * 64.0f));
                    dome += ((lobes.r * 0.7f + lobes.g * 0.3f) - 0.5f) * (packedCells ? 0.12f : 0.16f);
                }
                const float smoothTop = 1.0f - smoothstep(topLevel - 0.3f, topLevel, h);
                const float crease = lerp(1.0f, lerp(packedCells ? 0.6f : 0.8f, 1.0f, smoothstep(0.25f, 0.5f, worley)), smoothstep(0.3f, 0.6f, h));
                const float domedTop = (1.0f - smoothstep(dome - 0.07f, dome, h)) * crease;
                base *= lerp(smoothTop, domedTop, scCells);
            }
            else if(scDeck)
            {
                // The column's own top (above): a rounded fall over its last 30%, the pillows lumping it.
                base *= sqrt(saturate(1.0f - hProfile * hProfile));
            }
            else
            {
                base *= 1.0f - smoothstep(topLevel - 0.3f, topLevel, h);
            }
        }
    }

    // The shape above the cut, 0-1 (the erosion works on this), scaled by the coverage at the end. K3: the cut is widened
    // by the footprint (up to half a shape period), an antialiased edge: a hard cut of a sub-pixel shape (the sheet near the horizon)
    // is on or off per ray, which no sparse reconstruction can rebuild (SunsetDeck's blocks and streaks).
    const float softness = min(footprintKm * layer.shapeFrequency, 0.5f);
    const float shaped = saturate((base - cut + 0.5f * softness) / max(range + softness, 1.0e-4f)) * baseRamp;
    // Clouds pass 2 (Weather Field fit): a simulated mid or high sheet's form turns its cells (altocumulus, cirrocumulus: 0-0.5) into
    // a veil (altostratus, cirrostratus: 1): the shape's cut gives way to an even layer keeping a faint trace of the shape.
    const float veil = layer.kind == SKY_CLOUD_KIND_LAYER && field && layer.fieldForm != 0u ? smoothstep(0.5f, 1.0f, column.form) : 0.0f;
    const float veilDensity = coverage * (0.55f + 0.3f * base);

    // Reference look E/W (wisps): torn filaments in a thin skirt outside cumulus edges (8% of the shape range). Where the shreds are
    // below a pixel (their mip at 5 and coarser) they fade out entirely: no skirt there, so the march does not step finely through an
    // invisible one (performance pass).
    const bool wisps = cumulus && layer.erosion > 0.0f &&
        SkyCloudMip(footprintKm, layer.detailFrequency * 1.5f * 64.0f) < 5.0f;
    const float skirt = wisps ? saturate(1.0f + (base - cut) / (0.08f * range)) * baseRamp : 0.0f;

    if(wisps && shaped <= 0.0f && skirt > 0.0f)
    {
        edge = 0.0f;
        // Shape only (empty-space skipping, the far light samples): a trace of density, so the march steps finely through the skirt.
        return detail ? SkyCloudWispDensity(layer, xz, worldKm.y, footprintKm, skirt) : 1.0e-3f * skirt;
    }

    if(!detail || shaped <= 0.0f || layer.erosion <= 0.0f)
    {
        edge = shaped;
        return lerp(shaped * coverage, veilDensity * column.densityScale, veil);
    }

    // Detail: curl-distorted (wispy bases), wispy to billowy by height and type.
    // Reference look A (2026-12-13): volumetric layers billow at every height (wispy curl-swirled bases read as smoke from below:
    // real cumulus bases are flat and defined), with half the curl and 1.75x the erosion (the lobes carve deeper into the edge).
    const bool billowing = layer.kind != SKY_CLOUD_KIND_LAYER;
    const float detailMip = SkyCloudMip(footprintKm, layer.detailFrequency * 64.0f);
    // Performance pass P2: where the detail is faded out (its mip at 5 and coarser, detailVisible below) the erosion is zero
    // whatever the noise says, so the curl and detail fetches are skipped.
    float4 fine = float4(0.5f, 0.5f, 0.5f, 0.5f);
    float2 swirl = float2(0.0f, 0.0f);

    if(detailMip < 5.0f)
    {
        float3 q = float3(xz.x, worldKm.y, xz.y) * layer.detailFrequency;

        if(layer.curlStrength > 0.0f)
        {
            Texture2D<float2> curl = ResourceDescriptorHeap[curlNoiseIndex];
            swirl = curl.SampleLevel(cloudNoiseSampler, xz * layer.detailFrequency * 0.25f, 0.0f);
            q.xz += swirl * layer.curlStrength * (1.0f - h * 0.7f) * (billowing ? 0.5f : 1.0f);
        }

        Texture3D<float4> detailNoise = ResourceDescriptorHeap[detailNoiseIndex];
        fine = detailNoise.SampleLevel(cloudNoiseSampler, q, detailMip);
    }

    float billowy = fine.r * 0.7f + fine.g * 0.3f;
    // Erode with the Worley distance (1 - inverted Worley): the cell boundaries carve and the cells stay as balls. The inverted
    // Worley itself carves around its feature points, which dents the surface (Reference look P, 2026-12-13).
    billowy = lumpy ? 1.0f - billowy : billowy;
    const float wispy = fine.b * 0.7f + fine.a * 0.3f;
    // Debug bit 13 (the Editor's "Nubis erosion" checkbox; on by default since Josh 16:11Z, ENGINE_CLOUDS_NUBIS_EROSION=0 off):
    // Nubis Cubed's blend, wispy where the shape is thin (the cloud's edge, where its density falls away) and billowy where it
    // rises inward, in place of the blend by height and type. The edge micro-octave below adds to either.
    const float modifier = (cloudDebugFlags & 8192u) != 0u ? lerp(wispy, billowy, smoothstep(0.0f, 0.35f, shaped)) :
        lerp(wispy, billowy, billowing ? max(profile.b, 0.75f) : profile.b);
    // Fade the erosion out where the detail is below a pixel: its mip's mean would thin distant clouds into haze (K2 tried without
    // the fade; far fields turned to grey fog). The layer's erosion (0-1) is doubled so the S5 presets' 0.3-0.45 carve the edges as
    // far as the classic 0.6-0.9.
    const float detailVisible = saturate(1.0f - (detailMip - 3.0f) * 0.5f);
    // ns-look: a smooth deck's edge is frayed by the wispy detail alone, at 60%: the billowy Worley dented its base into lumps.
    float erosion = saturate(lerp(modifier, wispy * 0.6f, smoothDeck) * profile.g * layer.erosion * (billowing ? 3.5f : 2.0f) *
        detailVisible);

    // Cumulus: the billow modifier spread so the billows keep about none of the erosion and the gaps between them carve fully, at
    // a strength that does not saturate (a saturated erosion carves evenly and only shrinks the cloud).
    if(lumpy)
    {
        const float gaps = smoothstep(0.35f, 0.75f, modifier);
        // Reference look D: the base keeps a third of the erosion (a defined, mostly level underside; the full erosion notched it).
        erosion = saturate(gaps * profile.g * layer.erosion * (cumulus ? 3.2f : 2.4f) * detailVisible * lerp(0.35f, 1.0f, smoothstep(0.0f, 0.25f, h)));
    }
    // MICRO: a fine octave (a quarter of the detail period) in the outer band (shaped < 0.4). Clouds pass 2 (Josh 18:17Z, "white
    // paint in water" instead of wispy fog): it thins the density there rather than moving the threshold (a moved threshold folded
    // the hard edge into crisp ribbons).
    float microThin = 1.0f;
    if(cumulus && shaped < 0.4f && detailMip < 3.0f)
    {
        Texture3D<float4> microNoise = ResourceDescriptorHeap[detailNoiseIndex];
        const float2 along = layer.windDirection;
        const float2 across = float2(-along.y, along.x);
        const float2 stretched = along * (dot(xz, along) * 0.5f) + across * dot(xz, across);
        const float4 micro = microNoise.SampleLevel(cloudNoiseSampler, float3(stretched.x, worldKm.y, stretched.y) * layer.detailFrequency * 4.0f + 0.61f, detailMip + 2.0f);
        microThin = saturate(1.0f - 0.8f * ((micro.b * 0.6f + micro.a * 0.4f) - 0.5f) * (1.0f - shaped / 0.4f) * saturate(3.0f - detailMip));
    }
    // Volume look CAULI: billows on the billows. The detail's billowy inverted Worley at 4x its frequency (a 250 m period at the 1 km
    // detail: balls of ~30-125 m), not stretched and not curly (the stretched curly micro-octave made ribbons), carves the gaps
    // between small balls in the outer part of every billow (the shape below 0.6, fading inward), as the billow erosion does a scale up.
    const bool cauliType = cumulus || cbTowers || castellanus || (rolling && SkyCloudVolumeLook(SKY_CLOUD_VOLUME_TYPES));

    if(cauliType && SkyCloudVolumeLook(SKY_CLOUD_VOLUME_CAULI) && shaped < 0.6f && detailMip < 4.0f)
    {
        Texture3D<float4> cauliNoise = ResourceDescriptorHeap[detailNoiseIndex];
        const float4 cauli = cauliNoise.SampleLevel(cloudNoiseSampler, float3(xz.x, worldKm.y, xz.y) * layer.detailFrequency * 4.0f + 0.19f,
            detailMip + 2.0f);
        const float fineGaps = smoothstep(0.35f, 0.75f, 1.0f - (cauli.r * 0.6f + cauli.g * 0.4f));
        // At most half of what the billow erosion left above the threshold: the octave carves bumps into a cloud but never removes
        // a thin one (the field's small cumulus are all outer band and vanished, Ultra HillsMorning 20:55Z).
        const float cauliAdd = fineGaps * lerp(0.08f, 0.3f, strength) * (rolling ? (scRelief ? lerp(0.5f, max(0.5f, smoothstep(0.35f, 0.75f, h)), scCells) : 0.5f) : 1.0f) * (1.0f - smoothstep(0.2f, 0.6f, shaped)) * saturate(4.0f - detailMip) *
            lerp(0.5f, 1.0f, smoothstep(0.0f, 0.25f, h)) * (1.0f - 0.8f * stormAnvil);
        erosion = saturate(erosion + min(cauliAdd, 0.5f * max(shaped - erosion, 0.0f)));
    }
    // T3: fractus and floccus are ragged (more of the shape eroded away); lenticularis smooth.
    if(species == SKY_CLOUD_SPECIES_FRACTUS || species == SKY_CLOUD_SPECIES_FLOCCUS)
    {
        // Torn by the detail itself (its billow modifier, 0-1 over the detail cells), not a uniform threshold: a uniform +35% left
        // stratus fractus as smooth lenses (T3 stills). Floccus a little less.
        const float tear = species == SKY_CLOUD_SPECIES_FRACTUS ? 0.95f : 0.7f;
        erosion = saturate(max(erosion, modifier * tear * detailVisible));
    }
    else if(species == SKY_CLOUD_SPECIES_LENTICULARIS)
    {
        erosion *= 0.35f;
    }

    // The sim's stratus fractus columns (above), torn like the fractus species.
    if(fieldFractus > 0.0f)
    {
        erosion = saturate(max(erosion, modifier * 0.95f * detailVisible * fieldFractus));
    }
    const float eroded = saturate(SkyCloudRemap(shaped, erosion, 1.0f, 0.0f, 1.0f));
    edge = eroded;

    // Cumulus: the same cut (the silhouette does not move) with the density reaching full a short way inside it, not scaled by the
    // coverage (the coverage decides where clouds are, not how thin their edges are: a half-transparent fringe ~100 m wide blurred
    // every billow away).
    if(cumulus)
    {
        // Reference look D: only strong cells (big, thick clouds) get the crisp edge; fragments stay soft and thin (the eroded shape
        // times the coverage, the other types' density) rather than solid chunks.
        // Clouds pass 2 (Josh 18:17Z): over the outer band (the shape below 0.35, the wispy half of the Nubis blend) the density ramps
        // up 3.3x more gently (a translucent margin tens of metres deep, fog-like where the cloud breaks up); the billows inside
        // keep the steep ramp (crisp sunlit tops). The full ramp everywhere made every edge an opaque sheet.
        const float margin = 1.0f - smoothstep(0.0f, 0.35f, shaped);
        float solid = lerp(saturate(eroded * lerp(2.0f, 0.6f, margin)), saturate(eroded * lerp(4.0f, 1.2f, margin)), strength) * microThin;

        // Volume look RAMP: strong cells reach full density at 1 / slope of the eroded range (two thirds by default), weak ones a
        // little later (at half the slope the field's small cumulus vanished, Ultra captures 20:50Z), with the same gentler outer band; squared at the start so the outermost metres are a
        // thin veil and the density gathers inward (the eye sees tens of metres in, where the light falls off with depth).
        if(SkyCloudVolumeLook(SKY_CLOUD_VOLUME_RAMP))
        {
            const float slope = SkyCloudVolumeRampSlope(strength) * lerp(0.85f, 1.0f, strength) * lerp(1.0f, 0.6f, margin);
            const float ramp = saturate(eroded * slope);
            solid = ramp * lerp(ramp, 1.0f, lerp(1.0f, 0.35f, strength)) * microThin;
        }
        // Wisps in the gaps the erosion carved, and over the thin outer rim.
        const float cumulusDensity = wisps ? max(solid, SkyCloudWispDensity(layer, xz, worldKm.y, footprintKm,
            1.0f - saturate(eroded * 4.0f))) : solid;
        return cumulusDensity * SkyCloudRainDarkening(column);
    }

    // Clouds pass 2 (2.5D high clouds, Nubis Evolved): a cirrus sheet's density is drawn out into fibres: the detail volume's cell
    // walls (thin ridges), stretched 8x along the wind and bent by the detail's curl, thicken it into strands with thinner veil between
    // them (fibratus and uncinus rather than soft blobs); the sheet's outline (the cut) is unchanged. Altocumulus keeps its cells.
    float fibres = 1.0f;

    // Skipped where the fibres are below a pixel (mip 5 and coarser: their mean, 1).
    const float fibreMip = SkyCloudMip(footprintKm, layer.detailFrequency * 64.0f);

    const uint sheetType = uint(layer.typeRow * 16.0f);
    // Clouds pass 2 (Josh 14:51Z, SunsetDeck): altocumulus cells take the fibres at their thin edges only (wispy, fibrous
    // breakup around soft cores, less stretched: 2x), where they were smooth opaque blobs.
    // T3: a fibratus cirrostratus takes the cirrus fibres too.
    const bool cirrusFibres = sheetType == SKY_CLOUD_TYPE_CIRRUS ||
        (sheetType == SKY_CLOUD_TYPE_CIRROSTRATUS && species == SKY_CLOUD_SPECIES_FIBRATUS);

    if(layer.kind == SKY_CLOUD_KIND_LAYER && (cirrusFibres || sheetType == SKY_CLOUD_TYPE_ALTOCUMULUS) && eroded > 0.0f && fibreMip < 5.0f)
    {
        const float2 along = layer.windDirection;
        const float2 across = float2(-along.y, along.x);
        float2 fibreXz = (along * (dot(xz, along) * (cirrusFibres ? 0.125f : 0.5f)) + across * dot(xz, across)) * layer.detailFrequency;
        // The detail's curl sample (none where the layer has no curl: straight fibres).
        // T3: uncinus hooks: the fibres bent three times as far.
        fibreXz += swirl * (species == SKY_CLOUD_SPECIES_UNCINUS ? 1.8f : 0.6f);
        Texture3D<float4> fibreNoise = ResourceDescriptorHeap[detailNoiseIndex];
        const float4 fibre = fibreNoise.SampleLevel(cloudNoiseSampler, float3(fibreXz.x, 0.37f, fibreXz.y), fibreMip);
        const float strands = smoothstep(0.35f, 0.85f, 1.0f - (fibre.b * 0.6f + fibre.a * 0.4f));
        // Faded out where the fibres are below a pixel (their mean, not a haze).
        // T3: spissatus is dense enough to hide most of its fibres.
        const float fibreShare = cirrusFibres ? (species == SKY_CLOUD_SPECIES_SPISSATUS ? 0.4f : 1.0f) :
            1.0f - smoothstep(0.1f, 0.6f, eroded);
        fibres = lerp(1.0f, lerp(cirrusFibres ? 0.35f : 0.1f, cirrusFibres ? 1.5f : 1.2f, strands), saturate(1.0f - (fibreMip - 3.0f) * 0.5f) * fibreShare);
    }

    // Volume look TYPES + RAMP (Josh 19:09Z: the stratocumulus deck and the Cb towers had hard, painted edges): every volumetric type
    // other than cumulus gets the soft outer layer too. The density builds up from the cut, squared at the start, and reaches the
    // type's own linear profile at 1 / slope of the eroded range (the Editor's density falloff deepens it, as on cumulus). The cut,
    // and so the silhouette, does not move (no seams: the Cb part dropped on 2026-12-15 moved the cut with extra erosion).
    float typeRamp = 1.0f;

    if(layer.kind != SKY_CLOUD_KIND_LAYER && SkyCloudVolumeLook(SKY_CLOUD_VOLUME_TYPES) && SkyCloudVolumeLook(SKY_CLOUD_VOLUME_RAMP))
    {
        const float ramp = saturate(eroded * SkyCloudVolumeRampSlope(1.0f));
        typeRamp = ramp * lerp(ramp, 1.0f, 0.35f);
    }

    // T3 translucidus: thin enough to show the sun's disc.
    const float translucent = variety == SKY_CLOUD_VARIETY_TRANSLUCIDUS ? 0.35f : 1.0f;
    return lerp(eroded * coverage * fibres * typeRamp, veilDensity, veil) * SkyCloudRainDarkening(column) * translucent;
}

float SkyCloudDensityLod(SkyCloudLayer layer, float3 worldKm, float heightFraction, bool detail, float footprintKm)
{
    float edge;
    return SkyCloudDensityEdge(layer, worldKm, heightFraction, detail, footprintKm, edge);
}

float SkyCloudDensity(SkyCloudLayer layer, float3 worldKm, float heightFraction, bool detail)
{
    return SkyCloudDensityLod(layer, worldKm, heightFraction, detail, 0.0f);
}

// The share of the sky's ambient light at a height in a layer (the type LUT's a).
float SkyCloudTypeOcclusion(SkyCloudLayer layer, float heightFraction)
{
    Texture2D<float4> typeLut = ResourceDescriptorHeap[typeLutIndex];
    return typeLut.SampleLevel(lutSampler, float2(saturate(heightFraction), layer.typeRow), 0.0f).a;
}

// A planet-centred position (km, the camera at (0, R + h, 0)) in cloud world coordinates (x, altitude, z), flat around the camera.
float3 SkyCloudWorld(float3 planetPosition, float radius)
{
    return float3(planetPosition.x + cloudCameraWorldKm.x, radius - bottomRadius, planetPosition.z + cloudCameraWorldKm.y);
}

bool SkyCloudSphere(float3 origin, float3 direction, float originRadiusSquaredMinus, out float near, out float far)
{
    // |o + t d|^2 = r^2 with c = |o|^2 - r^2 given exactly by the caller.
    const float b = dot(origin, direction);
    const float discriminant = b * b - originRadiusSquaredMinus;
    near = 0.0f;
    far = -1.0f;

    if(discriminant < 0.0f)
    {
        return false;
    }

    const float root = sqrt(discriminant);
    near = -b - root;
    far = -b + root;
    return true;
}

// |o|^2 - r^2 for the camera origin, exactly, from altitudes (km).
float SkyCloudOriginTerm(float originAltitude, float radius)
{
    const float shellAltitude = radius - bottomRadius;
    return (originAltitude - shellAltitude) * (2.0f * bottomRadius + originAltitude + shellAltitude);
}

float SkyCloudHenyeyGreenstein(float g, float cosTheta)
{
    const float g2 = g * g;
    return (1.0f - g2) / (4.0f * PI * pow(max(1.0f + g2 - 2.0f * g * cosTheta, 1.0e-4f), 1.5f));
}

// ---- Lighting (cloud rebuild K2, DESIGN.md §4.2) ---------------------------------------------------------------------------------

// The light volume's optical depth toward the sun (x) and straight up (y) at a cloud world position (km: x, altitude, z). A point
// below the volume reads the bottom where the sun's line through it enters (the light reaching it passed there); above the volume
// nothing shadows it but the 2D layers above (not in the volume's reach, 0). False outside the volume or without one.
float2 SkyCloudColumnDepths(float3 world, uint sunSteps, uint upSteps, float footprint);

// Reference look D (2026-12-13): where in each step the light marches sample (0-1). The camera samples set it per sample from a hash
// of their position (SkyCloudInScattering); fixed midpoints quantized the light on crisp surfaces into parallel bands (the hatching
// on the sides of small puffs). The light volume keeps the midpoint.
static float g_skyCloudLightJitter = 0.5f;
// Look 3b (pass 2): the fast tiers' per-frame offset of that jitter, set by the trace kernels from the frame (the history averages the
// positions; Reference keeps its still pattern). Unset (-1): the fixed midpoint.
static float g_skyCloudLightFrame = -1.0f;
// Clouds pass 2: the light samples along one camera ray, counted (each takes the next golden-ratio step from the pixel's start).
static uint g_skyCloudLightSample = 0u;
// Volume look AO: the optical depth of the near full-detail sample straight up (SkyCloudVolumetricDepths sets it; 0 without it).
static float g_skyCloudNearUpDepth = 0.0f;
// Volume-look cost pass: the march's own density at the point (normalized, eroded; -1 none), set just before its in-scattering.
// The first near segment (0-10 m) takes it instead of a full-detail sample 5 m toward the sun.
static float g_skyCloudPointDensity = -1.0f;
// Volume look GLOW: how deep the lit point lies inside the cloud (its eroded shape; SkyCloudInScattering sets it, 0 for sheets).
static float g_skyCloudLitEdge = 0.0f;
// Powder on 2D sheets (Josh 20:26Z, "doesn't affect Cirrus"): a sheet's lighting density is its cover-normalized density (near 1
// wherever it shows), so HDRP's powder (saturated past ~0.17) never moved; the sheet passes its opacity instead (thin veils low).
// Negative: use the lighting density.
static float g_skyCloudPowderDensity = -1.0f;

float SkyCloudPositionHash(float3 position)
{
    // The point on a 0.25 m lattice (floor: no doubled cell at 0) through PCG3D (Jarzynski & Olano 2020); the float's raw bits
    // through a multiply-xor hash left structure along the world axes.
    uint3 v = uint3(int3(floor(position * 4096.0f)));
    v = v * 1664525u + 1013904223u;
    v.x += v.y * v.z;
    v.y += v.z * v.x;
    v.z += v.x * v.y;
    v ^= v >> 16u;
    v.x += v.y * v.z;
    v.y += v.z * v.x;
    v.z += v.x * v.y;
    return float(v.x >> 8u) / 16777216.0f;
}

// K3 Reference: no light volume: every lookup is the exact column at the point (32 steps to the sun, 16 up per layer).
static const uint SKY_CLOUD_TIER_REFERENCE = 4u;

// Clouds pass 2: the wind (km/s, world x and z) at an altitude (km above the ground): the layer that holds it, else the nearest.
float2 SkyCloudWindAtAltitude(float altitudeKm)
{
    const float radius = bottomRadius + altitudeKm;
    float best = 1.0e9f;
    float2 wind = float2(0.0f, 0.0f);

    for(uint index = 0u; index < min(cloudLayerCount, SKY_CLOUD_MAXIMUM_LAYERS); ++index)
    {
        const SkyCloudLayer layer = cloudLayers[index];
        const float away = max(max(layer.bottomRadius - radius, radius - layer.topRadius), 0.0f);

        if(away < best)
        {
            best = away;
            wind = layer.windDirection * layer.windSpeed;
        }
    }

    return wind;
}

// parts: 1 the depth to the sun, 2 the depth straight up, 3 both. Reference marches only the parts asked for (a cloud sample's light
// reads the sun's depth beyond its near stretch, the up depth at the point and the ground's sun depth under it: one column each
// rather than three full ones); the light volume returns both either way.
bool SkyCloudLightVolumeSample(float3 worldKm, out float2 depth, uint parts = 3u)
{
    depth = float2(0.0f, 0.0f);

    if(g_skyCloudReferenceKernel && cloudQualityTier == SKY_CLOUD_TIER_REFERENCE)
    {
        // 64 steps to the sun: the cumulus look's hard surfaces band with 32.
        depth = SkyCloudColumnDepths(worldKm, (parts & 1u) != 0u ? 64u : 0u, (parts & 2u) != 0u ? 16u : 0u, 0.0f);
        return all(isfinite(depth));
    }

    if(lightVolumeValid == 0u)
    {
        return false;
    }

    float3 p = worldKm;
    float upBelow = 0.0f;

    if(p.y < lightVolumeBottom)
    {
        if(directionToSun.y <= 0.01f)
        {
            return false;
        }

        p += directionToSun * ((lightVolumeBottom - p.y) / directionToSun.y);
        upBelow = 1.0f;
    }

    if(p.y > lightVolumeBottom + lightVolumeHeight)
    {
        return true;
    }

    const float w = (p.y - lightVolumeBottom) / max(lightVolumeHeight, 1.0e-3f);

    // Clouds pass 2: the camera passes read each slice where its clouds were when it was built: upwind by the layer's wind times
    // the slice's age (one slice is rebuilt a frame; without this the shading stood still for 32 frames and then snapped).
    if((lightVolumeSliceStart & 0x80000000u) != 0u)
    {
        const uint cursor = lightVolumeSliceStart & 0xFFu;
        const uint whole = (lightVolumeSliceStart >> 8u) & 0xFFFFu;
        const uint slice = min(uint(max(w, 0.0f) * float(lightVolumeSlices)), lightVolumeSlices - 1u);
        const uint ageFrames = min((cursor + 2u * lightVolumeSlices - 1u - slice) % lightVolumeSlices, whole);
        p.xz -= SkyCloudWindAtAltitude(p.y) * (float(ageFrames) * cloudTimeDelta);
    }

    const float2 uv = (p.xz - lightVolumeOrigin) / lightVolumeExtent;

    if(any(uv < 0.0f) || any(uv > 1.0f))
    {
        return false;
    }

    Texture3D<float2> volume = ResourceDescriptorHeap[lightVolumeIndex];
    depth = volume.SampleLevel(lutSampler, float3(uv.x, uv.y, w), 0.0f);
    // Below the volume the upward depth is the one above the bottom under the point itself.
    if(upBelow > 0.0f)
    {
        const float2 below = (worldKm.xz - lightVolumeOrigin) / lightVolumeExtent;
        depth.y = all(below >= 0.0f) && all(below <= 1.0f) ? volume.SampleLevel(lutSampler, float3(below, 0.0f), 0.0f).y : depth.y;
    }

    return all(isfinite(depth));
}

// How far inside the light volume's sides a point is: 0 at a side or outside (or without a volume), 1 from 8% of the extent in.
float SkyCloudLightVolumeWeight(float3 worldKm)
{
    if(cloudQualityTier == SKY_CLOUD_TIER_REFERENCE)
    {
        return 1.0f;
    }

    if(lightVolumeValid == 0u)
    {
        return 0.0f;
    }

    const float2 uv = (worldKm.xz - lightVolumeOrigin) / lightVolumeExtent;
    const float2 inside = min(uv, 1.0f - uv);
    return saturate(min(inside.x, inside.y) / 0.08f);
}

// The optical depth from a point (world km) to the sun through every layer (sunSteps quadratically spaced steps over at most 60 km,
// the 2D layers where the sun's line crosses them) and straight up (upSteps per layer). The light volume's texels (footprint: half a
// texel; the detail averaged in at the texel) and, K3 Reference, every cloud sample's own light (footprint 0: full detail over the
// first 2 km at each step's footprint, up to 50 m).
float2 SkyCloudColumnDepths(float3 world, uint sunSteps, uint upSteps, float footprint)
{
    const float3 toSun = directionToSun;
    const bool reference = footprint <= 0.0f;
    float top = world.y;

    for(uint index = 0u; index < min(cloudLayerCount, SKY_CLOUD_MAXIMUM_LAYERS); ++index)
    {
        top = max(top, cloudLayers[index].topRadius - bottomRadius);
    }

    float sunDepth = 0.0f;
    const float total = toSun.y > 0.01f ? min((top - world.y) / toSun.y, 60.0f) : 60.0f;
    float previous = 0.0f;

    for(uint step = 0u; step < sunSteps && total > 0.0f; ++step)
    {
        const float fraction = float(step + 1u) / float(sunSteps);
        const float distance = total * fraction * fraction;
        const float segment = distance - previous;
        const float3 at = world + toSun * lerp(previous, distance, g_skyCloudLightJitter);

        for(uint index = 0u; index < min(cloudLayerCount, SKY_CLOUD_MAXIMUM_LAYERS); ++index)
        {
            const SkyCloudLayer layer = cloudLayers[index];
            const float bottom = layer.bottomRadius - bottomRadius;
            const float thickness = layer.topRadius - layer.bottomRadius;

            if(layer.kind != SKY_CLOUD_KIND_LAYER && at.y >= bottom && at.y <= bottom + thickness)
            {
                // The footprint of a texel, not of the (long) step: the coverage cut of a shape blurred over kilometres leaves
                // density everywhere (the S5 shadow bias).
                // The detail only over the first kilometre: further on, the near samples and the march do not see it either.
                // Reference: the detail over the first 2 km, at the step's footprint up to 50 m.
                sunDepth += SkyCloudDensityLod(layer, at, (at.y - bottom) / thickness, previous < (reference ? 2.0f : 1.0f),
                    reference ? min(0.5f * segment, 0.05f) : footprint) * layer.density * segment;
            }
        }

        previous = distance;
    }

    float upDepth = 0.0f;

    for(uint index = 0u; index < min(cloudLayerCount, SKY_CLOUD_MAXIMUM_LAYERS); ++index)
    {
        const SkyCloudLayer layer = cloudLayers[index];
        const float bottom = layer.bottomRadius - bottomRadius;
        const float thickness = layer.topRadius - layer.bottomRadius;

        if(layer.kind == SKY_CLOUD_KIND_LAYER)
        {
            // A 2D layer above: its depth where the sun's line (and the vertical) cross it. Reference: 10 m above the point at least
            // (a sheet's own samples sit at its altitude, and the float rounding of their height put some under it: the sheet shadowed
            // itself by its slant depth in stripes).
            if(bottom > world.y + (reference ? 0.01f : 0.0f))
            {
                if(toSun.y > 0.01f && sunSteps > 0u)
                {
                    const float3 crossing = world + toSun * ((bottom - world.y) / toSun.y);
                    sunDepth += SkyCloudSheetDepth(SkyCloudDensityLod(layer, crossing, 0.5f, true, reference ? 0.05f : 2.0f * footprint),
                        layer.density) * SkyCloudSheetSlant(toSun.y);
                }

                if(upSteps > 0u)
                {
                    upDepth += SkyCloudSheetDepth(SkyCloudDensityLod(layer, float3(world.x, bottom, world.z), 0.5f, true,
                        reference ? 0.05f : 2.0f * footprint), layer.density);
                }
            }

            continue;
        }

        // Straight up through the part of this layer above the texel.
        const float start = max(bottom, world.y);
        const float end = bottom + thickness;

        if(end <= start || upSteps == 0u)
        {
            continue;
        }

        const float segment = (end - start) / float(upSteps);

        for(uint step = 0u; step < upSteps; ++step)
        {
            const float altitude = start + (float(step) + g_skyCloudLightJitter) * segment;
            upDepth += SkyCloudDensityLod(layer, float3(world.x, altitude, world.z), (altitude - bottom) / thickness, true,
                reference ? min(segment, 0.05f) : max(segment, 2.0f * footprint)) * layer.density * segment;
        }
    }

    return float2(min(sunDepth, 6.0e4f), min(upDepth, 6.0e4f));
}

// The light volume's texels (SkyCloudColumnDepths: 24 steps to the sun, 8 up per layer).
[numthreads(8, 8, 1)]
void CSCloudLightVolume(uint3 dispatchThread : SV_DispatchThreadID)
{
    const uint slice = lightVolumeSliceStart + dispatchThread.z;

    if(dispatchThread.x >= lightVolumeSize || dispatchThread.y >= lightVolumeSize || slice >= lightVolumeSlices)
    {
        return;
    }

    const float texel = lightVolumeExtent / float(lightVolumeSize);
    const float sliceHeight = lightVolumeHeight / float(lightVolumeSlices);
    const float3 world = float3(lightVolumeOrigin.x + (float(dispatchThread.x) + 0.5f) * texel,
        lightVolumeBottom + (float(slice) + 0.5f) * sliceHeight, lightVolumeOrigin.y + (float(dispatchThread.y) + 0.5f) * texel);
    RWTexture3D<float2> output = ResourceDescriptorHeap[lightVolumeOutputIndex];
    output[uint3(dispatchThread.xy, slice)] = SkyCloudColumnDepths(world, 24u, 8u, texel * 0.5f);
}

// The near light samples: two full-detail steps toward the light (the first SKY_CLOUD_NEAR_LIGHT_KM), so billows shadow themselves.
static const float SKY_CLOUD_NEAR_LIGHT_KM = 0.16f;

// The phase of the first octave: the larger of the two weighted Henyey-Greenstein lobes (a sharper silver lining than their sum),
// normalized on the CPU (phaseNormalization), with a 5% isotropic floor. Later octaves (multiple scattering) use the blend with g
// scaled down.
float SkyCloudPhase(SkyCloudLayer layer, float cosTheta, float c, bool first)
{
    if(first)
    {
        const float lobes = max(layer.phaseBlend * SkyCloudHenyeyGreenstein(layer.phaseForward, cosTheta),
            (1.0f - layer.phaseBlend) * SkyCloudHenyeyGreenstein(layer.phaseBackward, cosTheta)) * layer.phaseNormalization;
        return lerp(lobes, 1.0f / (4.0f * PI), 0.05f);
    }

    return lerp(SkyCloudHenyeyGreenstein(layer.phaseBackward * c, cosTheta), SkyCloudHenyeyGreenstein(layer.phaseForward * c, cosTheta),
        layer.phaseBlend);
}

// One light's in-scattered radiance per unit scattering at a cloud point: the light above the atmosphere, through the air (the
// transmittance LUT at the point) and through the cloud (opticalDepth).
//   single scattering  the first octave: exp(-tau) times the max-of-lobes phase (the silver lining)
//   multiple scattering  the light that has scattered many times inside the cloud, about isotropic and far less attenuated: the layer's
//                      multipleScattering (0-1) x SKY_CLOUD_MS_ORDERS (the summed strength of the higher orders) / 4 pi x exp(-0.15 tau),
//                      with a mild forward lobe. Three Wrenninge octaves (S5, K1) put out about a third of this at a sunlit top, which
//                      left tops grey (CumulusField: tops at about the albedo-0.3 ground's radiance). Below the Lambertian bound E / pi:
//                      at tau = 0 a deep cloud returns albedo x (multipleScattering x 3 / 4 pi + phase), at most 0.24 E against 0.32 E.
//   dark edges         Nubis Evolved's in-scatter probability: where the cloud is thin (density, its 0-1 share of the layer's full
//                      density) little light has scattered enough times yet, so the multiple scattering is scaled down there (toward
//                      the base more than the top; to 40% at most, with the light behind the viewer), by the type's darkEdge
//                      (ENGINE_CLOUDS_DARK_EDGES=0: off, the energy gate).
// Clouds pass 2 (Josh 14:53Z, "the clouds are still very much grey and not white"): 6 (was 3). Card test, sun behind the camera,
// post-tone-map luma: a white (0.8) Lambertian sphere 211-217 and an 18% grey one 112-118; at 3 the sunlit deck tops seen from
// above peaked at 167 (median 141), between the two cards, where a thick cloud's tops should be about as bright as the white card;
// at 6, 201 (median 174), with the white card at 212. A semi-infinite cloud then reflects about albedo x 0.8 of the light, like a
// white diffuse surface, instead of about half of it. (5 gave 194.)
static const float SKY_CLOUD_MS_ORDERS = 6.0f;

// Clouds pass 2: the longest step inside a Weather Field layer's cloud, as a share of the column's cloud depth (see the march).
static const float SKY_CLOUD_FIELD_IN_CLOUD_SHARE = 0.125f;
// Clouds pass 2 (Josh 16:09Z): a field layer's empty-space probe inside a column's height band steps at least the span over this
// (was 96, the envelope's own coarse step). On a grazing ray the band's span is tens of kilometres and its 96th ~600 m, longer than
// a forming cumulus: whether a trace found one hung on its jitter, so Medium drew them as dotted haze (bright and dark specks, the
// history holding each pixel's few hits) and Ultra lost most of them. At 384 every tier finds them as the full trace does
// (HillsMorning +6 h); 192 cost the same and missed some. The cost is the clouds now drawn: Medium 1.19 -> 1.86 ms, Ultra 2.12 ->
// 3.47 ms trace (indicative). Scenes without a Weather Field are unchanged.
static const float SKY_CLOUD_FIELD_PROBE_DIVISOR = 384.0f;

// Reference look B (2026-12-13): the multiply scattered light falls off as a power of the optical depth, (1 + 0.075 tau)^-2, not
// exponentially. Over the first few optical depths it is as steep as the old exp(-0.15 tau) (lobes keep their shading); deeper it
// follows the slow diffusion tail of a thick slab (two-stream), so the base of a 2 km cumulus (tau about 100 below the sunlit top)
// keeps ~1.4% of the top's diffuse light instead of e^-15 (black from below).
float SkyCloudDiffuseTransmittance(float opticalDepth)
{
    // Reference look G (Josh 23:36Z, evenly lit clouds): 65% falls off exponentially (exp(-0.2 tau)) and 35% keeps the slow tail,
    // so billows facing away from the sun shade against the lit ones (lit:shadow about 3:1 over the first 5 optical depths, was 1.9:1).
    const float t = 1.0f / (1.0f + 0.075f * opticalDepth);
    // Ten types T2 (experiment, cloudExperimentFlags bit 2): the tail as a thick slab's diffuse transmission, 1 / (1 + 0.075 tau)
    // (two-stream: 1 / (1 + 0.75 (1 - g) tau)), not its square: a 6 km nimbostratus' base (tau ~180) keeps 2.4% of the top's
    // diffuse light rather than 0.17% (black from below).
    const float tail = (cloudExperimentFlags & 4u) != 0u ? t : t * t;
    return 0.65f * exp(-0.2f * opticalDepth) + 0.35f * tail;
}

float3 SkyCloudLight(SkyAtmosphereParameters atmosphere, SkyCloudLayer layer, float3 position, float radius, float3 view,
    float3 toLight, float3 irradiance, float opticalDepth, float density, float heightFraction)
{
    const float altitude = max(radius - atmosphere.bottomRadius, 0.0f);
    const float cosZenith = dot(position / radius, toLight);
    const float rho2 = altitude * (2.0f * atmosphere.bottomRadius + altitude);
    const float3 air = SunTransmittanceAt(atmosphere, radius, rho2, cosZenith);

    if(all(air <= 0.0f))
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    const float cosTheta = dot(view, toLight);
    const float single = exp(-opticalDepth) * SkyCloudPhase(layer, cosTheta, 1.0f, true);
    const float multiplePhase = lerp(1.0f / (4.0f * PI), SkyCloudHenyeyGreenstein(0.3f * layer.phaseForward, cosTheta), 0.5f);
    // Volume look GLOW: toward the light the sun-ward depth counts less the deeper the point lies (Nubis Cubed: 0.25 -> 0.05).
    const float glow = SkyCloudVolumeLook(SKY_CLOUD_VOLUME_GLOW) ?
        lerp(1.0f, lerp(1.0f, 0.2f, saturate(g_skyCloudLitEdge / 0.3f)), saturate(cosTheta / 0.9f)) : 1.0f;
    float multiple = layer.multipleScattering * SKY_CLOUD_MS_ORDERS * multiplePhase *
        SkyCloudDiffuseTransmittance(opticalDepth * glow);

    if((cloudDebugFlags & 2u) == 0u && layer.darkEdge > 0.0f)
    {
        const float probability = pow(saturate(density * 3.0f), SkyCloudRemap(saturate((heightFraction - 0.3f) / 0.55f), 0.0f, 1.0f,
            0.5f, 2.0f));
        // Seen with the light behind the viewer (Nubis: the dark edges show then), and never below 40%: a whole thin wisp near the
        // camera otherwise turned into a grey veil over the field behind it.
        multiple *= lerp(1.0f, lerp(0.4f, 1.0f, probability), layer.darkEdge * (0.5f - 0.5f * cosTheta));
    }

    // Powder effect (Josh 19:33Z; Unity HDRP's PowderEffect, VolumetricCloudsUtilities.hlsl, HZD's powdered sugar): the light
    // darkened where the point's cloud is thin, seen with the light behind the viewer; Sky > Clouds "Powder effect" (the scene's
    // cloudPowder, 0-1, default 1 since Josh 20:27Z; HDRP's default is 0.25), experiment bits 8-15. Separate from the dark edges above.
    const float powderIntensity = float((cloudExperimentFlags >> 8u) & 255u) / 255.0f;
    // Powder on optically thin cloud (Josh 20:27Z, Cirrus as a volumetric layer unchanged too): the lighting density is a share of
    // the layer's own full density, so a thin cirrus layer (1.2 per km) read as dense as a cumulus core (300 per km). The powder
    // takes the lesser of that share and the optical depth over 100 m (the share x the layer's extinction x 0.1 km): dense layers
    // (tens per km and up: cumulus, decks, Cb) keep the share (their edges as approved), thin ones (cirrus, thin alto sheets) go by
    // their real thinness. 2D sheets pass their opacity (g_skyCloudPowderDensity).
    const float powderDensity = g_skyCloudPowderDensity >= 0.0f ? g_skyCloudPowderDensity : min(density, density * layer.density * 0.1f);
    const float powder = saturate((1.0f - exp(-powderDensity * 4.0f)) * 2.0f);
    // "Powder in all directions" (Josh 19:55Z, experiment bit 16): without HDRP's gate by the angle to the light, so thin cloud
    // toward the sun darkens too.
    const float powderAngle = (cloudExperimentFlags & 65536u) != 0u ? 1.0f : smoothstep(0.5f, -0.5f, cosTheta);
    const float powderEffect = lerp(1.0f, lerp(1.0f, powder, powderAngle), powderIntensity);
    return irradiance * air * (single + multiple) * powderEffect;
}

// The optical depths of a volumetric layer's in-scattering, every sample through one density call (register-count pass: separate
// near, light and up marches inlined the density up to 30 times, unrolled, and cost the trace ~1 ms whether they ran or not):
//   near      the near light samples toward the sun (SKY_CLOUD_NEAR_LIGHT_KM), full detail: Reference 16 jittered even steps,
//             else the midpoints of 40 and 120 m (so billows shadow themselves)
//   sun       outside the light volume (fallback): six quadratically spaced shape-only steps from beyond toward the sun, to the
//             layer's top (at most three thicknesses)
//   up        outside the light volume (fallback): four shape-only steps straight up to the layer's top (the ambient's occlusion)
//   moon      the moon's light: the same six steps from the point toward the moon
// Returns (near, sun, up, moon).
float4 SkyCloudVolumetricDepths(SkyCloudLayer layer, float3 position, float radius, float3 beyond, bool fallback, bool moon)
{
    const float thickness = layer.topRadius - layer.bottomRadius;
    const bool reference = cloudQualityTier == SKY_CLOUD_TIER_REFERENCE;
    const bool nearThree = !reference && SkyCloudVolumeLook(SKY_CLOUD_VOLUME_NEAR);
    const uint nearSteps = reference ? 16u : (nearThree ? 3u : 2u);
    const uint sunEnd = nearSteps + (fallback ? 6u : 0u);
    const float upSpan = layer.topRadius - radius;
    const uint upEnd = sunEnd + (fallback && upSpan > 0.0f ? 4u : 0u);
    const uint moonEnd = upEnd + (moon ? 6u : 0u);
    // Volume look AO: one full-detail step straight up over the first 80 m (its midpoint, 40 m), after the others.
    const uint nearUpEnd = moonEnd + (SkyCloudVolumeLook(SKY_CLOUD_VOLUME_AO) ? 1u : 0u);
    g_skyCloudNearUpDepth = 0.0f;
    const float3 up = position / radius;
    const bool nearDetail = g_skyCloudPointSmooth < 0.5f;
    float4 depths = float4(0.0f, 0.0f, 0.0f, 0.0f);
    float previous = 0.0f;
    float total = 0.0f;

    [loop]
    for(uint step = 0u; step < nearUpEnd; ++step)
    {
        float3 sample;
        float sampleRadius;
        float segment;
        bool detail = false;
        uint slot;

        if(step < nearSteps)
        {
            // Near: Reference 16 jittered even steps over the near span; else the midpoints of 40 and 120 m.
            // Look 3b (pass 2) tried three jittered segments (15, 35, 110 m): the same look at High for +0.38 ms.
            float middle;

            if(reference)
            {
                segment = SKY_CLOUD_NEAR_LIGHT_KM / 16.0f;
                middle = (float(step) + g_skyCloudLightJitter) * segment;
            }
            else
            {
                // Volume look NEAR: 0-10, 10-40 and 40-160 m.
                const float segmentStart = nearThree ? (step == 0u ? 0.0f : (step == 1u ? 0.01f : 0.04f)) : (step == 0u ? 0.0f : 0.04f);
                segment = nearThree ? (step == 0u ? 0.01f : (step == 1u ? 0.03f : 0.12f)) : (step == 0u ? 0.04f : 0.12f);
                middle = segmentStart + segment * 0.5f;
            }

            if(nearThree && step == 0u && g_skyCloudPointDensity >= 0.0f)
            {
                depths.x += g_skyCloudPointDensity * layer.density * segment;
                continue;
            }

            sample = position + directionToSun * middle;
            sampleRadius = length(sample);
            detail = nearDetail;
            slot = 0u;
        }
        else if(step >= moonEnd)
        {
            segment = 0.08f;
            sample = position + up * 0.04f;
            sampleRadius = radius + 0.04f;
            detail = nearDetail;
            slot = 4u;
        }
        else if(step < sunEnd || (step >= upEnd))
        {
            // Sun (fallback) or moon: six quadratically spaced steps to the layer's top (at most three thicknesses), shape only.
            const bool sun = step < sunEnd;
            const uint first = sun ? nearSteps : upEnd;
            const float3 from = sun ? beyond : position;
            const float3 toLight = sun ? directionToSun : directionToMoon;

            if(step == first)
            {
                const float radiusSquared = dot(from, from);
                float near;
                float far;
                total = 3.0f * thickness;

                if(SkyCloudSphere(from, toLight, radiusSquared - layer.topRadius * layer.topRadius, near, far) && far > 0.0f)
                {
                    total = min(far, total);
                }

                previous = 0.0f;
            }

            const float fraction = float(step - first + 1u) / 6.0f;
            const float distance = total * fraction * fraction;
            segment = distance - previous;
            const float middle = 0.5f * (distance + previous);
            previous = distance;
            sample = from + toLight * middle;
            sampleRadius = length(sample);

            if((sampleRadius - layer.bottomRadius) / thickness > 1.0f)
            {
                // The rest of this march is above the layer.
                step = sun ? sunEnd - 1u : moonEnd - 1u;
                continue;
            }

            slot = sun ? 1u : 3u;
        }
        else
        {
            // Up (fallback): four shape-only steps straight up to the layer's top.
            segment = upSpan / 4.0f;
            const float offset = (float(step - sunEnd) + 0.5f) * segment;
            sample = position + up * offset;
            sampleRadius = radius + offset;
            slot = 2u;
        }

        const float heightFraction = (sampleRadius - layer.bottomRadius) / thickness;

        if((slot != 2u && slot != 4u && heightFraction < 0.0f) || (slot != 2u && heightFraction > 1.0f))
        {
            continue;
        }

        // Volume-look cost pass: the AO sample reads its noise at a 250 m footprint (coarser mips; it dims the sky light by the cloud
        // over the point, not its fine edges).
        const float depth = SkyCloudDensityLod(layer, SkyCloudWorld(sample, sampleRadius), heightFraction, detail,
            slot == 4u ? 0.25f : segment) * layer.density * segment;
        depths.x += slot == 0u ? depth : 0.0f;
        depths.y += slot == 1u ? depth : 0.0f;
        depths.z += slot == 2u ? depth : 0.0f;
        depths.w += slot == 3u ? depth : 0.0f;
        g_skyCloudNearUpDepth += slot == 4u ? depth : 0.0f;
    }

    return depths;
}

// Radiance per unit scattering at a cloud point from the sun, the moon and the ambient light. density: the point's normalized density
// (0-1, eroded). Volumetric: the sun's optical depth is two near full-detail steps plus the light volume beyond them (the light march
// outside it); a 2D layer: its own slant depth plus the light volume (the layers below it in the volume never shadow it).
// Ambient (K2): the clear sky's mean radiance above (texel 0), dimmed by the clouds above (the volume's upward depth; light through
// them still arrives, diffused, so at most to 45%); the lit ground below (texel 1), dimmed by the clouds' shadow on it; both occluded by
// the type's ambient occlusion and the point's own density.
float3 SkyCloudInScattering(SkyAtmosphereParameters atmosphere, SkyCloudLayer layer, float3 position, float radius, float3 view,
    float heightFraction, float verticalOpticalDepth, float density, float edge)
{
    const bool sheet = layer.kind == SKY_CLOUD_KIND_LAYER;
    const float3 up = position / radius;
    // Clouds pass 2: the fast tiers start from the pixel's blue noise (set by the trace kernels with the trace's golden-ratio offset)
    // and take a golden-ratio step per light sample along the ray. A position hash was white noise, re-rolled every trace: at Ultra
    // (2x2 blocks, fine steps) it stood over whole cloud bodies as salt-and-pepper grain the history could not average away.
    g_skyCloudLightJitter = cloudQualityTier == SKY_CLOUD_TIER_REFERENCE ? SkyCloudPositionHash(position) :
        (g_skyCloudLightFrame >= 0.0f ? frac(g_skyCloudLightFrame + float(g_skyCloudLightSample) * 0.61803399f) : 0.5f);
    g_skyCloudLightSample += 1u;
    g_skyCloudLitEdge = max(edge, 0.0f);
    const float3 world = SkyCloudWorld(position, radius);
    float2 volume = float2(0.0f, 0.0f);
    float sunDepth;
    float upDepth;
    float4 volumetricDepths = float4(0.0f, 0.0f, 0.0f, 0.0f);

    if(sheet)
    {
        sunDepth = verticalOpticalDepth * SkyCloudSheetSlant(dot(up, directionToSun));
        upDepth = verticalOpticalDepth;

        if((cloudQualityTier == SKY_CLOUD_TIER_REFERENCE || world.y <= lightVolumeBottom + lightVolumeHeight) &&
            SkyCloudLightVolumeSample(world, volume))
        {
            sunDepth += volume.x;
            upDepth += volume.y;
        }
    }
    else
    {
        // Clouds pass 2 (look 3f, silver lining): the fast tiers read the light volume 400 m toward the sun, past the near steps. Its
        // 312 m texels, trilinearly filtered, bleed a cloud's depth a texel outward: read at 160 m, a rim lit through the cloud's
        // thin edge (and every face near the cloud's sunward side) took the body's shadow, so clouds seen against the sun stayed grey
        // and decks were darker than the march without the volume. The 160-400 m between is not counted; a light march there cost
        // +0.3-0.6 ms (High) for the same look.
        const float3 beyond = position + directionToSun * (cloudQualityTier == SKY_CLOUD_TIER_REFERENCE ? SKY_CLOUD_NEAR_LIGHT_KM : 0.4f);
        const float beyondRadius = length(beyond);

        const float3 beyondWorld = SkyCloudWorld(beyond, beyondRadius);
        // Toward the volume's sides the march takes over over the outer 8% (no seam where the volume ends at the horizon).
        float weight = SkyCloudLightVolumeWeight(beyondWorld);
        float volumeSun = 0.0f;
        float volumeUp = 0.0f;
        float marchSun = 0.0f;
        float marchUp = 0.0f;

        if(weight > 0.0f && SkyCloudLightVolumeSample(beyondWorld, volume, cloudQualityTier == SKY_CLOUD_TIER_REFERENCE ? 1u : 3u))
        {
            volumeSun = volume.x;
            float2 here;
            volumeUp = SkyCloudLightVolumeSample(world, here, 2u) ? here.y : volume.y;
        }
        else
        {
            weight = 0.0f;
        }

        volumetricDepths = SkyCloudVolumetricDepths(layer, position, radius, beyond, weight < 1.0f, moonEnabled != 0u);
        marchSun = volumetricDepths.y;
        marchUp = volumetricDepths.z;
        sunDepth = volumetricDepths.x + lerp(marchSun, volumeSun, weight);
        upDepth = lerp(marchUp, volumeUp, weight);
    }

    float3 light = SkyCloudLight(atmosphere, layer, position, radius, view, directionToSun, sunIrradiance, sunDepth, density,
        heightFraction);

    if(moonEnabled != 0u)
    {
        const float moonDepth = sheet ? verticalOpticalDepth * SkyCloudSheetSlant(dot(up, directionToMoon)) :
            volumetricDepths.w;
        light += SkyCloudLight(atmosphere, layer, position, radius, view, directionToMoon, moonIrradiance, moonDepth, density,
            heightFraction);
    }

    if(cloudAmbientIndex != 0xFFFFFFFFu)
    {
        Texture2D<float4> ambient = ResourceDescriptorHeap[cloudAmbientIndex];
        const float3 above = ambient.Load(int3(0, 0, 0)).rgb;
        const float3 below = ambient.Load(int3(1, 0, 0)).rgb;
        // Item 5 (storm and deck undersides about as bright as sunlit cloud): the light through the cloud above arrives diffused, at
        // most 45%, and no more than a thick slab's diffuse transmission, 1 / (1 + 0.75 (1 - g) tau) with g = 0.85 (two-stream):
        // unchanged up to tau 10 (fair cumulus), 23% at 30, 4% under a 200-deep storm (a floor of 45% lit storm bases like the tops).
        const float skyVisible = lerp(min(0.45f, 1.0f / (1.0f + 0.1125f * upDepth)), 1.0f, exp(-upDepth));
        float groundLit = 1.0f;
        float2 ground;

        // The cloud shadow on the ground under the point (the volume's bottom along the sun).
        if(SkyCloudLightVolumeSample(float3(world.x, lightVolumeBottom - 1.0e-3f, world.z), ground, 1u))
        {
            // The ground in the cloud's shadow is lit by the light through it: at most 35%, no more than its diffuse transmission.
            groundLit = lerp(min(0.35f, 1.0f / (1.0f + 0.1125f * ground.x)), 1.0f, exp(-ground.x));
        }

        if(edge < 0.0f)
        {
            const float occlusion = SkyCloudTypeOcclusion(layer, heightFraction) * sqrt(saturate(1.0f - density));
            light += 0.5f * (above * skyVisible * lerp(0.55f, 1.0f, heightFraction) + below * groundLit * lerp(1.0f, 0.6f, heightFraction)) *
                occlusion * layer.ambientStrength;
        }
        else
        {
            // Reference look C (2026-12-13): the type's occlusion (the cloud above a point) dims only the light from above; the light
            // from below reaches the base unblocked (sky-lit bases), dimmed only toward the top (the cloud below a point). Both are
            // occluded by how deep the point lies inside the cloud (its eroded shape), not by its density: a cumulus reaches full
            // density a few metres inside its surface, which put every visible point of it in full ambient occlusion (only the sun
            // lit it: brown, rock-dark undersides).
            const float inside = sqrt(saturate(1.0f - edge));
            // Volume look AO: the cloud within 80 m above the point (full detail) hides part of the sky: crevices and the undersides
            // of billows get less of the blue sky than the tops (the sky light through it still arrives diffused: at most to 30%).
            const float nearSky = SkyCloudVolumeLook(SKY_CLOUD_VOLUME_AO) ? lerp(0.3f, 1.0f, exp(-0.3f * g_skyCloudNearUpDepth)) : 1.0f;
            light += 0.5f * (above * skyVisible * nearSky * SkyCloudTypeOcclusion(layer, heightFraction) + below * groundLit *
                lerp(1.0f, 0.6f, heightFraction)) * inside * layer.ambientStrength;
        }
    }

    return light;
}

// ---- The march ----------------------------------------------------------------------------------------------------------------

struct SkyCloudSpan
{
    float start;
    float end;
    uint layer;
    // Overlapping layers (Josh 22:43Z): the layers marched together in this span, one bit each (the span's own layer always set).
    uint members;
};

struct SkyCloudResult
{
    float3 scattered;
    float transmittance;
    // The mean distance of the light received (km), or the first span's start; maxDistance without clouds.
    float depth;
};

// The spans of a ray from the camera (planet-centred origin at originAltitude above the ground) through every layer, nearest first:
// a volumetric shell clipped to [0, maxDistance] (two spans when the ray passes through its inner ball), a Layer's crossings as
// zero-length spans.
uint SkyCloudSpans(float3 origin, float originAltitude, float3 direction, float maxDistance, out SkyCloudSpan spans[SKY_CLOUD_MAXIMUM_SPANS])
{
    uint count = 0u;

    for(uint index = 0u; index < min(cloudLayerCount, SKY_CLOUD_MAXIMUM_LAYERS); ++index)
    {
        const SkyCloudLayer layer = cloudLayers[index];
        float innerNear;
        float innerFar;
        const bool inner = SkyCloudSphere(origin, direction, SkyCloudOriginTerm(originAltitude, layer.bottomRadius), innerNear,
            innerFar);

        if(layer.kind == SKY_CLOUD_KIND_LAYER)
        {
            if(inner)
            {
                if(innerNear > 0.0f && innerNear < maxDistance && count < SKY_CLOUD_MAXIMUM_SPANS)
                {
                    spans[count].start = innerNear;
                    spans[count].end = innerNear;
                    spans[count].layer = index;
                    spans[count].members = 1u << index;
                    ++count;
                }

                if(innerFar > 0.0f && innerFar < maxDistance && count < SKY_CLOUD_MAXIMUM_SPANS)
                {
                    spans[count].start = innerFar;
                    spans[count].end = innerFar;
                    spans[count].layer = index;
                    spans[count].members = 1u << index;
                    ++count;
                }
            }

            continue;
        }

        float outerNear;
        float outerFar;

        if(!SkyCloudSphere(origin, direction, SkyCloudOriginTerm(originAltitude, layer.topRadius), outerNear, outerFar) ||
            outerFar <= 0.0f)
        {
            continue;
        }

        const float start = max(outerNear, 0.0f);
        const float end = min(outerFar, maxDistance);

        if(inner && innerFar > 0.0f && innerNear < end)
        {
            const float firstEnd = min(innerNear, end);
            const float secondStart = max(innerFar, start);

            if(firstEnd > start && count < SKY_CLOUD_MAXIMUM_SPANS)
            {
                spans[count].start = start;
                spans[count].end = firstEnd;
                spans[count].layer = index;
                spans[count].members = 1u << index;
                ++count;
            }

            if(end > secondStart && count < SKY_CLOUD_MAXIMUM_SPANS)
            {
                spans[count].start = secondStart;
                spans[count].end = end;
                spans[count].layer = index;
                spans[count].members = 1u << index;
                ++count;
            }
        }
        else if(end > start && count < SKY_CLOUD_MAXIMUM_SPANS)
        {
            spans[count].start = start;
            spans[count].end = end;
            spans[count].layer = index;
            spans[count].members = 1u << index;
            ++count;
        }
    }

    // Nearest first.
    for(uint i = 1u; i < count; ++i)
    {
        const SkyCloudSpan key = spans[i];
        int j = int(i) - 1;

        while(j >= 0 && spans[j].start > key.start)
        {
            spans[j + 1] = spans[j];
            --j;
        }

        spans[j + 1] = key;
    }

    // Overlapping layers (Josh 22:43Z, cloudExperimentFlags bit 4, ENGINE_CLOUDS_OVERLAP): volumetric spans that overlap along the
    // ray merge into one, marched once with the members' densities summed, so the clouds composite in distance order (each layer's
    // span marched whole put a later layer's near cloud behind an earlier layer's far cloud) and a storm's towers grow out of the
    // deck it shares heights with. 2D sheets keep their own spans.
    if(!g_skyCloudLean && (cloudExperimentFlags & 16u) != 0u && count > 1u)
    {
        uint merged = 0u;

        for(uint i = 0u; i < count; ++i)
        {
            const SkyCloudSpan next = spans[i];
            const bool volume = cloudLayers[next.layer].kind != SKY_CLOUD_KIND_LAYER;

            if(merged > 0u && volume && cloudLayers[spans[merged - 1u].layer].kind != SKY_CLOUD_KIND_LAYER &&
                next.start < spans[merged - 1u].end)
            {
                spans[merged - 1u].end = max(spans[merged - 1u].end, next.end);
                spans[merged - 1u].members |= next.members;
                continue;
            }

            spans[merged] = next;
            ++merged;
        }

        count = merged;
    }

    return count;
}

// pixelAngle: the angle one pixel of the pass spans (radians), which picks the noise mips by distance.
// A volumetric layer with its kind as a constant (see SKY_CLOUD_KIND_VOLUME).
SkyCloudLayer SkyCloudVolumeLayer(uint index)
{
    SkyCloudLayer layer = cloudLayers[index];
    layer.kind = SKY_CLOUD_KIND_VOLUME;
    return layer;
}

// ---- Rain shafts (item 4, 2026-12-18; ENGINE_CLOUDS_RAIN=0, experiment bit 26, off) ------------------------------------------------
// Rain below the raining layers' bases, from the ground up: the weather field's precipitation (any simulated slot: Cb, Ns, showers),
// the hand-built storm cells' mature cores (tops above 60% of the layer: ~30 mm/h, a disc ~0.6 radii across, slanted downwind as it
// falls), and a hand-built nimbostratus' steady rain (~2.5 mm/h). Curtains: the rate modulated by vertically stretched noise. Extinction
// from the rate, 0.25 R^0.63 per km (visible-band rain, ~1.1/km at 10 mm/h), albedo 1; lit by the sun through the cloud above (the
// light volume) with a forward-peaked phase, and by the cloud ambient under the same sky occlusion as the cloud bases. A fixed number
// of steps by tier (6/10/16/24) over the ray's part below the highest rain top (30 km at most: 60 km of widespread rain hid the
// whole horizon behind a dark wall), denser near the camera.

// The highest altitude (km) rain can reach: the bases of the layers that can rain, 0 when none can.
float SkyCloudRainTop()
{
    float top = 0.0f;

    for(uint index = 0u; index < min(cloudLayerCount, SKY_CLOUD_MAXIMUM_LAYERS); ++index)
    {
        const SkyCloudLayer layer = cloudLayers[index];

        if(layer.kind == SKY_CLOUD_KIND_LAYER || layer.coverage <= 0.0f)
        {
            continue;
        }

        const uint type = uint(layer.typeRow * 16.0f);
        const float baseKm = layer.bottomRadius - bottomRadius;

        if(SkyCloudUsesField(layer))
        {
            // A column's base lies anywhere in the shell: the rain reaches up to it.
            top = max(top, min(layer.topRadius - bottomRadius, 4.0f));
        }
        else if((type == SKY_CLOUD_TYPE_CUMULONIMBUS && (cloudExperimentFlags & 1u) != 0u) || type == SKY_CLOUD_TYPE_NIMBOSTRATUS)
        {
            top = max(top, baseKm);
        }
    }

    return min(top, 4.0f);
}

// The rain rate (mm/h) at a world point (km: x, altitude, z).
float SkyCloudRainRate(float3 worldKm, float footprintKm)
{
    float rate = 0.0f;

    for(uint index = 0u; index < min(cloudLayerCount, SKY_CLOUD_MAXIMUM_LAYERS); ++index)
    {
        SkyCloudLayer layer = cloudLayers[index];

        if(layer.kind == SKY_CLOUD_KIND_LAYER || layer.coverage <= 0.0f)
        {
            continue;
        }

        layer.kind = SKY_CLOUD_KIND_VOLUME;
        const uint type = uint(layer.typeRow * 16.0f);
        const float baseKm = layer.bottomRadius - bottomRadius;

        if(SkyCloudUsesField(layer))
        {
            const SkyCloudColumn column = SkyCloudFieldColumn(layer, worldKm.xz);

            if(column.cover > 0.0f && column.depth > 0.0f && worldKm.y < column.base)
            {
                rate = max(rate, column.precipitation * smoothstep(0.0f, 0.15f, column.base - worldKm.y));
            }
        }
        else if(type == SKY_CLOUD_TYPE_CUMULONIMBUS && (cloudExperimentFlags & 1u) != 0u && worldKm.y < baseKm)
        {
            const float layerDepthKm = layer.topRadius - layer.bottomRadius;
            const float presence = 0.55f * saturate((layer.coverage - 0.2f) / 0.6f);
            // Where the rain at this point left the base: upwind by a third of the fall.
            const float2 drifted = worldKm.xz + layer.windOffset - layer.windDirection * ((baseKm - worldKm.y) * 0.35f);
            const int2 home = int2(floor(drifted / SKY_CLOUD_STORM_GRID_KM));

            [loop]
            for(int cell = 0; cell < 9; ++cell)
            {
                float2 centre;
                float radius;
                float top;

                if(SkyCloudStormCell(home + int2(cell % 3 - 1, cell / 3 - 1), presence, layerDepthKm, centre, radius, top) && top > 0.6f)
                {
                    const float core = 1.0f - smoothstep(0.3f * radius, 0.8f * radius, length(drifted - centre));
                    rate = max(rate, 30.0f * core * smoothstep(0.6f, 0.9f, top) * smoothstep(0.0f, 0.15f, baseKm - worldKm.y));
                }
            }
        }
        else if(type == SKY_CLOUD_TYPE_NIMBOSTRATUS && worldKm.y < baseKm)
        {
            rate = max(rate, 2.5f * saturate((layer.coverage - 0.3f) / 0.5f) * smoothstep(0.0f, 0.15f, baseKm - worldKm.y));
        }
    }

    if(rate > 0.05f)
    {
        // Curtains: streaks ~1.5 km across, 8 km tall.
        Texture3D<float4> shapeNoise = ResourceDescriptorHeap[shapeNoiseIndex];
        const float curtain = shapeNoise.SampleLevel(cloudNoiseSampler, float3(worldKm.x / 1.5f, worldKm.y / 8.0f + 0.37f, worldKm.z / 1.5f),
            SkyCloudMip(footprintKm, 128.0f / 1.5f)).g;
        rate *= lerp(0.3f, 1.4f, curtain);
    }

    return min(rate, 50.0f);
}

// The rain along a ray: its in-scattered light (premultiplied), transmittance and light-weighted distance sum/weight.
void SkyCloudRainMarch(float3 origin, float originAltitude, float3 direction, float maxDistance, float pixelAngle, float jitter,
    out float3 scattered, out float transmittance, out float depthSum, out float depthWeight)
{
    scattered = float3(0.0f, 0.0f, 0.0f);
    transmittance = 1.0f;
    depthSum = 0.0f;
    depthWeight = 0.0f;

    if((cloudExperimentFlags & 67108864u) != 0u)
    {
        return;
    }

    const float topKm = SkyCloudRainTop();
    float near;
    float far;

    if(topKm <= 0.0f || !SkyCloudSphere(origin, direction, SkyCloudOriginTerm(originAltitude, bottomRadius + topKm), near, far) ||
        far <= 0.0f)
    {
        return;
    }

    near = max(near, 0.0f);
    far = min(min(far, maxDistance), near + 30.0f);

    if(far <= near)
    {
        return;
    }

    const uint steps = cloudQualityTier == 0u ? 6u : (cloudQualityTier == 1u ? 10u : (cloudQualityTier == 2u ? 16u : 24u));
    const float segmentLength = far - near;
    float3 above = float3(0.0f, 0.0f, 0.0f);
    float3 below = float3(0.0f, 0.0f, 0.0f);

    if(cloudAmbientIndex != 0xFFFFFFFFu)
    {
        Texture2D<float4> ambient = ResourceDescriptorHeap[cloudAmbientIndex];
        above = ambient.Load(int3(0, 0, 0)).rgb;
        below = ambient.Load(int3(1, 0, 0)).rgb;
    }

    const float cosine = dot(direction, directionToSun);
    // Drops scatter forward (diffraction) with a broad remainder.
    const float phase = 0.6f * SkyCloudHenyeyGreenstein(0.75f, cosine) + 0.4f / (4.0f * PI);

    [loop]
    for(uint step = 0u; step < steps && transmittance > 0.004f; ++step)
    {
        const float a = float(step) / float(steps);
        const float b = float(step + 1u) / float(steps);
        const float u = (float(step) + jitter) / float(steps);
        const float t = near + segmentLength * u * u;
        const float stepLength = segmentLength * (b * b - a * a);
        const float3 position = origin + direction * t;
        const float3 world = SkyCloudWorld(position, length(position));
        const float rate = SkyCloudRainRate(world, t * pixelAngle);

        if(rate <= 0.05f)
        {
            continue;
        }

        const float sigma = 0.25f * pow(rate, 0.63f);
        // Rain lies under its cloud: without the light volume (beyond it), a thick cloud's light.
        // The sky light under the cloud at the clouds' cap (45%) without their deep-slab falloff: the rain hangs under the base and
        // sees the base's own glow (with the falloff, rain under a nimbostratus came out much darker than the base above it).
        float sunThrough = 0.05f;
        float skyVisible = 0.45f;
        float2 depth;

        if(SkyCloudLightVolumeSample(world, depth, 3u))
        {
            sunThrough = exp(-depth.x);
            skyVisible = lerp(0.45f, 1.0f, exp(-depth.y));
        }

        const float3 light = sunIrradiance * sunThrough * phase + 0.5f * (above + below) * skyVisible;
        const float stepTransmittance = exp(-sigma * stepLength);
        const float absorbed = 1.0f - stepTransmittance;
        scattered += transmittance * light * absorbed;
        depthSum += t * transmittance * absorbed;
        depthWeight += transmittance * absorbed;
        transmittance *= stepTransmittance;
    }
}

SkyCloudResult SkyMarchClouds(SkyAtmosphereParameters atmosphere, float originAltitude, float3 direction, float jitter, uint maxSteps,
    float pixelAngle, float distanceLimit)
{
    SkyCloudResult result;
    result.scattered = float3(0.0f, 0.0f, 0.0f);
    result.transmittance = 1.0f;
    const float3 origin = float3(0.0f, atmosphere.bottomRadius + originAltitude, 0.0f);
    // The planet's ground ends every ray that meets it.
    float groundNear;
    float groundFar;
    float maxDistance = 1.0e5f;

    if(SkyCloudSphere(origin, direction, SkyCloudOriginTerm(originAltitude, atmosphere.bottomRadius), groundNear, groundFar) &&
        groundNear > 0.0f)
    {
        maxDistance = groundNear;
    }

    // K3: nothing past the scene geometry behind the pixel can show.
    maxDistance = min(maxDistance, distanceLimit);
    result.depth = maxDistance;
    SkyCloudSpan spans[SKY_CLOUD_MAXIMUM_SPANS];
    const uint count = SkyCloudSpans(origin, originAltitude, direction, maxDistance, spans);
    float depthSum = 0.0f;
    float depthWeight = 0.0f;
    uint stepsLeft = maxSteps;
    // K1: fine steps for the whole ray (the distant cloud field of a grazing ray would spend the budget on them); past this the march
    // samples the detail at coarse steps.
    uint fineLeft = maxSteps / 3u;
    // Sun behind clouds (2026-11-25): a ray stops lighting the clouds at T = 0.004 (what is left of their light is invisible), and
    // records T = 0 there. A ray toward the sun's or the moon's disk carries on with the density alone until T = 1e-6, so the disk
    // behind a cloud is dimmed by the cloud's whole optical depth: a display-clamped disk (60,000) outshines a sunlit cloud (about 1)
    // down to T near 1e-5, so stopping at 0.004 would hide it behind clouds that real light still crosses.
    const bool towardDisk = dot(direction, directionToSun) >= cloudDiskCosine ||
        (moonEnabled != 0u && dot(direction, directionToMoon) >= cloudDiskCosine);
    const float stopTransmittance = towardDisk ? 1.0e-6f : 0.004f;

    for(uint index = 0u; index < count && result.transmittance > stopTransmittance; ++index)
    {
        const SkyCloudSpan span = spans[index];
        SkyCloudLayer layer = cloudLayers[span.layer];

        // K1: only volumetric spans spend the step budget. Before, a long span through a low shell (a shallow ray) spent it all
        // and every 2D layer beyond was skipped: the straight cut across the Altocumulus and Cirrus in the K0 Ground view.
        if(layer.kind != SKY_CLOUD_KIND_LAYER && stepsLeft == 0u)
        {
            continue;
        }

        if(layer.kind == SKY_CLOUD_KIND_LAYER)
        {
            // Compile time (2026-12-18): the sheet's kind as a constant (the same value) lets DXC drop the volumetric paths from
            // this branch's density and light (CSCloudTrace and its siblings compiled the volumetric light twice).
            SkyCloudLayer sheetLayer = layer;
            sheetLayer.kind = SKY_CLOUD_KIND_LAYER;
            const float3 position = origin + direction * span.start;
            const float radius = length(position);
            const float cosView = abs(dot(direction, position / radius));
            // The footprint on the sheet: the pixel's angle over the slant (its long axis; the shape's cut softens with it).
            const float footprint = span.start * pixelAngle / max(cosView, 0.05f);
            // Horizon lines (Josh's list 3): toward the horizon the footprint is long along the view and a pixel wide across it. One
            // isotropic sample at the long axis blurred the sheet across as well: each row a smeared band, faint horizontal lines
            // where the sheets meet the horizon (CloudTest_Ground; gone with the sheets off). Up to 4 taps along the long axis at
            // its share of the footprint: an anisotropic filter, the detail across kept.
            const float aniso = footprint / max(span.start * pixelAngle, 1.0e-6f);
            const uint taps = (uint)clamp(ceil(aniso * 0.5f), 1.0f, 4.0f);
            const float3 along = normalize(direction - dot(direction, position / radius) * (position / radius) + 1.0e-6f);
            float density = 0.0f;

            for(uint tap = 0u; tap < taps; ++tap)
            {
                const float offset = taps > 1u ? ((float(tap) + 0.5f) / float(taps) - 0.5f) * footprint : 0.0f;
                const float3 tapPosition = normalize(position + along * offset) * radius;
                density += SkyCloudDensityLod(sheetLayer, SkyCloudWorld(tapPosition, radius), 0.5f, true, footprint / float(taps));
            }

            density /= float(taps);

            if(density <= 0.0f)
            {
                continue;
            }

            const float verticalDepth = SkyCloudSheetDepth(density, sheetLayer.density);
            const float opacity = 1.0f - exp(-verticalDepth * SkyCloudSheetSlant(cosView));

            if(result.transmittance <= 0.004f)
            {
                result.transmittance *= 1.0f - opacity;
                continue;
            }

            float sheetHeight = 0.5f;
            float sheetCover;
            SkyCloudLightColumn(sheetLayer, SkyCloudWorld(position, radius), sheetHeight, sheetCover);
            g_skyCloudPowderDensity = opacity;
            const float3 light = SkyCloudInScattering(atmosphere, sheetLayer, position, radius, direction, 0.5f, 0.5f * verticalDepth,
                saturate(density / max(sheetCover, 0.05f)), -1.0f);
            g_skyCloudPowderDensity = -1.0f;
            result.scattered += result.transmittance * opacity * light * sheetLayer.albedo;
            depthSum += span.start * result.transmittance * opacity;
            depthWeight += result.transmittance * opacity;
            result.transmittance *= 1.0f - opacity;
            continue;
        }

        // Compile time (2026-12-18): past the sheet branch every layer is volumetric (spans merge volumetric layers only); the kind as a
        // constant (the same value) lets DXC drop the sheet paths from the density and light inlined below.
        layer.kind = SKY_CLOUD_KIND_VOLUME;

        // Overlapping layers: a merged span steps at its thinnest member's scale; the field and storm jumps skip only a span of one
        // layer (a jump over a storm's gaps would skip the deck between its towers).
        const bool mergedSpan = !g_skyCloudLean && countbits(span.members) > 1u;
        float thickness = layer.topRadius - layer.bottomRadius;

        if(mergedSpan)
        {
            for(uint others = span.members; others != 0u; others &= others - 1u)
            {
                const SkyCloudLayer member = SkyCloudVolumeLayer(firstbitlow(others));
                thickness = min(thickness, member.topRadius - member.bottomRadius);
            }
        }

        const float spanLength = span.end - span.start;
        // Clouds pass 2: a span keeps back a quarter of the budget for each later span of another volumetric layer that overlaps it
        // (at most half of what is left). Overlapping field envelopes (a Weather Field's cumulus shell over its stratocumulus deck)
        // gave the first span the whole budget: the deck got spread steps, streaks and stair-step bands at Medium. A shell's own far
        // span (a downward ray leaving the layer again) and layers beyond this span reserve nothing (+0.3 ms where they did).
        // Medium parity (Josh 19:21Z, CloudTest_Storm; ENGINE_CLOUDS_SPAN_RESERVE=1, experiment bit 64): every later volumetric span
        // counts, not only overlapping ones. A camera inside the 10 km Stormy layer spent Medium's whole budget on the towers and the
        // Sc deck just below the layer (its span starts where this one ends) was reached only where steps were left: sparse patches.
        const bool reserveAll = (cloudExperimentFlags & 64u) != 0u;
        uint laterSpans = 0u;

        for(uint later = index + 1u; later < count; ++later)
        {
            laterSpans += spans[later].layer != span.layer && (spans[later].start < span.end || reserveAll) &&
                cloudLayers[spans[later].layer].kind != SKY_CLOUD_KIND_LAYER ? 1u : 0u;
        }

        uint spanSteps = stepsLeft - min(stepsLeft / 2u, laterSpans * (maxSteps / 4u));
        const bool fieldLayer = SkyCloudUsesField(layer) && !mergedSpan;
        // Cb cost pass 1: the storm cells' layer (the same test as SkyCloudDensityEdge's cbTowers).
        const bool stormLayer = !g_skyCloudLean && (cloudExperimentFlags & 1u) != 0u && layer.kind != SKY_CLOUD_KIND_LAYER &&
            uint(layer.typeRow * 16.0f) == SKY_CLOUD_TYPE_CUMULONIMBUS && !SkyCloudUsesField(layer) && !mergedSpan &&
            cloudQualityTier != SKY_CLOUD_TIER_REFERENCE;
        // K1 (brought forward from K3's adaptive step): empty space is crossed with coarse shape-only steps (the layer's thickness
        // over 24, at most 64 per span); on a hit the march steps back (a coarse step, at most 8 fine ones) and goes on with fine
        // full-detail steps of 3 m + 60 m per 16 km of distance (never coarser than the coarse step), back to coarse after as long
        // a stretch of empty fine samples. Coarse steps through dense cloud (83 m in a 2 km cumulus layer, an optical depth of 5 per step) left
        // the surface where one jittered sample happened to land: per-pixel speckle, contour bands with the jitter fixed.
        // K3: the quality tier scales the steps (cloudStepScale: Low 1.4, Medium and High 1, Ultra 0.75).
        // Horizon seam (Josh's list 3): a preset layer's coarse step from at most 80 km of its span. A camera inside a layer sends rays
        // just under the tangent to the layer's base on through the shell and out of its top (spans of ~600 km: 6 km coarse probes),
        // rays just steeper out of its base (~80 km: 0.8 km): at that angle every cloud was sliced in two, the far half probed 7x
        // coarser (StormSide, the towers cut at the deck's horizon; the faint lines at every tier's horizon).
        const float coarse = max(max(thickness / 24.0f, (fieldLayer ? spanLength : min(spanLength, 80.0f)) / 96.0f), 0.03f) *
            cloudStepScale;
        bool full = false;
        float emptyLength = 0.0f;
        float distance = span.start + jitter * coarse;
        // The light varies slower than the density: fine steps reuse it for up to a quarter of a coarse step (K2 replaces this with
        // near samples and the light volume).
        float3 light = float3(0.0f, 0.0f, 0.0f);
        float lightDistance = -1.0e9f;
        // The farthest distance a full-detail sample covered: a step back never returns before it (without this a shape-only hit
        // whose eroded detail is empty stepped back and forth until the budget ran out, leaving the cloud hollow).
        float marched = span.start;
        // Clouds pass 2: the last empty step's length when it was a jump toward a field column (0 otherwise).
        float jumped = 0.0f;
        // K1 Reference: the fine step's share near the surface: a quarter after an empty sample (the march is searching for the
        // surface) and wherever one step would be optically thick (at most 0.3), so the surface lands within a quarter step. A full
        // fine step through crisp cumulus (an optical depth of ~5 at 10 km) put the surface on the still per-pixel jitter
        // pattern: a cross-hatch over every lit face.
        float skin = 0.25f;

        // K3 Reference: fine steps wherever the shape has cloud, empty space at four fine steps (a cloud smaller than that is
        // shape-free at that scale), the light at every sample, no step budget beyond a safety cap.
        const bool reference = cloudQualityTier == SKY_CLOUD_TIER_REFERENCE;

        if(reference)
        {
            distance = span.start + jitter * 4.0f * (0.003f + 0.06f * span.start / 16.0f);
        }

        while(distance < span.end && spanSteps > 0u)
        {
            // K3 A/B (ENGINE_CLOUDS_STEP=sqrt, debug bit 3): 0.08 sqrt(d) km against 3 m + 60 m per 16 km.
            // Medium default (2026-12-18): the sqrt step at Medium unless ENGINE_CLOUDS_STEP=linear (experiment bit 22); =sqrt on every tier.
            const bool sqrtFine = (cloudDebugFlags & 8u) != 0u || (cloudQualityTier == 1u && (cloudExperimentFlags & 4194304u) == 0u);
            const float fineBase = sqrtFine ? max(0.08f * sqrt(distance), 0.003f) : 0.003f + 0.06f * distance / 16.0f;
            const float fine = reference ? fineBase : min(fineBase * cloudStepScale, coarse);
            const float empty = reference ? 4.0f * fine : coarse;
            // K3: never coarser than the rest of the span over the steps left (a step budget spent on the near cloud's fine steps
            // left the far side of a grazing ray unmarched: dark channels behind the puffs' edges at Medium).
            // Clouds pass 2: a field-driven layer spreads its steps over 1.6x the span at High, 3.3x at Low and Medium (their smaller
            // budgets left the bands; Medium HillsMorning 1.42 -> 1.48 ms), not at Ultra (the budget left may run out before the
            // span's end). Its grazing rays past the far field cumulus took the budget's even steps (High: ~0.5 km), every screen row at a
            // height of its own crossing the small cells at a different count of steps: horizontal bands at full trace, sparkles after
            // the reconstruction (HillsMorning +5 h). The layer's own cells are skipped by the column jumps, so this costs about
            // nothing there; on the preset layers (no field) it cost +0.4-1.1 ms at High.
            // Grain experiment (debug bit 7): Ultra spreads like High (its even steps on a grazing ray cut the far field cumulus into
            // horizontal stair-step bands, Josh 22:41Z HillsAfternoon).
            const float ultraSpread = (cloudDebugFlags & 128u) != 0u ? 0.625f : 1.0f;
            // Horizon seam (Josh's list 3): a preset layer's spread is taken over at most the next 80 km of the span. A camera inside
            // a deep layer sends rays just above the horizon out through the top (~300 km away) and those just below through the
            // bottom (~150 km): the spread jumped twofold at eye level, a streaked seam cutting every cloud there in two.
            const float spreadEnd = fieldLayer ? span.end : min(span.end, distance + 80.0f);
            const float spread = (spreadEnd - distance) / float(max(spanSteps, 1u)) * (fieldLayer ? (cloudQualityTier >= 3u ? (cloudQualityTier == 3u ? ultraSpread : 1.0f) : (cloudQualityTier == 2u ? 0.625f : 0.3f)) : 1.0f);
            // Clouds pass 2 (Josh 16:09Z, speckle on the WeatherTest scenes' small cumulus): inside a field layer's cloud, while fine
            // steps are left, the spread is held to an eighth of the column's cloud depth. Forming cumulus are a few hundred metres
            // thick and Medium's spread there was as long (HillsMorning +6 h): each trace sampled such a cloud once or not at all by
            // its jitter, which a full trace averages every frame but Medium's 1-in-16 traces printed as bright and dark specks.
            float cloudSpread = spread;

            if(fieldLayer && full && fineLeft > 0u && !reference && (cloudDebugFlags & 32768u) == 0u)
            {
                float columnDepth;
                const float3 at = origin + direction * distance;
                SkyCloudMarchColumnGap(layer, SkyCloudWorld(at, length(at)), columnDepth);
                cloudSpread = min(spread, max(columnDepth * SKY_CLOUD_FIELD_IN_CLOUD_SHARE, fine));
            }

            const float stepLength = max(full && (fineLeft > 0u || reference) ? fine * (reference ? skin : 1.0f) : empty, full ? cloudSpread : spread);
            fineLeft -= full && fineLeft > 0u ? 1u : 0u;
            // The sample at the step's jittered position, integrated over the step.
            const float3 position = origin + direction * distance;
            const float radius = length(position);
            float heightFraction = (radius - layer.bottomRadius) / (layer.topRadius - layer.bottomRadius);

            // A merged span: inside any member's shell (the first one found stands for the sample's height).
            if(mergedSpan && (heightFraction < 0.0f || heightFraction > 1.0f))
            {
                for(uint others = span.members; others != 0u; others &= others - 1u)
                {
                    const SkyCloudLayer member = SkyCloudVolumeLayer(firstbitlow(others));
                    const float memberHeight = (radius - member.bottomRadius) / (member.topRadius - member.bottomRadius);

                    if(memberHeight >= 0.0f && memberHeight <= 1.0f)
                    {
                        heightFraction = memberHeight;
                        break;
                    }
                }
            }
            // The noise mip: the pixel's footprint, or the step's when longer (detail finer than a step aliases along the ray).
            // Far-noise mip (2026-12-18, Medium default x4; ENGINE_CLOUDS_FAR_MIP=2 for x2, =1 off; experiment bits 20/21): at Medium the
            // noise is read 2x or 4x coarser than the pixel's footprint beyond 2-8 km; nearer clouds unchanged. 4 scenes: -0.5 / -0.7 ms.
            const float farMip = (cloudExperimentFlags & 2097152u) != 0u ? 4.0f : ((cloudExperimentFlags & 1048576u) != 0u ? 2.0f : 1.0f);
            const float farBias = cloudQualityTier == 1u ? lerp(1.0f, farMip, smoothstep(2.0f, 8.0f, distance)) : 1.0f;
            const float footprint = max(distance * pixelAngle * farBias, stepLength * 0.25f);
            --stepsLeft;
            --spanSteps;

            if(heightFraction < 0.0f || heightFraction > 1.0f)
            {
                distance += stepLength;
                continue;
            }

            const float3 world = SkyCloudWorld(position, radius);

            if(!full)
            {
                float emptyStep = stepLength;
                // Clouds pass 2: a field-driven layer's empty space is the column's, not the envelope's: outside the column's base
                // and top the march steps toward it (half the vertical gap, at most a kilometre past the envelope's coarse step; a hit
                // after such a jump steps back the whole jump, or the entry landed anywhere in it: diagonal blocks along the deck),
                // inside it at the column depth's coarse step.
                if(fieldLayer && !reference)
                {
                    float columnDepth;
                    const float gap = SkyCloudMarchColumnGap(layer, world, columnDepth);
                    const float columnCoarse = max(max(columnDepth / 24.0f, spanLength / ((cloudDebugFlags & 65536u) != 0u ? 96.0f : SKY_CLOUD_FIELD_PROBE_DIVISOR)), 0.03f) * cloudStepScale;

                    if(gap > 0.0f)
                    {
                        const float upward = abs(dot(direction, position / radius));
                        const float vertical = max(upward, 0.02f);
                        // Clouds pass 2: the jump crosses at most a quarter of a local field cell sideways (0.5 km). The gap is the
                        // column's here only: an empty column (no cover: gap 1000 km) sent the march a kilometre on, over the
                        // neighbouring columns' small cumulus; which cells it landed in hung on the step size and budget, so Medium and
                        // High lost most of the small cumulus Ultra drew (HillsMorning +5 h).
                        const float sideways = 0.25f * fieldLocalCell / max(sqrt(saturate(1.0f - upward * upward)), 0.05f);
                        jumped = max(clamp(0.5f * gap / vertical, columnCoarse, max(min(coarse + 1.0f, sideways), columnCoarse)), spread);
                        distance += jumped;
                        continue;
                    }

                    emptyStep = max(min(columnCoarse, coarse), spread);
                }

                // Cb cost pass 1: a storm-cell layer's empty space between the cells is jumped (the horizontal gap to the nearest
                // cell's reach over the ray's horizontal share, at most 8 km) instead of probed at every coarse step.
                if(stormLayer)
                {
                    const float stormGap = SkyCloudStormGap(layer, world.xz);

                    if(stormGap > 0.0f)
                    {
                        const float upward = abs(dot(direction, position / radius));
                        const float across = max(sqrt(saturate(1.0f - upward * upward)), 0.05f);
                        // Less a jittered share of a coarse step: the coarse steps after the jump keep a per-pixel phase (a jump of
                        // the full gap set every pixel's phase by the gap, smooth across the screen: horizontal bands on the towers).
                        const float stormJump = max(min(stormGap / across, 8.0f) - jitter * coarse, emptyStep);
                        // The jump is charged the coarse steps it replaced: the steps it saved otherwise went to finer steps in the
                        // clouds behind it (more work, not less: Storm from above 14.3 -> 17.2 ms).
                        const uint charged = min(uint(stormJump / max(emptyStep, 1.0e-3f)), spanSteps);
                        spanSteps -= charged;
                        stepsLeft -= min(charged, stepsLeft);
                        distance += stormJump;
                        jumped = 0.0f;
                        continue;
                    }
                }

                const float stepBack = jumped > 0.0f ? jumped : min(empty, 8.0f * fine);
                jumped = 0.0f;

                // Clouds pass 2: the probe reads the shape at the pixel's mip, not the step's: an empty step stretched by the budget
                // (Medium looking up: ~100 m and more) blurred small cumulus below the cut in the probe, so they were never hit and
                // vanished at Medium and High while Ultra's shorter steps drew them (HillsMorning +5 h).
                bool hit = false;

                // L1: the lean kernel probes the span's own layer; the full kernel keeps only the member loop (a runtime branch between
                // the two in one kernel cost the full kernel 1-2 ms Ultra: code size).
                if(g_skyCloudLean)
                {
                    hit = SkyCloudDensityLod(layer, world, heightFraction, false, distance * pixelAngle) > 0.0f;
                }
                else
                {
                for(uint probe = span.members; probe != 0u && !hit; probe &= probe - 1u)
                    {
                        const SkyCloudLayer member = SkyCloudVolumeLayer(firstbitlow(probe));
                        const float memberHeight = (radius - member.bottomRadius) / (member.topRadius - member.bottomRadius);
                        hit = memberHeight >= 0.0f && memberHeight <= 1.0f &&
                            SkyCloudDensityLod(member, world, memberHeight, false, distance * pixelAngle) > 0.0f;
                    }
                }

                if(hit)
                {
                    full = true;
                    emptyLength = 0.0f;
                    skin = 0.25f;
                    // K3: a hit on the span's first step (a camera inside the layer, or cloud right at its entry) restarts at the
                    // span's start with a jittered fine step: stepping back at most 8 fine steps skipped up to a coarse step of the
                    // nearest cloud, by the jitter's amount (inside a layer, the fog's noise that a pan showed as rings).
                    const bool firstStep = distance - span.start <= empty * (jitter + 1.0e-3f) && marched <= span.start;
                    distance = firstStep ? span.start + jitter * fine : max(distance - stepBack, marched);
                    continue;
                }

                distance += emptyStep;
                continue;
            }

            // The members' densities summed (one member for a span of one layer: the same sample as before); the light from the
            // member with the most extinction here.
            float edge = 0.0f;
            float density = 0.0f;
            float extinction = 0.0f;
            float litExtinction = -1.0f;
            uint litIndex = span.layer;
            float litDensity = 0.0f;
            float litHeight = heightFraction;
            float litSmooth = 0.0f;

            if(g_skyCloudLean)
            {
                // L1: a span of one layer samples its own layer (the same call as the loop's one iteration).
                density = SkyCloudDensityEdge(layer, world, heightFraction, true, footprint, edge);
                extinction = density * layer.density;
                litDensity = density;
                litSmooth = g_skyCloudSampleSmooth;
            }
            else
            {
                for(uint sampled = span.members; sampled != 0u; sampled &= sampled - 1u)
                {
                    const uint memberIndex = firstbitlow(sampled);
                    const SkyCloudLayer member = SkyCloudVolumeLayer(memberIndex);
                    const float memberHeight = (radius - member.bottomRadius) / (member.topRadius - member.bottomRadius);
    
                    if(memberHeight < 0.0f || memberHeight > 1.0f)
                    {
                        continue;
                    }
    
                    float memberEdge;
                    const float memberDensity = SkyCloudDensityEdge(member, world, memberHeight, true, footprint, memberEdge);
                    const float memberExtinction = memberDensity * member.density;
                    density += memberDensity;
                    extinction += memberExtinction;
    
                    if(memberExtinction > litExtinction)
                    {
                        litExtinction = memberExtinction;
                        litIndex = memberIndex;
                        litDensity = memberDensity;
                        litHeight = memberHeight;
                        edge = memberEdge;
                        litSmooth = g_skyCloudSampleSmooth;
                    }
                }
            }

            SkyCloudLayer litLayer = layer;

            if(!g_skyCloudLean)
            {
                litLayer = SkyCloudVolumeLayer(litIndex);
            }
            distance += stepLength;
            marched = distance;

            if(density <= 1.0e-4f)
            {
                skin = 0.25f;
                emptyLength += stepLength;

                if(emptyLength >= min(empty, 8.0f * fine))
                {
                    full = false;
                }

                continue;
            }

            emptyLength = 0.0f;
            skin = clamp(0.3f / max(extinction * fine, 1.0e-4f), 0.25f, 1.0f);
            const float stepTransmittance = exp(-extinction * stepLength);
            const float sampleDistance = distance - stepLength;

            if(result.transmittance > 0.004f)
            {
                // Volume look LIGHT: inside the cloud the light is re-evaluated every half fine step, so light falling off with depth
                // shows (a quarter coarse step, ~26 m in a 2.5 km layer, is several mean free paths: one light per visible surface).
                const float lightReuse = SkyCloudVolumeLook(SKY_CLOUD_VOLUME_LIGHT) ? min(0.25f * coarse, 0.5f * fine) : 0.25f * coarse;

                if(reference || abs(sampleDistance - lightDistance) > lightReuse)
                {
                    float lightHeight = litHeight;
                    float lightCover;
                    SkyCloudLightColumn(litLayer, world, lightHeight, lightCover);
                    g_skyCloudPointDensity = litDensity;
                    g_skyCloudPointSmooth = (cloudExperimentFlags & 536870912u) == 0u ? litSmooth : 0.0f;
                    light = SkyCloudInScattering(atmosphere, litLayer, position, radius, direction, lightHeight, 0.0f,
                        saturate(litDensity / max(lightCover, 0.05f)), saturate(edge));
                    g_skyCloudPointDensity = -1.0f;
                    g_skyCloudPointSmooth = 0.0f;
                    lightDistance = sampleDistance;
                }

                // Energy-conserving: the source over the step, attenuated within it (albedo = sigma_s / sigma_t).
                const float absorbed = 1.0f - stepTransmittance;
                result.scattered += result.transmittance * light * litLayer.albedo * absorbed;
                depthSum += sampleDistance * result.transmittance * absorbed;
                depthWeight += result.transmittance * absorbed;
            }

            result.transmittance *= stepTransmittance;

            if(result.transmittance <= stopTransmittance)
            {
                result.transmittance = 0.0f;
                break;
            }
        }
    }

    // Item 4: the rain shafts, in front of the clouds for a camera below the rain's top, behind them above it.
    {
        float3 rainScattered;
        float rainTransmittance;
        float rainDepthSum;
        float rainDepthWeight;
        SkyCloudRainMarch(origin, originAltitude, direction, maxDistance, pixelAngle, frac(jitter * 1.618f + 0.31f), rainScattered,
            rainTransmittance, rainDepthSum, rainDepthWeight);

        if(rainTransmittance < 1.0f)
        {
            if(originAltitude < SkyCloudRainTop())
            {
                result.scattered = rainScattered + rainTransmittance * result.scattered;
                depthSum = rainDepthSum + rainTransmittance * depthSum;
                depthWeight = rainDepthWeight + rainTransmittance * depthWeight;
            }
            else
            {
                result.scattered += result.transmittance * rainScattered;
                depthSum += result.transmittance * rainDepthSum;
                depthWeight += result.transmittance * rainDepthWeight;
            }

            result.transmittance *= rainTransmittance;
        }
    }

    if(depthWeight > 1.0e-5f)
    {
        result.depth = depthSum / depthWeight;
    }
    else if(count > 0u)
    {
        result.depth = spans[0].start;
    }

    return result;
}

float3 SkyCloudAirTransmittance(SkyAtmosphereParameters atmosphere, float originAltitude, float3 direction, float distance)
{
    Texture2D<float4> transmittanceLut = ResourceDescriptorHeap[transmittanceIndex];
    const SkyRay ray = MakeSkyRay(atmosphere, originAltitude, direction);
    const float rho2End = max(SkyRadiusSquaredAboveGround(ray, distance), 0.0f);
    const float radiusEnd = sqrt(rho2End + atmosphere.bottomRadius * atmosphere.bottomRadius);
    const float cosEnd = clamp((ray.radius * direction.y + distance) / max(radiusEnd, 1.0e-3f), -1.0f, 1.0f);
    const float2 size = TransmittanceLutSize();

    if(direction.y >= 0.0f)
    {
        const float3 fromCamera = SampleSkyTransmittance(atmosphere, transmittanceLut, lutSampler, size, ray.radius, ray.rho2,
            direction.y);
        const float3 fromEnd = SampleSkyTransmittance(atmosphere, transmittanceLut, lutSampler, size, radiusEnd, rho2End, cosEnd);
        return saturate(fromCamera / max(fromEnd, 1.0e-6f));
    }

    const float3 fromEnd = SampleSkyTransmittance(atmosphere, transmittanceLut, lutSampler, size, radiusEnd, rho2End, -cosEnd);
    const float3 fromCamera = SampleSkyTransmittance(atmosphere, transmittanceLut, lutSampler, size, ray.radius, ray.rho2,
        -direction.y);
    return saturate(fromEnd / max(fromCamera, 1.0e-6f));
}

static const uint SKY_CLOUD_AIR_STEPS = 32u;

// Sun behind clouds (2026-11-25): the light the air between the camera and a distance along a ray (km) scatters toward the camera,
// in render units: the aerial-perspective volume's integrand (the sun with multiple scattering, the moon once, times the sky
// luminance factor) to any distance, on quadratically spaced segments.
float3 SkyCloudAirInScattering(SkyAtmosphereParameters atmosphere, float originAltitude, float3 direction, float distance)
{
    const SkyRay ray = MakeSkyRay(atmosphere, originAltitude, direction);
    Texture2D<float4> multipleScatteringLut = ResourceDescriptorHeap[multipleScatteringIndex];
    const float cosView = dot(direction, directionToSun);
    const float rayleighPhase = SkyRayleighPhase(cosView);
    const float miePhase = SkyCornetteShanksPhase(atmosphere.miePhaseG, cosView);
    const bool moon = moonEnabled != 0u;
    const float cosMoonView = dot(direction, directionToMoon);
    const float moonRayleighPhase = SkyRayleighPhase(cosMoonView);
    const float moonMiePhase = SkyCornetteShanksPhase(atmosphere.miePhaseG, cosMoonView);
    float3 scattered = float3(0.0f, 0.0f, 0.0f);
    float3 moonScattered = float3(0.0f, 0.0f, 0.0f);
    float3 throughput = float3(1.0f, 1.0f, 1.0f);

    for(uint step = 0u; step < SKY_CLOUD_AIR_STEPS; ++step)
    {
        const float segmentStart = SkyQuadraticStep(0.0f, distance, step, SKY_CLOUD_AIR_STEPS);
        const float segmentEnd = SkyQuadraticStep(0.0f, distance, step + 1u, SKY_CLOUD_AIR_STEPS);
        const float segmentLength = segmentEnd - segmentStart;
        const float at = 0.5f * (segmentStart + segmentEnd);
        const float altitudeAt = max(SkyAltitudeAt(atmosphere, ray, at), 0.0f);
        const float radiusAt = atmosphere.bottomRadius + altitudeAt;
        const float rho2At = max(SkyRadiusSquaredAboveGround(ray, at), 0.0f);
        const float cosSunAt = CosSunZenithAt(ray, at, radiusAt, directionToSun);
        const SkyMediumSample medium = SampleSkyMedium(atmosphere, altitudeAt);
        const float3 segmentTransmittance = exp(-medium.extinction * segmentLength);
        const float3 sunTransmittance = SunTransmittanceAt(atmosphere, radiusAt, rho2At, cosSunAt);
        const float3 multipleScattering = SampleSkyMultipleScattering(atmosphere, multipleScatteringLut, lutSampler, altitudeAt,
            cosSunAt) * atmosphere.multipleScatteringFactor;
        const float3 source = (medium.rayleighScattering * rayleighPhase + medium.mieScattering * miePhase) * sunTransmittance +
            medium.scattering * multipleScattering;
        const float3 segment = SkySegmentIntegral(medium.extinction, segmentTransmittance, segmentLength);
        scattered += throughput * source * segment;

        if(moon)
        {
            const float cosMoonAt = CosSunZenithAt(ray, at, radiusAt, directionToMoon);
            const float3 moonTransmittance = SunTransmittanceAt(atmosphere, radiusAt, rho2At, cosMoonAt);
            moonScattered += throughput * (medium.rayleighScattering * moonRayleighPhase + medium.mieScattering * moonMiePhase) *
                moonTransmittance * segment;
        }

        throughput *= segmentTransmittance;
    }

    const float3 light = (scattered * sunIrradiance + moonScattered * moonIrradiance) * skyLuminanceFactor;
    return all(isfinite(light)) ? max(light, 0.0f) : float3(0.0f, 0.0f, 0.0f);
}

// A marched result as a cloud map texel, composited as background * a + rgb:
//   a   = T_cloud, the clouds' own transmittance of whatever lies behind them;
//   rgb = the clouds' light through the air in front of them, plus the air's in-scatter in front of them over the share the clouds
//         hide, (1 - T_cloud) L_air(0, depth).
// The background (the sky-view map, an HDRI, far geometry) already holds the air in front of the clouds, L_air(0, depth), and its
// light beyond them; the clouds hide only the part beyond: L = T_cloud L_bg + T_air L_cloud + (1 - T_cloud) L_air(0, depth), exact
// for a cloud at one depth. Sun behind clouds (2026-11-25): before, a = 1 - (1 - T_cloud) T_air stood in for the air in front by a
// share 1 - T_air of the background itself, so behind an opaque cloud the background kept 1 - T_air (about 5-12% for a cloud a few
// km away), and with it the sun's disk (display-clamped to 60,000 against a sunlit cloud near 1): the disk was drawn over the clouds.
float4 SkyCloudTexel(SkyAtmosphereParameters atmosphere, float originAltitude, float3 direction, SkyCloudResult clouds)
{
    if(clouds.transmittance >= 0.9999f)
    {
        return float4(0.0f, 0.0f, 0.0f, 1.0f);
    }

    const float3 air = SkyCloudAirTransmittance(atmosphere, originAltitude, direction, clouds.depth);
    const float3 airLight = SkyCloudAirInScattering(atmosphere, originAltitude, direction, clouds.depth);
    float3 light = clouds.scattered * air + (1.0f - clouds.transmittance) * airLight;
    light = all(isfinite(light)) ? max(light, 0.0f) : float3(0.0f, 0.0f, 0.0f);
    return float4(light, saturate(clouds.transmittance));
}

// ---- Passes -------------------------------------------------------------------------------------------------------------------

groupshared float3 g_cloudAmbient[64];
groupshared float3 g_cloudGroundThroughput[64];
groupshared float3 g_cloudGroundSky[64];

// The sky's light (sun, moon and airglow, without the sun disk) at a direction from an altitude (km).
float3 SkyCloudAmbientRadiance(SkyAtmosphereParameters atmosphere, float altitude, float3 direction, out float3 groundThroughput)
{
    float3 radiance = SkyRadianceFromAltitudeFor(atmosphere, altitude, direction, directionToSun, true, groundThroughput) * sunIrradiance;

    if(moonEnabled != 0u)
    {
        float3 moonGround;
        radiance += SkyRadianceFromAltitudeFor(atmosphere, altitude, direction, directionToMoon, false, moonGround) * moonIrradiance;
    }

    radiance += SkyNightEmission(atmosphere, direction, true);
    return all(isfinite(radiance)) ? max(radiance, 0.0f) : float3(0.0f, 0.0f, 0.0f);
}

// The clear sky's mean radiance over the upper (texel 0) and lower (texel 1) hemispheres, from 64 directions each (no clouds, no sky
// luminance factor).
// Reference look C (2026-12-13): seen from the lowest volumetric layer's base, not from the camera (from a camera on the ground the
// lower hemisphere was the ground alone, lit by a low orange sun: brown cloud bases; from the base it is the air below the cloud as
// well, blue), and the ground in it is lit by the sky too (the sky model lights it by the sun alone): its irradiance is pi times the
// upper hemisphere's mean radiance at the ground.
[numthreads(64, 1, 1)]
void CSCloudAmbient(uint threadIndex : SV_GroupIndex, uint3 group : SV_GroupID)
{
    const SkyAtmosphereParameters atmosphere = LoadSkyAtmosphere();
    const bool lower = group.x == 1u;
    float base = 1.0e9f;

    for(uint index = 0u; index < min(cloudLayerCount, SKY_CLOUD_MAXIMUM_LAYERS); ++index)
    {
        if(cloudLayers[index].kind != SKY_CLOUD_KIND_LAYER)
        {
            base = min(base, cloudLayers[index].bottomRadius - bottomRadius);
        }
    }

    const float altitude = base < 1.0e8f ? base : cameraAltitude;

    // Fibonacci directions over the hemisphere, uniform in solid angle.
    const float y = (float(threadIndex) + 0.5f) / 64.0f;
    const float radius = sqrt(saturate(1.0f - y * y));
    const float angle = float(threadIndex) * 2.39996323f;
    const float3 direction = float3(cos(angle) * radius, lower ? -y : y, sin(angle) * radius);
    float3 groundThroughput;
    g_cloudAmbient[threadIndex] = SkyCloudAmbientRadiance(atmosphere, altitude, direction, groundThroughput);
    g_cloudGroundThroughput[threadIndex] = groundThroughput;
    // The upper hemisphere seen from the ground (the ground's sky light).
    float3 unused;
    g_cloudGroundSky[threadIndex] = lower ?
        SkyCloudAmbientRadiance(atmosphere, 0.0f, float3(direction.x, y, direction.z), unused) : float3(0.0f, 0.0f, 0.0f);
    GroupMemoryBarrierWithGroupSync();

    if(threadIndex == 0u)
    {
        float3 sum = float3(0.0f, 0.0f, 0.0f);
        float3 groundSky = float3(0.0f, 0.0f, 0.0f);

        for(uint index = 0u; index < 64u; ++index)
        {
            groundSky += g_cloudGroundSky[index];
        }

        // Lambertian ground under a sky of mean radiance L: irradiance pi L, radiance albedo L.
        groundSky = groundSky / 64.0f * atmosphere.groundAlbedo;

        for(uint index = 0u; index < 64u; ++index)
        {
            sum += g_cloudAmbient[index] + g_cloudGroundThroughput[index] * groundSky;
        }

        RWTexture2D<float4> output = ResourceDescriptorHeap[cloudAmbientIndex];
        output[uint2(group.x, 0u)] = float4(sum / 64.0f, 1.0f);
    }
}

// Rebuild stage 0: the set's cloud map (equirect directions, the bake's camera and wind).
[numthreads(8, 8, 1)]
void CSCloudEnvironment(uint3 dispatchThread : SV_DispatchThreadID)
{
    // K2: this dispatch writes a band of rows from environmentRowStart.
    const uint2 texel = uint2(dispatchThread.x, dispatchThread.y + environmentRowStart);

    if(texel.x >= cloudEnvironmentOutputWidth || texel.y >= cloudEnvironmentOutputHeight)
    {
        return;
    }

    const float2 uv = (float2(texel) + 0.5f) / float2(float(cloudEnvironmentOutputWidth), float(cloudEnvironmentOutputHeight));
    const float3 direction = normalize(EquirectangularUVToDirection(uv));
    const SkyAtmosphereParameters atmosphere = LoadSkyAtmosphere();
    const SkyCloudResult clouds = SkyMarchClouds(atmosphere, cameraAltitude, direction, 0.5f, 128u, 1.0e5f,
        PI / float(cloudEnvironmentOutputHeight));
    RWTexture2D<float4> output = ResourceDescriptorHeap[cloudEnvironmentOutputIndex];
    output[texel] = SkyCloudTexel(atmosphere, cameraAltitude, direction, clouds);
}

// The sun's transmittance through every shadow-casting layer along the sun's line through each point of a horizontal plane at the
// reference height. 1 where the sun is lower than about 1 degree.
// Sun behind clouds (2026-11-25): the same density as the camera's view (detail erosion included; 24 steps per volumetric layer, and
// a 2D layer's slant capped as the view caps it), so the ground is shadowed where the camera sees the disk hidden, and lit where it
// sees the disk through a cloud's eroded edge. Shape only (as before) left the Cloudy preset's ground at a mean transmittance of
// 0.25 under a view of 0.39 (30 degree sun, CPU replica): its median optical depth along the sun was 13.8 against the view's 7.0.
static const uint SKY_CLOUD_SHADOW_STEPS = 24u;

[numthreads(8, 8, 1)]
void CSCloudShadow(uint3 dispatchThread : SV_DispatchThreadID)
{
    if(dispatchThread.x >= cloudShadowSize || dispatchThread.y >= cloudShadowSize)
    {
        return;
    }

    RWTexture2D<float> output = ResourceDescriptorHeap[cloudShadowOutputIndex];

    if(directionToSun.y <= 0.02f)
    {
        output[dispatchThread.xy] = 1.0f;
        return;
    }

    const float2 uv = (float2(dispatchThread.xy) + 0.5f) / float(cloudShadowSize);
    // The plane point in world metres, then in the clouds' world (km: x, altitude, z).
    const float2 worldXz = cloudShadowOrigin + (uv - 0.5f) * cloudShadowExtent;
    const float3 planePoint = float3(worldXz.x / 1000.0f, (cloudShadowReferenceY - cloudSeaLevel) / 1000.0f, worldXz.y / 1000.0f);
    float opticalDepth = 0.0f;
    // Clouds pass 2: the far plane's texels are 1.25 km: its march reads the shape at that footprint (the mean cover, not one point's
    // noise). The near plane's (78 m) keeps the finest mip as before.
    const float texelKm = cloudShadowExtent / float(cloudShadowSize) / 1000.0f;
    const float footprint = texelKm > 0.5f ? texelKm : 0.0f;
    // K2: the light volume holds every layer's depth toward the sun (the C++ side offers it only when every layer casts shadows);
    // outside it (a low sun), the march below, shape only (K3: with the detail it cost 0.2-1.4 ms at SunsetDeck's sun).
    // The plane's reference height may be inside a layer: the sun's line through the plane point is read where it enters the volume's
    // bottom, so the whole column counts.
    float2 volume;
    float3 entry = planePoint + directionToSun * ((lightVolumeBottom - planePoint.y) / directionToSun.y);
    entry.y = lightVolumeBottom + 1.0e-4f;

    if((cloudDebugFlags & 4u) == 0u && SkyCloudLightVolumeSample(entry, volume, 1u))
    {
        output[dispatchThread.xy] = exp(-volume.x);
        return;
    }

    for(uint index = 0u; index < min(cloudLayerCount, SKY_CLOUD_MAXIMUM_LAYERS); ++index)
    {
        const SkyCloudLayer layer = cloudLayers[index];

        if(layer.castShadows == 0u)
        {
            continue;
        }

        const float bottom = layer.bottomRadius - bottomRadius;
        const float top = layer.topRadius - bottomRadius;

        if(layer.kind == SKY_CLOUD_KIND_LAYER)
        {
            const float3 at = planePoint + directionToSun * ((bottom - planePoint.y) / directionToSun.y);
            opticalDepth += SkyCloudSheetDepth(SkyCloudDensityLod(layer, at, 0.5f, true, footprint), layer.density) *
                SkyCloudSheetSlant(directionToSun.y);
            continue;
        }

        const float start = (bottom - planePoint.y) / directionToSun.y;
        const float end = (top - planePoint.y) / directionToSun.y;
        const float stepLength = (end - start) / float(SKY_CLOUD_SHADOW_STEPS);

        for(uint step = 0u; step < SKY_CLOUD_SHADOW_STEPS; ++step)
        {
            const float3 at = planePoint + directionToSun * (start + (float(step) + 0.5f) * stepLength);
            const float heightFraction = saturate((at.y - bottom) / max(top - bottom, 1.0e-3f));
            opticalDepth += SkyCloudDensityLod(layer, at, heightFraction, false, footprint) * layer.density * stepLength;
        }
    }

    output[dispatchThread.xy] = exp(-opticalDepth);
}

// The 4x4 Bayer order: the traced pixel of every block in frame n is index n % 16; with 2x2 blocks (High, Ultra) n % 4.
static const uint SKY_CLOUD_BAYER[16] = {0u, 10u, 2u, 8u, 5u, 15u, 7u, 13u, 1u, 11u, 3u, 9u, 4u, 14u, 6u, 12u};
static const uint SKY_CLOUD_BAYER2[4] = {0u, 3u, 1u, 2u};

uint2 SkyCloudTracedPixel(uint2 block, uint frame)
{
    if(cloudBlockSize == 1u)
    {
        return block;
    }

    if(cloudBlockSize == 2u)
    {
        const uint index = SKY_CLOUD_BAYER2[frame % 4u];
        return block * 2u + uint2(index & 1u, index >> 1u);
    }

    // Blur test 3 (Josh 22:37Z, diagnostic ENGINE_DIAG_CLOUDS_BLOCK8=1 with ENGINE_DIAG_CLOUDS_RES=1): 8x8 blocks on a full-resolution
    // image, Medium's ray count. The 4x4 Bayer order walks the block's 2x2 cells, the 2x2 order the pixels within each.
    if(cloudBlockSize == 8u)
    {
        const uint cell = SKY_CLOUD_BAYER[frame % 16u];
        const uint within = SKY_CLOUD_BAYER2[(frame / 16u) % 4u];
        return block * 8u + uint2(cell & 3u, cell >> 2u) * 2u + uint2(within & 1u, within >> 1u);
    }

    const uint index = SKY_CLOUD_BAYER[frame % 16u];
    return block * 4u + uint2(index & 3u, index >> 2u);
}

// The view direction through a cloud pixel: two points on its ray through the camera-relative inverse, the nearer subtracted from
// the farther (depths 0.25 and 0.75: inside the frustum for standard and reversed depth alike). K3: the relative matrix keeps a
// fraction of a millimetre of the camera's translation (the float cancellation of the view's -R c against c; 0.5 mm at 3 km of
// altitude), and one point 0.2 m from the camera tilted every direction by a milliradian: the trace and the history's forward
// projection disagreed by 0.6 cloud pixels, so a still camera's history slid down the screen every frame (the K0-K2 SunsetDeck
// "rain"). The offset is the same at both points and cancels.
float3 SkyCloudViewDirection(float2 pixel, float2 size)
{
    const float2 uv = pixel / size;
    const float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
    const float4 first = mul(cloudInverseViewProjection, float4(ndc, 0.25f, 1.0f));
    const float4 second = mul(cloudInverseViewProjection, float4(ndc, 0.75f, 1.0f));
    const float3 a = first.xyz / first.w;
    const float3 b = second.xyz / second.w;
    return normalize(dot(b, b) > dot(a, a) ? b - a : a - b);
}

// K3: the farthest scene geometry behind a block (km; 1e5 where the sky shows): the corners and centre of its pixels at the scene
// depth's resolution. The march stops there, so a block of near geometry (an interior, a street) costs almost nothing.
float SkyCloudBlockDistanceLimit(uint2 block)
{
    if(cloudSceneDepthIndex == 0xFFFFFFFFu || (cloudDebugFlags & 32u) != 0u)
    {
        return 1.0e5f;
    }

    Texture2D<float> sceneDepth = ResourceDescriptorHeap[cloudSceneDepthIndex];
    const float2 scale = float2(float(cloudSceneWidth), float(cloudSceneHeight)) / float2(float(cloudWidth), float(cloudHeight));
    const float2 origin = float2(block * cloudBlockSize);
    const float size = float(cloudBlockSize);
    const float2 offsets[5] = {float2(0.0f, 0.0f), float2(size, 0.0f), float2(0.0f, size), float2(size, size), float2(0.5f, 0.5f) * size};
    const int2 last = int2(int(cloudSceneWidth) - 1, int(cloudSceneHeight) - 1);
    float farthest = 0.0f;

    [unroll]
    for(uint index = 0u; index < 5u; ++index)
    {
        const int2 at = clamp(int2((origin + offsets[index]) * scale), int2(0, 0), last);
        const float depth = sceneDepth.Load(int3(at, 0));

        if(!SceneDepthIsSurface(depth))
        {
            return 1.0e5f;
        }

        const float2 uv = (float2(at) + 0.5f) / float2(float(cloudSceneWidth), float(cloudSceneHeight));
        const float4 world = mul(cloudDepthInverseViewProjection, float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, depth, 1.0f));
        farthest = max(farthest, length(world.xyz / world.w) / 1000.0f);
    }

    // A little past it (the corners are a sparse sample of the block).
    return farthest * 1.05f + 0.01f;
}

// K3b: whether geometry covers a cloud pixel (its centre in the scene depth): its rays are cut short, so its history holds only
// the clouds in front of the geometry.
bool SkyCloudPixelCut(uint2 pixel)
{
    if(cloudSceneDepthIndex == 0xFFFFFFFFu || (cloudDebugFlags & 32u) != 0u)
    {
        return false;
    }

    Texture2D<float> sceneDepth = ResourceDescriptorHeap[cloudSceneDepthIndex];
    const float2 scale = float2(float(cloudSceneWidth), float(cloudSceneHeight)) / float2(float(cloudWidth), float(cloudHeight));
    const int2 at = clamp(int2((float2(pixel) + 0.5f) * scale), int2(0, 0), int2(int(cloudSceneWidth) - 1, int(cloudSceneHeight) - 1));
    return SceneDepthIsSurface(sceneDepth.Load(int3(at, 0)));
}


#include "SceneDepth.hlsli"
#include "SkyCloudBlueNoise.hlsli"

// The march's step budget for a ray: halved for steep rays (they cross a layer's thickness only); with a Weather Field, in full
// looking up.
// Clouds pass 2: it was halved toward the zenith too. A Weather Field layer's shell is the whole field's envelope (cumulus to cirrus
// overlap in height): looking up, half the steps spread ~100 m and more apart and missed small cumulus that Ultra's budget found
// (HillsMorning +5 h, Medium and High lost most of them; +0.1 ms there). Downward, and for scenes without a field (their layers
// keep their own thickness), the halving stays (CumulusField +0.3 ms, Ground +0.25 ms without).
// Medium parity (Josh 19:21Z, CloudTest_Storm; 2026-12-17): below Ultra no halving at all. A camera inside the 10 km Stormy layer
// looking down crossed ~16 km of it at Medium's coarse steps on half of 112: the Sc deck below got the few steps left, a flat grey
// sheet with dark-rimmed patches where single steps landed in cloud (Josh's "black issue"), and PartlyCloudy lost its far small
// cumulus behind the stratus. Full steps give Ultra's deck (+0.35 ms over the five Medium baselines). ENGINE_CLOUDS_STEEP_HALVING=1
// (experiment bit 128) restores the halving.
uint SkyCloudStepBudget(float3 direction, bool reference)
{
    // Weather grain (Josh 22:35Z, card "192 for weather clouds only"): with a Weather Field, Medium marches 192 steps, not 112.
    // Turning at HillsAfternoon, a thick weather deck's few steps let each ray's start offset swing its result, and the ~3 traces a
    // moving view averages showed it as grain (160 still grainy, 192 mostly clean, 256 as Ultra). ENGINE_CLOUDS_WEATHER_STEPS=0
    // (experiment bit 17) keeps 112.
    const uint tierSteps = fieldActive != 0u && cloudQualityTier == 1u && (cloudExperimentFlags & 131072u) == 0u ?
        max(cloudMaxSteps, (cloudExperimentFlags & 524288u) != 0u ? 192u : 160u) : cloudMaxSteps;

    if(!reference && cloudQualityTier < 3u && (cloudExperimentFlags & 128u) == 0u)
    {
        return tierSteps;
    }

    const float steep = saturate((fieldActive != 0u ? -direction.y : abs(direction.y)) * 2.0f);
    return reference ? cloudMaxSteps : max(uint(float(cloudMaxSteps) * lerp(1.0f, 0.5f, steep)), 16u);
}

// The pixel's jitter offset. Clouds pass 2: a blue-noise tile, was interleaved gradient noise (Jimenez 2014): wherever the history
// held only a trace or two (distant clouds, clouds moving or forming), IGN's diagonal lattice printed over them as a fine
// cross-hatch. The sparse trace indexes the tile by block, so each frame's traces (one a block) are blue noise themselves.
float SkyCloudPixelNoise(uint2 pixel)
{
    return SkyCloudBlueNoise(pixel);
}

// Approximate pass C: the far split's band (km of last frame's cloud distance).
#define SKY_CLOUD_FAR_SPLIT_NEAR_KM 8.0f
#define SKY_CLOUD_FAR_SPLIT_FAR_KM 16.0f

// K3b: the history depth's second channel: the traces the history holds, plus 64 when geometry covered the pixel (its rays cut).
static const float SKY_CLOUD_CUT_FLAG = 64.0f;

// K3b: where a cloud pixel was a frame ago, and whether that history can be used. Not usable: no history, off screen a frame ago,
// behind the previous camera, or cut by geometry then and open sky now (the history holds only the clouds in front of what was
// there: "sky revealed behind geometry" showed the old cut clouds until the sparse traces replaced them).
struct SkyCloudHistoryLookup
{
    bool usable;
    float2 uv;
    float depth;
    float age;
    // Clouds pass 2: how far (output pixels) the camera alone moved the point since the history's frame (the wind's share left
    // out: it is reprojected exactly).
    float cameraMotion;
};

SkyCloudHistoryLookup SkyCloudLookupHistory(uint2 pixel, bool cutNow);

// One pixel of each block of the half-resolution cloud image, marched with the tier's budget: the full budget at the horizon, half
// looking straight up or down (the spans are short there). The jitter is interleaved gradient noise over the pixels (Jimenez 2014),
// moved by the golden ratio with each trace of the pixel (every blockSize^2 frames): a pixel's successive traces spread evenly over
// the step, so its history averages to the same value as its neighbours' (moved every frame, a pixel's traces walked the step a
// ninth at a time and the history, weighted to its latest traces, kept a phase of its own: a cross-hatch of the block's period;
// over the blocks, every block repeated one in-block pattern: the same cross-hatch).
// Optimization pass (2026-12-17): the Ultra tier's 2x2 blocks trace in 16x4 tiles (two 16x2 warps), the others in 8x8: a warp's
// rays lie closer to one elevation, so their span lengths (the horizon's long rays, the sky's short ones) differ less within it.
// Every pixel's computation is unchanged (identical images); the Ultra trace over 14 scenes 176 -> 172 ms (Medium no gain, 8x8).
// SkyAtmosphere.cpp dispatches the matching tile grid.
void SkyCloudTraceBody(uint3 groupId, uint groupIndex)
{
    const uint tileWidth = cloudBlockSize == 2u ? 16u : 8u;
    const uint3 dispatchThread = uint3(groupId.x * tileWidth + groupIndex % tileWidth, groupId.y * (64u / tileWidth) + groupIndex / tileWidth,
        0u);

    if(dispatchThread.x >= cloudTraceWidth || dispatchThread.y >= cloudTraceHeight)
    {
        return;
    }

    const uint2 pixel = min(SkyCloudTracedPixel(dispatchThread.xy, cloudFrame), uint2(cloudWidth - 1u, cloudHeight - 1u));

    // Approximate pass C (2026-12-17, ENGINE_CLOUDS_FAR_SPLIT=1, experiment bit 32): at the 2x2 blocks, a block whose cloud lay farther than SKY_CLOUD_FAR_SPLIT_NEAR_KM a frame ago
    // (all of it past SKY_CLOUD_FAR_SPLIT_FAR_KM, a dithered band between) traces only one 4-frame cycle in four: Medium's rate of
    // fresh rays at full resolution. The other frames it hands the reprojection its own history (depth stored as -depth - 1, read
    // as not traced).
    if((cloudExperimentFlags & 32u) != 0u && cloudBlockSize == 2u && cloudQualityTier != SKY_CLOUD_TIER_REFERENCE)
    {
        const bool cutHere = SkyCloudPixelCut(pixel);
        const SkyCloudHistoryLookup far = SkyCloudLookupHistory(pixel, cutHere);
        const uint phase = (dispatchThread.x & 1u) + 2u * (dispatchThread.y & 1u);
        const float farShare = smoothstep(SKY_CLOUD_FAR_SPLIT_NEAR_KM, SKY_CLOUD_FAR_SPLIT_FAR_KM, far.depth);
        const float dither = float(SkyCloudHash(dispatchThread.x * 7919u + dispatchThread.y * 104729u) & 1023u) / 1024.0f;

        if(!cutHere && far.usable && far.age >= 2.0f && phase != (cloudFrame / 4u) % 4u && dither < farShare)
        {
            Texture2D<float4> farHistory = ResourceDescriptorHeap[cloudHistoryIndex];
            const int2 at = clamp(int2(far.uv * float2(float(cloudWidth), float(cloudHeight))), int2(0, 0),
                int2(int(cloudWidth) - 1, int(cloudHeight) - 1));
            float4 held = farHistory.Load(int3(at, 0));
            held.rgb *= cloudHistoryScale;
            RWTexture2D<float4> farOutput = ResourceDescriptorHeap[cloudTraceOutputIndex];
            RWTexture2D<float> farDepth = ResourceDescriptorHeap[cloudTraceDepthOutputIndex];
            farOutput[dispatchThread.xy] = held;
            farDepth[dispatchThread.xy] = -far.depth - 1.0f;

            if(all(dispatchThread.xy == uint2(0u, 0u)))
            {
                RWTexture2D<uint> counter = ResourceDescriptorHeap[cloudRevealCounterIndex];
                counter[uint2(0u, 0u)] = 0u;
            }

            return;
        }
    }
    const float3 direction = SkyCloudViewDirection(float2(pixel) + 0.5f, float2(float(cloudWidth), float(cloudHeight)));
    const uint blockArea = max(cloudBlockSize * cloudBlockSize, 1u);
    const float gradientNoise = SkyCloudPixelNoise(dispatchThread.xy);
    const float animation = float(cloudFrame / blockArea) * 0.61803399f;
    // K3 Reference: one still jitter pattern (no history to average a moving one).
    const bool reference = cloudQualityTier == SKY_CLOUD_TIER_REFERENCE;
    // Clouds pass 2: plus the in-block position's own offset (the frame's place in the block order), so the block's sixteen pixels
    // do not share one offset per cycle; every pixel traced this frame shares it, and the frame's traces stay blue noise.
    const float inBlock = float(cloudFrame % blockArea) * 0.41421356f;
    const float jitter = (cloudDebugFlags & 1u) != 0u ? 0.5f : frac(gradientNoise + (reference ? 0.0f : animation + inBlock));
    const SkyAtmosphereParameters atmosphere = LoadSkyAtmosphere();
    const float3 below = SkyCloudViewDirection(float2(pixel) + float2(0.5f, 1.5f), float2(float(cloudWidth), float(cloudHeight)));
    const float pixelAngle = length(below - direction);
    const uint budget = SkyCloudStepBudget(direction, reference);
    g_skyCloudLightFrame = reference ? -1.0f : frac(SkyCloudBlueNoise(dispatchThread.xy + uint2(29u, 47u)) + animation + inBlock + 0.5f);
    const SkyCloudResult clouds = SkyMarchClouds(atmosphere, cameraAltitude, direction, jitter, budget, pixelAngle,
        SkyCloudBlockDistanceLimit(dispatchThread.xy));
    RWTexture2D<float4> output = ResourceDescriptorHeap[cloudTraceOutputIndex];
    RWTexture2D<float> depthOutput = ResourceDescriptorHeap[cloudTraceDepthOutputIndex];
    output[dispatchThread.xy] = SkyCloudTexel(atmosphere, cameraAltitude, direction, clouds);
    depthOutput[dispatchThread.xy] = clouds.depth;

    // K3b: the revealed pixels' counter starts the frame at zero (CSCloudTraceRevealed runs after this pass).
    if(all(dispatchThread.xy == uint2(0u, 0u)))
    {
        RWTexture2D<uint> counter = ResourceDescriptorHeap[cloudRevealCounterIndex];
        counter[uint2(0u, 0u)] = 0u;
    }
}

[numthreads(64, 1, 1)]
void CSCloudTrace(uint3 groupId : SV_GroupID, uint groupIndex : SV_GroupIndex)
{
    SkyCloudTraceBody(groupId, groupIndex);
}

// Reference's trace (see g_skyCloudReferenceKernel): the full trace with the light's Reference columns; bound at Reference only.
[numthreads(64, 1, 1)]
void CSCloudTraceReference(uint3 groupId : SV_GroupID, uint groupIndex : SV_GroupIndex)
{
    g_skyCloudReferenceKernel = true;
    SkyCloudTraceBody(groupId, groupIndex);
}

// L1: the trace without the overlapping-layer and storm-cell code (see g_skyCloudLean); identical output wherever the CPU picks it.
[numthreads(64, 1, 1)]
void CSCloudTraceLean(uint3 groupId : SV_GroupID, uint groupIndex : SV_GroupIndex)
{
    g_skyCloudLean = true;
    SkyCloudTraceBody(groupId, groupIndex);
}

// The wind (km/s, world x and z) of the layer at a camera-relative point (km): the layer that holds its altitude, else the nearest.
float2 SkyCloudWindAt(float3 relativeKm)
{
    const float radius = length(float3(0.0f, bottomRadius + cameraAltitude, 0.0f) + relativeKm);
    float best = 1.0e9f;
    float2 wind = float2(0.0f, 0.0f);

    for(uint index = 0u; index < min(cloudLayerCount, SKY_CLOUD_MAXIMUM_LAYERS); ++index)
    {
        const SkyCloudLayer layer = cloudLayers[index];
        const float away = max(max(layer.bottomRadius - radius, radius - layer.topRadius), 0.0f);

        if(away < best)
        {
            best = away;
            wind = layer.windDirection * layer.windSpeed;
        }
    }

    return wind;
}

// A traced value as (light, optical depth): the clamp works on optical depth, where a thin cloud and a thick one are as far apart as
// they look (transmittance crowds them both near 0 or 1).
float4 SkyCloudClampSpace(float4 value)
{
    return float4(value.rgb, -log(max(value.a, 1.0e-4f)));
}

// Clouds pass 2: the clouds' own motion in the DLSS motion vectors (frames reconstructed after the composite). The sky's vectors
// hold the camera's rotation only, so Ray Reconstruction kept the wind-drifting clouds still in its history and let them jump about
// every 16 frames: the clouds moved in steps. Each sky pixel the clouds cover gets the move of its cloud point instead (upwind by
// the wind times the frame's time step, plus the camera's own move), weighted by the clouds' opacity. Runs over the render extent;
// cloudHistoryIndex / cloudHistoryDepthIndex are this frame's composited image and depth here.
[numthreads(8, 8, 1)]
void CSCloudMotion(uint3 dispatchThread : SV_DispatchThreadID)
{
    const uint2 pixel = dispatchThread.xy;

    if(pixel.x >= cloudSceneWidth || pixel.y >= cloudSceneHeight)
    {
        return;
    }

    Texture2D<float> sceneDepth = ResourceDescriptorHeap[cloudSceneDepthIndex];

    if(SceneDepthIsSurface(sceneDepth.Load(int3(pixel, 0))))
    {
        return;
    }

    Texture2D<float4> image = ResourceDescriptorHeap[cloudHistoryIndex];
    Texture2D<float2> imageDepth = ResourceDescriptorHeap[cloudHistoryDepthIndex];
    uint imageWidth;
    uint imageHeight;
    image.GetDimensions(imageWidth, imageHeight);
    const float2 size = float2(float(cloudSceneWidth), float(cloudSceneHeight));
    const float2 uv = (float2(pixel) + 0.5f) / size;
    const int2 texel = min(int2(uv * float2(float(imageWidth), float(imageHeight))), int2(int(imageWidth) - 1, int(imageHeight) - 1));
    // Thin cloud over the sky barely shows its move; from a quarter opacity it is the pixel's whole motion.
    const float weight = saturate((1.0f - saturate(image.Load(int3(texel, 0)).a)) * 4.0f);
    const float distanceKm = imageDepth.Load(int3(texel, 0)).x;

    if(weight <= 0.0f || !(distanceKm < 1.0e4f))
    {
        return;
    }

    // The pixel's direction through the render camera (jittered, as the sky's vectors are reconstructed).
    const float4 farPoint = mul(cloudDepthInverseViewProjection, float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, SCENE_DEPTH_FAR, 1.0f));
    const float3 direction = normalize(farPoint.xyz / farPoint.w);
    // The cloud point a frame ago, relative to the previous camera (as SkyCloudLookupHistory finds it).
    float3 cloudPoint = direction * distanceKm;
    cloudPoint.xz -= SkyCloudWindAt(cloudPoint) * cloudTimeDelta * (distanceKm / max(distanceKm, 1.0f));
    const float4 pointClip = mul(cloudPreviousViewProjection, float4(cloudPoint * 1000.0f + cloudCameraMove, 1.0f));
    const float4 skyClip = mul(cloudPreviousViewProjection, float4(direction, 0.0f));

    if(pointClip.w <= 0.0f || skyClip.w <= 0.0f)
    {
        return;
    }

    // The sky's vector already moves the pixel to where its direction was; add the cloud point's offset from there.
    const float2 pointUv = float2(pointClip.x, -pointClip.y) / pointClip.w * 0.5f + 0.5f;
    const float2 skyUv = float2(skyClip.x, -skyClip.y) / skyClip.w * 0.5f + 0.5f;
    const float2 offset = (pointUv - skyUv) * size * weight;

    if(all(isfinite(offset)))
    {
        RWTexture2D<float2> motion = ResourceDescriptorHeap[cloudMotionOutputIndex];
        motion[pixel] = motion[pixel] + offset;
    }
}

// Clouds pass 2: the history's spatial clamp (CSCloudReproject), standard deviations of its 4x4 taps. Debug bit 11
// (ENGINE_DIAG_CLOUDS_NO_SELF_CLAMP) turns it off.
// Clouds pass 2: the share of this frame's estimate an untraced pixel takes in a still view (CSCloudReproject). Debug bit 12
// (ENGINE_DIAG_CLOUDS_NO_ESTIMATE) turns it off.
#ifndef SKY_CLOUD_ESTIMATE_SHARE
#define SKY_CLOUD_ESTIMATE_SHARE 0.2f
#endif

// ... reaching its full share from SKY_CLOUD_ESTIMATE_NEAR_KM to SKY_CLOUD_ESTIMATE_FAR_KM of cloud distance (a quarter nearer).
#define SKY_CLOUD_ESTIMATE_NEAR_KM 4.0f
#define SKY_CLOUD_ESTIMATE_FAR_KM 15.0f

#ifndef SKY_CLOUD_SELF_CLAMP_SIGMAS
#define SKY_CLOUD_SELF_CLAMP_SIGMAS 1.25f
#endif

SkyCloudHistoryLookup SkyCloudLookupHistory(uint2 pixel, bool cutNow)
{
    SkyCloudHistoryLookup lookup;
    lookup.usable = false;
    lookup.uv = float2(0.0f, 0.0f);
    lookup.depth = 0.0f;
    lookup.age = 0.0f;
    lookup.cameraMotion = 0.0f;

    if(cloudHistoryValid == 0u)
    {
        return lookup;
    }

    Texture2D<float2> historyDepth = ResourceDescriptorHeap[cloudHistoryDepthIndex];
    const float2 size = float2(float(cloudWidth), float(cloudHeight));
    const float3 direction = SkyCloudViewDirection(float2(pixel) + 0.5f, size);
    // The distance first from the same pixel (the history's distance there), then from where the point was.
    const float guessDepth = historyDepth.Load(int3(int2(pixel), 0)).x;
    const float distanceKm = min(guessDepth, 1.0e4f);
    // The cloud point a frame ago: upwind of where it is now, relative to the previous frame's camera (metres). The wind moves
    // points nearer than 1 km by the angle it moves a point at 1 km: inside a layer the history's depth is the mean of a fog-like
    // column, and its few-metre parallax read per pixel rang in rings (the content that near is uniform).
    float3 cloudPoint = direction * distanceKm;
    const float windScale = distanceKm / max(distanceKm, 1.0f);
    cloudPoint.xz -= (cloudDebugFlags & 256u) != 0u ? float2(0.0f, 0.0f) : SkyCloudWindAt(cloudPoint) * cloudTimeDelta * windScale;
    const float3 relative = cloudPoint * 1000.0f + cloudCameraMove;
    const float4 clip = mul(cloudPreviousViewProjection, float4(relative, 1.0f));

    if(clip.w <= 0.0f)
    {
        return lookup;
    }

    lookup.uv = float2(clip.x / clip.w * 0.5f + 0.5f, 0.5f - clip.y / clip.w * 0.5f);
    const float4 cameraClip = mul(cloudPreviousViewProjection, float4(direction * distanceKm * 1000.0f + cloudCameraMove, 1.0f));
    lookup.cameraMotion = cameraClip.w > 0.0f ? length((float2(cameraClip.x, -cameraClip.y) / cameraClip.w * 0.5f + 0.5f) * size -
        (float2(pixel) + 0.5f)) : 1.0e3f;

    // Grain experiment (Josh 22:41Z, grain on far clouds only while looking around; ENGINE_CLOUDS_GRAIN_FIX=1, debug bit 7): a turn
    // of the camera moves every pixel but the reprojection carries the history exactly (the direction is the same point a frame ago),
    // so only the parallax (the camera's own travel) and a small share of the turn count as motion: a turn kept 3 traces of history and
    // the tight clamp, and the far clouds' per-ray noise showed as grain until the view settled.
    if((cloudDebugFlags & 128u) != 0u && cameraClip.w > 0.0f)
    {
        const float4 infinityClip = mul(cloudPreviousViewProjection, float4(direction, 0.0f));

        if(infinityClip.w > 0.0f)
        {
            const float2 atDepth = (float2(cameraClip.x, -cameraClip.y) / cameraClip.w * 0.5f + 0.5f) * size;
            const float2 atInfinity = (float2(infinityClip.x, -infinityClip.y) / infinityClip.w * 0.5f + 0.5f) * size;
            const float turn = length(atInfinity - (float2(pixel) + 0.5f));
            lookup.cameraMotion = length(atDepth - atInfinity) + 0.03f * turn;
        }
    }

    if(any(lookup.uv < 0.0f) || any(lookup.uv > 1.0f))
    {
        return lookup;
    }

    const int2 nearest = clamp(int2(lookup.uv * size), int2(0, 0), int2(int(cloudWidth) - 1, int(cloudHeight) - 1));
    const float2 previous = historyDepth.Load(int3(nearest, 0));
    const bool cutBefore = previous.y >= 0.5f * SKY_CLOUD_CUT_FLAG;
    lookup.depth = previous.x;
    lookup.age = previous.y - (cutBefore ? SKY_CLOUD_CUT_FLAG : 0.0f);
    lookup.usable = !(cutBefore && !cutNow);
    return lookup;
}

// K3b: the pixels without a usable history (SkyCloudLookupHistory), traced in full this frame instead of filled from the sparse
// traced blocks around them: the edge a turn or a move brings on screen, and sky revealed behind geometry. Each takes a slot of the
// frame's counter (reset by CSCloudTrace) up to cloudRevealCap (the cost of the Ultra tier's extra rays over Medium's); beyond the
// cap, and for pixels geometry covers now, the bilateral fill. Writes depth -1 where it traced nothing. Debug bit 10
// (ENGINE_DIAG_CLOUDS_NO_REVEAL) turns it off.
[numthreads(8, 8, 1)]
void CSCloudTraceRevealed(uint3 dispatchThread : SV_DispatchThreadID)
{
    if(dispatchThread.x >= cloudWidth || dispatchThread.y >= cloudHeight)
    {
        return;
    }

    const uint2 pixel = dispatchThread.xy;
    const uint2 block = pixel / cloudBlockSize;
    RWTexture2D<float4> output = ResourceDescriptorHeap[cloudRevealedOutputIndex];
    RWTexture2D<float> depthOutput = ResourceDescriptorHeap[cloudRevealedDepthOutputIndex];
    bool trace = (cloudDebugFlags & 1024u) == 0u && cloudBlockSize > 1u && any(pixel != SkyCloudTracedPixel(block, cloudFrame));

    if(trace)
    {
        const bool cutNow = SkyCloudPixelCut(pixel);
        trace = !cutNow && !SkyCloudLookupHistory(pixel, cutNow).usable;
    }

    if(trace)
    {
        RWTexture2D<uint> counter = ResourceDescriptorHeap[cloudRevealCounterIndex];
        uint slot = 0u;
        InterlockedAdd(counter[uint2(0u, 0u)], 1u, slot);
        trace = slot < cloudRevealCap;
    }

    if(!trace)
    {
        depthOutput[pixel] = -1.0f;
        return;
    }

    const float2 size = float2(float(cloudWidth), float(cloudHeight));
    const float3 direction = SkyCloudViewDirection(float2(pixel) + 0.5f, size);
    const float gradientNoise = SkyCloudPixelNoise(pixel);
    const float jitter = (cloudDebugFlags & 1u) != 0u ? 0.5f : frac(gradientNoise + float(cloudFrame) * 0.61803399f);
    const SkyAtmosphereParameters atmosphere = LoadSkyAtmosphere();
    const float3 below = SkyCloudViewDirection(float2(pixel) + float2(0.5f, 1.5f), size);
    const float pixelAngle = length(below - direction);
    const uint budget = SkyCloudStepBudget(direction, false);
    g_skyCloudLightFrame = frac(SkyCloudBlueNoise(pixel + uint2(29u, 47u)) + float(cloudFrame) * 0.61803399f + 0.5f);
    const SkyCloudResult clouds = SkyMarchClouds(atmosphere, cameraAltitude, direction, jitter, budget, pixelAngle, 1.0e5f);
    output[pixel] = SkyCloudTexel(atmosphere, cameraAltitude, direction, clouds);
    depthOutput[pixel] = clouds.depth;
}

// Every half-resolution pixel: this frame's traced pixel of its block (joined with its history); else its history, reprojected by
// its cloud depth and the wind of the layer there, clamped to the traced neighbourhood (always: the margin widens in a still
// view); else this frame's revealed trace (CSCloudTraceRevealed); else (beyond the reveal cap) the traced blocks around it,
// weighted bilinearly and by depth (a bilateral fill).
[numthreads(8, 8, 1)]
void CSCloudReproject(uint3 dispatchThread : SV_DispatchThreadID)
{
    if(dispatchThread.x >= cloudWidth || dispatchThread.y >= cloudHeight)
    {
        return;
    }

    const uint2 pixel = dispatchThread.xy;
    const uint2 block = pixel / cloudBlockSize;
    Texture2D<float4> trace = ResourceDescriptorHeap[cloudTraceIndex];
    Texture2D<float> traceDepth = ResourceDescriptorHeap[cloudTraceDepthIndex];
    const float4 traced = trace.Load(int3(int2(block), 0));
    const float tracedDepthRaw = traceDepth.Load(int3(int2(block), 0));
    // Approximate pass C: a block that handed on its history (SKY_CLOUD_FAR_SPLIT) stores -depth - 1.
    const bool heldBlock = tracedDepthRaw < 0.0f;
    const float tracedDepth = heldBlock ? -tracedDepthRaw - 1.0f : tracedDepthRaw;
    float4 value = traced;
    float depth = tracedDepth;
    const int2 lastBlock = int2(int(cloudTraceWidth) - 1, int(cloudTraceHeight) - 1);
    const bool isTraced = all(pixel == SkyCloudTracedPixel(block, cloudFrame)) && !heldBlock;
    const bool cutNow = SkyCloudPixelCut(pixel);
    // The traces the pixel's history holds (capped at 8): a young history takes each trace in full measure, 1 / (age + 1).
    float age = isTraced ? 1.0f : 0.0f;
    bool done = false;
    const SkyCloudHistoryLookup lookup = SkyCloudLookupHistory(pixel, cutNow);

    if(lookup.usable)
    {
        Texture2D<float4> history = ResourceDescriptorHeap[cloudHistoryIndex];
        const float2 size = float2(float(cloudWidth), float(cloudHeight));
        const float2 texel = lookup.uv * size - 0.5f;
        const int2 base = int2(floor(texel));
        const float2 weight = texel - float2(base);
        const int2 last = int2(int(cloudWidth) - 1, int(cloudHeight) - 1);
        // The history at the point: Catmull-Rom over 4x4 texels, held within the four nearest (a bilinear fetch softened by a
        // different amount at every sub-pixel phase; the hold keeps the sharper filter from overshooting).
        const float2 w0 = weight * (-0.5f + weight * (1.0f - 0.5f * weight));
        const float2 w1 = 1.0f + weight * weight * (-2.5f + 1.5f * weight);
        const float2 w2 = weight * (0.5f + weight * (2.0f - 1.5f * weight));
        const float2 w3 = weight * weight * (-0.5f + 0.5f * weight);
        const float wx[4] = {w0.x, w1.x, w2.x, w3.x};
        const float wy[4] = {w0.y, w1.y, w2.y, w3.y};
        float4 previous = float4(0.0f, 0.0f, 0.0f, 0.0f);
        float4 nearestMin = float4(1.0e30f, 1.0e30f, 1.0e30f, 1.0e30f);
        float4 nearestMax = -nearestMin;
        // Clouds pass 2: the history's own moments over the 4x4 taps (optical depth; the colour weighted by opacity), for the
        // spatial clamp below.
        float tapDepthSum = 0.0f;
        float tapDepthSquares = 0.0f;
        float3 tapColourSum = float3(0.0f, 0.0f, 0.0f);
        float3 tapColourSquares = float3(0.0f, 0.0f, 0.0f);
        float tapOpacitySum = 0.0f;

        [unroll]
        for(int row = 0; row < 4; ++row)
        {
            [unroll]
            for(int column = 0; column < 4; ++column)
            {
                const float4 tap = history.Load(int3(clamp(base + int2(column - 1, row - 1), int2(0, 0), last), 0));
                previous += tap * (wx[column] * wy[row]);
                const float tapOpacity = 1.0f - saturate(tap.a);
                const float3 tapColour = tap.rgb / max(tapOpacity, 0.02f);
                const float tapDepth = SkyCloudClampSpace(tap).a;
                tapDepthSum += tapDepth;
                tapDepthSquares += tapDepth * tapDepth;
                tapColourSum += tapOpacity * tapColour;
                tapColourSquares += tapOpacity * tapColour * tapColour;
                tapOpacitySum += tapOpacity;

                if(row >= 1 && row <= 2 && column >= 1 && column <= 2)
                {
                    nearestMin = min(nearestMin, tap);
                    nearestMax = max(nearestMax, tap);
                }
            }
        }

        previous = clamp(previous, nearestMin, nearestMax);

        // Clouds pass 2: the history clamped to its own pixel neighbourhood (the 4x4 taps). The traced neighbourhood below is 3x3
        // blocks (12 x 12 pixels at Medium): wide enough at a cloud's rim to hold sky and cloud both, so each pixel kept its own few
        // traces' hit or miss of a thin far rim: specks and dashes along the block rows where a full trace (each pixel clamped to
        // its 3x3 pixels) is smooth. Pulled toward its neighbours a little every frame, an outlier fades over a few frames; a
        // feature several pixels wide is its own neighbourhood and stays.
        if((cloudDebugFlags & 2048u) == 0u)
        {
            const float tapDepthMean = tapDepthSum / 16.0f;
            const float tapDepthSigma = sqrt(max(tapDepthSquares / 16.0f - tapDepthMean * tapDepthMean, 0.0f));
            const float tapMargin = SKY_CLOUD_SELF_CLAMP_SIGMAS * tapDepthSigma + 0.05f;
            const float selfDepth = clamp(SkyCloudClampSpace(previous).a, tapDepthMean - tapMargin, tapDepthMean + tapMargin);
            const float selfOpacity = 1.0f - saturate(previous.a);
            float3 selfColour = previous.rgb / max(selfOpacity, 0.02f);

            if(tapOpacitySum > 0.05f)
            {
                const float3 tapColourMean = tapColourSum / tapOpacitySum;
                const float3 tapColourSigma = sqrt(max(tapColourSquares / tapOpacitySum - tapColourMean * tapColourMean, 0.0f));
                const float3 tapColourMargin = SKY_CLOUD_SELF_CLAMP_SIGMAS * tapColourSigma + 0.05f * tapColourMean;
                selfColour = clamp(selfColour, tapColourMean - tapColourMargin, tapColourMean + tapColourMargin);
            }

            const float selfTransmittance = exp(-selfDepth);
            previous = float4(selfColour * (1.0f - selfTransmittance), selfTransmittance);
        }

        previous.rgb *= cloudHistoryScale;
        const float motion = length(lookup.uv * size - (float2(pixel) + 0.5f));

        // The neighbourhood's moments: the clouds' own colour (the light over the opacity), weighted by the opacity, and the optical
        // depth. Clouds pass 2: the light is the clouds' colour times their opacity, so clamped as it was (each channel apart) an
        // opaque history among thinner traces kept its opacity but took their dimmer light: opaque dark pixels, the navy specks
        // along the far deck at Medium (the 1-in-16 traces there mix gaps and cloud). The colour and the opacity are clamped apart.
        float3 colourSum = float3(0.0f, 0.0f, 0.0f);
        float3 colourSquares = float3(0.0f, 0.0f, 0.0f);
        float opacitySum = 0.0f;
        float depthSum = 0.0f;
        float depthSquares = 0.0f;
        float4 neighbourSum = float4(0.0f, 0.0f, 0.0f, 0.0f);
        float momentSum = 0.0f;
        float depthMin = 1.0e30f;
        float depthMax = 0.0f;
        // Clouds pass 2 (RESEARCH_NOTES A1): this frame's estimate at the pixel, the traces around it weighted by their distance
        // to it (a Gaussian over pixels), and how much of a trace's weight it gathered (1: the pixel's own trace).
        float4 estimateSum = float4(0.0f, 0.0f, 0.0f, 0.0f);
        float estimateWeight = 0.0f;
        // Wider in motion (0.75 of a block): narrower left the blocks' squares on pans.
        // (At least 1.5 pixels: at High/Ultra's 2x2 blocks a 1-pixel spread left bright specks on sunlit rims.)
        const float estimateSigma = max(lerp(0.75f, 0.5f, 1.0f - saturate((lookup.cameraMotion - 0.05f) * 4.0f)) * float(cloudBlockSize), 1.5f);

        [unroll]
        for(int y = -1; y <= 1; ++y)
        {
            [unroll]
            for(int x = -1; x <= 1; ++x)
            {
                const int2 at = clamp(int2(block) + int2(x, y), int2(0, 0), lastBlock);
                const float4 sample = trace.Load(int3(at, 0));
                const float opacity = 1.0f - saturate(sample.a);
                const float3 colour = sample.rgb / max(opacity, 0.02f);
                const float opticalDepth = SkyCloudClampSpace(sample).a;
                const float2 tracedAt = float2(SkyCloudTracedPixel(uint2(at), cloudFrame));
                const float2 away = tracedAt - float2(pixel);
                const float gaussian = exp(-dot(away, away) / (2.0f * estimateSigma * estimateSigma));
                // Clouds pass 2: the moments weighted by the trace's distance to the pixel (a Gaussian of a block, floored): with
                // every trace counted alike, the block's sixteen pixels shared one set of bounds and a clamped history snapped to the
                // same value across the block: squares on pans.
                const float momentWeight = 0.1f + exp(-dot(away, away) / (2.0f * float(cloudBlockSize * cloudBlockSize)));
                colourSum += momentWeight * opacity * colour;
                colourSquares += momentWeight * opacity * colour * colour;
                opacitySum += momentWeight * opacity;
                depthSum += momentWeight * opticalDepth;
                depthSquares += momentWeight * opticalDepth * opticalDepth;
                momentSum += momentWeight;
                neighbourSum += sample;
                depthMin = min(depthMin, opticalDepth);
                depthMax = max(depthMax, opticalDepth);
                estimateSum += sample * gaussian;
                estimateWeight += gaussian;
            }
        }

        // K3b: the clamp is always on: in a still view at 4 sigma plus a quarter of the mean (one ray per block is far noisier
        // than the history: a tight clamp there left 4x4 blocks), tightening to 1.5 sigma plus a tenth from a twentieth of a pixel
        // of motion to 0.3 (slow pans and stop-start fell under the old half-pixel threshold and kept their stale history whole).
        // Clouds pass 2: the camera's motion only: the wind's drift is reprojected exactly, and counting it (clouds drifting a
        // twentieth of a pixel a frame) put a still camera into the motion clamp: the screen-door of raw sparse traces under a
        // drifting sky, and the drift seen in steps as each block's trace replaced its history.
        const float still = 1.0f - saturate((lookup.cameraMotion - 0.05f) * 4.0f);
        const float sigmas = lerp(1.5f, 4.0f, still);
        const float share = lerp(0.1f, 0.25f, still);
        const float depthMean = depthSum / momentSum;
        const float depthSigma = sqrt(max(depthSquares / momentSum - depthMean * depthMean, 0.0f));
        const float depthMargin = sigmas * depthSigma + share * depthMean + lerp(0.05f, 0.15f, still);
        const float previousOpacity = 1.0f - saturate(previous.a);
        float3 colour = previous.rgb / max(previousOpacity, 0.02f);

        // The colour only where the neighbourhood has cloud to compare it with (clear sky has no colour of its own).
        if(opacitySum > 0.0056f * momentSum)
        {
            const float3 colourMean = colourSum / opacitySum;
            const float3 colourSigma = sqrt(max(colourSquares / opacitySum - colourMean * colourMean, 0.0f));
            const float3 colourMargin = sigmas * colourSigma + share * colourMean;
            colour = clamp(colour, colourMean - colourMargin, colourMean + colourMargin);
        }

        const float previousDepth = SkyCloudClampSpace(previous).a;
        // Clouds pass 2: never past what the traced neighbourhood holds: the bounds take in its least and greatest optical depth. A
        // neighbourhood of 3x3 blocks is 12 pixels tall at Medium; below a far rim it was nearly all cloud, and its mean less the
        // margin forced the clear pixels above the rim to cloud whenever this frame's traces there missed the gaps: dashes along
        // the block rows over every far cloud top (a full trace's 3x3 pixels never span that far).
        const float opticalDepth = clamp(previousDepth, min(depthMean - depthMargin, depthMin), max(depthMean + depthMargin, depthMax));
        const float transmittance = exp(-opticalDepth);
        // Clouds pass 2: how far the clamp moved the history (1: a whole margin or more), the share of it that was rejected.
        const float rejected = saturate(abs(opticalDepth - previousDepth) / max(depthMargin, 0.05f));

        // The traced pixel joins its history: a fifth of the way in a still view (about nine traces averaged), a third of the way
        // in motion, and in full measure while the history is young. Motion ages the history down to three traces. (Clouds pass 2
        // tried five traces, a quarter weight and a share of the mean in motion: the longer history printed zigzags along the
        // horizon and cloud rims in pans.)
        // Clouds pass 2: a still view keeps ~14 traces (was 5): the ray-start noise left at 1/5 passed into DLSS RR, which kept it as
        // grain over whole cloud bodies (the stored age was capped at 8, so 1/9 before this). Moving keeps 0.33.
        const float previousAge = min(lookup.age, lerp(3.0f, 14.0f, still));
        // Motion blend (Josh's card 23:32Z, with 160 weather steps): at 4x4 blocks, while the camera moves, fresh traces weigh less
        // (0.2 not 0.33, the age counted 2 higher) and the traced value leans half way to the blurred neighbourhood estimate: the
        // in-motion grain of a short march averages over more frames. Still camera: unchanged. ENGINE_CLOUDS_MOTION_BLEND=0 (bit 18) off.
        const bool motionBlend = cloudBlockSize > 2u && (cloudExperimentFlags & 262144u) == 0u;
        const float moving = motionBlend ? 1.0f - still : 0.0f;
        const float traceWeight = max(lerp(motionBlend ? 0.2f : 0.33f, 0.07f, still), 1.0f / (previousAge + moving * 2.0f + 1.0f));
        age = isTraced ? min(previousAge + 1.0f, 14.0f) : previousAge;

        // Clouds pass 2: the clamp works on optical depth, the blend on transmittance (blended as optical depths, a little dense
        // cloud hid the background as a dense pixel does while adding only its share of light).
        float4 blended = float4(colour * (1.0f - transmittance), transmittance);

        // Clouds pass 2 (RESEARCH_NOTES A1): every pixel takes in this frame's estimate, weighted by how near the traces were: a
        // pixel had fresh data only on its own trace (one frame in 16 at Medium), so each held its few traces' hit or miss of a thin
        // far rim for a long time, and the rims broke into specks and dashes along the block rows (a full trace was smooth).
        if(!isTraced && estimateWeight > 1.0e-3f && (cloudDebugFlags & 4096u) == 0u)
        {
            // By distance: far clouds (features of a pixel or two, the specks and dashes) take it in full; near ones (billows many
            // pixels wide, each seen by many traces) keep their own history's detail (in full the near billows went soft).
            const float far = smoothstep(SKY_CLOUD_ESTIMATE_NEAR_KM, SKY_CLOUD_ESTIMATE_FAR_KM, lookup.depth);
            // Clouds pass 2 (Josh 14:47Z, "Medium much too low resolution"): only where the history is stale (rejected by the clamp,
            // or young). Taken in every frame, a converged still view became the estimate itself: at Medium a pixel is traced once
            // in 16 frames, so its trace kept ~3% (0.8^15) and the whole cloud image was a Gaussian of the traces (gradient energy
            // 39% of a full trace, CumulusField). The 16-frame walk of the traces through each block also wobbled that blur.
            // Medium halos (Josh 19:09Z): a floor of 0.3 at the 4x4 blocks (Medium and Low). The wind carries the history between
            // the sparse traces; with no estimate a converged pixel followed its own trace only (1/15 of it once in 16 frames), and the
            // thin rims and gaps grew blocky, stepped fringes over tens of seconds (gone with the wind's reprojection off, or with the
            // estimate always taken). The 2x2 blocks (High, Ultra) are traced 4x as often and keep their detail as before.
            const float staleFloor = cloudBlockSize > 2u ? 0.3f : 0.0f;
            const float stale = (cloudDebugFlags & 16384u) != 0u ? 1.0f : max(max(rejected, saturate(1.5f / (previousAge + 1.0f) - 0.5f)), staleFloor);
            const float estimateShare = lerp(0.35f, SKY_CLOUD_ESTIMATE_SHARE, still) * saturate(estimateWeight) * lerp(0.25f, 1.0f, far) * stale;
            blended = lerp(blended, estimateSum / estimateWeight, estimateShare);
        }

        if(isTraced && (cloudDebugFlags & 64u) == 0u)
        {
            // Clouds pass 2: where the history was rejected or is new (clouds moving or forming), the trace joins half as itself and
            // half as its blocks' mean: one jittered ray at full weight printed its jitter (the dither over moving clouds).
            const float young = saturate(1.5f / (previousAge + 1.0f) - 0.5f);
            const float spread = 0.5f * max(rejected, young);
            const float4 joined = lerp(traced, neighbourSum / 9.0f, spread);
            blended = lerp(blended, lerp(joined, estimateSum / max(estimateWeight, 1.0e-3f), 0.5f * moving), traceWeight);
        }

        if(all(isfinite(blended)))
        {
            value = blended;
            depth = isTraced ? lerp(lookup.depth, tracedDepth, traceWeight) : lookup.depth;
            done = true;
        }
    }

    if((cloudDebugFlags & 64u) != 0u && isTraced)
    {
        value = traced;
        depth = tracedDepth;
        age = 1.0f;
    }
    else if(!done && !isTraced)
    {
        Texture2D<float> revealedDepth = ResourceDescriptorHeap[cloudRevealedDepthIndex];
        const float revealed = cloudBlockSize > 1u ? revealedDepth.Load(int3(int2(pixel), 0)) : -1.0f;

        if(revealed >= 0.0f)
        {
            Texture2D<float4> revealedTrace = ResourceDescriptorHeap[cloudRevealedIndex];
            value = revealedTrace.Load(int3(int2(pixel), 0));
            depth = revealed;
            age = 1.0f;

            // Diagnostics (debug bit 9, ENGINE_DIAG_CLOUDS_SHOW_REVEALED): the revealed pixels in green.
            if((cloudDebugFlags & 512u) != 0u)
            {
                value = float4(0.0f, 100.0f, 0.0f, 0.0f);
            }
        }
        else
        {
            // The bilateral fill: the four traced blocks around the pixel.
            const float2 position = (float2(pixel) + 0.5f) / float(cloudBlockSize) - 0.5f;
            const int2 base = int2(floor(position));
            const float2 weight = position - float2(base);
            float4 total = float4(0.0f, 0.0f, 0.0f, 0.0f);
            float totalDepth = 0.0f;
            float totalWeight = 0.0f;

            [unroll]
            for(uint corner = 0u; corner < 4u; ++corner)
            {
                const int2 offset = int2(corner & 1u, corner >> 1u);
                const int2 at = clamp(base + offset, int2(0, 0), lastBlock);
                const float cornerRaw = traceDepth.Load(int3(at, 0));
                const float cornerDepth = cornerRaw < 0.0f ? -cornerRaw - 1.0f : cornerRaw;
                const float bilinear = (offset.x != 0 ? weight.x : 1.0f - weight.x) * (offset.y != 0 ? weight.y : 1.0f - weight.y);
                const float similar = 1.0f / (1.0f + 4.0f * abs(log(max(cornerDepth, 1.0e-3f) / max(tracedDepth, 1.0e-3f))));
                const float w = bilinear * similar + 1.0e-4f;
                // Clouds pass 2: transmittance, not optical depth (see the history's blend).
                total += trace.Load(int3(at, 0)) * w;
                totalDepth += cornerDepth * w;
                totalWeight += w;
            }

            value = total / totalWeight;
            depth = totalDepth / totalWeight;
            age = 0.0f;

            // Diagnostics (debug bit 4): the filled pixels in red.
            if((cloudDebugFlags & 16u) != 0u)
            {
                value = float4(100.0f, 0.0f, 0.0f, 0.0f);
            }
        }
    }

    RWTexture2D<float4> output = ResourceDescriptorHeap[cloudOutputIndex];
    RWTexture2D<float2> depthOutput = ResourceDescriptorHeap[cloudDepthOutputIndex];
    output[pixel] = all(isfinite(value)) ? float4(max(value.rgb, 0.0f), saturate(value.a)) : float4(0.0f, 0.0f, 0.0f, 1.0f);
    depthOutput[pixel] = float2(depth, age + (cutNow ? SKY_CLOUD_CUT_FLAG : 0.0f));
}
