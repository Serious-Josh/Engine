#pragma once

#include "Math/Matrix4.h"
#include "Math/Vector3.h"
#include "Renderer/Matter/MatterGpuTypes.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

class Texture;

// A Matter object's stable key (FNV-1a of its runtime id): the renderer keeps a volume's pool range and an emitter's clock by it,
// and the Editor finds a volume's counters by it.
inline std::uint64_t MatterObjectKey(std::string_view runtimeID) noexcept
{
    std::uint64_t hash = 14695981039346656037ull;

    for(const char character : runtimeID)
    {
        hash ^= static_cast<unsigned char>(character);
        hash *= 1099511628211ull;
    }

    return hash == 0 ? 1 : hash;
}

// Matter MP0: what the scene hands the renderer each frame (FileSceneRuntime::CaptureMatter): the volumes and emitters of the levels
// shown, the substance rows their emitters name, and the frame's wind, temperature and clock. Keys are stable per object (a hash of
// its runtime id), so the renderer keeps each volume's pool range and each emitter's spawn clock across frames.
struct MatterVolumeInput
{
    std::uint64_t key = 0;
    // The box: the unit cube [-0.5, 0.5]^3 under this matrix (the object's presented world transform, scale included).
    Matrix4 world = Matrix4::Identity();
    std::uint32_t edge = 0;
    std::uint32_t capacity = 16384;
    float importanceBias = 0.0f;
    std::uint32_t tier = 0;
    bool airCoupling = true;
    // MP1: the volume's level is loaded but not in the active set (Frozen tier): its pool range and particles are kept, nothing runs.
    bool frozen = false;
    // MP2: drawn into the half-resolution soft target (smoke, dust: soft volumes), composited in the volume's sort place.
    bool halfResolution = false;
    // MP3 (design 8.2): an Unfold volume's substance row (UINT32_MAX: none) and its mist density threshold.
    std::uint32_t unfoldRow = UINT32_MAX;
    float unfoldThreshold = 0.02f;
    // MP4 (MD17, MD21): the substance its AIR mist settles and condenses into (UINT32_MAX: none).
    std::uint32_t mistDepositRow = UINT32_MAX;
    // MP6 (design §11): the World's weather volume: camera-attached (MatterReference::WeatherVolumeSize; `world` is replaced by the
    // renderer), it spawns the frame's precipitation (MatterFrameInput::weather*). MP6 (design 12.2): Save State keeps its particles.
    bool weather = false;
    bool save = false;
    // The weather volume's precipitation (MatterPrecipitation: 0 the Weather Field, 1 rain, 2 snow) and its pinned rate (mm/h).
    std::uint32_t weatherPrecipitation = 0;
    float weatherRate = 0.0f;
};

struct MatterEmitterInput
{
    std::uint64_t key = 0;
    std::uint64_t volumeKey = 0;
    // The rigid pose (columns: unit axes, then position).
    Matrix4 pose = Matrix4::Identity();
    std::uint32_t substance = 0;
    std::uint32_t shape = 0;
    Vector3 halfExtents{0.25f, 0.25f, 0.25f};
    float radius = 0.25f;
    float rate = 50.0f;
    std::uint32_t burstCount = 0;
    float burstInterval = 0.0f;
    std::uint32_t capacity = 4096;
    float rateCap = 20000.0f;
    // MP6 feedback 3: at its cap, its oldest particles end to make room (MatterEmitterComponent::evictOldestAtCap).
    bool evictOldestAtCap = false;
    // Object-local.
    Vector3 direction{0.0f, 1.0f, 0.0f};
    float speedMinimum = 0.5f;
    float speedMaximum = 1.0f;
    float spreadDegrees = 15.0f;
    float temperatureMinimum = 293.15f;
    float temperatureMaximum = 293.15f;
    float radiusMinimum = 0.0005f;
    float radiusMaximum = 0.001f;
    // MP3c (MD22): kg/s of mist from this emitter's aerosols (0: their physical mass).
    float aerosolMassRate = 0.0f;
    // MP6 feedback: the AIR mist density its cloud settles at (0: no limit).
    float aerosolDensityLimit = 0.0f;
    // MP3: two-way coupling, air heating (K above the air), fold and fade distances (m; 0: none).
    bool twoWay = false;
    float airHeating = 0.0f;
    float foldDistance = 0.0f;
    float fadeDistance = 0.0f;
    float parcelFoldSpeed = 1.0f;
    // MP4 (design §9 Lift): instead of emitting at its rate, the emitter lifts its substance off the surfaces in its shape where the air
    // is fast enough.
    bool liftFromSurfaces = false;
};

