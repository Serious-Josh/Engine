#pragma once

#include "Scene/SceneStructureDelta.h"
#include "Engine/MeshCollisionLibrary.h"
#include "Physics/ScenePhysicsSession.h"
#include "Scene/FileSceneRuntime.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <thread>

// Engine orchestration only. EnginePhysics never depends on Scene or Renderer.
class PhysicsSimulationController
{
public:
    enum class State { Inactive, Active, Stopping };
    enum class Status { Started, Updated, Published, Stopped, Pending, InvalidInput, Failed, Superseded };

    struct Result
    {
        Status status;
        std::size_t stepsExecuted = 0;
        std::string message;
    };

    explicit PhysicsSimulationController(std::size_t maximumStepsPerUpdate = 8);
    // Call Stop with the live context before destruction. Destruction releases CPU
    // physics only; Scene owns copied presentation values, never dangling bodies.
    ~PhysicsSimulationController() = default;
    PhysicsSimulationController(const PhysicsSimulationController&) = delete;
    PhysicsSimulationController& operator=(const PhysicsSimulationController&) = delete;
    PhysicsSimulationController(PhysicsSimulationController&&) = delete;
    PhysicsSimulationController& operator=(PhysicsSimulationController&&) = delete;

    Result Start(FileSceneRuntime& runtime, Renderer& renderer);
    // CPU simulation/capture only. Publication is an explicit second phase.
    Result Update(FileSceneRuntime& runtime, Renderer& renderer, double elapsedSeconds);
    Result PublishAtBoundary(FileSceneRuntime& runtime, Renderer& renderer);
    // Releases bodies immediately, even if clearing must retry at an idle boundary.
    Result Stop(FileSceneRuntime& runtime, Renderer& renderer);

    State GetState() const noexcept { return m_state; }
    bool HasPendingPresentation() const noexcept { return m_pendingPresentation; }
    std::uint64_t GetTotalSimulatedSteps() const noexcept { return m_totalSteps; }
    std::size_t GetLastUpdateSteps() const noexcept { return m_lastUpdateSteps; }

    // Diagnostics: CPU wall-clock durations (ms) of the latest Update and PublishAtBoundary.
    struct FrameTiming
    {
        double updateReadiness = 0.0;
        double updateSteps = 0.0;
        double updateCapture = 0.0;
        double update = 0.0;
        double publishApply = 0.0;
        double publish = 0.0;
    };
    const FrameTiming& GetLastFrameTiming() const noexcept { return m_lastFrameTiming; }
    double GetAccumulatedSeconds() const noexcept { return m_accumulatedTicks / 60.0; }
    const Physics::RuntimePoseSnapshot* GetLatestSnapshot() const noexcept;

    // Identifies the active session; 0 while inactive. Each successful Start uses a new
    // value, so commands prepared for an earlier session can never reach its replacement.
    std::uint64_t GetSessionGeneration() const noexcept { return m_session ? m_sessionGeneration : 0; }
    // Fixed step number that the next simulated tick will run (completed steps + 1).
    std::uint64_t GetNextFixedStep() const noexcept { return m_totalSteps + 1; }
    // Forwards one Character Controller movement command (see ScenePhysicsSession::
    // SubmitCharacterMovement) to the active session. Requires the owning thread, an
    // Active state and the current session generation. Commands are input-device and
    // frame-rate independent: each names the fixed step it applies to.
    bool SubmitCharacterMovement(std::uint64_t sessionGeneration, std::string_view objectID,
        std::uint64_t fixedStep, Vector3 desiredHorizontalVelocity, std::string& error);
    // Forwards one jump request (see ScenePhysicsSession::SubmitCharacterJump) with the same
    // thread, state and session-generation checks as movement.
    bool SubmitCharacterJump(std::uint64_t sessionGeneration, std::string_view objectID, std::uint64_t fixedStep,
        std::string& error);
    // AS.6B: forwards ScenePhysicsSession::SetCharacterYaw with the same checks, then captures a
    // new snapshot so the next publication presents the yaw even if no fixed step runs.
    bool SetCharacterYaw(std::uint64_t sessionGeneration, std::string_view objectID, float yaw, std::string& error);
    std::optional<float> GetCharacterYaw(std::string_view objectID) const;

