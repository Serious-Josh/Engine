#include "Weather/WeatherDynamics.h"

#include "Weather/WeatherThermo.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <cmath>
#include <chrono>
#include <complex>
#include <cstdint>
#include <istream>
#include <iterator>
#include <ostream>
#include <type_traits>

namespace Weather
{
    using namespace Thermo;

    namespace
    {
        constexpr double Pi = 3.14159265358979323846;
        // The fastest signal the explicit step must follow: the external gravity wave (~sqrt(g H) with H ~ 9 km) plus a jet.
        constexpr double FastestWave = 330.0 + 50.0;
        constexpr int ScalarCount = 5;

        // van Leer's limited slope from the two one-sided differences (0 at an extremum: monotone).
        double LimitedSlope(double backward, double forward)
        {
            const double product = backward * forward;
            return product > 0.0 ? 2.0 * product / (backward + forward) : 0.0;
        }

        // Whether every value is exactly 0 (a species that is absent everywhere has no transport), checked over the pool.
        bool AllZero(const std::vector<double>& values, const ParallelRunner& run)
        {
            constexpr std::size_t Chunk = 16384;
            std::atomic<bool> nonzero = false;
            run((values.size() + Chunk - 1) / Chunk, 1, [&](std::size_t begin, std::size_t end)
            {
                for(std::size_t chunk = begin; chunk < end && !nonzero.load(std::memory_order_relaxed); ++chunk)
                {
                    const std::size_t first = chunk * Chunk;
                    const std::size_t last = (std::min)(values.size(), first + Chunk);

                    for(std::size_t index = first; index < last; ++index)
                    {
                        if(values[index] != 0.0)
                        {
                            nonzero.store(true, std::memory_order_relaxed);
                            break;
                        }
                    }
                }
            });
            return !nonzero.load();
        }
    }

    void DynamicalCore::Lap(int section, std::chrono::steady_clock::time_point& start)
    {
        const auto now = std::chrono::steady_clock::now();
        m_sectionMilliseconds[std::size_t(section)] += std::chrono::duration<double, std::milli>(now - start).count();
        start = now;
    }

    ParallelRunner SerialRunner()
    {
        return [](std::size_t count, std::size_t, const std::function<void(std::size_t, std::size_t)>& body)
        {
            if(count > 0)
            {
                body(0, count);
            }
        };
    }

    DynamicsGrid DynamicsGrid::TangentPlane(int nx, int ny, double cellMeters, double latitudeDegrees, const VerticalGrid& vertical)
    {
        DynamicsGrid grid;
        grid.nx = nx;
        grid.ny = ny;
        grid.vertical = vertical;
        grid.dy = cellMeters;
        const double latitude = latitudeDegrees * Pi / 180.0;
        const double coriolis = 2.0 * EarthRotation * std::sin(latitude);
        const double beta = 2.0 * EarthRotation * std::cos(latitude) / EarthRadius;
        grid.dxCenter.assign(std::size_t(ny), cellMeters);
        grid.dxFace.assign(std::size_t(ny) + 1, cellMeters);
        grid.coriolisCenter.resize(std::size_t(ny));
        grid.coriolisFace.resize(std::size_t(ny) + 1);
        grid.latitude.resize(std::size_t(ny));

        for(int j = 0; j <= ny; ++j)
        {
            const double northFace = (double(j) - 0.5 * double(ny)) * cellMeters;
            grid.coriolisFace[std::size_t(j)] = coriolis + beta * northFace;

            if(j < ny)
            {
                const double north = northFace + 0.5 * cellMeters;
                grid.coriolisCenter[std::size_t(j)] = coriolis + beta * north;
                grid.latitude[std::size_t(j)] = latitude + north / EarthRadius;
            }
        }

        return grid;
    }

    DynamicsGrid DynamicsGrid::LatitudeLongitude(int nx, int ny, const VerticalGrid& vertical)
    {
        DynamicsGrid grid;
        grid.nx = nx;
        grid.ny = ny;
        grid.vertical = vertical;
        grid.periodicX = true;
        grid.sphere = true;
        const double longitudeStep = 2.0 * Pi / double(nx);
        const double latitudeStep = Pi / double(ny);
        grid.dy = EarthRadius * latitudeStep;
        grid.dxCenter.resize(std::size_t(ny));
        grid.dxFace.resize(std::size_t(ny) + 1);
        grid.coriolisCenter.resize(std::size_t(ny));
        grid.coriolisFace.resize(std::size_t(ny) + 1);
        grid.latitude.resize(std::size_t(ny));
        grid.longitude.resize(std::size_t(nx));

        for(int j = 0; j <= ny; ++j)
        {
            const double faceLatitude = -0.5 * Pi + double(j) * latitudeStep;
            grid.dxFace[std::size_t(j)] = (std::max)(EarthRadius * std::cos(faceLatitude) * longitudeStep, 0.0);
            grid.coriolisFace[std::size_t(j)] = 2.0 * EarthRotation * std::sin(faceLatitude);

            if(j < ny)
            {
                const double latitude = faceLatitude + 0.5 * latitudeStep;
                grid.latitude[std::size_t(j)] = latitude;
                grid.dxCenter[std::size_t(j)] = EarthRadius * std::cos(latitude) * longitudeStep;
                grid.coriolisCenter[std::size_t(j)] = 2.0 * EarthRotation * std::sin(latitude);
            }
        }

        // The pole faces have no length (exactly 0).
        grid.dxFace.front() = 0.0;
        grid.dxFace.back() = 0.0;

        for(int i = 0; i < nx; ++i)
        {
            grid.longitude[std::size_t(i)] = -Pi + (double(i) + 0.5) * longitudeStep;
        }

        return grid;
    }

    void AtmosphereState::Allocate(const DynamicsGrid& grid)
    {
        const std::size_t levels = std::size_t(grid.Levels());
        const std::size_t columns = grid.Columns();
        pi.assign(columns, 90000.0);
        u.assign(levels * std::size_t(grid.ny) * std::size_t(grid.nx + 1), 0.0);
        v.assign(levels * std::size_t(grid.ny + 1) * std::size_t(grid.nx), 0.0);

        for(std::vector<double>* field : {&theta, &vapor, &cloud, &rain, &snow})
        {
            field->assign(levels * columns, 0.0);
        }

        surface.assign(columns, Surface{});
    }

    DynamicalCore::DynamicalCore(const DynamicsGrid& grid, const DynamicsParameters& parameters) :
        m_grid(grid), m_parameters(parameters)
    {
        double spacing = grid.dy;

        for(int j = 0; j < grid.ny; ++j)
        {
            // On the sphere the polar filter removes the short waves poleward of its latitude: the step follows the rows inside it.
            if(grid.sphere && std::abs(grid.latitude[std::size_t(j)]) > m_parameters.polarFilterLatitude * Pi / 180.0)
            {
                continue;
            }

            spacing = (std::min)(spacing, grid.dxCenter[std::size_t(j)]);
        }

        m_maximumStep = m_parameters.courant * spacing / FastestWave;
        m_twiddles.resize(std::size_t(grid.nx));

        for(int i = 0; i < grid.nx; ++i)
        {
            const double angle = -2.0 * Pi * double(i) / double(grid.nx);
            m_twiddles[std::size_t(i)] = {std::cos(angle), std::sin(angle)};
        }

        const std::size_t levels = std::size_t(grid.Levels());
        const std::size_t columns = grid.Columns();
        m_geopotential.assign(levels * columns, 0.0);
        m_virtualTemperature.assign(levels * columns, 0.0);
        m_fluxX.assign(levels * std::size_t(grid.ny) * std::size_t(grid.nx + 1), 0.0);
        m_fluxY.assign(levels * std::size_t(grid.ny + 1) * std::size_t(grid.nx), 0.0);
        m_scalarFluxX.assign(m_fluxX.size(), 0.0);
        m_scalarFluxY.assign(m_fluxY.size(), 0.0);
        m_divergence.assign(levels * columns, 0.0);
        m_velocityDivergence.assign(levels * columns, 0.0);
        m_sigmaDot.assign((levels + 1) * columns, 0.0);
        m_vorticity.assign(levels * std::size_t(grid.ny + 1) * std::size_t(grid.nx + 1), 0.0);
        m_kinetic.assign(levels * columns, 0.0);
        m_piTendency.assign(columns, 0.0);
        m_stage1.Allocate(grid);
        m_stage2.Allocate(grid);
        m_tendencies.pi.assign(columns, 0.0);
        m_tendencies.u.assign(m_fluxX.size(), 0.0);
        m_tendencies.v.assign(m_fluxY.size(), 0.0);
        m_tendencies.scalars.assign(ScalarCount, std::vector<double>(levels * columns, 0.0));
    }

    std::vector<double>* DynamicalCore::Scalar(AtmosphereState& state, int index)
    {
        switch(index)
        {
        case 0:
            return &state.theta;
        case 1:
            return &state.vapor;
        case 2:
            return &state.cloud;
        case 3:
            return &state.rain;
        default:
            return &state.snow;
        }
    }

    const std::vector<double>* DynamicalCore::Scalar(const AtmosphereState& state, int index)
    {
        return Scalar(const_cast<AtmosphereState&>(state), index);
    }

    double DynamicalCore::LevelPressure(const AtmosphereState& state, int k, int j, int i) const
    {
        const VerticalGrid& vertical = m_grid.vertical;
        const double sigma = 0.5 * (vertical.sigmaHalf[std::size_t(k)] + vertical.sigmaHalf[std::size_t(k) + 1]);
        return vertical.topPressure + sigma * state.pi[Column2D(j, i)];
    }

