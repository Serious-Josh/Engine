#pragma once

#include "Math/Matrix4.h"
#include "Renderer/AirField.h"

#include <cstdint>

// Matter MP0 (build/matter/Matter_Design_MP0_Extract.md §5-§10): the layouts the Matter kernels share with the CPU. Each struct
// here is mirrored in assets/Shaders/Matter.hlsli; keep them identical (the static_asserts pin the sizes).
//
// The particle pool is a structure of arrays, 48 bytes a particle (§6.1):
//   A float4  position (camera-relative metres, rebased every frame), w: substance (8) | phase (8) | volume slot (16)
//   B uint4   x: velocity x | y (fp16), y: velocity z | log2 radius (fp16), z: log2 mass | temperature K (fp16),
//             w: importance (fp16) | 16 spare
//   C uint4   x: emitter slot (16) | flags (16), y: seed (16) | spare (16), z: age in seconds (fp32: fp16 cannot count frames past
//             2048 s and lifetimes reach an hour), w: reserved
// plus 8 bytes of per-particle radiance (half4) the light pass writes for the sprites.
namespace MatterGpu
{
    // The default global pool; MP6 feedback 2 (Josh): Project Settings, Matter sets it (rendering.matter.poolCapacity) within the
    // bounds below. BytesPerParticle: A, B, C (16 each), D and the radiance (8 each), the free stack, both live lists, the sorted
    // list and the keys (4 each).
    inline constexpr std::uint32_t PoolCapacity = 262144;
    inline constexpr std::uint32_t MinimumPoolCapacity = 65536;
    inline constexpr std::uint32_t MaximumPoolCapacity = 1048576;
    inline constexpr std::uint32_t BytesPerParticle = 84;
    inline constexpr std::uint32_t MaximumVolumes = 256;
    inline constexpr std::uint32_t MaximumEmitters = 4096;
    // MP6 feedback 3: words per emitter slot in the emitter counts buffer, each word a plane of MaximumEmitters (Matter.hlsli
    // MATTER_EMITTER_*): the live count, then Evict oldest at cap's refusals, last frame's refusals and live count, the oldest age
    // (this frame's and last frame's) and the spawns tried (this frame's and last frame's).
    inline constexpr std::uint32_t EmitterWords = 8;
    inline constexpr std::uint32_t MaximumSpawnsPerFrame = 65536;
    // Volumes with Blend particles get the depth sort; beyond this many visible ones a frame, the farthest draw unsorted.
    inline constexpr std::uint32_t MaximumSortedVolumes = 8;
    inline constexpr std::uint32_t SortBins = 65536;
    inline constexpr std::uint32_t HistogramBins = 32;
    // MP2: 20 (words 16-18 are filled on the frame list after the statistics were taken, and folded in by the next frame's post).
    inline constexpr std::uint32_t VolumeStateWords = 24;
    inline constexpr std::uint32_t StatisticsWords = 20;
    // MP1: the frame's hero rays (CSMatterRayCollide, after the update on the frame list) and splash requests (a shattered drop's
    // sub-particles, CSMatterSplash), and the sub-particles one splash spawns.
    inline constexpr std::uint32_t RayBudget = 32768;
    inline constexpr std::uint32_t SplashRequests = 1024;
    inline constexpr std::uint32_t SplashPieces = 4;
    inline constexpr std::uint32_t RayRequestBytes = 16;
    inline constexpr std::uint32_t SplashRequestBytes = 48;
    // No substance row (a substance's frozen / melted / product reference that is empty or could not be used).
    inline constexpr std::uint32_t NoRow = 0xFFu;
    inline constexpr std::uint32_t ThreadsPerGroup = 64;
    // MP2: the blackbody table (Planck -> CIE XYZ -> the working space, cd/m^2 per unit emissivity; float4 per entry, linear in
    // temperature from BlackbodyMinimum to BlackbodyMaximum; below the minimum nothing glows), and the hero sun shadow rays' budget.
    inline constexpr std::uint32_t BlackbodyEntries = 512;
    inline constexpr float BlackbodyMinimum = 400.0f;
    inline constexpr float BlackbodyMaximum = 6400.0f;
    inline constexpr std::uint32_t SunShadowBudget = 4096;

    // Per-volume GPU state words (VolumeStateWords per persistent slot).
    namespace State
    {
        inline constexpr std::uint32_t Live0 = 0;
        inline constexpr std::uint32_t Live1 = 1;
        inline constexpr std::uint32_t FreeTop = 2;
        inline constexpr std::uint32_t Spawned = 3;
        inline constexpr std::uint32_t Killed = 4;
        inline constexpr std::uint32_t Evicted = 5;
        inline constexpr std::uint32_t Dropped = 6;
        inline constexpr std::uint32_t EvictBin = 7;
        inline constexpr std::uint32_t EvictFraction = 8;
        inline constexpr std::uint32_t Collided = 9;
        inline constexpr std::uint32_t Resting = 10;
        // MP1: evaporated mass (nanograms), phase changes (freeze, melt), combustion outcomes (to product, burned out), splashes,
        // hero rays claimed.
        inline constexpr std::uint32_t Evaporated = 11;
        inline constexpr std::uint32_t PhaseChanges = 12;
        inline constexpr std::uint32_t Burned = 13;
        inline constexpr std::uint32_t Splashes = 14;
        inline constexpr std::uint32_t Rays = 15;
        // MP2: the frame-list passes' counts (hero rays' hits and splashes, hero sun shadow rays), folded into the statistics by the
        // next frame's post and cleared there.
        inline constexpr std::uint32_t RayCollided = 16;
        inline constexpr std::uint32_t RaySplashes = 17;
        inline constexpr std::uint32_t SunShadows = 18;
        // MP3a: new particles folded into AIR mist (aerosols) instead of spawned.
        inline constexpr std::uint32_t Aerosols = 19;
        // MP3a: glint motes spawned.
        inline constexpr std::uint32_t Glints = 20;
        // MP3: folds into AIR mist (Fold edge, eviction, fold distance, parcels), unfolded particles, two-way particles that pushed the
        // air this frame.
        inline constexpr std::uint32_t Folded = 21;
        inline constexpr std::uint32_t Unfolded = 22;
        inline constexpr std::uint32_t Coupled = 23;
    }

