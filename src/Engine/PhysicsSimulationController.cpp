#include "Core/Log.h"
#include "Debug/StreamingTelemetry.h"
#include "Engine/PhysicsSimulationController.h"
#include "Scene/SceneEcsShadow.h"
#include "Scene/MovingSolidParticipants.h"
#include "Scene/SceneDocumentAdapter.h"

#include <chrono>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <algorithm>
#include <iterator>
#include <set>
#include <utility>
#include <type_traits>
#include <vector>

namespace
{
// Diagnostics: milliseconds since `start`; measures the latest Update/Publish stages.
double ElapsedMilliseconds(std::chrono::steady_clock::time_point start) noexcept
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

// Records the whole call's duration however it returns.
struct TimedScope
{
    double& target;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();

    ~TimedScope()
    {
        target = ElapsedMilliseconds(start);
    }
};
}

PhysicsSimulationController::PhysicsSimulationController(std::size_t maximumStepsPerUpdate)
    : m_maximumStepsPerUpdate(maximumStepsPerUpdate)
{
    if (maximumStepsPerUpdate == 0 || maximumStepsPerUpdate > 1024)
    {
        throw std::invalid_argument("Physics update step limit must be between 1 and 1024.");
    }
}

bool PhysicsSimulationController::IsOwningThread() const noexcept
{
    return std::this_thread::get_id() == m_ownerThread;
}

const Physics::RuntimePoseSnapshot* PhysicsSimulationController::GetLatestSnapshot() const noexcept
{
    return m_snapshot ? &*m_snapshot : nullptr;
}

PhysicsSimulationController::Result PhysicsSimulationController::Start(FileSceneRuntime& runtime, Renderer& renderer)
{
    if (!IsOwningThread() || m_state != State::Inactive)
    {
        return {Status::Failed, 0, "Start requires the owning thread and an inactive controller."};
    }
    if (runtime.GetScene().HasPhysicsPresentation())
    {
        return {Status::Failed, 0, "Clear the existing presentation before starting another simulation owner."};
    }
    try
    {
        std::string error;
        SceneDocument document;
        if (!runtime.CaptureLiveDocument(document, &error))
        {
            return {Status::Failed, 0, error};
        }
        auto association = runtime.AssociatePhysicsPresentation(renderer, document, error);
        if (!association)
        {
            return {Status::Failed, 0, error};
        }
        // ECS phase 7 (7a-2): bodies, triggers and controllers from the registry's components (levels, then document order);
        // the captured document still authorizes presentation. A registry that is not current refuses Play.
        SceneDocument inputs;

        if (!runtime.PrepareEcsRegistryForGameplay() || !runtime.CapturePhysicsInputs(inputs, error))
        {
            return {Status::Failed, 0, error};
        }

#ifndef NDEBUG
        if (SceneEcsShadow::CheckEnabled() && runtime.GetEcsShadowLevels().empty())
        {
            std::string detail;

            if (!FileSceneRuntime::SamePhysicsInputs(document, inputs, detail))
            {
                SceneEcsShadow::ReportFailure("PhysicsSimulationController::Start", detail);
            }
        }
#endif

        auto session = Physics::ScenePhysicsSession::Create(inputs, &error);
        if (!session)
        {
            return {Status::Failed, 0, error};
        }
        auto snapshot = session->CapturePoses(&error);
        if (!snapshot)
        {
            return {Status::Failed, 0, error};
        }

        // Prepare owned values before publishing. The exact same document creates
        // the world and authorizes presentation; no external snapshot is accepted.
        std::optional<SceneDocument> registeredDocument(std::move(document));
        Physics::CharacterDiagnosticsFrame initialFrame;
        initialFrame.sessionGeneration = m_sessionGeneration + 1;
        initialFrame.completedSteps = 0;
        initialFrame.controllers = session->CaptureCharacterDiagnostics();
        std::optional<Physics::CharacterDiagnosticsFrame> initialDiagnostics(std::move(initialFrame));
        std::string movingSolidError;
        auto initialMovingSolids = session->CaptureMovingSolids(m_sessionGeneration + 1, &movingSolidError);

        if(!initialMovingSolids)
        {
            return {Status::Failed, 0, movingSolidError};
        }

        auto publishedMovingSolids = std::make_shared<const Physics::MovingSolidSnapshot>(std::move(*initialMovingSolids));
        PhysicsPresentationLease lease;
        static_assert(std::is_nothrow_swappable_v<decltype(m_registeredDocument)>);
        static_assert(std::is_nothrow_swappable_v<decltype(m_snapshot)>);
        static_assert(std::is_nothrow_swappable_v<decltype(m_publishedCharacterDiagnostics)>);
        if (!runtime.ApplyPhysicsPresentation(renderer, *association, *snapshot, error, &lease))
        {
            return {Status::Failed, 0, error};
        }
        m_session = std::move(session);
        m_registeredDocument.swap(registeredDocument);
        m_associationSerial = association->GetSerial();
        m_snapshot.swap(snapshot);
        m_lease = lease;
        ++m_sessionGeneration;
        m_pendingCharacterDiagnostics.reset();
        // Initial diagnostics describe the new session at step zero. Their allocations
        // precede publication, so a capture failure cannot leave a partially started owner.
        m_publishedCharacterDiagnostics.swap(initialDiagnostics);
        m_pendingMovingSolids.reset();
        m_publishedMovingSolids = std::move(publishedMovingSolids);
        m_accumulatedTicks = 0.0;
        m_totalSteps = 0;
        m_lastUpdateSteps = 0;
        m_lastUpdateContactEvents.clear();
        m_lastUpdateContactNotifications.clear();
        m_lastUpdateTriggerEvents.clear();
        m_unpresented.reset();
        m_publishedUnpresented.reset();
#ifndef NDEBUG
        m_streamTracker.reset();

        if (SceneEcsShadow::CheckEnabled())
        {
            m_streamTracker.emplace();
        }
#endif
        m_pendingPresentation = false;
        m_waitingStale = true;
        m_preparingStart = m_session->GetAwaitedCollisionCount() != 0;
        m_state = State::Active;
        return {Status::Started};
    }
    catch (const std::exception& exception)
    {
        return {Status::Failed, 0, exception.what()};
    }
}

