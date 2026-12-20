#include "Weather/WeatherSimulated.h"

#include "Core/JobPool.h"
#include "Core/Log.h"
#include "Platform/Windows/AtomicFileWrite.h"
#include "Scene/WeatherSettings.h"
#include "Scene/WeatherSettingsJson.h"
#include "Weather/WeatherGlobal.h"
#include "Weather/WeatherLocal.h"
#include "Weather/WeatherPlanet.h"
#include "Weather/WeatherProfiles.h"

#include <zstd.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <istream>
#include <limits>
#include <ostream>
#include <sstream>
#include <stdexcept>

namespace Weather
{
    namespace
    {
        double Milliseconds(std::chrono::steady_clock::time_point start)
        {
            return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        }

        ParallelRunner PoolRunner()
        {
            return [](std::size_t count, std::size_t grain, const std::function<void(std::size_t, std::size_t)>& body)
            {
                JobPool::Pool::Shared().ParallelFor(count, grain, body);
            };
        }

        CloudLayerSettings Layer(CloudLayerKind kind, CloudType type, const char* preset, float altitudeKm, float thicknessKm,
            float density, float scaleKm, float detailKm, float erosion, float factor, float albedo, float forward, float backward,
            float blend, float multiple, float ambient)
        {
            CloudLayerSettings layer;
            layer.kind = kind;
            layer.type = type;
            layer.preset = preset;
            layer.altitudeKm = altitudeKm;
            layer.thicknessKm = thicknessKm;
            layer.coverage = 0.0f;
            layer.density = density;
            layer.shapeScaleKm = scaleKm;
            layer.detailScaleKm = detailKm;
            layer.erosion = erosion;
            layer.shapeFactor = factor;
            layer.albedo = {albedo, albedo, albedo};
            layer.phaseForward = forward;
            layer.phaseBackward = backward;
            layer.phaseBlend = blend;
            layer.multipleScattering = multiple;
            layer.ambientStrength = ambient;
            layer.windSpeedMetersPerSecond = 0.0f;
            return layer;
        }
    }

    std::array<CloudLayerSettings, PrimarySlotCount> SimulatedAppearance()
    {
        // The built-in presets' looks (assets/Sky/CloudPresets.json Cloudy, Overcast, Altocumulus, Cirrus), held in code so a packaged
        // game needs no preset file. Geometry, cover and wind come from the field.
        // Clouds pass 2 (Josh 18:23Z, field cumulus smooth blobs): the cumulus detail at 0.5 km (the preset's 1 km): the field's
        // cumulus are mostly humilis 0.3-1 km deep, and billows a kilometre across left them as smooth lenses.
        return {
            Layer(CloudLayerKind::Volumetric, CloudType::Cumulus, "Cloudy", 1.5f, 2.5f, 120.0f, 12.0f, 0.5f, 0.5f, 0.6f, 0.95f, 0.75f,
                -0.25f, 0.6f, 0.6f, 1.0f),
            Layer(CloudLayerKind::Volumetric, CloudType::Stratocumulus, "Overcast", 1.0f, 2.0f, 25.0f, 20.0f, 1.5f, 0.4f, 0.2f, 0.94f,
                0.7f, -0.2f, 0.55f, 0.7f, 1.2f),
            Layer(CloudLayerKind::Layer, CloudType::Altocumulus, "Altocumulus", 4.0f, 0.0f, 2.5f, 6.0f, 0.6f, 0.5f, 0.0f, 0.95f, 0.75f,
                -0.25f, 0.6f, 0.5f, 1.0f),
            Layer(CloudLayerKind::Layer, CloudType::Cirrus, "Cirrus", 9.0f, 0.0f, 0.6f, 25.0f, 2.5f, 0.6f, 0.0f, 0.98f, 0.85f, -0.2f,
                0.7f, 0.3f, 1.0f),
        };
    }

    SimulatedSource::SimulatedSource(const WeatherSettings& settings, std::shared_ptr<const Planet> planet,
        std::shared_ptr<const SceneSun> sun, const SimulatedOptions& options, std::filesystem::path assetsDirectory) :
        m_settings(std::make_unique<WeatherSettings>(settings)), m_planet(std::move(planet)), m_assetsDirectory(std::move(assetsDirectory)),
        m_sun(std::move(sun)), m_options(options), m_appearance(SimulatedAppearance())
    {
        m_planetInjected = m_planet != nullptr;
        m_lastCloudSeconds.fill(-std::numeric_limits<double>::infinity());

        if(!m_assetsDirectory.empty())
        {
            m_files = DirectoryFiles(m_assetsDirectory);
        }
    }

    SimulatedSource::~SimulatedSource() = default;

    double SimulatedSource::SettleTime() const
    {
        return std::numeric_limits<double>::infinity();
    }