    // Particle flags (C.x high 16 bits).
    namespace Flags
    {
        inline constexpr std::uint32_t Collided = 1u;
        inline constexpr std::uint32_t Resting = 2u;
        inline constexpr std::uint32_t InAir = 4u;
        inline constexpr std::uint32_t TwoWay = 8u;
        inline constexpr std::uint32_t Lit = 16u;
        inline constexpr std::uint32_t Hero = 32u;
        // MP1: sliding on a surface (B.w's octahedral normal), a cluster particle (B.w's multiplicity > 1).
        inline constexpr std::uint32_t Sliding = 64u;
        inline constexpr std::uint32_t Cluster = 128u;
        // MP3 (steam): an aerosol of a two-way emitter kept as a parcel (its mass stands for many droplets) until it folds.
        inline constexpr std::uint32_t Parcel = 256u;
        // MP6 (design 12.3, the Matter Collision draw mode): how its last free-flight step looked for surfaces off the depth buffer
        // (AIR's solid sub-cells, or a hero ray; neither: the depth buffer, or nothing at the Coast tier).
        inline constexpr std::uint32_t CollideAir = 512u;
        inline constexpr std::uint32_t CollideRay = 1024u;
        // MP6 (the Matter Activity draw mode): lifted off a surface, or beaded out of AIR's mist (Unfold, a drip).
        inline constexpr std::uint32_t Lifted = 2048u;
        inline constexpr std::uint32_t Unfolded = 4096u;
        // MP6 feedback 2: a splash piece; it does not count toward its parent emitter's capacity.
        inline constexpr std::uint32_t Splash = 8192u;
    }

    // MP6 (design §11): MatterSubstanceGpu::features bits the substance assets cannot set (SubstanceFeature uses bits 0-8).
    namespace SubstanceFlags
    {
        // A weather row (the rain and snow of the weather volume): its multiplicity carries the real drops' mass and sound, but it is
        // drawn and ranked as one drop (a 4-cluster beyond WeatherNearRange); it ends where it rests, under cover or past the
        // volume's floor or roof.
        inline constexpr std::uint32_t Weather = 1u << 16;
    }

    // MatterVolumeGpu::flags.
    namespace VolumeFlags
    {
        inline constexpr std::uint32_t EdgeMask = 0xFu;
        inline constexpr std::uint32_t AirCoupling = 0x10u;
        inline constexpr std::uint32_t Sorted = 0x20u;
        // MP1: the volume simulates this frame (else its particles only follow the camera); its tier in bits 8-9.
        inline constexpr std::uint32_t Step = 0x40u;
        // MP2: drawn at half the render resolution (a soft volume: smoke, dust, soot), composited with a depth-aware upsample.
        inline constexpr std::uint32_t Soft = 0x80u;
        // MP6 (design 12.2): the volume's last run (its level unloaded): every particle ends, folding in a Fold volume.
        inline constexpr std::uint32_t Retire = 0x400u;
        inline constexpr std::uint32_t TierShift = 8;
        inline constexpr std::uint32_t TierMask = 0x300u;
    }

    // Edge behaviours (MatterEdge's values).
    inline constexpr std::uint32_t EdgeKill = 0;
    inline constexpr std::uint32_t EdgeCollide = 1;
    inline constexpr std::uint32_t EdgeFold = 2;
    inline constexpr std::uint32_t EdgeWrap = 3;

    // Byte offsets in the arguments buffer: the update's dispatch (live this frame before the update), the dispatch over the particles
    // live after the emit (light, sort), one DrawInstanced per persistent volume slot, then each slot's statistics.
    inline constexpr std::uint32_t UpdateArgumentsOffset = 0;
    inline constexpr std::uint32_t NextArgumentsOffset = 16;
    // MP1: the hero rays' dispatch and the splashes' dispatch (CSMatterCounters writes both after the update).
    inline constexpr std::uint32_t RayArgumentsOffset = 32;
    inline constexpr std::uint32_t SplashArgumentsOffset = 48;
    inline constexpr std::uint32_t DrawArgumentsOffset = 64;
    inline constexpr std::uint32_t DrawArgumentsStride = 16;
    inline constexpr std::uint32_t StatisticsOffset = DrawArgumentsOffset + MaximumVolumes * DrawArgumentsStride;
    inline constexpr std::uint32_t StatisticsBytes = MaximumVolumes * StatisticsWords * 4;
    // MP1: the frame's global counters (uints): rays claimed, splash requests; MP2: hero sun shadow rays claimed.
    inline constexpr std::uint32_t CountersOffset = StatisticsOffset + StatisticsBytes;
    inline constexpr std::uint32_t CountersBytes = 16;
    // MP3a: the AIR source buffer's header as the post copied it (MatterReference::AerosolSource*), read back after the statistics.
    inline constexpr std::uint32_t SourceStatisticsOffset = CountersOffset + CountersBytes;
    inline constexpr std::uint32_t SourceStatisticsBytes = 16;
    inline constexpr std::uint32_t ReadbackBytes = StatisticsBytes + SourceStatisticsBytes;
    // MP3: 64-byte entries (Matter.hlsli MATTER_SOURCE_STRIDE: momentum, mist, heat; AIR humidity H2: water vapour and liquid water).
    inline constexpr std::uint32_t SourceBufferBytes = 16 + 8192 * 64;
    inline constexpr std::uint32_t ArgumentsBytes = SourceStatisticsOffset + SourceStatisticsBytes;

