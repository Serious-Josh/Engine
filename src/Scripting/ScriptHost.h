#pragma once

#include <array>
#include <chrono>
#include <functional>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>
#include "Scripting/ScriptSources.h"

namespace Scripting
{
enum class Status
{
    Ready,
    Compiled,
    Finished,
    NotInitialized,
    InvalidRequest,
    Failed,
    MissingFunction,
    Exception,
    BudgetExceeded,
    Suspended
};

struct Diagnostic
{
    std::string section;
    int line = 0;
    int column = 0;
    std::string severity;
    std::string text;
    std::string assetReference;
    std::string sourceRevision;
};

struct Result
{
    Status status = Status::Failed;
    std::vector<Diagnostic> diagnostics;
    std::shared_ptr<const SourceSnapshot> snapshot;
    // Qualified names of the instantiable EAScript classes a successful validation or build found.
    std::vector<std::string> classes;
};

struct ExecutionLimits
{
    std::size_t statements = 100000;
    std::chrono::milliseconds timeout{100};
};

// Decal phase P3: a runtime decal a script asks for (namespace Decals): a decal material (asset reference or project path) on the
// surface at `position` facing along `normal`, `size` metres across; `lifetime` seconds before it fades (0: until it is evicted,
// faded or its level unloads).
struct DecalSpawnRequest
{
    std::string material;
    float position[3] = {};
    float normal[3] = {0.0f, 1.0f, 0.0f};
    float size = 1.0f;
    float lifetime = 0.0f;
};

// Decal phase P3: the accumulation amounts scripts read and write (namespace Accumulation; the volume arrives in phase P4).
enum class AccumulationChannel : std::uint8_t
{
    Grime,
    Soot,
    Dust,
    Wet,
    Snow,
    Ice
};

// AS.5 answers for the owner handles scripts hold. The host never owns a resolver; the gameplay
// runtime installs one only while the objects it describes are alive. Slots are runtime-local.
class ObjectResolver
{
public:
    virtual ~ObjectResolver() = default;
    virtual bool IsValid(std::uint32_t slot) const = 0;
    // ECS phase 7: a resolver whose slots are entity indices gives the entity's generation, stored in the handle and compared
    // whenever the handle resolves (a destroyed entity's index reused by another never resolves the old handle). The defaults
    // describe a resolver without generations.
    virtual std::uint32_t GenerationOf(std::uint32_t) const
    {
        return 0;
    }

    virtual bool IsValidGeneration(std::uint32_t slot, std::uint32_t) const
    {
        return IsValid(slot);
    }

    // A text naming the object for good (its level and its id in it), and the object such a text names while it is in the World.
    virtual std::string GetReference(std::uint32_t) const
    {
        return {};
    }

    virtual bool ResolveReference(std::string_view, std::uint32_t&)
    {
        return false;
    }

    // Asks for a copy of an object at a position, owned by a level (empty: the World). It exists from the next frame on
    // (GetSpawned); 0 when the object cannot be copied. Only spawned objects can be destroyed, at the end of the frame.
    virtual std::uint64_t Spawn(std::uint32_t, const float (&)[3], const std::string&)
    {
        return 0;
    }

    virtual bool GetSpawned(std::uint64_t, std::uint32_t&)
    {
        return false;
    }

    virtual bool Destroy(std::uint32_t)
    {
        return false;
    }

    // Decal phase P3: runtime decals, owned by a level (`levelID`; empty: the World). A handle; 0 when refused.
    virtual std::uint64_t SpawnDecal(const DecalSpawnRequest&, const std::string&)
    {
        return 0;
    }

    virtual bool FadeDecal(std::uint64_t, float)
    {
        return false;
    }

    virtual bool IsDecalAlive(std::uint64_t) const
    {
        return false;
    }

    // Decal phase P3: the mean amount of a channel within a sphere, and adding to it (until phase P4: nothing to read or write).
    virtual float ReadAccumulation(const float (&)[3], float, AccumulationChannel) const
    {
        return 0.0f;
    }