    // AIR.4F.3 P1 forwards (see ScenePhysicsSession), with the same thread, state and
    // session-generation checks as movement. Teleport and participation take effect between
    // steps and are captured at once, so the next publication shows them without a step.
    bool SubmitKinematicTarget(std::uint64_t sessionGeneration, std::string_view objectID, std::uint64_t fixedStep,
        const Physics::Pose& target, std::string& error);
    bool TeleportKinematicBody(std::uint64_t sessionGeneration, std::string_view objectID, const Physics::Pose& pose,
        std::string& error);
    bool SetMovingSolidParticipation(std::uint64_t sessionGeneration, std::string_view objectID, bool participates,
        std::string& error);
    // Every Dynamic and Kinematic body of the session starts participating (one publication capture for all).
    bool SetAllMovableBodiesParticipating(std::uint64_t sessionGeneration, std::string& error);
    // R1.5: the Dynamic and Kinematic bodies the authored policy admits start participating (ResolveMovingSolidParticipation on
    // the document the session registered, by stable object ID; one publication capture). Bodies it does not admit are left as
    // they are. `participants` receives the admitted object IDs in object-ID order.
    bool ApplyMovingSolidParticipationPolicy(std::uint64_t sessionGeneration, std::vector<std::string>& participants, std::string& error);

    // AS.7 rigid-body scripting (see ScenePhysicsSession), with the same thread, state and session-generation checks as
    // movement. Velocities take effect from the next fixed step; queries read the state after the last completed step.
    bool SetBodyLinearVelocity(std::uint64_t sessionGeneration, std::string_view objectID, const Vector3& velocity, std::string& error);
    std::optional<Vector3> GetBodyLinearVelocity(std::uint64_t sessionGeneration, std::string_view objectID) const;
    bool AreObjectsTouching(std::uint64_t sessionGeneration, std::string_view objectA, std::string_view objectB) const;

    // Saved games (see ScenePhysicsSession::SetBodyMotion): the objects are put back together and presented at the next publication,
    // with or without a step. False when any could not be (the others are); `error` names the first.
    struct Placement
    {
        std::string objectID;
        std::optional<Physics::Body::Motion> body;
        std::optional<Physics::ScenePhysicsSession::CharacterMotion> character;
    };
    Placement GetPlacement(std::string_view objectID) const;
    bool IsEnablePending(std::string_view objectID) const;
    bool SetPlacements(std::uint64_t sessionGeneration, std::span<const Placement> placements, std::string& error);

    // ECS phase 7 (7c, 7d): objects added to and removed from the active session between frames (ScenePhysicsSession::AddObjects
    // and RemoveObjects: validate-then-commit; a removal's contact End and trigger Exit events are published with the next
    // Update that runs a step). Unpresented objects (gameplay-only spawned entities) never reach the presentation; their poses
    // are published with it, in GetPublishedUnpresentedPoses.
    bool AddObjects(std::uint64_t sessionGeneration, const SceneDocument& objects, bool presented, std::string& error);
    // ECS phase 9 (9f): authored objects inserted into the scene during the session (a Local Level committed during Play). Their
    // bodies, triggers and controllers are registered presented (and disabled when `disabled`: the level is not active), the
    // session's registered document takes them at their document positions, and the presentation association is rebuilt from it
    // and accepted at once (a new serial, the current poses). Validate-then-commit: on failure nothing of the call stays.
    bool InsertPresentedObjects(std::uint64_t sessionGeneration, FileSceneRuntime& runtime, Renderer& renderer,
        std::span<const SceneStructureDelta::PlacedObject> placed, bool disabled, std::string& error);
    // The same objects leaving (a Local Level unloaded during Play): RemovePresentedBodies before the scene deletes them (their
    // contacts and overlaps end), ForgetPresentedObjects after (the registered document drops them; the association is rebuilt).
    bool RemovePresentedBodies(std::uint64_t sessionGeneration, std::span<const std::string> objectIDs, std::string& error);
    bool ForgetPresentedObjects(std::uint64_t sessionGeneration, FileSceneRuntime& runtime, Renderer& renderer,
        std::span<const std::string> objectIDs, std::string& error);
    bool RemoveObjects(std::uint64_t sessionGeneration, std::span<const std::string> objectIDs, std::string& error);
    // ECS phase 7 (7d, D4): native disable and enable between frames (ScenePhysicsSession::SetObjectsEnabled: a disable ends the
    // objects' contacts and overlaps like a removal; an enable right after a disable is held for one step).
    bool SetObjectsEnabled(std::uint64_t sessionGeneration, std::span<const std::string> objectIDs, bool enabled,
        std::string& error);
    bool IsObjectEnabled(std::string_view objectID) const
    {
        return !m_session || m_session->IsObjectEnabled(objectID);
    }
    const Physics::RuntimePoseSnapshot* GetPublishedUnpresentedPoses() const noexcept
    {
        return m_publishedUnpresented ? &*m_publishedUnpresented : nullptr;
    }

