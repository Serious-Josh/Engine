#pragma once

#include "Ecs/Entity.h"
#include <map>

class FileSceneAssetCatalog;
#include "Ecs/EntityRef.h"
#include "Engine/AcousticGeometry.h"
#include "Engine/GameAudioSession.h"
#include "assets/AcousticMaterial.h"
#include "assets/BakedPathingAsset.h"
#include "assets/BakedReflectionsAsset.h"
#include "assets/ProbeBatchAsset.h"
#include "assets/ImportedMesh.h"
#include "Engine/PhysicsSimulationController.h"
#include "Scene/RenderView.h"
#include "Scene/SaveGame.h"
#include "Scripting/ScriptHost.h"
#include "assets/AssetID.h"

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class Input;

// Gameplay lifecycle shared by Editor Play and the packaged runtime (AS.4). Hosts own the
// window, presentation surface and failure policy; gameplay state changes only through here.
// The runtime scene is the authored scene's runtime instance: physics simulates a captured
// copy of the document and presents poses through a lease that Stop clears, so the authored
// document and Editor history never observe gameplay. AS.5 script instances live here too.
class Mesh;

class GameRuntime
{
public:
    struct Frame
    {
        double deltaSeconds = 0.0;
        // Gameplay input for this frame; null while gameplay does not own input (Editor
        // viewport unfocused or ImGui capturing the keyboard). Scripts read it during OnUpdate.
        const Input* input = nullptr;
        // The host granted the cursor lock this frame: raw mouse motion reaches scripts only then.
        bool cursorCaptured = false;
        // What spawned objects take their meshes and materials from; null: nothing drawn can be spawned.
        FileSceneAssetCatalog* catalog = nullptr;
    };

    // Compiles one Script asset into a module of the session's host: project files in the
    // Editor, the cooked source snapshot in packaged games. Everything after it is shared.
    using ScriptModuleSource = std::function<Scripting::Result(Scripting::ScriptHost&, const AssetID&,
        Scripting::ModuleID&)>;

    // Borrows the Engine's only simulation controller, so Game Play and the Editor's Physics
    // Simulation tool can never drive the scene at the same time.
    explicit GameRuntime(PhysicsSimulationController& physics) : m_physics(physics) {}
    GameRuntime(const GameRuntime&) = delete;
    GameRuntime& operator=(const GameRuntime&) = delete;

    // Audio.1C: the process's AudioSystem, borrowed by every gameplay audio session. Set once by the host; null
    // (or audio not running) leaves scripts' audio calls as quiet no-ops.
    void SetAudioSystem(Audio::AudioSystem* audio) noexcept { m_audio.SetAudioSystem(audio); }

    // M4: what a Play needs to build its acoustic scene. Set by the host before Start; both may be empty (no acoustics).
    struct AcousticAssets
    {
        std::function<const ImportedMesh*(const Mesh&)> meshGeometry;
        // Packaged games: geometry by the object's mesh reference, because a cooked mesh's CPU copy is not kept with its GPU resources.
        std::function<const ImportedMesh*(const std::string& meshReference)> meshGeometryByReference;
        std::function<std::optional<AcousticMaterialData>(const std::string& reference, std::string* error)> material;
        // M7: a volume's stored probes.
        std::function<std::optional<ProbeBatchAssets::Data>(const std::string& reference, std::string* error)> probeBatch;
        // M8.4: a volume's baked reflections, as resolved and decoded. Unset (packaged games until M8.6): baked reverb is unavailable.
        std::function<BakedReflectionsAssets::Resolution(const std::string& reference)> bakedReflections;
        // M9.5: a volume's baked pathing, as resolved and decoded. Unset (packaged games until M9.7): pathing is unavailable.
        std::function<BakedPathingAssets::Resolution(const std::string& reference)> bakedPathing;
    };