    virtual bool WriteAccumulation(const float (&)[3], float, AccumulationChannel, float)
    {
        return false;
    }

    virtual std::string GetName(std::uint32_t slot) const = 0;
    virtual bool GetPosition(std::uint32_t slot, float (&position)[3]) const = 0;

    // AS.6A Character Controller requests. The defaults describe an object without one.
    // Move and Jump only record a request for the runtime; they never move anything directly.
    virtual bool HasCharacterController(std::uint32_t) const
    {
        return false;
    }

    virtual bool MoveCharacter(std::uint32_t, const float (&)[3], std::string& error)
    {
        error = "The object has no Character Controller.";
        return false;
    }

    virtual bool JumpCharacter(std::uint32_t, std::string& error)
    {
        error = "The object has no Character Controller.";
        return false;
    }

    virtual bool IsCharacterGrounded(std::uint32_t) const
    {
        return false;
    }

    // AS.6B controller facing (radians about world +Y). Setting it is immediate and runtime-only.
    virtual bool GetCharacterYaw(std::uint32_t, float&) const
    {
        return false;
    }

    virtual bool SetCharacterYaw(std::uint32_t, float, std::string& error)
    {
        error = "The object has no Character Controller.";
        return false;
    }

    // AS.6B hierarchy and runtime transforms. FindChild returns a new slot for a direct child.
    virtual bool FindChild(std::uint32_t, std::string_view, std::uint32_t&)
    {
        return false;
    }

    virtual bool GetLocalRotation(std::uint32_t, float (&)[3]) const
    {
        return false;
    }

    virtual bool SetLocalRotation(std::uint32_t, const float (&)[3], std::string& error)
    {
        error = "The object cannot be rotated at runtime.";
        return false;
    }

    virtual bool GetForward(std::uint32_t, float (&)[3]) const
    {
        return false;
    }

    // Audio.2C: the object's persistent scene ID, the key gameplay audio uses; empty when the slot is not valid.
    virtual std::string GetObjectKey(std::uint32_t) const
    {
        return {};
    }

    // AS.7 rigid bodies (Dynamic or Kinematic, during the Play session). The defaults describe an object without one.
    // Setting a velocity is applied by physics from its next fixed step; queries read the last completed step.
    virtual bool HasRigidBody(std::uint32_t) const
    {
        return false;
    }

    virtual bool GetRigidBodyVelocity(std::uint32_t, float (&)[3]) const
    {
        return false;
    }

    virtual bool SetRigidBodyVelocity(std::uint32_t, const float (&)[3], std::string& error)
    {
        error = "The object has no Dynamic or Kinematic rigid body.";
        return false;
    }

    virtual bool IsRigidBodyTouching(std::uint32_t, std::uint32_t) const
    {
        return false;
    }

    // AS.7 Scene::FindObject: the first object in the scene with that exact name (document order), as a new or existing slot.
    virtual bool FindObject(std::string_view, std::uint32_t&)
    {
        return false;
    }
};

// AS.6A keys scripts may query, mirrored by the script enum Key; hosts map them to platform keys.
enum class Key : int
{
    W,
    A,
    S,
    D,
    Space
};

// Gameplay keyboard state for one dispatch. Installed only while callbacks run; without one every
// query answers false (no gameplay focus).
class InputSource
{
public:
    virtual ~InputSource() = default;
    virtual bool IsKeyDown(Key key) const = 0;
    virtual bool WasKeyPressed(Key key) const = 0;

    // AS.6B raw relative mouse motion of this frame in pixels; zero unless the cursor is captured.
    virtual void GetMouseDelta(float (&delta)[2]) const
    {
        delta[0] = 0.0f;
        delta[1] = 0.0f;
    }