    void SimulatedSource::Start()
    {
        const WeatherSettings& settings = *m_settings;
        AreaConfig config = AreaConfig::Local();
        config.latitudeDegrees = settings.latitudeDegrees;
        config.longitudeDegrees = settings.longitudeDegrees;
        config.northDegrees = settings.northDegrees;
        config.month = settings.month;
        config.day = settings.day;
        config.startHour = settings.startHour;
        config.seed = settings.seed;
        config.seaSurfaceAnomalyK = settings.climate.seaSurfaceAnomalyK;
        config.temperatureOffsetK = settings.climate.temperatureOffsetK;
        config.humidityScale = settings.climate.humidityScale;
        config.slabOcean = settings.ocean == WeatherOcean::Slab;
        config.sceneSun = true;
        const auto start = std::chrono::steady_clock::now();

        if(!m_planet)
        {
            m_planet = m_files ? Planet::Load(m_files) : Planet::Procedural();
        }

        m_local = std::make_unique<AreaWeather>(config, m_planet);
        m_local->Initialize();
        m_local->SetNudges(settings.volumes);

        if(m_options.nested)
        {
            StartNested();
        }
        else if(!m_loading)
        {
            m_local->SpinUp(m_options.spinUpSeconds);
        }

        ApplySteering(settings);
        m_climate = std::make_unique<WeatherClimate>(settings.climate);
        m_needsFirstStep = !m_loading;
        m_spinUpMilliseconds = Milliseconds(start);
    }

    void SimulatedSource::StartNested()
    {
        // Global (bake or rest) -> Regional (from the Global state, spun up) -> Local (from the Regional state).
        const WeatherSettings& settings = *m_settings;
        const ParallelRunner run = PoolRunner();
        const double spin = (std::max)(m_options.regionalSpinUpSeconds, 0.0);
        GlobalConfig globalConfig;
        globalConfig.month = settings.month;
        globalConfig.day = settings.day;
        // Its run-up (bake: the forward days; rest: the spin-up) and the Regional spin-up end on the scene's date.
        const std::string bakeName = m_planet->IsProcedural() ? "Procedural.global" : "Earth.global";
        const std::optional<std::string> bakeBytes = m_files && !m_loading ? m_files("Weather/Planet/" + bakeName) : std::nullopt;
        const bool baked = bakeBytes.has_value();
        globalConfig.dayOffset = -(baked ? m_options.globalForwardDays : m_options.globalSpinUpDays) - spin / 86400.0;
        globalConfig.seed = settings.seed;
        globalConfig.seaSurfaceAnomalyK = settings.climate.seaSurfaceAnomalyK;
        globalConfig.temperatureOffsetK = settings.climate.temperatureOffsetK;
        globalConfig.humidityScale = settings.climate.humidityScale;
        globalConfig.slabOcean = settings.ocean == WeatherOcean::Slab;
        m_global = std::make_unique<GlobalWeather>(globalConfig, m_planet);
        std::istringstream bake(bakeBytes.value_or(std::string()), std::ios::binary);
        std::string error;
        double snapshotDay = 0.0;

        if(m_loading)
        {
            m_global->Initialize();
        }
        else if(baked && m_global->InitializeFromBake(bake, &snapshotDay, &error))
        {
            m_global->RunDays(m_options.globalForwardDays, run);
            m_globalStart = "bake " + bakeName + " (snapshot day " + std::to_string(int(snapshotDay)) + ") + " +
                std::to_string(m_options.globalForwardDays).substr(0, 4) + " days";
        }
        else
        {
            m_global->Initialize();
            m_global->RunDays(m_options.globalSpinUpDays, run);
            m_globalStart = "rest + " + std::to_string(int(m_options.globalSpinUpDays)) + " days (" + (error.empty() ? "no bake" : error) +
                ")";
        }

        // The Global tier's daily-mean sun does not care about the hour: its clock (after any spin-up from rest) is offset so that it
        // counts from the Regional spin-up's start.
        m_globalOffset = m_global->TimeSeconds();

        AreaConfig regionalConfig = AreaConfig::Regional();
        regionalConfig.latitudeDegrees = settings.latitudeDegrees;
        regionalConfig.longitudeDegrees = settings.longitudeDegrees;
        regionalConfig.northDegrees = settings.northDegrees;
        regionalConfig.month = settings.month;
        regionalConfig.day = settings.day;
        regionalConfig.startHour = settings.startHour - spin / 3600.0;
        regionalConfig.seed = settings.seed + 1;
        regionalConfig.seaSurfaceAnomalyK = settings.climate.seaSurfaceAnomalyK;
        regionalConfig.temperatureOffsetK = settings.climate.temperatureOffsetK;
        regionalConfig.humidityScale = settings.climate.humidityScale;
        regionalConfig.slabOcean = settings.ocean == WeatherOcean::Slab;
        regionalConfig.sceneSun = false;
        m_regional = std::make_unique<AreaWeather>(regionalConfig, m_planet);
        m_regional->Initialize();
        GlobalWeather* global = m_global.get();
        m_regional->Nest([global](double latitude, double longitude, double, double, Sounding& sounding)
        {
            global->SampleSounding(latitude, longitude, sounding);
        }, true);
        m_regionalOffset = spin;

        if(!m_loading)
        {
            AdvanceRegional(spin, run);
        }

        AreaWeather* regional = m_regional.get();
        m_local->Nest([regional](double, double, double east, double north, Sounding& sounding)
        {
            regional->SampleSounding(east, north, sounding);
        }, true);
        m_nestedRegionalStep = m_regional->Statistics().steps;
    }