    void SetAcousticAssets(AcousticAssets assets) { m_acousticAssets = std::move(assets); }
    // Atmosphere S-20: the weather scripts read and steer (the Engine's); null: none.
    void SetWeatherService(Scripting::WeatherService* weather) noexcept { m_weatherService = weather; }
    void SetLevelService(Scripting::LevelService* levels) noexcept { m_levelService = levels; }
    void SetSaveService(Scripting::SaveService* saves) noexcept { m_saveService = saves; }
    // Matter MP6 (design 12.4): namespace Matter, and hard particle impacts for every started script whose level is active.
    void SetMatterService(Scripting::MatterService* matter) noexcept { m_matterService = matter; }
    void DeliverMatterImpact(FileSceneRuntime& runtime, const float (&position)[3], float energy, const std::string& kind);
    // Tells every started script whose level is active.
    void DeliverLevelEvent(FileSceneRuntime& runtime, Scripting::LevelEventName event, const std::string& level);
    const GameAudioSession& GetAudioSession() const noexcept { return m_audio; }

    // Admits the Main Camera (when required), compiles and validates every enabled Script
    // component, starts physics, constructs one instance per scripted object and runs OnStart.
    // Any failure before OnStart leaves nothing running. Legacy archives without Camera
    // components pass requireMainCamera = false.
    bool Start(FileSceneRuntime& runtime, Renderer& renderer, bool requireMainCamera,
        std::uint32_t viewWidth, std::uint32_t viewHeight, std::string& error,
        const ScriptModuleSource& scripts = {});
    // One gameplay frame: OnUpdate for every started script, their Character Controller requests
    // submitted for exactly the fixed steps this frame runs, then physics and presentation.
    bool Update(FileSceneRuntime& runtime, Renderer& renderer, const Frame& frame, std::string& error);
    // The active gameplay camera, resolved every frame from accepted poses; nullopt keeps the
    // host's default view (legacy archives only).
    bool ResolveView(const FileSceneRuntime& runtime, std::uint32_t width, std::uint32_t height,
        std::optional<RenderView>& view, std::string& error) const;
    // Runs OnStop for every successfully started instance, destroys all script state, then
    // discards physics. Returns false while presentation cleanup still needs a retry; the host
    // repeats the controller's Stop at later boundaries.
    bool Stop(FileSceneRuntime& runtime, Renderer& renderer);

    // False as soon as the controller session it started ends, whoever stopped it.
    bool IsActive() const noexcept
    {
        return m_running && m_physicsSession != 0 && m_physics.GetSessionGeneration() == m_physicsSession;
    }

    // Started and not yet stopped: script instances may still be awaiting OnStop.
    bool IsRunning() const noexcept { return m_running; }
    // AS.6B: a script asked for the cursor lock (Input::SetCursorLocked); hosts grant it only
    // while gameplay has focus and release it themselves on Home, focus loss and Stop.
    bool WantsCursorLock() const noexcept { return m_running && m_cursorLockRequested; }
    // First runtime script error (constructor excluded) of the current session; empty if none.
    const std::string& GetScriptFault() const noexcept { return m_scriptFault; }

    // Hot reload (Editor Play, between frames). Rebuilds every module of the session whose source closure contains one of
    // `changedSections` (Content/Scripts/... names; every module when empty) from the current sources, moves its running
    // instances to the new code with their members (Scripting::ScriptHost::ReloadModule), resumes instances that faulted in
    // OnUpdate and runs OnReload on each moved, started instance. A script that fails to compile, or whose running class
    // is gone, keeps its old code. Never called during script dispatch.
    struct ScriptReloadOutcome
    {
        std::size_t reloaded = 0;
        std::size_t instances = 0;
        // One line per reloaded script and per member reset; one per script that kept its old code or OnReload fault.
        // All already logged.
        std::vector<std::string> messages;
        std::vector<std::string> failures;
    };
    ScriptReloadOutcome ReloadScripts(FileSceneRuntime& runtime, const std::vector<std::string>& changedSections);
    std::size_t GetScriptInstanceCount() const noexcept { return m_scriptInstances.size(); }
    // Diagnostics (Play determinism dumps): the script instances in their start order, as "slot label started".
    std::vector<std::string> DescribeScriptInstances() const
    {
        std::vector<std::string> lines;

        for(const ScriptInstance& instance : m_scriptInstances)
        {
            lines.push_back(std::to_string(instance.slot) + " " + instance.label + " " + (instance.started ? "started" : "pending"));
        }

        return lines;
    }

