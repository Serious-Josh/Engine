#pragma once

// Atmosphere and weather S-20 (A2, A4; DESIGN.md §4.2): a limited-area tier. A tangent-plane grid centred on the World's latitude and
// longitude, the shared dynamical core and column physics, terrain and surfaces from the planet, and edges relaxed toward a boundary
// state (Davies): a fixed climatological background until a coarser tier drives it (A4).
//   Local     96 x 96 cells of 2 km (192 km), 32 levels to 100 hPa (~16 km), 45 s steps, the scene's sun.
//   Regional  128 x 128 cells of 20 km (2560 km), 16 levels, 150 s steps, the planet's sun for the weather clock.
// The grid's rows run south to north and its columns west to east; the World's north direction rotates it into world space when the
// field is filled.

#include "Weather/WeatherDynamics.h"
#include "Weather/WeatherField.h"
#include "Weather/WeatherPlanet.h"

#include <array>
#include <cstdint>
#include <functional>
#include <iosfwd>
#include <memory>
#include <optional>
#include <vector>

struct WeatherClimate;
struct WeatherVolume;

namespace Weather
{
    struct AreaConfig
    {
        int size = 96;
        double cellMeters = 2000.0;
        int levels = 32;
        double topPressure = 10000.0;
        // Level spacing: sigma = 1 - (1 - eta)^stretch (thin near the ground).
        double stretch = 1.8;
        double stepSeconds = 45.0;

        double latitudeDegrees = 47.0;
        double longitudeDegrees = 8.0;
        double northDegrees = 0.0;
        int month = 6;
        int day = 21;
        // The local solar hour at weather time 0.
        double startHour = 9.0;
        std::uint64_t seed = 1;
        // The seed's random boundary-layer temperature perturbation (K, AT6).
        double perturbationK = 0.2;
        // Climate inputs (§7).
        double seaSurfaceAnomalyK = 0.0;
        double temperatureOffsetK = 0.0;
        double humidityScale = 1.0;
        bool slabOcean = false;
        // Local: the sun comes from the scene (SetSceneSun); Regional: from the planet's clock.
        bool sceneSun = true;
        // The background's low-level wind (east, north m/s); default: the climate's for the latitude.
        std::optional<std::array<double, 2>> backgroundWind;

        static AreaConfig Local();
        static AreaConfig Regional();
    };

    // A cell's surface by its position (east and north metres from the centre, latitude and longitude): the planet's by default. Tests
    // and Nudge volumes replace or adjust it.
    using SurfaceProvider = std::function<Surface(double eastMeters, double northMeters, double latitudeDegrees, double longitudeDegrees)>;

    struct AreaStatistics
    {
        double dynamicsMilliseconds = 0.0;
        double physicsMilliseconds = 0.0;
        double fillMilliseconds = 0.0;
        int substeps = 0;
        std::uint64_t steps = 0;
    };

    class AreaWeather
    {
    public:
        AreaWeather(const AreaConfig& config, std::shared_ptr<const Planet> planet, SurfaceProvider surfaces = {});

        const AreaConfig& Config() const
        {
            return m_config;
        }

        // The background state (climatology for the date; balanced geostrophic wind) on every cell, the boundary set to it, and a
        // seeded perturbation of the boundary layer.
        void Initialize();

        // The boundary the edges relax toward (a coarser tier's state interpolated onto this grid). Default: the initial background
        // plus the changes of reference columns (one per surface family: sea, land, ice) run with the same physics, so the edges
        // follow the day and the night instead of holding the starting air.
        void SetBoundary(const AtmosphereState& boundary);
        const AtmosphereState& Boundary() const
        {
            return m_boundary;
        }

        // One-way nesting (A4): a coarser tier's sounding at a cell's place (latitude, longitude, and east/north metres from this
        // grid's centre).
        using SoundingSampler = std::function<void(double latitudeDegrees, double longitudeDegrees, double eastMeters, double northMeters,
            Sounding& sounding)>;
        // The edge band's boundary from the coarser tier (every cell's state too when `everyCell`: the start from the coarser tier,
        // which replaces Initialize's background and needs no spin-up).
        void Nest(const SoundingSampler& sampler, bool everyCell);
        // This tier's column at east/north metres from its centre (bilinear, on its levels): the finer tier's boundary.
        void SampleSounding(double eastMeters, double northMeters, Sounding& sounding) const;

        // The scene's sun (world direction toward the sun, y up); nullopt: the planet's sun for the weather clock.
        void SetSceneSun(const std::optional<std::array<double, 3>>& direction);

        // Extra surface sources (Nudge volumes: heat, moisture, lift, surface type and roughness), per cell; recomputed by the owner.
        void SetNudges(const std::vector<WeatherVolume>& volumes);