    // Moving solids describing exactly the currently presented poses (never a newer, unpublished
    // step); null unless Active. The snapshot is immutable and value-owned: a holder may keep it
    // and read it on any thread after Stop or replacement. Compare its session generation and
    // each entry's motion epoch to detect that a held snapshot belongs to an earlier session.
    std::shared_ptr<const Physics::MovingSolidSnapshot> GetPublishedMovingSolids() const noexcept
    {
        return m_state == State::Active ? m_publishedMovingSolids : nullptr;
    }

    // Number of fixed steps the next Update(elapsedSeconds) will run, from the same due-tick
    // arithmetic and per-Update cap; 0 when inactive or for input Update would reject. Lets a
    // caller address exactly the steps a frame will execute (CM.9 diagnostic drive).
    std::size_t PredictStepsForUpdate(double elapsedSeconds) const noexcept;

    // Controller diagnostics captured with the currently published presentation (never a
    // newer, unpublished step). nullopt unless Active; cleared by Stop, failure and Start.
    const Physics::CharacterDiagnosticsFrame* GetPublishedCharacterDiagnostics() const noexcept
    {
        return m_state == State::Active && m_publishedCharacterDiagnostics ? &*m_publishedCharacterDiagnostics : nullptr;
    }

    // Contact events from the fixed steps run by the most recent Update, in
    // ContactEventPrecedes order with per-event step numbers. Empty after an Update that
    // ran no step, and after Start, Stop or failure. Owned by the controller; the
    // reference is valid until the next Start, Update or Stop.
    const std::vector<Physics::ContactEvent>& GetLastUpdateContactEvents() const noexcept
    {
        return m_lastUpdateContactEvents;
    }

    // Gameplay-facing subset of GetLastUpdateContactEvents: events in which at least one
    // participant has generateContactEvents, with per-participant opt-in flags. Same
    // order, step numbers, clearing and lifetime as the raw events.
    const std::vector<Physics::ContactNotification>& GetLastUpdateContactNotifications() const noexcept
    {
        return m_lastUpdateContactNotifications;
    }

    // Directed events from every fixed step of the latest accepted Update, ordered by
    // TriggerEventPrecedes. Empty after accepted zero-step updates, Start, Stop or failure.
    // InvalidInput leaves the previous accepted batch intact, matching contact retrieval.
    // Copy to retain values beyond the next accepted Update or lifecycle operation.
    const std::vector<Physics::TriggerEvent>& GetLastUpdateTriggerEvents() const noexcept
    {
        return m_lastUpdateTriggerEvents;
    }