// MP4: a substance row's impact mark: its decal material (asset reference; empty: none), size (m across) and lifetime (s), and the
// spawn template Engine registered for it (UINT32_MAX until then; MatterSubstanceGpu::markTemplate).
struct MatterSubstanceMark
{
    std::string decalMaterial;
    float size = 0.05f;
    float lifetime = 30.0f;
    std::uint32_t templateID = UINT32_MAX;
};

// MP4 (MD17): a Matter Surface component's world box (the object's bounds) and its temperature (K).
struct MatterTemperatureBox
{
    Vector3 minimum;
    Vector3 maximum;
    float kelvin = 293.15f;
    // AIR humidity H3: the surface's thermal mass (J/m^2 K) for AIR's surface skin (AirSkinBox).
    float thermalMass = 200000.0f;
};

struct MatterFrameInput
{
    std::vector<MatterVolumeInput> volumes;
    std::vector<MatterEmitterInput> emitters;
    // Row i is substance index i (at most 256). Colors already in the working color space.
    std::vector<MatterSubstanceGpu> substances;
    // Seconds the simulation advances this frame (0 while paused: positions still follow the camera).
    float deltaSeconds = 0.0f;
    // The wind where AIR does not reach (the Weather's near-surface wind, else the scene's ambient wind) and the air's temperature.
    Vector3 ambientWind{0.0f, 0.0f, 0.0f};
    float ambientTemperature = 293.15f;
    // MP1: the wind's gust strength (AirSimulationSettings: 0-2; with the wind's speed it drives the sub-grid turbulence) and the
    // ambient relative humidity (0-1; the droplets' evaporation).
    float gustStrength = 0.0f;
    float humidity = 0.5f;
    // MP2: the resident sprite atlases the substance rows name (MatterSubstanceGpu::spriteTexture), read by the draws.
    std::vector<Texture*> spriteTextures;
    // MP4: per substance row, its impact mark (Engine fills templateID); the surface temperature boxes (at most
    // MatterReference::TemperatureBoxes); whether deposits, lifts, condensation and beads change the accumulation (a game session:
    // Play or a packaged game).
    std::vector<MatterSubstanceMark> marks;
    std::vector<MatterTemperatureBox> temperatureBoxes;
    bool surfacesLive = false;
    // MP5 (design 12.1, MD12): impacts are summed into audio cells and read back for the sounds (a game session with audio running).
    bool audioLive = false;
    // MP6 (design §11): the weather volume's precipitation (MatterReference::Precipitation; 0: none), its rate (mm/h of water) and the
    // air's temperature (K), and the rain and snow rows Engine placed (UINT32_MAX: none; EngineSubstanceRows).
    std::uint32_t weatherKind = 0;
    float weatherMmPerHour = 0.0f;
    float weatherTemperature = 273.15f;
    std::uint32_t weatherRainRow = UINT32_MAX;
    std::uint32_t weatherSnowRow = UINT32_MAX;
};

// MP6: the substance rows Engine adds to a frame (weather, impact spray) sit at fixed indices at the top of the table, so a particle
// keeps its substance when the scene's own rows change under it (a level's substances load, a substance is added): a row appended
// after the scene's would turn every live particle of it into the scene's next new substance. The rows between the scene's and these
// are blank (no particle uses them). Row 255 stays unused: an 8-bit "no row" in the splash requests.
namespace EngineSubstanceRows
{
    inline constexpr std::uint32_t Spray = 251;
    inline constexpr std::uint32_t WeatherSplash = 252;
    inline constexpr std::uint32_t Rain = 253;
    inline constexpr std::uint32_t Snow = 254;
    // The scene's rows must stay below this for Engine to add its own.
    inline constexpr std::uint32_t First = Spray;