bool PhysicsSimulationController::ValidateAuthoredPhysicsTransforms(FileSceneRuntime& runtime, std::string& error) const
{
    const SceneEcsShadow* shadow = runtime.GetEcsShadow();
    const auto& mapping = runtime.GetObjectMapping();
    const bool current = m_authoredCheck && shadow && m_authoredCheck->registry == shadow &&
        m_authoredCheck->registryGeneration == shadow->Generation() && m_authoredCheck->authoredCount == shadow->AuthoredCount() &&
        m_authoredCheck->editRevision == runtime.GetFileScene().GetEditRevision() &&
        m_authoredCheck->structureRevision == runtime.GetScene().GetStructureRevision() &&
        m_authoredCheck->mappingStructureRevision == mapping.structureRevision &&
        m_authoredCheck->residencyRevision == runtime.GetResidencyRevision() &&
        std::ranges::equal(m_authoredCheck->bindingRevisions, runtime.GetScene().GetSlots().GetBindingRevisions());
    bool result = true;

    if (!current)
    {
        // With a current registry the transforms are read slot by slot (a level joining or a mesh landing comes here: the scene is
        // not captured for it).
        const bool bySlot = shadow && runtime.IsRegistryCurrent() && mapping.committed &&
            shadow->AuthoredCount() == m_registeredDocument->objects.size();
        result = bySlot ? ValidateAuthoredPhysicsTransformsBySlot(runtime, error) : ValidateAuthoredPhysicsTransformsWhole(runtime, error);
#ifndef NDEBUG
        // The messages are compared only where both fail: a check that passes leaves `error` as the caller passed it.
        if (bySlot && SceneEcsShadow::CheckEnabled())
        {
            std::string wholeError;
            const bool whole = ValidateAuthoredPhysicsTransformsWhole(runtime, wholeError);

            if (whole != result || (!whole && wholeError != error))
            {
                SceneEcsShadow::ReportFailure("ValidateAuthoredPhysicsTransforms", "the check by slot differs from the whole check");
            }
        }
#endif
        m_authoredCheck.reset();

        if (result && shadow)
        {
            AuthoredCheck check{shadow, shadow->Generation(), shadow->AuthoredCount(), runtime.GetFileScene().GetEditRevision(),
                runtime.GetScene().GetStructureRevision(), mapping.structureRevision, runtime.GetResidencyRevision(),
                {runtime.GetScene().GetSlots().GetBindingRevisions().begin(), runtime.GetScene().GetSlots().GetBindingRevisions().end()},
                {}};

            for (const auto& registered : m_registeredDocument->objects)
            {
                if (registered.physics || registered.triggerCollider || registered.characterController)
                {
                    check.physicsSlots.emplace_back(mapping.idToRuntimeIndex.at(registered.id), registered.transform);
                }
            }

            m_authoredCheck = std::move(check);
        }

        return result;
    }

    // The live transform the whole check's capture would read for each registered physics object.
    const auto& objects = runtime.GetScene().GetSlots();

    for (const auto& [slot, authored] : m_authoredCheck->physicsSlots)
    {
        const Transform& live = objects.GetLocalTransform(slot);

        if (live.position.x != authored.position.x || live.position.y != authored.position.y ||
            live.position.z != authored.position.z || live.rotation.x != authored.rotation.x ||
            live.rotation.y != authored.rotation.y || live.rotation.z != authored.rotation.z)
        {
            error = "Authored physics position or rotation changed; start a new simulation session.";
            result = false;
            break;
        }
    }

#ifndef NDEBUG
    // ECS phase 7 Debug compare: the kept check gives the whole check's result and message.
    if (SceneEcsShadow::CheckEnabled())
    {
        std::string wholeError;
        const bool whole = ValidateAuthoredPhysicsTransformsWhole(runtime, wholeError);

        if (whole != result || (!whole && wholeError != error))
        {
            SceneEcsShadow::ReportFailure("ValidateAuthoredPhysicsTransforms", "the kept check differs from the whole check");
            error = wholeError;
            result = whole;
        }
    }
#endif

    return result;
}

bool PhysicsSimulationController::ValidateAuthoredPhysicsTransformsBySlot(const FileSceneRuntime& runtime, std::string& error) const
{
    const auto& slots = runtime.GetScene().GetSlots();
    const auto& indices = runtime.GetObjectMapping().idToRuntimeIndex;

    for(const SceneObjectDocument& registered : m_registeredDocument->objects)
    {
        if(!registered.physics && !registered.triggerCollider && !registered.characterController)
        {
            continue;
        }

        const auto slot = indices.find(registered.id);

        if(slot == indices.end())
        {
            error = "A simulated object is no longer in the scene: " + registered.id;
            return false;
        }

        const Transform& live = slots.GetLocalTransform(slot->second);
        const Transform& authored = registered.transform;

        if(live.position.x != authored.position.x || live.position.y != authored.position.y || live.position.z != authored.position.z ||
            live.rotation.x != authored.rotation.x || live.rotation.y != authored.rotation.y || live.rotation.z != authored.rotation.z)
        {
            error = "Authored physics position or rotation changed; start a new simulation session.";
            return false;
        }
    }

    return true;
}

