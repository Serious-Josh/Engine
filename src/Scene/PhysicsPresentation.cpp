#include "Scene/FileSceneRuntime.h"
#include <atomic>
#include "Scene/ResidencyPacing.h"
#include "Scene/SceneDocumentAdapter.h"
#include "Renderer/Renderer.h"
#include "Renderer/RenderSlotView.h"

#include <exception>
#include <array>
#include <unordered_set>
#include <type_traits>
#include <utility>

namespace
{
    std::uint64_t NextAssociationSerial()
    {
        static std::atomic<std::uint64_t> nextSerial{0};
        return ++nextSerial;
    }
}

bool FileSceneRuntime::OwnsPhysicsPresentation(const Renderer& renderer, const PhysicsPresentationLease& lease) const noexcept
{
    return lease.revision != 0 && lease.revision == m_physicsPresentationRevision &&
        lease.runtimeIdentity == m_instanceIdentity && lease.rendererLifetime == renderer.m_scene->sceneResourceLifetime &&
        renderer.m_scene->sceneResourceIdentity == m_scene.GetIdentity() && m_scene.HasPhysicsPresentation() && m_activePresentationAssociation.has_value();
}

PhysicsPresentationReadiness FileSceneRuntime::GetPhysicsPresentationBoundaryReadiness(
    const Renderer& renderer, std::string& error, bool clearing) const
{
    if (std::this_thread::get_id() != m_ownerThread)
    {
        error = "Physics presentation must be accessed on its owning thread.";
        return PhysicsPresentationReadiness::Failed;
    }
    if (renderer.m_commandSubmissionAttempted || renderer.m_resizeFailed || renderer.m_scene->geometryUpdateFailed ||
        renderer.m_scene->sceneInitializationAttempt.failed)
    {
        error = "Renderer failure requires checked recovery before physics presentation publication.";
        return PhysicsPresentationReadiness::Failed;
    }
    return ValidatePhysicsPresentationBoundary(renderer, error, clearing)
        ? PhysicsPresentationReadiness::Ready : PhysicsPresentationReadiness::Retry;
}

PhysicsPresentationReadiness FileSceneRuntime::CheckPhysicsPresentation(Renderer& renderer,
    const PhysicsPresentationAssociation& association, const PhysicsPresentationLease& lease, std::string& error) const
{
    error.clear();
    try
    {
        if (std::this_thread::get_id() != m_ownerThread)
        {
            return GetPhysicsPresentationBoundaryReadiness(renderer, error, false);
        }
        if (!OwnsPhysicsPresentation(renderer, lease) || !ValidatePhysicsPresentationAssociation(renderer, association, error))
        {
            if (error.empty()) error = "Physics presentation was cleared, replaced or moved to another scene/renderer lifetime.";
            return PhysicsPresentationReadiness::Stale;
        }
        return GetPhysicsPresentationBoundaryReadiness(renderer, error, false);
    }
    catch (const std::exception& exception)
    {
        error = exception.what();
        return PhysicsPresentationReadiness::Failed;
    }
}

PhysicsPresentationReadiness FileSceneRuntime::CheckPhysicsPresentation(Renderer& renderer, std::uint64_t associationSerial,
    const PhysicsPresentationLease& lease, std::string& error) const
{
    error.clear();

    if(associationSerial == 0 || !m_activePresentationAssociation || m_activePresentationAssociation->serial != associationSerial)
    {
        error = "Physics presentation was cleared, replaced or moved to another scene/renderer lifetime.";
        return std::this_thread::get_id() != m_ownerThread ? GetPhysicsPresentationBoundaryReadiness(renderer, error, false) :
            PhysicsPresentationReadiness::Stale;
    }

#ifndef NDEBUG
    if(std::this_thread::get_id() == m_ownerThread)
    {
        CheckPresentationOwners();
        GuardPresentationMaterialIndices(renderer, false, false);
    }
#endif

    return CheckPhysicsPresentation(renderer, *m_activePresentationAssociation, lease, error);
}

bool FileSceneRuntime::ApplyPhysicsPresentation(Renderer& renderer, std::uint64_t associationSerial,
    const Physics::RuntimePoseSnapshot& snapshot, std::string& error, PhysicsPresentationLease* acceptedLease)
{
    if(associationSerial == 0 || !m_activePresentationAssociation || m_activePresentationAssociation->serial != associationSerial)
    {
        error = "Physics presentation was cleared, replaced or moved to another scene/renderer lifetime.";
        return false;
    }

    // The accepted association itself: ApplyPhysicsPresentation keeps it (the same serial is not copied again).
    return ApplyPhysicsPresentation(renderer, *m_activePresentationAssociation, snapshot, error, acceptedLease);
}

PhysicsPresentationReadiness FileSceneRuntime::ClearOwnedPhysicsPresentation(Renderer& renderer,
    const PhysicsPresentationLease& lease, std::string& error)
{
    error.clear();
    if (std::this_thread::get_id() != m_ownerThread)
    {
        return GetPhysicsPresentationBoundaryReadiness(renderer, error, true);
    }
    if (!OwnsPhysicsPresentation(renderer, lease))
    {
        error = "Owned physics presentation is no longer current; no presentation was cleared.";
        return PhysicsPresentationReadiness::Stale;
    }
    const auto readiness = GetPhysicsPresentationBoundaryReadiness(renderer, error, true);
    if (readiness != PhysicsPresentationReadiness::Ready)
    {
        return readiness;
    }
    return ClearPhysicsPresentation(renderer, error) ? PhysicsPresentationReadiness::Ready : PhysicsPresentationReadiness::Failed;
}

