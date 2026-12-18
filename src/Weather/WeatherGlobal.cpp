#include "Weather/WeatherGlobal.h"

#include "Weather/WeatherThermo.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <istream>
#include <ostream>
#include <sstream>
#include <vector>

#include <zstd.h>

namespace Weather
{
    using namespace Thermo;

    namespace
    {
        constexpr double Pi = 3.14159265358979323846;
        constexpr double Degrees = Pi / 180.0;
        constexpr char BakeMagic[8] = {'E', 'W', 'G', 'L', 'O', 'B', 'A', 'L'};
        // Follow-up item 2: version 2 compresses each snapshot (EncodeSnapshot).
        constexpr std::uint32_t BakeVersion = 2;
        constexpr int BakeCompressionLevel = 19;

        double Milliseconds(std::chrono::steady_clock::time_point start)
        {
            return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        }

        double SeedNoise(std::uint64_t seed, int i, int j, int k)
        {
            std::uint64_t h = seed * 0x9E3779B97F4A7C15ull + std::uint64_t(i) * 0xBF58476D1CE4E5B9ull + std::uint64_t(j) * 0x94D049BB133111EBull +
                std::uint64_t(k) * 0xD6E8FEB86659FD93ull + 0x2545F4914F6CDD1Dull;
            h ^= h >> 31;
            h *= 0x7FB5D329728EA185ull;
            h ^= h >> 27;
            h *= 0x81DADEF4BC2DD44Dull;
            h ^= h >> 33;
            return double(h >> 11) / double(1ull << 52) - 1.0;
        }

        // The fractional month (1-12.99, cyclic) of a fractional day of the year.
        double MonthOfDay(double dayOfYear)
        {
            const double month = 1.0 + (dayOfYear - 0.5) / 365.0 * 12.0;
            return month >= 13.0 ? month - 12.0 : month;
        }

        template<typename T>
        void Put(std::ostream& stream, const T& value)
        {
            stream.write(reinterpret_cast<const char*>(&value), sizeof(T));
        }

        template<typename T>
        bool Get(std::istream& stream, T& value)
        {
            return bool(stream.read(reinterpret_cast<char*>(&value), sizeof(T)));
        }

        std::uint16_t Quantize(double value, double offset, double scale)
        {
            return std::uint16_t(std::clamp(std::lround((value - offset) * scale), 0l, 65535l));
        }

        std::int16_t QuantizeSigned(double value, double scale)
        {
            return std::int16_t(std::clamp(std::lround(value * scale), -32767l, 32767l));
        }

        // A snapshot's plain layout, for re-arranging: the day (8 bytes), pi (float per column), per level and column 4 u16 (theta,
        // vapour, east, north), per column 5 u16 (the surface).
        struct SnapshotLayout
        {
            std::size_t columns = 0;
            std::size_t nx = 0;
            std::size_t levels = 0;

            std::size_t PiOffset() const
            {
                return 8;
            }

            std::size_t LevelOffset() const
            {
                return PiOffset() + 4 * columns;
            }

            std::size_t SurfaceOffset() const
            {
                return LevelOffset() + levels * columns * 8;
            }

            std::size_t Bytes() const
            {
                return SurfaceOffset() + columns * 10;
            }
        };

        // The predictor of a cell in a row-major plane: its west neighbour, or (first column) the cell south of it; the first cell
        // none. The differences of a smooth field are small and the compression packs them.
        std::uint32_t Predicted(const std::uint32_t* plane, std::size_t index, std::size_t nx)
        {
            if(index == 0)
            {
                return 0;
            }

            return index % nx != 0 ? plane[index - 1] : plane[index - nx];
        }