    // Statistics words per slot (StatisticsWords).
    namespace Statistics
    {
        inline constexpr std::uint32_t Live = 0;
        inline constexpr std::uint32_t Spawned = 1;
        inline constexpr std::uint32_t Killed = 2;
        inline constexpr std::uint32_t Evicted = 3;
        inline constexpr std::uint32_t Dropped = 4;
        inline constexpr std::uint32_t Collided = 5;
        inline constexpr std::uint32_t Resting = 6;
        inline constexpr std::uint32_t Valid = 7;
        inline constexpr std::uint32_t Evaporated = 8;
        inline constexpr std::uint32_t PhaseChanges = 9;
        inline constexpr std::uint32_t Burned = 10;
        inline constexpr std::uint32_t Splashes = 11;
        inline constexpr std::uint32_t Rays = 12;
        // MP2: hero sun shadow rays (the previous frame's).
        inline constexpr std::uint32_t SunShadows = 13;
        // MP3a: aerosol folds this frame, and glint motes spawned this frame.
        inline constexpr std::uint32_t Aerosols = 14;
        inline constexpr std::uint32_t Glints = 15;
        // MP3: this frame's folds, unfolded particles and two-way particles.
        inline constexpr std::uint32_t Folded = 16;
        inline constexpr std::uint32_t Unfolded = 17;
        inline constexpr std::uint32_t Coupled = 18;
    }

    // Offsets buffer (uints): [0, MaximumVolumes] the prefix of the live counts before the update (entry volumeCount the total), and
    // from NextOffsetsBase the prefix after the emit.
    inline constexpr std::uint32_t NextOffsetsBase = 512;
    inline constexpr std::uint32_t OffsetsWords = 1024;

    // MP4 (design §9, MD16, MD17): the surface buffer (Matter.hlsli MATTER_SURFACE_*). A header of counters, a mark counter per
    // emitter slot (the marks' rate limit), the frame's deposit hash (one entry per touched 6.25 cm accumulation voxel: its key and
    // six channel sums in 1/256ths of an amount byte), the marks' merge hash, then the record ring: the splats and canvas dabs the
    // frame writes (MatterSurfaceRecordGpu), read back for the CPU accumulation store. Everything before the ring is cleared every
    // simulated frame.
    namespace Surface
    {
        inline constexpr std::uint32_t HeaderBytes = 64;
        inline constexpr std::uint32_t DepositSlots = 8192;
        inline constexpr std::uint32_t DepositStride = 48;
        inline constexpr std::uint32_t MarkSlots = 1024;
        inline constexpr std::uint32_t MarkStride = 8;
        inline constexpr std::uint32_t RecordCapacity = 16384;
        inline constexpr std::uint32_t RecordStride = 32;
        inline constexpr std::uint32_t MarkCountersOffset = HeaderBytes;
        inline constexpr std::uint32_t DepositOffset = MarkCountersOffset + MaximumEmitters * 4;
        inline constexpr std::uint32_t MarkOffset = DepositOffset + DepositSlots * DepositStride;
        inline constexpr std::uint32_t RecordOffset = MarkOffset + MarkSlots * MarkStride;
        inline constexpr std::uint32_t BufferBytes = RecordOffset + RecordCapacity * RecordStride;
        inline constexpr std::uint32_t ClearWords = RecordOffset / 4;
        // The readback: the header, then the whole ring.
        inline constexpr std::uint32_t ReadbackBytes = HeaderBytes + RecordCapacity * RecordStride;

        // Header words.
        inline constexpr std::uint32_t Records = 0;
        inline constexpr std::uint32_t RecordsDropped = 1;
        inline constexpr std::uint32_t Deposits = 2;
        inline constexpr std::uint32_t Marks = 3;
        inline constexpr std::uint32_t MarksSkipped = 4;
        inline constexpr std::uint32_t Lifted = 5;
        inline constexpr std::uint32_t Condensed = 6;
        inline constexpr std::uint32_t Beads = 7;
        inline constexpr std::uint32_t CanvasDabs = 8;
        inline constexpr std::uint32_t Settled = 9;
        inline constexpr std::uint32_t DepositsDropped = 10;
        // AIR humidity H4: the skin's drying entries that took wetness.
        inline constexpr std::uint32_t Dried = 11;
    }

