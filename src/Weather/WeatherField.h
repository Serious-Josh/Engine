#pragma once

// Atmosphere and weather S-20 (build/atmosphere/DESIGN.md §5, AT8): the Weather Field, the one contract between every weather source
// (the simulation, a pinned profile, Force volumes) and its readers (the cloud renderer, WeatherAt, the couplings). The cloud renderer
// reads only this.
//
// Coordinates: world kilometres on the horizontal plane (x, z), the World's origin at (0, 0). The sources convert from their own
// frames (the simulation's east/north tangent plane) when they write. Heights are kilometres above sea level.
//
// Area (§5.1): a Local grid (96 x 96 texels of 2 km around the World), a coarser Regional grid beyond it (128 x 128 of 20 km), and
// beyond that one mean column. Samples blend Local into Regional over the Local grid's outer two texels and Regional into the mean over
// its outer two, so there is no hard edge.
//
// Cloud slots (§5.1): S1 boundary-layer convective (Cu -> Cb), S2 low stratiform (St, Sc, Ns), S3 mid (Ac, As), S4 high (Ci, Cs,
// Cc), S5-S8 free (extra authored layers). Each slot that holds clouds has an appearance: the renderer layer it draws as (kind, type,
// density, noise scales, lighting); the texels give the per-column base, depth, cover, instability, precipitation, wind, shear and
// form (the type within the slot's family). The renderer keeps everything below a texel: where each cloud is, its shape and detail.