    // Phase 6, Mesh and Convex Hull colliders. Where the active scene's meshes are found by reference (an empty source: not loaded
    // yet), and where their cooked data is kept (empty: nowhere).
    void SetCollisionMeshes(std::function<MeshCollisionLibrary::Source(const std::string&)> meshes, std::filesystem::path cacheDirectory);
    // Once per frame between steps: requests the data the session's objects wait for and attaches what is ready, for at most
    // `budgetMilliseconds`. An object whose mesh cannot collide is reported once and stays without collision.
    void AdvanceCollisions(const FileSceneRuntime& runtime, double budgetMilliseconds);
    // After Start, until every object that takes part from the first step has its collision: no step may run before that.
    bool IsPreparingStart() const noexcept
    {
        return m_state == State::Active && m_preparingStart;
    }
    // Whether an object of the level (0: the scene or World itself) still waits. A level joins the simulation after that.
    bool IsLevelAwaitingCollisions(const FileSceneRuntime& runtime, std::uint32_t level);
    // The mesh under a reference, as SetCollisionMeshes finds it; its `read` may be called on any thread.
    MeshCollisionLibrary::Source FindMeshSource(const std::string& meshReference) const
    {
        return m_collisionMeshes ? m_collisionMeshes(meshReference) : MeshCollisionLibrary::Source{};
    }
    MeshCollisionLibrary::Result FindCollisionData(const std::string& meshReference, Physics::ColliderType type, std::int32_t level);
    MeshCollisionLibrary::Statistics GetCollisionStatistics() const
    {
        return m_collisionLibrary.GetStatistics();
    }

    static constexpr double FixedStepSeconds = 1.0 / 60.0;
    // Inputs/debt beyond one day are rejected, never silently truncated.
    static constexpr double MaximumAccumulatedSeconds = 86400.0;

private:
    bool IsOwningThread() const noexcept;
    bool ValidateAuthoredPhysicsTransforms(FileSceneRuntime& runtime, std::string& error) const;
    // The whole check (a captured live document compared by index), as before ECS phase 7.
    bool ValidateAuthoredPhysicsTransformsWhole(FileSceneRuntime& runtime, std::string& error) const;
    bool ValidateAuthoredPhysicsTransformsBySlot(const FileSceneRuntime& runtime, std::string& error) const;
    // ECS phase 7 (7a-1): the inputs under which the whole check last passed and, per registered physics, trigger or controller
    // object, its slot and authored position and rotation. While the inputs are unchanged only those objects' live transforms can
    // change the result, so only they are compared.
    struct AuthoredCheck
    {
        // ECS phase 8 (8k-3c): the registry's identity and authored count (the document is no longer the key).
        const void* registry = nullptr;
        std::uint64_t registryGeneration = 0;
        std::size_t authoredCount = 0;
        std::uint64_t editRevision = 0;
        std::uint64_t structureRevision = 0;
        std::uint64_t mappingStructureRevision = 0;
        std::uint64_t residencyRevision = 0;
        std::vector<std::uint64_t> bindingRevisions;
        std::vector<std::pair<std::size_t, Transform>> physicsSlots;
    };
    mutable std::optional<AuthoredCheck> m_authoredCheck;
    Result FailAndStop(FileSceneRuntime& runtime, Renderer& renderer, std::string message);
    void ReleaseSimulation() noexcept;
    // Consumes due ticks from accumulatedTicks, at most maximumSteps; shared by Update and
    // PredictStepsForUpdate so prediction can never diverge from execution.
    static std::size_t ConsumeDueTicks(double& accumulatedTicks, std::size_t maximumSteps) noexcept;
    Physics::CharacterDiagnosticsFrame CaptureCharacterDiagnostics() const;
    std::shared_ptr<const Physics::MovingSolidSnapshot> CaptureMovingSolids(std::uint64_t sessionGeneration) const;
    // After a between-steps change: captures poses, diagnostics and moving solids for the next publication.
    bool CaptureForNextPublication(std::string& error);
#ifndef NDEBUG
    // ECS phase 7 Debug compare (ECS check on): every published contact and trigger stream replayed into the open pairs it
    // implies; an End or Exit without an open pair, a Begin or Enter on an open one, or a removal whose synthesized events are not
    // exactly the open pairs of the removed objects is reported. A removal's events apply when it happens (their later publication
    // is matched against `preApplied` and skipped).
    struct EventStreamTracker
    {
        std::set<std::pair<std::string, std::string>> contacts;
        std::set<std::pair<std::string, std::string>> triggers;
        std::multiset<std::pair<std::string, std::string>> preAppliedContacts;
        std::multiset<std::pair<std::string, std::string>> preAppliedTriggers;
    };
    std::optional<EventStreamTracker> m_streamTracker;
    void TrackPublishedEvents();
    void TrackRemoval(std::span<const std::string> objectIDs, const Physics::ScenePhysicsSession::RemovalEvents& events);
#endif
    bool CheckCommandSession(std::uint64_t sessionGeneration, const char* operation, std::string& error) const;
    // ECS phase 9 (9c-1): the runtime's readiness for the accepted association (serial) and this owner's lease.
    PhysicsPresentationReadiness CheckPresentation(const FileSceneRuntime& runtime, Renderer& renderer, std::string& error) const;