    std::optional<State> SimulatedSource::ProvisionalState(double timeSeconds)
    {
        // The climate bake's snapshot for the date (no forward days, no seed), nested into a Regional tier at the scene's hour that takes
        // one step so its physics fills the field. Nothing of it is kept: the full start follows for the next state, which the weather
        // blends to over the state interval.
        const WeatherSettings& settings = *m_settings;
        const auto start = std::chrono::steady_clock::now();

        if(!m_planet)
        {
            m_planet = m_files ? Planet::Load(m_files) : Planet::Procedural();
        }

        const std::string bakeName = m_planet->IsProcedural() ? "Procedural.global" : "Earth.global";
        const std::optional<std::string> bakeBytes = m_files ? m_files("Weather/Planet/" + bakeName) : std::nullopt;

        if(!bakeBytes)
        {
            return std::nullopt;
        }

        GlobalConfig globalConfig;
        globalConfig.month = settings.month;
        globalConfig.day = settings.day;
        globalConfig.seed = settings.seed;
        globalConfig.seaSurfaceAnomalyK = settings.climate.seaSurfaceAnomalyK;
        globalConfig.temperatureOffsetK = settings.climate.temperatureOffsetK;
        globalConfig.humidityScale = settings.climate.humidityScale;
        globalConfig.slabOcean = settings.ocean == WeatherOcean::Slab;
        GlobalWeather global(globalConfig, m_planet);
        std::istringstream bake(*bakeBytes, std::ios::binary);
        double snapshotDay = 0.0;

        if(!global.InitializeFromBake(bake, &snapshotDay))
        {
            return std::nullopt;
        }

        AreaConfig regionalConfig = AreaConfig::Regional();
        regionalConfig.latitudeDegrees = settings.latitudeDegrees;
        regionalConfig.longitudeDegrees = settings.longitudeDegrees;
        regionalConfig.northDegrees = settings.northDegrees;
        regionalConfig.month = settings.month;
        regionalConfig.day = settings.day;
        regionalConfig.startHour = settings.startHour;
        regionalConfig.seed = settings.seed + 1;
        regionalConfig.seaSurfaceAnomalyK = settings.climate.seaSurfaceAnomalyK;
        regionalConfig.temperatureOffsetK = settings.climate.temperatureOffsetK;
        regionalConfig.humidityScale = settings.climate.humidityScale;
        regionalConfig.slabOcean = settings.ocean == WeatherOcean::Slab;
        regionalConfig.sceneSun = false;
        AreaWeather regional(regionalConfig, m_planet);
        regional.Initialize();
        regional.Nest([&global](double latitude, double longitude, double, double, Sounding& sounding)
        {
            global.SampleSounding(latitude, longitude, sounding);
        }, true);
        regional.Step(PoolRunner());

        State state;
        state.timeSeconds = timeSeconds;
        state.uniform = false;
        regional.Fill(state.regional, state.meanSlots, state.meanGround);

        for(std::size_t slot = 0; slot < PrimarySlotCount; ++slot)
        {
            const std::size_t columns = std::size_t(state.regional.width) * std::size_t(state.regional.height);
            const auto first = state.regional.slots.begin() + std::ptrdiff_t(slot * columns);
            state.slotActive[slot] = std::any_of(first, first + std::ptrdiff_t(columns), [](const SlotSample& sample)
            {
                return sample.cover > 0.0f;
            });
            state.appearance[slot] = m_appearance[slot];
        }

        m_provisionalStart = "bake " + bakeName + " (snapshot day " + std::to_string(int(snapshotDay)) + ", provisional; in " +
            std::to_string(int(Milliseconds(start))) + " ms)";
        return state;
    }

    void SimulatedSource::AdvanceRegional(double regionalSeconds, const ParallelRunner& run)
    {
        GlobalWeather* global = m_global.get();
        const AreaWeather::SoundingSampler sampler = [global](double latitude, double longitude, double, double, Sounding& sounding)
        {
            global->SampleSounding(latitude, longitude, sounding);
        };

        while(m_regional->TimeSeconds() + 1.0e-6 < regionalSeconds)
        {
            // The Global tier leads: its state covers the Regional step's end.
            const double target = m_regional->TimeSeconds() + m_regional->Config().stepSeconds;
            bool globalStepped = false;

            while(m_global->TimeSeconds() - m_globalOffset + 1.0e-6 < target)
            {
                const auto start = std::chrono::steady_clock::now();
                m_global->Step(run);
                m_globalMilliseconds += Milliseconds(start);
                ++m_globalSteps;
                globalStepped = true;
            }

            if(globalStepped)
            {
                const auto start = std::chrono::steady_clock::now();
                m_regional->Nest(sampler, false);
                m_nestMilliseconds += Milliseconds(start);
            }

            const auto start = std::chrono::steady_clock::now();
            m_regional->Step(run);
            m_regionalMilliseconds += Milliseconds(start);
            ++m_regionalSteps;
        }
    }

