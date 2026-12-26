// Matter (build/matter/Matter_Design_MP0_Extract.md, build/matter/RC_Brief_MP1.md): the particle pool's layout and the math every
// Matter kernel shares. Mirrors src/Renderer/Matter/MatterGpuTypes.h (structs and constants) and src/Renderer/Matter/MatterReference.cpp
// (the CPU reference of the motion, microphysics, edge, eviction and tier math the tests check); keep the three identical.

#ifndef MATTER_HLSLI
#define MATTER_HLSLI

#include "Air.hlsli"
#include "AccumulationShared.hlsli"
#include "DecalSpawnQueue.hlsli"
#include "AirHumidity.hlsli"

static const uint MATTER_POOL_CAPACITY = 262144u;
static const uint MATTER_MAXIMUM_VOLUMES = 256u;
static const uint MATTER_MAXIMUM_EMITTERS = 4096u;
static const uint MATTER_SORT_BINS = 65536u;
static const uint MATTER_HISTOGRAM_BINS = 32u;
static const uint MATTER_STATE_WORDS = 24u;
static const uint MATTER_STATISTICS_WORDS = 20u;
static const uint MATTER_THREADS = 64u;
static const uint MATTER_RAY_BUDGET = 32768u;
static const uint MATTER_SPLASH_REQUESTS = 1024u;
static const uint MATTER_SPLASH_PIECES = 4u;
static const uint MATTER_RAY_REQUEST_BYTES = 16u;
static const uint MATTER_SPLASH_REQUEST_BYTES = 48u;
static const uint MATTER_NO_ROW = 0xFFu;

static const uint MATTER_STATE_LIVE0 = 0u;
static const uint MATTER_STATE_LIVE1 = 1u;
static const uint MATTER_STATE_FREE_TOP = 2u;
static const uint MATTER_STATE_SPAWNED = 3u;
static const uint MATTER_STATE_KILLED = 4u;
static const uint MATTER_STATE_EVICTED = 5u;
static const uint MATTER_STATE_DROPPED = 6u;
static const uint MATTER_STATE_EVICT_BIN = 7u;
static const uint MATTER_STATE_EVICT_FRACTION = 8u;
static const uint MATTER_STATE_COLLIDED = 9u;
static const uint MATTER_STATE_RESTING = 10u;
static const uint MATTER_STATE_EVAPORATED = 11u;
static const uint MATTER_STATE_PHASE_CHANGES = 12u;
static const uint MATTER_STATE_BURNED = 13u;
static const uint MATTER_STATE_SPLASHES = 14u;
static const uint MATTER_STATE_RAYS = 15u;
// MP2: counted on the frame list after the statistics; the next post folds them in and clears them.
static const uint MATTER_STATE_RAY_COLLIDED = 16u;
static const uint MATTER_STATE_RAY_SPLASHES = 17u;
static const uint MATTER_STATE_SUN_SHADOWS = 18u;
// MP3a: new particles folded into AIR mist (MatterGpu::State::Aerosols).
static const uint MATTER_STATE_AEROSOLS = 19u;
static const uint MATTER_STATE_GLINTS = 20u;
// MP3: folds into AIR mist, unfolded particles, two-way particles (MatterGpu::State).
static const uint MATTER_STATE_FOLDED = 21u;
static const uint MATTER_STATE_UNFOLDED = 22u;
static const uint MATTER_STATE_COUPLED = 23u;
// MP2: the state buffer's extra slot (MATTER_MAXIMUM_VOLUMES) holds frame-wide counters the frame list writes.
static const uint MATTER_GLOBAL_SUN_SHADOWS = 0u;
// MP2: the frame's ray and splash request counts, copied there by CSMatterCounters: the kernels that run while the arguments buffer
// is an indirect-argument source (CSMatterSplash, CSMatterRayCollide) read them from the state buffer.
static const uint MATTER_GLOBAL_RAYS = 1u;
static const uint MATTER_GLOBAL_SPLASHES = 2u;
uint MatterGlobalAddress(uint word)
{
    return (MATTER_MAXIMUM_VOLUMES * MATTER_STATE_WORDS + word) * 4u;
}

static const uint MATTER_FLAG_COLLIDED = 1u;
static const uint MATTER_FLAG_RESTING = 2u;
static const uint MATTER_FLAG_IN_AIR = 4u;
static const uint MATTER_FLAG_TWO_WAY = 8u;
static const uint MATTER_FLAG_HERO = 32u;
static const uint MATTER_FLAG_SLIDING = 64u;
static const uint MATTER_FLAG_CLUSTER = 128u;
// MP3 (steam): a two-way emitter's aerosol kept as a parcel until it folds (MatterGpu::Flags::Parcel).
static const uint MATTER_FLAG_PARCEL = 256u;
// MP6 (MatterGpu::Flags): the last free-flight step's off-screen collision (AIR's solids, a hero ray); lifted or beaded particles.
static const uint MATTER_FLAG_COLLIDE_AIR = 512u;
static const uint MATTER_FLAG_COLLIDE_RAY = 1024u;
static const uint MATTER_FLAG_LIFTED = 2048u;
static const uint MATTER_FLAG_UNFOLDED = 4096u;
// MP6 feedback 2 (Josh: the courtyard rain came and went): a splash piece (CSMatterSplash). It does not count toward its parent
// emitter's capacity (MatterGpu::Flags::Splash): the pieces are bounded by the splash caps per frame and the volume's range.
static const uint MATTER_FLAG_SPLASH = 8192u;

// MP6 feedback 2: a liquid drop that has come to rest ends this long after (its mass wets the surface beneath it), whatever the
// substance's lifetime: resting drops kept for the whole lifetime filled their emitter's capacity and stopped the rain.
static const float MATTER_RESTING_LIQUID_SECONDS = 1.5f;

static const uint MATTER_VOLUME_EDGE_MASK = 0xFu;
static const uint MATTER_VOLUME_AIR_COUPLING = 0x10u;
static const uint MATTER_VOLUME_SORTED = 0x20u;
static const uint MATTER_VOLUME_STEP = 0x40u;
static const uint MATTER_VOLUME_SOFT = 0x80u;
// MP6 (MatterGpu::VolumeFlags::Retire): the volume's last run; every particle ends (folding in a Fold volume).
static const uint MATTER_VOLUME_RETIRE = 0x400u;

static const uint MATTER_TIER_FULL = 0u;
static const uint MATTER_TIER_HALF = 1u;
static const uint MATTER_TIER_COAST = 2u;

static const uint MATTER_EDGE_KILL = 0u;
static const uint MATTER_EDGE_COLLIDE = 1u;
static const uint MATTER_EDGE_FOLD = 2u;
static const uint MATTER_EDGE_WRAP = 3u;

// SubstanceResponse.
static const uint MATTER_RESPONSE_BOUNCE = 0u;
static const uint MATTER_RESPONSE_SLIDE = 1u;
static const uint MATTER_RESPONSE_STICK = 2u;

// SubstanceFeature bits.
static const uint MATTER_FEATURE_PHASE_CHANGE = 1u;
static const uint MATTER_FEATURE_THERMAL = 2u;
static const uint MATTER_FEATURE_COMBUSTION = 4u;
static const uint MATTER_FEATURE_SURFACE = 8u;
static const uint MATTER_FEATURE_LIFT = 16u;
static const uint MATTER_FEATURE_LIGHT = 32u;
// MP6 (MatterGpu::SubstanceFlags::Weather): the weather volume's rain and snow rows.
static const uint MATTER_FEATURE_WEATHER = 0x10000u;

// SubstanceBlend, SubstanceSpriteShape.
static const uint MATTER_BLEND_ADDITIVE = 1u;
static const uint MATTER_SPRITE_SOFT_DISC = 0u;
static const uint MATTER_SPRITE_HARD_DISC = 1u;
static const uint MATTER_SPRITE_FLAKE = 2u;

// MatterGpuTypes.h argument buffer offsets (bytes).
static const uint MATTER_UPDATE_ARGUMENTS = 0u;
static const uint MATTER_NEXT_ARGUMENTS = 16u;
static const uint MATTER_RAY_ARGUMENTS = 32u;
static const uint MATTER_SPLASH_ARGUMENTS = 48u;
static const uint MATTER_DRAW_ARGUMENTS = 64u;
static const uint MATTER_DRAW_STRIDE = 16u;
static const uint MATTER_STATISTICS_OFFSET = MATTER_DRAW_ARGUMENTS + MATTER_MAXIMUM_VOLUMES * MATTER_DRAW_STRIDE;
static const uint MATTER_COUNTERS_OFFSET = MATTER_STATISTICS_OFFSET + MATTER_MAXIMUM_VOLUMES * MATTER_STATISTICS_WORDS * 4u;
// MP3a: the AIR source buffer's header, copied by CSMatterPost (MatterGpu::SourceStatisticsOffset).
static const uint MATTER_SOURCE_STATISTICS_OFFSET = MATTER_COUNTERS_OFFSET + 16u;
static const uint MATTER_COUNTER_RAYS = 0u;
static const uint MATTER_COUNTER_SPLASHES = 1u;
static const uint MATTER_COUNTER_SUN_SHADOWS = 2u;
// MP2: MatterGpuTypes.h blackbody table, sun shadow budget, phase classes, draw modes.
static const uint MATTER_BLACKBODY_ENTRIES = 512u;
static const float MATTER_BLACKBODY_MINIMUM = 400.0f;
static const float MATTER_BLACKBODY_MAXIMUM = 6400.0f;
static const uint MATTER_SUN_SHADOW_BUDGET = 4096u;
static const uint MATTER_PHASE_DIFFUSE_SPHERE = 0u;
static const uint MATTER_PHASE_ISOTROPIC = 1u;
static const uint MATTER_PHASE_HENYEY_GREENSTEIN = 2u;
static const uint MATTER_DRAW_LIT = 0u;
static const uint MATTER_DRAW_COUNT = 1u;
static const uint MATTER_DRAW_OVERDRAW = 2u;
static const uint MATTER_DRAW_TIER = 3u;
// MP6 (design 12.3): fold/lift activity, the collision method per particle, ember light candidates.
static const uint MATTER_DRAW_ACTIVITY = 4u;
static const uint MATTER_DRAW_COLLISION = 5u;
static const uint MATTER_DRAW_EMBERS = 6u;
static const uint MATTER_NEXT_OFFSETS = 512u;

// Air: dynamic viscosity (Pa s), gas constant (J / (kg K)), sea-level pressure (Pa), conductivity (W / (m K)).
static const float MATTER_AIR_VISCOSITY = 1.8e-5f;
static const float MATTER_AIR_GAS_CONSTANT = 287.05f;
static const float MATTER_AIR_PRESSURE = 101325.0f;
static const float MATTER_AIR_CONDUCTIVITY = 0.026f;
static const float MATTER_STEFAN_BOLTZMANN = 5.670374e-8f;
static const float MATTER_PI = 3.14159265f;
// The fade to the ambient wind over AIR's outer cells (as foliage wind).
static const float MATTER_AIR_FADE_CELLS = 4.0f;
// MatterReference.h: substeps, microphysics, combustion, clusters, droplet contacts.
static const float MATTER_COLLISION_THICKNESS = 0.1f;
// MP6 feedback 2: a resting particle wakes when the depth beneath it lies this far below its resting plane (its surface is gone).
static const float MATTER_WAKE_DROP = 0.05f;
static const uint MATTER_MAXIMUM_SUBSTEPS = 4u;
static const float MATTER_EVAPORATED_RADIUS = 1.0e-6f;
static const float MATTER_COMBUSTION_HEAT = 3.0e7f;
static const float MATTER_COMBUSTION_RETAINED = 0.15f;
static const float MATTER_BURNED_OUT = 0.8f;
static const float MATTER_SHATTER_RADIUS = 5.0e-4f;
static const float MATTER_SHATTER_SPEED = 2.5f;
// Hero particles nearer than this (m) trace rays when the depth buffer cannot see them (rain near the camera).
static const float MATTER_HERO_RAIN_DISTANCE = 15.0f;