    // Records the script's cursor-lock request; the host decides when the lock is granted.
    virtual void SetCursorLocked(bool)
    {
    }
};

// Audio.1C script-visible event handle: plain data copied by value. `session` is the gameplay audio session that
// issued it, so a handle never reaches an instance of another Play session. The default handle is invalid.
struct AudioEventHandle
{
    std::uint64_t session = 0;
    std::uint32_t index = 0;
    std::uint32_t generation = 0;
};

// Audio.1C gameplay audio. Installed only while the gameplay session is running; without one every call fails
// quietly (scripts keep running, events are not played). Implementations validate every handle and value and never
// throw; expected misuse (stale handles) answers false, actionable problems are reported by the implementation.
class AudioService
{
public:
    virtual ~AudioService() = default;

    // `event` is "{guid}" (FMOD Studio's event GUID text) or "event:/path" (needs the strings bank). On success the
    // event is playing and `handle` refers to it.
    virtual bool PlayEvent(std::string_view event, AudioEventHandle& handle) = 0;
    virtual bool IsEventValid(const AudioEventHandle& handle) const = 0;
    // True from Play until the event has stopped (including a fade-out in progress).
    virtual bool IsEventPlaying(const AudioEventHandle& handle) const = 0;
    virtual bool StopEvent(const AudioEventHandle& handle, bool allowFadeOut) = 0;
    virtual bool SetEventParameter(const AudioEventHandle& handle, std::string_view name, float value) = 0;
    virtual bool SetEventVolume(const AudioEventHandle& handle, float volume) = 0;
    // Stops the event (allowing its authored fade-out) and gives it back; the handle becomes invalid at once.
    virtual bool ReleaseEvent(const AudioEventHandle& handle) = 0;

    // Audio.2C positional events. Positions are world-space meters (Engine and FMOD share +X right, +Y up, +Z
    // forward). Whether an event is 3D, loops or attenuates stays as authored in FMOD Studio.
    virtual bool PlayEventAt(std::string_view event, const float (&position)[3], AudioEventHandle& handle) = 0;
    // Places the event; an attached event is detached first (an explicit position wins).
    virtual bool SetEventPosition(const AudioEventHandle& handle, const float (&position)[3]) = 0;
    // The event follows the object's world pose every frame and stops when the object leaves the scene.
    virtual bool AttachEvent(const AudioEventHandle& handle, std::string_view objectKey) = 0;
    // Stops following; the event stays where the object last placed it.
    virtual bool DetachEvent(const AudioEventHandle& handle) = 0;

    // Audio.2C runtime control of an object's authored Audio Source. `objectKey` is GetObjectKey's ID (empty for a
    // stale object). Runtime state lasts for the session only; the authored component never changes.
    virtual bool HasAudioSource(std::string_view objectKey) const = 0;
    // Starts the source's event unless it is already playing (never a second instance) or the source is disabled.
    virtual bool PlayAudioSource(std::string_view objectKey) = 0;
    // Stops the source's event; also cancels a pending autoplay when called during OnStart.
    virtual bool StopAudioSource(std::string_view objectKey, bool allowFadeOut) = 0;
    virtual bool IsAudioSourcePlaying(std::string_view objectKey) const = 0;
    // Disabling stops a playing source (allowing its fade-out) and makes Play and autoplay ignore it.
    virtual bool SetAudioSourceEnabled(std::string_view objectKey, bool enabled) = 0;
    virtual bool IsAudioSourceEnabled(std::string_view objectKey) const = 0;