    State SimulatedSource::Produce(double timeSeconds)
    {
        if(!m_local && m_saved)
        {
            std::istringstream stream(*m_saved, std::ios::binary);
            m_saved.reset();

            if(!Load(stream))
            {
                throw std::runtime_error("the saved weather does not fit this scene's weather settings");
            }
        }

        // Open speed: a cached start replaces the provisional state and the start's simulation.
        if(!m_local && !m_startCacheChecked)
        {
            m_startCacheChecked = true;

            if(LoadStartCache())
            {
                m_provisionalPending = false;
            }
        }

        if(!m_local)
        {
            if(m_provisionalPending && m_options.provisionalStart && m_options.nested)
            {
                m_provisionalPending = false;

                if(std::optional<State> provisional = ProvisionalState(timeSeconds))
                {
                    return std::move(*provisional);
                }
            }

            Start();
            StoreStartCache();
        }

        {
            std::lock_guard lock(m_volumesMutex);

            if(m_pendingVolumes)
            {
                m_local->SetNudges(*m_pendingVolumes);
                m_pendingVolumes.reset();
            }

            if(m_pendingSteering)
            {
                ApplySteering(*m_pendingSteering);
                m_pendingSteering.reset();
            }

            if(m_pendingClimate)
            {
                // The change against the climate in use, applied to every tier at once.
                const WeatherClimate& next = *m_pendingClimate;
                const double seaChange = double(next.seaSurfaceAnomalyK) - double(m_climate->seaSurfaceAnomalyK);
                const double airChange = double(next.temperatureOffsetK) - double(m_climate->temperatureOffsetK);
                const double humidityRatio = double(next.humidityScale) / (std::max)(double(m_climate->humidityScale), 1.0e-3);

                if(m_global)
                {
                    m_global->AdjustClimate(seaChange, airChange, humidityRatio);
                }

                if(m_regional)
                {
                    m_regional->AdjustClimate(seaChange, airChange, humidityRatio);
                }

                m_local->AdjustClimate(seaChange, airChange, humidityRatio);
                *m_climate = next;
                m_pendingClimate.reset();
            }
        }

        const ParallelRunner run = PoolRunner();
        m_dynamicsMilliseconds = 0.0;
        m_physicsMilliseconds = 0.0;
        m_globalMilliseconds = 0.0;
        m_regionalMilliseconds = 0.0;
        m_nestMilliseconds = 0.0;
        m_globalSteps = 0;
        m_regionalSteps = 0;
        m_steps = 0;

        // The first state: the Local tier has not run its physics yet (spin-up moves only its reference columns), so it starts one step
        // earlier and that step fills the field's diagnostics (a loaded save restored them instead).
        if(m_needsFirstStep)
        {
            m_needsFirstStep = false;
            m_local->SetTime(m_local->TimeSeconds() - m_local->Config().stepSeconds);
        }

        // Time-lapse coarsening: far behind, only the Regional tier runs forward; the Local tier restarts from it one step before the
        // state's time (its physics then fills the field).
        if(m_regional && timeSeconds - m_local->TimeSeconds() > m_options.coarsenSeconds)
        {
            const double restart = timeSeconds - m_local->Config().stepSeconds;
            AdvanceRegional(restart + m_regionalOffset, run);
            const AreaWeather* regional = m_regional.get();
            const auto start = std::chrono::steady_clock::now();
            m_local->Nest([regional](double, double, double east, double north, Sounding& sounding)
            {
                regional->SampleSounding(east, north, sounding);
            }, true);
            m_nestMilliseconds += Milliseconds(start);
            m_local->SetTime(restart);
            m_nestedRegionalStep = m_regional->Statistics().steps;
            ++m_coarsenings;
        }

        while(m_local->TimeSeconds() + 1.0e-6 < timeSeconds)
        {
            if(m_regional)
            {
                // The Regional tier leads the Local one; its new state is the Local edges'.
                AdvanceRegional(m_local->TimeSeconds() + m_local->Config().stepSeconds + m_regionalOffset, run);

                if(m_regional->Statistics().steps != m_nestedRegionalStep)
                {
                    m_nestedRegionalStep = m_regional->Statistics().steps;
                    const AreaWeather* regional = m_regional.get();
                    const auto start = std::chrono::steady_clock::now();
                    m_local->Nest([regional](double, double, double east, double north, Sounding& sounding)
                    {
                        regional->SampleSounding(east, north, sounding);
                    }, false);
                    m_nestMilliseconds += Milliseconds(start);
                }
            }

            m_local->SetSceneSun(m_sun ? m_sun->Get() : std::nullopt);
            m_local->Step(run);
            m_dynamicsMilliseconds += m_local->Statistics().dynamicsMilliseconds;
            m_physicsMilliseconds += m_local->Statistics().physicsMilliseconds;
            ++m_steps;
        }

        State state;
        state.timeSeconds = timeSeconds;
        state.uniform = false;
        m_local->Fill(state.local, state.meanSlots, state.meanGround);
        m_fillMilliseconds = m_local->Statistics().fillMilliseconds;

        // A4: beyond the Local grid the field reads the Regional tier (2560 km), beyond that the mean column.
        if(m_regional)
        {
            std::array<SlotSample, SlotCount> regionalMeans{};
            GroundSample regionalGround;
            m_regional->Fill(state.regional, regionalMeans, regionalGround);
        }

        for(std::size_t slot = 0; slot < PrimarySlotCount; ++slot)
        {
            const std::size_t columns = std::size_t(state.local.width) * std::size_t(state.local.height);
            const auto first = state.local.slots.begin() + std::ptrdiff_t(slot * columns);
            const bool cloudy = std::any_of(first, first + std::ptrdiff_t(columns), [](const SlotSample& sample)
            {
                return sample.cover > 0.0f;
            });

            if(cloudy)
            {
                m_lastCloudSeconds[slot] = timeSeconds;
            }

            state.slotActive[slot] = timeSeconds - m_lastCloudSeconds[slot] <= m_options.slotHoldSeconds;
            state.appearance[slot] = m_appearance[slot];
        }

        AttachViews(state);
        return state;
    }