bool FileSceneRuntime::ValidatePhysicsPresentationBoundary(const Renderer& renderer, std::string& error, bool clearing) const
{
    if (std::this_thread::get_id() != m_ownerThread ||
        !renderer.CanEditPendingMaterialBindings(m_scene) ||
        (!clearing && (HasPreparedScene() || HasMaterialAssignment())))
    {
        error = "Physics presentation requires the owning main thread, active renderer scene and an idle publication boundary.";
        return false;
    }
    return true;
}

std::optional<PhysicsPresentationAssociation> FileSceneRuntime::AssociatePhysicsPresentation(
    Renderer& renderer, const SceneDocument& registeredDocument, std::string& error) const
{
    error.clear();
    try
    {
        if (!ValidatePhysicsPresentationBoundary(renderer, error))
        {
            return std::nullopt;
        }
        SceneDocument live;
        if (!CaptureLiveDocument(live, &error))
        {
            return std::nullopt;
        }
        if (!SceneDocumentsEqual(live, registeredDocument))
        {
            error = "Register physics from the current captured authored document before associating presentation.";
            return std::nullopt;
        }
        PhysicsPresentationAssociation association;
        association.serial = NextAssociationSerial();
        association.runtimeIdentity = m_instanceIdentity;
        association.structureRevision = m_scene.GetStructureRevision();
        association.rendererLifetime = renderer.m_scene->sceneResourceLifetime;
        association.materialBindingEpoch = renderer.m_scene->rayTracingScene.m_materialBindingEpoch;
        for (const auto& object : live.objects)
        {
            auto identity = GetObjectMetadata(object.id, &error);
            if (!identity)
            {
                return std::nullopt;
            }
            if (object.physics || object.characterController)
            {
                association.poseOwners.emplace_back(object.id, identity->runtimeIndex);
            }

            association.objects.push_back(std::move(*identity));
            association.components.push_back(object.physics);
            association.triggerComponents.push_back(object.triggerCollider);
            association.controllerComponents.push_back(object.characterController);
        }
        std::sort(association.poseOwners.begin(), association.poseOwners.end());
        return association;
    }
    catch (const std::exception& exception)
    {
        error = exception.what();
        return std::nullopt;
    }
}

