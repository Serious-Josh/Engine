#include "Weather/WeatherLocal.h"

#include "Scene/WeatherSettings.h"
#include "Weather/WeatherThermo.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <istream>
#include <ostream>

namespace Weather
{
    using namespace Thermo;

    namespace
    {
        constexpr double Pi = 3.14159265358979323846;
        constexpr double Degrees = Pi / 180.0;
        // The mean temperature the background's pressure slope uses for its geostrophic balance.
        constexpr double BalanceTemperature = 260.0;

        double Milliseconds(std::chrono::steady_clock::time_point start)
        {
            return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        }

        // A seeded value in [-1, 1] per cell and level (the starting perturbation, AT6).
        double SeedNoise(std::uint64_t seed, int i, int j, int k)
        {
            std::uint64_t h = seed * 0x9E3779B97F4A7C15ull + std::uint64_t(i) * 0xBF58476D1CE4E5B9ull + std::uint64_t(j) * 0x94D049BB133111EBull +
                std::uint64_t(k) * 0xD6E8FEB86659FD93ull;
            h ^= h >> 31;
            h *= 0x7FB5D329728EA185ull;
            h ^= h >> 27;
            h *= 0x81DADEF4BC2DD44Dull;
            h ^= h >> 33;
            return double(h >> 11) / double(1ull << 52) - 1.0;
        }

        // The climatological low-level wind (east, north m/s): easterly trades, westerlies poleward of ~30 degrees.
        void ClimateWind(double latitudeDegrees, double& east, double& north)
        {
            const double absolute = std::abs(latitudeDegrees);
            const double westerly = std::clamp((absolute - 22.0) / 14.0, 0.0, 1.0);
            const double polar = std::clamp((absolute - 62.0) / 10.0, 0.0, 1.0);
            east = -5.0 * (1.0 - westerly) + 7.0 * westerly * (1.0 - polar) - 3.0 * polar;
            north = 0.0;
        }
    }

    AreaConfig AreaConfig::Local()
    {
        return AreaConfig{};
    }

    AreaConfig AreaConfig::Regional()
    {
        AreaConfig config;
        config.size = 128;
        config.cellMeters = 20000.0;
        config.levels = 16;
        config.stretch = 1.5;
        config.stepSeconds = 150.0;
        config.sceneSun = false;
        return config;
    }

    AreaWeather::AreaWeather(const AreaConfig& config, std::shared_ptr<const Planet> planet, SurfaceProvider surfaces) :
        m_config(config), m_planet(planet ? std::move(planet) : Planet::Procedural()), m_surfaces(std::move(surfaces))
    {
        const VerticalGrid vertical = VerticalGrid::Stretched(m_config.levels, m_config.topPressure, m_config.stretch);
        DynamicsParameters parameters;
        parameters.spongeTime = m_config.cellMeters < 5000.0 ? 900.0 : 3600.0;
        m_core = std::make_unique<DynamicalCore>(DynamicsGrid::TangentPlane(m_config.size, m_config.size, m_config.cellMeters,
            m_config.latitudeDegrees, vertical), parameters);
        m_physics = std::make_unique<ColumnPhysics>(vertical);
        GeneraThresholds genera;
        m_physics->SetGenera(genera);
    }

    double AreaWeather::EastOf(int i) const
    {
        return (double(i) + 0.5 - 0.5 * double(m_config.size)) * m_config.cellMeters;
    }

    double AreaWeather::NorthOf(int j) const
    {
        return (double(j) + 0.5 - 0.5 * double(m_config.size)) * m_config.cellMeters;
    }

    double AreaWeather::LatitudeOf(int j) const
    {
        return m_config.latitudeDegrees + NorthOf(j) / EarthRadius / Degrees;
    }

    double AreaWeather::LongitudeOf(int i, int j) const
    {
        const double cosine = (std::max)(std::cos(LatitudeOf(j) * Degrees), 0.05);
        double longitude = m_config.longitudeDegrees + EastOf(i) / (EarthRadius * cosine) / Degrees;

        if(longitude > 180.0)
        {
            longitude -= 360.0;
        }
        else if(longitude < -180.0)
        {
            longitude += 360.0;
        }

        return longitude;
    }

    void AreaWeather::BackgroundColumn(const Surface& surface, double, double longitudeDegrees, Column& column,
        double& eastWind, double& northWind) const
    {
        const VerticalGrid& vertical = m_core->Grid().vertical;
        const int levels = vertical.Levels();
        // One climatological air mass over the whole area (the centre's): horizontal contrasts come from the surfaces and from the
        // coarser tier at the edges, not from an unbalanced starting gradient.
        const double month = FractionalMonth(m_config.month, m_config.day);
        const double seaLevelTemperature = m_planet->AirTemperature(m_config.latitudeDegrees, m_config.longitudeDegrees, month) +
            m_config.temperatureOffsetK;
        (void)longitudeDegrees;

        ClimatologicalColumn(vertical, seaLevelTemperature, m_config.latitudeDegrees, m_config.humidityScale, surface.elevation, column);
        ClimateWind(m_config.latitudeDegrees, eastWind, northWind);

        if(m_config.backgroundWind)
        {
            eastWind = (*m_config.backgroundWind)[0];
            northWind = (*m_config.backgroundWind)[1];
        }

        // Geostrophic wind of the background's pressure slope, proportional to the level's temperature (thermal balance of a
        // horizontally uniform column).
        for(int k = 0; k < levels; ++k)
        {
            const std::size_t level = std::size_t(k);
            const double sigma = 0.5 * (vertical.sigmaHalf[level] + vertical.sigmaHalf[level + 1]);
            const double pressure = vertical.topPressure + sigma * (column.surfacePressure - vertical.topPressure);
            const double temperature = TemperatureFromTheta(column.theta[level], pressure);
            column.u[level] = eastWind * temperature / BalanceTemperature;
            column.v[level] = northWind * temperature / BalanceTemperature;
        }
    }