bool PhysicsSimulationController::ValidateAuthoredPhysicsTransformsWhole(FileSceneRuntime& runtime, std::string& error) const
{
    SceneDocument live;
    if (!runtime.CaptureLiveDocument(live, &error))
    {
        return false;
    }
    const auto sameVector = [](const Vector3& left, const Vector3& right)
    {
        return left.x == right.x && left.y == right.y && left.z == right.z;
    };
    for (std::size_t index = 0; index < live.objects.size(); ++index)
    {
        const auto& registered = m_registeredDocument->objects[index];
        const auto& current = live.objects[index];

        if((registered.physics || registered.triggerCollider || registered.characterController) &&
            (!sameVector(registered.transform.position, current.transform.position) ||
             !sameVector(registered.transform.rotation, current.transform.rotation)))
        {
            error = "Authored physics position or rotation changed; start a new simulation session.";
            return false;
        }
    }
    return true;
}

PhysicsSimulationController::Result PhysicsSimulationController::Update(
    FileSceneRuntime& runtime, Renderer& renderer, double elapsedSeconds)
{
    if (!IsOwningThread() || m_state != State::Active)
    {
        return {Status::Failed, 0, "Update requires the owning thread and an active simulation."};
    }
    if (!std::isfinite(elapsedSeconds) || elapsedSeconds < 0.0 ||
        elapsedSeconds > MaximumAccumulatedSeconds ||
        m_accumulatedTicks + elapsedSeconds * 60.0 > MaximumAccumulatedSeconds * 60.0)
    {
        return {Status::InvalidInput, 0, "Elapsed time must be finite, nonnegative and keep accumulated debt within one day."};
    }
    m_lastFrameTiming.updateReadiness = 0.0;
    m_lastFrameTiming.updateSteps = 0.0;
    m_lastFrameTiming.updateCapture = 0.0;
    TimedScope updateScope{m_lastFrameTiming.update};
    try
    {
        std::string error;
        const auto readinessStart = std::chrono::steady_clock::now();
        const auto readiness = CheckPresentation(runtime, renderer, error);
        if (readiness == PhysicsPresentationReadiness::Stale || readiness == PhysicsPresentationReadiness::Failed)
        {
            return FailAndStop(runtime, renderer, error);
        }
        if (!ValidateAuthoredPhysicsTransforms(runtime, error))
        {
            return FailAndStop(runtime, renderer, error);
        }
        m_lastFrameTiming.updateReadiness = ElapsedMilliseconds(readinessStart);
        m_lastUpdateSteps = 0;
        m_lastUpdateContactEvents.clear();
        m_lastUpdateContactNotifications.clear();
        m_lastUpdateTriggerEvents.clear();

        if (elapsedSeconds == 0.0)
        {
            return {Status::Updated};
        }
        if (m_totalSteps > (std::numeric_limits<std::uint64_t>::max)() - m_maximumStepsPerUpdate)
        {
            return FailAndStop(runtime, renderer, "Simulated step counter is exhausted.");
        }

        // Due ticks use the shared tolerance and cap (ConsumeDueTicks); catch-up debt stays.
        m_accumulatedTicks += elapsedSeconds * 60.0;
        const std::size_t dueSteps = ConsumeDueTicks(m_accumulatedTicks, m_maximumStepsPerUpdate);
        const auto stepsStart = std::chrono::steady_clock::now();
        while (m_lastUpdateSteps < dueSteps)
        {
            m_session->Step();
            ++m_lastUpdateSteps;
            ++m_totalSteps;
        }
        m_lastFrameTiming.updateSteps = ElapsedMilliseconds(stepsStart);

        if (m_lastUpdateSteps != 0)
        {
            const auto captureStart = std::chrono::steady_clock::now();
            // Every step's events, each tagged with its own fixed step, after all steps finished.
            m_lastUpdateContactEvents = m_session->TakeContactEvents();
            m_lastUpdateContactNotifications = m_session->SelectContactNotifications(m_lastUpdateContactEvents);
            m_lastUpdateTriggerEvents = m_session->TakeTriggerEvents();
#ifndef NDEBUG
            TrackPublishedEvents();
#endif

            auto snapshot = m_session->CapturePoses(&error);
            if (!snapshot)
            {
                return FailAndStop(runtime, renderer, error);
            }
            auto unpresented = m_session->CaptureUnpresentedPoses(&error);
            if (!unpresented)
            {
                return FailAndStop(runtime, renderer, error);
            }
            m_snapshot.swap(snapshot);
            m_unpresented.swap(unpresented);
            m_pendingCharacterDiagnostics = CaptureCharacterDiagnostics();
            m_pendingMovingSolids = CaptureMovingSolids(m_sessionGeneration);
            m_pendingPresentation = true;
            m_lastFrameTiming.updateCapture = ElapsedMilliseconds(captureStart);
        }
        return {Status::Updated, m_lastUpdateSteps};
    }
    catch (const std::exception& exception)
    {
        return FailAndStop(runtime, renderer, exception.what());
    }
}

PhysicsPresentationReadiness PhysicsSimulationController::CheckPresentation(const FileSceneRuntime& runtime, Renderer& renderer,
    std::string& error) const
{
    const auto readiness = runtime.CheckPhysicsPresentation(renderer, m_associationSerial, *m_lease, error);

#ifndef NDEBUG
    // ECS phase 9 (9c-1): the owner holds no association; a Ready check is always against the one it started with.
    if(readiness == PhysicsPresentationReadiness::Ready && (m_associationSerial == 0 ||
        runtime.GetPhysicsPresentationSerial() != m_associationSerial))
    {
        SceneEcsShadow::ReportFailure("PhysicsSimulationController::CheckPresentation",
            "a Ready presentation check against an association the owner did not start with");
    }
#endif

    return readiness;
}

