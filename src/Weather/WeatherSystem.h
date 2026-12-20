#pragma once

// Atmosphere and weather S-20: the weather service. Each frame the Engine hands it the effective Weather block and the frame time;
// it keeps the weather clock (game time x time scale, AT12), has a worker thread produce the Weather Field's states ahead of that
// clock (JobPool, Background: the simulation never runs on the main thread), keeps the renderer's cloud layers stable (envelopes
// with hysteresis, so the clouds' history survives the weather changing), and gives the frame the renderer draws (RenderFrame) and
// the weather at a place (At, WeatherAt in scripts).
//
// Sources (StateSource): a pinned profile (or the sky's own layers), with scripted transitions between profiles; the simulation
// (A1-A4). Force volumes apply to every state after its source.

#include "Weather/WeatherField.h"
#include "Weather/WeatherPlanet.h"
#include "Weather/WeatherProfiles.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace JobPool
{
    class Context;
    class Handle;
}

namespace Weather
{
    // Produces the field's states. Produce is called on a worker thread, one call at a time, with increasing times.
    class SceneSun;
    class SimulatedSource;
    struct SimulatedOptions;
    class Planet;

    class StateSource
    {
    public:
        virtual ~StateSource() = default;

        virtual State Produce(double timeSeconds) = 0;
        // Weather seconds between states.
        virtual double Interval() const = 0;
        // The weather time from which every state is the same (a pinned stack: the end of its transition, or minus infinity without
        // one); the simulation never settles (+infinity). States at or after it are not produced again.
        virtual double SettleTime() const = 0;
        // Whether the slots' forms come from physics (the renderer then lets the form pick the type within each slot family).
        virtual bool FormDriven() const
        {
            return false;
        }
        // CPU cost of the last Produce, by stage (name, ms), for the statistics.
        virtual std::vector<std::pair<std::string, double>> StageMilliseconds() const
        {
            return {};
        }
        // How the source started (a simulation: its Global tier's start), for the log; empty when there is nothing to say.
        virtual std::string StartDescription() const
        {
            return {};
        }
    };

    struct WeatherStatistics
    {
        // The last state's production and packing on the worker (ms), and the main thread's last Update (ms).
        double produceMilliseconds = 0.0;
        double packMilliseconds = 0.0;
        double updateMilliseconds = 0.0;
        std::vector<std::pair<std::string, double>> stages;
        std::uint64_t states = 0;
        // Times the renderer's layer list changed (each resets the clouds' history once).
        std::uint64_t layerChanges = 0;
        // Weather seconds the clock was ahead of the newest state (the worker falling behind a large time scale), summed.
        double stalledSeconds = 0.0;
    };

    class WeatherSystem
    {
    public:
        WeatherSystem();
        ~WeatherSystem();
        WeatherSystem(const WeatherSystem&) = delete;
        WeatherSystem& operator=(const WeatherSystem&) = delete;

        // The built-in profiles (shared; read on worker threads).
        void SetLibrary(std::shared_ptr<const ProfileLibrary> library);
        std::shared_ptr<const ProfileLibrary> Library() const
        {
            return m_library;
        }

        // Where the planet's data is (assets/Weather/Planet; read by the simulation's worker). Empty: the procedural stand-in.
        void SetAssetsDirectory(const std::filesystem::path& directory);
        // A5 packaged runtime: the planet and climate bake from the game archive instead of the assets directory.
        void SetFileReader(FileReader files)
        {
            m_files = std::move(files);
        }

        // A planet to use instead of the file (tests).
        void SetPlanet(std::shared_ptr<const Planet> planet);
        // Tests and tools: the simulated source's options (taken by the next Simulated start).
        void SetSimulatedOptions(const SimulatedOptions& options);
        // Open speed: where simulated starts are cached (the project's Cache/Weather; empty: no cache). Taken by the next simulated
        // start. See kStartCacheVersion (WeatherSimulated.h): bump it on any weather model change.
        void SetStartCacheDirectory(const std::filesystem::path& directory)
        {
            m_startCacheDirectory = directory;
        }
        // Main thread, before Update: the direction toward the scene's sun (world, y up) that lights the Local tier; nullopt: the
        // planet's sun for the weather clock.
        void SetSceneSun(const std::optional<std::array<double, 3>>& towardSun);

        // Main thread, once per frame. `settings` null: no weather (Frame() null, the sky draws its own layers). `skyLayers`: the
        // sky's own cloud layers (a pinned block without a profile draws them). `frameDeltaSeconds`: the frame's game time (clamped to
        // 0.25 s like the sky clock). `skyClockSeconds`: the renderer's sky clock this frame will render at (the clouds' drift is a
        // function of it, RenderFrame::windBaseKm).
        void Update(const WeatherSettings* settings, const std::vector<CloudLayerSettings>& skyLayers, double frameDeltaSeconds,
            double skyClockSeconds);

        // The frame for the renderer; null without weather or until the first state is ready.
        std::shared_ptr<const RenderFrame> Frame() const
        {
            return m_frame;
        }