        // The snapshot's values as planes (pi; per level theta, vapour, east, north; the 5 surface values), each value minus its
        // predictor (u32 bits for pi, u16 for the rest, wrapping), stored byte plane by byte plane. `decode` runs it backwards.
        void ArrangeSnapshot(const SnapshotLayout& layout, const std::uint8_t* from, std::uint8_t* to, bool decode)
        {
            const std::size_t columns = layout.columns;
            std::size_t written = 8;
            std::memcpy(to, from, 8);
            std::vector<std::uint32_t> plane(columns);
            std::vector<std::uint32_t> result(columns);
            // One plane: values `width` bytes wide at `stride` bytes apart from `offset` in the plain layout.
            const auto arrange = [&](std::size_t offset, std::size_t stride, std::size_t width)
            {
                const std::uint32_t mask = width == 4 ? 0xFFFFFFFFu : 0xFFFFu;
                const std::uint8_t* plain = decode ? to : from;

                if(!decode)
                {
                    for(std::size_t index = 0; index < columns; ++index)
                    {
                        std::uint32_t value = 0;
                        std::memcpy(&value, plain + offset + index * stride, width);
                        plane[index] = value;
                    }

                    for(std::size_t index = 0; index < columns; ++index)
                    {
                        result[index] = (plane[index] - Predicted(plane.data(), index, layout.nx)) & mask;

                        for(std::size_t byte = 0; byte < width; ++byte)
                        {
                            to[written + byte * columns + index] = std::uint8_t(result[index] >> (8 * byte));
                        }
                    }
                }
                else
                {
                    for(std::size_t index = 0; index < columns; ++index)
                    {
                        std::uint32_t difference = 0;

                        for(std::size_t byte = 0; byte < width; ++byte)
                        {
                            difference |= std::uint32_t(from[written + byte * columns + index]) << (8 * byte);
                        }

                        plane[index] = (difference + Predicted(plane.data(), index, layout.nx)) & mask;
                        std::memcpy(to + offset + index * stride, &plane[index], width);
                    }
                }

                written += width * columns;
            };

            arrange(layout.PiOffset(), 4, 4);

            for(std::size_t level = 0; level < layout.levels; ++level)
            {
                for(std::size_t field = 0; field < 4; ++field)
                {
                    arrange(layout.LevelOffset() + level * columns * 8 + field * 2, 8, 2);
                }
            }

            for(std::size_t field = 0; field < 5; ++field)
            {
                arrange(layout.SurfaceOffset() + field * 2, 10, 2);
            }
        }
    }

    GlobalWeather::GlobalWeather(const GlobalConfig& config, std::shared_ptr<const Planet> planet) :
        m_config(config), m_planet(planet ? std::move(planet) : Planet::Procedural())
    {
        const VerticalGrid vertical = VerticalGrid::Stretched(m_config.levels, m_config.topPressure, m_config.stretch);
        DynamicsParameters parameters;
        parameters.spongeTime = m_config.spongeTime;
        parameters.spongeLevels = m_config.spongeLevels;
        parameters.polarSponge = m_config.polarSponge;
        parameters.smoothing = m_config.smoothing;
        parameters.divergenceDamping = m_config.divergenceDamping;
        m_core = std::make_unique<DynamicalCore>(DynamicsGrid::LatitudeLongitude(m_config.nx, m_config.ny, vertical), parameters);
        // ns-front: the Global tier keeps the microphysics its climate bake was made with (ColumnParameters::stratiformEnhancements).
        ColumnParameters physics;
        physics.stratiformEnhancements = false;
        m_physics = std::make_unique<ColumnPhysics>(vertical, physics);
        m_startDay = std::fmod(double(Weather::DayOfYear(m_config.month, m_config.day)) - 1.0 + m_config.dayOffset + 3650.0, 365.0) + 1.0;
    }

    double GlobalWeather::DayOfYear() const
    {
        const double day = m_startDay + m_time / 86400.0;
        return std::fmod(day - 1.0, 365.0) + 1.0;
    }