PhysicsSimulationController::Result PhysicsSimulationController::PublishAtBoundary(FileSceneRuntime& runtime, Renderer& renderer)
{
    if (!IsOwningThread() || m_state != State::Active)
    {
        return {Status::Failed, 0, "Publication requires the owning thread and an active simulation."};
    }
    m_lastFrameTiming.publishApply = 0.0;
    TimedScope publishScope{m_lastFrameTiming.publish};
    std::string error;
    const auto readiness = CheckPresentation(runtime, renderer, error);
    if (readiness == PhysicsPresentationReadiness::Retry)
    {
        return {Status::Pending, 0, error};
    }
    if (readiness != PhysicsPresentationReadiness::Ready)
    {
        return FailAndStop(runtime, renderer, error);
    }
    try
    {
        if (!ValidateAuthoredPhysicsTransforms(runtime, error))
        {
            return FailAndStop(runtime, renderer, error);
        }
        if (m_pendingPresentation)
        {
            PhysicsPresentationLease acceptedLease;
            const auto applyStart = std::chrono::steady_clock::now();
            if (!runtime.ApplyPhysicsPresentation(renderer, m_associationSerial, *m_snapshot, error, &acceptedLease))
            {
                return FailAndStop(runtime, renderer, error);
            }
            m_lastFrameTiming.publishApply = ElapsedMilliseconds(applyStart);
            m_lease = acceptedLease;
            m_pendingPresentation = false;
            m_publishedUnpresented = m_unpresented;

            // Diagnostics become visible exactly when the poses they describe are presented.
            if (m_pendingCharacterDiagnostics)
            {
                m_publishedCharacterDiagnostics.swap(m_pendingCharacterDiagnostics);
                m_pendingCharacterDiagnostics.reset();
            }

            if(m_pendingMovingSolids)
            {
                m_publishedMovingSolids = std::move(m_pendingMovingSolids);
            }
        }
        return {Status::Published};
    }
    catch (const std::exception& exception)
    {
        return FailAndStop(runtime, renderer, exception.what());
    }
}

bool PhysicsSimulationController::SubmitCharacterMovement(std::uint64_t sessionGeneration, std::string_view objectID,
    std::uint64_t fixedStep, Vector3 desiredHorizontalVelocity, std::string& error)
{
    if(!IsOwningThread() || m_state != State::Active || !m_session)
    {
        error = "Character movement requires the owning thread and an active simulation.";
        return false;
    }

    if(sessionGeneration == 0 || sessionGeneration != m_sessionGeneration)
    {
        error = "Character movement belongs to a stopped or replaced simulation session.";
        return false;
    }

    return m_session->SubmitCharacterMovement(objectID, fixedStep, desiredHorizontalVelocity, &error);
}

bool PhysicsSimulationController::SubmitCharacterJump(std::uint64_t sessionGeneration, std::string_view objectID,
    std::uint64_t fixedStep, std::string& error)
{
    if(!IsOwningThread() || m_state != State::Active || !m_session)
    {
        error = "Character jump requires the owning thread and an active simulation.";
        return false;
    }

    if(sessionGeneration == 0 || sessionGeneration != m_sessionGeneration)
    {
        error = "Character jump belongs to a stopped or replaced simulation session.";
        return false;
    }

    return m_session->SubmitCharacterJump(objectID, fixedStep, &error);
}

bool PhysicsSimulationController::SetCharacterYaw(std::uint64_t sessionGeneration, std::string_view objectID, float yaw,
    std::string& error)
{
    if(!IsOwningThread() || m_state != State::Active || !m_session)
    {
        error = "Character yaw requires the owning thread and an active simulation.";
        return false;
    }

    if(sessionGeneration == 0 || sessionGeneration != m_sessionGeneration)
    {
        error = "Character yaw belongs to a stopped or replaced simulation session.";
        return false;
    }

    if(!m_session->SetCharacterYaw(objectID, yaw, &error))
    {
        return false;
    }

    // The rotated pose is presented at the next publication boundary, with or without a step.
    return CaptureForNextPublication(error);
}

std::optional<float> PhysicsSimulationController::GetCharacterYaw(std::string_view objectID) const
{
    return m_state == State::Active && m_session ? m_session->GetCharacterYaw(objectID) : std::nullopt;
}

std::size_t PhysicsSimulationController::ConsumeDueTicks(double& accumulatedTicks, std::size_t maximumSteps) noexcept
{
    // Tick units make common 60/120/30 Hz inputs exactly integral/half-integral.
    // A tiny boundary tolerance absorbs roundoff; accepted catch-up debt stays.
    constexpr double boundaryToleranceTicks = 1.0e-9;
    std::size_t steps = 0;

    while (accumulatedTicks >= 1.0 - boundaryToleranceTicks && steps < maximumSteps)
    {
        accumulatedTicks -= 1.0;

        if (accumulatedTicks < 0.0)
        {
            accumulatedTicks = 0.0;
        }

        ++steps;
    }

    return steps;
}

std::size_t PhysicsSimulationController::PredictStepsForUpdate(double elapsedSeconds) const noexcept
{
    // Mirrors Update's admission: inactive, invalid or zero elapsed time runs no step.
    if (!IsOwningThread() || m_state != State::Active || !std::isfinite(elapsedSeconds) || elapsedSeconds <= 0.0 ||
        elapsedSeconds > MaximumAccumulatedSeconds ||
        m_accumulatedTicks + elapsedSeconds * 60.0 > MaximumAccumulatedSeconds * 60.0)
    {
        return 0;
    }

    double accumulatedTicks = m_accumulatedTicks + elapsedSeconds * 60.0;
    return ConsumeDueTicks(accumulatedTicks, m_maximumStepsPerUpdate);
}

Physics::CharacterDiagnosticsFrame PhysicsSimulationController::CaptureCharacterDiagnostics() const
{
    Physics::CharacterDiagnosticsFrame frame;
    frame.sessionGeneration = m_sessionGeneration;
    frame.completedSteps = m_totalSteps;
    frame.controllers = m_session->CaptureCharacterDiagnostics();
    return frame;
}