    struct WaitingCollision
    {
        std::string objectID;
        std::string meshReference;
        Physics::ColliderType type = Physics::ColliderType::Mesh;
        std::int32_t collisionLevel = 0;
        std::uint32_t sceneLevel = 0;
        std::chrono::steady_clock::time_point since;
    };
    void RefreshWaitingCollisions(const FileSceneRuntime& runtime);
    // True once the object no longer waits.
    bool ResolveCollision(const WaitingCollision& waiting, std::map<std::string, MeshCollisionLibrary::Source>& sources);

    MeshCollisionLibrary m_collisionLibrary;
    std::function<MeshCollisionLibrary::Source(const std::string&)> m_collisionMeshes;
    std::vector<WaitingCollision> m_waitingCollisions;
    std::map<std::uint32_t, std::size_t> m_waitingByLevel;
    std::size_t m_waitingCursor = 0;
    bool m_waitingStale = false;
    bool m_preparingStart = false;

    const std::thread::id m_ownerThread = std::this_thread::get_id();
    const std::size_t m_maximumStepsPerUpdate;
    State m_state = State::Inactive;
    std::unique_ptr<Physics::ScenePhysicsSession> m_session;
    std::optional<SceneDocument> m_registeredDocument;
    // ECS phase 9 (9c-1): the serial of the association the runtime accepted at Start (the runtime owns it; publications refresh it
    // there). 0 while inactive.
    std::uint64_t m_associationSerial = 0;
    // ECS phase 9 (9f): the association rebuilt from the registered document and accepted with the current poses.
    // World streaming: `placed` and `removed` are what changed since the last one.
    bool Reassociate(FileSceneRuntime& runtime, Renderer& renderer, std::span<const SceneStructureDelta::PlacedObject> placed,
        std::span<const std::string> removed, std::string& error);
    std::optional<PhysicsPresentationLease> m_lease;
    std::optional<Physics::RuntimePoseSnapshot> m_snapshot;
    // 7c: the unpresented objects' poses captured with m_snapshot, and those published with the last presentation.
    std::optional<Physics::RuntimePoseSnapshot> m_unpresented;
    std::optional<Physics::RuntimePoseSnapshot> m_publishedUnpresented;
    bool m_pendingPresentation = false;
    double m_accumulatedTicks = 0.0;
    std::uint64_t m_totalSteps = 0;
    std::uint64_t m_sessionGeneration = 0;
    std::size_t m_lastUpdateSteps = 0;
    FrameTiming m_lastFrameTiming;
    std::vector<Physics::ContactEvent> m_lastUpdateContactEvents;
    std::vector<Physics::ContactNotification> m_lastUpdateContactNotifications;
    std::vector<Physics::TriggerEvent> m_lastUpdateTriggerEvents;
    // Captured with each snapshot; promoted to published only when that snapshot publishes.
    std::optional<Physics::CharacterDiagnosticsFrame> m_pendingCharacterDiagnostics;
    std::optional<Physics::CharacterDiagnosticsFrame> m_publishedCharacterDiagnostics;
    // Captured and promoted exactly like the character diagnostics.
    std::shared_ptr<const Physics::MovingSolidSnapshot> m_pendingMovingSolids;
    std::shared_ptr<const Physics::MovingSolidSnapshot> m_publishedMovingSolids;
};