    // ECS phase 7 (7c): gameplay-only entities spawned during Play, through runtime and harness code only (scripts have no Spawn
    // API). A spawned entity is a registry entity with a generated GUID, an owner level, a world transform, its physics
    // registration and its script instance, and no render slot: it is not drawn, and scripts never find it (FindObject,
    // FindChild); its own script's owner handle resolves to it. Stop destroys every spawned entity.
    struct SpawnRequest
    {
        // The owning level: 0 for a standalone scene or the World, 1 + n for a World's Local Level n.
        std::uint32_t levelIndex = 0;
        std::string name;
        // World transform of the root entity at spawn (spawned entities are roots).
        Transform transform;
        std::optional<Physics::PhysicsComponent> physics;
        std::optional<Physics::TriggerColliderComponent> triggerCollider;
        std::optional<Physics::CharacterControllerComponent> characterController;
        std::optional<ScriptComponent> script;
        std::optional<LightComponent> light;
        // ECS phase 8 (8j): the entity presents in a runtime render slot (an inert root following its world: drawn meshes are
        // phase 9's, with publication during Play). Needs the renderer passed to SpawnEntities.
        bool holdsSlot = false;
        // ECS phase 9 (9c-4, 9c-5): a drawn spawn (holdsSlot only): its mesh and materials, as an authored object's MeshRenderer.
        // The slot is presented pending (its materials bound; no mesh) and drawn once the Engine's spawn residency publishes the
        // mesh, importing it when it is not resident. Materials must be registered; one not admitted yet is admitted during
        // Play first (the slot stays inert until then). Needs the catalog passed to SpawnEntities.
        std::string meshReference;
        std::string materialReference;
        std::map<std::string, std::string> materialSlotBindings;
        // What the game remembers of it once its level unloads.
        std::optional<SaveStateComponent> saveState;
        // One coming back: the id it had, and how it was.
        std::string guid;
        std::optional<SaveGames::ObjectRecord> state;
    };
    // Validate-then-commit between frames: physics registration (ScenePhysicsSession::AddObjects), the entities, then the
    // script instances (constructors); any failure leaves nothing spawned. OnStart then runs for each new instance (a fault is a
    // script fault, as at Start). `spawned` receives the entities in request order.
    bool SpawnEntities(FileSceneRuntime& runtime, std::span<const SpawnRequest> requests, std::vector<Ecs::Entity>& spawned,
        std::string& error, Renderer* renderer = nullptr, FileSceneAssetCatalog* catalog = nullptr);
    // OnStop for each started script, the instances released, the physics objects removed (their contacts and overlaps end:
    // End and Exit events, published with the next step), then the entities destroyed. Only spawned entities can be destroyed.
    bool DestroyEntities(FileSceneRuntime& runtime, std::span<const Ecs::Entity> entities, std::string& error,
        Renderer* renderer = nullptr);
    // A level leaves: what was spawned into it leaves first.
    bool DestroyLevelSpawns(FileSceneRuntime& runtime, std::uint32_t levelIndex, Renderer& renderer, std::string& error);
    std::size_t GetSpawnedEntityCount() const noexcept { return m_spawned.size(); }
    // 8j: the free render slots Game Play start keeps for slot-holding spawns.
    static constexpr std::size_t RuntimeSlotReserve = 64;

    // ECS phase 8 (8d, 19.7): the EntityRef availability events drained at the start of this frame's Update, oldest first (the
    // script layer, W8a, consumes them; nothing is delivered from inside a structural change).
    const std::vector<Ecs::AvailabilityEvent>& GetAvailabilityEvents() const noexcept { return m_availabilityEvents; }
    // The id a spawned entity has in physics, events and audio (empty for an entity that is not spawned).
    std::string GetSpawnedEntityID(Ecs::Entity entity) const;