std::shared_ptr<const Physics::MovingSolidSnapshot> PhysicsSimulationController::CaptureMovingSolids(
    std::uint64_t sessionGeneration) const
{
    std::string error;
    auto snapshot = m_session->CaptureMovingSolids(sessionGeneration, &error);

    if(!snapshot)
    {
        throw std::runtime_error(error);
    }

    return std::make_shared<const Physics::MovingSolidSnapshot>(std::move(*snapshot));
}

bool PhysicsSimulationController::CaptureForNextPublication(std::string& error)
{
    auto snapshot = m_session->CapturePoses(&error);

    if(!snapshot)
    {
        return false;
    }

    auto movingSolids = m_session->CaptureMovingSolids(m_sessionGeneration, &error);

    if(!movingSolids)
    {
        return false;
    }

    auto unpresented = m_session->CaptureUnpresentedPoses(&error);

    if(!unpresented)
    {
        return false;
    }

    m_snapshot.swap(snapshot);
    m_unpresented.swap(unpresented);
    m_pendingCharacterDiagnostics = CaptureCharacterDiagnostics();
    m_pendingMovingSolids = std::make_shared<const Physics::MovingSolidSnapshot>(std::move(*movingSolids));
    m_pendingPresentation = true;
    return true;
}

bool PhysicsSimulationController::CheckCommandSession(std::uint64_t sessionGeneration, const char* operation,
    std::string& error) const
{
    if(!IsOwningThread() || m_state != State::Active || !m_session)
    {
        error = std::string(operation) + " requires the owning thread and an active simulation.";
        return false;
    }

    if(sessionGeneration == 0 || sessionGeneration != m_sessionGeneration)
    {
        error = std::string(operation) + " belongs to a stopped or replaced simulation session.";
        return false;
    }

    return true;
}

bool PhysicsSimulationController::SubmitKinematicTarget(std::uint64_t sessionGeneration, std::string_view objectID,
    std::uint64_t fixedStep, const Physics::Pose& target, std::string& error)
{
    if(!CheckCommandSession(sessionGeneration, "Kinematic motion", error))
    {
        return false;
    }

    return m_session->SubmitKinematicTarget(objectID, fixedStep, target, &error);
}

bool PhysicsSimulationController::TeleportKinematicBody(std::uint64_t sessionGeneration, std::string_view objectID,
    const Physics::Pose& pose, std::string& error)
{
    if(!CheckCommandSession(sessionGeneration, "Kinematic teleport", error))
    {
        return false;
    }

    if(!m_session->TeleportKinematicBody(objectID, pose, &error))
    {
        return false;
    }

    return CaptureForNextPublication(error);
}

bool PhysicsSimulationController::SetBodyLinearVelocity(std::uint64_t sessionGeneration, std::string_view objectID,
    const Vector3& velocity, std::string& error)
{
    if(!CheckCommandSession(sessionGeneration, "Rigid-body velocity", error))
    {
        return false;
    }

    return m_session->SetBodyLinearVelocity(objectID, velocity, &error);
}

std::optional<Vector3> PhysicsSimulationController::GetBodyLinearVelocity(std::uint64_t sessionGeneration,
    std::string_view objectID) const
{
    if(!IsOwningThread() || m_state != State::Active || !m_session || sessionGeneration != m_sessionGeneration)
    {
        return std::nullopt;
    }

    return m_session->GetBodyLinearVelocity(objectID);
}

bool PhysicsSimulationController::AreObjectsTouching(std::uint64_t sessionGeneration, std::string_view objectA,
    std::string_view objectB) const
{
    return IsOwningThread() && m_state == State::Active && m_session && sessionGeneration == m_sessionGeneration &&
        m_session->AreObjectsTouching(objectA, objectB);
}

PhysicsSimulationController::Placement PhysicsSimulationController::GetPlacement(std::string_view objectID) const
{
    Placement placement{std::string(objectID), std::nullopt, std::nullopt};

    if(IsOwningThread() && m_state == State::Active && m_session)
    {
        placement.body = m_session->GetBodyMotion(objectID);
        placement.character = m_session->GetCharacterMotion(objectID);
    }

    return placement;
}

bool PhysicsSimulationController::IsEnablePending(std::string_view objectID) const
{
    return IsOwningThread() && m_state == State::Active && m_session && m_session->IsEnablePending(objectID);
}

bool PhysicsSimulationController::SetPlacements(std::uint64_t sessionGeneration, std::span<const Placement> placements, std::string& error)
{
    if(!CheckCommandSession(sessionGeneration, "Putting objects back", error))
    {
        return false;
    }

    std::string first;

    for(const Placement& placement : placements)
    {
        std::string objectError;
        const bool placed = (!placement.body || m_session->SetBodyMotion(placement.objectID, *placement.body, &objectError)) &&
            (!placement.character || m_session->SetCharacterMotion(placement.objectID, *placement.character, &objectError));

        if(!placed && first.empty())
        {
            first = objectError;
        }
    }

    const bool captured = CaptureForNextPublication(error);
    error = first.empty() ? error : first;
    return captured && first.empty();
}

bool PhysicsSimulationController::SetAllMovableBodiesParticipating(std::uint64_t sessionGeneration, std::string& error)
{
    if(!CheckCommandSession(sessionGeneration, "Moving-solid participation", error))
    {
        return false;
    }

    for(const std::string& objectID : m_session->GetMovableBodyIDs())
    {
        if(!m_session->SetMovingSolidParticipation(objectID, true, &error))
        {
            return false;
        }
    }

    return CaptureForNextPublication(error);
}