    // Session-scoped mixer changes: the session restores every value it changed when gameplay stops.
    virtual bool SetGlobalParameter(std::string_view name, float value) = 0;
    virtual bool SetBusVolume(std::string_view bus, float volume) = 0;
    virtual bool SetVCAVolume(std::string_view vca, float volume) = 0;
};

// Atmosphere and weather S-20: the weather scripts read and steer. Installed by the gameplay session; without one the reads return
// a calm default (WeatherReading's values) and the commands answer false.
struct WeatherReading
{
    // Near the ground at the position: air temperature (C), relative humidity (0-1), pressure (hPa), rain and snow (mm/h of water),
    // the 10 m wind (world m/s, y 0) and its gusts (m/s), the cloud cover overhead (0-1), the visibility in fog (m; 0: no fog), how
    // wet the ground is and how much snow covers it (0-1), how likely lightning is (0-1), the convective energy (J/kg) and the
    // boundary layer's depth (m).
    float temperatureC = 15.0f;
    float relativeHumidity = 0.6f;
    float pressureHpa = 1013.25f;
    float rainMmPerHour = 0.0f;
    float snowMmPerHour = 0.0f;
    float wind[3] = {0.0f, 0.0f, 0.0f};
    float gustMetersPerSecond = 0.0f;
    float cloudCover = 0.0f;
    float fogVisibilityMeters = 0.0f;
    float wetness = 0.0f;
    float snowCover = 0.0f;
    float lightning = 0.0f;
    float capeJoulesPerKilogram = 0.0f;
    float boundaryLayerHeightMeters = 1000.0f;
};

// A5: a steering entry or a volume a script starts or places (DESIGN.md §7; validated as the scene's Weather block would be).
struct WeatherSteerRequest
{
    std::string name;
    std::string profile;
    float center[3] = {0.0f, 0.0f, 0.0f};
    float radiusMeters = 50000.0f;
    float startHours = 0.0f;
    float peakHours = 1.0f;
    float endHours = 24.0f;
    float strength = 0.5f;
};

struct WeatherVolumeRequest
{
    std::string name;
    // Force: the profile's layers replace the sky here (empty: clear); Nudge: heat (W/m^2), moisture (mm/day) and lift (m/s).
    bool force = true;
    std::string profile;
    float center[3] = {0.0f, 0.0f, 0.0f};
    float halfExtents[3] = {5000.0f, 5000.0f, 5000.0f};
    float falloffMeters = 2000.0f;
    float strength = 1.0f;
    float heatWattsPerSquareMeter = 0.0f;
    float moistureMillimetersPerDay = 0.0f;
    float liftMetersPerSecond = 0.0f;
};

class WeatherService
{
public:
    virtual ~WeatherService() = default;

    // The weather at a world position (metres). False without weather (the reading keeps its defaults).
    virtual bool Sample(const float (&position)[3], WeatherReading& reading) const = 0;
    // Pinned weather: moves to a Weather Profile's layers over `seconds` of weather time.
    virtual bool TransitionTo(std::string_view profile, float seconds) = 0;
    // The weather clock's speed (0 pauses, at most WeatherSettings::MaximumTimeScale) for the rest of the session.
    virtual bool SetTimeScale(float scale) = 0;
    virtual float GetTimeScale() const = 0;
    // Weather time since the weather started (seconds).
    virtual double GetTimeSeconds() const = 0;
    // A5: simulated weather, or a pinned profile, crossfading over `seconds` of weather time.
    virtual bool SwitchMode(bool simulated, std::string_view profile, float seconds) = 0;
    // Climate inputs for the running simulation: sea-surface anomaly (K), air temperature offset (K), humidity scale.
    virtual bool SetClimate(float seaSurfaceAnomalyK, float temperatureOffsetK, float humidityScale) = 0;
    virtual bool Steer(const WeatherSteerRequest& request) = 0;
    virtual bool StopSteering(std::string_view name) = 0;
    virtual bool SetVolume(const WeatherVolumeRequest& request) = 0;
    virtual bool RemoveVolume(std::string_view name) = 0;
    // Moves the weather clock forward (hours, at most 30 days).
    virtual bool Skip(float hours) = 0;
    // Stops the weather clock and starts it again at the time scale it had.
    virtual bool Pause() = 0;
    virtual bool Resume() = 0;
};

// What a script sees of a Local Level's loading (World::LevelState).
enum class LevelStateName
{
    Unloaded,
    // Loading, waiting to appear or leaving.
    Changing,
    // In the World and visible, its physics and scripts at rest.
    Loaded,
    Active
};

// What happened to a Local Level (World::LevelEvent, EAScript::OnLevelEvent).
enum class LevelEventName
{
    Loading,
    Loaded,
    Activated,
    Deactivating,
    Unloading,
    Unloaded,
    Failed,
    // A streaming source reached the level before it was active.
    Stalled
};

// Two objects touching or ceasing to (EAScript::OnContactBegin, OnContactEnd, OnTriggerEnter, OnTriggerExit).
enum class TouchEventName
{
    ContactBegin,
    ContactEnd,
    TriggerEnter,
    TriggerExit
};

// Level streaming for scripts (namespace World): levels by asset id or name. Requests are handles; 0 is none. Absent (or an ordinary
// scene): every call answers "nothing" (0, Unloaded, false, complete).
class LevelService
{
public:
    virtual ~LevelService() = default;