    // MP5 (design 10.7, MD9): ember lights. Glowing particles are binned each simulated frame into 1 m world cells (a hash of
    // ClusterSlots entries: the cell's tag and coordinate, its particle count, its summed luminous intensity in RGB, the summed
    // offsets of its particles inside the cell and their squared distances), then the brightest cells become sphere lights: one
    // GPULight record each, written to a record set of MaximumLights records that the next frame's light table publication copies into
    // the reserved block at the end of the scene's Lights (Renderer: the scene light buffer and RTXDI's light data). Unused records
    // have zero radiance and zero range.
    namespace Ember
    {
        inline constexpr std::uint32_t DefaultLights = 64;
        inline constexpr std::uint32_t MaximumLights = 128;
        inline constexpr std::uint32_t ClusterSlots = 4096;
        inline constexpr std::uint32_t ClusterStride = 64;
        inline constexpr std::uint32_t HeaderBytes = 16;
        inline constexpr std::uint32_t ClusterOffset = HeaderBytes;
        inline constexpr std::uint32_t BufferBytes = ClusterOffset + ClusterSlots * ClusterStride;
        inline constexpr std::uint32_t ClearWords = BufferBytes / 4;
        inline constexpr std::uint32_t RecordBytes = 64;
        inline constexpr std::uint32_t RecordSetBytes = MaximumLights * RecordBytes;
        // The light table reserves the block only while some emitter can make glowing particles: its hottest spawn temperature reaches
        // this (a little under the Draper point), or its substance burns.
        inline constexpr float GlowKelvin = 700.0f;
        // A cluster's range is where its light falls to CutoffLux (physical illuminance), within [radius + MinimumReach, MaximumRange]
        // (metres). The R-68 lesson: decal lights cost 1.7-2.3 ms while their ranges spanned the 16 m light cells.
        inline constexpr float CutoffLux = 0.05f;
        inline constexpr float MinimumReach = 0.25f;
        inline constexpr float MaximumRange = 6.0f;
        // The power the CPU side of the light table assumes for each reserved record (a cluster of about this many candela), for the
        // light-sampling distributions that cannot see the GPU's values (MatterEmberLightRecord).
        inline constexpr float NominalCandela = 1.0f;

        // Header words: clusters claimed, glowing particles dropped (a full table), lights selected.
        inline constexpr std::uint32_t Clusters = 0;
        inline constexpr std::uint32_t Dropped = 1;
        inline constexpr std::uint32_t Selected = 2;
    }

    // MP5 (design 12.1, MD12): impact audio. Impacts are summed each simulated frame into entries of 2 m audio cells around the camera
    // (at most Entries: one per cell, substance kind and surface class), and rare hard impacts are listed as heroes (at most Heroes a
    // frame). The buffer is read back with the frame's statistics and drives looping and one-shot FMOD events (EngineMatterAudio.cpp).
    // Impacts the hero rays find on the frame list land after the copy and are read back with the next frame's.
    namespace Audio
    {
        inline constexpr float CellSize = 2.0f;
        // Cells within this many cells of the camera's on each axis (7-bit coordinates in the entry key).
        inline constexpr std::int32_t CellRange = 63;
        inline constexpr std::uint32_t Entries = 256;
        inline constexpr std::uint32_t EntryStride = 32;
        inline constexpr std::uint32_t Heroes = 64;
        inline constexpr std::uint32_t HeroStride = 32;
        inline constexpr std::uint32_t HeaderBytes = 32;
        inline constexpr std::uint32_t EntryOffset = HeaderBytes;
        inline constexpr std::uint32_t HeroOffset = EntryOffset + Entries * EntryStride;
        inline constexpr std::uint32_t BufferBytes = HeroOffset + Heroes * HeroStride;
        inline constexpr std::uint32_t ClearWords = BufferBytes / 4;
        inline constexpr std::uint32_t ReadbackBytes = BufferBytes;
        // Impacts slower than this (m/s into the surface) make no sound (resting and sliding contacts).
        inline constexpr float MinimumSpeed = 0.5f;
        // A hero particle's impact (ray-traced collide) of at least this energy (J, one real particle) also fires a one-shot event.
        inline constexpr float HeroEnergy = 1.0e-5f;
        // Entry energy sums are in units of this many joules.
        inline constexpr float EnergyUnit = 1.0e-7f;

        // Header words: entries claimed, impacts dropped (a full table), heroes listed, heroes dropped (past Heroes), real impacts, real
        // impacts outside the cells' range.
        inline constexpr std::uint32_t EntryCount = 0;
        inline constexpr std::uint32_t EntriesDropped = 1;
        inline constexpr std::uint32_t HeroCount = 2;
        inline constexpr std::uint32_t HeroesDropped = 3;
        inline constexpr std::uint32_t Impacts = 4;
        inline constexpr std::uint32_t OutOfRange = 5;

        // The substance kind of an impact (from the particle at the moment it hits).
        enum class Kind : std::uint32_t
        {
            Drops = 0,
            Hot = 1,
            Grains = 2,
            Ice = 3
        };

        // The surface class (the receiver class from the material's roughness, or wet where the accumulation volume holds water).
        enum class Surface : std::uint32_t
        {
            Smooth = 0,
            Medium = 1,
            Rough = 2,
            Wet = 3
        };
    }
}

// MP5: one audio entry (Matter.hlsli MatterAudioImpact). key: bit 31 set, kind in bits 0-1, surface in bits 2-3, the cell's x, y and z
// offsets from the camera's cell (+63, 7 bits each) from bit 4; impacts: real impacts (multiplicity counted); hits: particles that hit
// (the centroid's weight); energy: summed in Audio::EnergyUnit; offset: the hits' summed positions in the cell (cm from its corner).
struct MatterAudioEntryGpu
{
    std::uint32_t key = 0;
    std::uint32_t impacts = 0;
    std::uint32_t hits = 0;
    std::uint32_t energy = 0;
    std::uint32_t offset[3] = {};
    std::uint32_t padding = 0;
};

static_assert(sizeof(MatterAudioEntryGpu) == MatterGpu::Audio::EntryStride);

// MP5: one hero impact: world position, kind | surface << 2, the real particle's energy (J) and impact speed (m/s), the substance row.
struct MatterAudioHeroGpu
{
    float position[3] = {};
    std::uint32_t kind = 0;
    float energy = 0.0f;
    float speed = 0.0f;
    std::uint32_t substance = 0;
    std::uint32_t padding = 0;
};

static_assert(sizeof(MatterAudioHeroGpu) == MatterGpu::Audio::HeroStride);

