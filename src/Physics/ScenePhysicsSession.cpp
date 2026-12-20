#include "Physics/ScenePhysicsSession.h"

#include "Physics/ColliderScaling.h"
#include "Physics/CollisionGeometry.h"

#include "Scene/SceneDocument.h"
#include "Scene/SceneHierarchy.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <stdexcept>

namespace Physics
{
namespace
{
bool IsFinite(const Vector3& vector)
{
    return std::isfinite(vector.x) && std::isfinite(vector.y) && std::isfinite(vector.z);
}

Quaternion OrientationFromEulerRadians(const Vector3& rotation)
{
    const float sineX = std::sin(rotation.x * 0.5f);
    const float cosineX = std::cos(rotation.x * 0.5f);
    const float sineY = std::sin(rotation.y * 0.5f);
    const float cosineY = std::cos(rotation.y * 0.5f);
    const float sineZ = std::sin(rotation.z * 0.5f);
    const float cosineZ = std::cos(rotation.z * 0.5f);

    // Match Transform/Matrix4: active rotations composed as Rz * Ry * Rx.
    Quaternion orientation{
        sineX * cosineY * cosineZ - cosineX * sineY * sineZ,
        cosineX * sineY * cosineZ + sineX * cosineY * sineZ,
        cosineX * cosineY * sineZ - sineX * sineY * cosineZ,
        cosineX * cosineY * cosineZ + sineX * sineY * sineZ
    };
    const float length = std::sqrt(orientation.x * orientation.x + orientation.y * orientation.y +
        orientation.z * orientation.z + orientation.w * orientation.w);
    orientation.x /= length;
    orientation.y /= length;
    orientation.z /= length;
    orientation.w /= length;
    return orientation;
}

// Validates the authored component and transform, then returns the collider at the object's scale (ColliderScaling.h).
// A degenerate scale (zero, or overflowing the dimensions) fails here with the validator's message; it is never
// clamped into a different shape.
PhysicsComponent EffectivePhysicsCollider(const SceneObjectDocument& object)
{
    std::string error;

    if (!ValidatePhysicsComponent(*object.physics, &error))
    {
        throw std::invalid_argument(error);
    }

    const Transform& authoredTransform = object.transform;

    if (!IsFinite(authoredTransform.position) ||
        !IsFinite(authoredTransform.rotation) ||
        !IsFinite(authoredTransform.scale))
    {
        throw std::invalid_argument("Authored physics object transform must be finite");
    }

    PhysicsComponent effective = ScaleCollider(*object.physics, authoredTransform.scale);

    if(!ValidatePhysicsComponent(effective, &error))
    {
        throw std::invalid_argument("At the object's scale: " + error);
    }

    return effective;
}

BoxDefinition MakeBoxDefinition(const SceneObjectDocument& object, const PhysicsComponent& component)
{
    BoxDefinition definition;

    // Body: authored origin and rotation. Scale reaches only the shape, through the effective component.
    definition.pose.position = object.transform.position;
    definition.pose.orientation = OrientationFromEulerRadians(object.transform.rotation);
    definition.bodyType = component.bodyType;

    // Geometry: full effective dimensions become half-extents exactly once.
    definition.halfExtents = {
        component.boxDimensions.width * 0.5f,
        component.boxDimensions.height * 0.5f,
        component.boxDimensions.depth * 0.5f
    };
    // Offset is baked into local hull geometry, not added to the body origin.
    definition.localPositionOffset = component.colliderLocalPositionOffset;

    // Material.
    definition.density = component.density;
    definition.friction = component.friction;
    definition.restitution = component.restitution;

    return definition;
}

SphereDefinition MakeSphereDefinition(const SceneObjectDocument& object, const PhysicsComponent& component)
{
    SphereDefinition definition;

    // Body: authored origin and rotation. Scale reaches only the shape, through the effective component.
    definition.pose.position = object.transform.position;
    definition.pose.orientation = OrientationFromEulerRadians(object.transform.rotation);
    definition.bodyType = component.bodyType;

    // Geometry: the effective radius is the physical radius in meters; no halving.
    definition.radius = component.sphereRadius;
    // As for Box, the offset becomes the shape's local center, not a body-origin shift.
    definition.localPositionOffset = component.colliderLocalPositionOffset;

    // Material.
    definition.density = component.density;
    definition.friction = component.friction;
    definition.restitution = component.restitution;

    return definition;
}

CapsuleDefinition MakeCapsuleDefinition(const SceneObjectDocument& object, const PhysicsComponent& component)
{
    CapsuleDefinition definition;

    // Body: authored origin and rotation. Scale reaches only the shape, through the effective component.
    definition.pose.position = object.transform.position;
    definition.pose.orientation = OrientationFromEulerRadians(object.transform.rotation);
    definition.bodyType = component.bodyType;

    // Geometry: +Y capsule with the effective radius and cylinder height (caps excluded).
    // The offset moves both hemisphere centers once, inside the shape, not the body origin.
    definition.radius = component.capsuleRadius;
    definition.cylinderHeight = component.capsuleCylinderHeight;
    definition.localPositionOffset = component.colliderLocalPositionOffset;

    // Same Euler convention as the authored body rotation (qz * qy * qx), applied only
    // to the capsule axis.
    definition.localOrientation = OrientationFromEulerRadians(component.capsuleLocalRotation);

    // Material.
    definition.density = component.density;
    definition.friction = component.friction;
    definition.restitution = component.restitution;

    return definition;
}

// Active rotation of a vector by a unit quaternion: v + 2w(q x v) + 2q x (q x v).
Vector3 RotateVector(const Quaternion& rotation, const Vector3& vector)
{
    const Vector3 axis{rotation.x, rotation.y, rotation.z};
    const Vector3 twiceCross = Vector3::Cross(axis, vector) * 2.0f;
    return vector + twiceCross * rotation.w + Vector3::Cross(axis, twiceCross);
}

Body CreateColliderBody(World& world, const SceneObjectDocument& object)
{
    const PhysicsComponent effective = EffectivePhysicsCollider(object);

    switch (effective.colliderType)
    {
    case ColliderType::Box:
        return world.CreateBox(MakeBoxDefinition(object, effective));

    case ColliderType::Sphere:
        return world.CreateSphere(MakeSphereDefinition(object, effective));

    case ColliderType::Capsule:
        return world.CreateCapsule(MakeCapsuleDefinition(object, effective));

    case ColliderType::ConvexHull:
    case ColliderType::Mesh:
        return world.CreateUnshaped({object.transform.position, OrientationFromEulerRadians(object.transform.rotation)},
            effective.bodyType);

    default:
        // ValidatePhysicsComponent already rejects unknown collider types.
        throw std::invalid_argument("Unsupported physics collider type.");
    }
}
}

ScenePhysicsSession::ScenePhysicsSession(const WorldConfig& config)
    : m_world(config), m_characterGravity(config.gravity.y)
{
}

ScenePhysicsSession::~ScenePhysicsSession()
{
    // Teardown discards overlap state; it never fabricates Exit events.
    m_pendingTriggerEvents.clear();
    m_triggerOverlaps.clear();
    m_triggerShapeOwners.clear();
    m_retiredTriggerPairs.clear();
    m_sensors.clear();
    // Controller observers, then their Kinematic hosts (controller triggers were in m_sensors).
    m_characterControllers.clear();
    m_sensorBodies.clear();
    // External readers may hold a locked shared reference. Release physical bodies
    // now, while the world lives, regardless of those wrapper references.
    for (auto& [objectID, body] : m_bodies)
    {
        body->Reset();
    }
    m_bodies.clear();
}

std::unique_ptr<ScenePhysicsSession> ScenePhysicsSession::Create(const SceneDocument& document,
    std::string* errorMessage, const WorldConfig& config)
{
    if (errorMessage)
    {
        errorMessage->clear();
    }
    try
    {
        // A parented document's whole forest is validated before native allocation. Simulation
        // components are root-only, so every registered body/trigger/controller uses its authored
        // local TRS as its world spawn pose; physics-free descendants register nothing. Flat
        // documents keep their existing registration checks and messages unchanged.
        const bool flat = std::all_of(document.objects.begin(), document.objects.end(),
            [](const SceneObjectDocument& object)
            {
                return object.parentID.empty();
            });
        SceneHierarchy::Forest hierarchy;

        if(!flat && !SceneHierarchy::Build(document.objects, hierarchy, errorMessage))
        {
            return nullptr;
        }

        // Nothing escapes until all bodies, ID associations and controllers have succeeded.
        // Controllers register last: spawn admission queries the completed solid world.
        auto session = std::unique_ptr<ScenePhysicsSession>(new ScenePhysicsSession(config));
        session->RegisterObjects(document);
        session->RegisterCharacterControllers(document);

        // Controllers always publish as moving solids; bodies only after opting in.
        for(const auto& [objectID, controller] : session->m_characterControllers)
        {
            session->m_movingSolidHistory.emplace(objectID, MovingSolidHistory{});
            session->MarkMovingSolidDiscontinuity(objectID, controller.pose);
        }

        return session;
    }
    catch (const std::exception& exception)
    {
        if (errorMessage)
        {
            *errorMessage = exception.what();
        }
        return nullptr;
    }
}

void ScenePhysicsSession::RegisterObjects(const SceneDocument& document)
{
    std::set<std::string> objectIDs;
    // Register in authored order, not map order, for repeatable Box3D insertion.
    for (const SceneObjectDocument& object : document.objects)
    {
        if (object.id.empty())
        {
            throw std::invalid_argument("Scene physics registration requires nonempty stable object IDs");
        }
        if (!objectIDs.insert(object.id).second)
        {
            throw std::invalid_argument("Duplicate scene physics object ID: " + object.id);
        }
        if(!object.physics && !object.triggerCollider)
        {
            continue;
        }

        try
        {
            if(object.triggerCollider)
            {
                std::string error;

                if(!ValidateTriggerColliderComponent(*object.triggerCollider, &error) ||
                    !IsFinite(object.transform.position) || !IsFinite(object.transform.rotation) ||
                    !IsFinite(object.transform.scale))
                {
                    throw std::invalid_argument("Trigger Collider: " +
                        (error.empty() ? std::string("authored transform must be finite") : error));
                }

                const auto effective = ScaleCollider(*object.triggerCollider, object.transform.scale);

                if(!ValidateTriggerColliderComponent(effective, &error))
                {
                    throw std::invalid_argument("Trigger Collider at the object's scale: " + error);
                }
            }

            // The body is stored only in this not-yet-returned session; a later failure
            // destroys the session, which releases every body before its world.
            if(object.physics)
            {
                auto body = std::make_shared<Body>(CreateColliderBody(m_world, object));
                m_objectIDsByContactKey.emplace(body->GetContactKey(), object.id);
                const bool awaitsShape = UsesCollisionGeometry(object.physics->colliderType);

                if(!awaitsShape)
                {
                    RegisterBodyShape(object.id, *body);
                }

                if(object.physics->generateContactEvents)
                {
                    m_contactNotificationObjects.insert(object.id);
                }

                if(awaitsShape)
                {
                    const PhysicsComponent effective = EffectivePhysicsCollider(object);
                    AwaitedShape awaited;
                    awaited.request = {object.id, effective.colliderType, effective.collisionLevel};
                    awaited.definition = {object.transform.scale, effective.density, effective.colliderLocalPositionOffset,
                        effective.friction, effective.restitution};
                    body->SetEnabled(false);
                    m_disabledObjects.insert(object.id);
                    m_awaitedCollisions.emplace(object.id, std::move(awaited));
                }

                m_bodies.emplace(object.id, std::move(body));
            }

            // A controller's Trigger Collider attaches to its Kinematic host at admission.
            if(object.triggerCollider && !object.characterController)
            {
                Body* host = nullptr;

                if(object.physics)
                {
                    host = m_bodies.at(object.id).get();
                }
                else
                {
                    Pose pose{object.transform.position, OrientationFromEulerRadians(object.transform.rotation)};
                    auto inserted = m_sensorBodies.emplace(object.id, m_world.CreateSensorBody(pose));
                    host = &inserted.first->second;
                }

                const auto effective = ScaleCollider(*object.triggerCollider, object.transform.scale);
                auto inserted = m_sensors.emplace(object.id, m_world.AttachSensor(*host, effective));
                m_triggerShapeOwners.emplace(inserted.first->second.GetShapeKey(), TriggerShapeOwner{object.id, true});
            }
        }
        catch (const std::exception& exception)
        {
            throw std::runtime_error("Physics registration failed for object " + object.id + ": " + exception.what());
        }
    }
}

void ScenePhysicsSession::RegisterBodyShape(const std::string& objectID, const Body& body)
{
    m_triggerShapeOwners.emplace(body.GetShapeKey(), TriggerShapeOwner{objectID, false});

    if(body.GetType() != BodyType::Static)
    {
        m_movingBodyShapes.emplace(body.GetShapeKey(), objectID);
    }
}

std::vector<ScenePhysicsSession::AwaitedCollision> ScenePhysicsSession::GetAwaitedCollisions() const
{
    std::vector<AwaitedCollision> awaited;
    awaited.reserve(m_awaitedCollisions.size());

    for(const auto& [objectID, shape] : m_awaitedCollisions)
    {
        if(!shape.abandoned)
        {
            awaited.push_back(shape.request);
        }
    }

    return awaited;
}

void ScenePhysicsSession::AbandonCollision(std::string_view objectID)
{
    if(const auto awaited = m_awaitedCollisions.find(objectID); awaited != m_awaitedCollisions.end() && !awaited->second.abandoned)
    {
        awaited->second.abandoned = true;
        ++m_abandonedCollisions;
    }
}

bool ScenePhysicsSession::AttachCollision(std::string_view objectID, std::shared_ptr<const CollisionGeometry> geometry,
    std::string* errorMessage)
{
    const auto awaited = m_awaitedCollisions.find(objectID);

    try
    {
        if(awaited == m_awaitedCollisions.end() || awaited->second.abandoned)
        {
            throw std::invalid_argument("Physics object " + std::string(objectID) + " does not wait for collision data.");
        }

        const auto wanted = awaited->second.request.type == ColliderType::ConvexHull ? CollisionGeometry::Kind::Hull :
            CollisionGeometry::Kind::Triangles;

        if(geometry && geometry->GetKind() != wanted)
        {
            throw std::invalid_argument("The collision data is of the other kind.");
        }

        Body& body = *m_bodies.at(awaited->first);
        m_world.AttachCollision(body, std::move(geometry), awaited->second.definition);
        RegisterBodyShape(awaited->first, body);

        // The attached trigger, if any, left the sensors' overlap lists with the body; one that was never in them needs no step first.
        if(awaited->second.enable)
        {
            EnableObject(awaited->first);
        }

        m_awaitedCollisions.erase(awaited);
        return true;
    }
    catch(const std::exception& exception)
    {
        if(errorMessage)
        {
            *errorMessage = exception.what();
        }

        return false;
    }
}

std::weak_ptr<const Body> ScenePhysicsSession::FindBody(std::string_view objectID) const
{
    const auto found = m_bodies.find(objectID);
    if (found == m_bodies.end())
    {
        return {};
    }
    return found->second;
}

std::size_t ScenePhysicsSession::GetBodyCount() const noexcept
{
    return m_bodies.size();
}

void ScenePhysicsSession::Step()
{
    // Controllers move against start-of-tick geometry; their hosts then take the accepted
    // poses, so this step's native sensor events describe those poses. After the single
    // native step, carry and recovery adjust controllers and hosts for the next step.
    // Moving-solid history describes this step: poses before any movement of it.
    RecordMovingSolidStepStart();
    MoveCharacterControllers();
    SynchronizeCharacterHosts();
    ApplyKinematicTargets();
    m_world.Step();
    ++m_completedSteps;
    ReconcileCharacterControllers();
    SynchronizeCharacterHosts();
    CaptureStepContactEvents();
    ProcessStepTriggerEvents(m_world.CollectSensorTouchEvents());

    // 7d: this step ran with every disabled shape out of the sensors' overlap lists; held enables apply now.
    m_disabledSinceStep.clear();

    for(const std::string& objectID : std::exchange(m_heldEnables, {}))
    {
        EnableObject(objectID);
    }
}

void ScenePhysicsSession::RegisterCharacterControllers(const SceneDocument& document)
{
    // Authored order for error reporting; runtime processing order is by stable ID.
    for(const SceneObjectDocument& object : document.objects)
    {
        if(!object.characterController)
        {
            continue;
        }

        const CharacterControllerComponent& component = *object.characterController;
        const std::string prefix = "Character Controller admission failed for object " + object.id + ": ";
        std::string error;

        // Stage 1: authored configuration and upright/yaw-only pose (CM.3 validation).
        if(object.physics)
        {
            throw std::invalid_argument(prefix + "a PhysicsComponent cannot share the object.");
        }

        if(!ValidateCharacterControllerTransform(component, object.transform, &error))
        {
            throw std::invalid_argument(prefix + error);
        }

        // Stage 2: runtime geometry and motion settings. Orientation never changes during
        // movement, so the rotated center offset is fixed. Capsule endpoints are exactly
        // upright; gravity and grounding use world +Y regardless of the authored yaw.
        CharacterControllerRuntime runtime;
        runtime.configuration = component;
        runtime.spawnPose = {object.transform.position, OrientationFromEulerRadians(object.transform.rotation)};
        runtime.pose = runtime.spawnPose;
        runtime.yaw = object.transform.rotation.y;
        runtime.centerOffset = RotateVector(runtime.spawnPose.orientation, component.localOffset);
        const float halfCylinder = component.capsuleCylinderHeight * 0.5f;
        auto& settings = runtime.settings;
        settings.queryCapsule = {{0.0f, -halfCylinder, 0.0f}, {0.0f, halfCylinder, 0.0f},
            component.capsuleRadius + component.collisionClearance};
        settings.solidRadius = component.capsuleRadius;
        settings.verticalGravity = m_characterGravity * component.gravityScale;
        settings.jumpSpeed = component.jumpSpeed;
        settings.walkableNormalY = std::cos(component.maximumWalkableSlope);
        settings.groundSnapDistance = component.groundSnapDistance;
        runtime.motion.center = runtime.spawnPose.position + runtime.centerOffset;

        // Stage 3: spawn occupancy and initial support. Casts ignore initial overlap and deep
        // overlap can yield no planes, so neither alone decides admission.
        AdmitCharacterSpawn(object.id, runtime);

        // Controllers are solid obstacles to one another: a spawn may not touch one admitted earlier.
        MoverCapsule guarded = settings.queryCapsule;
        guarded.radius += CharacterSpawnGuard;
        const auto admitted = CollectCharacterObstacles(object.id);
        const CharacterQueryScene scene{m_world, admitted};
        const std::size_t solidOverlaps = m_world.CountSolidOverlaps(runtime.motion.center, guarded);

        if(scene.CountSolidOverlaps(runtime.motion.center, guarded) != solidOverlaps)
        {
            throw std::invalid_argument("Character Controller admission failed for object " + object.id +
                ": spawn capsule overlaps or touches another Character Controller.");
        }

        runtime.motion.ground = EvaluateCharacterGround(scene, runtime.motion.center, settings.queryCapsule,
            settings.walkableNormalY);

        // Native presence: Kinematic host at the runtime pose, visitor-only observer matching
        // the solid capsule, and the authored Trigger Collider (its local offset/rotation are
        // in the host frame, so it follows the controller).
        runtime.host = m_world.CreateSensorBody(runtime.pose, BodyType::Kinematic);
        TriggerColliderComponent observerShape;
        observerShape.colliderType = ColliderType::Capsule;
        observerShape.capsuleRadius = component.capsuleRadius;
        observerShape.capsuleCylinderHeight = component.capsuleCylinderHeight;
        observerShape.colliderLocalPositionOffset = component.localOffset;
        runtime.observer = m_world.AttachSensor(runtime.host, observerShape);
        m_triggerShapeOwners.emplace(runtime.observer.GetShapeKey(), TriggerShapeOwner{object.id, false});

        if(object.triggerCollider)
        {
            const auto effective = ScaleCollider(*object.triggerCollider, object.transform.scale);
            auto inserted = m_sensors.emplace(object.id, m_world.AttachSensor(runtime.host, effective));
            m_triggerShapeOwners.emplace(inserted.first->second.GetShapeKey(), TriggerShapeOwner{object.id, true});
        }

        m_characterControllers.emplace(object.id, std::move(runtime));
    }
}

void ScenePhysicsSession::AdmitCharacterSpawn(const std::string& objectID, const CharacterControllerRuntime& runtime) const
{
    const std::string prefix = "Character Controller admission failed for object " + objectID + ": ";
    const auto& settings = runtime.settings;
    const Vector3 center = runtime.motion.center;
    const auto describe = [this](std::uint64_t shapeKey)
    {
        const auto owner = m_triggerShapeOwners.find(shapeKey);

        if(owner == m_triggerShapeOwners.end())
        {
            return std::string("unregistered solid geometry");
        }

        return "object " + owner->second.objectID;
    };

    // (a) Every shape within radius + clearance + guard must be classified; none means clear.
    MoverCapsule guarded = settings.queryCapsule;
    guarded.radius += CharacterSpawnGuard;
    const auto touchingKeys = m_world.CollectSolidOverlapKeys(center, guarded);

    if(touchingKeys.empty())
    {
        return;
    }

    // (b) The solid capsule shrunk by the contact tolerance must overlap nothing. This rejects
    // deep floor penetration and any real interpenetration, including plane-free deep cases.
    const float contactShrink = (std::min)(CharacterSpawnContactTolerance, settings.solidRadius * 0.5f);
    const MoverCapsule core{settings.queryCapsule.lowerCenter, settings.queryCapsule.upperCenter,
        settings.solidRadius - contactShrink};
    std::uint64_t penetratingShape = 0;

    if(m_world.CountSolidOverlaps(center, core, &penetratingShape) != 0)
    {
        throw std::invalid_argument(prefix + "spawn capsule penetrates " + describe(penetratingShape) +
            "; place it with clearance or resting floor contact (it is not moved automatically).");
    }

    // (c) Every touching shape must yield planes and every plane must be walkable floor
    // contact. Walls, ceilings, steep slopes and unclassifiable overlaps are rejected; one
    // upward plane never excuses another touching shape.
    const MoverPlaneQuery planes = m_world.CollideSolidMover(center, guarded, CharacterMovePlaneCapacity);

    if(planes.overflowCount != 0)
    {
        throw std::invalid_argument(prefix + "spawn contact has too many collision planes to classify.");
    }

    for(const std::uint64_t shapeKey : touchingKeys)
    {
        bool classified = false;

        for(const auto& plane : planes.planes)
        {
            if(plane.shapeKey != shapeKey)
            {
                continue;
            }

            classified = true;

            if(plane.normal.y < settings.walkableNormalY - CharacterWalkableNormalTolerance)
            {
                throw std::invalid_argument(prefix + "spawn capsule overlaps or touches non-walkable " +
                    describe(shapeKey) + "; place it with positive clearance (it is not moved automatically).");
            }
        }

        if(!classified)
        {
            throw std::invalid_argument(prefix + "spawn capsule overlaps " + describe(shapeKey) +
                " without a classifiable contact; place it with positive clearance.");
        }
    }
}

void ScenePhysicsSession::MoveCharacterControllers()
{
    const std::uint64_t step = m_completedSteps + 1;

    for(auto& [objectID, controller] : m_characterControllers)
    {
        // 7d: a disabled controller consumes this step's commands without moving.
        if(!m_disabledObjects.empty() && m_disabledObjects.contains(objectID))
        {
            controller.pendingVelocities.erase(step);
            controller.pendingJumps.erase(step);
            continue;
        }

        // Consume exactly this step's commands; absent commands mean no horizontal request.
        CharacterTickInput input;
        const auto command = controller.pendingVelocities.find(step);

        if(command != controller.pendingVelocities.end())
        {
            input.horizontalVelocity = command->second;
            controller.pendingVelocities.erase(command);
            controller.lastMovementCommandStep = step;
        }

        input.jumpRequested = controller.pendingJumps.erase(step) != 0;

        if(input.jumpRequested)
        {
            controller.lastJumpRequestStep = step;
        }

        // Limit speed in double precision so large finite inputs cannot overflow.
        Vector3& velocity = input.horizontalVelocity;
        const double speed = std::hypot(static_cast<double>(velocity.x), static_cast<double>(velocity.z));
        const double maximumSpeed = controller.configuration.maximumHorizontalSpeed;

        if(speed > maximumSpeed)
        {
            const double scale = maximumSpeed / speed;
            velocity = {static_cast<float>(velocity.x * scale), 0.0f, static_cast<float>(velocity.z * scale)};
        }

        const auto obstacles = CollectCharacterObstacles(objectID);
        const CharacterQueryScene scene{m_world, obstacles};

        try
        {
            controller.lastResult = SimulateCharacterTick(scene, controller.settings, input, controller.motion);
        }
        catch(const std::exception& exception)
        {
            throw std::runtime_error("Character Controller movement failed for object " + objectID + ": " +
                exception.what());
        }

        // Failure statuses resolve to zero, so the last accepted pose is kept. Accumulating the
        // resolved displacement (as CM.6 did) keeps a stationary pose bitwise at its spawn value.
        controller.pose.position = controller.pose.position + controller.lastResult.resolvedDisplacement;

        controller.contactOrigin = controller.motion.center;

        // Record a moving support's pose before the native step moves it.
        controller.support.reset();
        const auto& ground = controller.motion.ground;
        const auto supportOwner = m_movingBodyShapes.find(ground.shapeKey);

        if(ground.grounded && supportOwner != m_movingBodyShapes.end())
        {
            controller.support = CharacterControllerRuntime::MovingSupport{supportOwner->second,
                m_bodies.at(supportOwner->second)->GetPose()};
        }
    }
}

std::vector<CharacterObstacle> ScenePhysicsSession::CollectCharacterObstacles(std::string_view excludedObjectID) const
{
    std::vector<CharacterObstacle> obstacles;
    obstacles.reserve(m_characterControllers.size());

    for(const auto& [objectID, controller] : m_characterControllers)
    {
        if(objectID == excludedObjectID || (!m_disabledObjects.empty() && m_disabledObjects.contains(objectID)))
        {
            continue;
        }

        const auto& query = controller.settings.queryCapsule;
        obstacles.push_back({controller.motion.center, {query.lowerCenter, query.upperCenter,
            controller.settings.solidRadius}});
    }

    return obstacles;
}

void ScenePhysicsSession::SynchronizeCharacterHosts()
{
    for(auto& [objectID, controller] : m_characterControllers)
    {
        if(m_disabledObjects.empty() || !m_disabledObjects.contains(objectID))
        {
            controller.host.SetKinematicPose(controller.pose);
        }
    }
}

void ScenePhysicsSession::ReconcileCharacterControllers()
{
    for(auto& [objectID, controller] : m_characterControllers)
    {
        if(!m_disabledObjects.empty() && m_disabledObjects.contains(objectID))
        {
            continue;
        }

        const auto obstacles = CollectCharacterObstacles(objectID);
        const CharacterQueryScene scene{m_world, obstacles};
        auto& result = controller.lastResult;
        const Vector3 before = controller.motion.center;
        controller.carrierObjectID.clear();

        try
        {
            // Carry: translation of the support recorded before the step (rotation is not carried).
            if(controller.support)
            {
                const auto body = m_bodies.find(controller.support->objectID);

                if(body != m_bodies.end())
                {
                    const Vector3 supportDisplacement = body->second->GetPose().position -
                        controller.support->poseBeforeStep.position;
                    result.carriedDisplacement = CarryCharacter(scene, controller.settings, controller.motion,
                        supportDisplacement);
                    controller.carrierObjectID = controller.support->objectID;
                }
            }

            // Recovery: bounded push-out from solids that moved into the controller.
            result.recovery = RecoverCharacterOverlap(scene, controller.settings, controller.motion,
                result.recoveryDisplacement);
            controller.motion.ground = EvaluateCharacterGround(scene, controller.motion.center,
                controller.settings.queryCapsule, controller.settings.walkableNormalY);
        }
        catch(const std::exception& exception)
        {
            throw std::runtime_error("Character Controller reconciliation failed for object " + objectID + ": " +
                exception.what());
        }

        result.ground = controller.motion.ground;
        controller.pose.position = controller.pose.position + (controller.motion.center - before);
        controller.support.reset();
    }
}

std::size_t ScenePhysicsSession::GetCharacterControllerCount() const noexcept
{
    return m_characterControllers.size();
}

std::optional<Pose> ScenePhysicsSession::FindCharacterControllerPose(std::string_view objectID) const
{
    const auto found = m_characterControllers.find(objectID);

    if(found == m_characterControllers.end())
    {
        return std::nullopt;
    }

    return found->second.pose;
}

std::optional<CharacterMotionState> ScenePhysicsSession::FindCharacterMotionState(std::string_view objectID) const
{
    const auto found = m_characterControllers.find(objectID);

    if(found == m_characterControllers.end())
    {
        return std::nullopt;
    }

    return found->second.motion;
}

const CharacterMoveResult* ScenePhysicsSession::FindLastCharacterMoveResult(std::string_view objectID) const
{
    const auto found = m_characterControllers.find(objectID);

    if(found == m_characterControllers.end())
    {
        return nullptr;
    }

    return &found->second.lastResult;
}

bool ScenePhysicsSession::SubmitCharacterMovement(std::string_view objectID, std::uint64_t fixedStep,
    Vector3 desiredHorizontalVelocity, std::string* errorMessage)
{
    const auto fail = [errorMessage](std::string message)
    {
        if(errorMessage)
        {
            *errorMessage = std::move(message);
        }

        return false;
    };

    const auto controller = m_characterControllers.find(objectID);

    if(controller == m_characterControllers.end())
    {
        return fail("No Character Controller is registered for object " + std::string(objectID) + ".");
    }

    if(fixedStep <= m_completedSteps)
    {
        return fail("Character movement targets a fixed step that has already run.");
    }

    if(fixedStep - m_completedSteps > MaximumCharacterCommandLeadSteps)
    {
        return fail("Character movement targets a fixed step beyond the bounded command window.");
    }

    if(!IsFinite(desiredHorizontalVelocity) || desiredHorizontalVelocity.y != 0.0f)
    {
        return fail("Character movement velocity must be finite and horizontal (y = 0).");
    }

    controller->second.pendingVelocities.insert_or_assign(fixedStep, desiredHorizontalVelocity);

    if(errorMessage)
    {
        errorMessage->clear();
    }

    return true;
}

bool ScenePhysicsSession::SetCharacterYaw(std::string_view objectID, float yaw, std::string* errorMessage)
{
    if(m_disabledObjects.contains(objectID))
    {
        if(errorMessage)
        {
            *errorMessage = "Character Controller " + std::string(objectID) + " is disabled.";
        }

        return false;
    }

    const auto fail = [errorMessage](std::string message)
    {
        if(errorMessage)
        {
            *errorMessage = std::move(message);
        }

        return false;
    };

    const auto controller = m_characterControllers.find(objectID);

    if(controller == m_characterControllers.end())
    {
        return fail("No Character Controller is registered for object " + std::string(objectID) + ".");
    }

    if(!std::isfinite(yaw))
    {
        return fail("Character yaw must be finite.");
    }

    auto& runtime = controller->second;
    const Vector3& offset = runtime.configuration.localOffset;

    // Rotating a sideways offset would swing the capsule into geometry without a sweep.
    if(offset.x != 0.0f || offset.z != 0.0f)
    {
        return fail("Character yaw requires a capsule without a sideways local offset (x and z must be 0).");
    }

    Pose rotated = runtime.pose;
    rotated.orientation = OrientationFromEulerRadians({0.0f, yaw, 0.0f});
    std::string error;

    if(!ValidateRuntimePose(rotated, &error))
    {
        return fail("Character yaw produced an invalid pose: " + error);
    }

    // The vertical offset is unchanged by a rotation about Y, so the capsule center stays put.
    runtime.host.SetKinematicPose(rotated);
    runtime.pose = rotated;
    runtime.yaw = yaw;

    if(errorMessage)
    {
        errorMessage->clear();
    }

    return true;
}

std::optional<float> ScenePhysicsSession::GetCharacterYaw(std::string_view objectID) const
{
    const auto controller = m_characterControllers.find(objectID);
    return controller == m_characterControllers.end() ? std::nullopt : std::optional<float>(controller->second.yaw);
}

bool ScenePhysicsSession::SubmitCharacterJump(std::string_view objectID, std::uint64_t fixedStep,
    std::string* errorMessage)
{
    const auto fail = [errorMessage](std::string message)
    {
        if(errorMessage)
        {
            *errorMessage = std::move(message);
        }

        return false;
    };

    const auto controller = m_characterControllers.find(objectID);

    if(controller == m_characterControllers.end())
    {
        return fail("No Character Controller is registered for object " + std::string(objectID) + ".");
    }

    if(fixedStep <= m_completedSteps)
    {
        return fail("Character jump targets a fixed step that has already run.");
    }

    if(fixedStep - m_completedSteps > MaximumCharacterCommandLeadSteps)
    {
        return fail("Character jump targets a fixed step beyond the bounded command window.");
    }

    controller->second.pendingJumps.insert(fixedStep);

    if(errorMessage)
    {
        errorMessage->clear();
    }

    return true;
}

void ScenePhysicsSession::RetireTriggerShape(std::uint64_t shapeKey)
{
    // Native Ends for a destroyed shape are discarded as invalid, so its contributions must be
    // erased explicitly before destruction; otherwise the pair would stay occupied forever.
    for(auto& [objectPair, contributions] : m_triggerOverlaps)
    {
        const std::size_t before = contributions.size();
        std::erase_if(contributions, [shapeKey](const TriggerShapePair& contribution)
        {
            return contribution.first == shapeKey || contribution.second == shapeKey;
        });

        if(before != 0 && contributions.empty())
        {
            m_retiredTriggerPairs.insert(objectPair);
        }
    }

    m_triggerShapeOwners.erase(shapeKey);
}

std::vector<CharacterControllerDiagnostics> ScenePhysicsSession::CaptureCharacterDiagnostics() const
{
    std::vector<CharacterControllerDiagnostics> snapshot;
    snapshot.reserve(m_characterControllers.size());

    for(const auto& [objectID, controller] : m_characterControllers)
    {
        CharacterControllerDiagnostics diagnostics;
        const auto& result = controller.lastResult;
        diagnostics.objectID = objectID;
        diagnostics.pose = controller.pose;
        diagnostics.capsuleCenter = controller.motion.center;
        diagnostics.capsuleRadius = controller.configuration.capsuleRadius;
        diagnostics.capsuleCylinderHeight = controller.configuration.capsuleCylinderHeight;
        diagnostics.verticalVelocity = controller.motion.verticalVelocity;
        diagnostics.ground = controller.motion.ground;

        if(diagnostics.ground.grounded)
        {
            const auto owner = m_triggerShapeOwners.find(diagnostics.ground.shapeKey);

            if(owner != m_triggerShapeOwners.end())
            {
                diagnostics.groundObjectID = owner->second.objectID;
            }
        }

        diagnostics.lastMovementCommandStep = controller.lastMovementCommandStep;
        diagnostics.lastJumpRequestStep = controller.lastJumpRequestStep;
        diagnostics.lastStatus = result.status;
        diagnostics.lastJumpOutcome = result.jumpOutcome;
        diagnostics.stepped = result.stepped;
        diagnostics.snapped = result.snapped;
        diagnostics.recovery = result.recovery;
        diagnostics.carriedDisplacement = result.carriedDisplacement;
        diagnostics.recoveryDisplacement = result.recoveryDisplacement;
        diagnostics.carrierObjectID = controller.carrierObjectID;
        diagnostics.contactCount = result.contacts.size();

        // Bounded copy; contact points become world positions.
        const std::size_t copied = (std::min)(result.contacts.size(), MaximumCharacterDiagnosticContacts);
        diagnostics.contacts.reserve(copied);

        for(std::size_t index = 0; index < copied; ++index)
        {
            MoverPlane contact = result.contacts[index];
            contact.point = controller.contactOrigin + contact.point;
            diagnostics.contacts.push_back(contact);
        }

        diagnostics.observerRegistered = controller.observer.IsValid() &&
            m_triggerShapeOwners.contains(controller.observer.GetShapeKey());
        diagnostics.ownsTriggerCollider = m_sensors.contains(objectID);
        snapshot.push_back(std::move(diagnostics));
    }

    return snapshot;
}

bool ScenePhysicsSession::IsTriggerOverlapping(std::string_view triggerObjectID, std::string_view otherObjectID) const
{
    const auto found = m_triggerOverlaps.find({std::string(triggerObjectID), std::string(otherObjectID)});
    return found != m_triggerOverlaps.end() && !found->second.empty();
}

bool ScenePhysicsSession::RetireCharacterController(std::string_view objectID, std::string* errorMessage)
{
    const auto controller = m_characterControllers.find(objectID);

    if(controller == m_characterControllers.end())
    {
        if(errorMessage)
        {
            *errorMessage = "No Character Controller is registered for object " + std::string(objectID) + ".";
        }

        return false;
    }

    // Retire contributions first, then destroy sensors before their host.
    RetireTriggerShape(controller->second.observer.GetShapeKey());
    const auto ownedTrigger = m_sensors.find(objectID);

    if(ownedTrigger != m_sensors.end())
    {
        RetireTriggerShape(ownedTrigger->second.GetShapeKey());
        m_sensors.erase(ownedTrigger);
    }

    m_movingSolidHistory.erase(controller->first);
    m_characterControllers.erase(controller);
    return true;
}

bool ScenePhysicsSession::ReplaceCharacterObserver(std::string_view objectID, std::string* errorMessage)
{
    const auto controller = m_characterControllers.find(objectID);

    if(controller == m_characterControllers.end())
    {
        if(errorMessage)
        {
            *errorMessage = "No Character Controller is registered for object " + std::string(objectID) + ".";
        }

        return false;
    }

    auto& runtime = controller->second;
    TriggerColliderComponent observerShape;
    observerShape.colliderType = ColliderType::Capsule;
    observerShape.capsuleRadius = runtime.configuration.capsuleRadius;
    observerShape.capsuleCylinderHeight = runtime.configuration.capsuleCylinderHeight;
    observerShape.colliderLocalPositionOffset = runtime.configuration.localOffset;

    // Create the replacement first so a failure leaves the old observer and its occupancy intact.
    Sensor replacement = m_world.AttachSensor(runtime.host, observerShape);
    RetireTriggerShape(runtime.observer.GetShapeKey());
    runtime.observer = std::move(replacement);
    m_triggerShapeOwners.emplace(runtime.observer.GetShapeKey(), TriggerShapeOwner{std::string(objectID), false});
    return true;
}

bool ScenePhysicsSession::IsRegistered(std::string_view objectID) const
{
    return m_bodies.contains(objectID) || m_sensorBodies.contains(objectID) || m_characterControllers.contains(objectID);
}

bool ScenePhysicsSession::AddObjects(const SceneDocument& objects, bool presented, std::string* errorMessage)
{
    if(errorMessage)
    {
        errorMessage->clear();
    }

    std::set<std::string, std::less<>> added;
    bool registering = false;

    try
    {
        // Validated before any native allocation; registration (RegisterObjects, RegisterCharacterControllers) validates the
        // components and transforms and rejects duplicate IDs inside the call, exactly as at Create.
        for(const SceneObjectDocument& object : objects.objects)
        {
            if(!object.parentID.empty())
            {
                throw std::invalid_argument("An added physics object must be a root object: " + object.id + ".");
            }

            if(!object.physics && !object.triggerCollider && !object.characterController)
            {
                throw std::invalid_argument("An added physics object registers nothing: " + object.id + ".");
            }

            if(IsRegistered(object.id))
            {
                throw std::invalid_argument("Physics object " + object.id + " is already registered.");
            }

            if(!added.insert(object.id).second)
            {
                throw std::invalid_argument("Duplicate scene physics object ID: " + object.id);
            }
        }

        // A re-added object's contact opt-in is its new component's (a removal keeps the old one).
        for(const std::string& objectID : added)
        {
            m_contactNotificationObjects.erase(objectID);
        }

        registering = true;
        RegisterObjects(objects);
        RegisterCharacterControllers(objects);

        // As at Create: controllers always publish as moving solids.
        for(const std::string& objectID : added)
        {
            const auto controller = m_characterControllers.find(objectID);

            if(controller != m_characterControllers.end())
            {
                m_movingSolidHistory.emplace(objectID, MovingSolidHistory{});
                MarkMovingSolidDiscontinuity(objectID, controller->second.pose);
            }
        }

        if(!presented)
        {
            m_unpresentedObjects.insert(added.begin(), added.end());
        }

        return true;
    }
    catch(const std::exception& exception)
    {
        if(registering)
        {
            Unregister(added);
        }

        if(errorMessage)
        {
            *errorMessage = exception.what();
        }

        return false;
    }
}

bool ScenePhysicsSession::RemoveObjects(std::span<const std::string> objectIDs, RemovalEvents* removalEvents,
    std::string* errorMessage)
{
    if(errorMessage)
    {
        errorMessage->clear();
    }

    try
    {
        std::set<std::string, std::less<>> removed;

        for(const std::string& objectID : objectIDs)
        {
            if(!IsRegistered(objectID))
            {
                throw std::invalid_argument("No physics object is registered for object " + objectID + ".");
            }

            removed.insert(objectID);
        }

        // Every open pair of a removed object ends before the next step; the destruction below cannot fail.
        RemovalEvents events = CloseOpenPairs(removed);
        const auto opted = std::move(m_contactNotificationObjects);
        Unregister(removed);
        m_contactNotificationObjects = std::move(opted);

        if(removalEvents)
        {
            *removalEvents = std::move(events);
        }

        return true;
    }
    catch(const std::exception& exception)
    {
        if(errorMessage)
        {
            *errorMessage = exception.what();
        }

        return false;
    }
}

ScenePhysicsSession::RemovalEvents ScenePhysicsSession::CloseOpenPairs(const std::set<std::string, std::less<>>& objectIDs)
{
    const auto involves = [&](const std::pair<std::string, std::string>& pair)
    {
        return objectIDs.contains(pair.first) || objectIDs.contains(pair.second);
    };

    RemovalEvents events;

    for(const auto& [pair, count] : m_touchingContactCounts)
    {
        if(involves(pair))
        {
            events.contacts.push_back({m_completedSteps + 1, ContactEventType::End, pair.first, pair.second});
        }
    }

    // A retired pair (emptied, Exit due at the next step) is still in m_triggerOverlaps: it ends here instead.
    for(const auto& [pair, contributions] : m_triggerOverlaps)
    {
        if(involves(pair))
        {
            events.triggers.push_back({m_completedSteps + 1, TriggerEventType::Exit, pair.first, pair.second});
        }
    }

    std::sort(events.contacts.begin(), events.contacts.end(), ContactEventPrecedes);
    std::sort(events.triggers.begin(), events.triggers.end(), TriggerEventPrecedes);
    m_pendingContactEvents.reserve(m_pendingContactEvents.size() + events.contacts.size());
    m_pendingTriggerEvents.reserve(m_pendingTriggerEvents.size() + events.triggers.size());
    RemovalEvents returned = events;

    // Commit. Pending events all precede completed + 1, so appending keeps both queues in publication order. A native End of a
    // closed pair (a destroyed contact) finds no touching count and changes nothing.
    m_pendingContactEvents.insert(m_pendingContactEvents.end(), events.contacts.begin(), events.contacts.end());
    m_pendingTriggerEvents.insert(m_pendingTriggerEvents.end(), events.triggers.begin(), events.triggers.end());
    std::erase_if(m_touchingContactCounts, [&](const auto& entry) { return involves(entry.first); });
    std::erase_if(m_triggerOverlaps, [&](const auto& entry) { return involves(entry.first); });
    std::erase_if(m_retiredTriggerPairs, [&](const auto& pair) { return involves(pair); });
    return returned;
}

bool ScenePhysicsSession::IsObjectEnabled(std::string_view objectID) const
{
    return !m_disabledObjects.contains(objectID);
}

void ScenePhysicsSession::SetNativeEnabled(const std::string& objectID, bool enabled)
{
    // Sensors live on their host bodies and follow them.
    if(const auto body = m_bodies.find(objectID); body != m_bodies.end())
    {
        body->second->SetEnabled(enabled);
    }

    if(const auto host = m_sensorBodies.find(objectID); host != m_sensorBodies.end())
    {
        host->second.SetEnabled(enabled);
    }

    if(const auto controller = m_characterControllers.find(objectID); controller != m_characterControllers.end())
    {
        controller->second.host.SetEnabled(enabled);
    }
}

void ScenePhysicsSession::EnableObject(const std::string& objectID)
{
    SetNativeEnabled(objectID, true);
    m_disabledObjects.erase(objectID);

    // A participant resumes without history.
    if(m_movingSolidHistory.contains(objectID))
    {
        MarkMovingSolidDiscontinuity(objectID, GetParticipantPose(objectID));
    }
}

bool ScenePhysicsSession::SetObjectsEnabled(std::span<const std::string> objectIDs, bool enabled, RemovalEvents* endedEvents,
    std::string* errorMessage)
{
    if(errorMessage)
    {
        errorMessage->clear();
    }

    if(endedEvents)
    {
        *endedEvents = {};
    }

    try
    {
        std::set<std::string, std::less<>> objects;

        for(const std::string& objectID : objectIDs)
        {
            if(!IsRegistered(objectID))
            {
                throw std::invalid_argument("No physics object is registered for object " + objectID + ".");
            }

            objects.insert(objectID);
        }

        if(enabled)
        {
            for(const std::string& objectID : objects)
            {
                if(!m_disabledObjects.contains(objectID))
                {
                    continue;
                }

                if(const auto awaited = m_awaitedCollisions.find(objectID); awaited != m_awaitedCollisions.end())
                {
                    awaited->second.enable = true;
                    continue;
                }

                if(m_disabledSinceStep.contains(objectID))
                {
                    m_heldEnables.insert(objectID);
                }
                else
                {
                    EnableObject(objectID);
                }
            }

            return true;
        }

        // Disable: a held enable is cancelled (the object never left the disabled state); the rest close their pairs first.
        std::set<std::string, std::less<>> disabling;

        for(const std::string& objectID : objects)
        {
            m_heldEnables.erase(objectID);

            if(const auto awaited = m_awaitedCollisions.find(objectID); awaited != m_awaitedCollisions.end())
            {
                awaited->second.enable = false;
            }

            if(!m_disabledObjects.contains(objectID))
            {
                disabling.insert(objectID);
            }
        }

        RemovalEvents events = CloseOpenPairs(disabling);

        for(const std::string& objectID : disabling)
        {
            SetNativeEnabled(objectID, false);
            m_disabledObjects.insert(objectID);
            m_disabledSinceStep.insert(objectID);
        }

        if(endedEvents)
        {
            *endedEvents = std::move(events);
        }

        return true;
    }
    catch(const std::exception& exception)
    {
        if(errorMessage)
        {
            *errorMessage = exception.what();
        }

        return false;
    }
}

void ScenePhysicsSession::Unregister(const std::set<std::string, std::less<>>& objectIDs) noexcept
{
    const auto named = [&](const std::string& objectID)
    {
        return objectIDs.contains(objectID);
    };
    const auto involves = [&](const auto& pair)
    {
        return named(pair.first) || named(pair.second);
    };

    // Identity first: native Ends of the destroyed shapes then name no object and are dropped.
    std::erase_if(m_triggerShapeOwners, [&](const auto& entry) { return named(entry.second.objectID); });
    std::erase_if(m_objectIDsByContactKey, [&](const auto& entry) { return named(entry.second); });
    std::erase_if(m_movingBodyShapes, [&](const auto& entry) { return named(entry.second); });
    std::erase_if(m_touchingContactCounts, [&](const auto& entry) { return involves(entry.first); });
    std::erase_if(m_triggerOverlaps, [&](const auto& entry) { return involves(entry.first); });
    std::erase_if(m_retiredTriggerPairs, [&](const auto& pair) { return involves(pair); });

    for(const std::string& objectID : objectIDs)
    {
        m_contactNotificationObjects.erase(objectID);
        m_unpresentedObjects.erase(objectID);
        m_disabledObjects.erase(objectID);
        m_disabledSinceStep.erase(objectID);
        m_heldEnables.erase(objectID);

        if(const auto awaited = m_awaitedCollisions.find(objectID); awaited != m_awaitedCollisions.end())
        {
            m_abandonedCollisions -= awaited->second.abandoned ? 1 : 0;
            m_awaitedCollisions.erase(awaited);
        }

        m_kinematicVelocities.erase(objectID);
        m_pendingKinematicTargets.erase(objectID);
        m_movingKinematicBodies.erase(objectID);
        m_movingSolidHistory.erase(objectID);
    }

    // Controllers standing on or carried by a removed object lose that support.
    for(auto& [objectID, controller] : m_characterControllers)
    {
        if(controller.support && named(controller.support->objectID))
        {
            controller.support.reset();
        }

        if(named(controller.carrierObjectID))
        {
            controller.carrierObjectID.clear();
        }
    }

    // Native presence: sensors before their hosts; a controller's observer before its host (member order).
    for(const std::string& objectID : objectIDs)
    {
        m_sensors.erase(objectID);
    }

    for(const std::string& objectID : objectIDs)
    {
        m_characterControllers.erase(objectID);
        m_sensorBodies.erase(objectID);
        const auto body = m_bodies.find(objectID);

        if(body != m_bodies.end())
        {
            body->second->Reset();
            m_bodies.erase(body);
        }
    }
}

std::uint64_t ScenePhysicsSession::GetCompletedStepCount() const noexcept
{
    return m_completedSteps;
}

std::vector<ContactEvent> ScenePhysicsSession::TakeContactEvents()
{
    return std::exchange(m_pendingContactEvents, {});
}

std::vector<TriggerEvent> ScenePhysicsSession::TakeTriggerEvents()
{
    return std::exchange(m_pendingTriggerEvents, {});
}

void ScenePhysicsSession::ProcessStepTriggerEvents(const std::vector<SensorTouchEvent>& observations)
{
    struct ShapeTransitions
    {
        std::set<TriggerShapePair> begins;
        std::set<TriggerShapePair> ends;
    };

    std::map<TriggerObjectPair, ShapeTransitions> transitions;

    for(const auto& observation : observations)
    {
        const auto sensor = m_triggerShapeOwners.find(observation.sensorShapeKey);
        const auto visitor = m_triggerShapeOwners.find(observation.visitorShapeKey);

        if(sensor == m_triggerShapeOwners.end() || visitor == m_triggerShapeOwners.end() ||
            !sensor->second.sensor || sensor->second.objectID == visitor->second.objectID ||
            !m_world.IsShapeKeyValid(observation.sensorShapeKey) || !m_world.IsShapeKeyValid(observation.visitorShapeKey))
        {
            continue;
        }

        auto& pair = transitions[{sensor->second.objectID, visitor->second.objectID}];
        const TriggerShapePair contribution{observation.sensorShapeKey, observation.visitorShapeKey};
        (observation.began ? pair.begins : pair.ends).insert(contribution);
    }

    // Pairs emptied by same-session retirement: Exit now unless a replacement began this step.
    for(const auto& retiredPair : m_retiredTriggerPairs)
    {
        transitions[retiredPair];
    }

    m_retiredTriggerPairs.clear();
    std::vector<TriggerEvent> stepEvents;

    for(const auto& [objectPair, changes] : transitions)
    {
        const auto previous = m_triggerOverlaps.find(objectPair);
        const bool wasOverlapping = previous != m_triggerOverlaps.end();
        auto& active = m_triggerOverlaps[objectPair];

        // Treat a complete step as one batch. Duplicate observations collapse in sets.
        // A contribution in both sets preserves its prior membership: the API supplies
        // no within-step chronology from which to infer a transient Enter/Exit.
        for(const auto& contribution : changes.ends)
        {
            if(!changes.begins.contains(contribution))
            {
                active.erase(contribution);
            }
        }

        for(const auto& contribution : changes.begins)
        {
            if(!changes.ends.contains(contribution))
            {
                active.insert(contribution);
            }
        }

        const bool isOverlapping = !active.empty();

        if(wasOverlapping != isOverlapping)
        {
            stepEvents.push_back({m_completedSteps, isOverlapping ? TriggerEventType::Enter : TriggerEventType::Exit,
                objectPair.first, objectPair.second});
        }

        if(!isOverlapping)
        {
            m_triggerOverlaps.erase(objectPair);
        }
    }

    std::sort(stepEvents.begin(), stepEvents.end(), TriggerEventPrecedes);
    m_pendingTriggerEvents.insert(m_pendingTriggerEvents.end(), stepEvents.begin(), stepEvents.end());
}

std::vector<ContactNotification> ScenePhysicsSession::SelectContactNotifications(
    const std::vector<ContactEvent>& contactEvents) const
{
    std::vector<ContactNotification> notifications;

    for(const ContactEvent& contactEvent : contactEvents)
    {
        // Eligibility follows the participant, not its canonical A/B position.
        const bool notifyObjectA = m_contactNotificationObjects.contains(contactEvent.objectA);
        const bool notifyObjectB = m_contactNotificationObjects.contains(contactEvent.objectB);

        if(!notifyObjectA && !notifyObjectB)
        {
            continue;
        }

        notifications.push_back({contactEvent, notifyObjectA, notifyObjectB});
    }

    return notifications;
}

void ScenePhysicsSession::CaptureStepContactEvents()
{
    // Map native transitions to canonical object pairs; unknown keys and self-pairs are
    // ignored. Ends are applied before begins so an end-then-begin within one step stays
    // balanced in the per-pair count.
    struct PairTransition
    {
        std::pair<std::string, std::string> objectPair;
        bool began;
    };

    std::vector<PairTransition> endTransitions;
    std::vector<PairTransition> beginTransitions;

    for(const ContactTouchEvent& touchEvent : m_world.CollectContactTouchEvents())
    {
        const auto objectA = m_objectIDsByContactKey.find(touchEvent.bodyKeyA);
        const auto objectB = m_objectIDsByContactKey.find(touchEvent.bodyKeyB);

        if(objectA == m_objectIDsByContactKey.end() || objectB == m_objectIDsByContactKey.end())
        {
            continue;
        }

        if(objectA->second == objectB->second)
        {
            continue;
        }

        auto objectPair = std::minmax(objectA->second, objectB->second);
        PairTransition transition{{objectPair.first, objectPair.second}, touchEvent.began};

        if(touchEvent.began)
        {
            beginTransitions.push_back(std::move(transition));
        }
        else
        {
            endTransitions.push_back(std::move(transition));
        }
    }

    std::vector<ContactEvent> stepEvents;

    for(const PairTransition& transition : endTransitions)
    {
        auto touching = m_touchingContactCounts.find(transition.objectPair);

        // An End without a matching Begin cannot change object-level state.
        if(touching == m_touchingContactCounts.end())
        {
            continue;
        }

        --touching->second;

        if(touching->second == 0)
        {
            m_touchingContactCounts.erase(touching);
            stepEvents.push_back({m_completedSteps, ContactEventType::End,
                transition.objectPair.first, transition.objectPair.second});
        }
    }

    for(const PairTransition& transition : beginTransitions)
    {
        const int touchingContacts = ++m_touchingContactCounts[transition.objectPair];

        if(touchingContacts == 1)
        {
            stepEvents.push_back({m_completedSteps, ContactEventType::Begin,
                transition.objectPair.first, transition.objectPair.second});
        }
    }

    // Native event order is not part of the contract; publish in a deterministic order.
    std::sort(stepEvents.begin(), stepEvents.end(), ContactEventPrecedes);
    m_pendingContactEvents.insert(m_pendingContactEvents.end(), stepEvents.begin(), stepEvents.end());
}

std::optional<RuntimePoseSnapshot> ScenePhysicsSession::CapturePoses(std::string* errorMessage) const
{
    return CapturePoseSubset(true, errorMessage);
}

std::optional<RuntimePoseSnapshot> ScenePhysicsSession::CaptureUnpresentedPoses(std::string* errorMessage) const
{
    return CapturePoseSubset(false, errorMessage);
}

std::optional<RuntimePoseSnapshot> ScenePhysicsSession::CapturePoseSubset(bool presented, std::string* errorMessage) const
{
    if (errorMessage)
    {
        errorMessage->clear();
    }
    try
    {
        // 7c: presented objects, or the unpresented ones (none unless objects were added unpresented).
        const auto included = [&](const std::string& objectID)
        {
            return presented ? m_unpresentedObjects.empty() || !m_unpresentedObjects.contains(objectID) :
                m_unpresentedObjects.contains(objectID);
        };

        RuntimePoseSnapshot snapshot;

        if (!presented && m_unpresentedObjects.empty())
        {
            return snapshot;
        }

        snapshot.m_entries.reserve(m_bodies.size() + m_characterControllers.size());
        // The map already provides deterministic stable-ID order. No sorting,
        // body ownership, or authored transform copies are needed in the result.
        for (const auto& [objectID, body] : m_bodies)
        {
            if (!included(objectID))
            {
                continue;
            }

            try
            {
                const Pose pose = body->GetPose();
                std::string validationError;
                if (!ValidateRuntimePose(pose, &validationError))
                {
                    throw std::runtime_error(validationError);
                }
                snapshot.m_entries.push_back({objectID, pose});
            }
            catch (const std::exception& exception)
            {
                throw std::runtime_error("Physics pose capture failed for object " + objectID + ": " + exception.what());
            }
        }

        // Controller poses join the same snapshot: Physics and controllers are exclusive per
        // object, so each object ID still has exactly one runtime pose owner.
        for(const auto& [objectID, controller] : m_characterControllers)
        {
            if(!included(objectID))
            {
                continue;
            }

            std::string validationError;

            if(!ValidateRuntimePose(controller.pose, &validationError))
            {
                throw std::runtime_error("Character Controller pose capture failed for object " + objectID + ": " +
                    validationError);
            }

            snapshot.m_entries.push_back({objectID, controller.pose});
        }

        std::sort(snapshot.m_entries.begin(), snapshot.m_entries.end(),
            [](const RuntimePoseEntry& left, const RuntimePoseEntry& right)
        {
            return left.objectID < right.objectID;
        });
        return snapshot;
    }
    catch (const std::exception& exception)
    {
        if (errorMessage)
        {
            *errorMessage = exception.what();
        }
        return std::nullopt;
    }
}
}