    // Keeps a level Loaded or Active until the request is released.
    virtual std::uint64_t RequestLevel(std::string_view level, LevelStateName wanted) = 0;
    // As RequestLevel(Active), and the loading screen shows until the level is active.
    virtual std::uint64_t RequestBlocking(std::string_view level) = 0;
    // Loads what surrounds a position; move there when its progress is 1, then release it.
    virtual std::uint64_t PrepareTeleport(const float (&position)[3]) = 0;
    virtual bool Release(std::uint64_t request) = 0;
    // 0 to 1; a level that cannot load counts as done.
    virtual float GetProgress(std::uint64_t request) const = 0;
    virtual LevelStateName GetLevelState(std::string_view level) const = 0;
    // The level's id; empty when no single level has that name.
    virtual std::string FindLevelID(std::string_view level) const = 0;
    // Decal phase P3: the loaded level whose bounds hold a position (the highest priority where they overlap); empty: none.
    virtual std::string FindLevelAt(const float (&)[3]) const
    {
        return {};
    }
    // `objectKey`: ObjectResolver::GetObjectKey.
    virtual bool SetSourceEnabled(const std::string& objectKey, bool enabled) = 0;
};

using SaveValue = std::variant<bool, std::int64_t, float, std::string, std::array<float, 3>>;

// Matter MP6 (design 12.4): a burst of particles a script asks for (namespace Matter): of a substance (asset:<uuid> of a .substance)
// or as an emitter emits (`emitterKey`, its object key), at a world position, `count` particles at up to `speed` m/s within `spread`
// degrees of up (a substance burst; an emitter burst uses the emitter's own).
struct MatterBurstRequest
{
    std::string substance;
    std::string emitterKey;
    float position[3] = {0.0f, 0.0f, 0.0f};
    std::uint32_t count = 0;
    float speed = 1.0f;
    float spreadDegrees = 180.0f;
};

// Matter's controls for scripts (namespace Matter). Bursts and emissions happen at the next frame, in the volume containing the place;
// none outside every volume. Absent (Matter off): every call answers "nothing" (false, 0).
class MatterService
{
public:
    virtual ~MatterService() = default;

    virtual bool SpawnBurst(const MatterBurstRequest& request) = 0;
    // An emitter's rate (particles a second) for the rest of the session.
    virtual bool SetEmitterRate(const std::string& objectKey, float rate) = 0;
    // A volume on or off for the rest of the session (off: its particles go; its emitters emit nothing).
    virtual bool SetVolumeEnabled(const std::string& objectKey, bool enabled) = 0;
    // The water system's interface (MatterReference::ImpactSpray): spray parcels thrown up where a body hits water at `speed` (m/s)
    // over `area` (m^2). Gives the parcels emitted.
    virtual std::uint32_t EmitFromImpact(const float (&position)[3], float speed, float area) = 0;
    // A volume's live particles (the last frame read back; 0 when it is not running).
    virtual std::uint32_t GetVolumeCount(const std::string& objectKey) const = 0;
};

// Saved games for scripts (namespace Save). Variables belong to the game, to a level (loaded or not) or to an object; a "place" names
// one of them while the game runs, 0 is none. Absent: nothing is kept.
class SaveService
{
public:
    virtual ~SaveService() = default;