    void AreaWeather::Initialize()
    {
        const DynamicsGrid& grid = m_core->Grid();
        const int size = m_config.size;
        const int levels = grid.Levels();
        const double month = FractionalMonth(m_config.month, m_config.day);
        const double coriolis = 2.0 * EarthRotation * std::sin(m_config.latitudeDegrees * Degrees);
        // The balance needs a Coriolis parameter; near the equator the background is not balanced (the tier adjusts).
        const double balance = coriolis >= 0.0 ? (std::max)(coriolis, 3.0e-5) : (std::min)(coriolis, -3.0e-5);
        m_state.Allocate(grid);
        m_baseSurfaces.resize(grid.Columns());
        std::vector<double> centerEast(std::size_t(levels) * grid.Columns(), 0.0);
        std::vector<double> centerNorth(std::size_t(levels) * grid.Columns(), 0.0);
        Column column;

        for(int j = 0; j < size; ++j)
        {
            for(int i = 0; i < size; ++i)
            {
                const double latitude = LatitudeOf(j);
                const double longitude = LongitudeOf(i, j);
                Surface surface = m_surfaces ? m_surfaces(EastOf(i), NorthOf(j), latitude, longitude) :
                    m_planet->SurfaceAt(latitude, longitude, month);
                surface.seaTemperature += m_config.seaSurfaceAnomalyK;
                surface.seaClimateTemperature += m_config.seaSurfaceAnomalyK;
                surface.slabOcean = m_config.slabOcean;
                double east = 0.0;
                double north = 0.0;
                BackgroundColumn(surface, latitude, longitude, column, east, north);
                // The pressure slope that balances the background wind: d ln ps / d north = -f U / (R T), d / d east = f V / (R T).
                const double slope = -balance * (east * NorthOf(j) - north * EastOf(i)) / (DryGasConstant * BalanceTemperature);
                const double surfacePressure = column.surfacePressure * std::exp(slope);
                const std::size_t index2D = m_core->Column2D(j, i);
                m_state.pi[index2D] = surfacePressure - grid.vertical.topPressure;
                m_state.surface[index2D] = surface;
                m_baseSurfaces[index2D] = surface;

                for(int k = 0; k < levels; ++k)
                {
                    const std::size_t index = m_core->Center(k, j, i);
                    m_state.theta[index] = column.theta[std::size_t(k)];
                    m_state.vapor[index] = column.vapor[std::size_t(k)];
                    centerEast[index] = column.u[std::size_t(k)];
                    centerNorth[index] = column.v[std::size_t(k)];
                }
            }
        }

        for(int k = 0; k < levels; ++k)
        {
            for(int j = 0; j < size; ++j)
            {
                for(int i = 0; i <= size; ++i)
                {
                    const double west = centerEast[m_core->Center(k, j, (std::max)(i - 1, 0))];
                    const double east = centerEast[m_core->Center(k, j, (std::min)(i, size - 1))];
                    m_state.u[m_core->FaceU(k, j, i)] = 0.5 * (west + east);
                }
            }

            for(int j = 0; j <= size; ++j)
            {
                for(int i = 0; i < size; ++i)
                {
                    const double south = centerNorth[m_core->Center(k, (std::max)(j - 1, 0), i)];
                    const double north = centerNorth[m_core->Center(k, (std::min)(j, size - 1), i)];
                    m_state.v[m_core->FaceV(k, j, i)] = 0.5 * (south + north);
                }
            }
        }

        m_boundary = m_state;
        m_initial = m_state;
        m_externalBoundary = false;
        BuildReferences();

        // AT6: the seed's small boundary-layer perturbation (0.2 K in the lowest levels).
        for(int k = (std::max)(levels - 6, 0); k < levels; ++k)
        {
            for(int j = 0; j < size; ++j)
            {
                for(int i = 0; i < size; ++i)
                {
                    m_state.theta[m_core->Center(k, j, i)] += m_config.perturbationK * SeedNoise(m_config.seed, i, j, k);
                }
            }
        }

        m_outputs.diagnostics.assign(grid.Columns(), ColumnDiagnostics{});
        m_time = 0.0;
    }

    void AreaWeather::SetBoundary(const AtmosphereState& boundary)
    {
        m_boundary = boundary;
        m_externalBoundary = true;
    }

    namespace
    {
        // Reference families: 0 sea, 1 land (land, forest, urban), 2 ice.
        std::uint8_t Family(SurfaceKind kind)
        {
            return kind == SurfaceKind::Sea ? 0 : kind == SurfaceKind::Ice ? 2 : 1;
        }

        constexpr int BoundaryBand = 8;
    }

    void AreaWeather::Nest(const SoundingSampler& sampler, bool everyCell)
    {
        // The coarser tier's columns brought onto this grid's cells (heights and levels), in the edge band (one cell wider, for the
        // band's inner faces) or everywhere.
        const DynamicsGrid& grid = m_core->Grid();
        const int size = m_config.size;
        const int levels = grid.Levels();
        const int band = BoundaryBand + 1;
        AtmosphereState& target = everyCell ? m_state : m_boundary;

        if(target.theta.empty())
        {
            target = m_state;
        }

        std::vector<double> centerEast(std::size_t(levels) * grid.Columns(), 0.0);
        std::vector<double> centerNorth(std::size_t(levels) * grid.Columns(), 0.0);
        std::vector<std::uint8_t> filled(grid.Columns(), 0);
        const auto inside = [&](int i, int j)
        {
            return everyCell || i < band || j < band || i >= size - band || j >= size - band;
        };

        Sounding sounding;
        Column column;

        for(int j = 0; j < size; ++j)
        {
            for(int i = 0; i < size; ++i)
            {
                if(!inside(i, j))
                {
                    continue;
                }

                const std::size_t index2D = m_core->Column2D(j, i);
                sampler(LatitudeOf(j), LongitudeOf(i, j), EastOf(i), NorthOf(j), sounding);
                InterpolateSounding(sounding, m_state.surface[index2D].elevation, grid.vertical, column);
                target.pi[index2D] = column.surfacePressure - grid.vertical.topPressure;
                filled[index2D] = 1;

                for(int k = 0; k < levels; ++k)
                {
                    const std::size_t level = std::size_t(k);
                    const std::size_t index = m_core->Center(k, j, i);
                    target.theta[index] = column.theta[level];
                    target.vapor[index] = column.vapor[level];
                    target.cloud[index] = column.cloud[level];
                    target.rain[index] = 0.0;
                    target.snow[index] = 0.0;
                    centerEast[index] = column.u[level];
                    centerNorth[index] = column.v[level];
                }
            }
        }

        for(int k = 0; k < levels; ++k)
        {
            for(int j = 0; j < size; ++j)
            {
                for(int i = 0; i <= size; ++i)
                {
                    const int west = (std::max)(i - 1, 0);
                    const int east = (std::min)(i, size - 1);

                    if(filled[m_core->Column2D(j, west)] != 0 && filled[m_core->Column2D(j, east)] != 0)
                    {
                        target.u[m_core->FaceU(k, j, i)] = 0.5 * (centerEast[m_core->Center(k, j, west)] +
                            centerEast[m_core->Center(k, j, east)]);
                    }
                }
            }

            for(int j = 0; j <= size; ++j)
            {
                for(int i = 0; i < size; ++i)
                {
                    const int south = (std::max)(j - 1, 0);
                    const int north = (std::min)(j, size - 1);

                    if(filled[m_core->Column2D(south, i)] != 0 && filled[m_core->Column2D(north, i)] != 0)
                    {
                        target.v[m_core->FaceV(k, j, i)] = 0.5 * (centerNorth[m_core->Center(k, south, i)] +
                            centerNorth[m_core->Center(k, north, i)]);
                    }
                }
            }
        }

        m_externalBoundary = true;

        if(everyCell)
        {
            m_boundary = m_state;
            m_initial = m_state;
            m_outputs.diagnostics.assign(grid.Columns(), ColumnDiagnostics{});
        }
    }