    double DynamicalCore::DryMass(const AtmosphereState& state) const
    {
        double mass = 0.0;

        for(int j = 0; j < m_grid.ny; ++j)
        {
            double row = 0.0;

            for(int i = 0; i < m_grid.nx; ++i)
            {
                row += state.pi[Column2D(j, i)];
            }

            mass += row * m_grid.dxCenter[std::size_t(j)] * m_grid.dy / Gravity;
        }

        return mass;
    }

    double DynamicalCore::TotalWater(const AtmosphereState& state) const
    {
        double water = 0.0;
        const int levels = m_grid.Levels();

        for(int k = 0; k < levels; ++k)
        {
            const double thickness = m_grid.vertical.sigmaHalf[std::size_t(k) + 1] - m_grid.vertical.sigmaHalf[std::size_t(k)];

            for(int j = 0; j < m_grid.ny; ++j)
            {
                double row = 0.0;

                for(int i = 0; i < m_grid.nx; ++i)
                {
                    const std::size_t index = Center(k, j, i);
                    row += state.pi[Column2D(j, i)] * (state.vapor[index] + state.cloud[index] + state.rain[index] + state.snow[index]);
                }

                water += row * thickness * m_grid.dxCenter[std::size_t(j)] * m_grid.dy / Gravity;
            }
        }

        return water;
    }

    void DynamicalCore::ExtractColumn(const AtmosphereState& state, int i, int j, Column& column) const
    {
        const int levels = m_grid.Levels();
        column.Resize(levels);
        column.surfacePressure = m_grid.vertical.topPressure + state.pi[Column2D(j, i)];

        for(int k = 0; k < levels; ++k)
        {
            const std::size_t index = Center(k, j, i);
            const std::size_t level = std::size_t(k);
            column.theta[level] = state.theta[index];
            column.vapor[level] = state.vapor[index];
            column.cloud[level] = state.cloud[index];
            column.rain[level] = state.rain[index];
            column.snow[level] = state.snow[index];
            column.u[level] = 0.5 * (state.u[FaceU(k, j, i)] + state.u[FaceU(k, j, i + 1)]);
            column.v[level] = 0.5 * (state.v[FaceV(k, j, i)] + state.v[FaceV(k, j + 1, i)]);
        }
    }

    // ---- Tendencies ---------------------------------------------------------------------------------------------------------------