    // ECS phase 7 (7d): a World's Local Levels during Play, from runtime and harness code (the Editor still refuses Play for a
    // World, W-07). D4: disabling a level natively disables its entities' bodies, triggers and controllers, spawned ones
    // included (PhysicsSimulationController::SetObjectsEnabled: their contacts and overlaps end, their motion is kept for the
    // enable); D12: its scripts' OnUpdate pauses and resumes with their state, with no OnStop or OnStart. Level 0 (the World, or
    // a standalone scene) cannot be disabled. A spawned entity of a disabled level starts disabled.
    bool SetLevelEnabled(FileSceneRuntime& runtime, std::uint32_t levelIndex, bool enabled, std::string& error);
    // ECS phase 9 (9f): a Local Level committed or unloaded during Play in batches (runtime and harness code; Editor World Play
    // stays refused, W-07). After a commit batch the objects are registered with physics disabled (presented) and their scripts
    // constructed with OnStart deferred: nothing of a partial level steps or ticks; the level's activation (SetLevelEnabled, at its
    // reveal) enables the bodies and starts the scripts. Before an unload batch deletes objects, their scripts get OnStop and are
    // released and their bodies removed; after it the presentation association follows the scene. EntityRefs to the removed
    // entities resolve empty (one warning per unload).
    bool OnLevelObjectsInserted(FileSceneRuntime& runtime, Renderer& renderer, std::uint32_t levelIndex,
        std::span<const SceneStructureDelta::PlacedObject> placed, std::string& error);
    bool OnLevelObjectsRemoving(FileSceneRuntime& runtime, std::span<const std::string> objectIDs, std::string& error);
    bool OnLevelObjectsRemoved(FileSceneRuntime& runtime, Renderer& renderer, std::span<const std::string> objectIDs, std::string& error);
    // ECS phase 8 (8a): the activity flag lives in the runtime's level table.
    // D5: the World's own dynamic bodies and characters for which `held` is true stop where they are, and go on with their motion
    // once it is not (the ground under them belongs to a level that is not active). Only changes cost physics work.
    // Stands still although its script runs: the level under it is not there yet, or it goes on with the next step.
    bool IsWaiting(const std::string& objectID) const
    {
        return m_frozenBodies.contains(objectID) || m_physics.IsEnablePending(objectID);
    }
    void FreezeWorldBodies(FileSceneRuntime& runtime, const std::function<bool(const Vector3&)>& held);
    // Writes one warning per Local Level when a body of it is farther outside its bounds than it should be. The body stays the level's and
    // leaves with it, so bounds that are too tight would make it vanish in view.
    void WarnBodiesOutsideLevels(FileSceneRuntime& runtime, const std::function<bool(std::uint32_t level, const Vector3&)>& outside);

    // Save state (GameRuntimeSaves.cpp). The game remembers each Local Level that leaves the simulation: what moved, changed, was
    // destroyed or spawned. The level is so again when it comes back, before it is active. Starts empty at every Start, or as the
    // saved game given to SetNextSave.
    void SetNextSave(SaveGames::Data data)
    {
        m_nextSave = std::move(data);
    }

    // Records what is loaded and returns everything the game remembers. Between frames only.
    const SaveGames::Data& CaptureSave(FileSceneRuntime& runtime);
    // `leaving`: the level is about to unload, else it goes on.
    void RecordLevel(FileSceneRuntime& runtime, std::uint32_t levelIndex, bool leaving);
    // What a saved game of this scene names.
    static std::string GetSaveScene(const FileSceneRuntime& runtime)
    {
        return SaveLevelID(runtime, 0);
    }
    // Brings back a few of the objects that were spawned into a level before it unloaded, as many as fit in `budget`. True while
    // more are to come: the level is not to be shown or activated yet.
    bool RestoreLevelSpawns(FileSceneRuntime& runtime, Renderer& renderer, FileSceneAssetCatalog* catalog, std::uint32_t levelIndex,
        std::chrono::microseconds budget = std::chrono::microseconds(500));
    // The variables scripts keep with the game, with a level (by id, loaded or not; empty for the World), or with an
    // object (its reference). Null where there is no such thing, or none yet and not `create`.
    SaveGames::Variables& GameVariables() noexcept
    {
        return m_saveData.game;
    }

    SaveGames::Variables* LevelVariables(const FileSceneRuntime& runtime, const std::string& levelID, bool create);
    SaveGames::Variables* ObjectVariables(FileSceneRuntime& runtime, std::string_view reference, bool create);