    void AreaWeather::SampleSounding(double eastMeters, double northMeters, Sounding& sounding) const
    {
        const int size = m_config.size;
        const double x = std::clamp(eastMeters / m_config.cellMeters + 0.5 * double(size) - 0.5, 0.0, double(size - 1));
        const double y = std::clamp(northMeters / m_config.cellMeters + 0.5 * double(size) - 0.5, 0.0, double(size - 1));
        const int i0 = (std::min)(int(x), size - 2);
        const int j0 = (std::min)(int(y), size - 2);
        const double fx = x - double(i0);
        const double fy = y - double(j0);
        Sounding corners[4];
        m_core->ColumnSounding(m_state, i0, j0, corners[0]);
        m_core->ColumnSounding(m_state, i0 + 1, j0, corners[1]);
        m_core->ColumnSounding(m_state, i0, j0 + 1, corners[2]);
        m_core->ColumnSounding(m_state, i0 + 1, j0 + 1, corners[3]);
        const Sounding* pointers[4] = {&corners[0], &corners[1], &corners[2], &corners[3]};
        const double weights[4] = {(1.0 - fx) * (1.0 - fy), fx * (1.0 - fy), (1.0 - fx) * fy, fx * fy};
        BlendSoundings(pointers, weights, 4, m_core->Grid().vertical, sounding);
    }

    void AreaWeather::BuildReferences()
    {
        const int size = m_config.size;
        std::array<Surface, 3> sums{};
        std::array<int, 3> counts{};
        m_referenceOf.assign(std::size_t(size) * std::size_t(size), 0);

        for(int j = 0; j < size; ++j)
        {
            for(int i = 0; i < size; ++i)
            {
                const std::size_t index = m_core->Column2D(j, i);
                const Surface& surface = m_baseSurfaces[index];
                const std::uint8_t family = Family(surface.kind);
                m_referenceOf[index] = family;
                Surface& sum = sums[family];

                if(counts[family] == 0)
                {
                    sum = surface;
                    sum.elevation = 0.0;
                    sum.albedo = 0.0;
                    sum.roughness = 0.0;
                    sum.skinTemperature = 0.0;
                    sum.deepTemperature = 0.0;
                    sum.seaTemperature = 0.0;
                    sum.seaClimateTemperature = 0.0;
                    sum.soilMoisture = 0.0;
                }

                sum.elevation += surface.elevation;
                sum.albedo += surface.albedo;
                sum.roughness += std::log((std::max)(surface.roughness, 1.0e-5));
                sum.skinTemperature += surface.skinTemperature;
                sum.deepTemperature += surface.deepTemperature;
                sum.seaTemperature += surface.seaTemperature;
                sum.seaClimateTemperature += surface.seaClimateTemperature;
                sum.soilMoisture += surface.soilMoisture;
                ++counts[family];
            }
        }

        m_references.assign(3, Reference{});

        for(std::size_t family = 0; family < 3; ++family)
        {
            if(counts[family] == 0)
            {
                continue;
            }

            const double share = 1.0 / double(counts[family]);
            Surface surface = sums[family];
            surface.elevation *= share;
            surface.albedo *= share;
            surface.roughness = std::exp(surface.roughness * share);
            surface.skinTemperature *= share;
            surface.deepTemperature *= share;
            surface.seaTemperature *= share;
            surface.seaClimateTemperature *= share;
            surface.soilMoisture *= share;
            Reference& reference = m_references[family];
            reference.surface = surface;
            reference.startSurface = surface;
            double east = 0.0;
            double north = 0.0;
            BackgroundColumn(surface, m_config.latitudeDegrees, m_config.longitudeDegrees, reference.initial, east, north);
            reference.column = reference.initial;
        }
    }

    void AreaWeather::AdvanceReferences(double stepSeconds, const Sunlight& sun)
    {
        for(Reference& reference : m_references)
        {
            if(reference.initial.theta.empty())
            {
                continue;
            }

            // The reference's wind stays the background's (it has no pressure gradient to keep it).
            reference.column.u = reference.initial.u;
            reference.column.v = reference.initial.v;
            m_physics->Step(reference.column, reference.surface, sun, stepSeconds, reference.diagnostics);
        }
    }

    void AreaWeather::ApplyReferenceChanges(bool everyCell)
    {
        // The starting state plus the reference's change; condensate as the reference's. The edge band only (the boundary), or every
        // cell of the state itself (spin-up).
        const int size = m_config.size;
        const int levels = m_core->Grid().Levels();
        AtmosphereState& target = everyCell ? m_state : m_boundary;

        for(int j = 0; j < size; ++j)
        {
            for(int i = 0; i < size; ++i)
            {
                if(!everyCell && i >= BoundaryBand && j >= BoundaryBand && i < size - BoundaryBand && j < size - BoundaryBand)
                {
                    continue;
                }

                const std::size_t column = m_core->Column2D(j, i);
                const Reference& reference = m_references[m_referenceOf[column]];

                for(int k = 0; k < levels; ++k)
                {
                    const std::size_t level = std::size_t(k);
                    const std::size_t index = m_core->Center(k, j, i);
                    target.theta[index] = m_initial.theta[index] + reference.column.theta[level] - reference.initial.theta[level];
                    target.vapor[index] = (std::max)(m_initial.vapor[index] + reference.column.vapor[level] -
                        reference.initial.vapor[level], 0.0);
                    target.cloud[index] = reference.column.cloud[level];
                    target.rain[index] = reference.column.rain[level];
                    target.snow[index] = reference.column.snow[level];
                }

                if(everyCell)
                {
                    // Ground temperatures and water move by the reference's change too.
                    Surface& surface = m_state.surface[column];
                    const Surface& base = m_baseSurfaces[column];
                    surface.skinTemperature = base.skinTemperature + reference.surface.skinTemperature - reference.startSurface.skinTemperature;
                    surface.deepTemperature = base.deepTemperature + reference.surface.deepTemperature - reference.startSurface.deepTemperature;
                    surface.seaTemperature = base.seaTemperature + reference.surface.seaTemperature - reference.startSurface.seaTemperature;
                    surface.surfaceWater = reference.surface.surfaceWater;
                    surface.snowWater = base.snowWater + reference.surface.snowWater - reference.startSurface.snowWater;
                    surface.soilMoisture = (std::max)(base.soilMoisture + reference.surface.soilMoisture -
                        reference.startSurface.soilMoisture, 0.0);
                }
            }
        }
    }

    void AreaWeather::SpinUp(double seconds)
    {
        if(seconds <= 0.0)
        {
            return;
        }

        const int steps = (std::max)(1, int(std::ceil(seconds / m_config.stepSeconds)));
        const double step = seconds / double(steps);
        const double startHour = m_config.startHour - seconds / 3600.0;
        const int centre = m_config.size / 2;
        const double longitudeOffset = (LongitudeOf(centre, centre) - m_config.longitudeDegrees) / 15.0;
        const double day = double(DayOfYear(m_config.month, m_config.day));

        for(int index = 0; index < steps; ++index)
        {
            const double hour = startHour + (double(index) + 0.5) * step / 3600.0;
            const double wrapped = std::fmod(hour + 48.0, 24.0);
            AdvanceReferences(step, SunAt(LatitudeOf(centre), day, wrapped + longitudeOffset));
        }

        ApplyReferenceChanges(true);
        // Starting over from the spun-up air: the references' change so far is now in the state (the boundary follows from here).
        m_initial = m_state;
        m_baseSurfaces = m_state.surface;

        for(Reference& reference : m_references)
        {
            reference.initial = reference.column;
            reference.startSurface = reference.surface;
        }

        m_boundary = m_state;
    }

