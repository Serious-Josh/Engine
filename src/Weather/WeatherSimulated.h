#pragma once

// Atmosphere and weather S-20: the simulated source (Simulated mode). Owns the tiers (A2: Local; A3-A4 add Global and Regional) and
// advances them on the worker thread to each state's time; a state is the tiers' slots and ground written into the Weather Field.
// The slots' appearance is fixed per slot (S1 cumulus family, S2 stratocumulus, S3 altocumulus, S4 cirrus) and the field's genus
// picks the type within the family (FormDriven).

#include "Weather/WeatherDynamics.h"
#include "Weather/WeatherSystem.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct WeatherClimate;
struct WeatherSettings;
struct WeatherVolume;

namespace Weather
{
    // =============================================================================================================================
    // Open speed (2026-12-17): THE SIMULATED START CACHE VERSION.
    // A simulated start (the Global tier from the bake plus its forward days, the Regional spin-up, the Local tier nested in it) is
    // cached per project in Cache/Weather/<key>.ewstart, so reopening a simulated-weather scene skips the ~20 s start. The key
    // hashes this version, the save format, the simulation's settings and options and the planet and bake files, but NOT the code:
    // BUMP kStartCacheVersion ON ANY CHANGE THAT CHANGES WHAT A FULL START PRODUCES (the tiers' dynamics or physics, the planet or
    // bake reading, the start sequence in SimulatedSource::Start/StartNested, the tiers' Save/Load), or reopened scenes keep showing
    // the old model's start. ENGINE_WEATHER_START_CACHE=0 turns the cache off.
    // =============================================================================================================================
    inline constexpr std::uint32_t kStartCacheVersion = 2;
    // A built game's start (a start cache file), asked of the FileReader when there is no cache directory.
    inline constexpr std::string_view PackagedStartPath = "Weather/Start.ewstart";

    class AreaWeather;
    class GlobalWeather;
    struct ProfileLibrary;
    class Planet;

    // The scene's sun, set by the main thread and read by the worker (direction toward the sun, world space, y up).
    class SceneSun
    {
    public:
        void Set(const std::optional<std::array<double, 3>>& towardSun)
        {
            std::lock_guard lock(m_mutex);
            m_towardSun = towardSun;
        }

        std::optional<std::array<double, 3>> Get() const
        {
            std::lock_guard lock(m_mutex);
            return m_towardSun;
        }

    private:
        mutable std::mutex m_mutex;
        std::optional<std::array<double, 3>> m_towardSun;
    };

    struct SimulatedOptions
    {
        // A4: the Local tier nested in the Regional tier nested in the Global tier (false: the Local tier alone, its edges from
        // evolving climatological columns).
        bool nested = true;
        // Without a climate bake (assets/Weather/Planet/<planet>.global), the Global tier starts from rest and runs this many days
        // first (its circulation needs weeks to develop: a missing bake is logged).
        double globalSpinUpDays = 20.0;
        // From the bake: days the Global tier runs after the seed's perturbation, so each seed's weather has diverged.
        double globalForwardDays = 3.0;
        // The Regional tier's spin-up from the Global state (s) before the first state; the Local tier starts from the Regional one.
        double regionalSpinUpSeconds = 6.0 * 3600.0;
        // Not nested: the Local tier's column spin-up before the first state (s).
        double spinUpSeconds = 6.0 * 3600.0;
        // Time-lapse coarsening and time skips (AT12): when the Local tier would have to catch up more than this (weather s), only
        // the Regional tier runs forward and the Local tier restarts from it (then takes one step of its own).
        double coarsenSeconds = 1800.0;
        // Weather seconds between states.
        double intervalSeconds = 90.0;
        // Follow-up item 4: a new nested start first returns a provisional state at once (the climate bake's snapshot nested into
        // the Regional tier, one step), shown while the full start (forward days, spin-ups) runs for the next state.
        bool provisionalStart = true;
        // A slot stays active this long after its last cloud (weather s), so the renderer's layer list does not flicker.
        double slotHoldSeconds = 1800.0;
    };

    // The four primary slots' renderer layers in simulated weather.
    std::array<CloudLayerSettings, PrimarySlotCount> SimulatedAppearance();