    static bool IsLevelEnabled(const FileSceneRuntime& runtime, std::uint32_t levelIndex)
    {
        return runtime.GetLevelTable().IsActive(levelIndex);
    }
    // Levels the next Start begins disabled (consumed by it): their bodies are disabled before the first step, and their
    // scripts' OnStart waits for the level's first enable (a level that is not yet active has not started).
    void SetInitiallyDisabledLevels(std::set<std::uint32_t> levels) { m_initiallyDisabledLevels = std::move(levels); }

private:
#if defined(ENGINE_HAS_VERIFICATION)
    friend class GamePlayGPUVerification;
#endif
    // Owner handles of one session resolve through this table: slot -> persistent object ID of
    // the runtime scene the session started on. No pointer is retained beyond a dispatch.
    // AS.6A per-object Character Controller requests of the current frame. Movement is held for
    // every fixed step the frame runs, then cleared; a jump waits for the next frame that runs one.
    struct CharacterRequest
    {
        Vector3 velocity;
        bool moving = false;
        bool jump = false;
    };

    class ObjectTable final : public Scripting::ObjectResolver
    {
    public:
        GameRuntime* owner = nullptr;
        FileSceneRuntime* runtime = nullptr;
        std::uint64_t runtimeIdentity = 0;
        std::vector<std::string> objectIDs;
        std::vector<CharacterRequest> requests;

        bool IsValid(std::uint32_t slot) const override;
        std::string GetName(std::uint32_t slot) const override;
        bool GetPosition(std::uint32_t slot, float (&position)[3]) const override;
        bool HasCharacterController(std::uint32_t slot) const override;
        bool MoveCharacter(std::uint32_t slot, const float (&velocity)[3], std::string& error) override;
        bool JumpCharacter(std::uint32_t slot, std::string& error) override;
        bool IsCharacterGrounded(std::uint32_t slot) const override;
        bool GetCharacterYaw(std::uint32_t slot, float& yaw) const override;
        bool SetCharacterYaw(std::uint32_t slot, float yaw, std::string& error) override;
        bool FindChild(std::uint32_t slot, std::string_view name, std::uint32_t& child) override;
        bool GetLocalRotation(std::uint32_t slot, float (&rotation)[3]) const override;
        bool SetLocalRotation(std::uint32_t slot, const float (&rotation)[3], std::string& error) override;
        bool GetForward(std::uint32_t slot, float (&forward)[3]) const override;
        std::string GetObjectKey(std::uint32_t slot) const override;
        bool HasRigidBody(std::uint32_t slot) const override;
        bool GetRigidBodyVelocity(std::uint32_t slot, float (&velocity)[3]) const override;
        bool SetRigidBodyVelocity(std::uint32_t slot, const float (&velocity)[3], std::string& error) override;
        bool IsRigidBodyTouching(std::uint32_t slot, std::uint32_t other) const override;
        bool FindObject(std::string_view name, std::uint32_t& slot) override;
        std::uint32_t GenerationOf(std::uint32_t slot) const override;
        std::string GetReference(std::uint32_t slot) const override;
        bool ResolveReference(std::string_view reference, std::uint32_t& slot) override;
        std::uint64_t Spawn(std::uint32_t original, const float (&position)[3], const std::string& levelID) override;
        bool GetSpawned(std::uint64_t request, std::uint32_t& slot) override;
        bool Destroy(std::uint32_t slot) override;
        std::uint64_t SpawnDecal(const Scripting::DecalSpawnRequest& request, const std::string& levelID) override;
        bool FadeDecal(std::uint64_t decal, float seconds) override;
        bool IsDecalAlive(std::uint64_t decal) const override;
        float ReadAccumulation(const float (&centre)[3], float radius, Scripting::AccumulationChannel channel) const override;
        bool WriteAccumulation(const float (&centre)[3], float radius, Scripting::AccumulationChannel channel,
            float amount) override;

        // What scripts asked for this frame; done at the next frame's start.
        std::vector<std::pair<std::uint64_t, SpawnRequest>> spawnQueue;
        // Spawned and authored.
        std::vector<Ecs::Entity> destroyQueue;
        std::map<std::uint64_t, Ecs::Entity> spawnResults;
        std::uint64_t nextSpawn = 1;
        // 7c: the presented world of the slot's object: its render object's, or a spawned entity's WorldTransform.
        std::optional<Matrix4> PresentedWorld(std::uint32_t slot) const;
        bool IsValidGeneration(std::uint32_t slot, std::uint32_t generation) const override;