bool FileSceneRuntime::UpdatePhysicsPresentationMembership(Renderer& renderer, const SceneDocument& registeredDocument,
    std::span<const SceneStructureDelta::PlacedObject> placed, std::span<const std::string> removed, std::string& error)
{
    error.clear();

    try
    {
        if(!m_activePresentationAssociation || !m_ecsShadow || !IsEcsRegistryCurrent() ||
            !ValidatePhysicsPresentationBoundary(renderer, error))
        {
            return false;
        }

        PhysicsPresentationAssociation& association = *m_activePresentationAssociation;
        const std::size_t before = association.objects.size();

        if(association.runtimeIdentity != m_instanceIdentity || association.rendererLifetime != renderer.m_scene->sceneResourceLifetime ||
            association.components.size() != before || association.triggerComponents.size() != before ||
            association.controllerComponents.size() != before)
        {
            error = "The accepted physics presentation belongs to another scene or renderer lifetime.";
            return false;
        }

        // Everything that can fail comes first.
        const std::set<std::string_view> leaving(removed.begin(), removed.end());
        std::vector<bool> gone(before, false);
        std::size_t left = 0;

        if(!leaving.empty())
        {
            for(std::size_t index = 0; index < before; ++index)
            {
                gone[index] = leaving.contains(association.objects[index].objectID);
                left += gone[index];
            }
        }

        const std::size_t count = before - left + placed.size();

        if(left != leaving.size() || count != m_ecsShadow->AuthoredCount() || count != registeredDocument.objects.size())
        {
            error = "The scene changed by more than these objects (" + std::to_string(before) + " presented, " +
                std::to_string(left) + " of " + std::to_string(leaving.size()) + " leaving, " + std::to_string(placed.size()) +
                " joining; the scene has " + std::to_string(m_ecsShadow->AuthoredCount()) + ", physics " +
                std::to_string(registeredDocument.objects.size()) + ").";
            return false;
        }

        // The objects that stay were checked when this batch's insertion or removal began, and nothing else changed since.
        const InPlaceStructureEdit& edit = m_lastInPlaceStructureEdit;
        const auto& verified = association.verified;
        const bool keepCheck = ResidencyPacing::KeepSessionChecksEnabled() && verified && verified->association == &association &&
            verified->registry == m_ecsShadow.get() && verified->registryGeneration == m_ecsShadow->Generation() &&
            verified->authoredCount == before && verified->mappingStructureRevision == verified->structureRevision &&
            edit.addedSlots.size() == placed.size() && edit.removedSlots.size() == left &&
            verified->editRevision == edit.fromEditRevision && m_fileScene.GetEditRevision() == edit.toEditRevision &&
            verified->structureRevision == edit.fromStructureRevision &&
            m_scene.GetStructureRevision() == edit.toStructureRevision &&
            m_objectMapping.structureRevision == edit.toStructureRevision;

        std::vector<std::size_t> positions;
        std::vector<SceneObjectMetadata> objects;
        std::vector<std::optional<Physics::PhysicsComponent>> components;
        std::vector<std::optional<Physics::TriggerColliderComponent>> triggers;
        std::vector<std::optional<Physics::CharacterControllerComponent>> controllers;
        std::vector<std::pair<std::string, RenderObjectID>> owners;
        objects.reserve(placed.size());

        for(const SceneStructureDelta::PlacedObject& entry : placed)
        {
            const std::optional<SceneObjectDocument> authored = ExtractAuthoredObject(m_ecsShadow->FindEntity(entry.object.id));
            std::optional<SceneObjectMetadata> identity = GetObjectMetadata(entry.object.id, &error);

            if(!authored || !identity || !SceneObjectDocumentsEqual(*authored, entry.object) || entry.index >= count ||
                (!positions.empty() && entry.index <= positions.back()))
            {
                error = "A joining object is not the scene's: " + entry.object.id;
                return false;
            }

            if(authored->physics || authored->characterController)
            {
                owners.emplace_back(entry.object.id, identity->runtimeIndex);
            }

            positions.push_back(entry.index);
            objects.push_back(std::move(*identity));
            components.push_back(authored->physics);
            triggers.push_back(authored->triggerCollider);
            controllers.push_back(authored->characterController);
        }

        if(left != 0)
        {
            const auto leave = [&gone](auto& values)
            {
                std::size_t kept = 0;

                for(std::size_t index = 0; index < gone.size(); ++index)
                {
                    if(!gone[index])
                    {
                        if(kept != index)
                        {
                            values[kept] = std::move(values[index]);
                        }

                        ++kept;
                    }
                }

                values.resize(kept);
            };
            leave(association.objects);
            leave(association.components);
            leave(association.triggerComponents);
            leave(association.controllerComponents);
            std::erase_if(association.poseOwners, [&](const auto& owner) { return leaving.contains(owner.first); });
        }

        if(!placed.empty())
        {
            InsertPlaced(association.objects, positions, objects);
            InsertPlaced(association.components, positions, components);
            InsertPlaced(association.triggerComponents, positions, triggers);
            InsertPlaced(association.controllerComponents, positions, controllers);
            std::sort(owners.begin(), owners.end());
            const auto middle = static_cast<std::ptrdiff_t>(association.poseOwners.size());
            association.poseOwners.insert(association.poseOwners.end(), std::make_move_iterator(owners.begin()),
                std::make_move_iterator(owners.end()));
            std::inplace_merge(association.poseOwners.begin(), association.poseOwners.begin() + middle, association.poseOwners.end());
        }

        // An object keeps its slot while others join and leave; the revisions are the scene's.
        for(SceneObjectMetadata& object : association.objects)
        {
            object.structureRevision = m_objectMapping.structureRevision;
            object.bindingRevision = m_scene.GetSlots().GetBindingRevision(object.runtimeIndex);
        }

        association.serial = NextAssociationSerial();
        association.structureRevision = m_scene.GetStructureRevision();
        association.materialBindingEpoch = renderer.m_scene->rayTracingScene.m_materialBindingEpoch;

        // The joining objects were checked one by one above. Debug builds still compare with the whole check.
        if(keepCheck)
        {
            const auto revisions = m_scene.GetSlots().GetBindingRevisions();
            association.verified = PhysicsPresentationAssociation::VerifiedInputs{m_ecsShadow.get(), m_ecsShadow->Generation(), count,
                m_fileScene.GetEditRevision(), m_scene.GetStructureRevision(), m_objectMapping.structureRevision,
                {revisions.begin(), revisions.end()}, &association};
        }
        else
        {
            association.verified.reset();
        }

#ifndef NDEBUG
        GuardPresentationMaterialIndices(renderer, true, false);

        if(SceneEcsShadow::CheckEnabled())
        {
            std::string detail;
            const auto whole = AssociatePhysicsPresentation(renderer, registeredDocument, detail);
            const auto sameObject = [](const SceneObjectMetadata& one, const SceneObjectMetadata& other)
            {
                return one.name == other.name && one.meshReference == other.meshReference &&
                    one.materialReference == other.materialReference && one.objectID == other.objectID && one.sceneID == other.sceneID &&
                    one.runtimeIndex == other.runtimeIndex && one.runtimeIdentity == other.runtimeIdentity &&
                    one.structureRevision == other.structureRevision && one.materialSlotBindings == other.materialSlotBindings &&
                    one.bindingRevision == other.bindingRevision;
            };

            if(!whole || !std::ranges::equal(whole->objects, association.objects, sameObject) || whole->components != association.components ||
                whole->triggerComponents != association.triggerComponents || whole->controllerComponents != association.controllerComponents ||
                whole->poseOwners != association.poseOwners)
            {
                SceneEcsShadow::ReportFailure("UpdatePhysicsPresentationMembership",
                    "the updated association differs from a whole one " + detail);
            }
        }
#endif
        return true;
    }
    catch(const std::exception& exception)
    {
        error = exception.what();
        return false;
    }
}