    class SimulatedSource final : public StateSource
    {
    public:
        // `planet` null: loaded from `assetsDirectory` on the worker at the first state (the procedural stand-in without the file).
        SimulatedSource(const WeatherSettings& settings, std::shared_ptr<const Planet> planet, std::shared_ptr<const SceneSun> sun,
            const SimulatedOptions& options = {}, std::filesystem::path assetsDirectory = {});
        ~SimulatedSource() override;

        State Produce(double timeSeconds) override;

        double Interval() const override
        {
            return m_options.intervalSeconds;
        }

        double SettleTime() const override;

        bool FormDriven() const override
        {
            return true;
        }

        std::vector<std::pair<std::string, double>> StageMilliseconds() const override;
        std::string StartDescription() const override
        {
            return m_local ? m_globalStart : m_provisionalStart;
        }

        // Main thread: new Nudge volumes for the running simulation (taken at the next state; the weather does not restart).
        void SetVolumes(const std::vector<WeatherVolume>& volumes);
        // Main thread: new steering entries (and the scene profiles their names resolve to), taken at the next state.
        void SetSteering(const WeatherSettings& settings);
        // Before the first state: the built-in profiles steering names may resolve to.
        void SetLibrary(std::shared_ptr<const ProfileLibrary> library);
        // Main thread: climate inputs changed during the run (scripts): taken at the next state, the weather does not restart.
        void SetClimate(const WeatherClimate& climate);

        // Saves (worker idle: the WeatherSystem flushes first). Load needs a source made from the same settings and options; false:
        // the source is unusable.
        void Save(std::ostream& stream) const;
        // Follow-up item 2: rounds every tier's state to the save's precision first (worker idle), so the saved and the loaded run
        // continue from the same bits.
        void SnapToSavePrecision();
        bool Load(std::istream& stream);
        // Before the first state: where the planet and climate bake are read (default: the assets directory's files).
        void SetFiles(FileReader files)
        {
            m_files = std::move(files);
        }

        // Before the first state: the saved bytes (Save's) the worker loads instead of starting.
        void SetSavedState(std::string bytes)
        {
            m_saved = std::move(bytes);
        }

        // Open speed: before the first state, the directory of the start cache (empty: none; a planet given to the constructor or no
        // files to read the planet from also turn it off). A start then first looks for its cached state there (a hit: no
        // provisional state, no start simulation; the first state is the full start's); a miss starts as before and, on the worker
        // right after the start, rounds the tiers to the save's precision and writes them there (so a cached start continues
        // exactly as the run that wrote it). The cached state is taken before the Local tier's first step, which the scene's sun
        // lights: the sun is not part of it. Any unreadable or mismatched file is logged and ignored (and rewritten).
        void SetStartCache(std::filesystem::path directory)
        {
            m_startCacheDirectory = std::move(directory);
        }

        enum class StartCacheOutcome
        {
            // No cache (no directory, turned off, an injected planet, nothing started yet).
            None,
            // The start came from the cache.
            Hit,
            // A miss: the start ran and its cache file was written.
            Stored,
            // A file existed but could not be used; the start ran and the file was written again.
            Replaced,
            // The start ran; its cache file could not be written (logged).
            NotStored
        };

        StartCacheOutcome StartCache() const
        {
            return m_startCacheOutcome;
        }

        // The start cache's key (SHA-256, hex) for a start of `settings` with `options` reading the planet and bake through `files`:
        // the version, the save format, the settings that shape the simulation (all but the pinned profile, the profiles and the
        // time scale), the options (all but provisionalStart) and the planet and bake files' contents. Empty when it cannot be made.
        static std::string StartCacheKey(const WeatherSettings& settings, const SimulatedOptions& options, const FileReader& files,
            std::uint32_t version = kStartCacheVersion);

        // The Editor's sounding view: the column at world (x, z) km goes with every following state (thread-safe; any thread).
        void RequestProfile(std::optional<std::array<double, 2>> placeKm);

        // Times the Local tier was restarted from the Regional one (coarsening).
        int Coarsenings() const
        {
            return m_coarsenings;
        }