    void AreaWeather::SetSceneSun(const std::optional<std::array<double, 3>>& direction)
    {
        m_sceneSun = direction;
    }

    void AreaWeather::SetNudges(const std::vector<WeatherVolume>& volumes)
    {
        const int size = m_config.size;
        const double angle = m_config.northDegrees * Degrees;

        for(int j = 0; j < size; ++j)
        {
            for(int i = 0; i < size; ++i)
            {
                const std::size_t index = m_core->Column2D(j, i);
                const Surface& base = m_baseSurfaces[index];
                Surface& surface = m_state.surface[index];
                surface.kind = base.kind;
                surface.albedo = base.albedo;
                surface.roughness = base.roughness;
                surface.extraHeat = 0.0;
                surface.extraMoisture = 0.0;
                surface.lift = 0.0;
                // World position of the cell: east along (cos n, -sin n), north along (sin n, cos n) in (x, z).
                const double x = EastOf(i) * std::cos(angle) + NorthOf(j) * std::sin(angle);
                const double z = -EastOf(i) * std::sin(angle) + NorthOf(j) * std::cos(angle);

                for(const WeatherVolume& volume : volumes)
                {
                    if(!volume.enabled || volume.kind != WeatherVolumeKind::Nudge)
                    {
                        continue;
                    }

                    const double weight = double(VolumeWeight(volume, x, z));

                    if(weight <= 0.0)
                    {
                        continue;
                    }

                    surface.extraHeat += weight * double(volume.heatWattsPerSquareMeter);
                    surface.extraMoisture += weight * double(volume.moistureMillimetersPerDay) / 86400.0;
                    surface.lift += weight * double(volume.liftMetersPerSecond);

                    if(weight >= 0.5 && volume.surface != WeatherSurfaceType::Unchanged)
                    {
                        static constexpr SurfaceKind Kinds[] = {SurfaceKind::Land, SurfaceKind::Sea, SurfaceKind::Land, SurfaceKind::Forest,
                            SurfaceKind::Urban, SurfaceKind::Ice};
                        static constexpr double Albedos[] = {0.2, 0.06, 0.2, 0.13, 0.15, 0.6};
                        static constexpr double Roughness[] = {0.1, 2.0e-4, 0.1, 1.0, 1.0, 1.0e-3};
                        const std::size_t type = std::size_t(volume.surface);
                        surface.kind = Kinds[type];
                        surface.albedo = Albedos[type];
                        surface.roughness = Roughness[type];
                    }

                    if(weight >= 0.5 && volume.roughnessMeters > 0.0f)
                    {
                        surface.roughness = double(volume.roughnessMeters);
                    }
                }
            }
        }
    }

    void AreaWeather::SetSteering(std::vector<SteeringTarget> steering, double clockOffsetSeconds)
    {
        m_steering = std::move(steering);
        m_steeringOffset = clockOffsetSeconds;
    }

    double AreaWeather::SteeringRamp(const SteeringTarget& target, double hours)
    {
        // In from the start to the peak, held to the end, out again over the ramp-in's length.
        const double ramp = (std::max)(target.peakHours - target.startHours, 1.0e-6);

        if(hours <= target.startHours)
        {
            return 0.0;
        }

        if(hours < target.peakHours)
        {
            return (hours - target.startHours) / ramp;
        }

        if(hours <= target.endHours)
        {
            return 1.0;
        }

        return (std::max)(0.0, 1.0 - (hours - target.endHours) / ramp);
    }