    // Puts `row` at `index`, padding with blank rows. False (nothing placed) when the scene's rows reach the reserved ones.
    inline bool Place(std::vector<MatterSubstanceGpu>& substances, std::uint32_t index, const MatterSubstanceGpu& row, std::size_t sceneRows)
    {
        if(sceneRows > First || index < First || index >= 255)
        {
            return false;
        }

        if(substances.size() <= index)
        {
            substances.resize(index + 1);
        }

        substances[index] = row;
        return true;
    }
}

// MP6 (design 12.2, Save State): one particle of a volume whose Save option is on, as a saved game keeps it (world position; its
// substance row of the frame it was read in, which Engine maps to the substance's reference).
struct MatterSavedParticle
{
    float position[3] = {0.0f, 0.0f, 0.0f};
    float velocity[3] = {0.0f, 0.0f, 0.0f};
    float radius = 0.0f;
    float mass = 0.0f;
    float temperature = 0.0f;
    float age = 0.0f;
    float aux = 0.0f;
    std::uint32_t multiplicity = 1;
    std::uint32_t flags = 0;
    std::uint32_t seed = 0;
    std::uint32_t slideNormal = 0;
    std::uint32_t substance = 0;
};

struct MatterSavedVolume
{
    std::uint64_t key = 0;
    std::vector<MatterSavedParticle> particles;
};

// MP5: one simulated frame's impact audio as read back (MatterGpu::Audio), two frames late: the seconds it covered, the camera cell its
// entries' coordinates are relative to, the header counters, its entries and heroes.
struct MatterAudioFrame
{
    float seconds = 0.0f;
    std::int32_t cameraCell[3] = {0, 0, 0};
    std::uint32_t impacts = 0;
    std::uint32_t outOfRange = 0;
    std::uint32_t entriesDropped = 0;
    std::uint32_t heroesDropped = 0;
    std::vector<MatterAudioEntryGpu> entries;
    std::vector<MatterAudioHeroGpu> heroes;
};

// MP4: the surface writes read back with a frame's records (MatterGpu::Surface header words).
struct MatterSurfaceCounters
{
    std::uint32_t records = 0;
    std::uint32_t recordsDropped = 0;
    std::uint32_t deposits = 0;
    std::uint32_t depositsDropped = 0;
    std::uint32_t marks = 0;
    std::uint32_t marksSkipped = 0;
    std::uint32_t lifted = 0;
    std::uint32_t condensed = 0;
    std::uint32_t settled = 0;
    std::uint32_t beads = 0;
    std::uint32_t canvasDabs = 0;
    // AIR humidity H4: AIR's surface skin drying entries that took wetness.
    std::uint32_t dried = 0;
    // Engine's side (EngineMatterSurfaces.cpp): canvas tiles Matter owns now, and canvas dabs sent to the volume instead (no tile
    // allowed this frame, or none free), over the session.
    std::uint32_t canvasTilesOwned = 0;
    std::uint64_t canvasToVolume = 0;
};

// The renderer's counters (read back two frames late), per volume and in all.
struct MatterVolumeStatistics
{
    std::uint64_t key = 0;
    std::uint32_t live = 0;
    std::uint32_t capacity = 0;
    std::uint32_t spawned = 0;
    std::uint32_t killed = 0;
    std::uint32_t evicted = 0;
    std::uint32_t dropped = 0;
    std::uint32_t collided = 0;
    std::uint32_t resting = 0;
    // MP1: this frame's evaporated mass (nanograms), phase changes, combustion outcomes, splashes and hero rays; the tier the volume
    // ran at (MatterReference::Tier).
    std::uint32_t evaporatedNanograms = 0;
    std::uint32_t phaseChanges = 0;
    std::uint32_t burned = 0;
    std::uint32_t splashes = 0;
    std::uint32_t rays = 0;
    std::uint32_t tier = 0;
    // MP2: hero sun shadow rays traced for the volume's particles.
    std::uint32_t sunShadows = 0;
    // MP3a: this frame's aerosol folds (new particles that went into AIR mist) and glint motes spawned.
    std::uint32_t aerosols = 0;
    std::uint32_t glints = 0;
    // MP3: this frame's folds into AIR mist (Fold edge, eviction, fold distance), unfolded particles, and two-way particles that pushed
    // the air.
    std::uint32_t folded = 0;
    std::uint32_t unfolded = 0;
    std::uint32_t coupled = 0;
    // No pool range could be found for the volume's capacity (the pool is full): it simulates nothing.
    bool unplaced = false;
};