        bool Active() const
        {
            return m_settings.has_value();
        }

        // Simulated weather with a frame: its ground values drive AIR, haze and fog (A5 couplings).
        bool Simulated() const
        {
            return m_settings && m_settings->mode == WeatherMode::Simulated && m_frame != nullptr;
        }

        // The Editor's sounding view: simulated states carry the column at world (x, z) km from now on (nullopt: none).
        void RequestProfile(std::optional<std::array<double, 2>> placeKm);

        // Draws these cloud layers instead of the scene's weather (a Local Level with its own sky), or nullopt: the scene's weather again.
        // Crossfades over `seconds` of game time. The scene's weather runs on unseen, so it returns as it has become.
        void SetOwnSky(std::optional<std::vector<CloudLayerSettings>> layers, double seconds);
        // True while the scene's own simulation runs unseen: what it last said about the ground still holds.
        bool SimulatedOutOfSight() const
        {
            return m_hiddenSimulation != nullptr || (m_frame && m_settings && m_settings->mode == WeatherMode::Simulated && !m_newer);
        }

        // Weather time (seconds since the weather started) and the time scale in use (the block's, or a script's).
        double TimeSeconds() const
        {
            return m_weatherTime;
        }

        float TimeScale() const;
        // A script's time scale until the block changes (validated as the block's: 0 to MaximumTimeScale).
        bool SetTimeScale(float scale, std::string* error = nullptr);

        // The weather at a world position (metres; height is ignored: the field is a map of columns), between the two current
        // states. Without weather: a default sample (no clouds, calm, 15 C).
        Sample At(double xMeters, double zMeters) const;
        // Clouds pass 2: the weather as drawn there (simulated weather eases its drawn field toward the model's; the renderer's haze
        // and air follow it).
        Sample DrawnAt(double xMeters, double zMeters) const;

        // A5 script controls, on top of the scene's Weather block for the rest of the session (cleared when the scene's weather goes
        // away). Each is validated as the block would be and refused (false, `error`) otherwise.
        // Switches to simulated weather, or to a pinned profile, crossfading over `seconds` of weather time (the outgoing sky frozen).
        bool SwitchMode(WeatherMode mode, const std::string& pinnedProfile, double seconds, std::string* error = nullptr);
        // Climate inputs for the running simulation (it does not restart).
        bool SetClimate(const WeatherClimate& climate, std::string* error = nullptr);
        // Adds or replaces (by name) a steering entry; stops one.
        bool StartSteering(const WeatherSteering& steering, std::string* error = nullptr);
        bool StopSteering(const std::string& name);
        // Adds or replaces (by name) a Force or Nudge volume; removes one.
        bool SetVolume(const WeatherVolume& volume, std::string* error = nullptr);
        bool RemoveVolume(const std::string& name);
        // Moves the weather clock forward at once (a time skip): the simulation catches up on the worker, coarsened (Regional tier).
        bool Skip(double seconds, std::string* error = nullptr);

        // A5 saves: the weather clock, the script controls and (simulated) every tier's full state; Load needs the same scene block.
        // Blocks until the worker is idle. False (and `error`) when there is no weather or the bytes do not fit.
        bool SaveState(std::vector<std::byte>& bytes, std::string* error = nullptr);
        // The same on a worker, as the weather is now; it runs on meanwhile and its next state waits for the save. Null when there is
        // none to save or the worker is busy (CanSaveState): ask again next frame.
        struct Save;
        std::shared_ptr<const Save> BeginSaveState();
        bool CanSaveState() const;
        static bool IsSaveFinished(const Save& save);
        static void WaitForSave(const Save& save);
        // Once finished: the bytes, or what went wrong.
        static bool TakeSave(const Save& save, std::vector<std::byte>& bytes, std::string& error);
        // There is weather to save.
        bool IsRunning() const
        {
            return m_settings.has_value();
        }
        // Loaded or just begun, and not drawn yet.
        bool IsWaitingForFirstState() const
        {
            return m_settings && !m_newer && m_problem.empty();
        }
        bool LoadState(const std::vector<std::byte>& bytes, std::string* error = nullptr);

        // Pinned weather: moves to a profile's layer stack over `seconds` of weather time (0: at once). Slots both stacks fill keep
        // their place and interpolate; the others fade out and in. Refused for simulated weather, unknown profiles and profiles
        // without layers.
        bool Transition(const std::string& profile, double seconds, std::string* error = nullptr);
        // The profile a transition is heading to (empty: none since the block was set).
        const std::string& TransitionTarget() const
        {
            return m_transitionTarget;
        }

        // Why the weather is not running (an unresolved profile, a failed state); empty when it is.
        const std::string& Problem() const
        {
            return m_problem;
        }

        const WeatherStatistics& Statistics() const
        {
            return m_statistics;
        }

        // The newest produced state (null before the first): for the Editor's views and tests.
        std::shared_ptr<const State> NewestState() const;

        // Blocks until the worker's current state is done and taken (tests; never needed per frame).
        void Flush();