        // ECS phase 7 (7b): slots are the entity indices of the runtime's registry and handles carry the entity's generation;
        // objects are read from components.
        std::uint64_t registryGeneration = 0;
        // Entity mode: makes `slot` a usable slot (its id cached, its request entry present).
        bool Ensure(Ecs::Entity entity);

    private:
        // Entity mode: the alive entity at the slot (NullEntity when destroyed or the registry was rebuilt).
        Ecs::Entity EntityOf(std::uint32_t slot) const;
        bool Present(std::uint32_t slot) const;
        std::string NameOf(std::uint32_t slot) const;
        const Physics::PhysicsComponent* PhysicsOf(std::uint32_t slot) const;
        bool HasControllerComponent(std::uint32_t slot) const;
        std::optional<RenderObjectID> RuntimeIndex(std::uint32_t slot) const;
    };

    // Maps the script Key enum to this frame's Input; installed only during OnUpdate.
    class GameplayInput final : public Scripting::InputSource
    {
    public:
        const Input* input = nullptr;
        bool cursorCaptured = false;
        bool* cursorLockRequest = nullptr;

        bool IsKeyDown(Scripting::Key key) const override;
        bool WasKeyPressed(Scripting::Key key) const override;
        void GetMouseDelta(float (&delta)[2]) const override;
        void SetCursorLocked(bool locked) override;
    };

    struct PendingScript
    {
        std::uint32_t slot = 0;
        Scripting::ModuleID module = 0;
        std::string className;
        std::string label;
    };

    struct ScriptInstance
    {
        Scripting::InstanceID instance = 0;
        std::uint32_t slot = 0;
        std::string label;
        bool started = false;
        // Cleared by an OnUpdate fault: the instance gets no further updates (OnStop still runs).
        bool updating = false;
        // 7d: the owning level (D12 pauses its updates), and OnStart waiting for the level's first enable.
        std::uint32_t level = 0;
        bool startDeferred = false;
    };