        // A5 steering (DESIGN.md §7): the air is relaxed toward each entry's targets around its place (world x, z), with the entry's
        // ramp in weather hours (this tier's clock minus `clockOffsetSeconds`). Applied after each step's physics.
        struct SteeringTarget
        {
            WeatherTargets targets;
            double x = 0.0;
            double z = 0.0;
            double radius = 50000.0;
            double startHours = 0.0;
            double peakHours = 1.0;
            double endHours = 24.0;
            double strength = 0.5;
        };

        void SetSteering(std::vector<SteeringTarget> steering, double clockOffsetSeconds = 0.0);

        // A5: time-lapse coarsening restarts the tier from the coarser one at a later time (after Nest(..., true)).
        void SetTime(double seconds)
        {
            m_time = seconds;
        }

        // A5: climate inputs changed during the run (the state, its boundary and starting state, the base surfaces).
        void AdjustClimate(double seaChangeK, double airChangeK, double humidityRatio);
        // A5 saves: the tier's full state (same configuration on load; false and unchanged state stays usable only after a true).
        void Save(std::ostream& stream) const;
        // Follow-up item 2: rounds the state to the save's precision (SnapToSavePrecision) before a save.
        void SnapToSavePrecision();
        bool Load(std::istream& stream);
        // Follow-up item 2: the boundary state's values the dynamics reads (the edge band one cell wider than the nest fills, and the
        // sponge levels' winds everywhere), as indices into its centre, x-face and y-face arrays (pi: the band's columns). A save keeps
        // only these; the rest of the boundary state is never read.
        void BoundarySelection(std::vector<std::size_t>& columns, std::vector<std::size_t>& centers, std::vector<std::size_t>& uFaces,
            std::vector<std::size_t>& vFaces) const;
        // The ramp weight (0-1) of an entry at weather hours `hours`.
        static double SteeringRamp(const SteeringTarget& target, double hours);

        // Column spin-up before the first step (cheap: the reference columns only): runs them `seconds` with the planet's sun ending
        // at the start hour, then lays their change over every cell (temperature, moisture, condensate, ground temperatures), so the
        // first state already has a grown boundary layer and its clouds. Weather time stays 0.
        void SpinUp(double seconds);

        // One step of Config().stepSeconds.
        void Step(const ParallelRunner& run);

        double TimeSeconds() const
        {
            return m_time;
        }

        // Writes the tier's slots and ground into a field grid aligned with the world (nearest cell; the World's north rotates it),
        // the mean column into `meanSlots`/`meanGround`.
        void Fill(Grid& grid, std::array<SlotSample, SlotCount>& meanSlots, GroundSample& meanGround) const;

        // The column under world (x, z) metres (nearest cell), or false outside the grid.
        bool CellAt(double xMeters, double zMeters, int& i, int& j) const;

        const DynamicalCore& Core() const
        {
            return *m_core;
        }

        const AtmosphereState& State() const
        {
            return m_state;
        }

        AtmosphereState& MutableState()
        {
            return m_state;
        }

        const ColumnOutputs& Outputs() const
        {
            return m_outputs;
        }

        const ColumnPhysics& Physics() const
        {
            return *m_physics;
        }

        const AreaStatistics& Statistics() const
        {
            return m_statistics;
        }

        // East and north metres of a cell's centre from the grid's centre.
        double EastOf(int i) const;
        double NorthOf(int j) const;
        double LatitudeOf(int j) const;
        double LongitudeOf(int i, int j) const;

        // The climatological background column for a cell's surface (used by Initialize and by the coarser tiers' tests).
        void BackgroundColumn(const Surface& surface, double latitudeDegrees, double longitudeDegrees, Column& column,
            double& eastWind, double& northWind) const;

    private:
        void ApplySteering(double seconds, const ParallelRunner& run);
        struct Reference
        {
            Surface surface;
            Surface startSurface;
            Column initial;
            Column column;
            ColumnDiagnostics diagnostics;
        };

        Sunlight SunFor(int i, int j) const;
        void BuildReferences();
        void AdvanceReferences(double stepSeconds, const Sunlight& sun);
        void ApplyReferenceChanges(bool everyCell);

        AreaConfig m_config;
        std::shared_ptr<const Planet> m_planet;
        SurfaceProvider m_surfaces;
        std::unique_ptr<DynamicalCore> m_core;
        std::unique_ptr<ColumnPhysics> m_physics;
        AtmosphereState m_state;
        AtmosphereState m_boundary;
        AtmosphereState m_initial;
        bool m_externalBoundary = false;
        std::vector<Reference> m_references;
        std::vector<std::uint8_t> m_referenceOf;
        ColumnOutputs m_outputs;
        // The surfaces without nudges (nudges are reapplied onto them).
        std::vector<Surface> m_baseSurfaces;
        std::optional<std::array<double, 3>> m_sceneSun;
        std::vector<SteeringTarget> m_steering;
        double m_steeringOffset = 0.0;
        double m_time = 0.0;
        mutable AreaStatistics m_statistics;
    };
}
