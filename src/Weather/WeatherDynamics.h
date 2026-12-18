#pragma once

// Atmosphere and weather S-20 (A2-A4, DESIGN.md §4.2): the dynamical core every tier shares. Hydrostatic primitive equations on sigma
// levels (terrain-following), flux form on an Arakawa C grid, third-order Runge-Kutta (Wicker-Skamarock) with explicit gravity waves:
//   continuity     d(pi)/dt = -sum over levels of div(pi V) dsigma, pi = surface pressure - top pressure;
//   momentum       vector-invariant: (zeta + f) k x V, grad of kinetic energy, vertical advection, pressure gradient in sigma form;
//   scalars        theta and the water species advected in flux form with van Leer limited (monotone) face values.
// Grids: a tangent plane (Local, Regional: beta plane, Davies relaxation toward a boundary state at the edges) or the sphere (Global:
// latitude-longitude, periodic in longitude, a Fourier polar filter). Filters: fourth-order horizontal smoothing, divergence damping,
// a Rayleigh sponge below the top. The column physics run per column after the dynamics (process splitting).
//
// Determinism (AT6): every parallel loop writes disjoint rows and no reduction depends on the thread count, so the same inputs give
// the same state on any machine with the same binary.

#include "Weather/WeatherColumn.h"

#include <array>
#include <chrono>
#include <complex>
#include <cstddef>
#include <functional>
#include <iosfwd>
#include <vector>

namespace Weather
{
    // Runs body(begin, end) over [0, count) in chunks of `grain` (possibly on several threads).
    using ParallelRunner = std::function<void(std::size_t count, std::size_t grain, const std::function<void(std::size_t, std::size_t)>& body)>;

    // The serial runner (tests, tiny grids).
    ParallelRunner SerialRunner();

    struct DynamicsGrid
    {
        int nx = 0;
        int ny = 0;
        VerticalGrid vertical;
        bool periodicX = false;
        bool sphere = false;
        double dy = 0.0;
        // x spacing (m) on each row of cell centres [ny] and on each row of v faces [ny + 1]; Coriolis on both.
        std::vector<double> dxCenter;
        std::vector<double> dxFace;
        std::vector<double> coriolisCenter;
        std::vector<double> coriolisFace;
        // Latitude (radians) and, on the sphere, longitude (radians) of each cell centre row / column.
        std::vector<double> latitude;
        std::vector<double> longitude;

        // A plane of nx x ny cells of `cellMeters` centred on a latitude (beta plane: f varies with the north distance). Rows run
        // south to north, columns west to east.
        static DynamicsGrid TangentPlane(int nx, int ny, double cellMeters, double latitudeDegrees, const VerticalGrid& vertical);
        // The sphere: nx longitudes x ny latitudes (cell centres from the south pole), periodic in x.
        static DynamicsGrid LatitudeLongitude(int nx, int ny, const VerticalGrid& vertical);

        int Levels() const
        {
            return vertical.Levels();
        }

        std::size_t Columns() const
        {
            return std::size_t(nx) * std::size_t(ny);
        }
    };

    // The 3D state: pi [ny][nx]; u [K][ny][nx + 1] (west faces, the last the east edge); v [K][ny + 1][nx] (south faces, the last the
    // north edge); theta and the water species [K][ny][nx]; the surface per column.
    struct AtmosphereState
    {
        std::vector<double> pi;
        std::vector<double> u;
        std::vector<double> v;
        std::vector<double> theta;
        std::vector<double> vapor;
        std::vector<double> cloud;
        std::vector<double> rain;
        std::vector<double> snow;
        std::vector<Surface> surface;

        void Allocate(const DynamicsGrid& grid);
    };

    struct DynamicsParameters
    {
        // The largest dynamics step (s) the gravity-wave limit allows is found from the grid; this scales it (< 1 for margin).
        double courant = 0.6;
        // Fourth-order smoothing per dynamics step (0-1 of the 2-cell wave removed per step), divergence damping (fraction of the
        // stability limit) and the sponge's time scale at the top level (s) and its depth in levels.
        double smoothing = 0.04;
        double divergenceDamping = 0.05;
        double spongeTime = 1800.0;
        int spongeLevels = 3;
        // Davies relaxation width (cells) of a limited-area grid.
        int relaxationWidth = 6;
        // The latitude poleward of which the global polar filter acts (degrees).
        double polarFilterLatitude = 50.0;
        // Follow-up items 1/3 (sphere only): the top sponge acts only poleward of the polar filter's latitude, growing toward the poles
        // (rate times 1 - cos(latitude) / cos(polarFilterLatitude)). It keeps the polar cap's top levels quiet (without it the pole
        // rows' top wind spins up and the run fails) and leaves the mid-latitude jet and its eddies undamped: a sponge everywhere
        // took the eddies out at the jet level (the third level sits near 270 hPa), so cyclones stayed weak and the winter jet sat
        // too close to the equator.
        bool polarSponge = false;
    };