// MP4: one record of the surface ring (Matter.hlsli MatterSurfaceAppend): a splat for the accumulation volume, or a dab for a paint
// canvas. position: world metres; radius: metres; dry: RGBA8 amounts (grime, soot, dust, wetness), snow: RG8 (snow, ice);
// normal: the surface's, octahedral snorm16 x 2 (canvas dabs); control: MatterSurfaceRecord bits.
struct MatterSurfaceRecordGpu
{
    float position[3] = {};
    float radius = 0.0f;
    std::uint32_t dry = 0;
    std::uint32_t snow = 0;
    std::uint32_t normal = 0;
    std::uint32_t control = 0;
};

static_assert(sizeof(MatterSurfaceRecordGpu) == MatterGpu::Surface::RecordStride);

namespace MatterSurfaceRecord
{
    // Hardness 0-255 in the low byte, the Accumulation::SplatMode above it, and the canvas bit.
    inline constexpr std::uint32_t HardnessMask = 0xFFu;
    inline constexpr std::uint32_t ModeShift = 8;
    inline constexpr std::uint32_t ModeMask = 0xFFu;
    inline constexpr std::uint32_t Canvas = 1u << 16u;
}

// MP4: MatterGlobalsGpu::surfaceFlags.
namespace MatterSurfaceFlags
{
    // Deposits, lifts, condensation and beads change the accumulation (Play and packaged games: the scene's own paint is only
    // copied for the session). Without it the surface kernels write nothing that changes surfaces.
    inline constexpr std::uint32_t Live = 1u;
}

// Matter.hlsli MatterGlobals (b0): one per recording (the simulation's, and the light / draw recording's).
struct MatterGlobalsGpu
{
    std::uint32_t particleA = UINT32_MAX;
    std::uint32_t particleB = UINT32_MAX;
    std::uint32_t particleC = UINT32_MAX;
    std::uint32_t radiance = UINT32_MAX;

    std::uint32_t freeStack = UINT32_MAX;
    std::uint32_t liveA = UINT32_MAX;
    std::uint32_t liveB = UINT32_MAX;
    std::uint32_t sorted = UINT32_MAX;

    std::uint32_t keys = UINT32_MAX;
    std::uint32_t volumeState = UINT32_MAX;
    std::uint32_t histogram = UINT32_MAX;
    std::uint32_t emitterCounts = UINT32_MAX;

    std::uint32_t arguments = UINT32_MAX;
    std::uint32_t sortBins = UINT32_MAX;
    std::uint32_t offsets = UINT32_MAX;
    // The previous frame's depth (R32_FLOAT SRV), UINT32_MAX: none yet.
    std::uint32_t depthSnapshot = UINT32_MAX;

    std::uint32_t volumeCount = 0;
    std::uint32_t spawnThreads = 0;
    std::uint32_t spawnEntries = 0;
    // 0: the current live lists are liveA, 1: liveB.
    std::uint32_t parity = 0;

    std::uint32_t frameSeed = 0;
    std::uint32_t emitterSlots = 0;
    std::uint32_t snapshotSize[2] = {0, 0};

    float deltaSeconds = 0.0f;
    float gravity = -9.81f;
    float ambientTemperature = 293.15f;
    std::uint32_t sortedCount = 0;

    // Added to every live particle's position (the previous camera minus this one: positions are camera-relative).
    float cameraDelta[3] = {0.0f, 0.0f, 0.0f};
    std::uint32_t snapshotValid = 0;

    // The snapshot camera minus this camera (where the snapshot's view rays start, camera-relative).
    float snapshotCamera[3] = {0.0f, 0.0f, 0.0f};
    std::uint32_t environmentIrradiance = UINT32_MAX;

    // This camera's world position (AIR samples in world space).
    float cameraPosition[3] = {0.0f, 0.0f, 0.0f};
    std::uint32_t hazeVisibility = UINT32_MAX;

    float sunDirectionToLight[3] = {0.0f, 1.0f, 0.0f};
    // Render pixels per unit of tan(angle) vertically (0.5 height P[1][1]): a sprite's size on screen.
    float pixelScale = 1.0f;

    float sunRadiance[3] = {0.0f, 0.0f, 0.0f};
    // MP1: the ambient air's relative humidity (0-1), for the droplets' evaporation.
    float humidity = 0.5f;

    std::uint32_t renderSize[2] = {0, 0};
    // MP1: the fourth particle buffer (radius, mass), the hero rays' requests.
    std::uint32_t particleD = UINT32_MAX;
    std::uint32_t rayRequests = UINT32_MAX;

    // This camera's right and up (world axes; the sprites face the camera).
    float cameraRight[4] = {1.0f, 0.0f, 0.0f, 0.0f};
    float cameraUp[4] = {0.0f, 1.0f, 0.0f, 0.0f};

    // Row-major, camera-relative: the snapshot's view projection (positions relative to this camera to the snapshot's clip) and
    // its inverse; this camera's unjittered view projection (keys, light) and the jittered one the draws rasterize with.
    Matrix4 snapshotViewProjection;
    Matrix4 snapshotInverseViewProjection;
    Matrix4 viewProjection;
    Matrix4 drawViewProjection;

    // MP1: the splash requests, the material snapshot (receiver class), whether any loaded substance can shatter, and the frame's
    // world time.
    std::uint32_t splashRequests = UINT32_MAX;
    std::uint32_t materialSnapshot = UINT32_MAX;
    std::uint32_t shatterSubstances = 0;
    float time = 0.0f;

    // MP2: the blackbody table (BlackbodyEntries float4, cd/m^2), the GPU units per cd/m^2 (Photometry::RenderScale), the streaks'
    // exposure (shutter angle / 360 x frame seconds) and the Matter draw mode (0 lit, 1 count, 2 overdraw, 3 tier).
    std::uint32_t blackbody = UINT32_MAX;
    float emissionScale = 0.0f;
    float streakSeconds = 0.0f;
    std::uint32_t drawMode = 0;