    void GlobalWeather::BuildSurfaces()
    {
        // Each cell's surface from a 5 x 5 sampling of the planet: land where most of it is land, its mean height (sea counts 0), the
        // rest of its properties from a land (or sea) sample inside it.
        const DynamicsGrid& grid = m_core->Grid();
        const double month = MonthOfDay(DayOfYear());
        const double latitudeStep = 180.0 / double(grid.ny);
        const double longitudeStep = 360.0 / double(grid.nx);
        constexpr int Samples = 5;

        for(int j = 0; j < grid.ny; ++j)
        {
            for(int i = 0; i < grid.nx; ++i)
            {
                const double latitude = grid.latitude[std::size_t(j)] / Degrees;
                const double longitude = grid.longitude[std::size_t(i)] / Degrees;
                int land = 0;
                double heights = 0.0;
                double landLatitude = latitude;
                double landLongitude = longitude;

                for(int b = 0; b < Samples; ++b)
                {
                    for(int a = 0; a < Samples; ++a)
                    {
                        const double sampleLatitude = latitude + ((double(b) + 0.5) / Samples - 0.5) * latitudeStep;
                        const double sampleLongitude = longitude + ((double(a) + 0.5) / Samples - 0.5) * longitudeStep;
                        const double elevation = m_planet->Elevation(sampleLatitude, sampleLongitude);

                        if(elevation > 0.0)
                        {
                            ++land;
                            heights += elevation;
                            landLatitude = sampleLatitude;
                            landLongitude = sampleLongitude;
                        }
                    }
                }

                const bool isLand = land * 2 > Samples * Samples;
                Surface surface = isLand ? m_planet->SurfaceAt(landLatitude, landLongitude, month) : m_planet->SurfaceAt(latitude, longitude,
                    month);

                if(isLand && surface.kind == SurfaceKind::Sea)
                {
                    surface.kind = SurfaceKind::Land;
                }

                if(!isLand && surface.kind != SurfaceKind::Sea && surface.kind != SurfaceKind::Ice)
                {
                    surface = m_planet->SurfaceAt(latitude, longitude, month);
                    surface.kind = SurfaceKind::Sea;
                    surface.albedo = 0.06;
                    surface.roughness = 2.0e-4;
                }

                surface.elevation = isLand ? heights / double(Samples * Samples) : 0.0;
                surface.seaTemperature += m_config.seaSurfaceAnomalyK;
                surface.seaClimateTemperature += m_config.seaSurfaceAnomalyK;
                surface.slabOcean = m_config.slabOcean;
                m_state.surface[m_core->Column2D(j, i)] = surface;
            }
        }

        m_seaDay = std::floor(DayOfYear());
    }

    void GlobalWeather::UpdateSea()
    {
        // The prescribed sea follows the month (once a simulated day); a slab ocean relaxes toward it instead.
        const double day = std::floor(DayOfYear());

        if(day == m_seaDay)
        {
            return;
        }

        m_seaDay = day;
        const DynamicsGrid& grid = m_core->Grid();
        const double month = MonthOfDay(DayOfYear());

        for(int j = 0; j < grid.ny; ++j)
        {
            for(int i = 0; i < grid.nx; ++i)
            {
                Surface& surface = m_state.surface[m_core->Column2D(j, i)];

                if(surface.kind != SurfaceKind::Sea && surface.kind != SurfaceKind::Ice)
                {
                    continue;
                }

                const double latitude = grid.latitude[std::size_t(j)] / Degrees;
                const double longitude = grid.longitude[std::size_t(i)] / Degrees;
                const double climate = m_planet->SeaTemperature(latitude, longitude, month) + m_config.seaSurfaceAnomalyK;
                surface.seaClimateTemperature = climate;

                if(!surface.slabOcean)
                {
                    surface.seaTemperature = climate;
                }

                // Sea ice where the sea is at freezing.
                const bool ice = surface.seaTemperature <= Freezing - 1.7;
                surface.kind = ice ? SurfaceKind::Ice : SurfaceKind::Sea;
                surface.albedo = ice ? 0.6 : 0.06;
                surface.roughness = ice ? 1.0e-3 : 2.0e-4;

                if(ice)
                {
                    surface.skinTemperature = (std::min)(surface.skinTemperature, Freezing);
                }
            }
        }
    }

    void GlobalWeather::Initialize()
    {
        const DynamicsGrid& grid = m_core->Grid();
        m_state.Allocate(grid);
        m_time = 0.0;
        BuildSurfaces();
        const double month = MonthOfDay(DayOfYear());
        Column column;

        for(int j = 0; j < grid.ny; ++j)
        {
            for(int i = 0; i < grid.nx; ++i)
            {
                const double latitude = grid.latitude[std::size_t(j)] / Degrees;
                const double longitude = grid.longitude[std::size_t(i)] / Degrees;
                const std::size_t index2D = m_core->Column2D(j, i);
                Surface& surface = m_state.surface[index2D];
                const double air = m_planet->AirTemperature(latitude, longitude, month) + m_config.temperatureOffsetK;
                ClimatologicalColumn(grid.vertical, air, latitude, m_config.humidityScale, surface.elevation, column);
                m_state.pi[index2D] = column.surfacePressure - grid.vertical.topPressure;

                if(surface.kind != SurfaceKind::Sea)
                {
                    surface.skinTemperature = air - 0.0065 * surface.elevation;
                    surface.deepTemperature = surface.skinTemperature;
                }

                for(int k = 0; k < grid.Levels(); ++k)
                {
                    const std::size_t index = m_core->Center(k, j, i);
                    m_state.theta[index] = column.theta[std::size_t(k)];
                    m_state.vapor[index] = column.vapor[std::size_t(k)];
                }
            }
        }

        Perturb();
        m_outputs.diagnostics.assign(grid.Columns(), ColumnDiagnostics{});
        ResetAccumulators();
    }