    // One-way nesting (A4): a column of a coarser tier at a place, on that tier's levels (top first): pressures (Pa), temperatures (K),
    // water (kg/kg), winds toward geographic east and north (m/s), its surface pressure and height.
    struct Sounding
    {
        double surfacePressure = 100000.0;
        double elevation = 0.0;
        std::vector<double> pressure;
        std::vector<double> temperature;
        std::vector<double> vapor;
        std::vector<double> cloud;
        std::vector<double> east;
        std::vector<double> north;
    };

    // The weighted mean of soundings on the same levels (bilinear interpolation between columns): level by level, pressures rebuilt
    // from the mean surface pressure on `vertical`.
    void BlendSoundings(const Sounding* const* soundings, const double* weights, int count, const VerticalGrid& vertical, Sounding& out);
    // A sounding brought onto another column: the surface pressure moved to `elevation` (hydrostatic, the sounding's lowest
    // temperature with 6.5 K/km), then each of `vertical`'s levels interpolated in ln p (below the sounding's lowest level: 6.5 K/km
    // and the lowest level's water and wind; above its top: its top's). Fills theta, vapor, cloud, u (east), v (north), and the
    // surface pressure.
    void InterpolateSounding(const Sounding& source, double elevation, const VerticalGrid& vertical, Column& out);

    // The per-column outputs of the last physics step.
    struct ColumnOutputs
    {
        std::vector<ColumnDiagnostics> diagnostics;
    };

    // A5 saves: a tier's full state and its physics' memory (doubles exact, so a loaded game continues bit for bit). Reading
    // requires the same grid: false on any mismatch or a short stream. Follow-up item 2: the doubles are written packed (WritePacked)
    // and the outputs field by field, so the save's compression finds the runs; the values are unchanged.
    void WriteState(std::ostream& stream, const AtmosphereState& state);
    bool ReadState(std::istream& stream, AtmosphereState& state);
    void WriteOutputs(std::ostream& stream, const ColumnOutputs& outputs);
    bool ReadOutputs(std::istream& stream, ColumnOutputs& outputs);
    // Follow-up item 2: `count` doubles, each as its bit pattern XOR the previous one's, stored byte plane by byte plane (neighbouring
    // values of a smooth field share their high bytes, which become long zero runs). Exact; ReadPacked restores the same bits.
    void WritePacked(std::ostream& stream, const double* values, std::size_t count);
    bool ReadPacked(std::istream& stream, double* values, std::size_t count);
    // Follow-up item 2: a save first rounds the running weather's state to single precision (each double to the nearest float),
    // then writes it exactly. The saved run and the loaded one continue from the same bits (bit for bit), the rounding is far below
    // anything the model resolves, and the doubles' low bytes become zeros the compression removes (a save about 2.3x smaller).
    void SnapToSavePrecision(AtmosphereState& state);
    void SnapToSavePrecision(ColumnOutputs& outputs);

    // A5 climate inputs changed during a run: the sea surface moves by `seaChangeK`, the air's temperature by `airChangeK` (every
    // level) and its vapour by `humidityRatio` (at most saturation).
    void AdjustClimate(const VerticalGrid& vertical, AtmosphereState& state, double seaChangeK, double airChangeK, double humidityRatio);

    class DynamicalCore
    {
    public:
        DynamicalCore(const DynamicsGrid& grid, const DynamicsParameters& parameters = {});

        const DynamicsGrid& Grid() const
        {
            return m_grid;
        }

        const DynamicsParameters& Parameters() const
        {
            return m_parameters;
        }

        // The longest stable dynamics step (s) for this grid.
        double MaximumStep() const
        {
            return m_maximumStep;
        }

        // Advances the dynamics over `seconds` in equal substeps no longer than MaximumStep(), then smooths and (limited area) relaxes
        // the edges toward `boundary` (may be null: the edges then keep their own values, zero gradient).
        void Advance(AtmosphereState& state, double seconds, const AtmosphereState* boundary, const ParallelRunner& run);