    void DynamicalCore::ComputeTendencies(const AtmosphereState& state, Tendencies& tendencies, const AtmosphereState* boundary,
        const ParallelRunner& run)
    {
        const int nx = m_grid.nx;
        const int ny = m_grid.ny;
        const int levels = m_grid.Levels();
        const VerticalGrid& vertical = m_grid.vertical;
        const double top = vertical.topPressure;
        const bool periodic = m_grid.periodicX;
        const std::size_t columns = m_grid.Columns();

        const auto wrapX = [&](int i)
        {
            if(periodic)
            {
                return (i % nx + nx) % nx;
            }

            return std::clamp(i, 0, nx - 1);
        };

        const auto clampY = [&](int j)
        {
            return std::clamp(j, 0, ny - 1);
        };

        const auto thickness = [&](int k)
        {
            return vertical.sigmaHalf[std::size_t(k) + 1] - vertical.sigmaHalf[std::size_t(k)];
        };

        const auto sigmaAt = [&](int k)
        {
            return 0.5 * (vertical.sigmaHalf[std::size_t(k)] + vertical.sigmaHalf[std::size_t(k) + 1]);
        };

        const auto area = [&](int j)
        {
            return m_grid.dxCenter[std::size_t(j)] * m_grid.dy;
        };

        auto sectionStart = std::chrono::steady_clock::now();

        // 1. Virtual temperature and geopotential per column, integrated upward. A row's columns go together, level by level, so every
        // access runs along a contiguous row (each column's arithmetic is unchanged).
        run(std::size_t(ny), 1, [&](std::size_t begin, std::size_t end)
        {
            std::vector<double> geopotential(std::size_t(nx), 0.0);

            for(int j = int(begin); j < int(end); ++j)
            {
                const double* pi = &state.pi[Column2D(j, 0)];
                const double* elevation = &m_elevation[Column2D(j, 0)];

                for(int i = 0; i < nx; ++i)
                {
                    geopotential[std::size_t(i)] = Gravity * elevation[i];
                }

                for(int k = levels - 1; k >= 0; --k)
                {
                    const std::size_t row = Center(k, j, 0);
                    const double sigma = sigmaAt(k);
                    const double sigmaLower = vertical.sigmaHalf[std::size_t(k) + 1];
                    const double sigmaUpper = vertical.sigmaHalf[std::size_t(k)];

                    for(int i = 0; i < nx; ++i)
                    {
                        const std::size_t index = row + std::size_t(i);
                        const double pressure = top + sigma * pi[i];
                        const double temperature = state.theta[index] * Exner(pressure);
                        const double virtualTemperature = temperature * (1.0 + 0.608 * state.vapor[index] - state.cloud[index] -
                            state.rain[index] - state.snow[index]);
                        const double lower = top + sigmaLower * pi[i];
                        const double upper = top + sigmaUpper * pi[i];
                        double& below = geopotential[std::size_t(i)];
                        m_virtualTemperature[index] = virtualTemperature;
                        m_geopotential[index] = below + DryGasConstant * virtualTemperature * std::log(lower / pressure);
                        below += DryGasConstant * virtualTemperature * std::log(lower / upper);
                    }
                }
            }
        });

        Lap(0, sectionStart);

        // 2. Mass fluxes through the faces, one (level, row) per work item: row j's x faces (j < ny) and its y faces.
        run(std::size_t(levels) * std::size_t(ny + 1), 4, [&](std::size_t begin, std::size_t end)
        {
            for(std::size_t item = begin; item < end; ++item)
            {
                const int k = int(item / std::size_t(ny + 1));
                const int j = int(item % std::size_t(ny + 1));

                if(j < ny)
                {
                    for(int i = 0; i <= nx; ++i)
                    {
                        const double left = state.pi[Column2D(j, wrapX(i - 1))];
                        const double right = state.pi[Column2D(j, wrapX(i))];
                        m_fluxX[FaceU(k, j, i)] = 0.5 * (left + right) * state.u[FaceU(k, j, i)] * m_grid.dy;
                    }
                }

                for(int i = 0; i < nx; ++i)
                {
                    const double south = state.pi[Column2D(clampY(j - 1), i)];
                    const double north = state.pi[Column2D(clampY(j), i)];
                    m_fluxY[FaceV(k, j, i)] = 0.5 * (south + north) * state.v[FaceV(k, j, i)] * m_grid.dxFace[std::size_t(j)];
                }
            }
        });

        Lap(1, sectionStart);

        // 3. Divergence, the surface pressure tendency and sigma-dot (pi x dsigma/dt at the half levels).
        // A row's columns go together, level by level (contiguous rows; each column's sums keep their order).
        run(std::size_t(ny), 1, [&](std::size_t begin, std::size_t end)
        {
            std::vector<double> total(std::size_t(nx), 0.0);
            std::vector<double> sigmaDot(std::size_t(nx), 0.0);

            for(int j = int(begin); j < int(end); ++j)
            {
                const std::size_t column0 = Column2D(j, 0);
                const double* pi = &state.pi[column0];
                const double areaJ = area(j);
                std::fill(total.begin(), total.end(), 0.0);

                for(int k = 0; k < levels; ++k)
                {
                    const double* west = &m_fluxX[FaceU(k, j, 0)];
                    const double* south = &m_fluxY[FaceV(k, j, 0)];
                    const double* north = &m_fluxY[FaceV(k, j + 1, 0)];
                    const std::size_t row = Center(k, j, 0);
                    const double layer = thickness(k);

                    for(int i = 0; i < nx; ++i)
                    {
                        const double divergence = (west[i + 1] - west[i] + north[i] - south[i]) / areaJ;
                        m_divergence[row + std::size_t(i)] = divergence;
                        m_velocityDivergence[row + std::size_t(i)] = divergence / pi[i];
                        total[std::size_t(i)] += layer * divergence;
                    }
                }

                for(int i = 0; i < nx; ++i)
                {
                    const double piTendency = -total[std::size_t(i)];
                    m_piTendency[column0 + std::size_t(i)] = piTendency;
                    tendencies.pi[column0 + std::size_t(i)] = piTendency;
                    m_sigmaDot[column0 + std::size_t(i)] = 0.0;
                    sigmaDot[std::size_t(i)] = 0.0;
                }

                for(int k = 0; k < levels; ++k)
                {
                    const std::size_t row = Center(k, j, 0);
                    const double layer = thickness(k);
                    double* out = &m_sigmaDot[std::size_t(k + 1) * columns + column0];

                    for(int i = 0; i < nx; ++i)
                    {
                        sigmaDot[std::size_t(i)] -= layer * (m_divergence[row + std::size_t(i)] + m_piTendency[column0 + std::size_t(i)]);
                        out[i] = sigmaDot[std::size_t(i)];
                    }
                }

                // Exactly 0 through the ground (rounding).
                std::fill_n(&m_sigmaDot[std::size_t(levels) * columns + column0], std::size_t(nx), 0.0);
            }
        });

        Lap(2, sectionStart);

        // 4. Scalars: limited upwind face values times the mass fluxes (each face once), then the flux divergence. A species that is
        // zero everywhere has no tendency.
        for(int s = 0; s < ScalarCount; ++s)
        {
            const std::vector<double>& field = *Scalar(state, s);
            const std::vector<double>* edge = boundary != nullptr ? Scalar(*boundary, s) : nullptr;
            std::vector<double>& out = tendencies.scalars[std::size_t(s)];

            if(s > 0 && AllZero(field, run) && (edge == nullptr || AllZero(*edge, run)))
            {
                std::fill(out.begin(), out.end(), 0.0);
                continue;
            }

            // x faces: [k][j][i], i = 0..nx; one (level, row) per work item.
            run(std::size_t(levels) * std::size_t(ny), 4, [&](std::size_t begin, std::size_t end)
            {
                for(std::size_t item = begin; item < end; ++item)
                {
                    const int k = int(item / std::size_t(ny));

                    {
                        const int j = int(item % std::size_t(ny));
                        const double* row = &field[Center(k, j, 0)];
                        const double* flux = &m_fluxX[FaceU(k, j, 0)];
                        double* faceFlux = &m_scalarFluxX[FaceU(k, j, 0)];

                        const auto at = [&](int i)
                        {
                            return row[periodic ? (i + nx) % nx : std::clamp(i, 0, nx - 1)];
                        };

                        // The edge faces (0, 1, nx - 1, nx), then the interior ones in a branch-light loop.
                        const auto edgeFace = [&](int i)
                        {
                            const double massFlux = flux[i];
                            double value = 0.0;

                            if(!periodic && (i == 0 || i == nx))
                            {
                                const int cell = i == 0 ? 0 : nx - 1;
                                const bool inflow = i == 0 ? massFlux > 0.0 : massFlux < 0.0;
                                value = inflow && edge != nullptr ? (*edge)[Center(k, j, cell)] : row[cell];
                            }
                            else
                            {
                                value = massFlux >= 0.0 ? at(i - 1) + 0.5 * LimitedSlope(at(i - 1) - at(i - 2), at(i) - at(i - 1)) :
                                    at(i) - 0.5 * LimitedSlope(at(i) - at(i - 1), at(i + 1) - at(i));
                            }

                            faceFlux[i] = massFlux * value;
                        };

                        for(const int i : {0, 1, nx - 1, nx})
                        {
                            edgeFace(i);
                        }

                        for(int i = 2; i <= nx - 2; ++i)
                        {
                            const double massFlux = flux[i];
                            const double value = massFlux >= 0.0 ?
                                row[i - 1] + 0.5 * LimitedSlope(row[i - 1] - row[i - 2], row[i] - row[i - 1]) :
                                row[i] - 0.5 * LimitedSlope(row[i] - row[i - 1], row[i + 1] - row[i]);
                            faceFlux[i] = massFlux * value;
                        }
                    }
                }
            });

            // y faces: [k][j][i], j = 0..ny; one (level, row) per work item.
            run(std::size_t(levels) * std::size_t(ny + 1), 4, [&](std::size_t begin, std::size_t end)
            {
                for(std::size_t item = begin; item < end; ++item)
                {
                    const int k = int(item / std::size_t(ny + 1));

                    // A block, not a loop: `continue` below moves on to the next work item.
                    {
                        const int j = int(item % std::size_t(ny + 1));
                        const double* flux = &m_fluxY[FaceV(k, j, 0)];
                        double* faceFlux = &m_scalarFluxY[FaceV(k, j, 0)];

                        if(j == 0 || j == ny)
                        {
                            const int cell = j == 0 ? 0 : ny - 1;
                            const double* row = &field[Center(k, cell, 0)];

                            for(int i = 0; i < nx; ++i)
                            {
                                const bool inflow = j == 0 ? flux[i] > 0.0 : flux[i] < 0.0;
                                const double value = inflow && edge != nullptr && !m_grid.sphere ? (*edge)[Center(k, cell, i)] : row[i];
                                faceFlux[i] = flux[i] * value;
                            }

                            continue;
                        }

                        const double* southSouth = &field[Center(k, clampY(j - 2), 0)];
                        const double* south = &field[Center(k, j - 1, 0)];
                        const double* north = &field[Center(k, j, 0)];
                        const double* northNorth = &field[Center(k, clampY(j + 1), 0)];

                        for(int i = 0; i < nx; ++i)
                        {
                            const double value = flux[i] >= 0.0 ?
                                south[i] + 0.5 * LimitedSlope(south[i] - southSouth[i], north[i] - south[i]) :
                                north[i] - 0.5 * LimitedSlope(north[i] - south[i], northNorth[i] - north[i]);
                            faceFlux[i] = flux[i] * value;
                        }
                    }
                }
            });

            // Divergence with the vertical fluxes through the half levels (positive sigma-dot moves air down, toward larger k).
            // A row's columns go together, level by level (contiguous rows; each column's arithmetic is unchanged). The vertical fluxes
            // are [half level][i]; the top and ground ones stay 0.
            run(std::size_t(ny), 1, [&](std::size_t begin, std::size_t end)
            {
                std::vector<double> vertical((std::size_t(levels) + 1) * std::size_t(nx), 0.0);

                for(int j = int(begin); j < int(end); ++j)
                {
                    const double inverseArea = 1.0 / area(j);
                    const std::size_t column0 = Column2D(j, 0);

                    const auto level = [&](int k)
                    {
                        return &field[Center(std::clamp(k, 0, levels - 1), j, 0)];
                    };

                    for(int k = 1; k < levels; ++k)
                    {
                        const double* sigmaDots = &m_sigmaDot[std::size_t(k) * columns + column0];
                        const double* above2 = level(k - 2);
                        const double* above = level(k - 1);
                        const double* below = level(k);
                        const double* below2 = level(k + 1);
                        double* flux = &vertical[std::size_t(k) * std::size_t(nx)];

                        for(int i = 0; i < nx; ++i)
                        {
                            const double sigmaDot = sigmaDots[i];
                            const double value = sigmaDot >= 0.0 ?
                                above[i] + 0.5 * LimitedSlope(above[i] - above2[i], below[i] - above[i]) :
                                below[i] - 0.5 * LimitedSlope(below[i] - above[i], below2[i] - below[i]);
                            flux[i] = sigmaDot * value;
                        }
                    }

                    for(int k = 0; k < levels; ++k)
                    {
                        const double* west = &m_scalarFluxX[FaceU(k, j, 0)];
                        const double* south = &m_scalarFluxY[FaceV(k, j, 0)];
                        const double* north = &m_scalarFluxY[FaceV(k, j + 1, 0)];
                        const double* upper = &vertical[std::size_t(k) * std::size_t(nx)];
                        const double* lower = &vertical[(std::size_t(k) + 1) * std::size_t(nx)];
                        const double layer = thickness(k);
                        double* rate = &out[Center(k, j, 0)];

                        for(int i = 0; i < nx; ++i)
                        {
                            const double horizontal = (west[i + 1] - west[i] + north[i] - south[i]) * inverseArea;
                            const double verticalDivergence = (lower[i] - upper[i]) / layer;
                            rate[i] = -horizontal - verticalDivergence;
                        }
                    }
                }
            });
        }

        Lap(3, sectionStart);

        // 5. Kinetic energy at the centres and absolute vorticity at the corners, one (level, row) per work item.
        run(std::size_t(levels) * std::size_t(ny + 1), 4, [&](std::size_t begin, std::size_t end)
        {
            const std::size_t cornerRow = std::size_t(nx + 1);
            const std::size_t cornerLevel = std::size_t(ny + 1) * cornerRow;

            for(std::size_t item = begin; item < end; ++item)
            {
                const int k = int(item / std::size_t(ny + 1));
                const int row = int(item % std::size_t(ny + 1));

                if(row < ny)
                {
                    const int j = row;

                    for(int i = 0; i < nx; ++i)
                    {
                        const double west = state.u[FaceU(k, j, i)];
                        const double east = state.u[FaceU(k, j, i + 1)];
                        const double south = state.v[FaceV(k, j, i)];
                        const double north = state.v[FaceV(k, j + 1, i)];
                        m_kinetic[Center(k, j, i)] = 0.25 * (west * west + east * east + south * south + north * north);
                    }
                }

                {
                    const int j = row;

                    for(int i = 0; i <= nx; ++i)
                    {
                        double relative = 0.0;
                        const bool edgeY = j == 0 || j == ny;
                        const bool edgeX = !periodic && (i == 0 || i == nx);

                        if(!edgeY && !edgeX && m_grid.dxFace[std::size_t(j)] > 0.0)
                        {
                            const int east = wrapX(i);
                            const int west = wrapX(i - 1);
                            const double circulation = (state.v[FaceV(k, j, east)] - state.v[FaceV(k, j, west)]) * m_grid.dy -
                                (state.u[FaceU(k, j, i)] * m_grid.dxCenter[std::size_t(j)] -
                                    state.u[FaceU(k, j - 1, i)] * m_grid.dxCenter[std::size_t(j) - 1]);
                            relative = circulation / (m_grid.dxFace[std::size_t(j)] * m_grid.dy);
                        }

                        m_vorticity[std::size_t(k) * cornerLevel + std::size_t(j) * cornerRow + std::size_t(i)] =
                            relative + m_grid.coriolisFace[std::size_t(j)];
                    }
                }
            }
        });

        Lap(4, sectionStart);

        // 6. Momentum.
        const double damping = m_parameters.divergenceDamping;
        const double step = m_currentStep;

        run(std::size_t(ny), 1, [&](std::size_t begin, std::size_t end)
        {
            const std::size_t cornerRow = std::size_t(nx + 1);
            const std::size_t cornerLevel = std::size_t(ny + 1) * cornerRow;

            const auto vorticity = [&](int k, int j, int i)
            {
                return m_vorticity[std::size_t(k) * cornerLevel + std::size_t(j) * cornerRow + std::size_t(i)];
            };

            for(int j = int(begin); j < int(end); ++j)
            {
                const double dx = m_grid.dxCenter[std::size_t(j)];
                const double spacing = (std::min)(dx, m_grid.dy);
                const double viscosity = damping * spacing * spacing / step;

                for(int k = 0; k < levels; ++k)
                {
                    const double sigma = sigmaAt(k);

                    // u faces (west faces of row j).
                    for(int i = 0; i <= nx; ++i)
                    {
                        const std::size_t face = FaceU(k, j, i);

                        if((!periodic && (i == 0 || i == nx)) || (periodic && i == nx))
                        {
                            tendencies.u[face] = 0.0;
                            continue;
                        }

                        const int west = wrapX(i - 1);
                        const int east = wrapX(i);
                        const double piWest = state.pi[Column2D(j, west)];
                        const double piEast = state.pi[Column2D(j, east)];
                        const double piFace = 0.5 * (piWest + piEast);
                        const double meanV = 0.25 * (state.v[FaceV(k, j, west)] + state.v[FaceV(k, j, east)] + state.v[FaceV(k, j + 1, west)] +
                            state.v[FaceV(k, j + 1, east)]);
                        const double absolute = 0.5 * (vorticity(k, j, i) + vorticity(k, j + 1, i));
                        const double kinetic = (m_kinetic[Center(k, j, east)] - m_kinetic[Center(k, j, west)]) / dx;
                        const double geopotential = (m_geopotential[Center(k, j, east)] - m_geopotential[Center(k, j, west)]) / dx;
                        const double virtualTemperature = 0.5 * (m_virtualTemperature[Center(k, j, east)] +
                            m_virtualTemperature[Center(k, j, west)]);
                        const double pressureTerm = DryGasConstant * virtualTemperature * sigma / (top + sigma * piFace) *
                            (piEast - piWest) / dx;
                        double verticalAdvection = 0.0;

                        if(k > 0)
                        {
                            const double sigmaDot = 0.5 * (m_sigmaDot[std::size_t(k) * columns + Column2D(j, west)] +
                                m_sigmaDot[std::size_t(k) * columns + Column2D(j, east)]);
                            verticalAdvection += sigmaDot * (state.u[face] - state.u[FaceU(k - 1, j, i)]);
                        }

                        if(k + 1 < levels)
                        {
                            const double sigmaDot = 0.5 * (m_sigmaDot[std::size_t(k + 1) * columns + Column2D(j, west)] +
                                m_sigmaDot[std::size_t(k + 1) * columns + Column2D(j, east)]);
                            verticalAdvection += sigmaDot * (state.u[FaceU(k + 1, j, i)] - state.u[face]);
                        }

                        verticalAdvection /= 2.0 * thickness(k) * piFace;
                        const double divergenceDamping = viscosity * (m_velocityDivergence[Center(k, j, east)] -
                            m_velocityDivergence[Center(k, j, west)]) / dx;
                        tendencies.u[face] = absolute * meanV - kinetic - geopotential - pressureTerm - verticalAdvection + divergenceDamping;
                    }
                }
            }
        });

        run(std::size_t(ny) + 1, 1, [&](std::size_t begin, std::size_t end)
        {
            const std::size_t cornerRow = std::size_t(nx + 1);
            const std::size_t cornerLevel = std::size_t(ny + 1) * cornerRow;

            const auto vorticity = [&](int k, int j, int i)
            {
                return m_vorticity[std::size_t(k) * cornerLevel + std::size_t(j) * cornerRow + std::size_t(i)];
            };

            for(int j = int(begin); j < int(end); ++j)
            {
                for(int k = 0; k < levels; ++k)
                {
                    const double sigma = sigmaAt(k);

                    for(int i = 0; i < nx; ++i)
                    {
                        const std::size_t face = FaceV(k, j, i);

                        if(j == 0 || j == ny)
                        {
                            tendencies.v[face] = 0.0;
                            continue;
                        }

                        const double dy = m_grid.dy;
                        const double spacing = (std::min)(m_grid.dxFace[std::size_t(j)], dy);
                        const double viscosity = damping * spacing * spacing / step;
                        const int south = j - 1;
                        const int north = j;
                        const double piSouth = state.pi[Column2D(south, i)];
                        const double piNorth = state.pi[Column2D(north, i)];
                        const double piFace = 0.5 * (piSouth + piNorth);
                        const double meanU = 0.25 * (state.u[FaceU(k, south, i)] + state.u[FaceU(k, south, i + 1)] + state.u[FaceU(k, north, i)] +
                            state.u[FaceU(k, north, i + 1)]);
                        const double absolute = 0.5 * (vorticity(k, j, i) + vorticity(k, j, i + 1));
                        const double kinetic = (m_kinetic[Center(k, north, i)] - m_kinetic[Center(k, south, i)]) / dy;
                        const double geopotential = (m_geopotential[Center(k, north, i)] - m_geopotential[Center(k, south, i)]) / dy;
                        const double virtualTemperature = 0.5 * (m_virtualTemperature[Center(k, north, i)] +
                            m_virtualTemperature[Center(k, south, i)]);
                        const double pressureTerm = DryGasConstant * virtualTemperature * sigma / (top + sigma * piFace) *
                            (piNorth - piSouth) / dy;
                        double verticalAdvection = 0.0;

                        if(k > 0)
                        {
                            const double sigmaDot = 0.5 * (m_sigmaDot[std::size_t(k) * columns + Column2D(south, i)] +
                                m_sigmaDot[std::size_t(k) * columns + Column2D(north, i)]);
                            verticalAdvection += sigmaDot * (state.v[face] - state.v[FaceV(k - 1, j, i)]);
                        }

                        if(k + 1 < levels)
                        {
                            const double sigmaDot = 0.5 * (m_sigmaDot[std::size_t(k + 1) * columns + Column2D(south, i)] +
                                m_sigmaDot[std::size_t(k + 1) * columns + Column2D(north, i)]);
                            verticalAdvection += sigmaDot * (state.v[FaceV(k + 1, j, i)] - state.v[face]);
                        }

                        verticalAdvection /= 2.0 * thickness(k) * piFace;
                        const double divergenceDamping = viscosity * (m_velocityDivergence[Center(k, north, i)] -
                            m_velocityDivergence[Center(k, south, i)]) / dy;
                        tendencies.v[face] = -absolute * meanU - kinetic - geopotential - pressureTerm - verticalAdvection + divergenceDamping;
                    }
                }
            }
        });
        Lap(5, sectionStart);
    }