// MatterGpuTypes.h MatterGlobalsGpu.
cbuffer MatterGlobals : register(b0)
{
    uint matterParticleA;
    uint matterParticleB;
    uint matterParticleC;
    uint matterRadiance;

    uint matterFreeStack;
    uint matterLiveA;
    uint matterLiveB;
    uint matterSorted;

    uint matterKeys;
    uint matterVolumeState;
    uint matterHistogram;
    uint matterEmitterCounts;

    uint matterArguments;
    uint matterSortBins;
    uint matterOffsets;
    uint matterDepthSnapshot;

    uint matterVolumeCount;
    uint matterSpawnThreads;
    uint matterSpawnEntries;
    uint matterParity;

    uint matterFrameSeed;
    uint matterEmitterSlots;
    uint2 matterSnapshotSize;

    float matterDeltaSeconds;
    float matterGravity;
    float matterAmbientTemperature;
    uint matterSortedCount;

    float3 matterCameraDelta;
    uint matterSnapshotValid;

    float3 matterSnapshotCamera;
    uint matterEnvironmentIrradiance;

    float3 matterCameraPosition;
    uint matterHazeVisibility;

    float3 matterSunDirectionToLight;
    float matterPixelScale;

    float3 matterSunRadiance;
    float matterHumidity;

    uint2 matterRenderSize;
    uint matterParticleD;
    uint matterRayRequests;

    float4 matterCameraRight;
    float4 matterCameraUp;

    row_major float4x4 matterSnapshotViewProjection;
    row_major float4x4 matterSnapshotInverseViewProjection;
    row_major float4x4 matterViewProjection;
    row_major float4x4 matterDrawViewProjection;

    uint matterSplashRequests;
    uint matterMaterialSnapshot;
    uint matterShatterSubstances;
    float matterTime;

    uint matterBlackbody;
    float matterEmissionScale;
    float matterStreakSeconds;
    uint matterDrawMode;

    row_major float4x4 matterPreviousViewProjection;
    float3 matterPreviousCameraOffset;
    uint matterSunShadows;

    float matterMinimumPixels;
    float matterFrameSeconds;
    uint matterPreviousValid;
    uint matterTestFlags;

    AirFieldBinding matterAir;

    // MP3a (MatterGlobalsGpu): the AIR source buffer and AIR's mist pieces (0xFFFFFFFF: none).
    uint matterAirSources;
    uint matterMistPiece0;
    uint matterMistPiece1;
    // MP3c: the enclosed air's fill light for the sprites (MatterLight.hlsl; 0: none).
    float matterIndoorFill;

    // MP4 (MatterGlobalsGpu): the surface buffer, the decal spawn queue, the accumulation volume's pool, hash, longest probe and slot
    // mask, MATTER_SURFACE_* flags and the surface temperature boxes (emitter table rows).
    uint matterSurfaces;
    uint matterDecalQueue;
    uint matterAccumulationPool;
    uint matterAccumulationHash;
    uint matterAccumulationProbe;
    uint matterAccumulationMask;
    uint matterSurfaceFlags;
    uint matterTemperatureBoxFirst;
    uint matterTemperatureBoxCount;
    // MP5 (MatterGlobalsGpu): the ember cluster buffer and the ember lights to select (0: none), the impact audio buffer (0xFFFFFFFF:
    // none).
    uint matterEmbers;
    uint matterEmberLights;
    uint matterAudio;
    // MP6 (MatterGlobalsGpu): the weather volume's shelter grid (0xFFFFFFFF: none), its first column's corner (world x, z) and column
    // size, the fall direction it was traced along and the volume's roof height (world), the volume's half extents, columns a side.
    uint matterWeatherShelter;
    float2 matterWeatherOrigin;
    float matterWeatherCell;
    float3 matterWeatherFall;
    float matterWeatherTop;
    float3 matterWeatherHalf;
    uint matterWeatherColumns;
    // AIR humidity H0 (MatterGlobalsGpu): nonzero when the haze light cache's R is over HazeLightReference (MatterLight.hlsl).
    uint matterLightCacheReference;
    // AIR humidity H2 (MatterGlobalsGpu): AIR's humidity pieces (0xFFFFFFFF: none) and the ambient air's vapour density (g/m^3).
    uint matterHumidity0;
    uint matterHumidity1;
    float matterAmbientVapor;
    // AIR humidity H3 (MatterGlobalsGpu): nonzero while AIR's surface skin condenses the air's water onto surfaces and lists it for
    // CSMatterSkinDeposit; the mist deposit candidates then leave a water substance's condensation to it.
    uint matterSkinCondense;
    uint3 matterSkinPadding;
}

struct MatterVolume
{
    float4 worldToLocal[3];
    float4 localToWorld[3];

    uint slot;
    uint base;
    uint capacity;
    uint flags;

    uint demand;
    uint sortSlot;
    float fill;
    uint volumePadding;

    float3 ambientWind;
    float importanceScale;

    float keyNear;
    float keyScale;
    float2 keyPadding;

    float3 cameraDelta;
    uint parity;

    float deltaSeconds;
    float time;
    float gustStrength;
    uint tier;
};

struct MatterSubstance
{
    float density;
    float dragFactor;
    float restitution;
    float friction;

    uint response;
    uint features;
    uint blend;
    uint spriteShape;

    float3 albedo;
    float lifetime;

    float importanceWeight;
    float drawScale;
    float colorVariance;
    float liftThreshold;

    uint shape;
    float specificHeat;
    float emissivity;
    float meltingPoint;

    float latentHeatFusion;
    float latentHeatVaporization;
    float ignitionTemperature;
    float burnRate;

    uint frozenRow;
    uint meltedRow;
    uint productRow;
    uint liquid;

    float boilingPoint;
    uint streak;
    uint phase;
    float phaseG;

    uint spriteTexture;
    uint atlasColumns;
    uint atlasRows;
    uint lens;

    float readability;
    // MP3a (MatterSubstanceGpu): aerosol folding and glint motes.
    float aerosolRadius;
    float foldDensityPerKg;
    uint glintRow;

    float3 foldColor;
    uint glint;

    // MP4 (MatterSubstanceGpu): the deposit channel (1 grime .. 6 ice; 0 none) and amount per kg/m^2, the impact mark's template and size.
    uint depositChannel;
    float depositPerKg;
    uint markTemplate;
    float markSize;

    // MP6 feedback 2 (MatterSubstanceGpu): the background contrast aid (0: physical).
    float backgroundContrast;
    // MP6 feedback 3: the glow multiplier (1: physical).
    float glowGain;
    uint2 reserved;
};

struct MatterSpawn
{
    float4 origin;
    float4 axisX;
    float4 axisY;
    float4 axisZ;
    float4 direction;

    float speedMinimum;
    float speedMaximum;
    float radius;
    uint shape;

    float temperatureMinimum;
    float temperatureMaximum;
    float radiusMinimum;
    float radiusMaximum;

    uint firstThread;
    uint count;
    uint substance;
    uint volume;

    uint emitterSlot;
    uint capacity;
    uint seed;
    uint multiplicity;

    // MP3c (MD22): the aerosol folds' quantity scale (1: physical).
    float aerosolMassScale;
    // MP3: an Unfold entry's threshold (MP6 feedback: an emitter entry's cloud density limit, 0 none), MATTER_SPAWN_* flags. MP4: a mist deposit entry's cells per candidate.
    float unfoldThreshold;
    uint spawnFlags;
    float candidateWeight;
};

static const uint MATTER_SPAWN_UNFOLD = 1u;
static const uint MATTER_SPAWN_PARCELS = 2u;
static const uint MATTER_SPAWN_LIFT = 4u;
static const uint MATTER_SPAWN_MIST_DEPOSIT = 8u;
// MP6 (MatterSpawnFlags): the weather volume's rain or snow (Prime: anywhere in the volume), a restored saved particle.
static const uint MATTER_SPAWN_WEATHER = 16u;
static const uint MATTER_SPAWN_PRIME = 32u;
static const uint MATTER_SPAWN_RESTORE = 64u;
// MP6 feedback 3 (MatterSpawnFlags::EvictOldest): an Evict oldest at cap emitter's entry.
static const uint MATTER_SPAWN_EVICT_OLDEST = 128u;
// MatterReference::Precipitation, WeatherNearRange, WeatherSlideRange.
static const uint MATTER_PRECIPITATION_RAIN = 1u;
static const uint MATTER_PRECIPITATION_SNOW = 2u;
static const float MATTER_WEATHER_SLIDE_RANGE = 6.0f;
// A drop this far (m) below its column's cover height is under it (a visible roof's own collision splashes it first).
static const float MATTER_WEATHER_COVER_MARGIN = 0.15f;

// MP3: MatterEmitterParamsGpu (one row per emitter slot).
struct MatterEmitterParams
{
    float3 origin;
    float airHeating;
    float foldDistance;
    float fadeDistance;
    float parcelFoldSpeed;
    uint flags;
    float heatExtent;
    float3 paramsPadding;
};

static const uint MATTER_EMITTER_TWO_WAY = 1u;
// MP6 feedback 3 (MatterEmitterParamFlags::EvictOldest).
static const uint MATTER_EMITTER_EVICT_OLDEST = 2u;

// MP6 feedback 3: the emitter counts buffer, a plane of MATTER_MAXIMUM_EMITTERS words each (MatterGpu::EmitterWords).
// The live count (recounted every frame by the update and the emit).
static const uint MATTER_EMITTER_LIVE = 0u;
// Spawns an Evict oldest at cap emitter's cap refused this frame (the emit).
static const uint MATTER_EMITTER_REFUSED = 1u;
// Last frame's refusals and live count, copied by CSMatterArgs: what this frame's update evicts.
static const uint MATTER_EMITTER_LAST_REFUSED = 2u;
static const uint MATTER_EMITTER_LAST_LIVE = 3u;
// The oldest age (float bits) this frame's update saw of an Evict oldest emitter, and last frame's.
static const uint MATTER_EMITTER_OLDEST = 4u;
static const uint MATTER_EMITTER_LAST_OLDEST = 5u;
// Spawns an Evict oldest emitter tried this frame (the emit), and last frame's: after refusals, its update makes room for as many,
// so the next frame's spawns all fit (making room only for the refused ones would leave half of each frame's spawns refused).
static const uint MATTER_EMITTER_TRIED = 6u;
static const uint MATTER_EMITTER_LAST_TRIED = 7u;