    void GlobalWeather::Perturb()
    {
        // AT6: the seed's perturbation of the lower troposphere's temperature.
        const DynamicsGrid& grid = m_core->Grid();

        for(int k = grid.Levels() / 2; k < grid.Levels(); ++k)
        {
            for(int j = 0; j < grid.ny; ++j)
            {
                for(int i = 0; i < grid.nx; ++i)
                {
                    m_state.theta[m_core->Center(k, j, i)] += m_config.perturbationK * SeedNoise(m_config.seed, i, j, k);
                }
            }
        }
    }

    void GlobalWeather::Step(const ParallelRunner& run)
    {
        UpdateSea();
        const auto dynamicsStart = std::chrono::steady_clock::now();
        m_core->Advance(m_state, m_config.stepSeconds, nullptr, run);
        m_statistics.dynamicsMilliseconds = Milliseconds(dynamicsStart);

        // The polar filter's ringing can leave tiny negative water; the physics expects none.
        for(std::vector<double>* field : {&m_state.vapor, &m_state.cloud, &m_state.rain, &m_state.snow})
        {
            for(double& value : *field)
            {
                value = (std::max)(value, 0.0);
            }
        }

        const auto physicsStart = std::chrono::steady_clock::now();
        const DynamicsGrid& grid = m_core->Grid();
        const double day = DayOfYear();
        std::vector<Sunlight> rows(std::size_t(grid.ny));

        for(int j = 0; j < grid.ny; ++j)
        {
            rows[std::size_t(j)] = DailyMeanSun(grid.latitude[std::size_t(j)] / Degrees, day);
        }

        m_core->Physics(m_state, *m_physics, m_config.stepSeconds, [&rows](int, int j)
        {
            return rows[std::size_t(j)];
        }, m_outputs, run);
        m_statistics.physicsMilliseconds = Milliseconds(physicsStart);
        m_time += m_config.stepSeconds;
        ++m_statistics.steps;

        // Climate accumulators.
        for(std::size_t column = 0; column < m_outputs.diagnostics.size(); ++column)
        {
            const ColumnDiagnostics& diagnostics = m_outputs.diagnostics[column];
            m_precipitation[column] += (diagnostics.surfaceRain + diagnostics.surfaceSnow) * m_config.stepSeconds;
            m_cover[column] += diagnostics.ground.totalCover;
        }

        ++m_accumulatedSteps;
    }

    void GlobalWeather::RunDays(double days, const ParallelRunner& run)
    {
        const int steps = int(std::lround(days * 86400.0 / m_config.stepSeconds));

        for(int step = 0; step < steps; ++step)
        {
            Step(run);
        }
    }

    void GlobalWeather::ResetAccumulators()
    {
        m_precipitation.assign(m_core->Grid().Columns(), 0.0);
        m_cover.assign(m_core->Grid().Columns(), 0.0);
        m_accumulatedSteps = 0;
    }