bool PhysicsSimulationController::ApplyMovingSolidParticipationPolicy(std::uint64_t sessionGeneration,
    std::vector<std::string>& participants, std::string& error)
{
    participants.clear();

    if(!CheckCommandSession(sessionGeneration, "Moving-solid participation", error))
    {
        return false;
    }

    if(!m_registeredDocument)
    {
        error = "Moving-solid participation requires the session's registered scene.";
        return false;
    }

    // The shared rule, asked with the feature on (the caller applies it only while the scene's moving solids are enabled), on the
    // document this session registered. Every admitted body must be one of the session's movable bodies: the rule never admits a
    // Static body, and every Dynamic or Kinematic PhysicsComponent is registered.
    AirSimulationSettings enabled;
    enabled.enabled = true;
    enabled.movingSolids = true;
    const std::vector<std::string> admitted = ResolveMovingSolidParticipants(*m_registeredDocument, enabled);
    const std::vector<std::string> movable = m_session->GetMovableBodyIDs();

    for(const std::string& objectID : admitted)
    {
        if(!std::binary_search(movable.begin(), movable.end(), objectID))
        {
            error = "Moving-solid participant " + objectID + " is not a movable body of the session.";
            return false;
        }

        if(!m_session->SetMovingSolidParticipation(objectID, true, &error))
        {
            return false;
        }

        participants.push_back(objectID);
    }

    return CaptureForNextPublication(error);
}

bool PhysicsSimulationController::SetMovingSolidParticipation(std::uint64_t sessionGeneration, std::string_view objectID,
    bool participates, std::string& error)
{
    if(!CheckCommandSession(sessionGeneration, "Moving-solid participation", error))
    {
        return false;
    }

    if(!m_session->SetMovingSolidParticipation(objectID, participates, &error))
    {
        return false;
    }

    return CaptureForNextPublication(error);
}

bool PhysicsSimulationController::AddObjects(std::uint64_t sessionGeneration, const SceneDocument& objects, bool presented,
    std::string& error)
{
    if(!CheckCommandSession(sessionGeneration, "Adding physics objects", error))
    {
        return false;
    }

    if(presented)
    {
        // 7d re-enables presented objects through the presentation owners; nothing presented is added yet.
        error = "Adding presented physics objects is not supported.";
        return false;
    }

    m_waitingStale = true;

    if(!m_session->AddObjects(objects, presented, &error))
    {
        return false;
    }

    // The added objects' poses (and moving solids) publish at the next boundary, with or without a step.
    if(!CaptureForNextPublication(error))
    {
        std::vector<std::string> added;

        for(const SceneObjectDocument& object : objects.objects)
        {
            added.push_back(object.id);
        }

        std::string ignored;
        m_session->RemoveObjects(added, nullptr, &ignored);
        return false;
    }

    return true;
}

bool PhysicsSimulationController::Reassociate(FileSceneRuntime& runtime, Renderer& renderer,
    std::span<const SceneStructureDelta::PlacedObject> placed, std::span<const std::string> removed, std::string& error)
{
    m_authoredCheck.reset();
    StreamingTelemetry::PhaseClock parts;

    if(!CaptureForNextPublication(error))
    {
        return false;
    }

    parts.Mark(StreamingTelemetry::Sample::SessionSnapshot);
    PhysicsPresentationLease lease;

    // The batch's objects only; the whole scene when its association cannot take them.
    if(runtime.UpdatePhysicsPresentationMembership(renderer, *m_registeredDocument, placed, removed, error))
    {
        parts.Mark(StreamingTelemetry::Sample::SessionMembership);

        if(!runtime.ApplyPhysicsPresentation(renderer, runtime.GetPhysicsPresentationSerial(), *m_snapshot, error, &lease))
        {
            return false;
        }
    }
    else
    {
        Log::Warning("Physics presentation associated with the whole scene: " + error);
        const auto association = runtime.AssociatePhysicsPresentation(renderer, *m_registeredDocument, error);

        if(!association || !runtime.ApplyPhysicsPresentation(renderer, *association, *m_snapshot, error, &lease))
        {
            return false;
        }
    }

    parts.Mark(StreamingTelemetry::Sample::SessionApply);
    m_associationSerial = runtime.GetPhysicsPresentationSerial();
    m_lease = lease;
    m_pendingPresentation = false;
    m_publishedUnpresented = m_unpresented;

    if(m_pendingCharacterDiagnostics)
    {
        m_publishedCharacterDiagnostics.swap(m_pendingCharacterDiagnostics);
        m_pendingCharacterDiagnostics.reset();
    }

    if(m_pendingMovingSolids)
    {
        m_publishedMovingSolids = std::move(m_pendingMovingSolids);
    }

    return true;
}