uint MatterEmitterWordAddress(uint word, uint emitterSlot)
{
    return (word * MATTER_MAXIMUM_EMITTERS + emitterSlot) * 4u;
}

StructuredBuffer<MatterVolume> matterVolumes : register(t0);
StructuredBuffer<MatterSubstance> matterSubstances : register(t1);

// One particle, unpacked. Layout (16 B each in A, B, C; 8 B in D):
//   A: position (camera-relative to the camera the volume last ran with), substance 8 | phase 8 | volume slot 16
//   B: velocity x | y (half), velocity z | importance (half), aux (f32: freeze timer, melted or burned share), slide normal
//      (octahedral 8 + 8) | multiplicity 16
//   C: emitter slot 16 | flags 16, seed 16, age (f32), temperature (f32)
//   D: radius (m), mass (kg) — full floats: evaporation's per-frame steps are far below half precision
struct MatterParticle
{
    float3 position;
    uint substance;
    uint phase;
    uint volumeSlot;
    float3 velocity;
    float importance;
    float aux;
    uint slideNormal;
    uint multiplicity;
    uint emitterSlot;
    uint flags;
    uint seed;
    float age;
    float temperature;
    float radius;
    float mass;
};

uint MatterPackHalves(float low, float high)
{
    return f32tof16(low) | (f32tof16(high) << 16u);
}

MatterParticle MatterLoad(uint index)
{
    RWByteAddressBuffer a = ResourceDescriptorHeap[matterParticleA];
    RWByteAddressBuffer b = ResourceDescriptorHeap[matterParticleB];
    RWByteAddressBuffer c = ResourceDescriptorHeap[matterParticleC];
    RWByteAddressBuffer d = ResourceDescriptorHeap[matterParticleD];
    const float4 valueA = asfloat(a.Load4(index * 16u));
    const uint4 valueB = b.Load4(index * 16u);
    const uint4 valueC = c.Load4(index * 16u);
    const float2 valueD = asfloat(d.Load2(index * 8u));
    const uint packed = asuint(valueA.w);
    MatterParticle particle;
    particle.position = valueA.xyz;
    particle.substance = packed & 0xFFu;
    particle.phase = (packed >> 8u) & 0xFFu;
    particle.volumeSlot = packed >> 16u;
    particle.velocity = float3(f16tof32(valueB.x), f16tof32(valueB.x >> 16u), f16tof32(valueB.y));
    particle.importance = f16tof32(valueB.y >> 16u);
    particle.aux = asfloat(valueB.z);
    particle.slideNormal = valueB.w & 0xFFFFu;
    particle.multiplicity = max(valueB.w >> 16u, 1u);
    particle.emitterSlot = valueC.x & 0xFFFFu;
    particle.flags = valueC.x >> 16u;
    particle.seed = valueC.y & 0xFFFFu;
    particle.age = asfloat(valueC.z);
    particle.temperature = asfloat(valueC.w);
    particle.radius = valueD.x;
    particle.mass = valueD.y;
    return particle;
}

void MatterStore(uint index, MatterParticle particle)
{
    RWByteAddressBuffer a = ResourceDescriptorHeap[matterParticleA];
    RWByteAddressBuffer b = ResourceDescriptorHeap[matterParticleB];
    RWByteAddressBuffer c = ResourceDescriptorHeap[matterParticleC];
    RWByteAddressBuffer d = ResourceDescriptorHeap[matterParticleD];
    const uint packed = (particle.substance & 0xFFu) | ((particle.phase & 0xFFu) << 8u) | (particle.volumeSlot << 16u);
    a.Store4(index * 16u, uint4(asuint(particle.position), packed));
    b.Store4(index * 16u, uint4(MatterPackHalves(particle.velocity.x, particle.velocity.y),
        MatterPackHalves(particle.velocity.z, particle.importance), asuint(particle.aux),
        (particle.slideNormal & 0xFFFFu) | (min(particle.multiplicity, 0xFFFFu) << 16u)));
    c.Store4(index * 16u, uint4((particle.emitterSlot & 0xFFFFu) | (particle.flags << 16u), particle.seed & 0xFFFFu,
        asuint(particle.age), asuint(particle.temperature)));
    d.Store2(index * 8u, asuint(float2(particle.radius, particle.mass)));
}

// Only the position (a particle that follows the camera on a frame its volume does not simulate).
void MatterStorePosition(uint index, float3 position)
{
    RWByteAddressBuffer a = ResourceDescriptorHeap[matterParticleA];
    a.Store3(index * 16u, asuint(position));
}

// A unit normal in 16 bits (octahedral, 8 + 8) and back.
uint MatterPackNormal(float3 normal)
{
    float2 p = normal.xy / max(abs(normal.x) + abs(normal.y) + abs(normal.z), 1.0e-8f);

    if(normal.z < 0.0f)
    {
        p = (1.0f - abs(p.yx)) * float2(p.x >= 0.0f ? 1.0f : -1.0f, p.y >= 0.0f ? 1.0f : -1.0f);
    }

    const uint2 q = uint2(round(saturate(p * 0.5f + 0.5f) * 255.0f));
    return q.x | (q.y << 8u);
}

float3 MatterUnpackNormal(uint packed)
{
    const float2 p = float2(packed & 0xFFu, (packed >> 8u) & 0xFFu) / 255.0f * 2.0f - 1.0f;
    float3 normal = float3(p, 1.0f - abs(p.x) - abs(p.y));

    if(normal.z < 0.0f)
    {
        normal.xy = (1.0f - abs(normal.yx)) * float2(normal.x >= 0.0f ? 1.0f : -1.0f, normal.y >= 0.0f ? 1.0f : -1.0f);
    }

    return normalize(normal);
}