    void GlobalWeather::SampleSounding(double latitudeDegrees, double longitudeDegrees, Sounding& sounding) const
    {
        const DynamicsGrid& grid = m_core->Grid();
        const double row = std::clamp((latitudeDegrees + 90.0) / (180.0 / double(grid.ny)) - 0.5, 0.0, double(grid.ny - 1));
        const double column = (longitudeDegrees + 180.0) / (360.0 / double(grid.nx)) - 0.5;
        const int j0 = (std::min)(int(std::floor(row)), grid.ny - 2);
        const double fy = row - double(j0);
        const int i0 = int(std::floor(column));
        const double fx = column - double(i0);
        const int wrap = grid.nx;
        Sounding corners[4];
        m_core->ColumnSounding(m_state, ((i0 % wrap) + wrap) % wrap, j0, corners[0]);
        m_core->ColumnSounding(m_state, (((i0 + 1) % wrap) + wrap) % wrap, j0, corners[1]);
        m_core->ColumnSounding(m_state, ((i0 % wrap) + wrap) % wrap, j0 + 1, corners[2]);
        m_core->ColumnSounding(m_state, (((i0 + 1) % wrap) + wrap) % wrap, j0 + 1, corners[3]);
        const Sounding* pointers[4] = {&corners[0], &corners[1], &corners[2], &corners[3]};
        const double weights[4] = {(1.0 - fx) * (1.0 - fy), fx * (1.0 - fy), (1.0 - fx) * fy, fx * fy};
        BlendSoundings(pointers, weights, 4, grid.vertical, sounding);
    }

    void GlobalWeather::AdjustClimate(double seaChangeK, double airChangeK, double humidityRatio)
    {
        Weather::AdjustClimate(m_core->Grid().vertical, m_state, seaChangeK, airChangeK, humidityRatio);
        m_config.seaSurfaceAnomalyK += seaChangeK;
        m_config.temperatureOffsetK += airChangeK;
        m_config.humidityScale *= humidityRatio;
    }

    void GlobalWeather::SnapToSavePrecision()
    {
        Weather::SnapToSavePrecision(m_state);
        Weather::SnapToSavePrecision(m_outputs);
    }

    void GlobalWeather::Save(std::ostream& stream) const
    {
        constexpr char Magic[8] = {'E', 'W', 'G', 'S', 'T', 'A', 'T', 'E'};
        stream.write(Magic, sizeof(Magic));
        Put(stream, std::uint32_t(m_config.nx));
        Put(stream, std::uint32_t(m_config.ny));
        Put(stream, std::uint32_t(m_config.levels));
        Put(stream, m_time);
        Put(stream, m_startDay);
        Put(stream, m_seaDay);
        Put(stream, m_statistics.steps);
        Put(stream, m_config.seaSurfaceAnomalyK);
        Put(stream, m_config.temperatureOffsetK);
        Put(stream, m_config.humidityScale);
        WriteState(stream, m_state);
        WriteOutputs(stream, m_outputs);
    }

    bool GlobalWeather::Load(std::istream& stream)
    {
        constexpr char Magic[8] = {'E', 'W', 'G', 'S', 'T', 'A', 'T', 'E'};
        char magic[8] = {};
        std::uint32_t nx = 0;
        std::uint32_t ny = 0;
        std::uint32_t levels = 0;

        if(!stream.read(magic, sizeof(magic)) || std::memcmp(magic, Magic, sizeof(magic)) != 0 || !Get(stream, nx) || !Get(stream, ny) ||
            !Get(stream, levels) || int(nx) != m_config.nx || int(ny) != m_config.ny || int(levels) != m_config.levels ||
            !Get(stream, m_time) || !Get(stream, m_startDay) || !Get(stream, m_seaDay) || !Get(stream, m_statistics.steps) ||
            !Get(stream, m_config.seaSurfaceAnomalyK) || !Get(stream, m_config.temperatureOffsetK) || !Get(stream, m_config.humidityScale))
        {
            return false;
        }

        const DynamicsGrid& grid = m_core->Grid();
        m_state.Allocate(grid);
        m_outputs.diagnostics.assign(grid.Columns(), ColumnDiagnostics{});
        ResetAccumulators();
        return ReadState(stream, m_state) && ReadOutputs(stream, m_outputs);
    }

    // ---- Bake ---------------------------------------------------------------------------------------------------------------------

    bool GlobalWeather::WriteBakeHeader(std::ostream& stream, const GlobalConfig& config, std::uint32_t snapshots)
    {
        stream.write(BakeMagic, sizeof(BakeMagic));
        Put(stream, BakeVersion);
        Put(stream, std::uint32_t(config.nx));
        Put(stream, std::uint32_t(config.ny));
        Put(stream, std::uint32_t(config.levels));
        Put(stream, config.topPressure);
        Put(stream, config.stretch);
        Put(stream, snapshots);
        return bool(stream);
    }