bool FileSceneRuntime::ValidatePhysicsPresentationAssociation(const Renderer& renderer,
    const PhysicsPresentationAssociation& association, std::string& error) const
{
    if (association.rendererLifetime != renderer.m_scene->sceneResourceLifetime ||
        association.materialBindingEpoch != renderer.m_scene->rayTracingScene.m_materialBindingEpoch)
    {
        error = "Physics presentation renderer lifetime or DXR/material publication epoch is stale.";
        return false;
    }
    // ECS phase 8 (8k-3c): the association covers every authored entity.
    const std::size_t authored = m_ecsShadow ? m_ecsShadow->AuthoredCount() : m_fileScene.GetDocument().objects.size();
    if(association.runtimeIdentity != m_instanceIdentity ||
        association.structureRevision != m_scene.GetStructureRevision() ||
        association.objects.size() != authored ||
        association.components.size() != authored ||
        association.triggerComponents.size() != authored ||
        association.controllerComponents.size() != authored)
    {
        error = "Physics presentation association belongs to an obsolete runtime or scene membership.";
        return false;
    }
    // The scene-wide state GetObjectPresentation would revalidate for every object is checked once
    // (O(N)); each identity is then compared with exactly the values that read would accept.
    Ecs::Entity unused = Ecs::NullEntity;

    if (!ValidateObjectMetadataState(std::nullopt, unused, &error))
    {
        return false;
    }

    const auto& mapping = m_objectMapping;

    // ECS phase 7 (7a-1): the per-object comparison below reads only the document, the mapping and the binding revisions; it
    // passed under exactly these inputs, so it passes again (the whole loop runs as the Debug compare).
    if(!m_ecsShadow || !IsEcsRegistryCurrent())
    {
        error = "The scene's registry is not current.";
        return false;
    }

    PhysicsPresentationAssociation::VerifiedInputs inputs{m_ecsShadow.get(), m_ecsShadow->Generation(), authored,
        m_fileScene.GetEditRevision(), m_scene.GetStructureRevision(), mapping.structureRevision, {}};
    const bool keep = association.verified && association.verified->association == &association &&
        association.verified->registry == inputs.registry && association.verified->registryGeneration == inputs.registryGeneration &&
        association.verified->authoredCount == inputs.authoredCount &&
        association.verified->editRevision == inputs.editRevision &&
        association.verified->structureRevision == inputs.structureRevision &&
        association.verified->mappingStructureRevision == inputs.mappingStructureRevision &&
        std::ranges::equal(association.verified->bindingRevisions, m_scene.GetSlots().GetBindingRevisions());
    bool compare = false;
#ifndef NDEBUG
    compare = keep && SceneEcsShadow::CheckEnabled();
#endif

    if (keep && !compare)
    {
        return true;
    }

    // The authored entities in document order (the association's order).
    const Ecs::Registry& registry = m_ecsShadow->Registry();
    const std::vector<Ecs::Entity> ordered = m_ecsShadow->EntitiesInDocumentOrder();
    const std::string sceneID = GetSceneSettings()->id;

    if(ordered.size() != association.objects.size())
    {
        error = "Physics presentation association belongs to an obsolete runtime or scene membership.";
        return false;
    }

    const auto same = [](const auto* value, const auto& expected)
    {
        return (value != nullptr) == expected.has_value() && (value == nullptr || *value == *expected);
    };

    for (std::size_t index = 0; index < association.objects.size(); ++index)
    {
        const auto& identity = association.objects[index];
        const auto found = mapping.idToRuntimeIndex.find(identity.objectID);

        if (found == mapping.idToRuntimeIndex.end())
        {
            error = "Scene object persistent ID is not present in the current runtime mapping.";
            return false;
        }

        // The validated mapping is a bijection over document objects, so the slot has document metadata.
        if (identity.sceneID != sceneID || identity.runtimeIdentity != m_instanceIdentity ||
            identity.structureRevision != mapping.structureRevision || identity.runtimeIndex != found->second ||
            identity.bindingRevision != m_scene.GetSlots().GetBindingRevision(found->second))
        {
            error = "Presentation read belongs to a stale scene object or binding.";
            return false;
        }

        const Ecs::Entity entity = ordered[index];
        if(m_ecsShadow->EntityRuntimeID(entity) != identity.objectID ||
            !same(registry.TryGet<Physics::PhysicsComponent>(entity), association.components[index]) ||
            !same(registry.TryGet<Physics::TriggerColliderComponent>(entity), association.triggerComponents[index]) ||
            !same(registry.TryGet<Physics::CharacterControllerComponent>(entity), association.controllerComponents[index]))
        {
            error = "Authored physics configuration changed; register a new session and association.";

            if (compare)
            {
                SceneEcsShadow::ReportFailure("ValidatePhysicsPresentationAssociation",
                    "a kept association check differs from the whole check");
            }

            association.verified.reset();
            return false;
        }
    }

    inputs.bindingRevisions.assign(m_scene.GetSlots().GetBindingRevisions().begin(), m_scene.GetSlots().GetBindingRevisions().end());
    inputs.association = &association;
    association.verified = std::move(inputs);
    return true;
}

bool FileSceneRuntime::PreparePhysicsPresentation(const Physics::RuntimePoseSnapshot& snapshot,
    std::vector<std::optional<Physics::Pose>>& poses,
    std::string& error) const
{
    poses.assign(m_scene.GetSlots().Count(), std::nullopt);

    // ECS phase 7 (7a-1): the owners the association recorded (sorted like the snapshot), instead of a document scan.
    if (!m_activePresentationOwners)
    {
        error = "Physics presentation has no recorded pose owners.";
        return false;
    }

    const auto& owners = *m_activePresentationOwners;
    const auto& entries = snapshot.GetEntries();

    if (entries.size() != owners.size())
    {
        error = "Physics presentation requires exactly one pose for every registered physics or controller object.";
        return false;
    }

    for (std::size_t index = 0; index < entries.size(); ++index)
    {
        if (entries[index].objectID != owners[index].first)
        {
            error = "Unknown or duplicate physics presentation object ID: " + entries[index].objectID;
            return false;
        }

        if (!Physics::ValidateRuntimePose(entries[index].pose, &error))
        {
            return false;
        }

        const RenderObjectID slot = owners[index].second;
        Physics::ComposeRuntimeModelMatrix(entries[index].pose, m_scene.GetSlots().GetLocalTransform(slot).scale);
        poses[slot] = entries[index].pose;
    }

    return true;
}

