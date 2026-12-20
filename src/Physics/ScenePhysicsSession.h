#pragma once

#include "Physics/CharacterControllerComponent.h"
#include "Physics/CharacterControllerDiagnostics.h"
#include "Physics/CharacterControllerMover.h"
#include "Physics/ContactEvents.h"
#include "Physics/MovingSolidSnapshot.h"
#include "Physics/TriggerEvents.h"
#include "Physics/PhysicsWorld.h"
#include "Physics/RuntimePoseSnapshot.h"

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

struct SceneDocument;

namespace Physics
{
// Temporary, single-threaded registration of a fixed authored snapshot.
// The session retains no SceneDocument reference and never changes authored transforms.
class ScenePhysicsSession
{
public:
    static std::unique_ptr<ScenePhysicsSession> Create(const SceneDocument& document,
        std::string* errorMessage = nullptr, const WorldConfig& config = {});
    ~ScenePhysicsSession();

    ScenePhysicsSession(const ScenePhysicsSession&) = delete;
    ScenePhysicsSession& operator=(const ScenePhysicsSession&) = delete;
    ScenePhysicsSession(ScenePhysicsSession&&) = delete;
    ScenePhysicsSession& operator=(ScenePhysicsSession&&) = delete;

    // A missing ID returns an empty weak reference. Lock before reading; reads on
    // a retained body throw once session destruction has invalidated its resources.
    std::weak_ptr<const Body> FindBody(std::string_view objectID) const;
    std::size_t GetBodyCount() const noexcept;

    // Complete value-owned snapshot or nullopt. Read-only; never concurrent with
    // stepping or destruction. Existing body lookups are unaffected.
    std::optional<RuntimePoseSnapshot> CapturePoses(std::string* errorMessage = nullptr) const;

    // One explicit P.1 fixed tick. No frame scheduling or authored transform writeback.
    // Order: Character Controllers consume this step's commands and move against the
    // current (start-of-tick) solid geometry; then Box3D steps once; then its touch events
    // are converted to object-level ContactEvents and TriggerEvents for this step.
    // Nothing calls into scene objects during the step.
    void Step();

    // Character Controllers are Engine-owned geometric movers, not native bodies: they
    // create no shape, contact or trigger participation. Each is keyed by stable object ID
    // and owns its runtime pose; authored transforms are never written.
    std::size_t GetCharacterControllerCount() const noexcept;
    std::optional<Pose> FindCharacterControllerPose(std::string_view objectID) const;
    // Runtime capsule center, vertical velocity and ground support (copy), or nullopt.
    std::optional<CharacterMotionState> FindCharacterMotionState(std::string_view objectID) const;

    // Read-only copies of every controller's runtime state, in stable-ID order. Bounded:
    // at most MaximumCharacterDiagnosticContacts contacts per controller.
    std::vector<CharacterControllerDiagnostics> CaptureCharacterDiagnostics() const;

    // True while the logical trigger/visitor pair has at least one live native contribution.
    bool IsTriggerOverlapping(std::string_view triggerObjectID, std::string_view otherObjectID) const;

    // Same-session lifecycle (CM.8). Retiring a controller destroys its observer, its own
    // Trigger Collider and its Kinematic host, discards its commands and support, and retires
    // every aggregate contribution naming those shapes. Replacing the observer recreates only
    // the visitor sensor with a new World shape key. A pair whose last contribution is retired
    // emits one logical Exit at the next fixed step unless a replacement contribution for the
    // same pair begins in that step. Full session teardown stays silent (no synthetic Exit).
    bool RetireCharacterController(std::string_view objectID, std::string* errorMessage = nullptr);
    bool ReplaceCharacterObserver(std::string_view objectID, std::string* errorMessage = nullptr);