        // The column physics over `seconds` on every column (sun per column from `sunlight`), keeping the diagnostics.
        using SunlightAt = std::function<Sunlight(int i, int j)>;
        void Physics(AtmosphereState& state, const ColumnPhysics& physics, double seconds, const SunlightAt& sunlight, ColumnOutputs& outputs,
            const ParallelRunner& run) const;

        // A column of the state (centre winds), and writing one back (wind increments spread onto the faces by the caller: see
        // Physics).
        void ExtractColumn(const AtmosphereState& state, int i, int j, Column& column) const;
        // A column as a sounding (nesting): pressures, temperatures, water and centre winds.
        void ColumnSounding(const AtmosphereState& state, int i, int j, Sounding& sounding) const;

        // Total dry air mass (kg) and the total water (kg) on the grid (conservation checks).
        double DryMass(const AtmosphereState& state) const;
        double TotalWater(const AtmosphereState& state) const;

        std::size_t Center(int k, int j, int i) const
        {
            return (std::size_t(k) * std::size_t(m_grid.ny) + std::size_t(j)) * std::size_t(m_grid.nx) + std::size_t(i);
        }

        std::size_t FaceU(int k, int j, int i) const
        {
            return (std::size_t(k) * std::size_t(m_grid.ny) + std::size_t(j)) * std::size_t(m_grid.nx + 1) + std::size_t(i);
        }

        std::size_t FaceV(int k, int j, int i) const
        {
            return (std::size_t(k) * std::size_t(m_grid.ny + 1) + std::size_t(j)) * std::size_t(m_grid.nx) + std::size_t(i);
        }

        std::size_t Column2D(int j, int i) const
        {
            return std::size_t(j) * std::size_t(m_grid.nx) + std::size_t(i);
        }

        // Pressure (Pa) at level k of column (j, i), and the level's height (m above sea level; filled by the last Advance or
        // Measure call).
        double LevelPressure(const AtmosphereState& state, int k, int j, int i) const;

        // Accumulated CPU time (ms) of the tendency sections: geopotential, mass fluxes, divergence, scalars, vorticity, momentum.
        const std::array<double, 6>& SectionMilliseconds() const
        {
            return m_sectionMilliseconds;
        }

    private:
        void Lap(int section, std::chrono::steady_clock::time_point& start);

        struct Tendencies
        {
            std::vector<double> pi;
            std::vector<double> u;
            std::vector<double> v;
            // Of pi x the scalar.
            std::vector<std::vector<double>> scalars;
        };

        void ComputeTendencies(const AtmosphereState& state, Tendencies& tendencies, const AtmosphereState* boundary,
            const ParallelRunner& run);
        void Stage(const AtmosphereState& base, const Tendencies& tendencies, double dt, AtmosphereState& out,
            const AtmosphereState* boundary, const ParallelRunner& run) const;
        void Smooth(AtmosphereState& state, int substeps, const ParallelRunner& run);
        void Relax(AtmosphereState& state, const AtmosphereState& boundary, const ParallelRunner& run) const;
        void PolarFilter(AtmosphereState& state, const ParallelRunner& run) const;
        void Sponge(AtmosphereState& state, double dt, const AtmosphereState* boundary) const;
        void EnforceEdges(AtmosphereState& state, const AtmosphereState* boundary) const;

        static std::vector<double>* Scalar(AtmosphereState& state, int index);
        static const std::vector<double>* Scalar(const AtmosphereState& state, int index);

        DynamicsGrid m_grid;
        DynamicsParameters m_parameters;
        double m_maximumStep = 0.0;
        double m_currentStep = 1.0;
        std::array<double, 6> m_sectionMilliseconds{};
        // e^(-2 pi i n / nx): the polar filter's transform.
        std::vector<std::complex<double>> m_twiddles;
        std::vector<double> m_elevation;

        // Scratch (per Advance): geopotential and virtual temperature at centres, mass fluxes, sigma-dot, vorticity, kinetic energy.
        std::vector<double> m_geopotential;
        std::vector<double> m_virtualTemperature;
        std::vector<double> m_fluxX;
        std::vector<double> m_fluxY;
        std::vector<double> m_scalarFluxX;
        std::vector<double> m_scalarFluxY;
        std::vector<double> m_divergence;
        std::vector<double> m_sigmaDot;
        std::vector<double> m_vorticity;
        std::vector<double> m_kinetic;
        std::vector<double> m_velocityDivergence;
        std::vector<double> m_piTendency;
        AtmosphereState m_stage1;
        AtmosphereState m_stage2;
        Tendencies m_tendencies;
    };
}