    // ---- Time stepping ------------------------------------------------------------------------------------------------------------

    void DynamicalCore::Stage(const AtmosphereState& base, const Tendencies& tendencies, double dt, AtmosphereState& out,
        const AtmosphereState* boundary, const ParallelRunner& run) const
    {
        const int nx = m_grid.nx;
        const int ny = m_grid.ny;
        const int levels = m_grid.Levels();

        run(std::size_t(ny), 1, [&](std::size_t begin, std::size_t end)
        {
            for(int j = int(begin); j < int(end); ++j)
            {
                const std::size_t column0 = Column2D(j, 0);
                const double* piBase = &base.pi[column0];
                double* piNew = &out.pi[column0];

                for(int i = 0; i < nx; ++i)
                {
                    piNew[i] = piBase[i] + dt * tendencies.pi[column0 + std::size_t(i)];
                }

                // The scalars level by level along the row (contiguous; each value's arithmetic is unchanged).
                for(int s = 0; s < ScalarCount; ++s)
                {
                    const std::vector<double>& from = *Scalar(base, s);
                    std::vector<double>& to = *Scalar(out, s);
                    const std::vector<double>& rate = tendencies.scalars[std::size_t(s)];

                    for(int k = 0; k < levels; ++k)
                    {
                        const std::size_t row = Center(k, j, 0);

                        for(int i = 0; i < nx; ++i)
                        {
                            const std::size_t index = row + std::size_t(i);
                            double value = (piBase[i] * from[index] + dt * rate[index]) / piNew[i];

                            // Water species: rounding-level negatives clipped (the limited fluxes keep them monotone).
                            if(s > 0)
                            {
                                value = (std::max)(value, 0.0);
                            }

                            to[index] = value;
                        }
                    }
                }

                for(int k = 0; k < levels; ++k)
                {
                    for(int i = 0; i <= nx; ++i)
                    {
                        const std::size_t face = FaceU(k, j, i);
                        out.u[face] = base.u[face] + dt * tendencies.u[face];
                    }
                }
            }
        });

        run(std::size_t(ny) + 1, 1, [&](std::size_t begin, std::size_t end)
        {
            for(int j = int(begin); j < int(end); ++j)
            {
                for(int k = 0; k < levels; ++k)
                {
                    for(int i = 0; i < nx; ++i)
                    {
                        const std::size_t face = FaceV(k, j, i);
                        out.v[face] = base.v[face] + dt * tendencies.v[face];
                    }
                }
            }
        });

        EnforceEdges(out, boundary);
    }