    // ECS phase 7 (7c, 7d): objects added to and removed from a running session.
    // AddObjects registers root objects (Physics, Trigger Collider, Character Controller) as Create does, after the solid world
    // of the objects already registered; validate-then-commit: when anything fails nothing of the call stays registered.
    // `presented` false (gameplay-only spawned entities, which have no render slot) leaves the objects out of CapturePoses;
    // CaptureUnpresentedPoses reads their poses.
    bool AddObjects(const SceneDocument& objects, bool presented, std::string* errorMessage = nullptr);
    // The events a removal synthesized (also queued for TakeContactEvents and TakeTriggerEvents).
    struct RemovalEvents
    {
        std::vector<ContactEvent> contacts;
        std::vector<TriggerEvent> triggers;
    };
    // Removes registered objects (unknown IDs refuse the whole call). Every contact pair and trigger overlap they hold ends
    // here: one contact End and one trigger Exit per open pair, stamped with the next fixed step (completed + 1), so they follow
    // everything published so far and precede anything that step begins. Native events of the destroyed shapes are discarded.
    // A removed object's contact opt-in is kept, so its End notifications reach the objects that opted in.
    bool RemoveObjects(std::span<const std::string> objectIDs, RemovalEvents* removalEvents = nullptr,
        std::string* errorMessage = nullptr);
    // A body, sensor host or Character Controller is registered under the ID.
    bool IsRegistered(std::string_view objectID) const;

    // ECS phase 7 (7d, D4): per-object native disable and enable (a World Local Level's objects). A disabled object keeps its
    // registration, pose, velocities and sleep state (Body::SetEnabled) but leaves the simulation: no contacts, no sensor
    // overlaps, no movement (a Character Controller's commands for those steps are consumed without effect; Kinematic targets
    // and script velocities are held), not a moving solid, and its velocity, teleport and yaw commands are refused.
    // Disabling ends its open contact pairs and trigger overlaps exactly as RemoveObjects does (End and Exit at completed + 1,
    // returned in `endedEvents`). Enabling synthesizes nothing: native Begin and Enter follow from the next step.
    // Deliberate rule: an enable requested before any step has run since the object's disable is held and applied right after
    // the next step (the object stays disabled for exactly one step). Box3D updates a sensor's overlap list only on a step, so
    // re-enabling without one would leave the native overlaps unchanged and no Enter would ever follow the synthesized Exit.
    bool SetObjectsEnabled(std::span<const std::string> objectIDs, bool enabled, RemovalEvents* endedEvents = nullptr,
        std::string* errorMessage = nullptr);
    // Objects with a Convex Hull or Mesh collider register without their shape and wait, out of the simulation like a disabled
    // object, until the owner attaches the cooked data of the object's mesh. Enabling a waiting object takes effect then.
    struct AwaitedCollision
    {
        std::string objectID;
        ColliderType type = ColliderType::Mesh;
        // PhysicsComponent::collisionLevel.
        std::int32_t level = PhysicsComponent::AutomaticCollisionLevel;
    };
    std::vector<AwaitedCollision> GetAwaitedCollisions() const;
    std::size_t GetAwaitedCollisionCount() const noexcept
    {
        return m_awaitedCollisions.size() - m_abandonedCollisions;
    }
    // The object's data will never come (no mesh, a mesh that cannot collide): it stays out of the simulation and no longer waits.
    void AbandonCollision(std::string_view objectID);
    // Between steps. False, with the object still waiting, for an object that does not wait or data it cannot use.
    bool AttachCollision(std::string_view objectID, std::shared_ptr<const CollisionGeometry> geometry,
        std::string* errorMessage = nullptr);
    // False while disabled (including a held enable); true for an enabled or unknown ID.
    bool IsObjectEnabled(std::string_view objectID) const;
    // The unpresented objects' poses, sorted by object ID like CapturePoses.
    std::optional<RuntimePoseSnapshot> CaptureUnpresentedPoses(std::string* errorMessage = nullptr) const;
    // Result of the controller's most recent fixed step, or null for an unknown ID.
    // Borrowed from the session; valid until the next Step or session destruction.
    const CharacterMoveResult* FindLastCharacterMoveResult(std::string_view objectID) const;