    void SimulatedSource::RequestProfile(std::optional<std::array<double, 2>> placeKm)
    {
        std::lock_guard lock(m_profileMutex);
        m_profilePlace = placeKm;
    }

    void SimulatedSource::AttachViews(State& state)
    {
        if(m_global && m_global->Statistics().steps != m_globalViewSteps)
        {
            m_globalViewSteps = m_global->Statistics().steps;
            m_globalView = BuildGlobalView();
        }

        state.global = m_globalView;
        std::optional<std::array<double, 2>> place;

        {
            std::lock_guard lock(m_profileMutex);
            place = m_profilePlace;
        }

        if(!place || !m_local)
        {
            return;
        }

        // World (x, z) to the tier's east and north (DESIGN.md §5: east = (cos n, -sin n), north = (sin n, cos n) in world x, z).
        const double north = m_local->Config().northDegrees * 3.14159265358979323846 / 180.0;
        const double xMeters = (*place)[0] * 1000.0;
        const double zMeters = (*place)[1] * 1000.0;
        const double eastMeters = xMeters * std::cos(north) - zMeters * std::sin(north);
        const double northMeters = xMeters * std::sin(north) + zMeters * std::cos(north);
        Sounding sounding;
        m_local->SampleSounding(eastMeters, northMeters, sounding);
        auto profile = std::make_shared<ColumnProfile>();
        profile->xKm = (*place)[0];
        profile->zKm = (*place)[1];
        profile->surfacePressurePa = sounding.surfacePressure;
        profile->elevationMeters = sounding.elevation;
        profile->pressurePa = std::move(sounding.pressure);
        profile->temperatureK = std::move(sounding.temperature);
        profile->vapor = std::move(sounding.vapor);
        profile->cloud = std::move(sounding.cloud);
        state.profile = std::move(profile);
    }

    std::shared_ptr<const GlobalView> SimulatedSource::BuildGlobalView() const
    {
        const DynamicalCore& core = m_global->Core();
        const DynamicsGrid& grid = core.Grid();
        const AtmosphereState& atmosphere = m_global->State();
        const ColumnOutputs& outputs = m_global->Outputs();
        auto view = std::make_shared<GlobalView>();
        view->width = grid.nx;
        view->height = grid.ny;
        view->dayOfYear = m_global->DayOfYear();
        const std::size_t columns = std::size_t(grid.nx) * std::size_t(grid.ny);
        view->seaLevelPressureHpa.resize(columns);
        view->windEast.resize(columns);
        view->windNorth.resize(columns);
        view->temperatureK.resize(columns);
        view->precipitationMmPerDay.resize(columns);
        view->cover.resize(columns);
        Sounding sounding;

        for(int j = 0; j < grid.ny; ++j)
        {
            for(int i = 0; i < grid.nx; ++i)
            {
                const std::size_t column = core.Column2D(j, i);
                core.ColumnSounding(atmosphere, i, j, sounding);
                // Levels run top to bottom. Reduced to sea level through the lowest level's temperature (6.5 K/km below it).
                const double lowest = sounding.temperature.empty() ? 288.0 : sounding.temperature.back();
                const double meanTemperature = lowest + 0.5 * 0.0065 * sounding.elevation;
                const double seaLevel = sounding.surfacePressure * std::exp(9.80665 * sounding.elevation / (287.04 * meanTemperature));
                view->seaLevelPressureHpa[column] = float(seaLevel / 100.0);
                view->windEast[column] = sounding.east.empty() ? 0.0f : float(sounding.east.back());
                view->windNorth[column] = sounding.north.empty() ? 0.0f : float(sounding.north.back());
                view->temperatureK[column] = float(lowest);

                if(column < outputs.diagnostics.size())
                {
                    const ColumnDiagnostics& diagnostics = outputs.diagnostics[column];
                    view->precipitationMmPerDay[column] = float((diagnostics.surfaceRain + diagnostics.surfaceSnow) * 86400.0);
                    view->cover[column] = float(diagnostics.ground.totalCover);
                }
            }
        }

        return view;
    }