    void AreaWeather::ApplySteering(double seconds, const ParallelRunner& run)
    {
        if(m_steering.empty())
        {
            return;
        }

        const double hours = (m_time - m_steeringOffset) / 3600.0;
        std::vector<std::pair<const SteeringTarget*, double>> active;

        for(const SteeringTarget& target : m_steering)
        {
            const double ramp = SteeringRamp(target, hours);

            if(ramp > 0.0 && target.strength > 0.0)
            {
                active.emplace_back(&target, ramp);
            }
        }

        if(active.empty())
        {
            return;
        }

        const DynamicsGrid& grid = m_core->Grid();
        const VerticalGrid& vertical = grid.vertical;
        const int size = m_config.size;
        const int levels = grid.Levels();
        const double angle = m_config.northDegrees * Degrees;
        // Per column, the relaxation fraction of each active entry this step (strength 1 at the peak: a one-hour time scale).
        std::vector<double> fractions(grid.Columns() * active.size(), 0.0);
        // ns-front: and its weight (strength x ramp x place, the share of a profile's ascent that acts).
        std::vector<double> weights(grid.Columns() * active.size(), 0.0);

        for(int j = 0; j < size; ++j)
        {
            for(int i = 0; i < size; ++i)
            {
                const double x = EastOf(i) * std::cos(angle) + NorthOf(j) * std::sin(angle);
                const double z = -EastOf(i) * std::sin(angle) + NorthOf(j) * std::cos(angle);

                for(std::size_t entry = 0; entry < active.size(); ++entry)
                {
                    const SteeringTarget& target = *active[entry].first;
                    const double distance = std::hypot(x - target.x, z - target.z);
                    const double t = std::clamp((distance - 0.5 * target.radius) / (0.5 * target.radius), 0.0, 1.0);
                    const double place = 1.0 - t * t * (3.0 - 2.0 * t);
                    const double rate = target.strength * active[entry].second * place / 3600.0;
                    fractions[m_core->Column2D(j, i) * active.size() + entry] = 1.0 - std::exp(-rate * seconds);
                    weights[m_core->Column2D(j, i) * active.size() + entry] = target.strength * active[entry].second * place;
                }
            }
        }

        // The wind targets' summed fraction and change per level and column (the face pass applies them).
        std::vector<double> windWeights(std::size_t(levels) * grid.Columns(), 0.0);
        std::vector<double> centerEastChange(std::size_t(levels) * grid.Columns(), 0.0);
        std::vector<double> centerNorthChange(std::size_t(levels) * grid.Columns(), 0.0);

        run(grid.Columns(), 64, [&](std::size_t first, std::size_t last)
        {
            std::vector<double> pressure(static_cast<std::size_t>(levels));
            std::vector<double> temperature(static_cast<std::size_t>(levels));
            std::vector<double> height(static_cast<std::size_t>(levels));

            for(std::size_t column = first; column < last; ++column)
            {
                const int j = int(column / std::size_t(size));
                const int i = int(column % std::size_t(size));
                const double surfacePressure = m_state.pi[column] + vertical.topPressure;
                double below = surfacePressure;
                double ground = 0.0;

                for(int k = levels - 1; k >= 0; --k)
                {
                    const std::size_t level = std::size_t(k);
                    const double sigma = 0.5 * (vertical.sigmaHalf[level] + vertical.sigmaHalf[level + 1]);
                    pressure[level] = vertical.topPressure + sigma * m_state.pi[column];
                    temperature[level] = TemperatureFromTheta(m_state.theta[m_core->Center(k, j, i)], pressure[level]);
                    height[level] = ground + DryGasConstant * temperature[level] / Gravity * std::log(below / pressure[level]);
                    const double upperHalf = vertical.topPressure + vertical.sigmaHalf[level] * m_state.pi[column];
                    ground += DryGasConstant * temperature[level] / Gravity * std::log(below / upperHalf);
                    below = upperHalf;
                }

                for(std::size_t entry = 0; entry < active.size(); ++entry)
                {
                    const double fraction = fractions[column * active.size() + entry];

                    if(fraction <= 0.0)
                    {
                        continue;
                    }

                    const WeatherTargets& targets = active[entry].first->targets;
                    const std::size_t bottom = std::size_t(levels - 1);
                    // The lowest level stands for 2 m (the surface layer's few degrees are the physics' own).
                    const double surfaceTemperature = temperature[bottom];

                    double* const temperatures = temperature.data();
                    const double* const pressures = pressure.data();
                    const auto setTemperature = [this, temperatures, pressures, i, j](std::size_t level, double value)
                    {
                        temperatures[level] = value;
                        m_state.theta[m_core->Center(int(level), j, i)] = PotentialTemperature(value, pressures[level]);
                    };

                    const auto relaxHumidity = [this, temperatures, pressures, i, j, fraction](std::size_t level, double target)
                    {
                        const std::size_t index = m_core->Center(int(level), j, i);
                        const double wanted = target * SaturationMixingRatio(temperatures[level], pressures[level]);
                        m_state.vapor[index] += fraction * (wanted - m_state.vapor[index]);
                    };

                    if(targets.lapseRateKPerKm)
                    {
                        // 0-6 km: the profile from the lowest level at the target lapse rate.
                        for(std::size_t level = 0; level < bottom; ++level)
                        {
                            if(height[level] < 6000.0)
                            {
                                const double wanted = surfaceTemperature - double(*targets.lapseRateKPerKm) * 1.0e-3 *
                                    (height[level] - height[bottom]);
                                setTemperature(level, temperature[level] + fraction * (wanted - temperature[level]));
                            }
                        }
                    }

                    if(targets.surfaceTemperatureC)
                    {
                        // The boundary layer (the lowest 1 km) moves by the lowest level's change.
                        const double change = fraction * (double(*targets.surfaceTemperatureC) + Freezing - surfaceTemperature);

                        for(std::size_t level = 0; level <= bottom; ++level)
                        {
                            if(height[level] < 1000.0)
                            {
                                setTemperature(level, temperature[level] + change * (1.0 - height[level] / 1000.0 * 0.5));
                            }
                        }
                    }

                    if(targets.inversionHeightMeters && targets.inversionStrengthK)
                    {
                        // The 500 m above the inversion's base: warmer than the level below the base by the step (less the
                        // standard lapse above it).
                        std::size_t base = bottom;

                        while(base > 0 && height[base - 1] < double(*targets.inversionHeightMeters))
                        {
                            --base;
                        }

                        for(std::size_t level = 0; level < base; ++level)
                        {
                            const double above = height[level] - height[base];

                            if(above > 0.0 && above < 500.0 + (height[base > 0 ? base - 1 : 0] - height[base]))
                            {
                                const double wanted = temperature[base] + double(*targets.inversionStrengthK) - 0.0065 * above;
                                setTemperature(level, temperature[level] + fraction * (wanted - temperature[level]));

                                // The inversion dries the air above it.
                                if(!targets.midRelativeHumidity)
                                {
                                    relaxHumidity(level, 0.3);
                                }
                            }
                        }
                    }

                    for(std::size_t level = 0; level <= bottom; ++level)
                    {
                        if(targets.surfaceRelativeHumidity && height[level] < 1000.0)
                        {
                            relaxHumidity(level, double(*targets.surfaceRelativeHumidity));
                        }

                        if(targets.midRelativeHumidity && pressure[level] <= 70000.0 && pressure[level] >= 50000.0)
                        {
                            relaxHumidity(level, double(*targets.midRelativeHumidity));
                        }

                        if(targets.upperRelativeHumidity && pressure[level] <= 40000.0 && pressure[level] >= 25000.0)
                        {
                            relaxHumidity(level, double(*targets.upperRelativeHumidity));
                        }
                    }

                    if(targets.ascentCentimetersPerSecond)
                    {
                        // ns-front (2026-12-18): large-scale ascent, w = peak sin(pi (ps - p) / (ps - 250 hPa)) up to 250 hPa (largest
                        // near 600 hPa, as in a warm front's overrunning). The ascent lifts the moisture: vertical advection of vapour
                        // and cloud (upwind: each level takes from the level below; the ground's level does not move; the horizontal
                        // convergence that feeds an ascent stands in for the source). Saturated air then condenses in the physics,
                        // releasing its latent heat, and rains. Temperature is not lifted: in a front's overrunning the warm advection
                        // that drives the ascent balances its adiabatic cooling (the local temperature changes little). Lifting it as
                        // well was tried: the imposed cooling makes the dynamics sink the column back (a thermally direct response),
                        // drying the mid troposphere within hours (FrontPassage Ns 42% at +7 h fell to 15% by +12 h).
                        const double peak = 0.01 * double(*targets.ascentCentimetersPerSecond) * weights[column * active.size() + entry];
                        const double depth = surfacePressure - 25000.0;

                        for(std::size_t level = 0; level < bottom && peak > 0.0 && depth > 0.0; ++level)
                        {
                            if(pressure[level] < 25000.0)
                            {
                                continue;
                            }

                            const double w = peak * std::sin(3.14159265358979323846 * (surfacePressure - pressure[level]) / depth);
                            const double share = (std::min)(w * seconds / (height[level] - height[level + 1]), 0.5);
                            const std::size_t here = m_core->Center(int(level), j, i);
                            const std::size_t below = m_core->Center(int(level + 1), j, i);
                            m_state.vapor[here] -= share * (m_state.vapor[here] - m_state.vapor[below]);
                            m_state.cloud[here] -= share * (m_state.cloud[here] - m_state.cloud[below]);
                            temperature[level] = TemperatureFromTheta(m_state.theta[here], pressure[level]);
                        }
                    }

                    if(targets.pressureAnomalyHpa)
                    {
                        const double wanted = m_initial.pi[column] + 100.0 * double(*targets.pressureAnomalyHpa);
                        m_state.pi[column] += fraction * (wanted - m_state.pi[column]);
                    }

                    if(targets.windSpeedMetersPerSecond)
                    {
                        // The boundary layer's wind (lowest 1.5 km): toward the target, given as the direction it blows from
                        // (meteorological, 0 = from geographic north).
                        const double from = double(targets.windFromDegrees.value_or(270.0f)) * Degrees;
                        const double speed = double(*targets.windSpeedMetersPerSecond);
                        const double east = -speed * std::sin(from);
                        const double north = -speed * std::cos(from);

                        for(std::size_t level = 0; level <= bottom; ++level)
                        {
                            if(height[level] < 1500.0)
                            {
                                const std::size_t index = std::size_t(level) * grid.Columns() + column;
                                centerEastChange[index] += fraction * east;
                                centerNorthChange[index] += fraction * north;
                                windWeights[index] += fraction;
                            }
                        }
                    }
                }
            }
        });

        // Wind targets on the faces: u <- u + w (target - u) with the two neighbours' mean weight .
        bool anyWind = false;

        for(const auto& [target, ramp] : active)
        {
            anyWind = anyWind || target->targets.windSpeedMetersPerSecond.has_value();
        }

        if(!anyWind)
        {
            return;
        }

        for(int k = 0; k < levels; ++k)
        {
            const std::size_t offset = std::size_t(k) * grid.Columns();

            for(int j = 0; j < size; ++j)
            {
                for(int i = 1; i < size; ++i)
                {
                    const std::size_t west = offset + m_core->Column2D(j, i - 1);
                    const std::size_t east = offset + m_core->Column2D(j, i);
                    const double weight = (std::min)(0.5 * (windWeights[west] + windWeights[east]), 1.0);

                    if(weight > 0.0)
                    {
                        double& u = m_state.u[m_core->FaceU(k, j, i)];
                        u += 0.5 * (centerEastChange[west] + centerEastChange[east]) - weight * u;
                    }
                }
            }

            for(int j = 1; j < size; ++j)
            {
                for(int i = 0; i < size; ++i)
                {
                    const std::size_t south = offset + m_core->Column2D(j - 1, i);
                    const std::size_t north = offset + m_core->Column2D(j, i);
                    const double weight = (std::min)(0.5 * (windWeights[south] + windWeights[north]), 1.0);

                    if(weight > 0.0)
                    {
                        double& v = m_state.v[m_core->FaceV(k, j, i)];
                        v += 0.5 * (centerNorthChange[south] + centerNorthChange[north]) - weight * v;
                    }
                }
            }
        }
    }