        // Clouds pass 2 test starts: runs simulated weather `seconds` forward on the Local tier, state by state (unlike Skip, which
        // coarsens), blocking until done. For a reproducible developed start (Engine's ENGINE_WEATHER_TEST_START_HOURS); false
        // without simulated weather.
        bool RunForward(double seconds);

        // Test hook: the state source in use (null without weather).
        const StateSource* Source() const
        {
            return m_source.get();
        }

    private:
        struct Keyframe;
        struct Planner;
        struct Job;

        // The drawn blend of the pair (0 older, 1 newer) and the weather time it reaches 1.
        double DrawnBlend() const;
        double DrawnBlendEnd() const;

        void Reconfigure(const WeatherSettings& settings, const std::vector<CloudLayerSettings>& skyLayers);
        // The scene's block with the script controls applied.
        WeatherSettings Compose(const WeatherSettings& scene) const;
        // Validates the block a script control would make (against the built-in profiles).
        bool ValidateComposed(const WeatherSettings& composed, std::string* error) const;
        void Reset();
        void Submit(double timeSeconds);
        void Collect();
        void BuildFrame(double skyClockSeconds);
        std::shared_ptr<StateSource> CreatePinnedSource(const std::vector<CloudLayerSettings>& from,
            const std::vector<CloudLayerSettings>& to, double startSeconds, double durationSeconds, std::string* error);
        const std::vector<CloudLayerSettings>* PinnedStack(std::string* error) const;

        struct ScriptControls
        {
            std::optional<WeatherMode> mode;
            std::string pinnedProfile;
            std::optional<WeatherClimate> climate;
            std::vector<WeatherSteering> steering;
            std::vector<std::string> stoppedSteering;
            std::vector<WeatherVolume> volumes;
            std::vector<std::string> removedVolumes;
        };

        std::shared_ptr<const ProfileLibrary> m_library;
        std::optional<WeatherSettings> m_settings;
        // The scene's own block (m_settings is it with the script controls).
        std::optional<WeatherSettings> m_sceneSettings;
        ScriptControls m_controls;
        double m_modeTransitionSeconds = 0.0;
        // The own sky asked for and the one drawn: it changes between worker jobs, which may be running the simulation.
        std::optional<std::vector<CloudLayerSettings>> m_wantedOwnSky;
        std::optional<std::vector<CloudLayerSettings>> m_ownSky;
        double m_ownSkySeconds = 0.0;
        bool m_ownSkyChanged = false;
        // The scene's simulation and its block while an own sky is drawn.
        std::shared_ptr<SimulatedSource> m_hiddenSimulation;
        std::optional<WeatherSettings> m_hiddenSettings;
        std::vector<CloudLayerSettings> m_skyLayers;
        std::shared_ptr<StateSource> m_source;
        std::shared_ptr<SimulatedSource> m_simulated;
        std::optional<std::array<double, 2>> m_profilePlace;
        std::shared_ptr<SceneSun> m_sceneSun;
        std::shared_ptr<const Planet> m_planet;
        std::unique_ptr<SimulatedOptions> m_simulatedOptions;
        std::filesystem::path m_assetsDirectory;
        std::filesystem::path m_startCacheDirectory;
        FileReader m_files;
        std::shared_ptr<Planner> m_planner;
        std::unique_ptr<Job> m_job;
        std::shared_ptr<Save> m_save;
        bool Saving() const;
        std::shared_ptr<Keyframe> m_older;
        std::shared_ptr<Keyframe> m_newer;
        // The weather times the drawn blend of the pair runs between: the older state's time (or the newer one's arrival if later)
        // and the newer state's time (or, for a late arrival, a short blend after it).
        double m_drawnBlendStartSeconds = -1.0e300;
        double m_drawnBlendEndSeconds = -1.0e300;
        // Clouds pass 2: keyframes the pair has moved past, released by the next worker job (each holds a state and its drawn state,
        // ~10 MB of grids: freed here they cost the main thread ~1 ms).
        std::vector<std::shared_ptr<Keyframe>> m_retired;
        // The simulated start description last logged (the provisional start, then the full one).
        std::string m_loggedStart;
        // The renderer layers of the current pair and the slots they draw.
        std::vector<CloudLayerSettings> m_layers;
        std::vector<std::size_t> m_layerSlots;
        std::array<float, RenderLayerCount> m_densityFactor{};
        bool m_fieldActive = false;
        std::shared_ptr<const RenderFrame> m_frame;
        double m_weatherTime = 0.0;
        std::optional<float> m_timeScaleOverride;
        // The current pinned stack (the transition's target once one starts).
        std::vector<CloudLayerSettings> m_pinnedStack;
        std::string m_transitionTarget;
        std::string m_problem;
        WeatherStatistics m_statistics;

        // Each slot's drift: offset(T) = base - speed T / 1000 x (cos, sin)(direction), continuous across wind changes.
        struct Drift
        {
            std::array<double, 2> baseKm{};
            float speed = 0.0f;
            float directionDegrees = 0.0f;
            bool set = false;
        };

        std::array<Drift, SlotCount> m_drift{};
    };
}