    // MP2: the previous frame's unjittered view projection, relative to the previous camera, and this camera's offset from it (the
    // particles' motion vectors).
    Matrix4 previousViewProjection;
    float previousCameraOffset[3] = {0.0f, 0.0f, 0.0f};
    // MP2: 1 when the light pass has the TLAS (hero sun shadow rays).
    std::uint32_t sunShadows = 0;

    // MP2: the smallest drawn radius in pixels (MD18: 0.75, about 1.5 px wide), the frame's seconds (the motion vectors' velocity
    // term) and whether previousViewProjection is valid.
    float minimumPixels = 0.75f;
    float frameSeconds = 0.0f;
    std::uint32_t previousValid = 0;
    // MP2 test hooks (ENGINE_MATTER_TEST_HERO=1: every particle is a hero; exercises the ray and sun shadow budgets). 0 in normal runs.
    std::uint32_t testFlags = 0;

    AirFieldBinding air;

    // MP3a (MD21): the AIR source buffer (MatterReference::AerosolSource*; UINT32_MAX: no aerosol this frame, folds are lost) and
    // AIR's mist pieces (read: glint motes; UINT32_MAX without mist).
    std::uint32_t airSources = UINT32_MAX;
    std::uint32_t mistPiece0 = UINT32_MAX;
    std::uint32_t mistPiece1 = UINT32_MAX;
    // MP3c (Josh's feedback #7c): the enclosed air's fill light for the sprites, as the AIR mist's (MatterSystem::IndoorFill; 0: none).
    float indoorFill = 0.0f;

    // MP4: the surface buffer (MatterGpu::Surface), the decal spawn queue (DecalSpawnQueue.hlsli; UINT32_MAX: no marks), the
    // accumulation volume's brick pool and hash (AccumulationShared.hlsli; UINT32_MAX: no brick resident), the hash's longest probe
    // and slot mask, MatterSurfaceFlags, and the surface temperature boxes (rows of the emitter table from temperatureBoxFirst).
    std::uint32_t surfaces = UINT32_MAX;
    std::uint32_t decalQueue = UINT32_MAX;
    std::uint32_t accumulationPool = UINT32_MAX;
    std::uint32_t accumulationHash = UINT32_MAX;
    std::uint32_t accumulationProbe = 0;
    std::uint32_t accumulationMask = 0;
    std::uint32_t surfaceFlags = 0;
    std::uint32_t temperatureBoxFirst = 0;
    std::uint32_t temperatureBoxCount = 0;
    // MP5: the ember cluster buffer and the ember lights to select (MatterGpu::Ember; 0: none this frame), and the impact audio buffer
    // (MatterGpu::Audio; UINT32_MAX: no impact audio this frame).
    std::uint32_t embers = UINT32_MAX;
    std::uint32_t emberLights = 0;
    std::uint32_t audio = UINT32_MAX;

    // MP6 (design §11): the weather volume's shelter grid (MatterReference::ShelterColumns square; UINT32_MAX: no weather volume):
    // per column the world height below which a drop there is under cover (+1e30: the sky is blocked above the volume's roof;
    // -1e30: open to its floor). CSMatterWeatherShelter writes it on the frame list; the next frame's simulation reads it. The world
    // x, z of its first column's corner and the column size; the fall direction it was traced along (unit, world) and the world
    // height of the volume's roof; the volume's half extents (its centre is the camera) for the draws' outer fade.
    std::uint32_t weatherShelter = UINT32_MAX;
    float weatherOrigin[2] = {0.0f, 0.0f};
    float weatherCell = 0.75f;
    float weatherFall[3] = {0.0f, -1.0f, 0.0f};
    float weatherTop = 0.0f;
    float weatherHalf[3] = {24.0f, 12.0f, 24.0f};
    std::uint32_t weatherColumns = 0;

    // AIR humidity H0 (MistLightingModel.h): nonzero when the haze light cache's R is over HazeLightReference (the sprites' ambient is R
    // times that reference, the mean light that arrives, with no enclosed-air fill); 0 with ENGINE_MIST_AMBIENT_LEGACY=1.
    std::uint32_t lightCacheReference = 0;
    // AIR humidity H2: AIR's humidity pieces (UINT32_MAX: none; Matter.hlsli MatterWaterInAir) and the ambient vapour density (g/m^3).
    std::uint32_t humidity0 = UINT32_MAX;
    std::uint32_t humidity1 = UINT32_MAX;
    float ambientVapor = 0.0f;
    // AIR humidity H3: nonzero while AIR's surface skin condenses the air's water (MatterUpdate.hlsl CSMatterSkinDeposit takes it).
    std::uint32_t skinCondense = 0;
    std::uint32_t skinPadding[3] = {0, 0, 0};
};

static_assert(sizeof(MatterGlobalsGpu) == 16 * 16 + 5 * 64 + 64 + 6 * 16 + 16 + 5 * 16);

// Matter.hlsli MatterVolume (t0): one per active volume this frame, in active order (the prefix order).
struct MatterVolumeGpu
{
    // Camera-relative position to the unit cube [-0.5, 0.5]^3 (rows of a 3 x 4 affine), and back.
    float worldToLocal[3][4] = {};
    float localToWorld[3][4] = {};

    std::uint32_t slot = 0;
    std::uint32_t base = 0;
    std::uint32_t capacity = 0;
    std::uint32_t flags = 0;

    // New particles the emitters ask for this frame (the eviction makes room for them), and the volume's sort slot (UINT32_MAX:
    // unsorted).
    std::uint32_t demand = 0;
    std::uint32_t sortSlot = UINT32_MAX;
    // MP2: the volume's fill (live / capacity, last read back) for the Matter draw mode's count heat; padding.
    float fill = 0.0f;
    std::uint32_t padding = 0;