    // Desired world-space horizontal velocity in m/s (y must be exactly 0) for exactly one
    // future fixed step, numbered like GetCompletedStepCount (the next step is completed + 1).
    // A later submission for the same controller and step replaces the earlier one. The
    // command is consumed by that step and never reapplied; a step without a command does
    // not move. Speeds above maximumHorizontalSpeed are scaled down, keeping direction.
    // To move for N ticks, submit one command per step number. Commands are discarded with
    // the session. Rejects unknown IDs, past or too-distant steps and nonfinite input.
    bool SubmitCharacterMovement(std::string_view objectID, std::uint64_t fixedStep,
        Vector3 desiredHorizontalVelocity, std::string* errorMessage = nullptr);
    // Requests a jump at exactly one future fixed step, with the same step window and
    // identity checks as movement. Repeating a request for the same step is idempotent.
    // Consumed by that step: accepted only if grounded at the step start (vertical velocity
    // becomes jumpSpeed), otherwise discarded. No buffering, coyote time or later replay.
    bool SubmitCharacterJump(std::string_view objectID, std::uint64_t fixedStep, std::string* errorMessage = nullptr);
    // AS.6B runtime facing: rotates an upright controller about world Y immediately (between
    // steps), with its kinematic host and owned Trigger Collider. The capsule is symmetric about
    // its vertical axis, so collision is unchanged; a sideways local offset would move the
    // capsule and is rejected. Runtime-only: discarded with the session.
    bool SetCharacterYaw(std::string_view objectID, float yaw, std::string* errorMessage = nullptr);
    std::optional<float> GetCharacterYaw(std::string_view objectID) const;
    static constexpr std::uint64_t MaximumCharacterCommandLeadSteps = 600;
    // Spawn admission: shapes within radius + collisionClearance + guard must all be walkable
    // floor contact (no wall/ceiling/unclassifiable overlap), and the solid capsule shrunk by
    // the contact tolerance must overlap nothing. Placements are never repaired.
    static constexpr float CharacterSpawnGuard = 0.002f;
    static constexpr float CharacterSpawnContactTolerance = 0.005f;

    // AIR.4F.3 P1 Kinematic motion. Requests that a Kinematic body reach `target` (world pose of
    // the object origin) at the end of exactly one future fixed step, numbered and windowed like
    // SubmitCharacterMovement; a later request for the same body and step replaces the earlier.
    // The step sets the velocities that carry the body there (Box3D target transform), so it moves
    // continuously and pushes Dynamic bodies through the solver. A step with no request for a
    // body leaves it at rest (zero velocity): motion never continues without a target. The target
    // is measured from the pose the body has when its step begins; the rotation must be at most
    // MaximumKinematicTargetRotation from the current one (larger turns per step are ambiguous).
    // There is no distance limit: a distant target is fast motion. Use TeleportKinematicBody to jump.
    bool SubmitKinematicTarget(std::string_view objectID, std::uint64_t fixedStep, const Pose& target,
        std::string* errorMessage = nullptr);
    // Moves a Kinematic body immediately (between steps), with zero velocity and no solver
    // interaction across the jump, and discards its pending targets. Marks a discontinuity.
    bool TeleportKinematicBody(std::string_view objectID, const Pose& pose, std::string* errorMessage = nullptr);
    static constexpr float MaximumKinematicTargetRotation = 1.57079632679f;