bool FileSceneRuntime::ApplyPhysicsPresentation(Renderer& renderer,
    const PhysicsPresentationAssociation& association, const Physics::RuntimePoseSnapshot& snapshot, std::string& error,
    PhysicsPresentationLease* acceptedLease)
{
    // ECS phase 7 (7a-1): the validated index and the retained hierarchy do not read presentation; when they described the
    // runtime before this commit they are kept under the new key after it (Debug: compared with a whole validation).
    const auto storageBefore = CaptureMetadataFingerprint();
    const bool indexWasCurrent = m_validatedIndex && m_validatedIndex->valid &&
        m_validatedIndex->storage == storageBefore && m_validatedIndex->editRevision == m_fileScene.GetEditRevision() &&
        m_validatedIndex->validityEpoch == m_validityEpoch;
    const bool hierarchyWasCurrent = indexWasCurrent && m_retainedHierarchy && m_retainedHierarchy->storage == storageBefore &&
        m_retainedHierarchy->editRevision == m_fileScene.GetEditRevision() && m_retainedHierarchy->validityEpoch == m_validityEpoch;
    InvalidateValidatedObjects(); // Revised S0.3: runtime bindings or presentation change here.
    const auto stampIndex = [&]
    {
        if (!indexWasCurrent || !m_validatedIndex)
        {
            return false;
        }

        m_validatedIndex->storage = CaptureMetadataFingerprint();
        m_validatedIndex->validityEpoch = m_validityEpoch;

        if (hierarchyWasCurrent && m_retainedHierarchy)
        {
            m_retainedHierarchy->storage = m_validatedIndex->storage;
            m_retainedHierarchy->validityEpoch = m_validityEpoch;
        }

        return true;
    };
    const auto keepIndex = [&]
    {
        if (!stampIndex())
        {
            return;
        }

#ifndef NDEBUG
        if (SceneEcsShadow::CheckEnabled())
        {
            std::vector<Ecs::Entity> fresh(m_scene.GetSlots().Count(), Ecs::NullEntity);
            Ecs::Entity unused = Ecs::NullEntity;
            std::string freshError;

            if (!ValidateObjectMetadataStateFully(std::nullopt, unused, &freshError, &fresh) || fresh != m_validatedIndex->byIndex)
            {
                SceneEcsShadow::ReportFailure("ApplyPhysicsPresentation", "the kept validated index differs from a whole validation");
                m_validatedIndex.reset();
                m_retainedHierarchy.reset();
            }
        }
#endif
    };

    // Nothing has changed yet: the checks below read the index as it is, instead of building it again from every object.
    if (ResidencyPacing::KeepSessionChecksEnabled())
    {
        stampIndex();
    }

    error.clear();
    try
    {
        if (!ValidatePhysicsPresentationBoundary(renderer, error))
        {
            return false;
        }
        if (!ValidatePhysicsPresentationAssociation(renderer, association, error))
        {
            return false;
        }
        // The owners PreparePhysicsPresentation reads (from this association).
        m_activePresentationOwners = &association.poseOwners;
        if (m_physicsPresentationRevision == UINT64_MAX)
        {
            error = "Physics presentation ownership revisions are exhausted.";
            return false;
        }
        std::vector<std::optional<Physics::Pose>> poses;
        if (!PreparePhysicsPresentation(snapshot, poses, error))
        {
            return false;
        }
        // All fallible work precedes acceptance. Main-thread publication has no
        // callbacks or submission between validation and commit. Existing async
        // candidates compare these effective matrices before adoption and refresh.
        for (const auto& object : m_scene.GetSlots())
        {
            object.GetPresentationTransform();
        }
        // Hierarchy descendants are evaluated against exactly these accepted poses.
        if (!ValidateHierarchyAssociation(&error))
        {
            return false;
        }

        // ECS phase 7 (7a-1): the same association accepted again is not copied again.
        const bool sameAssociation = m_activePresentationAssociation &&
            m_activePresentationAssociation->serial == association.serial && association.serial != 0;
        std::optional<PhysicsPresentationAssociation> acceptedAssociation;

        if (!sameAssociation)
        {
            acceptedAssociation.emplace(association);
        }

        if (!m_scene.PreparePresentationCommit(poses))
        {
            error = "Accepted physics poses produce an invalid hierarchy descendant world.";
            return false;
        }

        m_scene.CommitPresentation(poses, true);
        static_assert(std::is_nothrow_swappable_v<decltype(m_activePresentationAssociation)>);

        if (!sameAssociation)
        {
            m_activePresentationAssociation.swap(acceptedAssociation);
        }

        // ECS phase 9 (9c-1): the owners of the association this runtime keeps (the one passed in may be a caller's local).
        m_activePresentationOwners = &m_activePresentationAssociation->poseOwners;
#ifndef NDEBUG
        if (!sameAssociation)
        {
            GuardPresentationMaterialIndices(renderer, true, false);
        }
#endif

        keepIndex();
        ++m_physicsPresentationRevision;
        if (acceptedLease)
        {
            acceptedLease->runtimeIdentity = m_instanceIdentity;
            acceptedLease->rendererLifetime = renderer.m_scene->sceneResourceLifetime;
            acceptedLease->revision = m_physicsPresentationRevision;
        }
        return true;
    }
    catch (const std::exception& exception)
    {
        error = exception.what();
        return false;
    }
}