    void DynamicalCore::EnforceEdges(AtmosphereState& state, const AtmosphereState* boundary) const
    {
        const int nx = m_grid.nx;
        const int ny = m_grid.ny;
        const int levels = m_grid.Levels();

        for(int k = 0; k < levels; ++k)
        {
            if(m_grid.periodicX)
            {
                for(int j = 0; j < ny; ++j)
                {
                    state.u[FaceU(k, j, nx)] = state.u[FaceU(k, j, 0)];
                }
            }
            else
            {
                for(int j = 0; j < ny; ++j)
                {
                    for(const int i : {0, nx})
                    {
                        const std::size_t face = FaceU(k, j, i);
                        // No boundary: the edge face keeps the next interior face's wind (zero gradient).
                        state.u[face] = boundary != nullptr ? boundary->u[face] : state.u[FaceU(k, j, i == 0 ? 1 : nx - 1)];
                    }
                }
            }

            for(int i = 0; i < nx; ++i)
            {
                for(const int j : {0, ny})
                {
                    const std::size_t face = FaceV(k, j, i);

                    if(m_grid.sphere)
                    {
                        state.v[face] = 0.0;
                    }
                    else
                    {
                        state.v[face] = boundary != nullptr ? boundary->v[face] : state.v[FaceV(k, j == 0 ? 1 : ny - 1, i)];
                    }
                }
            }
        }
    }

    void DynamicalCore::Advance(AtmosphereState& state, double seconds, const AtmosphereState* boundary, const ParallelRunner& run)
    {
        if(seconds <= 0.0)
        {
            return;
        }

        const int substeps = (std::max)(1, int(std::ceil(seconds / m_maximumStep - 1.0e-9)));
        const double dt = seconds / double(substeps);
        m_currentStep = dt;
        m_elevation.resize(state.surface.size());

        for(std::size_t column = 0; column < state.surface.size(); ++column)
        {
            m_elevation[column] = state.surface[column].elevation;
        }

        for(int substep = 0; substep < substeps; ++substep)
        {
            // Wicker-Skamarock RK3: y1 = y + dt/3 F(y), y2 = y + dt/2 F(y1), y' = y + dt F(y2).
            ComputeTendencies(state, m_tendencies, boundary, run);
            Stage(state, m_tendencies, dt / 3.0, m_stage1, boundary, run);
            PolarFilter(m_stage1, run);
            ComputeTendencies(m_stage1, m_tendencies, boundary, run);
            Stage(state, m_tendencies, dt / 2.0, m_stage2, boundary, run);
            PolarFilter(m_stage2, run);
            ComputeTendencies(m_stage2, m_tendencies, boundary, run);
            Stage(state, m_tendencies, dt, m_stage1, boundary, run);
            PolarFilter(m_stage1, run);
            std::swap(state.pi, m_stage1.pi);
            std::swap(state.u, m_stage1.u);
            std::swap(state.v, m_stage1.v);
            std::swap(state.theta, m_stage1.theta);
            std::swap(state.vapor, m_stage1.vapor);
            std::swap(state.cloud, m_stage1.cloud);
            std::swap(state.rain, m_stage1.rain);
            std::swap(state.snow, m_stage1.snow);
            Sponge(state, dt, boundary);
        }

        Smooth(state, substeps, run);

        if(boundary != nullptr && !m_grid.periodicX)
        {
            Relax(state, *boundary, run);
        }

        EnforceEdges(state, boundary);
    }

    // ---- Filters ------------------------------------------------------------------------------------------------------------------

    void DynamicalCore::Smooth(AtmosphereState& state, int substeps, const ParallelRunner& run)
    {
        const int nx = m_grid.nx;
        const int ny = m_grid.ny;
        const int levels = m_grid.Levels();
        // The 2-cell wave loses `smoothing` per dynamics substep (at most half per call).
        const double strength = (std::min)(0.5, m_parameters.smoothing * double(substeps)) / 16.0;
        const bool periodic = m_grid.periodicX;

        // One fourth-order pass along x then y on a field laid out [k][rows][width], skipping 2 cells at limited-area edges (and rows
        // next to the poles).
        const auto pass = [&](std::vector<double>& field, int rows, int width, bool periodicField, int firstRow, int lastRow)
        {
            run(std::size_t(levels), 1, [&](std::size_t begin, std::size_t end)
            {
                std::vector<double> line;

                for(int k = int(begin); k < int(end); ++k)
                {
                    double* level = field.data() + std::size_t(k) * std::size_t(rows) * std::size_t(width);

                    for(int j = firstRow; j <= lastRow; ++j)
                    {
                        double* row = level + std::size_t(j) * std::size_t(width);
                        line.assign(row, row + width);
                        const int count = periodicField ? width - (periodic && width == nx + 1 ? 1 : 0) : width;

                        for(int i = 0; i < count; ++i)
                        {
                            if(!periodicField && (i < 2 || i > count - 3))
                            {
                                continue;
                            }

                            const auto at = [&](int index)
                            {
                                return line[std::size_t(periodicField ? (index % count + count) % count : index)];
                            };

                            row[i] -= strength * (at(i - 2) - 4.0 * at(i - 1) + 6.0 * at(i) - 4.0 * at(i + 1) + at(i + 2));
                        }

                        if(periodicField && count < width)
                        {
                            row[count] = row[0];
                        }
                    }

                    // Along y.
                    for(int i = 0; i < width; ++i)
                    {
                        line.resize(std::size_t(rows));

                        for(int j = 0; j < rows; ++j)
                        {
                            line[std::size_t(j)] = level[std::size_t(j) * std::size_t(width) + std::size_t(i)];
                        }

                        for(int j = (std::max)(firstRow, 2); j <= (std::min)(lastRow, rows - 3); ++j)
                        {
                            level[std::size_t(j) * std::size_t(width) + std::size_t(i)] -= strength * (line[std::size_t(j) - 2] -
                                4.0 * line[std::size_t(j) - 1] + 6.0 * line[std::size_t(j)] - 4.0 * line[std::size_t(j) + 1] +
                                line[std::size_t(j) + 2]);
                        }
                    }
                }
            });
        };

        pass(state.u, ny, nx + 1, periodic, 0, ny - 1);
        pass(state.v, ny + 1, nx, periodic, 1, ny - 1);
        pass(state.theta, ny, nx, periodic, 0, ny - 1);
    }

    void DynamicalCore::Sponge(AtmosphereState& state, double dt, const AtmosphereState* boundary) const
    {
        const int nx = m_grid.nx;
        const int ny = m_grid.ny;
        const int levels = (std::min)(m_parameters.spongeLevels, m_grid.Levels());

        const bool polar = m_parameters.polarSponge && m_grid.sphere;
        const double limit = std::cos(m_parameters.polarFilterLatitude * Pi / 180.0);
        // The polar sponge's weight at a latitude's cosine (1 everywhere without it).
        const auto weight = [&](double cosine)
        {
            return polar ? (std::max)(0.0, 1.0 - cosine / limit) : 1.0;
        };

        for(int k = 0; k < levels; ++k)
        {
            const double timeScale = m_parameters.spongeTime * double(k + 1);

            // Toward the boundary state (limited area) or the row's zonal mean (sphere, or no boundary).
            for(int j = 0; j < ny; ++j)
            {
                const double rowWeight = weight(m_grid.sphere ? std::cos(m_grid.latitude[std::size_t(j)]) : 0.0);

                if(rowWeight <= 0.0)
                {
                    continue;
                }

                const double rate = 1.0 - std::exp(-dt * rowWeight / timeScale);
                double mean = 0.0;

                for(int i = 0; i < nx; ++i)
                {
                    mean += state.u[FaceU(k, j, i)];
                }

                mean /= double(nx);

                for(int i = 0; i <= nx; ++i)
                {
                    const std::size_t face = FaceU(k, j, i);
                    const double target = boundary != nullptr && !m_grid.sphere ? boundary->u[face] : mean;
                    state.u[face] += (target - state.u[face]) * rate;
                }
            }

            for(int j = 0; j <= ny; ++j)
            {
                const double faceWeight = weight(m_grid.sphere ? std::cos(-0.5 * Pi + Pi * double(j) / double(ny)) : 0.0);

                if(faceWeight <= 0.0)
                {
                    continue;
                }

                const double rate = 1.0 - std::exp(-dt * faceWeight / timeScale);
                double mean = 0.0;

                for(int i = 0; i < nx; ++i)
                {
                    mean += state.v[FaceV(k, j, i)];
                }

                mean /= double(nx);

                for(int i = 0; i < nx; ++i)
                {
                    const std::size_t face = FaceV(k, j, i);
                    const double target = boundary != nullptr && !m_grid.sphere ? boundary->v[face] : mean;
                    state.v[face] += (target - state.v[face]) * rate;
                }
            }
        }
    }