    void SimulatedSource::SetClimate(const WeatherClimate& climate)
    {
        std::lock_guard lock(m_volumesMutex);
        m_pendingClimate = std::make_unique<WeatherClimate>(climate);
    }

    namespace
    {
        constexpr char SourceMagic[8] = {'E', 'W', 'S', 'I', 'M', '0', '0', '1'};
        // The tiers byte of a save taken before the full start.
        constexpr std::uint8_t NotStartedTiers = 0x80;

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
    }

    void SimulatedSource::SnapToSavePrecision()
    {
        for(AreaWeather* area : {m_local.get(), m_regional.get()})
        {
            if(area != nullptr)
            {
                area->SnapToSavePrecision();
            }
        }

        if(m_global)
        {
            m_global->SnapToSavePrecision();
        }
    }

    void SimulatedSource::Save(std::ostream& stream) const
    {
        stream.write(SourceMagic, sizeof(SourceMagic));

        // Saved before the full start (only the provisional state so far): nothing to keep, the load starts afresh (the start is
        // deterministic, so the loaded weather is the one the saved run would have had).
        if(!m_local)
        {
            PutValue(stream, NotStartedTiers);
            return;
        }

        const std::uint8_t tiers = std::uint8_t((m_global ? 1 : 0) | (m_regional ? 2 : 0));
        PutValue(stream, tiers);
        PutValue(stream, m_regionalOffset);
        PutValue(stream, m_globalOffset);
        PutValue(stream, m_nestedRegionalStep);
        PutValue(stream, m_lastCloudSeconds);
        PutValue(stream, *m_climate);

        if(m_global)
        {
            m_global->Save(stream);
        }

        if(m_regional)
        {
            m_regional->Save(stream);
        }

        m_local->Save(stream);
    }

    bool SimulatedSource::Load(std::istream& stream)
    {
        // The tiers are built as at a start (same settings and options, so the same configurations), then overwritten by the saved
        // state: no spin-up runs.
        char magic[8] = {};
        std::uint8_t tiers = 0;

        if(!stream.read(magic, sizeof(magic)) || std::memcmp(magic, SourceMagic, sizeof(magic)) != 0 || !GetValue(stream, tiers))
        {
            return false;
        }

        if(tiers == NotStartedTiers)
        {
            return true;
        }

        m_loading = true;
        Start();
        m_loading = false;

        if(((tiers & 1) != 0) != (m_global != nullptr) || ((tiers & 2) != 0) != (m_regional != nullptr) ||
            !GetValue(stream, m_regionalOffset) || !GetValue(stream, m_globalOffset) || !GetValue(stream, m_nestedRegionalStep) ||
            !GetValue(stream, m_lastCloudSeconds) || !GetValue(stream, *m_climate))
        {
            return false;
        }

        if(m_global && !m_global->Load(stream))
        {
            return false;
        }

        if(m_regional && !m_regional->Load(stream))
        {
            return false;
        }

        return m_local->Load(stream);
    }

    namespace
    {
        // Open speed: the start cache file. "EWSTART1", the cache version, the key (64 hex characters), the Global tier's start
        // description, the payload's size, then the payload (SimulatedSource::Save's bytes, as in a weather save) compressed with zstd.
        constexpr char StartCacheMagic[8] = {'E', 'W', 'S', 'T', 'A', 'R', 'T', '1'};
        constexpr std::uint64_t MaximumStartCachePayload = 1ull << 30;
        constexpr int StartCacheCompressionLevel = 3;

        bool StartCacheEnabled()
        {
            const char* value = std::getenv("ENGINE_WEATHER_START_CACHE");
            return !(value != nullptr && value[0] == '0' && value[1] == '\0');
        }

        std::string Sha256Hex(std::string_view bytes)
        {
            unsigned char digest[32] = {};

            if(bytes.size() > (std::numeric_limits<ULONG>::max)() ||
                BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<char*>(bytes.data())),
                    static_cast<ULONG>(bytes.size()), digest, sizeof(digest)) < 0)
            {
                return {};
            }

            static constexpr char digits[] = "0123456789abcdef";
            std::string text(64, '0');

            for(std::size_t index = 0; index < sizeof(digest); ++index)
            {
                text[index * 2] = digits[digest[index] >> 4];
                text[index * 2 + 1] = digits[digest[index] & 15];
            }