bool FileSceneRuntime::ClearPhysicsPresentation(Renderer& renderer, std::string& error)
{
    InvalidateValidatedObjects(); // Revised S0.3: runtime bindings or presentation change here.

    error.clear();
    try
    {
        // Clear changes no authored data or bindings. Prepared candidates remain
        // protected by their existing matrix freshness checks at acceptance.
        if (!ValidatePhysicsPresentationBoundary(renderer, error, true))
        {
            return false;
        }
        for (const auto& object : m_scene.GetSlots())
        {
            object.GetPresentationTransform();
        }
        // Authored descendant worlds are validated on every edit, so restoring them cannot fail.
        if (!m_scene.PreparePresentationCommit())
        {
            error = "Authored hierarchy worlds are invalid; physics presentation was retained.";
            return false;
        }

        m_scene.CommitPresentation({}, false);
        // Gameplay runtime local transforms never outlive the simulation they ran beside.
        m_scene.ClearRuntimeLocalTransforms();
        m_activePresentationAssociation.reset();
        m_activePresentationOwners = nullptr;
        return true;
    }
    catch (const std::exception& exception)
    {
        error = exception.what();
        return false;
    }
}

void FileSceneRuntime::RevalidatePhysicsPresentationBindings(const Renderer& renderer) noexcept
{
    if (!m_activePresentationAssociation || !m_scene.HasPhysicsPresentation()) return;
    // Membership, runtime and index identity cannot change in binding-only commits.
    // Existing publication acceptance has already checked the complete source map
    // and candidate's effective matrices. No allocation or GPU work occurs here.
    auto& association = *m_activePresentationAssociation;
    for (auto& object : association.objects)
    {
        object.bindingRevision = m_scene.GetSlots().GetBindingRevision(object.runtimeIndex);
    }
    association.materialBindingEpoch = renderer.m_scene->rayTracingScene.m_materialBindingEpoch;

#ifndef NDEBUG
    // ECS phase 9 (9c-1): a table publication before this binding publication is checked on the slots it left bound as they
    // were; then the record starts again from the new bindings.
    GuardPresentationMaterialIndices(renderer, false, true);
    GuardPresentationMaterialIndices(renderer, true, false);
#endif
}

#ifndef NDEBUG
void FileSceneRuntime::GuardPresentationMaterialIndices(const Renderer& renderer, bool record, bool skipRebound) const noexcept
{
    if (!m_activePresentationAssociation || !SceneEcsShadow::CheckEnabled())
    {
        return;
    }

    try
    {
        auto& guard = m_activePresentationAssociation->materialIndexGuard;
        const std::uint64_t revision = renderer.GetMaterialTableRevision();

        if (!record && (!guard || guard->tableRevision == revision))
        {
            return;
        }

        const RenderSlotView slots(m_scene);
        const auto& bindingRevisions = m_scene.GetSlots().GetBindingRevisions();
        std::vector<std::vector<unsigned int>> indices(slots.Count());

        for (RenderObjectID slot = 0; slot < slots.Count(); ++slot)
        {
            // Runtime slots are bound by spawns (9c-4), not by publications.
            if (!slots.IsLive(slot) || m_scene.IsRuntimeSlot(slot) || !slots.GetMaterial(slot))
            {
                continue;
            }

            indices[slot].push_back(slots.GetMaterial(slot)->gpuIndex);

            for (const auto& [name, material] : slots.GetSlotMaterials(slot))
            {
                indices[slot].push_back(material ? material->gpuIndex : UINT_MAX);
            }
        }

        if (!record)
        {
            const std::size_t count = (std::min)(indices.size(), guard->indices.size());
            const bool sameSize = guard->indices.size() == indices.size() && guard->bindingRevisions.size() == bindingRevisions.size();

            for (std::size_t slot = 0; slot < count; ++slot)
            {
                // ECS phase 9 (9c-3): runtime slots are bound by spawns and their residency, not by table publications. 9c-5: so
                // is a released one (a slot that is no longer live with the structure revision unchanged was a runtime slot).
                if (m_scene.IsRuntimeSlot(slot) || !m_scene.IsSlotLive(slot))
                {
                    continue;
                }

                const bool rebound = slot >= bindingRevisions.size() || slot >= guard->bindingRevisions.size() ||
                    bindingRevisions[slot] != guard->bindingRevisions[slot];

                if (rebound && skipRebound)
                {
                    continue;
                }

                if (rebound || indices[slot] != guard->indices[slot] || !sameSize)
                {
                    SceneEcsShadow::ReportFailure("GuardPresentationMaterialIndices",
                        "a material-table publication during Play changed slot " + std::to_string(slot) +
                        "'s material indices or binding revision");
                    break;
                }
            }

            guard->tableRevision = revision;
            return;
        }

        PhysicsPresentationAssociation::MaterialIndexGuard fresh;
        fresh.tableRevision = revision;
        fresh.indices = std::move(indices);
        fresh.bindingRevisions.assign(bindingRevisions.begin(), bindingRevisions.end());
        guard = std::move(fresh);
    }
    catch (const std::exception&)
    {
        // Debug-only evidence: an allocation failure drops the record (no check until the next one).
        m_activePresentationAssociation->materialIndexGuard.reset();
    }
}

void FileSceneRuntime::CheckPresentationOwners() const noexcept
{
    if (m_activePresentationOwners && (!m_activePresentationAssociation ||
        m_activePresentationOwners != &m_activePresentationAssociation->poseOwners))
    {
        SceneEcsShadow::ReportFailure("CheckPresentationOwners", "the pose owners point outside the accepted association");
    }
}
#endif