    virtual std::uint32_t GamePlace() = 0;
    // By asset id or name; empty: the World itself.
    virtual std::uint32_t LevelPlace(std::string_view level) = 0;
    // `reference`: ObjectResolver::GetReference.
    virtual std::uint32_t ObjectPlace(const std::string& reference) = 0;
    virtual bool Set(std::uint32_t place, std::string_view name, SaveValue value) = 0;
    virtual std::optional<SaveValue> Get(std::uint32_t place, std::string_view name) = 0;
    virtual bool Remove(std::uint32_t place, std::string_view name) = 0;

    // Between frames, a little later. False when one is under way already or the slot's name is not allowed.
    virtual bool Write(std::string_view slot) = 0;
    virtual bool Load(std::string_view slot) = 0;
    virtual bool Exists(std::string_view slot) const = 0;
    virtual bool Delete(std::string_view slot) = 0;
    virtual bool IsBusy() const = 0;
    // Whether the last Write or Load worked.
    virtual bool Succeeded() const = 0;
};

// Indices into one host's built modules and created instances.
using ModuleID = std::size_t;
using InstanceID = std::size_t;

enum class Lifecycle
{
    Start,
    Stop,
    // Hot reload: runs on each migrated instance after its module was rebuilt (EAScript's default is empty).
    Reload
};

// Hot reload (Editor Play): what one ReloadModule call did.
struct ReloadReport
{
    // The rebuilt closure has the same revision as the running one: nothing was replaced.
    bool unchanged = false;
    // The live instances that now run the new code, in instance order.
    std::vector<InstanceID> instances;
    // One line per member that could not keep its value ("Player.pitch: type changed float -> int, reset").
    std::vector<std::string> notes;
    double milliseconds = 0.0;
};

class ScriptHost;

// Builds one module of the host from current sources (ScriptHost::BuildSources/BuildSnapshot) and returns its result.
using ModuleBuilder = std::function<Result(ScriptHost& host, ModuleID& built)>;

// Construct, use and destroy on one owning thread. No VM/context pointers escape this API.
// Every built module includes the engine section defining the EAScript base class.
class ScriptHost final
{
public:
    ScriptHost();
    ~ScriptHost();
    ScriptHost(const ScriptHost&) = delete;
    ScriptHost& operator=(const ScriptHost&) = delete;

    Result Initialize();
    Result Shutdown();
    Result Compile(std::string_view section, std::string_view source);
    // Nonexecuting validation only: does not install an executable module.
    Result ValidateSources(std::string_view rootSection, const SourceReader& reader, SourceLimits limits = {});
    Result ValidateSnapshot(const SourceSnapshot& snapshot, SourceLimits limits = {});
    // AS.2 permits only a global void function with no arguments, executed synchronously.
    Result Execute(std::string_view declaration, ExecutionLimits limits = {});