    void AreaWeather::AdjustClimate(double seaChangeK, double airChangeK, double humidityRatio)
    {
        const VerticalGrid& vertical = m_core->Grid().vertical;
        Weather::AdjustClimate(vertical, m_state, seaChangeK, airChangeK, humidityRatio);

        if(!m_boundary.theta.empty())
        {
            Weather::AdjustClimate(vertical, m_boundary, seaChangeK, airChangeK, humidityRatio);
        }

        if(!m_initial.theta.empty())
        {
            Weather::AdjustClimate(vertical, m_initial, seaChangeK, airChangeK, humidityRatio);
        }

        for(Surface& surface : m_baseSurfaces)
        {
            surface.seaTemperature += seaChangeK;
            surface.seaClimateTemperature += seaChangeK;
        }

        m_config.seaSurfaceAnomalyK += seaChangeK;
        m_config.temperatureOffsetK += airChangeK;
        m_config.humidityScale *= humidityRatio;
    }

    namespace
    {
        constexpr char AreaMagic[8] = {'E', 'W', 'A', 'R', 'E', 'A', '0', '2'};

        // The selected values of a field, packed, and back.
        void WriteSelected(std::ostream& stream, const std::vector<double>& field, const std::vector<std::size_t>& indices)
        {
            std::vector<double> values(indices.size());

            for(std::size_t index = 0; index < indices.size(); ++index)
            {
                values[index] = field[indices[index]];
            }

            WritePacked(stream, values.data(), values.size());
        }

        bool ReadSelected(std::istream& stream, std::vector<double>& field, const std::vector<std::size_t>& indices)
        {
            std::vector<double> values(indices.size());

            if(!ReadPacked(stream, values.data(), values.size()))
            {
                return false;
            }

            for(std::size_t index = 0; index < indices.size(); ++index)
            {
                field[indices[index]] = values[index];
            }

            return true;
        }

        template<typename T>
        void PutValue(std::ostream& stream, const T& value)
        {
            stream.write(reinterpret_cast<const char*>(&value), sizeof(T));
        }

        template<typename T>
        bool GetValue(std::istream& stream, T& value)
        {
            return bool(stream.read(reinterpret_cast<char*>(&value), sizeof(T)));
        }

        void PutColumn(std::ostream& stream, const Column& column)
        {
            PutValue(stream, column.surfacePressure);
            PutValue(stream, std::uint32_t(column.theta.size()));

            for(const std::vector<double>* field : {&column.theta, &column.vapor, &column.cloud, &column.rain, &column.snow, &column.u,
                &column.v})
            {
                stream.write(reinterpret_cast<const char*>(field->data()), std::streamsize(field->size() * sizeof(double)));
            }
        }

        bool GetColumn(std::istream& stream, Column& column)
        {
            std::uint32_t levels = 0;

            if(!GetValue(stream, column.surfacePressure) || !GetValue(stream, levels) || levels > 4096)
            {
                return false;
            }

            column.Resize(int(levels));

            for(std::vector<double>* field : {&column.theta, &column.vapor, &column.cloud, &column.rain, &column.snow, &column.u,
                &column.v})
            {
                if(!stream.read(reinterpret_cast<char*>(field->data()), std::streamsize(field->size() * sizeof(double))))
                {
                    return false;
                }
            }

            return true;
        }
    }

    void AreaWeather::SnapToSavePrecision()
    {
        Weather::SnapToSavePrecision(m_state);
        Weather::SnapToSavePrecision(m_boundary);
        Weather::SnapToSavePrecision(m_initial);
        Weather::SnapToSavePrecision(m_outputs);
    }

    void AreaWeather::Save(std::ostream& stream) const
    {
        stream.write(AreaMagic, sizeof(AreaMagic));
        PutValue(stream, std::uint32_t(m_config.size));
        PutValue(stream, std::uint32_t(m_config.levels));
        PutValue(stream, m_time);
        PutValue(stream, m_statistics.steps);
        PutValue(stream, std::uint8_t(m_externalBoundary ? 1 : 0));
        PutValue(stream, m_config.seaSurfaceAnomalyK);
        PutValue(stream, m_config.temperatureOffsetK);
        PutValue(stream, m_config.humidityScale);
        WriteState(stream, m_state);

        // Follow-up item 2: of the boundary state only what the dynamics reads; of the start state the surface pressure (steering) and,
        // without a coarser tier, the temperature and vapour (the reference columns' changes).
        std::vector<std::size_t> columns;
        std::vector<std::size_t> centers;
        std::vector<std::size_t> uFaces;
        std::vector<std::size_t> vFaces;
        BoundarySelection(columns, centers, uFaces, vFaces);
        WriteSelected(stream, m_boundary.pi, columns);
        WriteSelected(stream, m_boundary.u, uFaces);
        WriteSelected(stream, m_boundary.v, vFaces);

        for(const std::vector<double>* field : {&m_boundary.theta, &m_boundary.vapor, &m_boundary.cloud, &m_boundary.rain, &m_boundary.snow})
        {
            WriteSelected(stream, *field, centers);
        }

        WritePacked(stream, m_initial.pi.data(), m_initial.pi.size());

        if(!m_externalBoundary)
        {
            WritePacked(stream, m_initial.theta.data(), m_initial.theta.size());
            WritePacked(stream, m_initial.vapor.data(), m_initial.vapor.size());
        }

        WriteOutputs(stream, m_outputs);
        PutValue(stream, std::uint64_t(m_baseSurfaces.size()));
        stream.write(reinterpret_cast<const char*>(m_baseSurfaces.data()), std::streamsize(m_baseSurfaces.size() * sizeof(Surface)));
        PutValue(stream, std::uint32_t(m_references.size()));

        for(const Reference& reference : m_references)
        {
            PutValue(stream, reference.surface);
            PutValue(stream, reference.startSurface);
            PutColumn(stream, reference.initial);
            PutColumn(stream, reference.column);
            ColumnOutputs single;
            single.diagnostics.push_back(reference.diagnostics);
            WriteOutputs(stream, single);
        }
    }

