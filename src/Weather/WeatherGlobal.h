#pragma once

// Atmosphere and weather S-20 (A3; DESIGN.md §4.2, §4.4, §4.5): the Global tier. A latitude-longitude grid (128 x 64 at 2.8
// degrees, 10 levels to 100 hPa, 20-minute steps, polar filter poleward of 50 degrees) with the shared dynamical core and column
// physics under the daily-mean sun for the date. The general circulation (jets, trades, storm tracks, the ITCZ) emerges from the
// heating by latitude and season, the land-sea contrast and the mountains.
//
// Starting state: the climate bake (assets/Weather/Planet/<planet>.global: monthly snapshots of a spun-up year) for the date, plus the
// seed's perturbation; without a bake, rest and the zonal climatology. Same binary, same seed, same inputs: the same weather (fixed
// partitioning: every cell's update reads only the previous stage).

#include "Weather/WeatherDynamics.h"
#include "Weather/WeatherPlanet.h"

#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <memory>
#include <string>
#include <vector>

namespace Weather
{
    struct GlobalConfig
    {
        int nx = 128;
        int ny = 64;
        int levels = 10;
        double topPressure = 10000.0;
        double stretch = 1.3;
        double stepSeconds = 1200.0;
        // The date at weather time 0 (day of the year advances with the weather clock; no leap years).
        int month = 6;
        int day = 21;
        // Days added to the date (negative: earlier; a run-up that ends on the date).
        double dayOffset = 0.0;
        std::uint64_t seed = 1;
        double perturbationK = 0.5;
        double seaSurfaceAnomalyK = 0.0;
        double temperatureOffsetK = 0.0;
        double humidityScale = 1.0;
        bool slabOcean = false;
        // Dynamics tuning (DynamicsParameters). Follow-up items 1/3: 0.01 and 0.02 (were 0.04 and 0.05): with the sponge off the
        // mid-latitudes, the lighter filters let the eddies grow to Earth-like strength (120-day climate: jets at 38 N / 30 S, storm
        // tracks at 49 N / 55 S, lows to 964 hPa); the run stays stable.
        double smoothing = 0.01;
        double divergenceDamping = 0.02;
        // The top sponge (eddies relaxed toward the zonal mean): its depth in levels and its time scale at the top level (s).
        int spongeLevels = 2;
        double spongeTime = 6.0 * 3600.0;
        // Follow-up items 1/3: the sponge only over the polar caps (DynamicsParameters::polarSponge).
        bool polarSponge = true;
    };

    struct GlobalStatistics
    {
        double dynamicsMilliseconds = 0.0;
        double physicsMilliseconds = 0.0;
        std::uint64_t steps = 0;
    };

    class GlobalWeather
    {
    public:
        GlobalWeather(const GlobalConfig& config, std::shared_ptr<const Planet> planet);

        const GlobalConfig& Config() const
        {
            return m_config;
        }

        // Rest and the zonal climatology for the date, plus the seed's perturbation.
        void Initialize();
        // From a bake file's snapshot nearest the date (any year), then the seed's perturbation; the clock starts at 0 on the
        // configured date. False (and `error`) when the file is missing, invalid or for another grid.
        bool InitializeFromBake(const std::filesystem::path& bakeFile, double* snapshotDay = nullptr, std::string* error = nullptr);
        bool InitializeFromBake(std::istream& stream, double* snapshotDay = nullptr, std::string* error = nullptr);

        void Step(const ParallelRunner& run);
        void RunDays(double days, const ParallelRunner& run);

        double TimeSeconds() const
        {
            return m_time;
        }

        // Fractional day of the year now (1-366).
        double DayOfYear() const;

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

        const GlobalStatistics& Statistics() const
        {
            return m_statistics;
        }

        // The column at a latitude and longitude (bilinear between the four nearest cells, on the Global levels): the Regional tier's
        // boundary.
        void SampleSounding(double latitudeDegrees, double longitudeDegrees, Sounding& sounding) const;

        // Precipitation (kg/m^2) and cover (summed per step, any slot's maximum) accumulated per column since the last reset.
        void ResetAccumulators();
        const std::vector<double>& AccumulatedPrecipitation() const
        {
            return m_precipitation;
        }

        const std::vector<double>& AccumulatedCover() const
        {
            return m_cover;
        }

        int AccumulatedSteps() const
        {
            return m_accumulatedSteps;
        }

        // A5: climate inputs changed during the run; saves (raw, exact: the same configuration on load).
        void AdjustClimate(double seaChangeK, double airChangeK, double humidityRatio);
        void Save(std::ostream& stream) const;
        // Follow-up item 2: rounds the state to the save's precision (SnapToSavePrecision) before a save.
        void SnapToSavePrecision();
        bool Load(std::istream& stream);

        // Bake files: a header and snapshots (state and the surfaces' changing values), quantized, each stored as differences between
        // neighbouring cells compressed with zstd (version 2; ~0.4 MiB a snapshot, the values as version 1's).
        static bool WriteBakeHeader(std::ostream& stream, const GlobalConfig& config, std::uint32_t snapshots);
        void WriteSnapshot(std::ostream& stream) const;
        // Rewrites a version 1 bake as version 2 (the same values; each snapshot is decoded again and compared before it is written).
        static bool UpgradeBake(std::istream& from, std::ostream& to, std::string* error = nullptr);

    private:
        void BuildSurfaces();
        void UpdateSea();
        bool ReadSnapshot(std::istream& stream, double& dayOfYear);
        // One snapshot's quantized values in the plain (version 1) layout, which WriteSnapshot/ReadSnapshot encode and decode.
        void WritePlainSnapshot(std::ostream& stream) const;
        bool ReadPlainSnapshot(std::istream& stream, double& dayOfYear);
        void Perturb();

        GlobalConfig m_config;
        std::shared_ptr<const Planet> m_planet;
        std::unique_ptr<DynamicalCore> m_core;
        std::unique_ptr<ColumnPhysics> m_physics;
        AtmosphereState m_state;
        ColumnOutputs m_outputs;
        double m_time = 0.0;
        double m_startDay = 172.0;
        double m_seaDay = -1.0;
        GlobalStatistics m_statistics;
        std::vector<double> m_precipitation;
        std::vector<double> m_cover;
        int m_accumulatedSteps = 0;
    };
}
