#pragma once

// Atmosphere and weather S-20 (A1, DESIGN.md §4.3): the column physics every tier shares. One column of sigma levels (top to bottom)
// and its surface advance over one step by process splitting, each process exact or implicit over long steps:
//   1. radiation: shortwave (clear-sky transmission, water-vapour absorption, cloud reflection by the adding method) and longwave
//      (two bands, a water-vapour/CO2 band and a window, gray layers, two-stream);
//   2. surface: bulk fluxes with Louis stability, an implicit skin temperature (force-restore land, prescribed or slab sea), a soil
//      bucket, snow and surface water;
//   3. boundary layer: the mixed layer's depth (a parcel by day, a bulk Richardson number by night), mixing toward its mean, drag;
//   4. convection: an entraining mass-flux plume (simplified Tiedtke): deep with a CAPE closure, shallow (fair-weather cumulus) with
//      a boundary-layer closure; compensating subsidence, detrainment at the top, rain out of the updraft;
//   5. large-scale condensation (saturation adjustment) and the Sundqvist cloud cover;
//   6. Kessler-type microphysics: autoconversion, accretion, rain and snow falling (implicit), evaporation below cloud, melting.
// The diagnostics turn the column into the Weather Field's slots (S1-S4) and ground channels.

#include "Weather/WeatherField.h"
#include "Weather/WeatherGenera.h"

#include <cstdint>
#include <vector>

namespace Weather
{
    // Sigma levels: p = top + sigma (surface - top). Half levels k = 0 (top, sigma 0) to K (the ground, sigma 1).
    struct VerticalGrid
    {
        double topPressure = 10000.0;
        std::vector<double> sigmaHalf;

        int Levels() const
        {
            return int(sigmaHalf.size()) - 1;
        }

        // K levels, thin near the ground: sigma = 1 - (1 - eta)^stretch for eta = k / K.
        static VerticalGrid Stretched(int levels, double topPressure, double stretch);
    };

    enum class SurfaceKind : std::uint8_t
    {
        Sea,
        Land,
        Forest,
        Urban,
        Ice
    };

    struct Surface
    {
        SurfaceKind kind = SurfaceKind::Land;
        double elevation = 0.0;
        // Snow-free albedo, roughness length (m).
        double albedo = 0.2;
        double roughness = 0.1;
        // Skin and deep soil temperature (K); the sea's surface temperature (prescribed, or the slab's state).
        double skinTemperature = 288.0;
        double deepTemperature = 288.0;
        double seaTemperature = 290.0;
        // The climatological sea temperature a slab relaxes toward; whether the sea is a slab (AT5).
        double seaClimateTemperature = 290.0;
        bool slabOcean = false;
        // Soil bucket (mm) and its capacity; snow water equivalent (mm); water standing on the surface (mm, 0-1 holds).
        double soilMoisture = 75.0;
        double soilCapacity = 150.0;
        double snowWater = 0.0;
        double surfaceWater = 0.0;
        // A2 nudges: extra surface heat (W/m^2) and moisture (kg/m^2/s), and forced lift through the boundary layer (m/s).
        double extraHeat = 0.0;
        double extraMoisture = 0.0;
        double lift = 0.0;
    };

    struct Column
    {
        double surfacePressure = 101325.0;
        // Per level, top to bottom: potential temperature (K), vapour, cloud condensate, rain and snow (kg/kg), wind (m/s, east and
        // north).
        std::vector<double> theta;
        std::vector<double> vapor;
        std::vector<double> cloud;
        std::vector<double> rain;
        std::vector<double> snow;
        std::vector<double> u;
        std::vector<double> v;

        void Resize(int levels);
    };

    // The sun for one step: the top-of-atmosphere irradiance on a horizontal surface (W/m^2, averaged over the step or the day) and
    // the cosine of the zenith angle the path lengths use.
    struct Sunlight
    {
        double irradiance = 0.0;
        double cosZenith = 0.5;
    };

    // The column's state seen by the diagnostics and the other tiers.
    struct ColumnDiagnostics
    {
        // Heights above sea level (m) and levels.
        double boundaryLayerHeight = 0.0;
        double lclHeight = 0.0;
        double cape = 0.0;
        double cin = 0.0;
        double convectiveBase = 0.0;
        double convectiveTop = 0.0;
        // The shallow cumulus layer (heights above sea level, m) and its cover, kept for a while after the plume stops: grid cloud
        // inside it is the cumulus' (its cover limited to theirs, drawn in S1), not a stratiform deck.
        double cumulusBase = 0.0;
        double cumulusTop = 0.0;
        double cumulusCover = 0.0;
        double convectiveMassFlux = 0.0;
        double convectivePrecipitation = 0.0;
        bool deepConvection = false;
        double inversionHeight = 0.0;
        double inversionStrength = 0.0;
        // Surface fluxes (W/m^2), radiation at the top (W/m^2), precipitation at the ground (kg/m^2/s).
        double sensibleHeat = 0.0;
        double latentHeat = 0.0;
        double outgoingLongwave = 0.0;
        double absorbedShortwave = 0.0;
        double surfaceRain = 0.0;
        double surfaceSnow = 0.0;
        double evaporation = 0.0;
        // Water that ran off the land this step (kg/m^2).
        double runoff = 0.0;
        // Per level cloud cover (Sundqvist and condensate) and the slots and ground the field takes.
        std::vector<double> cover;
        std::array<SlotSample, PrimarySlotCount> slots{};
        GroundSample ground;
    };