std::vector<FileSceneRuntime::ColliderEntity> FileSceneRuntime::CollectColliderEntities() const
{
    const auto fromDocument = [&]
    {
        std::vector<ColliderEntity> colliders;

        for(const SceneObjectDocument& object : m_fileScene.GetDocument().objects)
        {
            if(object.physics || object.triggerCollider || object.characterController)
            {
                colliders.push_back({object.id, object.physics ? &*object.physics : nullptr,
                    object.triggerCollider ? &*object.triggerCollider : nullptr,
                    object.characterController ? &*object.characterController : nullptr});
            }
        }

        return colliders;
    };

    const SceneEcsShadow* shadow = m_ecsShadow.get();

    if(!shadow || !IsEcsRegistryCurrent())
    {
        CountDocumentFallback("collider overlay");
        return fromDocument();
    }

    const Ecs::Registry& registry = shadow->Registry();
    std::vector<std::pair<std::uint64_t, Ecs::Entity>> keyed;
    const auto gather = [&](const Ecs::ComponentPoolBase* pool)
    {
        if(pool == nullptr)
        {
            return;
        }

        for(const Ecs::Entity entity : pool->Entities())
        {
            const SceneEcs::DocumentOrder* order = registry.TryGet<SceneEcs::DocumentOrder>(entity);

            if(order != nullptr && !registry.Has<SceneEcs::RuntimeEntity>(entity))
            {
                keyed.emplace_back(order->key, entity);
            }
        }
    };
    gather(registry.PoolOf(Ecs::ComponentTypeIdOf<Physics::PhysicsComponent>()));
    gather(registry.PoolOf(Ecs::ComponentTypeIdOf<Physics::TriggerColliderComponent>()));
    gather(registry.PoolOf(Ecs::ComponentTypeIdOf<Physics::CharacterControllerComponent>()));
    std::sort(keyed.begin(), keyed.end(), [](const auto& left, const auto& right) { return left.first < right.first; });
    keyed.erase(std::unique(keyed.begin(), keyed.end()), keyed.end());
    std::vector<ColliderEntity> colliders;
    colliders.reserve(keyed.size());

    for(const auto& [key, entity] : keyed)
    {
        colliders.push_back({shadow->EntityRuntimeID(entity), registry.TryGet<Physics::PhysicsComponent>(entity),
            registry.TryGet<Physics::TriggerColliderComponent>(entity), registry.TryGet<Physics::CharacterControllerComponent>(entity)});
    }

    SceneEcsShadow::CountRegistryRead();
    return colliders;
}