bool PhysicsSimulationController::InsertPresentedObjects(std::uint64_t sessionGeneration, FileSceneRuntime& runtime, Renderer& renderer,
    std::span<const SceneStructureDelta::PlacedObject> placed, bool disabled, std::string& error)
{
    if(!CheckCommandSession(sessionGeneration, "Adding presented physics objects", error) || !m_registeredDocument)
    {
        return false;
    }

    StreamingTelemetry::PhaseClock parts;
    // The bodies as Start registers them (the registry's physics inputs: a Local Level root at its world, every simulated object a
    // root), the batch's only.
    std::set<std::string_view> batch;

    for(const SceneStructureDelta::PlacedObject& entry : placed)
    {
        batch.insert(entry.object.id);
    }

    SceneDocument inputs;

    if(!runtime.CapturePhysicsInputs(inputs, error, &batch))
    {
        return false;
    }

    SceneDocument physicsObjects;
    std::vector<std::string> ids;

    for(SceneObjectDocument& object : inputs.objects)
    {
        if(!m_session->IsRegistered(object.id))
        {
            ids.push_back(object.id);
            physicsObjects.objects.push_back(std::move(object));
        }
    }

    m_waitingStale = true;
    parts.Mark(StreamingTelemetry::Sample::SessionInputs);

    if(!physicsObjects.objects.empty() && !m_session->AddObjects(physicsObjects, true, &error))
    {
        return false;
    }

    const auto rollBack = [&]
    {
        std::string ignored;

        if(!ids.empty())
        {
            m_session->RemoveObjects(ids, nullptr, &ignored);
        }

        std::erase_if(m_registeredDocument->objects, [&](const SceneObjectDocument& object) { return batch.contains(object.id); });
        m_authoredCheck.reset();
    };

    if(disabled && !ids.empty() && !m_session->SetObjectsEnabled(ids, false, nullptr, &error))
    {
        rollBack();
        return false;
    }

    parts.Mark(StreamingTelemetry::Sample::SessionBodies);
    // The registered document takes the objects where the scene's document has them (ascending positions).
    std::vector<SceneObjectDocument>& objects = m_registeredDocument->objects;
    std::vector<std::size_t> positions;
    std::vector<SceneObjectDocument> joining;
    joining.reserve(placed.size());

    for(const SceneStructureDelta::PlacedObject& entry : placed)
    {
        if(entry.index > objects.size() + positions.size() || (!positions.empty() && entry.index <= positions.back()))
        {
            rollBack();
            error = "An inserted object's position is outside the session's registered document.";
            return false;
        }

        positions.push_back(entry.index);
        joining.push_back(entry.object);
    }

    InsertPlaced(objects, positions, joining);
    parts.Mark(StreamingTelemetry::Sample::SessionDocument);

    if(!Reassociate(runtime, renderer, placed, {}, error))
    {
        rollBack();
        return false;
    }

    return true;
}

bool PhysicsSimulationController::RemovePresentedBodies(std::uint64_t sessionGeneration, std::span<const std::string> objectIDs,
    std::string& error)
{
    if(!CheckCommandSession(sessionGeneration, "Removing presented physics objects", error))
    {
        return false;
    }

    std::vector<std::string> registered;

    for(const std::string& id : objectIDs)
    {
        if(m_session->IsRegistered(id))
        {
            registered.push_back(id);
        }
    }

    return registered.empty() || RemoveObjects(sessionGeneration, registered, error);
}

bool PhysicsSimulationController::ForgetPresentedObjects(std::uint64_t sessionGeneration, FileSceneRuntime& runtime, Renderer& renderer,
    std::span<const std::string> objectIDs, std::string& error)
{
    if(!CheckCommandSession(sessionGeneration, "Forgetting presented objects", error) || !m_registeredDocument)
    {
        return false;
    }

    const std::set<std::string_view> removed(objectIDs.begin(), objectIDs.end());
    std::erase_if(m_registeredDocument->objects, [&](const SceneObjectDocument& object) { return removed.contains(object.id); });
    return Reassociate(runtime, renderer, {}, objectIDs, error);
}

bool PhysicsSimulationController::RemoveObjects(std::uint64_t sessionGeneration, std::span<const std::string> objectIDs,
    std::string& error)
{
    if(!CheckCommandSession(sessionGeneration, "Removing physics objects", error))
    {
        return false;
    }

    Physics::ScenePhysicsSession::RemovalEvents events;
    m_waitingStale = true;

    if(!m_session->RemoveObjects(objectIDs, &events, &error))
    {
        return false;
    }

#ifndef NDEBUG
    TrackRemoval(objectIDs, events);
#endif
    // Removed objects leave the next publication; a capture failure stops the session at its next Update.
    std::string captureError;
    CaptureForNextPublication(captureError);
    return true;
}

bool PhysicsSimulationController::SetObjectsEnabled(std::uint64_t sessionGeneration, std::span<const std::string> objectIDs,
    bool enabled, std::string& error)
{
    if(!CheckCommandSession(sessionGeneration, enabled ? "Enabling physics objects" : "Disabling physics objects", error))
    {
        return false;
    }

    Physics::ScenePhysicsSession::RemovalEvents events;

    if(!m_session->SetObjectsEnabled(objectIDs, enabled, &events, &error))
    {
        return false;
    }

#ifndef NDEBUG
    // A disable ends the published open pairs exactly as a removal does.
    if(!enabled)
    {
        TrackRemoval(objectIDs, events);
    }
#endif
    // Moving solids change with the participants' enable state.
    std::string captureError;
    CaptureForNextPublication(captureError);
    return true;
}

#ifndef NDEBUG
void PhysicsSimulationController::TrackPublishedEvents()
{
    if(!m_streamTracker)
    {
        return;
    }

    EventStreamTracker& tracker = *m_streamTracker;

    for(const Physics::ContactEvent& event : m_lastUpdateContactEvents)
    {
        const std::pair<std::string, std::string> pair{event.objectA, event.objectB};
        const auto preApplied = tracker.preAppliedContacts.find(pair);

        if(event.type == Physics::ContactEventType::End && preApplied != tracker.preAppliedContacts.end())
        {
            tracker.preAppliedContacts.erase(preApplied);
            continue;
        }

        const bool begin = event.type == Physics::ContactEventType::Begin;

        if(begin ? !tracker.contacts.insert(pair).second : tracker.contacts.erase(pair) == 0)
        {
            SceneEcsShadow::ReportFailure("PhysicsSimulationController::Update", "contact " + std::string(begin ? "Begin" : "End") +
                " of " + event.objectA + " and " + event.objectB + " does not follow the published stream");
        }
    }

    for(const Physics::TriggerEvent& event : m_lastUpdateTriggerEvents)
    {
        const std::pair<std::string, std::string> pair{event.triggerObjectID, event.otherObjectID};
        const auto preApplied = tracker.preAppliedTriggers.find(pair);

        if(event.type == Physics::TriggerEventType::Exit && preApplied != tracker.preAppliedTriggers.end())
        {
            tracker.preAppliedTriggers.erase(preApplied);
            continue;
        }

        const bool enter = event.type == Physics::TriggerEventType::Enter;

        if(enter ? !tracker.triggers.insert(pair).second : tracker.triggers.erase(pair) == 0)
        {
            SceneEcsShadow::ReportFailure("PhysicsSimulationController::Update", "trigger " + std::string(enter ? "Enter" : "Exit") +
                " of " + event.triggerObjectID + " and " + event.otherObjectID + " does not follow the published stream");
        }
    }
}