    bool PrepareScripts(FileSceneRuntime& runtime, const ScriptModuleSource& scripts,
        std::vector<PendingScript>& pending, std::string& error);
    // The built module of a Script component (compiled once per session, shared by every object using its asset), checked for
    // the selected class; `label` names the object in messages.
    bool ResolveScriptModule(const ScriptComponent& script, const std::string& label, const ScriptModuleSource& scripts,
        Scripting::ModuleID& module, std::string& error);
    // Runs a lifecycle callback for m_scriptInstances[first, end) (RunScriptCallbacks: all of them).
    void RunScriptCallbacks(FileSceneRuntime& runtime, Scripting::Lifecycle callback, std::size_t first, std::size_t end);
    // 7c: the spawned entities' published physics poses into their WorldTransform (after each publication).
    void PublishSpawnedPoses(FileSceneRuntime& runtime);
    // 7c: destroys every spawned entity's registry entity (Stop and stale sessions; physics is discarded with its session).
    void ForgetSpawnedEntities(FileSceneRuntime* runtime, std::uint64_t fence, Renderer* renderer) noexcept;
    bool CreateScriptInstances(const std::vector<PendingScript>& pending, std::string& error);
    void RunScriptCallbacks(FileSceneRuntime& runtime, Scripting::Lifecycle callback);
    void RunScriptUpdates(FileSceneRuntime& runtime, const Frame& frame);
    void SubmitCharacterRequests(double elapsedSeconds);
    void ReportScriptFault(const std::string& message);
    // The steps' contact and trigger events, in step order, to the scripts of the objects they name.
    void DeliverTouchEvents(FileSceneRuntime& runtime);
    static GameAudioSession::SceneSource DescribeSource(const FileSceneRuntime& runtime, std::uint32_t level, const std::string& id,
        const std::string& name, const AudioSourceComponent& source);
    // A level's sounds and acoustic surfaces join and leave with its activity. Its surfaces join a few each frame.
    void SetLevelAudio(FileSceneRuntime& runtime, std::uint32_t levelIndex, bool active);
    void AdvanceAcousticJoins(FileSceneRuntime& runtime);
    std::optional<GameAudioSession::AcousticObject> BuildAcousticObject(FileSceneRuntime& runtime, const std::string& id,
        const std::string& name, const std::string& meshReference, const AcousticSettings& settings);
    // Audio.2C: selects and places the listener and gives the audio session the scene's Audio Sources and object
    // poses, before any script code runs.
    void BeginSceneAudio(FileSceneRuntime& runtime);
    void PublishAcousticScene(FileSceneRuntime& runtime);
    // M7 probes, then (M8.4) the baked reverb the listener uses when it asks for baked reflections.
    void LoadProbeVolumes(FileSceneRuntime& runtime, bool listenerBaked);
    // Audio.2A autoplay after OnStart (the listener was selected by BeginSceneAudio).
    void StartSceneAudio(FileSceneRuntime& runtime);
    // Audio.2A: moves the FMOD listener and every object-bound event to the presented world poses of this frame.
    void UpdateSceneAudio(const FileSceneRuntime& runtime, double deltaSeconds);
    // ECS phase 7 (7f): the scene's audio objects (Audio Sources and Listeners) and acoustic objects, from their components in
    // level then document order (ENGINE_ECS_GAMEPLAY=0 or a registry that is not current: the document), with a Debug compare.
    struct AudioObject
    {
        std::string id;
        std::string name;
        const AudioListenerComponent* listener = nullptr;
        const AudioSourceComponent* source = nullptr;
        std::uint32_t level = 0;
    };
    struct AcousticObject
    {
        std::string id;
        std::string name;
        std::string meshReference;
        const AcousticSettings* settings = nullptr;
        std::uint32_t level = 0;
    };
    void CollectAudioObjects(FileSceneRuntime& runtime, std::vector<AudioObject>& objects,
        std::vector<AcousticObject>& acoustics) const;
    static void CollectDocumentAudioObjects(const SceneDocument& document, std::vector<AudioObject>& objects,
        std::vector<AcousticObject>& acoustics);
    // The presented world of an object by its id (audio poses, acoustic transforms): its WorldTransform (a spawned entity's too),
    // or its render object's presented model without the registry; Debug compare against the render object.
    std::optional<Matrix4> PresentedWorldOf(const FileSceneRuntime& runtime, std::string_view objectID) const;
    void ReleaseScripts() noexcept;
    void ProcessScriptSpawns(FileSceneRuntime& runtime, Renderer& renderer, FileSceneAssetCatalog* catalog);