    void DynamicalCore::Relax(AtmosphereState& state, const AtmosphereState& boundary, const ParallelRunner& run) const
    {
        const int nx = m_grid.nx;
        const int ny = m_grid.ny;
        const int levels = m_grid.Levels();
        const int width = m_parameters.relaxationWidth;

        // Davies: the weight falls from 1 at the edge to 0 at `width` cells in.
        const auto weight = [&](int distance)
        {
            if(distance >= width)
            {
                return 0.0;
            }

            const double x = 1.0 - double(distance) / double(width);
            return x * x;
        };

        run(std::size_t(ny), 1, [&](std::size_t begin, std::size_t end)
        {
            for(int j = int(begin); j < int(end); ++j)
            {
                for(int i = 0; i < nx; ++i)
                {
                    const int distance = (std::min)({i, nx - 1 - i, j, ny - 1 - j});
                    const double alpha = weight(distance);

                    if(alpha <= 0.0)
                    {
                        continue;
                    }

                    const std::size_t column = Column2D(j, i);
                    state.pi[column] += (boundary.pi[column] - state.pi[column]) * alpha;

                    for(int s = 0; s < ScalarCount; ++s)
                    {
                        std::vector<double>& field = *Scalar(state, s);
                        const std::vector<double>& target = *Scalar(boundary, s);

                        for(int k = 0; k < levels; ++k)
                        {
                            const std::size_t index = Center(k, j, i);
                            field[index] += (target[index] - field[index]) * alpha;
                        }
                    }
                }

                for(int i = 0; i <= nx; ++i)
                {
                    const double alpha = weight((std::min)({i, nx - i, j, ny - 1 - j}));

                    if(alpha <= 0.0)
                    {
                        continue;
                    }

                    for(int k = 0; k < levels; ++k)
                    {
                        const std::size_t face = FaceU(k, j, i);
                        state.u[face] += (boundary.u[face] - state.u[face]) * alpha;
                    }
                }
            }
        });

        run(std::size_t(ny) + 1, 1, [&](std::size_t begin, std::size_t end)
        {
            for(int j = int(begin); j < int(end); ++j)
            {
                for(int i = 0; i < nx; ++i)
                {
                    const double alpha = weight((std::min)({i, nx - 1 - i, j, ny - j}));

                    if(alpha <= 0.0)
                    {
                        continue;
                    }

                    for(int k = 0; k < levels; ++k)
                    {
                        const std::size_t face = FaceV(k, j, i);
                        state.v[face] += (boundary.v[face] - state.v[face]) * alpha;
                    }
                }
            }
        });
    }

    void DynamicalCore::PolarFilter(AtmosphereState& state, const ParallelRunner& run) const
    {
        if(!m_grid.sphere)
        {
            return;
        }

        const int nx = m_grid.nx;
        const int ny = m_grid.ny;
        const int levels = m_grid.Levels();
        const double limit = std::cos(m_parameters.polarFilterLatitude * Pi / 180.0);

        // Damps zonal wavenumber m on a row at latitude phi by min(1, cos(phi) / (cos(limit) sin(pi m / nx))) (keeps the effective
        // zonal spacing at least the limit latitude's). A radix-2 FFT for power-of-two rows, a table DFT otherwise.
        const bool powerOfTwo = (nx & (nx - 1)) == 0;

        const auto transform = [&](std::vector<std::complex<double>>& data, bool inverse)
        {
            if(powerOfTwo)
            {
                for(int i = 1, j = 0; i < nx; ++i)
                {
                    int bit = nx >> 1;

                    for(; j & bit; bit >>= 1)
                    {
                        j ^= bit;
                    }

                    j ^= bit;

                    if(i < j)
                    {
                        std::swap(data[std::size_t(i)], data[std::size_t(j)]);
                    }
                }

                for(int length = 2; length <= nx; length <<= 1)
                {
                    const int stride = nx / length;

                    for(int start = 0; start < nx; start += length)
                    {
                        for(int k = 0; k < length / 2; ++k)
                        {
                            std::complex<double> twiddle = m_twiddles[std::size_t(k * stride)];
                            twiddle = inverse ? std::conj(twiddle) : twiddle;
                            const std::complex<double> even = data[std::size_t(start + k)];
                            const std::complex<double> odd = data[std::size_t(start + k + length / 2)] * twiddle;
                            data[std::size_t(start + k)] = even + odd;
                            data[std::size_t(start + k + length / 2)] = even - odd;
                        }
                    }
                }

                return;
            }

            std::vector<std::complex<double>> result(static_cast<std::size_t>(nx));

            for(int m = 0; m < nx; ++m)
            {
                std::complex<double> sum = 0.0;

                for(int i = 0; i < nx; ++i)
                {
                    const std::complex<double> twiddle = m_twiddles[std::size_t((m * i) % nx)];
                    sum += data[std::size_t(i)] * (inverse ? std::conj(twiddle) : twiddle);
                }

                result[std::size_t(m)] = sum;
            }

            data = std::move(result);
        };

        const auto filterRow = [&](double* row, int stride, double cosine, std::vector<std::complex<double>>& spectrum)
        {
            if(cosine >= limit)
            {
                return;
            }

            spectrum.resize(std::size_t(nx));

            for(int i = 0; i < nx; ++i)
            {
                spectrum[std::size_t(i)] = row[std::size_t(i) * std::size_t(stride)];
            }

            transform(spectrum, false);

            for(int m = 1; m <= nx / 2; ++m)
            {
                const double scale = (std::min)(1.0, cosine / (limit * std::sin(Pi * double(m) / double(nx))));
                spectrum[std::size_t(m)] *= scale;

                if(nx - m != m)
                {
                    spectrum[std::size_t(nx - m)] *= scale;
                }
            }

            transform(spectrum, true);

            for(int i = 0; i < nx; ++i)
            {
                row[std::size_t(i) * std::size_t(stride)] = spectrum[std::size_t(i)].real() / double(nx);
            }
        };

        run(std::size_t(ny) + 1, 1, [&](std::size_t begin, std::size_t end)
        {
            std::vector<std::complex<double>> spectrum;

            for(int j = int(begin); j < int(end); ++j)
            {
                const double faceCosine = std::cos(-0.5 * Pi + Pi * double(j) / double(ny));

                for(int k = 0; k < levels; ++k)
                {
                    if(j > 0 && j < ny)
                    {
                        filterRow(&state.v[FaceV(k, j, 0)], 1, faceCosine, spectrum);
                    }

                    if(j < ny)
                    {
                        const double cosine = std::cos(m_grid.latitude[std::size_t(j)]);
                        filterRow(&state.u[FaceU(k, j, 0)], 1, cosine, spectrum);
                        state.u[FaceU(k, j, nx)] = state.u[FaceU(k, j, 0)];
                        filterRow(&state.theta[Center(k, j, 0)], 1, cosine, spectrum);
                    }
                }

                if(j < ny)
                {
                    filterRow(&state.pi[Column2D(j, 0)], 1, std::cos(m_grid.latitude[std::size_t(j)]), spectrum);
                }
            }
        });
    }

    // ---- Physics ------------------------------------------------------------------------------------------------------------------

    void DynamicalCore::Physics(AtmosphereState& state, const ColumnPhysics& physics, double seconds, const SunlightAt& sunlight,
        ColumnOutputs& outputs, const ParallelRunner& run) const
    {
        const int nx = m_grid.nx;
        const int ny = m_grid.ny;
        const int levels = m_grid.Levels();
        const std::size_t columns = m_grid.Columns();
        outputs.diagnostics.resize(columns);
        std::vector<double> eastward(std::size_t(levels) * columns, 0.0);
        std::vector<double> northward(std::size_t(levels) * columns, 0.0);

        run(std::size_t(ny), 1, [&](std::size_t begin, std::size_t end)
        {
            Column column;

            for(int j = int(begin); j < int(end); ++j)
            {
                for(int i = 0; i < nx; ++i)
                {
                    ExtractColumn(state, i, j, column);
                    // The winds before the physics (per-thread scratch: no allocation per column).
                    thread_local std::vector<double> u;
                    thread_local std::vector<double> v;
                    u.resize(column.u.size());
                    v.resize(column.v.size());
                    std::copy_n(column.u.data(), column.u.size(), u.data());
                    std::copy_n(column.v.data(), column.v.size(), v.data());
                    const std::size_t index2D = Column2D(j, i);
                    physics.Step(column, state.surface[index2D], sunlight(i, j), seconds, outputs.diagnostics[index2D]);

                    for(int k = 0; k < levels; ++k)
                    {
                        const std::size_t index = Center(k, j, i);
                        const std::size_t level = std::size_t(k);
                        state.theta[index] = column.theta[level];
                        state.vapor[index] = column.vapor[level];
                        state.cloud[index] = column.cloud[level];
                        state.rain[index] = column.rain[level];
                        state.snow[index] = column.snow[level];
                        eastward[index] = column.u[level] - u[level];
                        northward[index] = column.v[level] - v[level];
                    }
                }
            }
        });

        // The centre wind changes onto the faces (the mean of the two cells; an edge face takes its one cell's).
        run(std::size_t(ny), 1, [&](std::size_t begin, std::size_t end)
        {
            for(int j = int(begin); j < int(end); ++j)
            {
                for(int k = 0; k < levels; ++k)
                {
                    for(int i = 0; i <= nx; ++i)
                    {
                        double change = 0.0;

                        if(m_grid.periodicX)
                        {
                            change = 0.5 * (eastward[Center(k, j, (i - 1 + nx) % nx)] + eastward[Center(k, j, i % nx)]);
                        }
                        else if(i == 0 || i == nx)
                        {
                            change = eastward[Center(k, j, i == 0 ? 0 : nx - 1)];
                        }
                        else
                        {
                            change = 0.5 * (eastward[Center(k, j, i - 1)] + eastward[Center(k, j, i)]);
                        }

                        state.u[FaceU(k, j, i)] += change;
                    }
                }
            }
        });

        run(std::size_t(ny) + 1, 1, [&](std::size_t begin, std::size_t end)
        {
            for(int j = int(begin); j < int(end); ++j)
            {
                if(m_grid.sphere && (j == 0 || j == ny))
                {
                    continue;
                }

                for(int k = 0; k < levels; ++k)
                {
                    for(int i = 0; i < nx; ++i)
                    {
                        double change = 0.0;

                        if(j == 0 || j == ny)
                        {
                            change = northward[Center(k, j == 0 ? 0 : ny - 1, i)];
                        }
                        else
                        {
                            change = 0.5 * (northward[Center(k, j - 1, i)] + northward[Center(k, j, i)]);
                        }

                        state.v[FaceV(k, j, i)] += change;
                    }
                }
            }
        });
    }