    // AS.7 rigid-body scripting. A Dynamic body's velocity is set between steps and integrated by Box3D (gravity and
    // contacts still act). A Kinematic body keeps the velocity: each fixed step targets its current pose moved by
    // velocity * step (rotation unchanged), through the same targets as SubmitKinematicTarget, until a zero velocity,
    // a teleport or the session's end. An explicit target for a step takes precedence for that step. Static bodies
    // and unknown IDs are rejected; components must be finite.
    bool SetBodyLinearVelocity(std::string_view objectID, const Vector3& velocity, std::string* errorMessage = nullptr);
    // The body's linear velocity (Box3D's, of the center of mass); nullopt for a Static body or an unknown ID.
    std::optional<Vector3> GetBodyLinearVelocity(std::string_view objectID) const;
    // Saved games: where a moving object is and how it moves, and putting it back there between steps, enabled or disabled.
    // Pending targets, commands and support are dropped; a jump is a discontinuity of a moving solid. A Kinematic body's linear
    // velocity is the one scripts gave it. The getters return nullopt for a Static body, another kind of object or an unknown ID.
    struct CharacterMotion
    {
        Vector3 position;
        float yaw = 0.0f;
        float verticalVelocity = 0.0f;
    };
    std::optional<Body::Motion> GetBodyMotion(std::string_view objectID) const;
    bool SetBodyMotion(std::string_view objectID, const Body::Motion& motion, std::string* errorMessage = nullptr);
    std::optional<CharacterMotion> GetCharacterMotion(std::string_view objectID) const;
    // Disabled, and already asked to be enabled again: that happens with the next step.
    bool IsEnablePending(std::string_view objectID) const
    {
        return m_heldEnables.contains(objectID);
    }
    bool SetCharacterMotion(std::string_view objectID, const CharacterMotion& motion, std::string* errorMessage = nullptr);
    // Whether two objects' shapes touch after the last completed step (object-level contact state; any body types
    // whose shapes Box3D lets collide).
    bool AreObjectsTouching(std::string_view objectA, std::string_view objectB) const;

    // AIR.4F.3 P1 moving-solid publication. Character Controllers always participate; Dynamic and
    // Kinematic bodies only after opting in here (runtime only, discarded with the session).
    // Participation never changes collision. Starting participation is a discontinuity (no
    // history); Static bodies and unknown IDs are rejected.
    bool SetMovingSolidParticipation(std::string_view objectID, bool participates, std::string* errorMessage = nullptr);
    bool IsMovingSolidParticipant(std::string_view objectID) const;
    // The object IDs of every Dynamic and Kinematic body (those that may participate), in object-ID order.
    std::vector<std::string> GetMovableBodyIDs() const;
    // Complete value-owned snapshot of the participants after the last completed step, in
    // object-ID order, or nullopt. Read-only; never concurrent with stepping or destruction.
    std::optional<MovingSolidSnapshot> CaptureMovingSolids(std::uint64_t sessionGeneration,
        std::string* errorMessage = nullptr) const;

    // Number of completed fixed steps in this session (the last ContactEvent::fixedStep).
    std::uint64_t GetCompletedStepCount() const noexcept;

    // Returns, in ContactEventPrecedes order, every contact event produced since the
    // previous call (or since creation), and forgets them. Values only: nothing refers
    // back into the session, so results stay valid after the session is destroyed.
    std::vector<ContactEvent> TakeContactEvents();
    // Directed values from all completed steps since the previous take, then cleared.
    std::vector<TriggerEvent> TakeTriggerEvents();