    // AS.5: validates and keeps one EAScript module for a source closure in a single compile.
    // Runs no script code; global variables stay forbidden, so modules hold no state.
    Result BuildSources(std::string_view rootSection, const SourceReader& reader, ModuleID& module,
        SourceLimits limits = {});
    // Same for a memory snapshot (packaged games): include policy and revision are rechecked.
    Result BuildSnapshot(const SourceSnapshot& snapshot, ModuleID& module, SourceLimits limits = {});
    // Constructs one instance of an eligible class of a built module (its constructor runs under
    // the limits) and binds its owner handle to the resolver slot.
    Result CreateInstance(ModuleID module, std::string_view className, std::uint32_t ownerSlot,
        InstanceID& instance, ExecutionLimits limits = {});
    // Runs one optional lifecycle callback; a class without an override runs EAScript's empty one.
    Result Invoke(InstanceID instance, Lifecycle callback, ExecutionLimits limits = {});
    // AS.6A: runs OnUpdate(float deltaTime) under the same limits and fault reporting.
    Result Update(InstanceID instance, float deltaTime, ExecutionLimits limits = {});
    // ECS phase 7 (7c): destroys one instance (a destroyed spawned entity's script); its id is never reused and every later
    // call with it is an InvalidRequest. Runs no script code.
    Result ReleaseInstance(InstanceID instance);
    // Hot reload: rebuilds `module` through `build` in this host's engine. Only when the new closure compiles and every live
    // instance's class is still an instantiable EAScript class, each live instance is replaced by a new one: the new default
    // constructor runs (new members get their initializers), then every member whose name and type are unchanged takes the
    // old value (script objects and handles between them included; the owner binding is a member too). Module and instance
    // ids stay the same. Any failure leaves the running module and instances exactly as they were. Runs no lifecycle callback;
    // call Invoke(Lifecycle::Reload) afterwards. Must not be called while script code runs.
    Result ReloadModule(ModuleID module, const ModuleBuilder& build, ReloadReport& report, ExecutionLimits limits = {});
    // The source closure a built module was compiled from (null for an unknown id).
    std::shared_ptr<const SourceSnapshot> GetModuleSnapshot(ModuleID module) const;
    // Developer tooling: the registered script API plus EAScript, written as as.predefined declarations for the
    // AngelScript Language Server. Compiles EAScript in a private module to reflect it; runs no script code and
    // leaves built modules and instances untouched.
    Result DescribeApi(std::string& declarations);
    void SetObjectResolver(ObjectResolver* resolver) noexcept;
    void SetInputSource(InputSource* input) noexcept;
    // Audio.1C: the gameplay audio session; scripts reach it only while their code executes.
    void SetAudioService(AudioService* audio) noexcept;
    // Atmosphere S-20: the weather (namespace Weather in scripts); scripts reach it only while their code executes.
    void SetWeatherService(WeatherService* weather) noexcept;
    // Level streaming (namespace World in scripts); scripts reach it only while their code executes.
    void SetLevelService(LevelService* levels) noexcept;
    void SetSaveService(SaveService* saves) noexcept;
    // Matter MP6 (namespace Matter in scripts); scripts reach it only while their code executes.
    void SetMatterService(MatterService* matter) noexcept;
    // Calls the instance's touch callback. `other` is none when that object is already gone: the script gets an invalid handle.
    Result DeliverTouch(InstanceID instance, TouchEventName event, std::optional<std::uint32_t> other, ExecutionLimits limits = {});
    // Calls the instance's OnLevelEvent (EAScript's default does nothing).
    Result DeliverLevelEvent(InstanceID instance, LevelEventName event, const std::string& level, ExecutionLimits limits = {});
    // Matter MP6 (design 12.4): calls the instance's OnMatterImpact for a hard particle impact (a hero: a few frames late) at a world
    // position, its energy (joules) and kind ("Drops", "Hot", "Grains", "Ice").
    Result DeliverMatterImpact(InstanceID instance, const float (&position)[3], float energy, const std::string& kind,
        ExecutionLimits limits = {});

private:
    friend class ScriptHostVerification;
    // `arguments` sets them on the script context (opaque here).
    Result Deliver(InstanceID instance, const char* declaration, const std::function<bool(void*)>& arguments, ExecutionLimits limits);
    Result InitializeWithLogDeclaration(const char* declaration);
    Result BuildClosure(std::string_view rootSection, const SourceReader& reader, SourceLimits limits, ModuleID* keep);
    Result BuildSnapshotClosure(const SourceSnapshot& snapshot, SourceLimits limits, ModuleID* keep);
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
}