#include "Scene/PhysicalSkySettings.h"
#include "Scene/WeatherSettings.h"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace Weather
{
    inline constexpr std::size_t SlotCount = 8;
    inline constexpr std::size_t PrimarySlotCount = 4;
    // The field drives at most this many renderer layers: every slot (2026-12-18, Josh: the sim drives all the layers; it was the
    // first four). The renderer draws up to PhysicalSkySettings::MaximumCloudLayers (10); SkyClouds.hlsli's SKY_CLOUD_FIELD_LAYERS
    // and SkyAtmosphere.cpp's field means match this.
    inline constexpr std::size_t RenderLayerCount = SlotCount;

    enum class Slot : std::uint8_t
    {
        Convective,
        LowStratiform,
        Mid,
        High,
        Free5,
        Free6,
        Free7,
        Free8
    };

    // The ten cloud genera (§5.2), the physics' classification of a slot's column. The renderer's types are fewer (CloudType); the
    // genus picks the type and the slot's form (CloudGenusForm).
    enum class CloudGenus : std::uint8_t
    {
        None,
        Cumulus,
        CumulusCongestus,
        Cumulonimbus,
        Stratus,
        Stratocumulus,
        Nimbostratus,
        Altocumulus,
        Altostratus,
        Cirrus,
        Cirrocumulus,
        Cirrostratus
    };

    const char* CloudGenusName(CloudGenus genus);

    // The slot a cloud type belongs to in a pinned stack (Automatic resolves first): Cumulus/Cumulonimbus S1, Stratus/Stratocumulus S2,
    // Altocumulus S3, Cirrus S4.
    Slot SlotForCloudType(CloudType type);

    // One slot of one column. Heights in km above sea level; wind in world m/s (x, z).
    struct SlotSample
    {
        float baseKm = 0.0f;
        float depthKm = 0.0f;
        float cover = 0.0f;
        // 0-1: S1 CAPE-normalised (CAPE / 2500 J/kg), S3/S4 the layer's instability (cellular Ac/Cc against smooth As/Cs).
        float instability = 0.0f;
        // Precipitation falling from this slot's cloud (mm/h of water).
        float precipitationMmPerHour = 0.0f;
        float windX = 0.0f;
        float windZ = 0.0f;
        // Wind shear over the slot's depth (m/s per km): leaning towers.
        float shear = 0.0f;
        // S1: the anvil's spread (0-1); S4: the ice sheet's streakiness.
        float anvil = 0.0f;
        // The cloud's extinction relative to the slot appearance's density (a transition between two stacks fades it).
        float densityScale = 1.0f;
        CloudGenus genus = CloudGenus::None;

        bool operator==(const SlotSample&) const = default;
    };

    // The near-surface weather of a column (§5.1 ground channels).
    struct GroundSample
    {
        // mm/h of water reaching the ground as rain and as snow.
        float rainMmPerHour = 0.0f;
        float snowMmPerHour = 0.0f;
        // 0-1: how wet the ground is; snow cover 0-1 (1: fully covered).
        float wetness = 0.0f;
        float snowCover = 0.0f;
        // 10 m wind (world m/s), 2 m temperature (K), relative humidity (0-1), surface pressure (Pa).
        float windX = 0.0f;
        float windZ = 0.0f;
        float temperatureK = 288.15f;
        float relativeHumidity = 0.6f;
        float pressurePa = 101325.0f;
        // Fog: the near-surface extinction (per metre; 0: none; 0.003: ~1 km visibility).
        float fogExtinctionPerMeter = 0.0f;
        // The mixed layer's depth (metres above the ground): the haze top, the inversion capping fair-weather cumulus.
        float boundaryLayerHeightMeters = 1000.0f;
        // 0-1: how likely lightning is in the column (CAPE, ice and precipitation in S1).
        float lightning = 0.0f;
        // Surface-based convective available potential energy (J/kg) and the total cloud cover seen from the ground (0-1).
        float capeJoulesPerKilogram = 0.0f;
        float totalCover = 0.0f;
        // Gustiness: the boundary layer's turbulent wind (m/s, a standard deviation).
        float gustMetersPerSecond = 0.0f;

        bool operator==(const GroundSample&) const = default;
    };

    // A regular grid of columns in world km: texel (i, j) covers [originX + i cell, originX + (i + 1) cell] x the same in z.
    struct Grid
    {
        int width = 0;
        int height = 0;
        double originXKm = 0.0;
        double originZKm = 0.0;
        double cellKm = 1.0;
        // [slot][j][i] and [j][i].
        std::vector<SlotSample> slots;
        std::vector<GroundSample> ground;

        bool Empty() const
        {
            return width <= 0 || height <= 0;
        }

        std::size_t ColumnIndex(int i, int j) const
        {
            return std::size_t(j) * std::size_t(width) + std::size_t(i);
        }

        SlotSample& SlotAt(std::size_t slot, int i, int j)
        {
            return slots[slot * std::size_t(width) * std::size_t(height) + ColumnIndex(i, j)];
        }

        const SlotSample& SlotAt(std::size_t slot, int i, int j) const
        {
            return slots[slot * std::size_t(width) * std::size_t(height) + ColumnIndex(i, j)];
        }

        // Resizes and fills every column with the given samples.
        void Allocate(int newWidth, int newHeight, double newOriginXKm, double newOriginZKm, double newCellKm);
    };

    // A5 Editor views. The air column at one place (the sounding view): levels top to bottom, pressure (Pa), temperature (K), vapour
    // and cloud water (kg/kg).
    struct ColumnProfile
    {
        double xKm = 0.0;
        double zKm = 0.0;
        double surfacePressurePa = 101325.0;
        double elevationMeters = 0.0;
        std::vector<double> pressurePa;
        std::vector<double> temperatureK;
        std::vector<double> vapor;
        std::vector<double> cloud;
    };

    // The Global tier at a glance (the map view's globe): latitude-longitude cells, rows south to north, columns from 180 W; the lowest
    // level's wind (m/s east, north) and temperature, sea-level pressure (hPa), precipitation (mm/day) and total cloud cover (0-1).
    struct GlobalView
    {
        int width = 0;
        int height = 0;
        double dayOfYear = 0.0;
        std::vector<float> seaLevelPressureHpa;
        std::vector<float> windEast;
        std::vector<float> windNorth;
        std::vector<float> temperatureK;
        std::vector<float> precipitationMmPerDay;
        std::vector<float> cover;
    };

    // One state of the field, at one weather time.
    struct State
    {
        static constexpr int LocalSize = 96;
        static constexpr double LocalCellKm = 2.0;
        static constexpr int RegionalSize = 128;
        static constexpr double RegionalCellKm = 20.0;

        // Weather time (seconds since the session's start) this state describes.
        double timeSeconds = 0.0;
        // Per slot: whether it holds clouds anywhere, and the renderer layer it draws as.
        std::array<bool, SlotCount> slotActive{};
        std::array<CloudLayerSettings, SlotCount> appearance{};
        // A pinned stack's order of each slot's layer (-1: not from a stack). When every drawn slot has one, the renderer layers keep
        // the stack's order (a pinned stack draws exactly as the sky's own layers); otherwise they go by base.
        std::array<int, SlotCount> stackIndex{-1, -1, -1, -1, -1, -1, -1, -1};
        // Local and Regional grids (either may be empty: then the next coarser one is read there), and the mean column beyond.
        Grid local;
        Grid regional;
        std::array<SlotSample, SlotCount> meanSlots{};
        GroundSample meanGround;
        // True when every column of every active slot equals the mean (a pinned stack without volumes): the renderer can then draw the
        // appearance layers as they are, without reading the field.
        bool uniform = true;
        // Simulated weather only, for the Editor: the Global tier (shared between states until it steps) and the column the Editor
        // asked for (SimulatedSource::RequestProfile).
        std::shared_ptr<const GlobalView> global;
        std::shared_ptr<const ColumnProfile> profile;

        bool operator==(const State&) const = default;
    };

    // A field sample at a world position: every slot and the ground.
    struct Sample
    {
        std::array<SlotSample, SlotCount> slots{};
        GroundSample ground;
    };

    // The column at world (x, z) km in one state (bilinear inside each grid, blended across their edges).
    Sample SampleState(const State& state, double xKm, double zKm);
    // Between two states (t 0: `from`, 1: `to`; continuous values interpolate, the genus is the nearer state's).
    Sample SampleBetween(const State& from, const State& to, double t, double xKm, double zKm);
    Sample Lerp(const Sample& from, const Sample& to, float t);
    // One slot between two columns (a cloudless side takes the cloudy side's heights; the genus switches at the middle).
    SlotSample LerpSlotSample(const SlotSample& from, const SlotSample& to, float t);
    // The ground weather between two samples (every value linear).
    GroundSample LerpGroundSample(const GroundSample& from, const GroundSample& to, float t);

    // A pinned stack (§7): each layer in its type's slot (a second layer of the same slot goes to the first free slot), every column its
    // own values, the ground calm and dry (pinned skies carry no ground weather), the cover reported as the layers' combined cover.
    State BuildPinnedState(const std::vector<CloudLayerSettings>& layers, double timeSeconds);

    // A pinned stack placed in given slots (a transition keeps each layer in its slot). `order` is each slot's stack index (-1: empty).
    using SlotLayers = std::array<std::optional<CloudLayerSettings>, SlotCount>;
    State BuildPinnedSlots(const SlotLayers& layers, const std::array<int, SlotCount>& order, double timeSeconds);

    // Which slot each of a stack's layers goes to (each to its type's slot, a repeat to the first free slot S5-S8): [slot] = layer
    // index or -1.
    std::array<int, SlotCount> AssignSlots(const std::vector<CloudLayerSettings>& layers);

    // The slot values a layer stands for (base, depth, cover; instability and form from its type; the wind from its own).
    SlotSample SlotFromLayer(const CloudLayerSettings& layer);

    // Resolves a profile name (scene profiles first, then the built-in library); null when it names nothing.
    using ProfileResolver = std::function<const WeatherProfile*(const std::string& name)>;

    // The weight (0-1) of a volume at world (x, z) metres, ignoring height (the field is a 2D map of columns).
    float VolumeWeight(const WeatherVolume& volume, double xMeters, double zMeters);

    // Applies the enabled Force volumes in priority order (the highest last): inside each, every slot moves toward the volume
    // profile's stack by the volume's weight (slots the stack leaves empty clear). Materialises the Local and Regional grids when the
    // state is uniform and any volume reaches them, so the renderer reads the field there.
    void ApplyForceVolumes(State& state, const std::vector<WeatherVolume>& volumes, const ProfileResolver& resolveProfile);

    // ---- The renderer's view (SkyAtmosphere reads this) ----------------------------------------------------------------------------

    // The field packed for the GPU: per render layer two half-float RGBA texels per column,
    //   part 0  base (km), depth (km), cover, form (the type within the slot family, 0-1)
    //   part 1  instability, precipitation (mm/h), anvil, density scale
    // in [layer][part][row][column] order (RenderLayerCount x 2 slices), for the Local and the Regional grid, and the mean column.
    struct GpuGrid
    {
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        float originXKm = 0.0f;
        float originZKm = 0.0f;
        float cellKm = 1.0f;
        std::vector<std::uint16_t> texels;
    };

    struct GpuState
    {
        static constexpr std::uint32_t PartsPerLayer = 2;
        static constexpr std::uint32_t Slices = std::uint32_t(RenderLayerCount) * PartsPerLayer;

        GpuGrid local;
        GpuGrid regional;
        // [layer][part] RGBA, the mean column (32-bit floats).
        std::array<std::array<std::array<float, 4>, PartsPerLayer>, RenderLayerCount> mean{};
    };

    // The form of a genus within its slot family: S1 Cu 0, congestus 0.5, Cb 1; S2 St 0, Sc 1, Ns 0; S3 Ac 0, As 1; S4 Ci 0, Cc 0.5,
    // Cs 1.
    float CloudGenusForm(CloudGenus genus);

    // The renderer layers a state draws (§5.1 mapping): the active slots ordered by their mean base, at most RenderLayerCount (every
    // slot). Each layer is the slot's appearance with the envelope altitude and thickness given
    // (the caller keeps envelopes stable) and the mean cover.
    struct RenderPlan
    {
        std::vector<std::size_t> slots;
    };
    RenderPlan PlanRenderLayers(const State& state);

    // The lowest base and highest top (km) a slot reaches anywhere in the state where its cover is above zero; false when nowhere.
    bool SlotExtent(const State& state, std::size_t slot, float& lowestBaseKm, float& highestTopKm);

    // `densityFactor` (per render layer, optional): scales each column's density scale (the state's appearance density over the
    // renderer layer's).
    GpuState PackForGpu(const State& state, const RenderPlan& plan, const std::array<float, RenderLayerCount>* densityFactor = nullptr);

    std::uint16_t FloatToHalf(float value);
    float HalfToFloat(std::uint16_t value);

    // What a frame hands the renderer (Renderer options): the layers to draw (replacing the sky's own, with stable envelopes), their
    // wind drift, and, when the field is not uniform, the two packed states the clouds interpolate between.
    struct RenderFrame
    {
        std::vector<CloudLayerSettings> layers;
        // Per layer, the wind drift as a function of the renderer's sky clock T (seconds): offset = base - speed T / 1000 x (cos, sin)
        // of the direction (world km), the renderer's own formula with a base that keeps the drift continuous when the wind changes
        // (0 while it never has, so a pinned stack drifts exactly as the sky's own layers). The speed is the wind times the time scale
        // (m/s of the sky clock), also the history's reprojection speed; the direction is the one the clouds move toward (degrees from
        // +x toward +z).
        std::array<std::array<double, 2>, RenderLayerCount> windBaseKm{};
        std::array<float, RenderLayerCount> windSpeedMetersPerSecond{};
        std::array<float, RenderLayerCount> windDirectionDegrees{};
        // Whether the field's form drives the type within the layer's slot family (simulated slots).
        std::array<bool, RenderLayerCount> formDriven{};
        bool fieldActive = false;
        // The older and the newer state, their generations (the renderer uploads a state once per generation), and the blend
        // between them (0: older, 1: newer).
        std::shared_ptr<const GpuState> older;
        std::shared_ptr<const GpuState> newer;
        std::uint64_t olderGeneration = 0;
        std::uint64_t newerGeneration = 0;
        float blend = 1.0f;
    };
}