    bool GlobalWeather::UpgradeBake(std::istream& from, std::ostream& to, std::string* error)
    {
        const auto fail = [&](const std::string& text)
        {
            if(error != nullptr)
            {
                *error = text;
            }

            return false;
        };

        char magic[8] = {};
        std::uint32_t version = 0;
        std::uint32_t nx = 0;
        std::uint32_t ny = 0;
        std::uint32_t levels = 0;
        double top = 0.0;
        double stretch = 0.0;
        std::uint32_t snapshots = 0;

        if(!from.read(magic, sizeof(magic)) || std::memcmp(magic, BakeMagic, sizeof(magic)) != 0 || !Get(from, version) || version != 1 ||
            !Get(from, nx) || !Get(from, ny) || !Get(from, levels) || !Get(from, top) || !Get(from, stretch) || !Get(from, snapshots) ||
            nx == 0 || ny == 0 || levels == 0 || nx > 4096 || ny > 4096 || levels > 256 || snapshots == 0 || snapshots > 64)
        {
            return fail("not a version 1 climate bake");
        }

        to.write(BakeMagic, sizeof(BakeMagic));
        Put(to, BakeVersion);
        Put(to, nx);
        Put(to, ny);
        Put(to, levels);
        Put(to, top);
        Put(to, stretch);
        Put(to, snapshots);
        const SnapshotLayout layout{std::size_t(nx) * ny, std::size_t(nx), std::size_t(levels)};
        std::vector<std::uint8_t> plain(layout.Bytes());
        std::vector<std::uint8_t> arranged(layout.Bytes());
        std::vector<std::uint8_t> check(layout.Bytes());
        std::vector<std::uint8_t> restored(layout.Bytes());
        std::vector<char> frame(ZSTD_compressBound(arranged.size()));

        for(std::uint32_t index = 0; index < snapshots; ++index)
        {
            if(!from.read(reinterpret_cast<char*>(plain.data()), std::streamsize(plain.size())))
            {
                return fail("the version 1 bake is truncated");
            }

            ArrangeSnapshot(layout, plain.data(), arranged.data(), false);
            const std::size_t size = ZSTD_compress(frame.data(), frame.size(), arranged.data(), arranged.size(), BakeCompressionLevel);

            if(ZSTD_isError(size))
            {
                return fail("a snapshot could not be compressed");
            }

            const std::size_t decoded = ZSTD_decompress(check.data(), check.size(), frame.data(), size);

            if(ZSTD_isError(decoded) || decoded != check.size())
            {
                return fail("a compressed snapshot does not decompress");
            }

            ArrangeSnapshot(layout, check.data(), restored.data(), true);

            if(std::memcmp(restored.data(), plain.data(), plain.size()) != 0)
            {
                return fail("a snapshot does not decode to its values");
            }

            Put(to, std::uint32_t(size));
            to.write(frame.data(), std::streamsize(size));
        }

        return bool(to);
    }

    void GlobalWeather::WriteSnapshot(std::ostream& stream) const
    {
        // Version 2: the plain snapshot re-arranged (ArrangeSnapshot) and compressed: its compressed size (u32), then the zstd frame.
        const DynamicsGrid& grid = m_core->Grid();
        const SnapshotLayout layout{grid.Columns(), std::size_t(grid.nx), std::size_t(grid.Levels())};
        std::ostringstream plain(std::ios::binary);
        WritePlainSnapshot(plain);
        const std::string bytes = plain.str();
        std::vector<std::uint8_t> arranged(layout.Bytes());
        ArrangeSnapshot(layout, reinterpret_cast<const std::uint8_t*>(bytes.data()), arranged.data(), false);
        std::vector<char> frame(ZSTD_compressBound(arranged.size()));
        const std::size_t size = ZSTD_compress(frame.data(), frame.size(), arranged.data(), arranged.size(), BakeCompressionLevel);
        Put(stream, std::uint32_t(ZSTD_isError(size) ? 0 : size));
        stream.write(frame.data(), std::streamsize(ZSTD_isError(size) ? 0 : size));
    }