    void AreaWeather::BoundarySelection(std::vector<std::size_t>& columns, std::vector<std::size_t>& centers,
        std::vector<std::size_t>& uFaces, std::vector<std::size_t>& vFaces) const
    {
        const DynamicsGrid& grid = m_core->Grid();
        const int nx = grid.nx;
        const int ny = grid.ny;
        const int levels = grid.Levels();
        // The nest's band (BoundaryBand + 1 cells) and one more; the Davies relaxation (relaxationWidth) and the edge faces lie inside.
        const int band = (std::max)(BoundaryBand + 2, m_core->Parameters().relaxationWidth + 1);
        const int sponge = m_core->Parameters().spongeLevels;
        columns.clear();
        centers.clear();
        uFaces.clear();
        vFaces.clear();

        for(int j = 0; j < ny; ++j)
        {
            for(int i = 0; i < nx; ++i)
            {
                if((std::min)({i, nx - 1 - i, j, ny - 1 - j}) < band)
                {
                    columns.push_back(m_core->Column2D(j, i));
                }
            }
        }

        for(int k = 0; k < levels; ++k)
        {
            for(const std::size_t column : columns)
            {
                centers.push_back(std::size_t(k) * grid.Columns() + column);
            }

            for(int j = 0; j < ny; ++j)
            {
                for(int i = 0; i <= nx; ++i)
                {
                    if(k < sponge || (std::min)({i, nx - i, j, ny - 1 - j}) < band)
                    {
                        uFaces.push_back(m_core->FaceU(k, j, i));
                    }
                }
            }

            for(int j = 0; j <= ny; ++j)
            {
                for(int i = 0; i < nx; ++i)
                {
                    if(k < sponge || (std::min)({i, nx - 1 - i, j, ny - j}) < band)
                    {
                        vFaces.push_back(m_core->FaceV(k, j, i));
                    }
                }
            }
        }
    }

    bool AreaWeather::Load(std::istream& stream)
    {
        char magic[8] = {};
        std::uint32_t size = 0;
        std::uint32_t levels = 0;
        std::uint8_t external = 0;
        std::uint64_t surfaces = 0;
        std::uint32_t references = 0;

        if(!stream.read(magic, sizeof(magic)) || std::memcmp(magic, AreaMagic, sizeof(magic)) != 0 || !GetValue(stream, size) ||
            !GetValue(stream, levels) || int(size) != m_config.size || int(levels) != m_config.levels || !GetValue(stream, m_time) ||
            !GetValue(stream, m_statistics.steps) || !GetValue(stream, external) || !GetValue(stream, m_config.seaSurfaceAnomalyK) ||
            !GetValue(stream, m_config.temperatureOffsetK) || !GetValue(stream, m_config.humidityScale))
        {
            return false;
        }

        const DynamicsGrid& grid = m_core->Grid();
        m_externalBoundary = external != 0;

        m_state.Allocate(grid);

        if(!ReadState(stream, m_state))
        {
            return false;
        }

        // The boundary and start states: the state's values where the save kept none (never read), the saved ones over them.
        m_boundary = m_state;
        m_initial = m_state;
        std::vector<std::size_t> columns;
        std::vector<std::size_t> centers;
        std::vector<std::size_t> uFaces;
        std::vector<std::size_t> vFaces;
        BoundarySelection(columns, centers, uFaces, vFaces);

        if(!ReadSelected(stream, m_boundary.pi, columns) || !ReadSelected(stream, m_boundary.u, uFaces) ||
            !ReadSelected(stream, m_boundary.v, vFaces))
        {
            return false;
        }

        for(std::vector<double>* field : {&m_boundary.theta, &m_boundary.vapor, &m_boundary.cloud, &m_boundary.rain, &m_boundary.snow})
        {
            if(!ReadSelected(stream, *field, centers))
            {
                return false;
            }
        }

        if(!ReadPacked(stream, m_initial.pi.data(), m_initial.pi.size()))
        {
            return false;
        }

        if(!m_externalBoundary && (!ReadPacked(stream, m_initial.theta.data(), m_initial.theta.size()) ||
            !ReadPacked(stream, m_initial.vapor.data(), m_initial.vapor.size())))
        {
            return false;
        }

        m_outputs.diagnostics.assign(grid.Columns(), ColumnDiagnostics{});

        if(!ReadOutputs(stream, m_outputs) || !GetValue(stream, surfaces) || surfaces != grid.Columns())
        {
            return false;
        }

        m_baseSurfaces.resize(std::size_t(surfaces));

        if(!stream.read(reinterpret_cast<char*>(m_baseSurfaces.data()), std::streamsize(surfaces * sizeof(Surface))) ||
            !GetValue(stream, references) || references > 16)
        {
            return false;
        }

        m_references.resize(references);

        for(Reference& reference : m_references)
        {
            ColumnOutputs single;
            single.diagnostics.resize(1);

            if(!GetValue(stream, reference.surface) || !GetValue(stream, reference.startSurface) || !GetColumn(stream, reference.initial) ||
                !GetColumn(stream, reference.column) || !ReadOutputs(stream, single))
            {
                return false;
            }

            reference.diagnostics = std::move(single.diagnostics[0]);
        }

        return true;
    }

    Sunlight AreaWeather::SunFor(int i, int j) const
    {
        if(m_config.sceneSun && m_sceneSun)
        {
            const std::array<double, 3>& direction = *m_sceneSun;
            const double length = std::sqrt(direction[0] * direction[0] + direction[1] * direction[1] + direction[2] * direction[2]);
            Sunlight sun;
            sun.cosZenith = length > 0.0 ? (std::max)(direction[1] / length, 0.0) : 0.0;
            sun.irradiance = SolarConstant * sun.cosZenith;
            return sun;
        }

        const double hours = m_config.startHour + m_time / 3600.0;
        const double day = double(DayOfYear(m_config.month, m_config.day)) + std::floor(hours / 24.0);
        const double longitudeOffset = (LongitudeOf(i, j) - m_config.longitudeDegrees) / 15.0;
        return SunAt(LatitudeOf(j), std::fmod(day - 1.0, 365.0) + 1.0, std::fmod(hours, 24.0) + longitudeOffset);
    }