            return text;
        }

        template<typename T>
        void AppendValue(std::string& text, const T& value)
        {
            text.append(reinterpret_cast<const char*>(&value), sizeof(T));
        }
    }

    std::string SimulatedSource::StartCacheKey(const WeatherSettings& settings, const SimulatedOptions& options, const FileReader& files,
        std::uint32_t version)
    {
        if(!files)
        {
            return {};
        }

        std::string text = "EngineWeatherStartCache\n";
        AppendValue(text, version);
        text.append(SourceMagic, sizeof(SourceMagic));

        // The block as the simulation sees it: what only draws (the pinned profile, the profiles) or only paces the clock (the
        // time scale) does not change the start. Volumes and steering do not either today (a start applies them after its
        // simulation), but are kept in the key so a future start that uses them cannot reuse a wrong state.
        WeatherSettings simulation = settings;
        simulation.mode = WeatherMode::Simulated;
        simulation.pinnedProfile.clear();
        simulation.profiles.clear();
        simulation.timeScale = 1.0f;
        text += "\nsettings ";
        text += WeatherJson::WriteText(simulation);
        text += "\noptions ";
        AppendValue(text, std::uint8_t(options.nested ? 1 : 0));

        for(const double value : {options.globalSpinUpDays, options.globalForwardDays, options.regionalSpinUpSeconds, options.spinUpSeconds,
            options.coarsenSeconds, options.intervalSeconds, options.slotHoldSeconds})
        {
            AppendValue(text, value);
        }

        // The planet and both bakes, as the start reads them (Planet::Load, StartNested).
        for(const char* path : {"Weather/Planet/Earth.planet", "Weather/Planet/Earth.global", "Weather/Planet/Procedural.global"})
        {
            const std::optional<std::string> bytes = files(path);
            text += "\nfile ";
            text += path;
            text += bytes ? " " + Sha256Hex(*bytes) : std::string(" absent");

            if(bytes && text.back() == ' ')
            {
                return {};
            }
        }

        return Sha256Hex(text);
    }

    bool SimulatedSource::LoadStartCache()
    {
        if(m_planetInjected || !m_files || !StartCacheEnabled() || m_saved)
        {
            return false;
        }

        // A built game has no cache directory: its start was made with it.
        std::optional<std::string> packaged = m_startCacheDirectory.empty() ? m_files(std::string(PackagedStartPath)) : std::nullopt;

        if(m_startCacheDirectory.empty() && !packaged)
        {
            return false;
        }

        const auto start = std::chrono::steady_clock::now();
        m_startCacheKey = StartCacheKey(*m_settings, m_options, m_files);

        if(m_startCacheKey.empty())
        {
            return false;
        }

        const std::filesystem::path path = m_startCacheDirectory / (m_startCacheKey + ".ewstart");
        std::error_code exists;

        if(!packaged && !std::filesystem::is_regular_file(path, exists))
        {
            return false;
        }

        std::string file;

        if(packaged)
        {
            file = std::move(*packaged);
        }
        else
        {
            std::ifstream stream(path, std::ios::binary);
            std::ostringstream bytes;
            bytes << stream.rdbuf();
            file = stream ? bytes.str() : std::string();
        }

        std::string problem;
        std::string description;

        try
        {
            std::istringstream header(file, std::ios::binary);
            char magic[8] = {};
            std::uint32_t version = 0;
            std::string key(64, '\0');
            std::uint32_t descriptionSize = 0;
            std::uint64_t payloadSize = 0;

            if(!header.read(magic, sizeof(magic)) || std::memcmp(magic, StartCacheMagic, sizeof(magic)) != 0 || !GetValue(header, version) ||
                version != kStartCacheVersion || !header.read(key.data(), std::streamsize(key.size())) || key != m_startCacheKey ||
                !GetValue(header, descriptionSize) || descriptionSize > 4096)
            {
                throw std::runtime_error("header or key mismatch");
            }

            description.resize(descriptionSize);

            if(!header.read(description.data(), std::streamsize(descriptionSize)) || !GetValue(header, payloadSize) ||
                payloadSize == 0 || payloadSize > MaximumStartCachePayload)
            {
                throw std::runtime_error("damaged header");
            }

            const std::size_t offset = std::size_t(header.tellg());
            std::string payload(std::size_t(payloadSize), '\0');
            const std::size_t decoded = ZSTD_decompress(payload.data(), payload.size(), file.data() + offset, file.size() - offset);

            if(ZSTD_isError(decoded) || decoded != payload.size())
            {
                throw std::runtime_error("damaged payload");
            }

            std::istringstream stream(payload, std::ios::binary);

            if(!Load(stream) || !m_local || stream.peek() != std::char_traits<char>::eof())
            {
                throw std::runtime_error("the state does not fit this start");
            }
        }
        catch(const std::exception& exception)
        {
            problem = exception.what();
        }

        if(!problem.empty())
        {
            // Back to nothing started: the normal start follows and writes the file again.
            m_local.reset();
            m_regional.reset();
            m_global.reset();
            m_regionalOffset = 0.0;
            m_globalOffset = 0.0;
            m_nestedRegionalStep = ~0ull;
            m_lastCloudSeconds.fill(-std::numeric_limits<double>::infinity());
            m_startCacheFileRejected = true;
            Log::Warning("Weather start cache: " + path.filename().string() + " not used (" + problem + "); starting normally.");
            return false;
        }

        // As Start: the first state's Local step (which the scene's sun lights) has not run.
        m_needsFirstStep = true;
        m_globalStart = description + "; start cache";
        m_spinUpMilliseconds = Milliseconds(start);
        m_startCacheOutcome = StartCacheOutcome::Hit;
        return true;
    }

    void SimulatedSource::StoreStartCache()
    {
        if(m_startCacheDirectory.empty() || m_startCacheKey.empty() || m_loading)
        {
            return;
        }

        const auto start = std::chrono::steady_clock::now();
        const std::filesystem::path path = m_startCacheDirectory / (m_startCacheKey + ".ewstart");
        std::string error;

        try
        {
            // The run that writes the cache continues from exactly the bits a cached start loads.
            SnapToSavePrecision();
            std::ostringstream stream(std::ios::binary);
            Save(stream);
            const std::string payload = stream.str();
            std::string file(StartCacheMagic, sizeof(StartCacheMagic));
            AppendValue(file, kStartCacheVersion);
            file += m_startCacheKey;
            AppendValue(file, std::uint32_t(m_globalStart.size()));
            file += m_globalStart;
            AppendValue(file, std::uint64_t(payload.size()));
            const std::size_t header = file.size();
            file.resize(header + ZSTD_compressBound(payload.size()));
            const std::size_t compressed = ZSTD_compress(file.data() + header, file.size() - header, payload.data(), payload.size(),
                StartCacheCompressionLevel);

            if(ZSTD_isError(compressed))
            {
                error = std::string("compression failed: ") + ZSTD_getErrorName(compressed);
            }
            else
            {
                file.resize(header + compressed);
                std::error_code directoryError;
                std::filesystem::create_directories(m_startCacheDirectory, directoryError);

                if(AtomicFileWrite::Write(path, file, error))
                {
                    m_startCacheOutcome = m_startCacheFileRejected ? StartCacheOutcome::Replaced : StartCacheOutcome::Stored;
                    Log::Info("Weather start cache: stored " + path.filename().string() + " (" + std::to_string(file.size() / 1024) +
                        " KiB in " + std::to_string(int(Milliseconds(start))) + " ms, on the weather worker).");
                    return;
                }
            }
        }
        catch(const std::exception& exception)
        {
            error = exception.what();
        }

        m_startCacheOutcome = StartCacheOutcome::NotStored;
        Log::Warning("Weather start cache: " + path.filename().string() + " could not be written (" + error + ").");
    }

    void SimulatedSource::SetLibrary(std::shared_ptr<const ProfileLibrary> library)
    {
        m_library = std::move(library);
    }

    void SimulatedSource::SetSteering(const WeatherSettings& settings)
    {
        std::lock_guard lock(m_volumesMutex);
        m_pendingSteering = std::make_unique<WeatherSettings>(settings);
    }

    void SimulatedSource::ApplySteering(const WeatherSettings& settings)
    {
        std::vector<AreaWeather::SteeringTarget> targets;

        for(const WeatherSteering& steering : settings.steering)
        {
            const WeatherProfile* profile = steering.enabled ? ResolveProfile(settings, m_library.get(), steering.profile) : nullptr;

            if(profile == nullptr || !profile->targets)
            {
                continue;
            }

            AreaWeather::SteeringTarget target;
            target.targets = *profile->targets;
            target.x = steering.centerMeters[0];
            target.z = steering.centerMeters[1];
            target.radius = double(steering.radiusMeters);
            target.startHours = steering.startHours;
            target.peakHours = steering.peakHours;
            target.endHours = steering.endHours;
            target.strength = double(steering.strength);
            targets.push_back(std::move(target));
        }

        if(m_regional)
        {
            m_regional->SetSteering(targets, m_regionalOffset);
        }

        m_local->SetSteering(std::move(targets));
    }

    void SimulatedSource::SetVolumes(const std::vector<WeatherVolume>& volumes)
    {
        std::lock_guard lock(m_volumesMutex);
        m_pendingVolumes = volumes;
    }

    std::vector<std::pair<std::string, double>> SimulatedSource::StageMilliseconds() const
    {
        return {{"local dynamics", m_dynamicsMilliseconds}, {"local physics", m_physicsMilliseconds}, {"local fill", m_fillMilliseconds},
            {"local steps", double(m_steps)}, {"regional", m_regionalMilliseconds}, {"regional steps", double(m_regionalSteps)},
            {"global", m_globalMilliseconds}, {"global steps", double(m_globalSteps)}, {"nesting", m_nestMilliseconds},
            {"spin-up", m_spinUpMilliseconds}};
    }
}