    // The wind where AIR does not reach (m/s, world), and 2^importanceBias.
    float ambientWind[3] = {0.0f, 0.0f, 0.0f};
    float importanceScale = 1.0f;

    // The sort key's log2 distance range: key = 65535 - (log2(distance) - keyNear) keyScale.
    float keyNear = 0.0f;
    float keyScale = 0.0f;
    float keyPadding[2] = {0.0f, 0.0f};

    // MP1: the camera's move since the volume last ran (its particles' positions are relative to that camera), which of its two
    // live lists holds its particles now, the seconds it simulates this frame (0 on a frame it only follows the camera), and the
    // turbulence's world time.
    float cameraDelta[3] = {0.0f, 0.0f, 0.0f};
    std::uint32_t parity = 0;
    float deltaSeconds = 0.0f;
    float time = 0.0f;
    float gustStrength = 0.0f;
    std::uint32_t tier = 0;
};

static_assert(sizeof(MatterVolumeGpu) == 192);

// Matter.hlsli MatterSubstance (t1): one row per substance in the frame's library (the particle's 8-bit substance index).
struct MatterSubstanceGpu
{
    float density = 1000.0f;
    float dragFactor = 1.0f;
    float restitution = 0.3f;
    float friction = 0.5f;

    std::uint32_t response = 0;
    std::uint32_t features = 0;
    std::uint32_t blend = 0;
    std::uint32_t spriteShape = 0;

    // Linear, in the working color space.
    float albedo[3] = {0.5f, 0.5f, 0.5f};
    float lifetime = 10.0f;

    float importanceWeight = 1.0f;
    float drawScale = 1.0f;
    float colorVariance = 0.1f;
    float liftThreshold = 0.0f;

    // MP1: the drag shape class, the thermal and phase-change constants, combustion, and the rows it turns into (MatterGpu::NoRow:
    // none). liquid: a droplet (evaporates, freezes, slides, shatters).
    std::uint32_t shape = 0;
    float specificHeat = 1000.0f;
    float emissivity = 0.9f;
    float meltingPoint = 273.15f;

    float latentHeatFusion = 0.0f;
    float latentHeatVaporization = 0.0f;
    float ignitionTemperature = 600.0f;
    float burnRate = 0.0f;

    std::uint32_t frozenRow = MatterGpu::NoRow;
    std::uint32_t meltedRow = MatterGpu::NoRow;
    std::uint32_t productRow = MatterGpu::NoRow;
    std::uint32_t liquid = 0;

    float boilingPoint = 373.15f;
    // MP2: streaks (SubstanceStreak: 0 none, 1 velocity), the phase function (MatterPhase: 0 diffuse sphere, 1 isotropic,
    // 2 Henyey-Greenstein with phaseG), the sprite atlas (a bindless SRV, or UINT32_MAX: the procedural shape) and droplet lenses.
    std::uint32_t streak = 0;
    std::uint32_t phase = 0;
    float phaseG = 0.0f;

    std::uint32_t spriteTexture = UINT32_MAX;
    std::uint32_t atlasColumns = 1;
    std::uint32_t atlasRows = 1;
    std::uint32_t lens = 0;

    // MD20: the floor on the minimum-size opacity fade (0: physical).
    float readability = 0.0f;
    // MP3a (MD21): a new particle smaller than this radius (m) is folded into AIR mist instead (0: never), at foldDensityPerKg (mist
    // density x m^3 per kg) with foldColor (linear, working space); its glint mote row (MatterGpu::NoRow: none).
    float aerosolRadius = 0.0f;
    float foldDensityPerKg = 0.0f;
    std::uint32_t glintRow = MatterGpu::NoRow;

    float foldColor[3] = {1.0f, 1.0f, 1.0f};
    // MP3a: 1 for a glint mote row: massless, carried by the air, no collisions, a short life.
    std::uint32_t glint = 0;

    // MP4 (design §9): the deposit channel (SubstanceDepositChannel; 0: none) and its amount (a fraction of the channel's full scale per
    // kg/m^2 deposited), the impact mark's decal spawn template (Engine::RegisterDecalSpawnTemplate; UINT32_MAX: none) and its size
    // (metres across).
    std::uint32_t depositChannel = 0;
    float depositPerKg = 0.0f;
    std::uint32_t markTemplate = UINT32_MAX;
    float markSize = 0.05f;

    // MP6 feedback 2: the background contrast aid (SubstanceAppearance::backgroundContrast; 0: physical).
    float backgroundContrast = 0.0f;
    // MP6 feedback 3: the glow multiplier (SubstanceAppearance::glowGain; 1: physical).
    float glowGain = 1.0f;
    std::uint32_t reserved[2] = {};
};

static_assert(sizeof(MatterSubstanceGpu) == 208);

// MP2: the phase function classes (MatterSubstanceGpu::phase).
namespace MatterPhase
{
    inline constexpr std::uint32_t DiffuseSphere = 0;
    inline constexpr std::uint32_t Isotropic = 1;
    inline constexpr std::uint32_t HenyeyGreenstein = 2;
}

// Matter.hlsli MatterSpawn (t2): one per emitter spawning this frame.
struct MatterSpawnGpu
{
    // Camera-relative.
    float origin[4] = {};
    // The emitter's axes (unit, world), w: its box's half extents.
    float axisX[4] = {};
    float axisY[4] = {};
    float axisZ[4] = {};
    // Unit, world; w: cos of the spread's half angle.
    float direction[4] = {};