    // ---- Nesting ------------------------------------------------------------------------------------------------------------------

    void DynamicalCore::ColumnSounding(const AtmosphereState& state, int i, int j, Sounding& sounding) const
    {
        Column column;
        ExtractColumn(state, i, j, column);
        const VerticalGrid& vertical = m_grid.vertical;
        const std::size_t levels = column.theta.size();
        sounding.surfacePressure = column.surfacePressure;
        sounding.elevation = state.surface[Column2D(j, i)].elevation;
        sounding.pressure.resize(levels);
        sounding.temperature.resize(levels);
        sounding.vapor = column.vapor;
        sounding.cloud = column.cloud;
        sounding.east = column.u;
        sounding.north = column.v;

        for(std::size_t k = 0; k < levels; ++k)
        {
            const double sigma = 0.5 * (vertical.sigmaHalf[k] + vertical.sigmaHalf[k + 1]);
            sounding.pressure[k] = vertical.topPressure + sigma * (column.surfacePressure - vertical.topPressure);
            sounding.temperature[k] = TemperatureFromTheta(column.theta[k], sounding.pressure[k]);
        }
    }

    void BlendSoundings(const Sounding* const* soundings, const double* weights, int count, const VerticalGrid& vertical, Sounding& out)
    {
        const std::size_t levels = soundings[0]->temperature.size();
        out.surfacePressure = 0.0;
        out.elevation = 0.0;

        for(std::vector<double>* field : {&out.pressure, &out.temperature, &out.vapor, &out.cloud, &out.east, &out.north})
        {
            field->assign(levels, 0.0);
        }

        double total = 0.0;

        for(int index = 0; index < count; ++index)
        {
            const Sounding& sounding = *soundings[index];
            const double weight = weights[index];
            total += weight;
            out.surfacePressure += weight * sounding.surfacePressure;
            out.elevation += weight * sounding.elevation;

            for(std::size_t k = 0; k < levels; ++k)
            {
                out.temperature[k] += weight * sounding.temperature[k];
                out.vapor[k] += weight * sounding.vapor[k];
                out.cloud[k] += weight * sounding.cloud[k];
                out.east[k] += weight * sounding.east[k];
                out.north[k] += weight * sounding.north[k];
            }
        }

        const double inverse = total > 0.0 ? 1.0 / total : 0.0;
        out.surfacePressure *= inverse;
        out.elevation *= inverse;

        for(std::size_t k = 0; k < levels; ++k)
        {
            out.temperature[k] *= inverse;
            out.vapor[k] *= inverse;
            out.cloud[k] *= inverse;
            out.east[k] *= inverse;
            out.north[k] *= inverse;
            const double sigma = 0.5 * (vertical.sigmaHalf[k] + vertical.sigmaHalf[k + 1]);
            out.pressure[k] = vertical.topPressure + sigma * (out.surfacePressure - vertical.topPressure);
        }
    }

    void InterpolateSounding(const Sounding& source, double elevation, const VerticalGrid& vertical, Column& out)
    {
        constexpr double Lapse = 0.0065;
        const std::size_t sourceLevels = source.temperature.size();
        const std::size_t bottom = sourceLevels - 1;
        const int levels = vertical.Levels();
        out.Resize(levels);

        // The surface pressure at the target's height: hydrostatic through a layer with the lowest temperature and the standard lapse.
        const double rise = elevation - source.elevation;
        const double surfaceTemperature = source.temperature[bottom] + Lapse * (std::log(source.surfacePressure / source.pressure[bottom]) *
            DryGasConstant * source.temperature[bottom] / Gravity);
        const double meanTemperature = (std::max)(surfaceTemperature - 0.5 * Lapse * rise, 150.0);
        out.surfacePressure = source.surfacePressure * std::exp(-Gravity * rise / (DryGasConstant * meanTemperature));

        for(int k = 0; k < levels; ++k)
        {
            const std::size_t level = std::size_t(k);
            const double sigma = 0.5 * (vertical.sigmaHalf[level] + vertical.sigmaHalf[level + 1]);
            const double pressure = vertical.topPressure + sigma * (out.surfacePressure - vertical.topPressure);
            double temperature = 0.0;
            double vapor = 0.0;
            double cloud = 0.0;
            double east = 0.0;
            double north = 0.0;

            if(pressure >= source.pressure[bottom])
            {
                // Below the sounding: the standard lapse down from its lowest level.
                temperature = source.temperature[bottom] * std::pow(pressure / source.pressure[bottom], DryGasConstant * Lapse / Gravity);
                vapor = source.vapor[bottom];
                cloud = source.cloud[bottom];
                east = source.east[bottom];
                north = source.north[bottom];
            }
            else if(pressure <= source.pressure[0])
            {
                temperature = source.temperature[0];
                vapor = source.vapor[0];
                cloud = source.cloud[0];
                east = source.east[0];
                north = source.north[0];
            }
            else
            {
                std::size_t upper = 0;

                while(upper + 1 < sourceLevels && source.pressure[upper + 1] < pressure)
                {
                    ++upper;
                }

                const std::size_t lower = upper + 1;
                const double t = std::log(pressure / source.pressure[upper]) / std::log(source.pressure[lower] / source.pressure[upper]);

                const auto mix = [&](const std::vector<double>& field)
                {
                    return field[upper] + (field[lower] - field[upper]) * t;
                };

                temperature = mix(source.temperature);
                vapor = mix(source.vapor);
                cloud = mix(source.cloud);
                east = mix(source.east);
                north = mix(source.north);
            }

            // Never supersaturated after the move (the excess would condense at once as a burst).
            vapor = (std::min)((std::max)(vapor, 0.0), SaturationMixingRatio(temperature, pressure));
            out.theta[level] = PotentialTemperature(temperature, pressure);
            out.vapor[level] = vapor;
            out.cloud[level] = (std::max)(cloud, 0.0);
            out.u[level] = east;
            out.v[level] = north;
        }
    }

    // ---- Saves and live climate ---------------------------------------------------------------------------------------------------

    namespace
    {
        template<typename T>
        void PutRaw(std::ostream& stream, const T& value)
        {
            static_assert(std::is_trivially_copyable_v<T>);
            stream.write(reinterpret_cast<const char*>(&value), sizeof(T));
        }

        template<typename T>
        bool GetRaw(std::istream& stream, T& value)
        {
            static_assert(std::is_trivially_copyable_v<T>);
            return bool(stream.read(reinterpret_cast<char*>(&value), sizeof(T)));
        }

        template<typename T>
        void PutVector(std::ostream& stream, const std::vector<T>& values)
        {
            static_assert(std::is_trivially_copyable_v<T>);
            PutRaw(stream, std::uint64_t(values.size()));
            stream.write(reinterpret_cast<const char*>(values.data()), std::streamsize(values.size() * sizeof(T)));
        }

        // Reads into a vector of the size it already has (the grid's): a different size is refused.
        template<typename T>
        bool GetVector(std::istream& stream, std::vector<T>& values)
        {
            std::uint64_t size = 0;

            if(!GetRaw(stream, size) || size != values.size())
            {
                return false;
            }

            return bool(stream.read(reinterpret_cast<char*>(values.data()), std::streamsize(values.size() * sizeof(T))));
        }
    }

    void WritePacked(std::ostream& stream, const double* values, std::size_t count)
    {
        PutRaw(stream, std::uint64_t(count));
        std::vector<std::uint8_t> planes(count * sizeof(double));
        std::uint64_t previous = 0;

        for(std::size_t index = 0; index < count; ++index)
        {
            std::uint64_t bits = 0;
            std::memcpy(&bits, &values[index], sizeof(bits));
            const std::uint64_t delta = bits ^ previous;
            previous = bits;

            for(std::size_t byte = 0; byte < sizeof(double); ++byte)
            {
                planes[byte * count + index] = std::uint8_t(delta >> (8 * byte));
            }
        }

        stream.write(reinterpret_cast<const char*>(planes.data()), std::streamsize(planes.size()));
    }

    bool ReadPacked(std::istream& stream, double* values, std::size_t count)
    {
        std::uint64_t stored = 0;

        if(!GetRaw(stream, stored) || stored != count)
        {
            return false;
        }

        std::vector<std::uint8_t> planes(count * sizeof(double));

        if(!stream.read(reinterpret_cast<char*>(planes.data()), std::streamsize(planes.size())))
        {
            return false;
        }

        std::uint64_t previous = 0;

        for(std::size_t index = 0; index < count; ++index)
        {
            std::uint64_t delta = 0;

            for(std::size_t byte = 0; byte < sizeof(double); ++byte)
            {
                delta |= std::uint64_t(planes[byte * count + index]) << (8 * byte);
            }

            previous ^= delta;
            std::memcpy(&values[index], &previous, sizeof(previous));
        }

        return true;
    }

    namespace
    {
        // A trivially copyable struct array as its byte columns (byte b of every element together): the same field of neighbouring
        // columns lines up for the save's compression. Exact.
        template<typename T>
        void PutColumns(std::ostream& stream, const std::vector<T>& values)
        {
            static_assert(std::is_trivially_copyable_v<T>);
            PutRaw(stream, std::uint64_t(values.size()));
            const std::size_t count = values.size();
            std::vector<std::uint8_t> columns(count * sizeof(T));
            const auto* bytes = reinterpret_cast<const std::uint8_t*>(values.data());

            for(std::size_t index = 0; index < count; ++index)
            {
                for(std::size_t byte = 0; byte < sizeof(T); ++byte)
                {
                    columns[byte * count + index] = bytes[index * sizeof(T) + byte];
                }
            }

            stream.write(reinterpret_cast<const char*>(columns.data()), std::streamsize(columns.size()));
        }