    // The physics' tunable constants (defaults: the values documented in WeatherColumn.cpp).
    struct ColumnParameters
    {
        double convectionTimescale = 3600.0;
        double deepEntrainment = 1.0e-4;
        double shallowEntrainment = 1.5e-3;
        double precipitationEfficiency = 0.7;
        double criticalHumidity = 0.85;
        double criticalHumiditySurface = 0.95;
        double autoconversionRate = 1.0e-3;
        double autoconversionThreshold = 5.0e-4;
        double iceAutoconversionThreshold = 3.0e-5;
        double rainFallSpeed = 6.0;
        double snowFallSpeed = 1.2;
        // ns-front (2026-12-18): the Sundqvist/IFS stratiform enhancements (seeder-feeder collection, Bergeron-Findeisen) in the
        // microphysics. The Regional and Local tiers use them; the Global tier keeps the scheme its climate bake and checks were made
        // with (with them, its 120-day climate moved: each of three seeds failed one marginal check of jets, lows or storm tracks).
        bool stratiformEnhancements = true;
        bool radiation = true;
        bool surface = true;
        bool boundaryLayer = true;
        bool convection = true;
        bool microphysics = true;
    };

    class ColumnPhysics
    {
    public:
        explicit ColumnPhysics(const VerticalGrid& grid, const ColumnParameters& parameters = {});

        // Clouds pass 2: the time constant (seconds) of a shallow cumulus layer's cover growing toward its plume's.
        static constexpr double CumulusGrowthSeconds = 300.0;

        const VerticalGrid& Grid() const
        {
            return m_grid;
        }

        // Advances the column and its surface over dt seconds.
        void Step(Column& column, Surface& surface, const Sunlight& sun, double dt, ColumnDiagnostics& diagnostics) const;
        // Only the diagnostics (no change).
        void Diagnose(const Column& column, const Surface& surface, ColumnDiagnostics& diagnostics) const;

        // The column's geometry: half-level pressures and heights (above sea level), level pressures, temperatures and heights.
        struct Geometry
        {
            std::vector<double> pressureHalf;
            std::vector<double> heightHalf;
            std::vector<double> pressure;
            std::vector<double> temperature;
            std::vector<double> height;
            std::vector<double> mass;
        };

        void Measure(const Column& column, const Surface& surface, Geometry& geometry) const;

        // An undilute parcel from (temperature, vapour, pressure, height) through the column: CAPE and CIN (J/kg), the LCL, the level
        // of free convection and the equilibrium level (heights, m; 0 when none).
        struct Parcel
        {
            double cape = 0.0;
            double cin = 0.0;
            double lclHeight = 0.0;
            double lfcHeight = 0.0;
            double equilibriumHeight = 0.0;
            double equilibriumTemperature = 0.0;
        };

        static Parcel LiftParcel(double temperature, double vapor, double pressure, double height, const std::vector<double>& levelPressure,
            const std::vector<double>& levelHeight, const std::vector<double>& levelTemperature, const std::vector<double>& levelVapor);

        // Total water (kg/m^2: vapour, cloud, rain, snow) and moist enthalpy (J/m^2: cp T + L(T) vapour - Lf snow) of a column.
        double ColumnWater(const Column& column) const;
        double ColumnEnergy(const Column& column, const Surface& surface) const;

        void SetGenera(const GeneraThresholds& thresholds)
        {
            m_genera = thresholds;
        }

    private:
        void Radiation(Column& column, Surface& surface, const Geometry& geometry, const Sunlight& sun, double dt,
            ColumnDiagnostics& diagnostics, double& surfaceShortwave, double& surfaceLongwaveDown) const;
        void SurfaceAndBoundaryLayer(Column& column, Surface& surface, Geometry& geometry, double dt, double surfaceShortwave,
            double surfaceLongwaveDown, ColumnDiagnostics& diagnostics) const;
        void Convection(Column& column, Geometry& geometry, const Surface& surface, double dt, ColumnDiagnostics& diagnostics) const;
        void Microphysics(Column& column, Surface& surface, Geometry& geometry, double dt, ColumnDiagnostics& diagnostics) const;
        void Diagnostics(const Column& column, const Surface& surface, const Geometry& geometry, ColumnDiagnostics& diagnostics) const;
        // A level's cloud cover (0 without condensate): Sundqvist from humidity, at least the condensate's; inside the cumulus layer
        // at most the cumulus' cover. `nearGround` lowers the critical humidity's rise toward the ground (diagnostics only).
        double LevelCover(const Column& column, const Geometry& geometry, std::size_t k, const ColumnDiagnostics& diagnostics,
            bool nearGround) const;
        static bool InCumulusLayer(const ColumnDiagnostics& diagnostics, double height);

        VerticalGrid m_grid;
        ColumnParameters m_parameters;
        GeneraThresholds m_genera;
    };
}