    void AreaWeather::Step(const ParallelRunner& run)
    {
        if(!m_externalBoundary)
        {
            AdvanceReferences(m_config.stepSeconds, SunFor(m_config.size / 2, m_config.size / 2));
            ApplyReferenceChanges(false);
        }

        const auto dynamicsStart = std::chrono::steady_clock::now();
        m_core->Advance(m_state, m_config.stepSeconds, &m_boundary, run);
        m_statistics.dynamicsMilliseconds = Milliseconds(dynamicsStart);
        m_statistics.substeps = (std::max)(1, int(std::ceil(m_config.stepSeconds / m_core->MaximumStep() - 1.0e-9)));
        const auto physicsStart = std::chrono::steady_clock::now();
        m_core->Physics(m_state, *m_physics, m_config.stepSeconds, [this](int i, int j)
        {
            return SunFor(i, j);
        }, m_outputs, run);
        m_statistics.physicsMilliseconds = Milliseconds(physicsStart);
        ApplySteering(m_config.stepSeconds, run);
        m_time += m_config.stepSeconds;
        ++m_statistics.steps;
    }

    bool AreaWeather::CellAt(double xMeters, double zMeters, int& i, int& j) const
    {
        const double angle = m_config.northDegrees * Degrees;
        const double east = xMeters * std::cos(angle) - zMeters * std::sin(angle);
        const double north = xMeters * std::sin(angle) + zMeters * std::cos(angle);
        const double half = 0.5 * double(m_config.size);
        const double column = std::floor(east / m_config.cellMeters + half);
        const double row = std::floor(north / m_config.cellMeters + half);

        if(column < 0.0 || row < 0.0 || column >= double(m_config.size) || row >= double(m_config.size))
        {
            return false;
        }

        i = int(column);
        j = int(row);
        return true;
    }

    void AreaWeather::Fill(Grid& grid, std::array<SlotSample, SlotCount>& meanSlots, GroundSample& meanGround) const
    {
        const auto start = std::chrono::steady_clock::now();
        const int size = m_config.size;
        const double cellKm = m_config.cellMeters / 1000.0;
        const double originKm = -0.5 * double(size) * cellKm;
        grid.Allocate(size, size, originKm, originKm, cellKm);
        const double angle = m_config.northDegrees * Degrees;
        const double cosine = std::cos(angle);
        const double sine = std::sin(angle);

        // Geographic (east, north) to world (x, z).
        const auto toWorld = [&](float east, float north, float& x, float& z)
        {
            x = float(double(east) * cosine + double(north) * sine);
            z = float(-double(east) * sine + double(north) * cosine);
        };

        for(int row = 0; row < size; ++row)
        {
            for(int columnIndex = 0; columnIndex < size; ++columnIndex)
            {
                const double x = (originKm + (double(columnIndex) + 0.5) * cellKm) * 1000.0;
                const double z = (originKm + (double(row) + 0.5) * cellKm) * 1000.0;
                int i = 0;
                int j = 0;

                if(!CellAt(x, z, i, j))
                {
                    continue;
                }

                const ColumnDiagnostics& diagnostics = m_outputs.diagnostics[m_core->Column2D(j, i)];

                for(std::size_t slot = 0; slot < PrimarySlotCount; ++slot)
                {
                    SlotSample sample = diagnostics.slots[slot];
                    toWorld(sample.windX, sample.windZ, sample.windX, sample.windZ);
                    grid.SlotAt(slot, columnIndex, row) = sample;
                }

                GroundSample ground = diagnostics.ground;
                toWorld(ground.windX, ground.windZ, ground.windX, ground.windZ);
                grid.ground[grid.ColumnIndex(columnIndex, row)] = ground;
            }
        }

        // The mean column: covers averaged, heights and winds weighted by cover, the commonest genus.
        meanSlots = {};
        meanGround = GroundSample{};
        const double count = double(size) * double(size);

        for(std::size_t slot = 0; slot < PrimarySlotCount; ++slot)
        {
            double cover = 0.0;
            double base = 0.0;
            double depth = 0.0;
            double instability = 0.0;
            double precipitation = 0.0;
            double windX = 0.0;
            double windZ = 0.0;
            double anvil = 0.0;
            double density = 0.0;
            std::array<double, 16> genusWeight{};

            for(int row = 0; row < size; ++row)
            {
                for(int columnIndex = 0; columnIndex < size; ++columnIndex)
                {
                    const SlotSample& sample = grid.SlotAt(slot, columnIndex, row);
                    const double weight = double(sample.cover);
                    cover += weight;
                    base += weight * double(sample.baseKm);
                    depth += weight * double(sample.depthKm);
                    instability += weight * double(sample.instability);
                    precipitation += double(sample.precipitationMmPerHour);
                    windX += weight * double(sample.windX);
                    windZ += weight * double(sample.windZ);
                    anvil += weight * double(sample.anvil);
                    density += weight * double(sample.densityScale);
                    genusWeight[std::size_t(sample.genus)] += weight;
                }
            }

            SlotSample& mean = meanSlots[slot];

            if(cover > 0.0)
            {
                mean.cover = float(cover / count);
                mean.baseKm = float(base / cover);
                mean.depthKm = float(depth / cover);
                mean.instability = float(instability / cover);
                mean.precipitationMmPerHour = float(precipitation / count);
                mean.windX = float(windX / cover);
                mean.windZ = float(windZ / cover);
                mean.anvil = float(anvil / cover);
                mean.densityScale = float(density / cover);
                mean.genus = CloudGenus(std::max_element(genusWeight.begin(), genusWeight.end()) - genusWeight.begin());
            }
        }

        double windX = 0.0;
        double windZ = 0.0;
        double temperature = 0.0;
        double humidity = 0.0;
        double pressure = 0.0;
        double rain = 0.0;
        double snow = 0.0;
        double wetness = 0.0;
        double snowCover = 0.0;
        double fog = 0.0;
        double boundary = 0.0;
        double lightning = 0.0;
        double cape = 0.0;
        double totalCover = 0.0;
        double gust = 0.0;

        for(const GroundSample& ground : grid.ground)
        {
            windX += ground.windX;
            windZ += ground.windZ;
            temperature += ground.temperatureK;
            humidity += ground.relativeHumidity;
            pressure += ground.pressurePa;
            rain += ground.rainMmPerHour;
            snow += ground.snowMmPerHour;
            wetness += ground.wetness;
            snowCover += ground.snowCover;
            fog += ground.fogExtinctionPerMeter;
            boundary += ground.boundaryLayerHeightMeters;
            lightning += ground.lightning;
            cape += ground.capeJoulesPerKilogram;
            totalCover += ground.totalCover;
            gust += ground.gustMetersPerSecond;
        }

        meanGround.windX = float(windX / count);
        meanGround.windZ = float(windZ / count);
        meanGround.temperatureK = float(temperature / count);
        meanGround.relativeHumidity = float(humidity / count);
        meanGround.pressurePa = float(pressure / count);
        meanGround.rainMmPerHour = float(rain / count);
        meanGround.snowMmPerHour = float(snow / count);
        meanGround.wetness = float(wetness / count);
        meanGround.snowCover = float(snowCover / count);
        meanGround.fogExtinctionPerMeter = float(fog / count);
        meanGround.boundaryLayerHeightMeters = float(boundary / count);
        meanGround.lightning = float(lightning / count);
        meanGround.capeJoulesPerKilogram = float(cape / count);
        meanGround.totalCover = float(totalCover / count);
        meanGround.gustMetersPerSecond = float(gust / count);
        m_statistics.fillMilliseconds = Milliseconds(start);
    }
}