void PhysicsSimulationController::TrackRemoval(std::span<const std::string> objectIDs,
    const Physics::ScenePhysicsSession::RemovalEvents& events)
{
    if(!m_streamTracker)
    {
        return;
    }

    EventStreamTracker& tracker = *m_streamTracker;
    const std::set<std::string> removed(objectIDs.begin(), objectIDs.end());
    const auto involves = [&](const std::pair<std::string, std::string>& pair)
    {
        return removed.contains(pair.first) || removed.contains(pair.second);
    };

    // The pairs the published stream holds open for the removed objects must be exactly the synthesized ones.
    std::set<std::pair<std::string, std::string>> openContacts;
    std::set<std::pair<std::string, std::string>> openTriggers;
    std::copy_if(tracker.contacts.begin(), tracker.contacts.end(), std::inserter(openContacts, openContacts.end()), involves);
    std::copy_if(tracker.triggers.begin(), tracker.triggers.end(), std::inserter(openTriggers, openTriggers.end()), involves);
    std::set<std::pair<std::string, std::string>> endedContacts;
    std::set<std::pair<std::string, std::string>> endedTriggers;
    bool wellFormed = true;

    for(const Physics::ContactEvent& event : events.contacts)
    {
        wellFormed = wellFormed && event.type == Physics::ContactEventType::End && event.fixedStep == m_totalSteps + 1 &&
            endedContacts.emplace(event.objectA, event.objectB).second;
    }

    for(const Physics::TriggerEvent& event : events.triggers)
    {
        wellFormed = wellFormed && event.type == Physics::TriggerEventType::Exit && event.fixedStep == m_totalSteps + 1 &&
            endedTriggers.emplace(event.triggerObjectID, event.otherObjectID).second;
    }

    if(!wellFormed || endedContacts != openContacts || endedTriggers != openTriggers)
    {
        SceneEcsShadow::ReportFailure("PhysicsSimulationController::RemoveObjects", "the removal's End and Exit events (" +
            std::to_string(endedContacts.size()) + " contacts, " + std::to_string(endedTriggers.size()) +
            " triggers) are not the published stream's open pairs of the removed objects (" + std::to_string(openContacts.size()) +
            ", " + std::to_string(openTriggers.size()) + ")");
    }

    for(const auto& pair : endedContacts)
    {
        tracker.contacts.erase(pair);
        tracker.preAppliedContacts.insert(pair);
    }

    for(const auto& pair : endedTriggers)
    {
        tracker.triggers.erase(pair);
        tracker.preAppliedTriggers.insert(pair);
    }
}
#endif

void PhysicsSimulationController::ReleaseSimulation() noexcept
{
    m_pendingCharacterDiagnostics.reset();
    m_publishedCharacterDiagnostics.reset();
    m_pendingMovingSolids.reset();
    m_publishedMovingSolids.reset();
    m_waitingCollisions.clear();
    m_waitingByLevel.clear();
    m_waitingCursor = 0;
    m_preparingStart = false;

    if(const MeshCollisionLibrary::Statistics collision = m_collisionLibrary.GetStatistics(); m_session && collision.meshes > 0)
    {
        Log::Info("Physics: mesh collision this session: " + std::to_string(collision.loaded) + " loaded, " +
            std::to_string(collision.cooked) + " cooked, " + std::to_string(collision.failed) + " failed.");
    }

    m_session.reset();
    m_collisionLibrary.Trim();
    m_snapshot.reset();
    m_unpresented.reset();
    m_publishedUnpresented.reset();
#ifndef NDEBUG
    m_streamTracker.reset();
#endif
    m_lastUpdateContactEvents.clear();
    m_lastUpdateContactNotifications.clear();
    m_lastUpdateTriggerEvents.clear();
    m_registeredDocument.reset();
    m_associationSerial = 0;
    m_pendingPresentation = false;
    m_accumulatedTicks = 0.0;
    m_lastUpdateSteps = 0;
}

PhysicsSimulationController::Result PhysicsSimulationController::Stop(FileSceneRuntime& runtime, Renderer& renderer)
{
    if (!IsOwningThread())
    {
        return {Status::Failed, 0, "Stop requires the owning thread."};
    }
    ReleaseSimulation();
    if (!m_lease)
    {
        m_state = State::Inactive;
        return {Status::Stopped};
    }
    m_state = State::Stopping;
    std::string error;
    const auto readiness = runtime.ClearOwnedPhysicsPresentation(renderer, *m_lease, error);
    if (readiness == PhysicsPresentationReadiness::Retry)
    {
        return {Status::Pending, 0, error};
    }
    if (readiness == PhysicsPresentationReadiness::Failed)
    {
        return {Status::Failed, 0, error};
    }
    m_lease.reset();
    m_state = State::Inactive;
    return {readiness == PhysicsPresentationReadiness::Ready ? Status::Stopped : Status::Superseded, 0, error};
}

PhysicsSimulationController::Result PhysicsSimulationController::FailAndStop(
    FileSceneRuntime& runtime, Renderer& renderer, std::string message)
{
    // ECS phase 8 (8j): a failed simulation stops Play; the reason is logged (it was silent).
    Log::Warning("Physics simulation stopped: " + message);
    const auto cleanup = Stop(runtime, renderer);
    if (m_state == State::Stopping) message += " Cleanup requires another Stop at a safe boundary: " + cleanup.message;
    return {Status::Failed, 0, std::move(message)};
}