    bool GlobalWeather::ReadSnapshot(std::istream& stream, double& dayOfYear)
    {
        const DynamicsGrid& grid = m_core->Grid();
        const SnapshotLayout layout{grid.Columns(), std::size_t(grid.nx), std::size_t(grid.Levels())};
        std::uint32_t size = 0;

        if(!Get(stream, size) || size == 0 || size > ZSTD_compressBound(layout.Bytes()))
        {
            return false;
        }

        std::vector<char> frame(size);
        std::vector<std::uint8_t> arranged(layout.Bytes());

        if(!stream.read(frame.data(), std::streamsize(size)))
        {
            return false;
        }

        const std::size_t decoded = ZSTD_decompress(arranged.data(), arranged.size(), frame.data(), frame.size());

        if(ZSTD_isError(decoded) || decoded != arranged.size())
        {
            return false;
        }

        std::string bytes(layout.Bytes(), '\0');
        ArrangeSnapshot(layout, arranged.data(), reinterpret_cast<std::uint8_t*>(bytes.data()), true);
        std::istringstream plain(std::move(bytes), std::ios::binary);
        return ReadPlainSnapshot(plain, dayOfYear);
    }

    void GlobalWeather::WritePlainSnapshot(std::ostream& stream) const
    {
        // Per snapshot: the day of the year; pi (float); per level theta (u16, 0.01 K from 150 K), vapour (u16 of sqrt(q) x 3e5),
        // u and v (int16, 0.01 m/s, centres: faces are rebuilt by averaging); per column the surface's changing values (u16).
        const DynamicsGrid& grid = m_core->Grid();
        Put(stream, DayOfYear());

        for(const double value : m_state.pi)
        {
            Put(stream, float(value));
        }

        for(int k = 0; k < grid.Levels(); ++k)
        {
            for(int j = 0; j < grid.ny; ++j)
            {
                for(int i = 0; i < grid.nx; ++i)
                {
                    const std::size_t index = m_core->Center(k, j, i);
                    Put(stream, Quantize(m_state.theta[index], 150.0, 100.0));
                    Put(stream, Quantize(std::sqrt((std::max)(m_state.vapor[index], 0.0)), 0.0, 3.0e5));
                    const double east = 0.5 * (m_state.u[m_core->FaceU(k, j, i)] + m_state.u[m_core->FaceU(k, j, i + 1)]);
                    const double north = 0.5 * (m_state.v[m_core->FaceV(k, j, i)] + m_state.v[m_core->FaceV(k, j + 1, i)]);
                    Put(stream, QuantizeSigned(east, 100.0));
                    Put(stream, QuantizeSigned(north, 100.0));
                }
            }
        }

        for(const Surface& surface : m_state.surface)
        {
            Put(stream, Quantize(surface.skinTemperature, 150.0, 100.0));
            Put(stream, Quantize(surface.deepTemperature, 150.0, 100.0));
            Put(stream, Quantize(surface.seaTemperature, 150.0, 100.0));
            Put(stream, Quantize(surface.soilMoisture, 0.0, 100.0));
            Put(stream, Quantize(surface.snowWater, 0.0, 100.0));
        }
    }

    bool GlobalWeather::ReadPlainSnapshot(std::istream& stream, double& dayOfYear)
    {
        const DynamicsGrid& grid = m_core->Grid();

        if(!Get(stream, dayOfYear))
        {
            return false;
        }

        for(double& value : m_state.pi)
        {
            float stored = 0.0f;

            if(!Get(stream, stored))
            {
                return false;
            }

            value = double(stored);
        }

        std::vector<double> east(m_state.theta.size(), 0.0);
        std::vector<double> north(m_state.theta.size(), 0.0);

        for(int k = 0; k < grid.Levels(); ++k)
        {
            for(int j = 0; j < grid.ny; ++j)
            {
                for(int i = 0; i < grid.nx; ++i)
                {
                    std::uint16_t theta = 0;
                    std::uint16_t vapor = 0;
                    std::int16_t u = 0;
                    std::int16_t v = 0;

                    if(!Get(stream, theta) || !Get(stream, vapor) || !Get(stream, u) || !Get(stream, v))
                    {
                        return false;
                    }

                    const std::size_t index = m_core->Center(k, j, i);
                    m_state.theta[index] = 150.0 + double(theta) / 100.0;
                    const double root = double(vapor) / 3.0e5;
                    m_state.vapor[index] = root * root;
                    east[index] = double(u) / 100.0;
                    north[index] = double(v) / 100.0;
                }
            }
        }

        for(int k = 0; k < grid.Levels(); ++k)
        {
            for(int j = 0; j < grid.ny; ++j)
            {
                for(int i = 0; i <= grid.nx; ++i)
                {
                    m_state.u[m_core->FaceU(k, j, i)] = 0.5 * (east[m_core->Center(k, j, (i + grid.nx - 1) % grid.nx)] +
                        east[m_core->Center(k, j, i % grid.nx)]);
                }
            }

            for(int j = 0; j <= grid.ny; ++j)
            {
                for(int i = 0; i < grid.nx; ++i)
                {
                    m_state.v[m_core->FaceV(k, j, i)] = j == 0 || j == grid.ny ? 0.0 :
                        0.5 * (north[m_core->Center(k, j - 1, i)] + north[m_core->Center(k, j, i)]);
                }
            }
        }

        for(Surface& surface : m_state.surface)
        {
            std::uint16_t values[5] = {};

            for(std::uint16_t& value : values)
            {
                if(!Get(stream, value))
                {
                    return false;
                }
            }

            surface.skinTemperature = 150.0 + double(values[0]) / 100.0;
            surface.deepTemperature = 150.0 + double(values[1]) / 100.0;
            surface.seaTemperature = 150.0 + double(values[2]) / 100.0;
            surface.soilMoisture = double(values[3]) / 100.0;
            surface.snowWater = double(values[4]) / 100.0;
        }

        return true;
    }