    // Gameplay-facing filter over raw events taken from this session: keeps the events in
    // which at least one participant has generateContactEvents, in the same order, and
    // marks which participants opted in. Raw tracking is never filtered, so Begin/End stay
    // balanced whatever the opt-in. Opt-in is read from the authored snapshot at
    // registration; it cannot change during a session (Play locks Inspector editing).
    std::vector<ContactNotification> SelectContactNotifications(const std::vector<ContactEvent>& contactEvents) const;

private:
    explicit ScenePhysicsSession(const WorldConfig& config);
    void RegisterObjects(const SceneDocument& document);
    void RegisterBodyShape(const std::string& objectID, const Body& body);
    void RegisterCharacterControllers(const SceneDocument& document);
    // 7c: forgets and destroys the objects (no events); the rollback of AddObjects and the second half of RemoveObjects.
    void Unregister(const std::set<std::string, std::less<>>& objectIDs) noexcept;
    // 7c/7d: ends every open contact pair and trigger overlap of the objects (queued End and Exit at completed + 1, their pair
    // state erased) and returns the events. Allocates before it changes anything.
    RemovalEvents CloseOpenPairs(const std::set<std::string, std::less<>>& objectIDs);
    // 7d: the native enable of one disabled object (its bodies, sensor host or controller host).
    void EnableObject(const std::string& objectID);
    void SetNativeEnabled(const std::string& objectID, bool enabled);
    std::optional<RuntimePoseSnapshot> CapturePoseSubset(bool presented, std::string* errorMessage) const;
    std::vector<CharacterObstacle> CollectCharacterObstacles(std::string_view excludedObjectID) const;
    void SynchronizeCharacterHosts();
    void ReconcileCharacterControllers();
    void RetireTriggerShape(std::uint64_t shapeKey);
    struct CharacterControllerRuntime;
    void AdmitCharacterSpawn(const std::string& objectID, const CharacterControllerRuntime& runtime) const;
    void MoveCharacterControllers();
    void CaptureStepContactEvents();
    void ProcessStepTriggerEvents(const std::vector<SensorTouchEvent>& observations);

    struct TriggerShapeOwner
    {
        std::string objectID;
        bool sensor;
    };

    using TriggerObjectPair = std::pair<std::string, std::string>;
    using TriggerShapePair = std::pair<std::uint64_t, std::uint64_t>;
    std::unordered_map<std::uint64_t, TriggerShapeOwner> m_triggerShapeOwners;
    std::map<TriggerObjectPair, std::set<TriggerShapePair>> m_triggerOverlaps;
    std::vector<TriggerEvent> m_pendingTriggerEvents;
    // Pairs emptied by same-session retirement; resolved (Exit or continuity) at the next step.
    std::set<TriggerObjectPair> m_retiredTriggerPairs;

    // Declaration order is intentional: bodies are released before their world.
    World m_world;
    std::map<std::string, std::shared_ptr<Body>, std::less<>> m_bodies;
    // Separate membership keeps sensor-only hosts out of solid pose/contact contracts.
    // Sensors are destroyed before either kind of host body.
    std::map<std::string, Body, std::less<>> m_sensorBodies;
    std::map<std::string, Sensor, std::less<>> m_sensors;

    // Contact identity: World body keys map to the stable scene-object IDs registered
    // above. Keys are never reused within the world, so no recycled native handle can be
    // attributed to another object.
    std::unordered_map<std::uint64_t, std::string> m_objectIDsByContactKey;

    // Touching shape contacts per canonical object pair. Object-level Begin is emitted on
    // 0 -> 1 and End on 1 -> 0, so several shape contacts never duplicate transitions.
    std::map<std::pair<std::string, std::string>, int> m_touchingContactCounts;

    std::uint64_t m_completedSteps = 0;
    std::vector<ContactEvent> m_pendingContactEvents;
    // AS.7: the persistent velocities of script-moved Kinematic bodies (see SetBodyLinearVelocity).
    std::map<std::string, Vector3, std::less<>> m_kinematicVelocities;

    // Objects whose PhysicsComponent opted into contact notifications.
    std::set<std::string, std::less<>> m_contactNotificationObjects;
    // 7c: objects added unpresented (no render slot), out of CapturePoses.
    std::set<std::string, std::less<>> m_unpresentedObjects;
    // 7d: disabled objects; those disabled since the last completed step; enables held until after the next step.
    std::set<std::string, std::less<>> m_disabledObjects;
    std::set<std::string, std::less<>> m_disabledSinceStep;
    std::set<std::string, std::less<>> m_heldEnables;