        // Tests: the tiers (null before the first Produce; Global and Regional null when not nested).
        const AreaWeather* Local() const
        {
            return m_local.get();
        }

        const AreaWeather* Regional() const
        {
            return m_regional.get();
        }

        const GlobalWeather* Global() const
        {
            return m_global.get();
        }

        // Which start the Global tier had ("bake <file> day N" or "rest, N days").
        const std::string& GlobalStart() const
        {
            return m_globalStart;
        }

    private:
        void Start();
        void StartNested();
        // Open speed: the start cache (see SetStartCache). Load: true when the tiers came from the cache.
        bool LoadStartCache();
        void StoreStartCache();
        // The provisional first state (no tier is kept); nullopt when there is no climate bake to take it from.
        std::optional<State> ProvisionalState(double timeSeconds);
        // The steering entries of `settings` with their profiles' targets, for the tiers.
        void ApplySteering(const WeatherSettings& settings);
        // Advances the Global tier (to `regionalSeconds` on the Regional clock) and the Regional tier to it, nesting its edges.
        void AdvanceRegional(double regionalSeconds, const ParallelRunner& run);
        // The Editor's views on a state: the Global view (rebuilt when the Global tier stepped) and the requested column.
        void AttachViews(State& state);
        std::shared_ptr<const GlobalView> BuildGlobalView() const;

        std::unique_ptr<WeatherSettings> m_settings;
        std::shared_ptr<const Planet> m_planet;
        std::filesystem::path m_assetsDirectory;
        FileReader m_files;
        std::mutex m_volumesMutex;
        std::optional<std::vector<WeatherVolume>> m_pendingVolumes;
        std::unique_ptr<WeatherSettings> m_pendingSteering;
        std::unique_ptr<WeatherClimate> m_pendingClimate;
        std::unique_ptr<WeatherClimate> m_climate;
        int m_coarsenings = 0;
        std::optional<std::string> m_saved;
        std::filesystem::path m_startCacheDirectory;
        // The key of this start (empty: no cache), made at the first start attempt.
        std::string m_startCacheKey;
        bool m_startCacheChecked = false;
        bool m_planetInjected = false;
        bool m_startCacheFileRejected = false;
        StartCacheOutcome m_startCacheOutcome = StartCacheOutcome::None;
        std::shared_ptr<const GlobalView> m_globalView;
        int m_globalViewSteps = -1;
        std::optional<std::array<double, 2>> m_profilePlace;
        std::mutex m_profileMutex;
        // Load builds the tiers as a start would (same configurations) but runs none of the start's simulation.
        bool m_loading = false;
        // Set by Start (not by a load): the first Produce runs one Local step that ends at the start time.
        bool m_needsFirstStep = false;
        // Follow-up item 4: whether the next start returns the provisional state first, and that state's description.
        bool m_provisionalPending = true;
        std::string m_provisionalStart;
        std::shared_ptr<const ProfileLibrary> m_library;
        std::shared_ptr<const SceneSun> m_sun;
        SimulatedOptions m_options;
        std::unique_ptr<AreaWeather> m_local;
        std::unique_ptr<AreaWeather> m_regional;
        std::unique_ptr<GlobalWeather> m_global;
        std::string m_globalStart;
        // The Regional and Global clocks run ahead of the weather clock by the Regional spin-up.
        double m_regionalOffset = 0.0;
        double m_globalOffset = 0.0;
        std::uint64_t m_nestedRegionalStep = ~0ull;
        double m_globalMilliseconds = 0.0;
        double m_regionalMilliseconds = 0.0;
        double m_nestMilliseconds = 0.0;
        int m_globalSteps = 0;
        int m_regionalSteps = 0;
        std::array<CloudLayerSettings, PrimarySlotCount> m_appearance;
        std::array<double, PrimarySlotCount> m_lastCloudSeconds;
        double m_dynamicsMilliseconds = 0.0;
        double m_physicsMilliseconds = 0.0;
        double m_fillMilliseconds = 0.0;
        double m_spinUpMilliseconds = 0.0;
        int m_steps = 0;
    };
}