struct MatterStatistics
{
    std::vector<MatterVolumeStatistics> volumes;
    std::uint32_t live = 0;
    std::uint32_t capacity = MatterGpu::PoolCapacity;
    std::uint32_t reserved = 0;
    std::uint32_t activeVolumes = 0;
    std::uint32_t activeEmitters = 0;
    // Frames that recorded Matter work, and dispatches recorded in the last one (0 with no volume).
    std::uint64_t frames = 0;
    std::uint32_t dispatchesLastFrame = 0;
    // MP1: hero rays claimed in all (of MatterGpu::RayBudget a frame), volumes per tier this frame (Full, Half, Coast, Frozen).
    std::uint32_t rays = 0;
    std::uint32_t tierCounts[4] = {0, 0, 0, 0};
    // MP2: hero sun shadow rays in all (of MatterGpu::SunShadowBudget a frame).
    std::uint32_t sunShadows = 0;
    std::uint64_t gpuBytes = 0;
    // MP3a (MD21): this frame's aerosol folds and glint motes spawned in all; whether the AIR source buffer was live; its touched cells
    // and folds dropped (a full table) this frame, and the cells (and their quantity, density x m^3) AIR could not place, in all.
    std::uint32_t aerosols = 0;
    std::uint32_t glints = 0;
    // MP3: folds, unfolded particles and two-way particles in all this frame.
    std::uint32_t folded = 0;
    std::uint32_t unfolded = 0;
    std::uint32_t coupled = 0;
    bool airSources = false;
    std::uint32_t sourceCells = 0;
    std::uint32_t sourceDropped = 0;
    std::uint32_t sourceLostCells = 0;
    float sourceLostQuantity = 0.0f;
    // MP4: the last read-back frame's surface writes, and whether the frame's surfaces were live (a game session).
    MatterSurfaceCounters surfaces;
    bool surfacesLive = false;
    // MP4: every read-back frame's surface counters summed since the system started (diagnostics).
    MatterSurfaceCounters surfaceTotals;
    // MP5 (MD9): the ember light block's records this frame (0: no block), and the last read-back frame's glowing clusters, the lights
    // selected from them and the glowing particles dropped (a full cluster table).
    std::uint32_t emberLights = 0;
    std::uint32_t emberClusters = 0;
    std::uint32_t emberSelected = 0;
    std::uint32_t emberDropped = 0;
    // MP5 (MD12): whether impact audio ran, and the last read-back frame's impacts, audio entries, heroes and drops.
    bool audioLive = false;
    std::uint32_t audioImpacts = 0;
    std::uint32_t audioEntries = 0;
    std::uint32_t audioHeroes = 0;
    std::uint32_t audioDropped = 0;
    // MP5: the looping impact sounds playing (Engine's, EngineMatterAudio.cpp).
    std::uint32_t audioLoops = 0;
    // MP6 (design 12.3): the spawn threads of the last simulated frame (of MatterGpu::MaximumSpawnsPerFrame) and the emitter slots in
    // use (of MatterGpu::MaximumEmitters); whether the Editor's Matter clock is paused.
    std::uint32_t spawnThreads = 0;
    std::uint32_t emitterSlots = 0;
    bool paused = false;
    // MP6 (design §11): the weather volume's precipitation (MatterReference::Precipitation), rate (mm/h), the particles it aims for,
    // its live count (last read back) and the real drops a near drop stands for.
    std::uint32_t weatherKind = 0;
    float weatherMmPerHour = 0.0f;
    std::uint32_t weatherTarget = 0;
    std::uint32_t weatherLive = 0;
    float weatherRealPerDrop = 0.0f;
    // MP6 (design 12.2): volumes folded into AIR's mist as their level unloaded, and saved particles restored, since the system started.
    std::uint32_t unloadFolds = 0;
    std::uint64_t restored = 0;
};