// A 32-bit integer hash (PCG output permutation) and a uniform number in [0, 1) from it.
uint MatterHash(uint value)
{
    const uint state = value * 747796405u + 2891336453u;
    const uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

float MatterUniform(uint value)
{
    return float(MatterHash(value) >> 8u) * (1.0f / 16777216.0f);
}

// MP6 (design §11): a weather drop stands for many real drops (its multiplicity carries their mass and sound) but is drawn and ranked
// as one drop, or as a 4-cluster beyond the near range (MATTER_FLAG_CLUSTER).
uint MatterVisualMultiplicity(MatterParticle particle, uint features)
{
    if((features & MATTER_FEATURE_WEATHER) != 0u)
    {
        return (particle.flags & MATTER_FLAG_CLUSTER) != 0u ? 4u : 1u;
    }

    return particle.multiplicity;
}

// MP6: the weather shelter grid's cover height (world) for a drop at this world position, falling along the direction the grid was
// traced: the column its path entered the volume's roof through. -1e30 without a grid or outside it (no cover known).
float MatterWeatherCoverHeight(float3 world)
{
    if(matterWeatherShelter == 0xFFFFFFFFu || matterWeatherColumns == 0u || matterWeatherFall.y > -1.0e-3f)
    {
        return -1.0e30f;
    }

    // Back along the fall direction to the roof: world = roof point + s x fall, s = (world.y - roof) / fall.y.
    const float s = max((world.y - matterWeatherTop) / matterWeatherFall.y, 0.0f);
    const float2 roof = world.xz - s * matterWeatherFall.xz;
    const int2 column = int2(floor((roof - matterWeatherOrigin) / matterWeatherCell));

    if(any(column < 0) || any(column >= int(matterWeatherColumns)))
    {
        return -1.0e30f;
    }

    RWByteAddressBuffer shelter = ResourceDescriptorHeap[matterWeatherShelter];
    return asfloat(shelter.Load((uint(column.y) * matterWeatherColumns + uint(column.x)) * 4u));
}

// MP6 (MatterReference::RainTerminalSpeed, SnowTerminalSpeed): the fall speed of a drop or flake of this diameter (m).
float MatterPrecipitationSpeed(uint kind, float diameter, float wetness)
{
    const float millimetres = max(diameter * 1000.0f, 0.01f);

    if(kind == MATTER_PRECIPITATION_SNOW)
    {
        const float dry = 0.8f * pow(millimetres, 0.16f);
        const float wet = 1.7f * pow(millimetres, 0.2f);
        return lerp(dry, wet, saturate(wetness));
    }

    return max(9.65f - 10.3f * exp(-0.6f * millimetres), 0.0f);
}

// MP3a (MD21): the AIR source buffer (MatterReference::AerosolSource*): a 16-byte header (touched cells this frame, folds dropped
// for a full table, cells AIR found outside its window, their quantity as float; the last two cumulative), then AerosolSourceSlots
// entries of 48 bytes, an open-addressed table keyed by the absolute AIR cell:
//   +0 the cell's key (0 when empty); +4 MP3's momentum (N s, world xyz: two-way particles' drag reaction);
//   +16 float4 (color x q, q): mist (folds; negative from unfolds); +32 heating (target K x weight, weight); +40 heat (J); +44 free.
// Emit, update and post add to it; AirMist.hlsl CSMistSource applies and empties it.
static const uint MATTER_SOURCE_CELLS = 4096u;
static const uint MATTER_SOURCE_SLOTS = 8192u;
static const uint MATTER_SOURCE_PROBES = 16u;
static const uint MATTER_SOURCE_HEADER = 16u;
// AIR humidity H2: 64 bytes; +48 water vapour and +52 liquid water (grams, MatterSourceAddWater).
static const uint MATTER_SOURCE_STRIDE = 64u;
// Glint motes (MatterReference::Glint*).
static const float MATTER_GLINT_RANGE = 10.0f;
static const float MATTER_GLINT_DENSITY_SCALE = 0.5f;
static const float MATTER_GLINT_SHADE_FLOOR = 0.25f;
static const float MATTER_GLINT_FADE_IN = 0.2f;
static const float MATTER_GLINT_FADE_OUT = 0.4f;

uint MatterSourceKey(int3 cell)
{
    return (uint(cell.x) & 1023u) | ((uint(cell.y) & 1023u) << 10u) | ((uint(cell.z) & 1023u) << 20u) | (1u << 30u);
}

// MP6 feedback 2: the source key's bit 31 asks for a split cell's second fluid piece (AIR's piece 1: the far side of a solid thinner
// than the cell, such as under a shelf's top). AirMist.hlsl CSMistSource applies the entry there.
static const uint MATTER_SOURCE_PIECE1 = 0x80000000u;

uint MatterAirPieceAt(float3 world);

// The key of the cell and fluid piece holding a world point.
uint MatterSourceKeyAt(float3 world)
{
    return MatterSourceKey(int3(floor(world * matterAir.inverseCellSize))) | (MatterAirPieceAt(world) == 1u ? MATTER_SOURCE_PIECE1 : 0u);
}

// A float add by compare-and-swap (bounded: a sum that loses 64 races in a row is dropped).
void MatterAtomicAddFloat(RWByteAddressBuffer buffer, uint address, float value)
{
    uint expected = buffer.Load(address);

    for(uint attempt = 0u; attempt < 64u; ++attempt)
    {
        uint original;
        buffer.InterlockedCompareExchange(address, expected, asuint(asfloat(expected) + value), original);

        if(original == expected)
        {
            return;
        }

        expected = original;
    }
}

// The cell's entry address, claiming one if the cell has none (at most MATTER_SOURCE_CELLS a frame); 0 when the table is full
// (counted as dropped).
uint MatterSourceEntry(RWByteAddressBuffer sources, uint key)
{
    uint slot = MatterHash(key) & (MATTER_SOURCE_SLOTS - 1u);
    const bool claims = sources.Load(0u) < MATTER_SOURCE_CELLS;

    for(uint probe = 0u; probe < MATTER_SOURCE_PROBES; ++probe)
    {
        const uint address = MATTER_SOURCE_HEADER + slot * MATTER_SOURCE_STRIDE;
        uint previous = sources.Load(address);

        if(previous == 0u && claims)
        {
            sources.InterlockedCompareExchange(address, 0u, key, previous);

            if(previous == 0u)
            {
                sources.InterlockedAdd(0u, 1u);
                previous = key;
            }
        }

        if(previous == key)
        {
            return address;
        }

        if(previous == 0u)
        {
            break;
        }

        slot = (slot + 1u) & (MATTER_SOURCE_SLOTS - 1u);
    }

    sources.InterlockedAdd(4u, 1u);
    return 0u;
}

// Adds (color x q, q) of mist to the cell's entry.
void MatterSourceAdd(RWByteAddressBuffer sources, uint key, float4 value)
{
    const uint address = MatterSourceEntry(sources, key);

    if(address != 0u)
    {
        MatterAtomicAddFloat(sources, address + 16u, value.x);
        MatterAtomicAddFloat(sources, address + 20u, value.y);
        MatterAtomicAddFloat(sources, address + 24u, value.z);
        MatterAtomicAddFloat(sources, address + 28u, value.w);
    }
}

// MP3 (design 6.7): two-way particles' momentum (N s) and heat (J) for the cell.
void MatterSourceAddCoupling(RWByteAddressBuffer sources, uint key, float3 momentum, float heat)
{
    const uint address = MatterSourceEntry(sources, key);

    if(address != 0u)
    {
        MatterAtomicAddFloat(sources, address + 4u, momentum.x);
        MatterAtomicAddFloat(sources, address + 8u, momentum.y);
        MatterAtomicAddFloat(sources, address + 12u, momentum.z);

        if(heat != 0.0f)
        {
            MatterAtomicAddFloat(sources, address + 40u, heat);
        }
    }
}

// MP3: an emitter's air heating: the cell's air approaches `target` kelvin above the surrounding air (weighted mean of the emitters).
void MatterSourceAddHeating(RWByteAddressBuffer sources, uint key, float target, float weight)
{
    const uint address = MatterSourceEntry(sources, key);

    if(address != 0u)
    {
        MatterAtomicAddFloat(sources, address + 32u, target * weight);
        MatterAtomicAddFloat(sources, address + 36u, weight);
    }
}

// AIR humidity H2: grams of water vapour (evaporated droplets) and liquid water (folded droplets; negative: an unfold) for the cell.
void MatterSourceAddWater(RWByteAddressBuffer sources, uint key, float vapor, float liquid)
{
    const uint address = MatterSourceEntry(sources, key);

    if(address != 0u)
    {
        if(vapor != 0.0f)
        {
            MatterAtomicAddFloat(sources, address + 48u, vapor);
        }

        if(liquid != 0.0f)
        {
            MatterAtomicAddFloat(sources, address + 52u, liquid);
        }
    }
}

// Mist with the wave's adds to one cell merged (one emitter's or one volume's folds mostly share a cell).
void MatterSourceAddMerged(RWByteAddressBuffer sources, uint key, float4 value)
{
    if(WaveActiveAllEqual(key))
    {
        const float4 total = WaveActiveSum(value);

        if(WaveIsFirstLane())
        {
            MatterSourceAdd(sources, key, total);
        }
    }
    else
    {
        MatterSourceAdd(sources, key, value);
    }
}

// A glint's lifetime (1-3 s for the default 2 s: the substance's times 0.5-1.5 by its seed) and its fade in and out.
float MatterGlintLifetime(uint seed, float lifetime)
{
    return lifetime * (0.5f + MatterUniform(seed * 0x85EBCA6Bu + 5u));
}

float MatterGlintFade(uint seed, float lifetime, float age)
{
    const float span = MatterGlintLifetime(seed, lifetime);
    return saturate(age / MATTER_GLINT_FADE_IN) * saturate((span - age) / MATTER_GLINT_FADE_OUT);
}

// The AIR mist density at a world point (the larger piece's), 0 outside the window or without mist.
float MatterMistDensityAt(float3 world)
{
    if(matterMistPiece0 == 0xFFFFFFFFu || matterAir.valid == 0u)
    {
        return 0.0f;
    }

    const int3 cell = int3(floor(world * matterAir.inverseCellSize));

    if(!AirContains(matterAir, cell))
    {
        return 0.0f;
    }

    // MP6 feedback 2: the piece holding the point (before, the denser of the two: a split cell's other side sized the fold limit, the
    // unfolds and the settles).
    const uint address = AirVelocityAddress(matterAir, AirSlotOf(matterAir, cell));
    ByteAddressBuffer mist = ResourceDescriptorHeap[NonUniformResourceIndex(MatterAirPieceAt(world) == 1u ? matterMistPiece1 :
        matterMistPiece0)];
    return asfloat(mist.Load(address + 12u));
}

// AIR humidity H2: a water substance (Matter's droplets: liquid, phase change, a heat of vaporization) whose mist is AIR's liquid water
// while AIR carries humidity: its folds, unfolds and condensation move grams of liquid water instead of mist, and its droplets'
// evaporation becomes vapour.
bool MatterWaterInAir(MatterSubstance substance)
{
    return matterHumidity0 != 0xFFFFFFFFu && matterAir.valid != 0u && substance.liquid != 0u &&
        (substance.features & MATTER_FEATURE_PHASE_CHANGE) != 0u && substance.latentHeatVaporization > 0.0f &&
        substance.foldDensityPerKg > 0.0f;
}

// AIR's humidity (excess vapour, liquid water; g/m^3) in the piece holding a world point; zero outside the window or without it.
float2 MatterHumidityAt(float3 world)
{
    if(matterHumidity0 == 0xFFFFFFFFu || matterAir.valid == 0u)
    {
        return float2(0.0f, 0.0f);
    }

    const int3 cell = int3(floor(world * matterAir.inverseCellSize));

    if(!AirContains(matterAir, cell))
    {
        return float2(0.0f, 0.0f);
    }

    const uint address = AirHumidityAddress(AirVelocityAddress(matterAir, AirSlotOf(matterAir, cell)));
    ByteAddressBuffer words = ResourceDescriptorHeap[NonUniformResourceIndex(MatterAirPieceAt(world) == 1u ? matterHumidity1 :
        matterHumidity0)];
    return AirHumidityUnpack(words.Load(address));
}

// The substance's mist density at a world point in its own units (mass x foldDensityPerKg per m^3): a water substance's from AIR's
// liquid water while AIR carries humidity, any other's (or without humidity) the mist's.
float MatterAirDensityAt(float3 world, MatterSubstance substance)
{
    return MatterWaterInAir(substance) ? max(MatterHumidityAt(world).y, 0.0f) * 1.0e-3f * substance.foldDensityPerKg :
        MatterMistDensityAt(world);
}

// Adds (negative: takes) `quantity` of the substance's mist (its units) at a source key: liquid water for a water substance while AIR
// carries humidity, else mist in its fold color. `merged`: MatterSourceAddMerged (a wave's adds to one cell at once).
void MatterAirAdd(RWByteAddressBuffer sources, uint key, MatterSubstance substance, float quantity, bool merged)
{
    if(MatterWaterInAir(substance))
    {
        MatterSourceAddWater(sources, key, 0.0f, quantity / substance.foldDensityPerKg * 1.0e3f);
    }
    else if(merged)
    {
        MatterSourceAddMerged(sources, key, float4(substance.foldColor * quantity, quantity));
    }
    else
    {
        MatterSourceAdd(sources, key, float4(substance.foldColor * quantity, quantity));
    }
}

// ---- MP4 surfaces (design §9, MD16, MD17; MatterGpu::Surface) ----
//
// Deposits only write amounts: a particle's mass reaching a surface adds to its 6.25 cm accumulation voxel's entry in the frame's
// deposit hash; the merge pass (CSMatterSurfaceMerge) turns each touched voxel into one splat record; the CPU reads the records back
// a frame or two later and hands them to the accumulation store, which stays authoritative (the decal and accumulation contract does
// all surface shading). Lifts and beads write erase records for the mass they take. Canvas dabs (sliding drop trails, deposits on
// glass) go to paint canvases instead. Nothing changes surfaces unless MATTER_SURFACE_LIVE is set (Play and packaged games).
static const uint MATTER_SURFACE_HEADER = 64u;
static const uint MATTER_SURFACE_DEPOSIT_SLOTS = 8192u;
static const uint MATTER_SURFACE_DEPOSIT_STRIDE = 48u;
static const uint MATTER_SURFACE_MARK_SLOTS = 1024u;
static const uint MATTER_SURFACE_MARK_STRIDE = 8u;
static const uint MATTER_SURFACE_RECORD_CAPACITY = 16384u;
static const uint MATTER_SURFACE_RECORD_STRIDE = 32u;
static const uint MATTER_SURFACE_MARK_COUNTERS = MATTER_SURFACE_HEADER;
static const uint MATTER_SURFACE_DEPOSITS = MATTER_SURFACE_MARK_COUNTERS + MATTER_MAXIMUM_EMITTERS * 4u;
static const uint MATTER_SURFACE_MARKS = MATTER_SURFACE_DEPOSITS + MATTER_SURFACE_DEPOSIT_SLOTS * MATTER_SURFACE_DEPOSIT_STRIDE;
static const uint MATTER_SURFACE_RECORDS = MATTER_SURFACE_MARKS + MATTER_SURFACE_MARK_SLOTS * MATTER_SURFACE_MARK_STRIDE;
static const uint MATTER_SURFACE_CLEAR_WORDS = MATTER_SURFACE_RECORDS / 4u;
static const uint MATTER_SURFACE_PROBES = 16u;
// Header words (MatterGpu::Surface).
static const uint MATTER_SURFACE_WORD_RECORDS = 0u;
static const uint MATTER_SURFACE_WORD_RECORDS_DROPPED = 1u;
static const uint MATTER_SURFACE_WORD_DEPOSITS = 2u;
static const uint MATTER_SURFACE_WORD_MARKS = 3u;
static const uint MATTER_SURFACE_WORD_MARKS_SKIPPED = 4u;
static const uint MATTER_SURFACE_WORD_LIFTED = 5u;
static const uint MATTER_SURFACE_WORD_CONDENSED = 6u;
static const uint MATTER_SURFACE_WORD_BEADS = 7u;
static const uint MATTER_SURFACE_WORD_CANVAS_DABS = 8u;
static const uint MATTER_SURFACE_WORD_SETTLED = 9u;
static const uint MATTER_SURFACE_WORD_DEPOSITS_DROPPED = 10u;
// AIR humidity H4: AIR surface skin drying entries that took wetness (CSMatterSkinDeposit).
static const uint MATTER_SURFACE_WORD_DRIED = 11u;
static const uint MATTER_SURFACE_LIVE = 1u;
// MatterSurfaceRecord: hardness in the low byte, the splat mode above it, the canvas bit.
static const uint MATTER_RECORD_MODE_SHIFT = 8u;
static const uint MATTER_RECORD_CANVAS = 1u << 16u;
// SubstanceDepositChannel values: grime 1 .. ice 6 (amount slots 0-3 the dry page RGBA, 4-5 the snow page RG).
static const uint MATTER_CHANNEL_DUST = 3u;
static const uint MATTER_CHANNEL_WET = 4u;
static const uint MATTER_CHANNEL_SNOW = 5u;
// Dust and snow settle: a voxel stops taking them at this many bytes (design §9: "MAX up to a ceiling").
static const float MATTER_DUST_CEILING = 153.0f;
static const float MATTER_SNOW_CEILING = 255.0f;
// Marks: per emitter per frame, merged within one cell of this size, and only for impacts at least this fast (m/s into the surface)
// unless the particle comes to rest.
static const uint MATTER_MARKS_PER_EMITTER = 2u;
static const float MATTER_MARK_MERGE_CELL = 0.1f;
static const float MATTER_MARK_IMPACT_SPEED = 1.0f;
// Sliding drops leave this share of their mass a second as a trail on a canvas (MD16).
static const float MATTER_TRAIL_RATE = 0.1f;
// MD21 / MD17 (MatterReference::MistSettleRate ..): the share of a floor cell's mist that settles a second; condensation's share a
// second per kelvin the surface is colder than the air (at most 20 K counted); a wall or overhang beads a drop from this much
// wetness (bytes: 102 = 0.8 of the 0-2 scale) and at most this many drops a frame.
static const float MATTER_MIST_SETTLE_RATE = 0.002f;
static const float MATTER_CONDENSE_RATE = 0.02f;
static const uint MATTER_BEAD_BYTES = 102u;
static const uint MATTER_BEADS_PER_FRAME = 256u;

bool MatterSurfacesLive()
{
    return matterSurfaces != 0xFFFFFFFFu && (matterSurfaceFlags & MATTER_SURFACE_LIVE) != 0u;
}

int3 MatterVoxelOf(float3 world)
{
    return int3(floor(world / ACCUMULATION_VOXEL_SIZE));
}

float3 MatterVoxelCentre(int3 voxel)
{
    return (float3(voxel) + 0.5f) * ACCUMULATION_VOXEL_SIZE;
}

// Octahedral snorm16 x 2 (MatterSurfaceRecordGpu::normal).
uint MatterPackRecordNormal(float3 normal)
{
    float3 n = normal / max(abs(normal.x) + abs(normal.y) + abs(normal.z), 1.0e-6f);
    float2 p = n.xy;

    if(n.z < 0.0f)
    {
        p = (1.0f - abs(n.yx)) * float2(n.x >= 0.0f ? 1.0f : -1.0f, n.y >= 0.0f ? 1.0f : -1.0f);
    }

    const int2 q = int2(round(clamp(p, -1.0f, 1.0f) * 32767.0f));
    return (uint(q.x) & 0xFFFFu) | (uint(q.y) << 16u);
}

// A record for the CPU (false past the ring's capacity, counted).
bool MatterSurfaceAppend(float3 world, float radius, uint dry, uint snow, uint normal, uint control)
{
    RWByteAddressBuffer surfaces = ResourceDescriptorHeap[matterSurfaces];
    uint slot;
    surfaces.InterlockedAdd(MATTER_SURFACE_WORD_RECORDS * 4u, 1u, slot);

    if(slot >= MATTER_SURFACE_RECORD_CAPACITY)
    {
        surfaces.InterlockedAdd(MATTER_SURFACE_WORD_RECORDS_DROPPED * 4u, 1u);
        return false;
    }

    const uint address = MATTER_SURFACE_RECORDS + slot * MATTER_SURFACE_RECORD_STRIDE;
    surfaces.Store4(address, uint4(asuint(world), asuint(radius)));
    surfaces.Store4(address + 16u, uint4(dry, snow, normal, control));
    return true;
}

// One channel's byte amount, packed where the records and pages keep it: slots 0-3 into dry, 4-5 into snow.
void MatterPackChannel(uint channel, uint bytes, inout uint dry, inout uint snow)
{
    const uint slot = channel - 1u;
    const uint value = min(bytes, 255u);

    if(slot < 4u)
    {
        dry |= value << (slot * 8u);
    }
    else
    {
        snow |= value << ((slot - 4u) * 8u);
    }
}

// The voxel's entry in the frame's deposit hash, claimed if it has none (0 when the table is full: counted). An entry: a 32-bit tag of
// the voxel (claimed by compare-and-swap; 0 empty), its coordinate (written by the claimant), and six channel sums in 1/256 bytes.
uint MatterDepositEntry(RWByteAddressBuffer surfaces, int3 voxel)
{
    const uint tag = MatterHash(uint(voxel.x) * 73856093u ^ MatterHash(uint(voxel.y) * 19349663u ^ MatterHash(uint(voxel.z) * 83492791u))) |
        1u;
    uint slot = tag & (MATTER_SURFACE_DEPOSIT_SLOTS - 1u);

    for(uint probe = 0u; probe < MATTER_SURFACE_PROBES; ++probe)
    {
        const uint address = MATTER_SURFACE_DEPOSITS + slot * MATTER_SURFACE_DEPOSIT_STRIDE;
        uint previous;
        surfaces.InterlockedCompareExchange(address, 0u, tag, previous);

        if(previous == 0u)
        {
            surfaces.Store3(address + 4u, asuint(voxel));
            return address;
        }

        if(previous == tag)
        {
            return address;
        }

        slot = (slot + 1u) & (MATTER_SURFACE_DEPOSIT_SLOTS - 1u);
    }

    surfaces.InterlockedAdd(MATTER_SURFACE_WORD_DEPOSITS_DROPPED * 4u, 1u);
    return 0u;
}

// Adds `bytes` (fractional) of a channel to the voxel holding a world surface point (rounded at random to 1/256 byte, so the
// expected amount is kept however small each deposit is).
void MatterDepositBytes(float3 world, uint channel, float bytes, uint seed)
{
    if(!MatterSurfacesLive() || channel == 0u || channel > 6u || !(bytes > 0.0f))
    {
        return;
    }

    RWByteAddressBuffer surfaces = ResourceDescriptorHeap[matterSurfaces];
    const uint address = MatterDepositEntry(surfaces, MatterVoxelOf(world));

    if(address == 0u)
    {
        return;
    }

    const uint amount = uint(min(bytes, 65535.0f) * 256.0f + MatterUniform(seed));

    if(amount != 0u)
    {
        surfaces.InterlockedAdd(address + 16u + (channel - 1u) * 4u, amount);
    }

    surfaces.InterlockedAdd(MATTER_SURFACE_WORD_DEPOSITS * 4u, 1u);
}

// MP4 (design §9): `mass` kg of the substance reaching a world surface point becomes its deposit: depositPerKg x mass over the voxel's
// face area, a fraction of the channel's full scale.
void MatterDeposit(float3 world, MatterSubstance substance, float mass, uint seed)
{
    if(substance.depositChannel == 0u || substance.depositPerKg <= 0.0f || !(mass > 0.0f))
    {
        return;
    }

    MatterDepositBytes(world, substance.depositChannel,
        255.0f * substance.depositPerKg * mass / (ACCUMULATION_VOXEL_SIZE * ACCUMULATION_VOXEL_SIZE), seed);
}

// MP4 (MD16): a dab on a paint canvas (2 mm or more across), for surfaces the volume's 6.25 cm voxels cannot hold (glass, sliding
// drops' trails).
void MatterCanvasDab(float3 world, float3 normal, float radius, MatterSubstance substance, float mass, uint seed)
{
    if(!MatterSurfacesLive() || substance.depositChannel == 0u || substance.depositChannel > 6u || substance.depositPerKg <= 0.0f ||
        !(mass > 0.0f))
    {
        return;
    }

    const float dabRadius = max(radius, 0.002f);
    const float bytes = 255.0f * substance.depositPerKg * mass / (MATTER_PI * dabRadius * dabRadius);
    const uint amount = uint(min(bytes, 255.0f) + MatterUniform(seed));

    if(amount == 0u)
    {
        return;
    }

    uint dry = 0u;
    uint snow = 0u;
    MatterPackChannel(substance.depositChannel, amount, dry, snow);

    if(MatterSurfaceAppend(world, dabRadius, dry, snow, MatterPackRecordNormal(normal),
        128u | (ACCUMULATION_MODE_ADD << MATTER_RECORD_MODE_SHIFT) | MATTER_RECORD_CANVAS))
    {
        RWByteAddressBuffer surfaces = ResourceDescriptorHeap[matterSurfaces];
        surfaces.InterlockedAdd(MATTER_SURFACE_WORD_CANVAS_DABS * 4u, 1u);
    }
}

// An erase record taking `bytes` of a channel from one voxel (a lift or a bead took that mass).
void MatterSurfaceErase(int3 voxel, uint channel, uint bytes)
{
    if(bytes == 0u || channel == 0u || channel > 6u)
    {
        return;
    }

    uint dry = 0u;
    uint snow = 0u;
    MatterPackChannel(channel, bytes, dry, snow);
    MatterSurfaceAppend(MatterVoxelCentre(voxel), ACCUMULATION_VOXEL_SIZE, dry, snow, 0u, 255u | (ACCUMULATION_MODE_ERASE << MATTER_RECORD_MODE_SHIFT));
}

// One voxel's amounts in bytes from the GPU pool (channel order grime .. ice); false where no brick is resident. The pool lags the
// CPU store by the readback (a frame or two).
bool MatterVoxelAmounts(int3 voxel, out uint dry, out uint snow)
{
    dry = 0u;
    snow = 0u;

    if(matterAccumulationPool == 0xFFFFFFFFu || matterAccumulationHash == 0xFFFFFFFFu)
    {
        return false;
    }

    AccumulationVolume volume;
    volume.poolIndex = matterAccumulationPool;
    volume.hashIndex = matterAccumulationHash;
    volume.maximumProbe = matterAccumulationProbe;
    volume.hashMask = matterAccumulationMask;
    GPUAccumulationBrick brick;

    if(!AccumulationFindBrick(volume, voxel >> int(ACCUMULATION_BRICK_VOXELS_LOG2), brick))
    {
        return false;
    }

    const uint3 local = uint3(voxel & int(ACCUMULATION_BRICK_VOXELS - 1u));
    const uint index = local.x + ACCUMULATION_BRICK_VOXELS * (local.y + ACCUMULATION_BRICK_VOXELS * local.z);
    ByteAddressBuffer pool = ResourceDescriptorHeap[matterAccumulationPool];
    dry = pool.Load(brick.drySlot * ACCUMULATION_PAGE_BYTES + index * 4u);

    if(brick.snowSlot != ACCUMULATION_SLOT_NONE)
    {
        snow = pool.Load(brick.snowSlot * ACCUMULATION_PAGE_BYTES + index * 4u);
    }

    return true;
}

uint MatterChannelBytes(uint channel, uint dry, uint snow)
{
    const uint slot = channel - 1u;
    return slot < 4u ? (dry >> (slot * 8u)) & 0xFFu : (snow >> ((slot - 4u) * 8u)) & 0xFFu;
}

// MP4: an impact mark (the substance's decal template), at most MATTER_MARKS_PER_EMITTER per emitter a frame and one per
// MATTER_MARK_MERGE_CELL cell (marks landing close together merge into the first). `world`: the surface point; `normal` toward the
// viewer of the mark.
void MatterMark(float3 world, float3 normal, MatterSubstance substance, uint emitterSlot, uint seed)
{
    if(substance.markTemplate == 0xFFFFFFFFu || matterDecalQueue == 0xFFFFFFFFu || matterSurfaces == 0xFFFFFFFFu)
    {
        return;
    }

    RWByteAddressBuffer surfaces = ResourceDescriptorHeap[matterSurfaces];
    const int3 cell = int3(floor(world / MATTER_MARK_MERGE_CELL));
    const uint tag = MatterHash(uint(cell.x) * 73856093u ^ MatterHash(uint(cell.y) * 19349663u ^ MatterHash(uint(cell.z) * 83492791u))) | 1u;
    uint slot = tag & (MATTER_SURFACE_MARK_SLOTS - 1u);
    bool claimed = false;

    for(uint probe = 0u; probe < 8u; ++probe)
    {
        uint previous;
        surfaces.InterlockedCompareExchange(MATTER_SURFACE_MARKS + slot * MATTER_SURFACE_MARK_STRIDE, 0u, tag, previous);

        if(previous == 0u)
        {
            claimed = true;
            break;
        }

        if(previous == tag)
        {
            break;
        }

        slot = (slot + 1u) & (MATTER_SURFACE_MARK_SLOTS - 1u);
    }

    uint count = MATTER_MARKS_PER_EMITTER;

    if(claimed)
    {
        surfaces.InterlockedAdd(MATTER_SURFACE_MARK_COUNTERS + min(emitterSlot, MATTER_MAXIMUM_EMITTERS - 1u) * 4u, 1u, count);
    }

    if(!claimed || count >= MATTER_MARKS_PER_EMITTER)
    {
        surfaces.InterlockedAdd(MATTER_SURFACE_WORD_MARKS_SKIPPED * 4u, 1u);
        return;
    }

    const float rotation = MatterUniform(seed ^ 0x2C1B3C6Du) * 6.28318530718f;
    const float size = substance.markSize * (0.75f + 0.5f * MatterUniform(seed ^ 0x297A2D39u));

    if(DecalSpawnAppend(matterDecalQueue, world, normal, substance.markTemplate, size, rotation, 1.0f))
    {
        surfaces.InterlockedAdd(MATTER_SURFACE_WORD_MARKS * 4u, 1u);
    }
    else
    {
        surfaces.InterlockedAdd(MATTER_SURFACE_WORD_MARKS_SKIPPED * 4u, 1u);
    }
}

// MP4 (MD17): the surface temperature at a world point: the first temperature box holding it (a Matter Surface component), else the
// ambient air's.
float MatterSurfaceTemperatureAt(float3 world, StructuredBuffer<MatterEmitterParams> table)
{
    const float3 relative = world - matterCameraPosition;
    // AIR's faces lie on its sub-cell grid, up to a sub-cell outside the mesh bounds the box was made from.
    const float margin = 0.25f * matterAir.cellSize + 0.01f;

    for(uint box = 0u; box < matterTemperatureBoxCount; ++box)
    {
        const MatterEmitterParams row = table[matterTemperatureBoxFirst + box];
        const float3 maximum = float3(row.foldDistance, row.fadeDistance, row.parcelFoldSpeed);

        if(all(relative >= row.origin - margin) && all(relative <= maximum + margin))
        {
            return row.airHeating;
        }
    }

    return matterAmbientTemperature;
}

// The air's density at a temperature (K), at sea-level pressure.
float MatterAirDensity(float temperature)
{
    return MATTER_AIR_PRESSURE / (MATTER_AIR_GAS_CONSTANT * max(temperature, 50.0f));
}

// ---- Drag (MatterReference.cpp ShapeDragFactor .. DragRelaxationTime) ----

float MatterShapeDragFactor(uint shape)
{
    // Sphere, flake, fibre, plate.
    return shape == 0u ? 1.0f : shape == 1u ? 1.8f : shape == 2u ? 1.4f : 2.2f;
}

float MatterLiquidOblateness(float radius)
{
    return 1.0f + 0.1f * max(2.0f * radius - 1.0e-3f, 0.0f) / 1.0e-3f;
}

float MatterReynolds(float radius, float airDensity, float relativeSpeed)
{
    return airDensity * relativeSpeed * 2.0f * radius / MATTER_AIR_VISCOSITY;
}

float MatterDragCorrection(float reynolds)
{
    return reynolds < 1000.0f ? 1.0f + 0.15f * pow(reynolds, 0.687f) : 0.44f * reynolds / 24.0f;
}

float MatterDragScale(MatterSubstance substance, float radius)
{
    return MatterShapeDragFactor(substance.shape) * max(substance.dragFactor, 0.05f) *
        (substance.liquid != 0u ? MatterLiquidOblateness(radius) : 1.0f);
}

float MatterDragRelaxationTime(float radius, float density, float dragScale, float airDensity, float relativeSpeed)
{
    const float diameter = 2.0f * radius;
    const float correction = MatterDragCorrection(MatterReynolds(radius, airDensity, relativeSpeed)) * dragScale;
    return max(density * diameter * diameter / (18.0f * MATTER_AIR_VISCOSITY * correction), 1.0e-6f);
}

// MatterReference.cpp DragStep: one step of exact exponential relaxation toward the air's velocity under a constant acceleration
// (gravity and buoyancy). Updates the velocity and returns the displacement over the step.
float3 MatterDragStep(inout float3 velocity, float3 air, float3 acceleration, float relaxation, float seconds)
{
    const float decay = exp(-seconds / relaxation);
    const float3 terminal = air + acceleration * relaxation;
    const float3 displacement = terminal * seconds + (velocity - terminal) * relaxation * (1.0f - decay);
    velocity = terminal + (velocity - terminal) * decay;
    return displacement;
}

// ---- Turbulence and substeps (MatterReference.cpp CurlField, TurbulenceStrength, SubstepCount) ----

float3 MatterCurlField(float3 position, float time)
{
    const float A = 0.6f;
    const float B = 0.5f;
    const float C = 0.4f;
    const float3 p = float3(position.x + 0.31f * time, position.y + 0.17f * time, position.z + 0.23f * time);
    const float3 q = float3(2.37f * position.y - 0.29f * time, 2.37f * position.z + 0.21f * time, 2.37f * position.x + 0.13f * time);
    const float3 first = float3(A * sin(p.z) + C * cos(p.y), B * sin(p.x) + A * cos(p.z), C * sin(p.y) + B * cos(p.x));
    const float3 second = float3(A * sin(q.z) + C * cos(q.y), B * sin(q.x) + A * cos(q.z), C * sin(q.y) + B * cos(q.x));
    return float3(first.x + 0.5f * second.z, first.y + 0.5f * second.x, first.z + 0.5f * second.y);
}

float MatterTurbulenceStrength(float shear, float gustStrength, float windSpeed)
{
    return 0.35f * shear + 0.2f * gustStrength * windSpeed;
}

uint MatterSubstepCount(float speed, float seconds)
{
    return uint(clamp(ceil(speed * seconds / (0.5f * MATTER_COLLISION_THICKNESS)), 1.0f, float(MATTER_MAXIMUM_SUBSTEPS)));
}

// ---- Microphysics (MatterReference.cpp SaturationPressure .. ThermalStep) ----

float MatterSaturationPressure(float temperature)
{
    const float celsius = temperature - 273.15f;
    return 610.94f * exp(17.625f * celsius / (celsius + 243.04f));
}

float MatterSaturation(float humidity, float ambientTemperature, float localTemperature)
{
    return humidity * MatterSaturationPressure(ambientTemperature) / MatterSaturationPressure(localTemperature);
}

float MatterGrowthCoefficient(float temperature)
{
    return clamp(1.0e-10f * exp(0.035f * (temperature - 293.15f)), 1.0e-11f, 5.0e-10f);
}

float MatterVentilation(float reynolds)
{
    return 1.0f + 0.23f * sqrt(max(reynolds, 0.0f));
}

float MatterEvaporate(float radius, float saturation, float temperature, float reynolds, float seconds)
{
    const float squared = radius * radius + 2.0f * MatterGrowthCoefficient(temperature) * (saturation - 1.0f) *
        MatterVentilation(reynolds) * seconds;
    return squared <= MATTER_EVAPORATED_RADIUS * MATTER_EVAPORATED_RADIUS ? 0.0f : sqrt(squared);
}

float MatterFreezeDelay(float temperature, float meltingPoint)
{
    return clamp(0.5f * exp((temperature - (meltingPoint - 15.0f)) / 3.0f), 0.05f, 600.0f);
}

float MatterHeatTransferCoefficient(float radius, float reynolds)
{
    const float nusselt = 2.0f + 0.535f * sqrt(max(reynolds, 0.0f));
    return nusselt * MATTER_AIR_CONDUCTIVITY / (2.0f * max(radius, 1.0e-7f));
}

float MatterRadiativeCoefficient(float temperature, float airTemperature, float emissivity)
{
    return emissivity * MATTER_STEFAN_BOLTZMANN * (temperature * temperature + airTemperature * airTemperature) *
        (temperature + airTemperature);
}

// One thermal step (temperature, mass, radius, burned share in `fraction`); true when it burned.
bool MatterThermalStep(inout float temperature, inout float mass, inout float radius, inout float fraction, MatterSubstance substance,
    float airTemperature, float reynolds, float seconds)
{
    const float area = 4.0f * MATTER_PI * radius * radius;
    const bool combustion = (substance.features & MATTER_FEATURE_COMBUSTION) != 0u;
    const bool burning = combustion && temperature > substance.ignitionTemperature && mass > 0.0f;
    const float burned = burning ? min(substance.burnRate * area * seconds, mass) : 0.0f;

    if((substance.features & (MATTER_FEATURE_THERMAL | MATTER_FEATURE_COMBUSTION)) != 0u)
    {
        const float coefficient = MatterHeatTransferCoefficient(radius, reynolds) +
            MatterRadiativeCoefficient(temperature, airTemperature, substance.emissivity);
        const float heating = burning ? substance.burnRate * area * MATTER_COMBUSTION_HEAT * MATTER_COMBUSTION_RETAINED : 0.0f;
        const float equilibrium = airTemperature + heating / max(coefficient * area, 1.0e-20f);
        const float rate = coefficient * area / max(mass * substance.specificHeat, 1.0e-20f);
        temperature = equilibrium + (temperature - equilibrium) * exp(-rate * seconds);
    }

    if(burned > 0.0f)
    {
        fraction = min(fraction + burned / mass, 1.0f);
        mass -= burned;
        radius = pow(3.0f * max(mass, 0.0f) / (4.0f * MATTER_PI * max(substance.density, 0.1f)), 1.0f / 3.0f);
    }

    return burning;
}

// The radius of a mass at a density.
float MatterRadiusOf(float mass, float density)
{
    return pow(3.0f * max(mass, 1.0e-30f) / (4.0f * MATTER_PI * max(density, 0.1f)), 1.0f / 3.0f);
}

// ---- MP5 (design 12.1, MD12): impact audio (MatterGpu::Audio) ----

static const float MATTER_AUDIO_CELL = 2.0f;
static const int MATTER_AUDIO_CELL_RANGE = 63;
static const uint MATTER_AUDIO_ENTRIES = 256u;
static const uint MATTER_AUDIO_ENTRY_STRIDE = 32u;
static const uint MATTER_AUDIO_HEROES = 64u;
static const uint MATTER_AUDIO_HERO_STRIDE = 32u;
static const uint MATTER_AUDIO_ENTRY_OFFSET = 32u;
static const uint MATTER_AUDIO_HERO_OFFSET = MATTER_AUDIO_ENTRY_OFFSET + MATTER_AUDIO_ENTRIES * MATTER_AUDIO_ENTRY_STRIDE;
static const uint MATTER_AUDIO_CLEAR_WORDS = (MATTER_AUDIO_HERO_OFFSET + MATTER_AUDIO_HEROES * MATTER_AUDIO_HERO_STRIDE) / 4u;
static const uint MATTER_AUDIO_PROBES = 16u;
static const float MATTER_AUDIO_MINIMUM_SPEED = 0.5f;
// A hero particle's impact (the ray-traced collisions near the camera) gets its own one-shot from this much energy per real
// particle (a 2 mm raindrop at 3 m/s; settling dust stays silent).
static const float MATTER_AUDIO_HERO_ENERGY = 1.0e-5f;
static const float MATTER_AUDIO_ENERGY_UNIT = 1.0e-7f;
static const uint MATTER_AUDIO_WORD_ENTRIES = 0u;
static const uint MATTER_AUDIO_WORD_ENTRIES_DROPPED = 1u;
static const uint MATTER_AUDIO_WORD_HEROES = 2u;
static const uint MATTER_AUDIO_WORD_HEROES_DROPPED = 3u;
static const uint MATTER_AUDIO_WORD_IMPACTS = 4u;
static const uint MATTER_AUDIO_WORD_OUT_OF_RANGE = 5u;
// Kinds (MatterGpu::Audio::Kind) and surface classes (MatterGpu::Audio::Surface).
static const uint MATTER_AUDIO_DROPS = 0u;
static const uint MATTER_AUDIO_HOT = 1u;
static const uint MATTER_AUDIO_GRAINS = 2u;
static const uint MATTER_AUDIO_ICE = 3u;
static const uint MATTER_AUDIO_WET = 3u;
// A surface holding at least this much water (bytes of the wet channel: 0.2 of its scale) sounds wet.
static const uint MATTER_AUDIO_WET_BYTES = 51u;

// What kind of thing hits, from the particle as it hits: hot (glowing: sparks, embers), a drop, something frozen (ice, snow: a
// substance that melts into another), else a grain.
uint MatterAudioKind(MatterSubstance substance, float temperature)
{
    if(temperature >= 700.0f)
    {
        return MATTER_AUDIO_HOT;
    }

    if(substance.liquid != 0u)
    {
        return MATTER_AUDIO_DROPS;
    }

    return substance.meltedRow != MATTER_NO_ROW ? MATTER_AUDIO_ICE : MATTER_AUDIO_GRAINS;
}

// An impact for the audio cells: `world` the surface point, `receiver` the receiver class (MatterReceiverClass), `mass` the particle's
// whole mass (its multiplicity's), `impactSpeed` m/s into the surface. Summed into the entry of its 2 m cell, kind and surface class
// (dropped and counted when the table is full or the cell is out of range); a hero particle's (`hero`: the ray-traced collide, near the
// camera) hard enough impact is also listed for a one-shot.
void MatterAudioImpact(float3 world, uint substanceRow, MatterSubstance substance, float temperature, uint receiver, float impactSpeed,
    float mass, uint multiplicity, uint seed, bool hero)
{
    if(matterAudio == 0xFFFFFFFFu || !(impactSpeed > MATTER_AUDIO_MINIMUM_SPEED) || !(mass > 0.0f))
    {
        return;
    }

    RWByteAddressBuffer audio = ResourceDescriptorHeap[matterAudio];
    const uint count = max(multiplicity, 1u);
    audio.InterlockedAdd(MATTER_AUDIO_WORD_IMPACTS * 4u, count);
    const uint kind = MatterAudioKind(substance, temperature);
    uint surface = min(receiver, 2u);
    uint dry;
    uint snow;

    if(MatterVoxelAmounts(MatterVoxelOf(world), dry, snow) && MatterChannelBytes(MATTER_CHANNEL_WET, dry, snow) >= MATTER_AUDIO_WET_BYTES)
    {
        surface = MATTER_AUDIO_WET;
    }

    const float energy = 0.5f * mass * impactSpeed * impactSpeed;

    // A hero particle's impact hard enough for its own sound.
    if(hero && energy / float(count) >= MATTER_AUDIO_HERO_ENERGY)
    {
        uint hero;
        audio.InterlockedAdd(MATTER_AUDIO_WORD_HEROES * 4u, 1u, hero);

        if(hero < MATTER_AUDIO_HEROES)
        {
            const uint address = MATTER_AUDIO_HERO_OFFSET + hero * MATTER_AUDIO_HERO_STRIDE;
            audio.Store4(address, uint4(asuint(world), kind | (surface << 2u)));
            audio.Store4(address + 16u, uint4(asuint(energy / float(count)), asuint(impactSpeed), substanceRow, 0u));
        }
        else
        {
            audio.InterlockedAdd(MATTER_AUDIO_WORD_HEROES_DROPPED * 4u, 1u);
        }
    }

    const int3 cameraCell = int3(floor(matterCameraPosition / MATTER_AUDIO_CELL));
    const int3 worldCell = int3(floor(world / MATTER_AUDIO_CELL));
    const int3 cell = worldCell - cameraCell;

    if(any(abs(cell) > MATTER_AUDIO_CELL_RANGE))
    {
        audio.InterlockedAdd(MATTER_AUDIO_WORD_OUT_OF_RANGE * 4u, count);
        return;
    }

    const uint3 coordinate = uint3(cell + MATTER_AUDIO_CELL_RANGE);
    const uint key = 0x80000000u | kind | (surface << 2u) | (coordinate.x << 4u) | (coordinate.y << 11u) | (coordinate.z << 18u);
    uint slot = MatterHash(key) & (MATTER_AUDIO_ENTRIES - 1u);

    for(uint probe = 0u; probe < MATTER_AUDIO_PROBES; ++probe)
    {
        const uint address = MATTER_AUDIO_ENTRY_OFFSET + slot * MATTER_AUDIO_ENTRY_STRIDE;
        uint previous;
        audio.InterlockedCompareExchange(address, 0u, key, previous);

        if(previous == 0u || previous == key)
        {
            if(previous == 0u)
            {
                audio.InterlockedAdd(MATTER_AUDIO_WORD_ENTRIES * 4u, 1u);
            }

            // Energy in MATTER_AUDIO_ENERGY_UNIT steps, rounded at random so many faint impacts keep their sum.
            const uint units = uint(min(energy / MATTER_AUDIO_ENERGY_UNIT, 1.0e9f) + MatterUniform(seed));
            const float3 inCell = saturate((world - float3(worldCell) * MATTER_AUDIO_CELL) / MATTER_AUDIO_CELL);
            const uint3 centimetres = uint3(inCell * (MATTER_AUDIO_CELL * 100.0f));
            audio.InterlockedAdd(address + 4u, count);
            audio.InterlockedAdd(address + 8u, 1u);
            audio.InterlockedAdd(address + 12u, units);
            audio.InterlockedAdd(address + 16u, centimetres.x);
            audio.InterlockedAdd(address + 20u, centimetres.y);
            audio.InterlockedAdd(address + 24u, centimetres.z);
            return;
        }

        slot = (slot + 1u) & (MATTER_AUDIO_ENTRIES - 1u);
    }

    audio.InterlockedAdd(MATTER_AUDIO_WORD_ENTRIES_DROPPED * 4u, count);
}

// ---- Surfaces (MatterReference.cpp ReceiverClass .. ClassifyDroplet) ----

uint MatterReceiverClass(float roughness, bool known)
{
    return !known ? 1u : (roughness < 0.3f ? 0u : (roughness > 0.7f ? 2u : 1u));
}

float MatterReceiverRestitution(uint receiver)
{
    return receiver == 0u ? 1.0f : receiver == 1u ? 0.8f : 0.5f;
}

float MatterReceiverFriction(uint receiver)
{
    return receiver == 0u ? 0.5f : receiver == 1u ? 1.0f : 1.4f;
}

static const uint MATTER_CONTACT_SHATTER = 0u;
static const uint MATTER_CONTACT_SLIDE = 1u;
static const uint MATTER_CONTACT_OVERHANG = 2u;
static const uint MATTER_CONTACT_OWN = 3u;

uint MatterClassifyDroplet(float radius, float impactSpeed, float normalUp, bool hasProduct)
{
    if(hasProduct && radius >= MATTER_SHATTER_RADIUS && impactSpeed >= MATTER_SHATTER_SPEED)
    {
        return MATTER_CONTACT_SHATTER;
    }

    if(normalUp < -0.2f)
    {
        return MATTER_CONTACT_OVERHANG;
    }

    return normalUp < 0.85f ? MATTER_CONTACT_SLIDE : MATTER_CONTACT_OWN;
}

// What a contact did: the particle goes on (bounced, stuck, sliding), or it shattered (the caller writes the splash and kills it).
static const uint MATTER_RESPONSE_DONE = 0u;
static const uint MATTER_RESPONSE_SHATTERED = 1u;

// The particle meets a surface (`normal` toward it, the receiver class from the material) and has been placed on it.
uint MatterRespond(inout MatterParticle particle, MatterSubstance substance, float3 normal, uint receiver)
{
    const float normalSpeed = dot(particle.velocity, normal);
    particle.flags |= MATTER_FLAG_COLLIDED;

    if(substance.liquid != 0u && (substance.features & MATTER_FEATURE_SURFACE) != 0u)
    {
        const uint contact = MatterClassifyDroplet(particle.radius, -normalSpeed, normal.y, substance.productRow != MATTER_NO_ROW);

        if(contact == MATTER_CONTACT_SHATTER)
        {
            return MATTER_RESPONSE_SHATTERED;
        }

        if(contact == MATTER_CONTACT_OVERHANG)
        {
            // Under an overhang: it does not hold on; it loses the motion into the surface and falls (a drip).
            if(normalSpeed < 0.0f)
            {
                particle.velocity -= normalSpeed * normal;
            }

            particle.flags &= ~(MATTER_FLAG_SLIDING | MATTER_FLAG_RESTING);
            return MATTER_RESPONSE_DONE;
        }

        if(contact == MATTER_CONTACT_SLIDE)
        {
            particle.velocity -= dot(particle.velocity, normal) * normal;
            particle.flags = (particle.flags | MATTER_FLAG_SLIDING) & ~MATTER_FLAG_RESTING;
            particle.slideNormal = MatterPackNormal(normal);
            return MATTER_RESPONSE_DONE;
        }
    }

    if(substance.response == MATTER_RESPONSE_STICK)
    {
        particle.velocity = float3(0.0f, 0.0f, 0.0f);
        particle.flags = (particle.flags | MATTER_FLAG_RESTING) & ~MATTER_FLAG_SLIDING;
        // MP4: the surface it rests on (its deposit lands there).
        particle.slideNormal = MatterPackNormal(normal);
        return MATTER_RESPONSE_DONE;
    }

    if(normalSpeed < 0.0f)
    {
        const float restitution = substance.response == MATTER_RESPONSE_BOUNCE ?
            saturate(substance.restitution * MatterReceiverRestitution(receiver)) : 0.0f;
        particle.velocity -= (1.0f + restitution) * normalSpeed * normal;
    }

    // Friction slows the motion along the surface.
    const float3 tangent = particle.velocity - dot(particle.velocity, normal) * normal;
    const float friction = substance.friction * MatterReceiverFriction(receiver) *
        (substance.response == MATTER_RESPONSE_BOUNCE ? 0.5f : 1.0f);
    particle.velocity -= tangent * saturate(friction);

    if(length(particle.velocity) < 0.05f)
    {
        particle.velocity = float3(0.0f, 0.0f, 0.0f);
        particle.flags |= MATTER_FLAG_RESTING;
        particle.slideNormal = MatterPackNormal(normal);
    }

    return MATTER_RESPONSE_DONE;
}

// ---- AIR's sub-cell solids (12.5 cm: 4 x 4 x 4 per cell, the VX.5 voxels) ----

// 1: solid, 0: free, 2: unknown (outside AIR's window, not built yet).
uint MatterAirSolid(float3 world)
{
    if(matterAir.valid == 0u)
    {
        return 2u;
    }

    const float3 coordinate = world * matterAir.inverseCellSize;
    const int3 cell = int3(floor(coordinate));

    if(!AirContains(matterAir, cell))
    {
        return 2u;
    }

    const uint obstacle = AirObstacle(matterAir, cell);

    if((obstacle & AirObstacleKnown) == 0u)
    {
        return 2u;
    }

    // MP4 fix: the blocked bit flags a cell holding any blocked voxel (CSBuildPieces settles the others as one whole open piece and
    // keeps no masks for them, AirPath.hlsli AirLoadCell): an unflagged cell is all air; a flagged one's piece masks say which
    // sub-cells are air (none: wholly solid). Before, a flagged cell counted as solid throughout and an open one as unknown.
    if((obstacle & AirObstacleBlocked) == 0u)
    {
        return 0u;
    }

    const AirPieces pieces = AirPiecesOf(matterAir, cell);
    const uint64_t free = pieces.piece0 | pieces.piece1;

    if(free == 0)
    {
        return 1u;
    }

    const uint3 sub = uint3(clamp(int3(floor((coordinate - float3(cell)) * 4.0f)), 0, 3));
    const uint bit = sub.x + 4u * sub.y + 16u * sub.z;
    return ((free >> bit) & 1) != 0 ? 0u : 1u;
}

// MP6 feedback 2: the AIR fluid piece holding a world point: 1 in a split cell's second piece, else 0 (whole, solid, unknown or outside
// the window: CSMistSource falls back to the cell's first piece with any sub-cell).
uint MatterAirPieceAt(float3 world)
{
    if(matterAir.valid == 0u)
    {
        return 0u;
    }

    const float3 coordinate = world * matterAir.inverseCellSize;
    const int3 cell = int3(floor(coordinate));

    if(!AirContains(matterAir, cell) || (AirObstacle(matterAir, cell) & AirObstacleBlocked) == 0u)
    {
        return 0u;
    }

    const AirPieces pieces = AirPiecesOf(matterAir, cell);
    const uint3 sub = uint3(clamp(int3(floor((coordinate - float3(cell)) * 4.0f)), 0, 3));
    return ((pieces.piece1 >> (sub.x + 4u * sub.y + 16u * sub.z)) & 1) != 0 ? 1u : 0u;
}

// The particle moved from `from` (free) to `particle.position` (camera-relative): when it entered a solid sub-cell it is put back on
// the face it crossed (the first axis whose move alone enters solid) and its normal returned; false when it did not collide.
bool MatterCollideAir(inout MatterParticle particle, float3 from, out float3 normal)
{
    normal = float3(0.0f, 1.0f, 0.0f);
    const float3 worldTo = particle.position + matterCameraPosition;

    if(MatterAirSolid(worldTo) != 1u)
    {
        return false;
    }

    const float3 worldFrom = from + matterCameraPosition;
    const float subcell = 0.25f * matterAir.cellSize;
    const float3 cellFrom = floor(worldFrom / subcell);
    const float3 cellTo = floor(worldTo / subcell);
    const float3 move = worldTo - worldFrom;

    for(uint axis = 0u; axis < 3u; ++axis)
    {
        if(cellFrom[axis] == cellTo[axis])
        {
            continue;
        }

        float3 probe = worldFrom;
        probe[axis] = worldTo[axis];

        if(MatterAirSolid(probe) == 1u)
        {
            const float side = move[axis] > 0.0f ? 1.0f : -1.0f;
            normal = float3(0.0f, 0.0f, 0.0f);
            normal[axis] = -side;
            // On the free side of the face it crossed.
            const float face = (side > 0.0f ? cellFrom[axis] + 1.0f : cellFrom[axis]) * subcell;
            float3 placed = worldTo;
            placed[axis] = face - side * (particle.radius + 1.0e-3f);
            particle.position = placed - matterCameraPosition;
            return true;
        }
    }

    // No single axis explains it (a corner): back where it was, against its motion.
    particle.position = from;
    normal = length(move) > 1.0e-6f ? -normalize(move) : float3(0.0f, 1.0f, 0.0f);
    return true;
}

// ---- Bookkeeping ----

// MatterReference.cpp ImportanceBin: the eviction histogram's bin of an importance (log2 over [2^-16, 2^16)).
uint MatterImportanceBin(float importance)
{
    return uint(clamp(floor(log2(max(importance, 1.0e-30f))) + 16.0f, 0.0f, float(MATTER_HISTOGRAM_BINS - 1u)));
}

float3 MatterToLocal(MatterVolume volume, float3 position)
{
    const float4 p = float4(position, 1.0f);
    return float3(dot(volume.worldToLocal[0], p), dot(volume.worldToLocal[1], p), dot(volume.worldToLocal[2], p));
}

float3 MatterToWorld(MatterVolume volume, float3 local)
{
    const float4 p = float4(local, 1.0f);
    return float3(dot(volume.localToWorld[0], p), dot(volume.localToWorld[1], p), dot(volume.localToWorld[2], p));
}

// MatterReference.cpp ApplyEdge: a particle that left the unit cube. Kill and Fold (Kill until MP3) return false (it dies);
// Collide puts it back on the faces it crossed and reflects its velocity off them (restitution); Wrap re-enters at the opposite
// faces. `normals` are the faces' outward world normals, per axis.
bool MatterApplyEdge(uint edge, inout float3 local, inout float3 velocity, float3 normals[3], float restitution)
{
    const bool3 outside = abs(local) > 0.5f;

    if(!any(outside))
    {
        return true;
    }

    if(edge == MATTER_EDGE_KILL || edge == MATTER_EDGE_FOLD)
    {
        return false;
    }

    if(edge == MATTER_EDGE_WRAP)
    {
        local = local - round(local);
        return true;
    }

    for(uint axis = 0u; axis < 3u; ++axis)
    {
        if(outside[axis])
        {
            const float side = local[axis] > 0.0f ? 1.0f : -1.0f;
            local[axis] = side * 0.4999f;
            const float3 normal = normals[axis] * side;
            const float speed = dot(velocity, normal);

            if(speed > 0.0f)
            {
                velocity -= (1.0f + restitution) * speed * normal;
            }
        }
    }

    return true;
}

// The live list that holds a volume's particles now (parity 0: A) and the one the update writes.
uint MatterCurrentList(MatterVolume volume)
{
    return volume.parity == 0u ? matterLiveA : matterLiveB;
}

uint MatterNextList(MatterVolume volume)
{
    return volume.parity == 0u ? matterLiveB : matterLiveA;
}

// The active volume whose prefix range holds `thread`: offsets[i] <= thread < offsets[i + 1] (offsets[count] is the total).
uint MatterFindVolume(uint thread, uint offsetsBase, uint count)
{
    RWByteAddressBuffer offsets = ResourceDescriptorHeap[matterOffsets];
    uint low = 0u;
    uint high = count;

    while(high - low > 1u)
    {
        const uint middle = (low + high) / 2u;

        if(offsets.Load((offsetsBase + middle) * 4u) <= thread)
        {
            low = middle;
        }
        else
        {
            high = middle;
        }
    }

    return low;
}

// MP2 (MatterReference.h Phase): the substance's phase function, sr^-1. cosine: between the direction to the light and the direction
// to the camera (1: lit from behind the camera, -1: backlit).
float MatterPhaseFunction(uint phaseClass, float g, float cosine)
{
    const float inverseFourPi = 1.0f / (4.0f * MATTER_PI);

    if(phaseClass == MATTER_PHASE_ISOTROPIC)
    {
        return inverseFourPi;
    }

    if(phaseClass == MATTER_PHASE_HENYEY_GREENSTEIN)
    {
        const float a = clamp(g, -0.99f, 0.99f);
        const float denominator = 1.0f + a * a + 2.0f * a * cosine;
        return inverseFourPi * (1.0f - a * a) / (denominator * sqrt(denominator));
    }

    const float c = clamp(cosine, -1.0f, 1.0f);
    return 2.0f / (3.0f * MATTER_PI * MATTER_PI) * (sqrt(max(1.0f - c * c, 0.0f)) + (MATTER_PI - acos(c)) * c);
}

// MP2 (MatterReference.h SampleBlackbody): a blackbody's radiance at `temperature` in the working space, cd/m^2 (times the
// emissivity and matterEmissionScale for GPU units); 0 below the table's floor or without the table.
float3 MatterBlackbody(float temperature)
{
    const float position = (temperature - MATTER_BLACKBODY_MINIMUM) / (MATTER_BLACKBODY_MAXIMUM - MATTER_BLACKBODY_MINIMUM) *
        float(MATTER_BLACKBODY_ENTRIES - 1u);

    if(matterBlackbody == 0xFFFFFFFFu || !(position > 0.0f))
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    RWByteAddressBuffer table = ResourceDescriptorHeap[matterBlackbody];
    const float clamped = min(position, float(MATTER_BLACKBODY_ENTRIES - 1u));
    const uint low = min(uint(clamped), MATTER_BLACKBODY_ENTRIES - 2u);
    const float3 a = asfloat(table.Load3(low * 16u));
    const float3 b = asfloat(table.Load3(low * 16u + 16u));
    return lerp(a, b, clamped - float(low));
}

// MP2: the light a particle sends toward the camera from one light of irradiance `irradiance` (GPU units, at normal incidence).
float3 MatterScattered(MatterSubstance substance, float3 albedo, float3 irradiance, float3 directionToLight, float3 toCamera)
{
    return albedo * irradiance * MatterPhaseFunction(substance.phase, substance.phaseG, dot(directionToLight, toCamera));
}

// Half floats top out at 65504: brighter radiance (a white-hot spark at a low reference exposure) is held just below it.
float3 MatterClampRadiance(float3 radiance)
{
    return min(max(radiance, 0.0f), 65000.0f);
}

#endif