namespace Physics
{
namespace
{
// Smallest angle (radians) of the rotation taking one unit quaternion to another.
float RotationAngleBetween(const Quaternion& from, const Quaternion& to)
{
    const float dot = from.x * to.x + from.y * to.y + from.z * to.z + from.w * to.w;
    return 2.0f * std::acos(std::min(std::fabs(dot), 1.0f));
}

MovingSolidShape CaptureBodyShape(const Body& body)
{
    MovingSolidShape shape;
    shape.type = body.GetColliderType();

    switch(shape.type)
    {
    case ColliderType::Box:
    {
        const BoxProperties box = body.GetBoxProperties();
        shape.center = box.localPositionOffset;
        shape.halfExtents = box.halfExtents;
        break;
    }

    case ColliderType::Sphere:
    {
        const SphereProperties sphere = body.GetSphereProperties();
        shape.center = sphere.localPositionOffset;
        shape.radius = sphere.radius;
        break;
    }

    case ColliderType::ConvexHull:
        shape.type = ColliderType::Box;
        body.GetHullBounds(shape.center, shape.halfExtents);
        break;

    case ColliderType::Mesh:
        throw std::logic_error("A Mesh collider does not move");

    case ColliderType::Capsule:
    {
        const CapsuleProperties capsule = body.GetCapsuleProperties();
        shape.lowerCenter = capsule.lowerCenter;
        shape.upperCenter = capsule.upperCenter;
        shape.center = (capsule.lowerCenter + capsule.upperCenter) * 0.5f;
        shape.radius = capsule.radius;
        break;
    }
    }

    return shape;
}

bool FailWith(std::string* errorMessage, std::string message)
{
    if(errorMessage)
    {
        *errorMessage = std::move(message);
    }

    return false;
}
}

std::shared_ptr<Body> ScenePhysicsSession::FindKinematicBody(std::string_view objectID, std::string* errorMessage) const
{
    const auto body = m_bodies.find(objectID);

    if(body == m_bodies.end())
    {
        FailWith(errorMessage, "No physics body is registered for object " + std::string(objectID) + ".");
        return nullptr;
    }

    if(body->second->GetType() != BodyType::Kinematic)
    {
        FailWith(errorMessage, "Object " + std::string(objectID) + " is not a Kinematic body.");
        return nullptr;
    }

    return body->second;
}

bool ScenePhysicsSession::SubmitKinematicTarget(std::string_view objectID, std::uint64_t fixedStep, const Pose& target,
    std::string* errorMessage)
{
    const std::shared_ptr<Body> body = FindKinematicBody(objectID, errorMessage);

    if(!body)
    {
        return false;
    }

    if(fixedStep <= m_completedSteps)
    {
        return FailWith(errorMessage, "Kinematic target names a fixed step that has already run.");
    }

    if(fixedStep - m_completedSteps > MaximumCharacterCommandLeadSteps)
    {
        return FailWith(errorMessage, "Kinematic target names a fixed step beyond the bounded command window.");
    }

    std::string validationError;

    if(!ValidateRuntimePose(target, &validationError))
    {
        return FailWith(errorMessage, "Invalid Kinematic target: " + validationError);
    }

    // Checked against the current pose. For a step further ahead, the caller keeps each
    // step's turn within the limit; Box3D then still takes the shortest arc.
    if(RotationAngleBetween(body->GetPose().orientation, target.orientation) > MaximumKinematicTargetRotation)
    {
        return FailWith(errorMessage, "Kinematic target turns more than a quarter turn in one step; use a teleport.");
    }

    m_pendingKinematicTargets[std::string(objectID)].insert_or_assign(fixedStep, target);

    if(errorMessage)
    {
        errorMessage->clear();
    }

    return true;
}

bool ScenePhysicsSession::TeleportKinematicBody(std::string_view objectID, const Pose& pose, std::string* errorMessage)
{
    if(m_disabledObjects.contains(objectID))
    {
        return FailWith(errorMessage, "Physics object " + std::string(objectID) + " is disabled.");
    }

    const std::shared_ptr<Body> body = FindKinematicBody(objectID, errorMessage);

    if(!body)
    {
        return false;
    }

    std::string validationError;

    if(!ValidateRuntimePose(pose, &validationError))
    {
        return FailWith(errorMessage, "Invalid Kinematic teleport pose: " + validationError);
    }

    // A jump never carries velocity, and targets planned from the old pose no longer apply.
    body->SetKinematicPose(pose);
    body->StopKinematicMotion();
    const std::string key(objectID);
    m_pendingKinematicTargets.erase(key);
    m_movingKinematicBodies.erase(key);
    m_kinematicVelocities.erase(key);

    if(m_movingSolidHistory.contains(key))
    {
        MarkMovingSolidDiscontinuity(key, pose);
    }

    if(errorMessage)
    {
        errorMessage->clear();
    }

    return true;
}

void ScenePhysicsSession::ApplyKinematicTargets()
{
    const std::uint64_t step = m_completedSteps + 1;
    std::set<std::string, std::less<>> targetedBodies;

    for(auto request = m_pendingKinematicTargets.begin(); request != m_pendingKinematicTargets.end();)
    {
        auto& [objectID, targets] = *request;
        const auto target = targets.find(step);

        if(target != targets.end())
        {
            // 7d: a disabled body's target for this step is consumed without effect.
            if(m_disabledObjects.empty() || !m_disabledObjects.contains(objectID))
            {
                m_bodies.at(objectID)->SetKinematicTarget(target->second, World::FixedTimeStep);
                targetedBodies.insert(objectID);
            }

            targets.erase(target);
        }

        if(targets.empty())
        {
            request = m_pendingKinematicTargets.erase(request);
        }
        else
        {
            ++request;
        }
    }

    // AS.7: a body with a persistent velocity and no explicit target this step moves by velocity * step.
    for(const auto& [objectID, velocity] : m_kinematicVelocities)
    {
        if(targetedBodies.contains(objectID) || (!m_disabledObjects.empty() && m_disabledObjects.contains(objectID)))
        {
            continue;
        }

        const std::shared_ptr<Body>& body = m_bodies.at(objectID);
        Pose target = body->GetPose();
        target.position = target.position + velocity * World::FixedTimeStep;
        body->SetKinematicTarget(target, World::FixedTimeStep);
        targetedBodies.insert(objectID);
    }

    // Motion never outlives its target: a body moved by the previous step stops now.
    for(const std::string& objectID : m_movingKinematicBodies)
    {
        // 7d: a disabled body keeps its motion (Body::SetEnabled restores it) and is stopped by the first step after its enable
        // that gives it no target.
        if(!m_disabledObjects.empty() && m_disabledObjects.contains(objectID))
        {
            targetedBodies.insert(objectID);
        }
        else if(!targetedBodies.contains(objectID))
        {
            m_bodies.at(objectID)->StopKinematicMotion();
        }
    }

    m_movingKinematicBodies = std::move(targetedBodies);
}

bool ScenePhysicsSession::SetBodyLinearVelocity(std::string_view objectID, const Vector3& velocity, std::string* errorMessage)
{
    if(m_disabledObjects.contains(objectID))
    {
        return FailWith(errorMessage, "Physics object " + std::string(objectID) + " is disabled.");
    }

    if(!std::isfinite(velocity.x) || !std::isfinite(velocity.y) || !std::isfinite(velocity.z))
    {
        return FailWith(errorMessage, "A rigid-body velocity must be finite.");
    }

    const auto found = m_bodies.find(objectID);

    if(found == m_bodies.end())
    {
        return FailWith(errorMessage, "No physics body is registered for object " + std::string(objectID) + ".");
    }

    const std::shared_ptr<Body>& body = found->second;

    if(body->GetType() == BodyType::Dynamic)
    {
        body->SetDynamicLinearVelocity(velocity);
    }
    else if(body->GetType() == BodyType::Kinematic)
    {
        const std::string key(objectID);

        if(velocity.x == 0.0f && velocity.y == 0.0f && velocity.z == 0.0f)
        {
            // Stop: no further targets from the velocity, and no motion carried into the next step.
            m_kinematicVelocities.erase(key);
            m_pendingKinematicTargets.erase(key);
            body->StopKinematicMotion();
        }
        else
        {
            m_kinematicVelocities.insert_or_assign(key, velocity);
        }
    }
    else
    {
        return FailWith(errorMessage, "Static bodies do not move.");
    }

    if(errorMessage)
    {
        errorMessage->clear();
    }

    return true;
}

std::optional<Vector3> ScenePhysicsSession::GetBodyLinearVelocity(std::string_view objectID) const
{
    const auto found = m_bodies.find(objectID);

    if(found == m_bodies.end() || found->second->GetType() == BodyType::Static)
    {
        return std::nullopt;
    }

    return found->second->GetLinearVelocity();
}

std::optional<Body::Motion> ScenePhysicsSession::GetBodyMotion(std::string_view objectID) const
{
    const auto found = m_bodies.find(objectID);

    if(found == m_bodies.end() || found->second->GetType() == BodyType::Static)
    {
        return std::nullopt;
    }

    Body::Motion motion = found->second->GetMotion();

    if(found->second->GetType() == BodyType::Kinematic)
    {
        const auto velocity = m_kinematicVelocities.find(objectID);
        motion.linearVelocity = velocity == m_kinematicVelocities.end() ? Vector3(0.0f, 0.0f, 0.0f) : velocity->second;
        motion.angularVelocity = Vector3(0.0f, 0.0f, 0.0f);
    }

    return motion;
}

bool ScenePhysicsSession::SetBodyMotion(std::string_view objectID, const Body::Motion& motion, std::string* errorMessage)
{
    const auto found = m_bodies.find(objectID);

    if(found == m_bodies.end() || found->second->GetType() == BodyType::Static)
    {
        return FailWith(errorMessage, "No moving body is registered for object " + std::string(objectID) + ".");
    }

    const std::string key(objectID);
    const bool kinematic = found->second->GetType() == BodyType::Kinematic;

    try
    {
        // A Kinematic body's velocity comes from its targets, step by step.
        found->second->SetMotion(kinematic ? Body::Motion{motion.pose} : motion);
    }
    catch(const std::exception& exception)
    {
        return FailWith(errorMessage, "Object " + key + " cannot be put back: " + exception.what() + ".");
    }

    m_pendingKinematicTargets.erase(key);
    m_movingKinematicBodies.erase(key);
    m_kinematicVelocities.erase(key);

    if(kinematic && motion.linearVelocity.Length() > 0.0f && std::isfinite(motion.linearVelocity.Length()))
    {
        m_kinematicVelocities.emplace(key, motion.linearVelocity);
    }

    if(m_movingSolidHistory.contains(key))
    {
        MarkMovingSolidDiscontinuity(key, motion.pose);
    }

    if(errorMessage)
    {
        errorMessage->clear();
    }

    return true;
}

std::optional<ScenePhysicsSession::CharacterMotion> ScenePhysicsSession::GetCharacterMotion(std::string_view objectID) const
{
    const auto found = m_characterControllers.find(objectID);
    return found == m_characterControllers.end() ? std::nullopt : std::optional(CharacterMotion{found->second.pose.position,
        found->second.yaw, found->second.motion.verticalVelocity});
}

bool ScenePhysicsSession::SetCharacterMotion(std::string_view objectID, const CharacterMotion& motion, std::string* errorMessage)
{
    const auto found = m_characterControllers.find(objectID);

    if(found == m_characterControllers.end())
    {
        return FailWith(errorMessage, "No Character Controller is registered for object " + std::string(objectID) + ".");
    }

    std::string error;

    if(!std::isfinite(motion.yaw) || !std::isfinite(motion.verticalVelocity))
    {
        return FailWith(errorMessage, "A character's yaw and vertical velocity must be finite.");
    }

    const Pose pose{motion.position, OrientationFromEulerRadians({0.0f, motion.yaw, 0.0f})};

    if(!ValidateRuntimePose(pose, &error))
    {
        return FailWith(errorMessage, "Invalid character pose: " + error);
    }

    CharacterControllerRuntime& runtime = found->second;
    runtime.host.SetKinematicPose(pose);
    runtime.pose = pose;
    runtime.yaw = motion.yaw;
    runtime.centerOffset = RotateVector(pose.orientation, runtime.configuration.localOffset);
    // The next step finds the ground.
    runtime.motion = {pose.position + runtime.centerOffset, motion.verticalVelocity, {}};
    runtime.pendingVelocities.clear();
    runtime.pendingJumps.clear();
    runtime.support.reset();

    if(const std::string key(objectID); m_movingSolidHistory.contains(key))
    {
        MarkMovingSolidDiscontinuity(key, pose);
    }

    if(errorMessage)
    {
        errorMessage->clear();
    }

    return true;
}

bool ScenePhysicsSession::AreObjectsTouching(std::string_view objectA, std::string_view objectB) const
{
    // Canonical pair order, as CaptureStepContactEvents stores it (named strings: std::minmax returns references).
    const std::string first(objectA);
    const std::string second(objectB);
    const auto found = m_touchingContactCounts.find(first < second ? std::make_pair(first, second) : std::make_pair(second, first));
    return found != m_touchingContactCounts.end() && found->second > 0;
}

std::vector<std::string> ScenePhysicsSession::GetMovableBodyIDs() const
{
    std::vector<std::string> identifiers;

    for(const auto& [objectID, body] : m_bodies)
    {
        if(body->GetType() != BodyType::Static)
        {
            identifiers.push_back(objectID);
        }
    }

    return identifiers;
}

bool ScenePhysicsSession::SetMovingSolidParticipation(std::string_view objectID, bool participates,
    std::string* errorMessage)
{
    const std::string key(objectID);

    if(m_characterControllers.contains(key))
    {
        if(!participates)
        {
            return FailWith(errorMessage, "Character Controllers always participate as moving solids.");
        }
    }
    else
    {
        const auto body = m_bodies.find(key);

        if(body == m_bodies.end())
        {
            return FailWith(errorMessage, "No physics body is registered for object " + key + ".");
        }

        if(body->second->GetType() == BodyType::Static)
        {
            return FailWith(errorMessage, "Static bodies do not move and cannot participate as moving solids.");
        }

        if(!participates)
        {
            m_movingSolidHistory.erase(key);
        }
        else if(!m_movingSolidHistory.contains(key))
        {
            // No history exists before participation starts, so it begins as a discontinuity.
            m_movingSolidHistory.emplace(key, MovingSolidHistory{});
            MarkMovingSolidDiscontinuity(key, body->second->GetPose());
        }
    }

    if(errorMessage)
    {
        errorMessage->clear();
    }

    return true;
}

bool ScenePhysicsSession::IsMovingSolidParticipant(std::string_view objectID) const
{
    return m_movingSolidHistory.find(objectID) != m_movingSolidHistory.end();
}

Pose ScenePhysicsSession::GetParticipantPose(const std::string& objectID) const
{
    const auto controller = m_characterControllers.find(objectID);

    if(controller != m_characterControllers.end())
    {
        return controller->second.pose;
    }

    return m_bodies.at(objectID)->GetPose();
}

void ScenePhysicsSession::MarkMovingSolidDiscontinuity(const std::string& objectID, const Pose& pose)
{
    MovingSolidHistory& history = m_movingSolidHistory.at(objectID);
    history.poseBeforeStep = pose;
    history.motionEpoch = ++m_lastMotionEpoch;
    history.discontinuous = true;
}

void ScenePhysicsSession::RecordMovingSolidStepStart()
{
    for(auto& [objectID, history] : m_movingSolidHistory)
    {
        history.poseBeforeStep = GetParticipantPose(objectID);
        history.discontinuous = false;
    }
}

std::optional<MovingSolidSnapshot> ScenePhysicsSession::CaptureMovingSolids(std::uint64_t sessionGeneration,
    std::string* errorMessage) const
{
    if(errorMessage)
    {
        errorMessage->clear();
    }

    try
    {
        MovingSolidSnapshot snapshot;
        snapshot.m_sessionGeneration = sessionGeneration;
        snapshot.m_completedSteps = m_completedSteps;
        snapshot.m_entries.reserve(m_movingSolidHistory.size());

        // The history map is in stable-ID order, so entries need no sorting.
        for(const auto& [objectID, history] : m_movingSolidHistory)
        {
            if(!m_disabledObjects.empty() && m_disabledObjects.contains(objectID))
            {
                continue;
            }

            MovingSolidEntry entry;
            entry.objectID = objectID;
            entry.previousPose = history.poseBeforeStep;
            entry.motionEpoch = history.motionEpoch;
            entry.discontinuous = history.discontinuous;
            const auto controller = m_characterControllers.find(objectID);

            if(controller != m_characterControllers.end())
            {
                // The controller's real solid capsule, upright in its yaw-only frame. Its velocity is
                // the accepted displacement of the last step (walk, fall, carry and recovery). Yaw is
                // applied between steps and does not move a vertical capsule, so angular velocity is 0.
                const CharacterControllerRuntime& runtime = controller->second;
                const Vector3 localCenter = runtime.configuration.localOffset;
                entry.kind = MovingSolidKind::CharacterController;
                entry.pose = runtime.pose;
                entry.shape.type = ColliderType::Capsule;
                entry.shape.center = localCenter;
                entry.shape.lowerCenter = localCenter + runtime.settings.queryCapsule.lowerCenter;
                entry.shape.upperCenter = localCenter + runtime.settings.queryCapsule.upperCenter;
                entry.shape.radius = runtime.settings.solidRadius;
                // F2b.6: SetCharacterYaw turns the pose between steps without moving the solid (only a capsule with no sideways
                // offset may turn, and it is symmetric about its upright axis). The previous pose takes the current yaw so
                // consumers deriving wall motion from the two poses see no rotation (it would spin the air around the player).
                entry.previousPose.orientation = entry.pose.orientation;

                if(!history.discontinuous)
                {
                    const Vector3 displacement = entry.pose.position - entry.previousPose.position;
                    entry.linearVelocity = displacement * (1.0f / World::FixedTimeStep);
                }
            }
            else
            {
                const Body& body = *m_bodies.at(objectID);
                const bool kinematic = body.GetType() == BodyType::Kinematic;
                entry.kind = kinematic ? MovingSolidKind::Kinematic : MovingSolidKind::Dynamic;
                entry.pose = body.GetPose();
                entry.shape = CaptureBodyShape(body);

                // Box3D reports the center of mass's velocity; consumers use the origin's.
                const Vector3 angularVelocity = body.GetAngularVelocity();
                const Vector3 originFromCenter = entry.pose.position - body.GetWorldCenterOfMass();
                entry.angularVelocity = angularVelocity;
                entry.linearVelocity = body.GetLinearVelocity() + Vector3::Cross(angularVelocity, originFromCenter);
            }

            std::string validationError;
            const bool posesValid = ValidateRuntimePose(entry.pose, &validationError) &&
                ValidateRuntimePose(entry.previousPose, &validationError);

            if(!posesValid)
            {
                throw std::runtime_error("Moving-solid capture failed for object " + objectID + ": " + validationError);
            }

            if(!IsFinite(entry.linearVelocity) || !IsFinite(entry.angularVelocity))
            {
                throw std::runtime_error("Moving-solid capture failed for object " + objectID + ": nonfinite velocity");
            }

            snapshot.m_entries.push_back(std::move(entry));
        }

        return snapshot;
    }
    catch(const std::exception& exception)
    {
        if(errorMessage)
        {
            *errorMessage = exception.what();
        }

        return std::nullopt;
    }
}
}