    bool GlobalWeather::InitializeFromBake(const std::filesystem::path& bakeFile, double* snapshotDay, std::string* error)
    {
        const auto fail = [&](const std::string& text)
        {
            if(error != nullptr)
            {
                *error = text;
            }

            return false;
        };

        std::ifstream stream(bakeFile, std::ios::binary);

        if(!stream)
        {
            return fail("no climate bake at " + bakeFile.string());
        }

        return InitializeFromBake(stream, snapshotDay, error);
    }

    bool GlobalWeather::InitializeFromBake(std::istream& stream, double* snapshotDay, std::string* error)
    {
        const auto fail = [&](const std::string& text)
        {
            if(error != nullptr)
            {
                *error = text;
            }

            return false;
        };

        char magic[8] = {};
        std::uint32_t version = 0;
        std::uint32_t nx = 0;
        std::uint32_t ny = 0;
        std::uint32_t levels = 0;
        double top = 0.0;
        double stretch = 0.0;
        std::uint32_t snapshots = 0;

        if(!stream.read(magic, sizeof(magic)) || std::memcmp(magic, BakeMagic, sizeof(magic)) != 0 || !Get(stream, version) ||
            version != BakeVersion || !Get(stream, nx) || !Get(stream, ny) || !Get(stream, levels) || !Get(stream, top) ||
            !Get(stream, stretch) || !Get(stream, snapshots))
        {
            return fail("the climate bake is not a version 2 bake");
        }

        if(int(nx) != m_config.nx || int(ny) != m_config.ny || int(levels) != m_config.levels || top != m_config.topPressure ||
            stretch != m_config.stretch || snapshots == 0 || snapshots > 64)
        {
            return fail("the climate bake is for another grid");
        }

        const DynamicsGrid& grid = m_core->Grid();
        m_state.Allocate(grid);
        m_time = 0.0;
        BuildSurfaces();
        // Keep the static surface (kind, height, albedo...) and take the bake's changing values from the snapshot nearest the date
        // (cyclic): within half a month the climate state is that of the date, and the seed's perturbation makes the weather its own.
        const std::vector<Surface> statics = m_state.surface;
        const double date = m_startDay;
        AtmosphereState best;
        double bestDay = -1.0;
        double bestDistance = 1.0e9;

        for(std::uint32_t index = 0; index < snapshots; ++index)
        {
            double day = 0.0;
            m_state.surface = statics;

            if(!ReadSnapshot(stream, day))
            {
                return fail("the climate bake is truncated");
            }

            const double offset = std::abs(day - date);
            const double distance = (std::min)(offset, 365.0 - offset);

            if(distance < bestDistance)
            {
                bestDistance = distance;
                bestDay = day;
                best = m_state;
            }
        }

        m_state = std::move(best);
        m_seaDay = -1.0;
        Perturb();
        m_outputs.diagnostics.assign(grid.Columns(), ColumnDiagnostics{});
        ResetAccumulators();

        if(snapshotDay != nullptr)
        {
            *snapshotDay = bestDay;
        }

        return true;
    }
}