    PhysicsSimulationController& m_physics;
    std::uint64_t m_physicsSession = 0;
    std::uint64_t m_runtimeIdentity = 0;
    bool m_mainCamera = false;
    bool m_running = false;
    bool m_cursorLockRequested = false;
    std::unique_ptr<Scripting::ScriptHost> m_scripts;
    ObjectTable m_objects;
    GameplayInput m_input;
    // Audio.1C: begins before script constructors and OnStart, ends after OnStop (or on any failed Start).
    GameAudioSession m_audio;
    AcousticAssets m_acousticAssets;
    Scripting::WeatherService* m_weatherService = nullptr;
    Scripting::LevelService* m_levelService = nullptr;
    Scripting::SaveService* m_saveService = nullptr;
    Scripting::MatterService* m_matterService = nullptr;
    // Audio.2A: the active Audio Listener's object (first enabled in scene order), or empty for the camera fallback.
    std::string m_listenerObjectID;
    struct AcousticJoin
    {
        std::uint32_t level = 0;
        std::string id;
        std::string name;
        std::string meshReference;
        AcousticSettings settings;
    };
    std::deque<AcousticJoin> m_acousticJoins;
    // Built surfaces by mesh reference and materials, which objects share.
    using AcousticMeshKey = std::pair<std::string, std::map<std::string, std::string>>;
    std::map<AcousticMeshKey, std::shared_ptr<const Audio::AcousticMeshData>> m_acousticMeshes;
    // The surfaces of a level that joins during Play are built on the JobPool, and added once they are there.
    struct AcousticBuild
    {
        JobPool::Handle job;
        struct Result
        {
            std::shared_ptr<const Audio::AcousticMeshData> mesh;
            AcousticGeometry::BuildReport report;
        };
        std::shared_ptr<Result> result;
    };
    std::map<AcousticMeshKey, AcousticBuild> m_acousticBuilds;
    // The session's project acoustic materials as resolved, or why they could not be.
    std::map<std::string, std::pair<std::optional<AcousticMaterialData>, std::string>> m_acousticMaterials;
    // True once the join's surface is built (or cannot be); the first call starts its job.
    bool PrepareAcousticMesh(const AcousticJoin& join);
    void ReportAcousticBuild(const std::string& name, bool built, const AcousticGeometry::BuildReport& report);
    void ClearAcoustics();
    std::vector<ScriptInstance> m_scriptInstances;
    std::string m_scriptFault;
    // 7c: the session's module source and built modules (asset reference -> module, classes), kept for spawned scripts.
    ScriptModuleSource m_scriptSource;
    std::map<std::string, std::pair<Scripting::ModuleID, std::vector<std::string>>> m_scriptModules;
    // 7c: the spawned entities by physics id, with the scale their poses are presented at.
    struct SpawnedEntity
    {
        Ecs::Entity entity;
        Vector3 scale;
        bool physics = false;
        bool light = false;
        // 8j: its runtime render slot, when it holds one.
        std::optional<RenderObjectID> slot;
        // Where it was spawned.
        Transform transform;
        // Its body's last pose: shown while no newer one is published (its level is not active yet, or it just came back).
        std::optional<Physics::Pose> pose;
    };
    std::unordered_map<std::string, SpawnedEntity> m_spawned;
    // 8j: frames since the physics presentation last published.
    std::uint64_t m_pendingPublications = 0;
    std::vector<Ecs::AvailabilityEvent> m_availabilityEvents;
    // 7c: script code is running (lifecycle callbacks and OnUpdate); spawning and destruction wait for the frame boundary.
    bool m_dispatching = false;
    // 7d: the levels the next Start begins disabled (8a: the session's activity is the level table's).
    std::set<std::uint32_t> m_initiallyDisabledLevels;
    std::set<std::string, std::less<>> m_frozenBodies;
    SaveGames::Data m_saveData;
    std::optional<SaveGames::Data> m_nextSave;
    // The loaded objects that can move, as their level's file has them.
    std::unordered_map<std::string, PhysicsSimulationController::Placement> m_authoredPlacements;
    // The objects a script turned (SetLocalRotation).
    std::unordered_set<std::string> m_turnedObjects;
    // Spawned objects that could not come back; they stay in the record.
    std::set<std::string, std::less<>> m_failedRestores;
    static std::string SaveLevelID(const FileSceneRuntime& runtime, std::uint32_t levelIndex);
    const SaveGames::LevelRecord* FindLevelRecord(const FileSceneRuntime& runtime, std::uint32_t levelIndex) const;
    void NoteAuthoredPlacements(FileSceneRuntime& runtime, std::span<const Ecs::Entity> entities);
    void DescribeState(FileSceneRuntime& runtime, Ecs::Entity entity, const std::string& id, SaveGames::ObjectRecord& state) const;
    // Puts a level's objects as its record has them, except for their sounds (ApplyRecordedAudio, once those are registered).
    bool ApplyRecord(FileSceneRuntime& runtime, std::uint32_t levelIndex, std::span<const Ecs::Entity> entities);
    void ApplyRecordedAudio(FileSceneRuntime& runtime, std::uint32_t levelIndex, std::span<const Ecs::Entity> entities);
    // An authored object and what hangs under it leave the running game.
    bool DestroyAuthored(FileSceneRuntime& runtime, Ecs::Entity root, std::string& error);
    void ForgetSavedSpawn(FileSceneRuntime& runtime, Ecs::Entity entity);
    static PhysicsSimulationController::Placement RecordedPlacement(const std::string& id, const SaveGames::ObjectRecord& record);
    std::set<std::uint32_t> m_warnedLevels;
    // 7d: the physics object ids of a level's entities (registry order), spawned ones included.
    std::vector<std::string> LevelPhysicsObjects(FileSceneRuntime& runtime, std::uint32_t levelIndex) const;
    // 7d: the owning level of a script slot's entity (0 without the registry).
    std::uint32_t LevelOfSlot(FileSceneRuntime& runtime, std::uint32_t slot) const;
};