    float speedMinimum = 0.0f;
    float speedMaximum = 0.0f;
    float radius = 0.0f;
    std::uint32_t shape = 0;

    float temperatureMinimum = 293.15f;
    float temperatureMaximum = 293.15f;
    float radiusMinimum = 0.0005f;
    float radiusMaximum = 0.001f;

    std::uint32_t firstThread = 0;
    std::uint32_t count = 0;
    std::uint32_t substance = 0;
    // The volume's active index this frame.
    std::uint32_t volume = 0;

    std::uint32_t emitterSlot = 0;
    std::uint32_t capacity = 0;
    std::uint32_t seed = 0;
    // MP1: real particles each spawned particle stands for (a cluster beyond ClusterDistance; 1 near the camera).
    std::uint32_t multiplicity = 1;

    // MP3c (MD22): each aerosol fold's quantity is multiplied by this (the emitter's aerosol mass rate over its aerosols' physical
    // mass this frame; 1: physical).
    float aerosolMassScale = 1.0f;
    // MP3: an Unfold entry's mist density threshold (MP6 feedback: an emitter entry's cloud density limit, 0 none); MatterSpawnFlags. MP4: a mist deposit entry's candidate weight (the cells of
    // its volume each candidate stands for, so the rate does not depend on how many are tried).
    float unfoldThreshold = 0.0f;
    std::uint32_t spawnFlags = 0;
    float candidateWeight = 1.0f;
};

static_assert(sizeof(MatterSpawnGpu) == 160);

// MP3: MatterSpawnGpu::spawnFlags.
namespace MatterSpawnFlags
{
    // Candidates near the camera that bead AIR mist into particles (an Unfold volume; design 8.2).
    inline constexpr std::uint32_t Unfold = 1u;
    // A two-way emitter: its aerosols stay particles (parcels) instead of folding at spawn.
    inline constexpr std::uint32_t Parcels = 2u;
    // MP4: a Lift emitter: candidate surface points in its shape (AIR's solid sub-cells) lift the accumulated substance where the air
    // is fast enough.
    inline constexpr std::uint32_t Lift = 4u;
    // MP4 (MD17, MD21): candidate AIR cells of a volume by a solid face: the mist settles onto floors, condenses onto colder surfaces,
    // and wet overhangs drip.
    inline constexpr std::uint32_t MistDeposit = 8u;
    // MP6 (design §11): the weather volume's rain or snow. Each thread tries a point on the volume's roof (a Prime entry: anywhere in
    // it, to fill a new volume), kept with its spawn weight (MatterReference::WeatherSpawnWeight) where the shelter grid shows open
    // sky; a diameter from the fall's exponential distribution, weighted by fall speed; that fall speed down plus the air's wind; a
    // multiplicity of candidateWeight / weight real drops. The entry's fields mean: shape the MatterReference::Precipitation, radius
    // the near range, radiusMinimum/Maximum the diameter range (m), unfoldThreshold the distribution's slope (per m),
    // speedMinimum the flakes' wetness, speedMaximum the fastest fall speed, candidateWeight the real drops per thread.
    inline constexpr std::uint32_t Weather = 16u;
    inline constexpr std::uint32_t Prime = 32u;
    // MP6 (design 12.2): a saved particle restored (Save State): one thread per particle, read from the entry itself (origin: its
    // camera-relative position, direction.xyz its velocity, radiusMinimum its radius, temperatureMinimum its temperature,
    // unfoldThreshold its mass, candidateWeight its age, multiplicity, substance).
    inline constexpr std::uint32_t Restore = 64u;
    // MP6 feedback 3: an emitter entry set to Evict oldest at cap: spawns its cap refuses are counted for its next update to end as
    // many of its oldest particles.
    inline constexpr std::uint32_t EvictOldest = 128u;
}

// MP3: MatterUpdate.hlsl / MatterDraw.hlsl MatterEmitterParams (compute t3, draw t2): one row per emitter slot, rebuilt every frame.
struct MatterEmitterParamsGpu
{
    // Camera-relative position, and the air heating (K above the surrounding air; 0: none).
    float origin[3] = {0.0f, 0.0f, 0.0f};
    float airHeating = 0.0f;
    // Fold and fade distances (m; 0: none), the parcels' fold speed (m/s), MatterEmitterParamFlags.
    float foldDistance = 0.0f;
    float fadeDistance = 0.0f;
    float parcelFoldSpeed = 0.0f;
    std::uint32_t flags = 0;
    // The heated footprint's half size (m; the emitter's shape), padding.
    float heatExtent = 0.0f;
    float padding[3] = {0.0f, 0.0f, 0.0f};
};

static_assert(sizeof(MatterEmitterParamsGpu) == 48);

// MP4 (MD17): a surface temperature box shares the emitter table's rows (after the emitter slots): its camera-relative minimum in
// origin, its temperature (K) in airHeating, its camera-relative maximum in foldDistance / fadeDistance / parcelFoldSpeed.
inline MatterEmitterParamsGpu MatterTemperatureBoxRow(const float minimum[3], const float maximum[3], float kelvin)
{
    MatterEmitterParamsGpu row;
    row.origin[0] = minimum[0];
    row.origin[1] = minimum[1];
    row.origin[2] = minimum[2];
    row.airHeating = kelvin;
    row.foldDistance = maximum[0];
    row.fadeDistance = maximum[1];
    row.parcelFoldSpeed = maximum[2];
    return row;
}

namespace MatterEmitterParamFlags
{
    inline constexpr std::uint32_t TwoWay = 1u;
    // MP6 feedback 3: Evict oldest at cap (its update ends its oldest particles after spawns were refused).
    inline constexpr std::uint32_t EvictOldest = 2u;
}