    struct AwaitedShape
    {
        AwaitedCollision request;
        CollisionDefinition definition;
        // Whether the object simulates once it has its shape. It is in m_disabledObjects until then.
        bool enable = true;
        bool abandoned = false;
    };
    std::map<std::string, AwaitedShape, std::less<>> m_awaitedCollisions;
    std::size_t m_abandonedCollisions = 0;

    // Value-owned runtime state per controller; no reference into the authored document.
    struct CharacterControllerRuntime
    {
        CharacterControllerComponent configuration;
        Pose spawnPose;
        // Accepted current pose: object origin, upright orientation at the current yaw.
        Pose pose;
        // Runtime yaw in radians about world +Y; starts at the authored yaw (AS.6B SetCharacterYaw).
        float yaw = 0.0f;
        // World-space offset from object origin to capsule center (rotated local offset).
        Vector3 centerOffset;
        // Capsule, gravity, jump, slope and snap constants derived once at admission.
        CharacterMotionSettings settings;
        // Runtime-only capsule center, vertical velocity and ground support.
        CharacterMotionState motion;
        // Desired horizontal velocity keyed by the fixed step that consumes it.
        std::map<std::uint64_t, Vector3> pendingVelocities;
        // Fixed steps with a pending jump request; each is consumed by its step.
        std::set<std::uint64_t> pendingJumps;
        CharacterMoveResult lastResult;
        // Moving support recorded before the native step: owning object and its pose then.
        struct MovingSupport
        {
            std::string objectID;
            Pose poseBeforeStep;
        };
        std::optional<MovingSupport> support;
        // Diagnostics only: last consumed command steps, the center the last contacts are
        // relative to, and the carrier of the most recent step.
        std::optional<std::uint64_t> lastMovementCommandStep;
        std::optional<std::uint64_t> lastJumpRequestStep;
        Vector3 contactOrigin;
        std::string carrierObjectID;
        // Native presence (declaration order: the observer is destroyed before its host).
        // Kinematic, shape-free host at the accepted pose; owns the visitor-only observer and,
        // through m_sensors, the controller's authored Trigger Collider.
        Body host;
        Sensor observer;
    };

    // Ordered by stable ID: movement processing order is deterministic.
    std::map<std::string, CharacterControllerRuntime, std::less<>> m_characterControllers;
    // Vertical world gravity for controllers (WorldConfig::gravity.y); +Y is up.
    float m_characterGravity = 0.0f;
    // Solid shapes of Dynamic/Kinematic bodies, by World shape key: possible moving supports.
    std::unordered_map<std::uint64_t, std::string> m_movingBodyShapes;

    // Kinematic targets keyed by the fixed step that consumes them, per body. Only bodies with
    // requests have an entry; m_movingKinematicBodies holds bodies given velocity by a target,
    // which the next step without a target stops.
    std::map<std::string, std::map<std::uint64_t, Pose>, std::less<>> m_pendingKinematicTargets;
    std::set<std::string, std::less<>> m_movingKinematicBodies;

    // Moving-solid history per participant (bodies that opted in and every controller).
    struct MovingSolidHistory
    {
        Pose poseBeforeStep;
        std::uint64_t motionEpoch = 0;
        bool discontinuous = true;
    };
    std::map<std::string, MovingSolidHistory, std::less<>> m_movingSolidHistory;
    // Last motion epoch handed out; epochs are session-unique and never reused.
    std::uint64_t m_lastMotionEpoch = 0;

    void ApplyKinematicTargets();
    void RecordMovingSolidStepStart();
    void MarkMovingSolidDiscontinuity(const std::string& objectID, const Pose& pose);
    Pose GetParticipantPose(const std::string& objectID) const;
    std::shared_ptr<Body> FindKinematicBody(std::string_view objectID, std::string* errorMessage) const;
};
}