        template<typename T>
        bool GetColumns(std::istream& stream, std::vector<T>& values)
        {
            static_assert(std::is_trivially_copyable_v<T>);
            std::uint64_t size = 0;

            if(!GetRaw(stream, size) || size != values.size())
            {
                return false;
            }

            const std::size_t count = values.size();
            std::vector<std::uint8_t> columns(count * sizeof(T));

            if(!stream.read(reinterpret_cast<char*>(columns.data()), std::streamsize(columns.size())))
            {
                return false;
            }

            auto* bytes = reinterpret_cast<std::uint8_t*>(values.data());

            for(std::size_t index = 0; index < count; ++index)
            {
                for(std::size_t byte = 0; byte < sizeof(T); ++byte)
                {
                    bytes[index * sizeof(T) + byte] = columns[byte * count + index];
                }
            }

            return true;
        }

        // The outputs' scalar fields, in one order for writing and reading.
        template<typename Diagnostics, typename Visit>
        void ForEachScalar(Diagnostics& diagnostics, const Visit& visit)
        {
            for(auto* field : {&diagnostics.boundaryLayerHeight, &diagnostics.lclHeight, &diagnostics.cape, &diagnostics.cin,
                &diagnostics.convectiveBase, &diagnostics.convectiveTop, &diagnostics.cumulusBase, &diagnostics.cumulusTop,
                &diagnostics.cumulusCover, &diagnostics.convectiveMassFlux, &diagnostics.convectivePrecipitation,
                &diagnostics.inversionHeight, &diagnostics.inversionStrength, &diagnostics.sensibleHeat, &diagnostics.latentHeat,
                &diagnostics.outgoingLongwave, &diagnostics.absorbedShortwave, &diagnostics.surfaceRain, &diagnostics.surfaceSnow,
                &diagnostics.evaporation, &diagnostics.runoff})
            {
                visit(*field);
            }
        }

        constexpr std::size_t OutputScalarCount = 21;
    }

    namespace
    {
        void Snap(double& value)
        {
            value = double(float(value));
        }

        void Snap(std::vector<double>& values)
        {
            for(std::size_t index = 0; index < values.size(); ++index)
            {
                Snap(values[index]);
            }
        }
    }

    void SnapToSavePrecision(AtmosphereState& state)
    {
        for(std::vector<double>* field : {&state.pi, &state.u, &state.v, &state.theta, &state.vapor, &state.cloud, &state.rain,
            &state.snow})
        {
            Snap(*field);
        }

        for(std::size_t index = 0; index < state.surface.size(); ++index)
        {
            Surface& surface = state.surface[index];

            for(double* value : {&surface.elevation, &surface.albedo, &surface.roughness, &surface.skinTemperature, &surface.deepTemperature,
                &surface.seaTemperature, &surface.seaClimateTemperature, &surface.soilMoisture, &surface.soilCapacity, &surface.snowWater,
                &surface.surfaceWater, &surface.extraHeat, &surface.extraMoisture, &surface.lift})
            {
                Snap(*value);
            }
        }
    }

    void SnapToSavePrecision(ColumnOutputs& outputs)
    {
        for(std::size_t index = 0; index < outputs.diagnostics.size(); ++index)
        {
            ColumnDiagnostics& diagnostics = outputs.diagnostics[index];
            ForEachScalar(diagnostics, [](double& value)
            {
                Snap(value);
            });
            Snap(diagnostics.cover);
        }
    }

    void WriteState(std::ostream& stream, const AtmosphereState& state)
    {
        for(const std::vector<double>* field : {&state.pi, &state.u, &state.v, &state.theta, &state.vapor, &state.cloud, &state.rain,
            &state.snow})
        {
            WritePacked(stream, field->data(), field->size());
        }

        PutColumns(stream, state.surface);
    }

    bool ReadState(std::istream& stream, AtmosphereState& state)
    {
        for(std::vector<double>* field : {&state.pi, &state.u, &state.v, &state.theta, &state.vapor, &state.cloud, &state.rain,
            &state.snow})
        {
            if(!ReadPacked(stream, field->data(), field->size()))
            {
                return false;
            }
        }

        return GetColumns(stream, state.surface);
    }

    void WriteOutputs(std::ostream& stream, const ColumnOutputs& outputs)
    {
        // Field by field over the columns: each scalar, the deep-convection flags, the per-level cover (all columns have the same
        // level count), then the slots and ground as byte columns.
        const std::vector<ColumnDiagnostics>& all = outputs.diagnostics;
        const std::size_t count = all.size();
        const std::uint64_t levels = count > 0 ? all.front().cover.size() : 0;
        PutRaw(stream, std::uint64_t(count));
        PutRaw(stream, levels);
        std::vector<double> values(count);

        for(std::size_t field = 0; field < OutputScalarCount; ++field)
        {
            for(std::size_t index = 0; index < count; ++index)
            {
                std::size_t at = 0;
                ForEachScalar(all[index], [&](const double& value)
                {
                    if(at++ == field)
                    {
                        values[index] = value;
                    }
                });
            }

            WritePacked(stream, values.data(), count);
        }

        std::vector<std::uint8_t> deep(count);
        std::vector<std::uint16_t> coverSizes(count);
        std::vector<double> cover(count * std::size_t(levels));
        std::vector<std::array<SlotSample, PrimarySlotCount>> slots(count);
        std::vector<GroundSample> ground(count);

        for(std::size_t index = 0; index < count; ++index)
        {
            const ColumnDiagnostics& diagnostics = all[index];
            deep[index] = diagnostics.deepConvection ? 1 : 0;
            coverSizes[index] = std::uint16_t((std::min)(diagnostics.cover.size(), std::size_t(levels)));

            for(std::size_t k = 0; k < std::size_t(levels); ++k)
            {
                cover[k * count + index] = k < diagnostics.cover.size() ? diagnostics.cover[k] : 0.0;
            }

            slots[index] = diagnostics.slots;
            ground[index] = diagnostics.ground;
        }

        stream.write(reinterpret_cast<const char*>(deep.data()), std::streamsize(deep.size()));
        PutColumns(stream, coverSizes);
        WritePacked(stream, cover.data(), cover.size());
        PutColumns(stream, slots);
        PutColumns(stream, ground);
    }

    bool ReadOutputs(std::istream& stream, ColumnOutputs& outputs)
    {
        std::vector<ColumnDiagnostics>& all = outputs.diagnostics;
        const std::size_t count = all.size();
        std::uint64_t stored = 0;
        std::uint64_t levels = 0;

        if(!GetRaw(stream, stored) || stored != count || !GetRaw(stream, levels) || levels > 4096)
        {
            return false;
        }

        std::vector<double> values(count);

        for(std::size_t field = 0; field < OutputScalarCount; ++field)
        {
            if(!ReadPacked(stream, values.data(), count))
            {
                return false;
            }

            for(std::size_t index = 0; index < count; ++index)
            {
                std::size_t at = 0;
                ForEachScalar(all[index], [&](double& value)
                {
                    if(at++ == field)
                    {
                        value = values[index];
                    }
                });
            }
        }

        std::vector<std::uint8_t> deep(count);
        std::vector<std::uint16_t> coverSizes(count);
        std::vector<double> cover(count * std::size_t(levels));
        std::vector<std::array<SlotSample, PrimarySlotCount>> slots(count);
        std::vector<GroundSample> ground(count);

        if(!stream.read(reinterpret_cast<char*>(deep.data()), std::streamsize(deep.size())) || !GetColumns(stream, coverSizes) ||
            !ReadPacked(stream, cover.data(), cover.size()) || !GetColumns(stream, slots) || !GetColumns(stream, ground))
        {
            return false;
        }

        for(std::size_t index = 0; index < count; ++index)
        {
            ColumnDiagnostics& diagnostics = all[index];
            diagnostics.deepConvection = deep[index] != 0;
            diagnostics.cover.resize(std::size_t((std::min)(std::uint64_t(coverSizes[index]), levels)));

            for(std::size_t k = 0; k < diagnostics.cover.size(); ++k)
            {
                diagnostics.cover[k] = cover[k * count + index];
            }

            diagnostics.slots = slots[index];
            diagnostics.ground = ground[index];
        }

        return true;
    }

    void AdjustClimate(const VerticalGrid& vertical, AtmosphereState& state, double seaChangeK, double airChangeK, double humidityRatio)
    {
        const std::size_t columns = state.pi.size();
        const std::size_t levels = columns > 0 ? state.theta.size() / columns : 0;

        for(Surface& surface : state.surface)
        {
            surface.seaTemperature += seaChangeK;
            surface.seaClimateTemperature += seaChangeK;
        }

        for(std::size_t k = 0; k < levels; ++k)
        {
            const double sigma = 0.5 * (vertical.sigmaHalf[k] + vertical.sigmaHalf[k + 1]);

            for(std::size_t column = 0; column < columns; ++column)
            {
                const std::size_t index = k * columns + column;
                const double pressure = vertical.topPressure + sigma * state.pi[column];
                const double temperature = TemperatureFromTheta(state.theta[index], pressure) + airChangeK;
                state.theta[index] = PotentialTemperature(temperature, pressure);
                state.vapor[index] = (std::min)(state.vapor[index] * humidityRatio,
                    (std::max)(state.vapor[index], SaturationMixingRatio(temperature, pressure)));
            }
        }
    }
}