bool FileSceneRuntime::CaptureEditorColliderOverlay(const Renderer& renderer, EditorColliderOverlay& output,
    std::string& error, std::span<const Physics::CharacterControllerDiagnostics> controllerDiagnostics) const
{
    // Failure must leave no old frame payload for a caller to accidentally reuse.
    output = {};
    error.clear();
    if(m_archiveScene)
    {
        return false;
    }
    if(std::this_thread::get_id() != m_ownerThread)
    {
        return false;
    }
    const bool ownsActiveRendererScene = renderer.m_scene->sceneResourceIdentity == m_scene.GetIdentity() &&
        renderer.m_scene->sceneResourceLifetime != 0;
    if(!ownsActiveRendererScene)
    {
        return false;
    }

    // ECS phase 8 (8i-2): the collider entities from the registry, every frame the overlay is drawn.
    std::vector<ColliderEntity> colliders = CollectColliderEntities();
    std::erase_if(colliders, [this](const ColliderEntity& collider) { return !IsLevelDrawn(collider.id); });
    // Both optional components count independently, across all six shape/role batches.
    std::size_t colliderCount = 0;
    std::size_t characterCount = 0;
    std::array<std::array<std::size_t, 3>, 2> counts{};
    for(const auto& authoredObject : colliders)
    {
        const auto countComponent = [&](const auto& component, std::size_t role)
        {
            if(!component)
            {
                return true;
            }

            // Mesh and Convex Hull colliders are drawn for the selected objects, from their cooked data (CollisionControls.cpp).
            if(Physics::UsesCollisionGeometry(component->colliderType))
            {
                return true;
            }

            const auto shape = static_cast<std::size_t>(component->colliderType);

            if(shape >= counts[role].size() || colliderCount == EditorColliderOverlay::MaxColliders)
            {
                return false;
            }

            ++colliderCount;
            ++counts[role][shape];
            return true;
        };

        if(!countComponent(authoredObject.physics, 0) || !countComponent(authoredObject.triggerCollider, 1))
        {
            error = "Editor collider overlay capacity exceeded or shape is invalid.";
            return false;
        }

        characterCount += authoredObject.characterController ? 1 : 0;
    }
    // Every controller may add a capsule plus a bounded set of diagnostic markers.
    const std::size_t remainingCapacity = EditorColliderOverlay::MaxColliders - colliderCount;

    if(characterCount > remainingCapacity / EditorColliderOverlay::MaxMarkersPerCharacter)
    {
        error = "Editor collider overlay capacity exceeded by Character Controller diagnostics.";
        return false;
    }
    if(colliderCount == 0 && characterCount == 0)
    {
        return true;
    }
    try
    {
        const bool presentationActive = m_scene.HasPhysicsPresentation();
        if(presentationActive)
        {
            // Copied poses are usable only while their original stable-ID/binding
            // association is current. Deferred publication must not use newer solver poses.
            if(!m_activePresentationAssociation)
            {
                return false;
            }
            if(!ValidatePhysicsPresentationAssociation(renderer, *m_activePresentationAssociation, error))
            {
                return false;
            }
        }

        EditorColliderOverlay capturedOverlay;
        capturedOverlay.scene = m_scene.GetIdentity();
        capturedOverlay.structureRevision = m_scene.GetStructureRevision();
        capturedOverlay.rendererLifetime = renderer.m_scene->sceneResourceLifetime;
        capturedOverlay.boxColliderWorldTransforms.reserve(counts[0][0]);
        capturedOverlay.sphereColliderWorldTransforms.reserve(counts[0][1]);
        capturedOverlay.capsuleColliders.reserve(counts[0][2]);
        capturedOverlay.triggerBoxWorldTransforms.reserve(counts[1][0]);
        capturedOverlay.triggerSphereWorldTransforms.reserve(counts[1][1]);
        capturedOverlay.triggerCapsules.reserve(counts[1][2]);
        capturedOverlay.characterMarkers.reserve(characterCount * EditorColliderOverlay::MaxMarkersPerCharacter);

        for(const auto& authoredObject : colliders)
        {
            // Only the slot: GetObjectMetadata copies the whole object, too much for each of a World's thousands of colliders.
            const auto mapped = m_objectMapping.idToRuntimeIndex.find(authoredObject.id);

            if(mapped == m_objectMapping.idToRuntimeIndex.end() || mapped->second >= m_scene.GetSlots().Count())
            {
                error = "Collider object has no render slot: " + authoredObject.id;
                return false;
            }

            // Each builder accepts only its own collider type, so a shape can never be
            // drawn with another shape's geometry.
            const RenderSlotView slots(m_scene);
            const RenderObjectID slot = mapped->second;
            const auto appendComponent = [&](const auto& component, bool trigger, bool usePresentation)
            {
                if(Physics::UsesCollisionGeometry(component.colliderType))
                {
                    return true;
                }

                auto& boxes = trigger ? capturedOverlay.triggerBoxWorldTransforms :
                    capturedOverlay.boxColliderWorldTransforms;
                auto& spheres = trigger ? capturedOverlay.triggerSphereWorldTransforms :
                    capturedOverlay.sphereColliderWorldTransforms;
                auto& capsules = trigger ? capturedOverlay.triggerCapsules : capturedOverlay.capsuleColliders;
                bool placementValid = false;

                switch(component.colliderType)
                {
                case Physics::ColliderType::Sphere:
                {
                    Matrix4 colliderWorldTransform;
                    placementValid = BuildColliderSphereMatrix(component, slots, slot, usePresentation,
                        colliderWorldTransform);

                    if(placementValid)
                    {
                        spheres.push_back(colliderWorldTransform);
                    }

                    break;
                }

                case Physics::ColliderType::Capsule:
                {
                    CapsuleColliderOverlay capsuleCollider;
                    placementValid = BuildColliderCapsule(component, slots, slot, usePresentation, capsuleCollider);

                    if(placementValid)
                    {
                        capsules.push_back(capsuleCollider);
                    }

                    break;
                }

                default:
                {
                    Matrix4 colliderWorldTransform;
                    placementValid = BuildColliderBoxMatrix(component, slots, slot, usePresentation,
                        colliderWorldTransform);

                    if(placementValid)
                    {
                        boxes.push_back(colliderWorldTransform);
                    }

                    break;
                }
                }

                return placementValid;
            };

            const bool solidValid = !authoredObject.physics || appendComponent(*authoredObject.physics, false, presentationActive);

            // Internal Static sensor hosts retain the locked authored pose, while triggers on a
            // presented body or a controller's Kinematic host use only the accepted
            // presentation, never a newer solver snapshot.
            const bool triggerFollowsPresentation = presentationActive &&
                (authoredObject.physics != nullptr || authoredObject.characterController != nullptr);
            const bool triggerValid = !authoredObject.triggerCollider || appendComponent(*authoredObject.triggerCollider, true,
                triggerFollowsPresentation);
            bool characterValid = true;

            if(authoredObject.characterController)
            {
                CapsuleColliderOverlay capsule;
                characterValid = BuildCharacterControllerCapsule(*authoredObject.characterController, slots, slot,
                    presentationActive, capsule);

                // Diagnostics are drawn only when they describe exactly the presented pose.
                const Physics::CharacterControllerDiagnostics* diagnostics = nullptr;

                const auto presentedPose = slots.GetPhysicsPresentationPose(slot);

                if(characterValid && presentationActive && presentedPose)
                {
                    const auto& presented = *presentedPose;

                    for(const auto& candidate : controllerDiagnostics)
                    {
                        const auto& pose = candidate.pose;
                        const bool samePose = pose.position.x == presented.position.x &&
                            pose.position.y == presented.position.y && pose.position.z == presented.position.z &&
                            pose.orientation.x == presented.orientation.x && pose.orientation.y == presented.orientation.y &&
                            pose.orientation.z == presented.orientation.z && pose.orientation.w == presented.orientation.w;

                        if(candidate.objectID == authoredObject.id && samePose)
                        {
                            diagnostics = &candidate;
                            break;
                        }
                    }
                }

                const bool alert = diagnostics && (diagnostics->recovery == Physics::CharacterRecovery::Unresolved ||
                    diagnostics->lastStatus == Physics::CharacterMoveStatus::PenetrationRejected ||
                    diagnostics->lastStatus == Physics::CharacterMoveStatus::QueryCapacityExceeded);

                if(characterValid)
                {
                    capturedOverlay.characterMarkers.push_back({capsule.colliderWorldTransform, ColliderOverlayShape::Capsule,
                        alert ? ColliderOverlayRole::CharacterAlert : ColliderOverlayRole::CharacterController,
                        capsule.halfCylinderHeightInRadii});
                }

                if(diagnostics)
                {
                    AppendCharacterDiagnosticMarkers(*diagnostics, capturedOverlay.characterMarkers);
                }
            }

            if(!solidValid || !triggerValid || !characterValid)
            {
                error = "Collider placement is invalid or its accepted presentation pose is unavailable: " + authoredObject.id;
                return false;
            }
        }

        // Publish the owned matrix copies only after every collider passed validation.
        output = std::move(capturedOverlay);
        return true;
    }
    catch(const std::exception& exception)
    {
        error = exception.what();
        return false;
    }
}
