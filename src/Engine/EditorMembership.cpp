#include "Debug/StreamingTelemetry.h"
#include "Engine/Engine.h"
#include "Editor/ScenePrimitiveCreation.h"
#include "Project/ProjectPaths.h"
#include "DemoContent/FileBackedDemoScene.h"
#include "Core/Log.h"
#include "Scene/SceneDocumentAdapter.h"
#include "Scene/SceneEcsShadow.h"
#include "Scene/SceneHierarchyEdits.h"
#include "assets/ProjectCompositeWorld.h"
#include "assets/MaterialAssetSerializer.h"
#include "assets/ProjectAssetResolver.h"
#include <exception>
#include <string>
#include <new>
#include <algorithm>
#include <chrono>
#include <string_view>
#include <unordered_set>
#include <vector>

bool Engine::BeginEditorMembership(Editor::HistoryReplayRequest request, bool replay, std::string& error,
    std::optional<SceneObjectMetadata> deletion)
{
    if (PhysicsBlocksSceneEdits())
    {
        error = "Stop physics before changing scene membership or replaying history.";
        return false;
    }

    // ECS phase 6 (6c, 6f): a request staged as a structural delta (a removal or insertion replay, a duplication) reaches the
    // membership path with its whole-document edit built here.
    if (request.delta && !request.hierarchy)
    {
        auto* active = m_demoSceneManager.TryGetActiveScene();

        if (!active || !m_editor.BuildHierarchyReplayEdit(*active, request, error))
        {
            return false;
        }
    }

    try
    {
        const auto identity = GetSceneObjectRestorationIdentity();
        auto* owner = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

        if(!identity || !owner || owner->IsArchiveActivation() || m_pendingEditorMembership ||
            m_pendingSceneObjectCreation || m_pendingSceneObjectDeletion || m_pendingSceneObjectRestoration ||
            m_pendingMaterialAssignment || m_pendingEditorSceneOperation || m_demoSceneManager.HasPendingSceneChange() ||
            identity->historyEpoch != request.identity.epoch ||
            !m_editor.CanPreserveSceneHistory(*owner, identity->projectIdentity, identity->historyEpoch) ||
            (replay && !m_editor.MatchesPendingHistoryReplay(request.identity)))
        {
            error = "Membership edit belongs to a stale scene/history session or conflicts with another operation.";
            return false;
        }

        if(replay && request.remove && !request.hierarchy)
        {
            SceneObjectDocument current;
            size_t index = 0;

            if(!owner->m_runtime->CaptureObjectDeletionSnapshot(request.object.id, current, index, &error))
            {
                return false;
            }

            SceneDocument actual;
            SceneDocument expected;
            actual.objects = {current};
            expected.objects = {request.object};

            if(index != request.insertionIndex || !SceneDocumentsEqual(actual, expected))
            {
                error = "Undo/redo membership target changed outside its history command.";
                return false;
            }
        }

        if(request.hierarchy)
        {
            SceneDocument current;

            if(!owner->m_runtime->CaptureLiveDocument(current, &error) ||
                request.hierarchy->before.id != current.id || request.hierarchy->after.id != current.id ||
                !SceneHierarchy::SameObjects(request.hierarchy->before, current) ||
                !ValidateSceneDocument(request.hierarchy->after, &error))
            {
                error = "Hierarchy transaction expected state changed or candidate is invalid: " + error;
                return false;
            }

            bool sameMembership = current.objects.size() == request.hierarchy->after.objects.size();

            for(const auto& object : request.hierarchy->after.objects)
            {
                sameMembership = sameMembership && owner->m_runtime->GetObjectMapping().idToRuntimeIndex.contains(object.id);
            }

            if(sameMembership)
            {
                // Reuse the renderer's existing authored-edit eligibility gate. It covers
                // recording/submission uncertainty and recovery.
                if(!m_renderer.CanEditPendingMaterialBindings(owner->GetScene()))
                {
                    error = "Renderer is not ready for a hierarchy-only commit; scene unchanged.";
                    return false;
                }

                // No GPU membership work: stage selection/name before the last fallible CPU commit.
                auto selection = request.identity.selectionID ? owner->GetObjectMetadata(*request.identity.selectionID) : std::nullopt;
                auto sceneName = std::string(m_demoSceneManager.GetActiveSceneName());

                if(!owner->m_runtime->CommitHierarchyEdit(request.hierarchy->before, request.hierarchy->after, &error))
                {
                    return false;
                }

                m_editor.PublishRestoredObjectSelection(*owner, std::move(selection), std::move(sceneName), false);

                if(replay)
                {
                    m_editor.CompleteSceneHistoryReplay(request.identity, true, {});
                }
                else
                {
                    m_editor.CompleteObjectDeletionHistory(request.identity.operationID, request.identity.epoch, true, {});
                }

                m_editor.SetSceneOperationPending(false);
                return true;
            }
        }

        EditorMembershipOperation operation{std::move(request), *identity, replay, false, std::move(deletion), {},
            std::string(m_demoSceneManager.GetActiveSceneName())};
        // Cancel acceptance only; retain catalog geometry/BLAS and reusable CPU cache.
        CancelMeshResidencyAcceptance();
        m_pendingEditorMembership = std::move(operation);
        return true;
    }
    catch(const std::exception& exception)
    {
        error = exception.what();
        return false;
    }
}
bool Engine::BeginEditorMembershipDeletion(const SceneObjectMetadata& target,std::string& error)
{
    try
    {
        auto* owner = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
        const auto current = owner ? owner->GetObjectMetadata(target.objectID, &error) : std::nullopt;

        if(!current || current->runtimeIdentity != target.runtimeIdentity || current->structureRevision != target.structureRevision)
        {
            error = "Deletion target belongs to a stale scene.";
            return false;
        }

        // ECS phase 6 (6b): in place on the stable slots when eligible; the membership path otherwise.
        if(DeleteObjectInPlace(*owner, target))
        {
            return true;
        }

        Editor::HistoryReplayRequest request;
        request.hierarchy.emplace();

        if(!owner->m_runtime->CaptureLiveDocument(request.hierarchy->before, &error) ||
            !SceneHierarchy::DeleteSubtree(request.hierarchy->before, target.objectID, request.hierarchy->after, error))
        {
            return false;
        }

        const auto before = owner->GetObjectMetadata(m_editor.GetSelectedObject());
        const auto selectionBefore = before ? std::optional<std::string>(before->objectID) : std::nullopt;
        auto selectionAfter = selectionBefore;

        if(selectionAfter && std::none_of(request.hierarchy->after.objects.begin(), request.hierarchy->after.objects.end(),
            [&](const auto& object) { return object.id == *selectionAfter; }))
        {
            selectionAfter.reset();
        }

        request.identity = {m_editor.AllocateSceneHistoryOperationID(), m_editor.GetSceneHistoryEpoch(), false, selectionAfter};
        request.membership = true;
        request.remove = true;
        // Allocate the completion payload before history is staged, so a failed
        // metadata copy cannot strand a pending history command.
        std::optional<SceneObjectMetadata> deletion = target;

        if(!m_editor.StageHierarchyHistory(*request.hierarchy, selectionBefore, selectionAfter, request.identity.operationID, error))
        {
            return false;
        }

        const auto operationID = request.identity.operationID;
        const auto epoch = request.identity.epoch;

        if(BeginEditorMembership(std::move(request), false, error, std::move(deletion)))
        {
            return true;
        }

        m_editor.CompleteObjectDeletionHistory(operationID, epoch, false, error);
        return false;
    }
    catch(const std::exception& exception)
    {
        error = exception.what();
        return false;
    }
}

bool Engine::DeleteObjectInPlace(FileBackedDemoScene& owner, const SceneObjectMetadata& target)
{
    // Not while anything else is staged or pending (the membership path's own conditions, plus history replay).
    if(m_pendingEditorMembership || m_pendingSceneObjectCreation || m_pendingSceneObjectDeletion || m_pendingSceneObjectRestoration ||
        m_pendingMaterialAssignment || m_pendingEditorSceneOperation || m_demoSceneManager.HasPendingSceneChange() ||
        m_editor.HasPendingSceneHistoryOperation() || owner.IsArchiveActivation() || owner.GetCompositeWorld())
    {
        return false;
    }

    const auto started = std::chrono::steady_clock::now();
    auto& runtime = *owner.m_runtime;
    // ECS phase 8: the registry's entities in document order and their Parent links (no whole live document); each removed
    // object is extracted alone.
    const SceneEcsShadow* shadow = runtime.GetEcsShadow();
    const std::vector<Ecs::Entity> ordered = runtime.AuthoredEntitiesInOrder();

    if(!shadow || ordered.empty())
    {
        return false;
    }

    const Ecs::Registry& registry = shadow->Registry();
    const Ecs::Entity targetEntity = shadow->FindEntity(target.objectID);

    if(targetEntity == Ecs::NullEntity)
    {
        return false;
    }

    // The subtree (a parent precedes its descendants in the history record, as DeleteSubtree keeps them: document order).
    std::unordered_set<std::uint32_t> subtree{targetEntity.index};

    for(bool grown = true; grown;)
    {
        grown = false;

        for(const Ecs::Entity entity : ordered)
        {
            const SceneEcs::Parent* parent = registry.TryGet<SceneEcs::Parent>(entity);

            if(parent && subtree.contains(parent->entity.index) && subtree.insert(entity.index).second)
            {
                grown = true;
            }
        }
    }

    SceneStructureDelta delta;
    delta.beforeCount = ordered.size();
    delta.afterCount = ordered.size() - subtree.size();
    std::vector<std::string> ids;

    // Each removed object as it is now: its live authored transform (Editor transform edits move the scene first and reach the
    // document when captured), as the whole edit's capture records it.
    const auto& mapping = runtime.GetObjectMapping().idToRuntimeIndex;
    const auto& renderObjects = owner.GetScene().GetSlots();

    for(std::size_t index = 0; index < ordered.size(); ++index)
    {
        if(subtree.contains(ordered[index].index))
        {
            std::optional<SceneObjectDocument> removed = runtime.ExtractAuthoredObject(ordered[index]);

            if(!removed)
            {
                return false;
            }

            const auto slot = mapping.find(removed->id);

            if(slot != mapping.end() && slot->second < renderObjects.size())
            {
                removed->transform = renderObjects.GetLocalTransform(slot->second);
            }

            ids.push_back(removed->id);
            delta.removed.push_back({index, std::move(*removed)});
        }
    }

    const auto before = owner.GetObjectMetadata(m_editor.GetSelectedObject());
    const auto selectionBefore = before ? std::optional<std::string>(before->objectID) : std::nullopt;
    const auto selectionAfter = selectionBefore && std::find(ids.begin(), ids.end(), *selectionBefore) == ids.end() ?
        selectionBefore : std::nullopt;
    const auto operationID = m_editor.AllocateSceneHistoryOperationID();
    const auto epoch = m_editor.GetSceneHistoryEpoch();
    std::string error;

    if(!m_editor.StageStructureHistory(std::move(delta), selectionBefore, selectionAfter, operationID, error))
    {
        return false;
    }

    if(!runtime.DeleteObjectsInPlace(m_renderer, ids, error))
    {
        // Not eligible: drop the staged entry; the membership path stages its own.
        m_editor.CompleteObjectDeletionHistory(operationID, epoch, false, error);
        return false;
    }

    m_renderedSceneStructureRevision = owner.GetScene().GetStructureRevision();
    auto selection = selectionAfter ? owner.GetObjectMetadata(*selectionAfter) : std::nullopt;
    m_editor.PublishRestoredObjectSelection(owner, std::move(selection), std::string(m_demoSceneManager.GetActiveSceneName()), false);
    m_editor.CompleteObjectDeletionHistory(operationID, epoch, true, {});
    m_editor.OnSceneObjectDeletionCompleted(owner, target, true, {});
    m_editor.SetSceneOperationPending(false);
    m_lastInPlaceStructureEditMilliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    return true;
}

bool Engine::CreateObjectInPlace(FileBackedDemoScene& owner, const std::filesystem::path& project, std::uint64_t historyEpoch,
    const PrepareCreatedObject& prepareObject)
{
    const auto started = std::chrono::steady_clock::now();
    auto& runtime = *owner.m_runtime;
    // ECS phase 8: the object is prepared against the scene's header alone (no object list), then its identity is resolved against
    // the registry as the preparation resolves it against a document: a taken name gets the next free " (n)" suffix, the new id
    // must be unused, a new Camera is Main only when no Camera is. Transforms are not read.
    const SceneEcsShadow* shadow = runtime.GetEcsShadow();
    const auto settings = runtime.GetSceneSettings();

    if(!shadow || !runtime.IsEcsRegistryCurrent() || !settings)
    {
        return false;
    }

    SceneDocument document = *settings;
    document.objects.clear();
    SceneObjectDocument object;
    std::string error;

    if(!prepareObject(project, document, object, error) || !object.parentID.empty() || shadow->FindEntity(object.id) != Ecs::NullEntity)
    {
        return false;
    }

    {
        Ecs::Registry& registry = const_cast<Ecs::Registry&>(shadow->Registry());
        // The names that could collide: the object's own, and any " (n)" form of its base (a superset is harmless).
        std::string base = object.name;

        if(const auto open = base.rfind('('); open != std::string::npos && !base.empty() && base.back() == ')')
        {
            base.resize(open);

            while(!base.empty() && base.back() == ' ')
            {
                base.pop_back();
            }
        }

        bool taken = false;
        std::unordered_set<std::string> similar;
        registry.Each<SceneEcs::EntityGuid>([&](Ecs::Entity entity, const SceneEcs::EntityGuid&)
        {
            if(const SceneEcs::Name* name = registry.TryGet<SceneEcs::Name>(entity); name && name->value.starts_with(base))
            {
                taken = taken || name->value == object.name;
                similar.insert(name->value);
            }
        });

        if(taken)
        {
            object.name = SceneHierarchy::DuplicateName(object.name, similar);
        }

        if(object.camera)
        {
            bool mainExists = false;
            registry.Each<CameraComponent>([&](Ecs::Entity, const CameraComponent& camera) { mainExists = mainExists || camera.main; });
            object.camera->main = !mainExists;
        }

        SceneEcsShadow::CountRegistryRead();
    }

    // Presented as the membership path resolves it (the catalog's default material, no mesh).
    ResolvedSceneObject resolved;

    if(!object.meshReference.empty() || !owner.m_assets.PrepareEditorObject(object, resolved, &error))
    {
        return false;
    }

    SceneStructureDelta delta;
    // The document's object count is the registry's authored count (the prepared document holds no objects).
    const std::size_t authoredCount = shadow->AuthoredCount();
    delta.beforeCount = authoredCount;
    delta.afterCount = authoredCount + 1;
    delta.added.push_back({authoredCount, object});
    const auto previous = owner.GetObjectMetadata(m_editor.GetSelectedObject());
    const auto selectionBefore = previous ? std::optional<std::string>{previous->objectID} : std::nullopt;
    const auto operationID = m_editor.AllocateSceneHistoryOperationID();

    if(!m_editor.StageStructureHistory(std::move(delta), selectionBefore, object.id, operationID, error))
    {
        return false;
    }

    if(!runtime.CreateObjectInPlace(m_renderer, object, resolved.renderObject, error))
    {
        m_editor.CompleteObjectDeletionHistory(operationID, historyEpoch, false, error);
        return false;
    }

    m_renderedSceneStructureRevision = owner.GetScene().GetStructureRevision();
    auto selection = owner.GetObjectMetadata(object.id);
    m_editor.PublishRestoredObjectSelection(owner, std::move(selection), std::string(m_demoSceneManager.GetActiveSceneName()), false);
    m_editor.CompleteObjectDeletionHistory(operationID, historyEpoch, true, {});
    m_editor.SetSceneOperationPending(false);
    m_lastInPlaceStructureEditMilliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    return true;
}

bool Engine::ReplayRemovalInPlace(IDemoScene& scene, const Editor::HistoryReplayRequest& request)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);

    if(!owner || !owner->m_runtime || !request.delta || request.deltaStamp != Editor::CaptureDeltaStamp(scene) || m_pendingEditorMembership || m_pendingSceneObjectCreation ||
        m_pendingSceneObjectDeletion || m_pendingSceneObjectRestoration || m_pendingMaterialAssignment ||
        m_pendingEditorSceneOperation || m_demoSceneManager.HasPendingSceneChange() || owner->IsArchiveActivation() ||
        owner->GetCompositeWorld() || !m_editor.MatchesPendingHistoryReplay(request.identity))
    {
        return false;
    }

    const auto started = std::chrono::steady_clock::now();
    auto& runtime = *owner->m_runtime;
    const SceneStructureDelta& delta = *request.delta;
    const auto& leaving = request.deltaRedo ? delta.removed : delta.added;
    const std::size_t fromCount = request.deltaRedo ? delta.beforeCount : delta.afterCount;
    // ECS phase 8: the registry's entities in document order; each leaving object is extracted alone (no whole live document).
    const std::vector<Ecs::Entity> ordered = runtime.AuthoredEntitiesInOrder();
    const auto& objects = owner->GetScene().GetSlots();
    const auto& mapping = runtime.GetObjectMapping().idToRuntimeIndex;

    if(ordered.size() != fromCount || leaving.empty())
    {
        return false;
    }

    // Exactly where and what the edit recorded (transforms as presented now, as the whole edit's capture reads them).
    std::vector<std::string> ids;

    for(const SceneStructureDelta::PlacedObject& placed : leaving)
    {
        const std::optional<SceneObjectDocument> found = placed.index < ordered.size() ?
            runtime.ExtractAuthoredObject(ordered[placed.index]) : std::nullopt;

        if(!found || found->id != placed.object.id)
        {
            return false;
        }

        SceneObjectDocument current = *found;
        const auto slot = mapping.find(current.id);

        if(slot == mapping.end() || slot->second >= objects.size())
        {
            return false;
        }

        current.transform = objects.GetLocalTransform(slot->second);

        if(!SceneObjectDocumentsEqual(current, placed.object))
        {
            return false;
        }

        ids.push_back(current.id);
    }

    std::string error;

    if(!runtime.DeleteObjectsInPlace(m_renderer, ids, error))
    {
        return false;
    }

    m_renderedSceneStructureRevision = owner->GetScene().GetStructureRevision();
    auto selection = request.identity.selectionID ? owner->GetObjectMetadata(*request.identity.selectionID) : std::nullopt;
    m_editor.PublishRestoredObjectSelection(*owner, std::move(selection), std::string(m_demoSceneManager.GetActiveSceneName()), false);
    m_editor.CompleteSceneHistoryReplay(request.identity, true, {});
    m_editor.SetSceneOperationPending(false);
    m_lastInPlaceStructureEditMilliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    return true;
}

bool Engine::CommitInsertionInPlace(FileBackedDemoScene& owner, std::span<const SceneStructureDelta::PlacedObject> arriving,
    const char* action)
{
    const auto started = std::chrono::steady_clock::now();
    std::vector<RenderObjectID> pending;
    std::string error;
    const bool meshes = std::any_of(arriving.begin(), arriving.end(),
        [](const SceneStructureDelta::PlacedObject& placed) { return !placed.object.meshReference.empty(); });

    // A pending mesh is made resident by the automatic residency path; without it (a synchronous activation) the membership path
    // runs.
    if(meshes && !(m_automaticMeshResidency.enabled && m_automaticMeshResidency.runtimeIdentity == owner.GetRuntimeIdentity()))
    {
        error = "no automatic mesh residency in this activation";
    }
    else if(owner.m_runtime->InsertObjectsInPlace(m_renderer, owner.m_assets, arriving, pending, error))
    {
        m_renderedSceneStructureRevision = owner.GetScene().GetStructureRevision();
        ScheduleInsertedMeshes(owner, pending);
        m_lastInPlaceStructureEditMilliseconds =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        return true;
    }

    ++m_inPlaceStructureFallbacks;
    Log::Info(std::string("In-place ") + action + " fell back to the membership path (" + std::to_string(m_inPlaceStructureFallbacks) +
        " so far): " + error);
    return false;
}

bool Engine::LoadCompositeLevel(std::size_t levelIndex, const CompositeWorldSource* source, std::string& error)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

    if(!owner || !owner->GetCompositeWorld() || IsEditorGameOwningSimulation() || m_pendingEditorMembership ||
        m_pendingSceneObjectCreation || m_pendingSceneObjectDeletion || m_pendingSceneObjectRestoration || m_pendingMaterialAssignment ||
        m_pendingEditorSceneOperation || m_demoSceneManager.HasPendingSceneChange())
    {
        error = "A Local Level loads only into an open World at an idle editing boundary.";
        return false;
    }

    CompositeWorldSource read;

    if(!source && levelIndex < owner->GetCompositeWorld()->localSources.size() &&
        owner->GetCompositeWorld()->localSources[levelIndex].released)
    {
        if(!ProjectCompositeWorld::ReadSource(GetActiveProject().GetPaths(),
            owner->GetCompositeWorld()->localSources[levelIndex].relativePath, read, error))
        {
            return false;
        }

        source = &read;
    }

    CancelMeshResidencyAcceptance();
    std::vector<RenderObjectID> pending;

    if(!owner->LoadCompositeLevel(m_renderer, levelIndex, source, pending, error))
    {
        return false;
    }

    m_renderedSceneStructureRevision = owner->GetScene().GetStructureRevision();
    EnsureLevelMeshResidency(*owner);
    ScheduleInsertedMeshes(*owner, pending, levelIndex);
    m_levelCommitLog.Record({m_levelCommitLog.Records().size() + 1, owner->GetCompositeWorld()->levels[levelIndex].id, true,
        source ? LevelDigest(source->bytes) : 0, LevelStateDigest(*owner, levelIndex)});
    return true;
}

bool Engine::UnloadCompositeLevel(std::size_t levelIndex, std::string& error)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

    if(!owner || !owner->GetCompositeWorld() || IsEditorGameOwningSimulation() || m_pendingEditorMembership ||
        m_pendingSceneObjectCreation || m_pendingSceneObjectDeletion || m_pendingSceneObjectRestoration || m_pendingMaterialAssignment ||
        m_pendingEditorSceneOperation || m_demoSceneManager.HasPendingSceneChange())
    {
        error = "A Local Level unloads only from an open World at an idle editing boundary.";
        return false;
    }

    CancelMeshResidencyAcceptance();

    if(!owner->UnloadCompositeLevel(m_renderer, levelIndex, error))
    {
        return false;
    }

    m_renderedSceneStructureRevision = owner->GetScene().GetStructureRevision();
    m_editor.PublishRestoredObjectSelection(*owner, std::nullopt, std::string(m_demoSceneManager.GetActiveSceneName()), false);
    m_levelCommitLog.Record({m_levelCommitLog.Records().size() + 1, owner->GetCompositeWorld()->levels[levelIndex].id, false, 0,
        LevelStateDigest(*owner, levelIndex)});

    // ECS phase 9 (9e-9): a batch-committed level unloaded whole leaves the World's counts too.
    if(const auto manifest = m_levelManifests.find(levelIndex); manifest != m_levelManifests.end())
    {
        manifest->second.SubtractFrom(m_levelAssetReferences);
        m_levelManifests.erase(manifest);
    }

    std::erase_if(m_levelRevealWaits, [&](const RevealWait& wait) { return wait.levelIndex == levelIndex; });
    AuditLevelReferences(*owner);
    m_renderer.EvaluateRayTracingRegistryCompaction(owner->GetScene());
    return true;
}

void Engine::EnsureLevelMeshResidency(FileBackedDemoScene& owner)
{
    if(m_automaticMeshResidency.enabled && m_automaticMeshResidency.runtimeIdentity == owner.GetRuntimeIdentity())
    {
        return;
    }

    m_levelResidencyRuntime = owner.GetRuntimeIdentity();
    StartAutomaticMeshResidency();
}

void Engine::SetLevelLoaderMode(LevelLoader::Mode mode, std::size_t workers)
{
    m_stagedLevels.clear();
    m_levelLoader = std::make_unique<LevelLoader>(mode, workers);
}

bool Engine::RequestCompositeLevelLoad(std::size_t levelIndex, std::string& error)
{
    error.clear();
    auto* owner = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

    if(!owner || !SubmitLevelLoad(*owner, levelIndex, error))
    {
        error = error.empty() ? "Only an unloaded Local Level of the open World can be requested." : error;
        return false;
    }

    KeepLevelLoaded(levelIndex, true);
    return true;
}

bool Engine::SubmitLevelLoad(FileBackedDemoScene& scene, std::size_t levelIndex, std::string& error)
{
    FileBackedDemoScene* owner = &scene;
    const CompositeWorld* composite = owner->GetCompositeWorld();

    if(!composite || levelIndex >= composite->levels.size() || composite->loaded[levelIndex])
    {
        error = "Only an unloaded Local Level of the open World can be requested.";
        return false;
    }

    if(!m_levelLoader)
    {
        SetLevelLoaderMode(LevelLoader::Mode::Threaded, 2);
    }

    // The request carries copies only (the worker reads the member's file itself).
    LevelStageRequest request;
    request.levelIndex = levelIndex;
    request.levelID = composite->levels[levelIndex].id;
    request.worldID = composite->worldID;
    request.placement = composite->levels[levelIndex].placement;
    request.projectRoot = owner->GetProjectRoot();
    request.relativePath = composite->localSources[levelIndex].relativePath;

    if(owner->IsArchiveActivation())
    {
        request.archive = owner->ArchiveSource()->provider;
    }

    request.policies = owner->m_runtime->GetLevelTable().GetWorldPolicies();
    QueueLevelEvent(LevelEventType::Loading, request.levelID);
    m_levelRequestFrames[levelIndex] = m_levelEventFrame;
    m_requestedLevels[levelIndex] = m_levelLoader->Submit(std::move(request));
    return true;
}

namespace
{
    // C7 (W-20): a level's batch waits for the next frame when this frame's level work before it already used a quarter of the batch
    // budget. Starting a commit (admitting the level's materials, setting up the commit) costs 0.6-1.4 ms, so a level's first batch
    // runs in the frame after it. ENGINE_LEVEL_BATCH_DEFER=0: the batch runs in the same frame (before C7).
    bool LevelBatchDeferEnabled()
    {
        static const bool enabled = []
        {
            const char* value = std::getenv("ENGINE_LEVEL_BATCH_DEFER");
            return !value || value[0] != '0';
        }();
        return enabled;
    }
}

void Engine::AdvanceLevelLoads()
{
    const auto levelWorkStart = std::chrono::steady_clock::now();
    // ECS phase 9 (9f): unloads and reveals run without a loader too (it is created by the first load request).

    // ECS phase 9 (9e-9): last frame's lifecycle events delivered at the start of this one.
    ++m_levelEventFrame;
    const std::size_t firstLevelEvent = m_deliveredLevelEvents.size();
    m_deliveredLevelEvents.insert(m_deliveredLevelEvents.end(), m_queuedLevelEvents.begin(), m_queuedLevelEvents.end());
    m_queuedLevelEvents.clear();

    if(auto* playing = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene()))
    {
        DeliverLevelEvents(*playing, firstLevelEvent);
    }

    if(m_deliveredLevelEvents.size() > 1024)
    {
        m_deliveredLevelEvents.erase(m_deliveredLevelEvents.begin(), m_deliveredLevelEvents.end() - 1024);
    }

    std::vector<StagedLevel> completed;

    if(m_levelLoader)
    {
        m_levelLoader->Poll(completed);
    }

    for(StagedLevel& staged : completed)
    {
        WarmLevelAssets(staged);
        m_stagedLevels.push_back(std::move(staged));
    }

    // In request order, one level at a time, at an idle editing boundary. ECS phase 9 (9e-7): a level commits in frame-budgeted
    // batches, one a frame, until its last lands; 9e-8: an unload too (requested unloads first).
    auto* owner = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
    const bool streaming = owner && owner->m_runtime && owner->m_runtime->IsLevelStreaming();
    // ECS phase 9 (9f): during Game Play (the Editor's or a runtime session's) only on the runtime streaming path
    // (SetPlayLevelStreaming).
    const bool playing = IsEditorGameOwningSimulation() || m_gameRuntime.IsActive() || m_gameSaves.IsRestarting();
    const bool playStreaming = playing && PlayStreamingActive();

    if(owner && owner->m_runtime && owner->GetCompositeWorld())
    {
        // D1: the level set the session's Stop returns to, taken on the session's first frame (before any Play-time change).
        if(playing && !m_prePlayLoadedLevels)
        {
            m_prePlayLoadedLevels = owner->GetCompositeWorld()->loaded;
        }

        // D1: back to the pre-Play level set once Play has stopped.
        if(!playing && m_prePlayLoadedLevels && m_startup.mode == EngineStartup::Mode::Editor)
        {
            m_levelScripts.Reset();
            RestorePrePlayLevels(*owner);

            if(m_worldPlay)
            {
                EndWorldPlay(*owner);
            }
        }

        if(!playing || playStreaming)
        {
            AdvanceLevelReveals(*owner);
        }
    }

    if(owner && owner->m_runtime)
    {
        owner->m_runtime->SetPlayLevelStreaming(playStreaming, playStreaming ? PlaySlotReserve(*owner->m_runtime) : 0);
    }

    if(!owner || !owner->GetCompositeWorld() || (playing && !playStreaming) || m_demoSceneManager.HasPendingSceneChange() ||
        (!streaming && !playing && m_editor.IsEditInProgress()) ||
        (!streaming && ((m_stagedLevels.empty() && m_pendingLevelUnloads.empty()) || m_pendingEditorMembership ||
        m_pendingSceneObjectCreation || m_pendingSceneObjectDeletion || m_pendingSceneObjectRestoration || m_pendingMaterialAssignment ||
        m_pendingEditorSceneOperation)))
    {
        return;
    }

    std::string error;

    if(!streaming && !m_pendingLevelUnloads.empty())
    {
        const std::size_t levelIndex = m_pendingLevelUnloads.front();
        m_pendingLevelUnloads.pop_front();

        if(!owner->BeginCompositeLevelUnload(levelIndex, error, m_discardedLevels.contains(levelIndex)))
        {
            Log::Warning("Local Level " + std::to_string(levelIndex) + " was not unloaded: " + error);
            return;
        }

        m_unloadingLevelRecord = LevelCommitRecord{m_levelCommitLog.Records().size() + 1, owner->GetCompositeWorld()->levels[levelIndex].id,
            false, 0, 0};

        // 9f: during Play the level first leaves the simulation (bodies disabled, scripts paused); EntityRefs to its objects resolve
        // empty once they are removed.
        if(playStreaming)
        {
            std::string disableError;

            if(GameRuntime::IsLevelEnabled(*owner->m_runtime, static_cast<std::uint32_t>(levelIndex + 1)))
            {
                QueueLevelEvent(LevelEventType::Deactivating, m_unloadingLevelRecord->levelID);
            }

            m_gameRuntime.RecordLevel(*owner->m_runtime, static_cast<std::uint32_t>(levelIndex + 1), true);

            if(!m_gameRuntime.SetLevelEnabled(*owner->m_runtime, static_cast<std::uint32_t>(levelIndex + 1), false, disableError))
            {
                Log::Warning("Local Level " + m_unloadingLevelRecord->levelID + " could not leave the simulation: " + disableError);
            }

            if(!m_gameRuntime.DestroyLevelSpawns(*owner->m_runtime, static_cast<std::uint32_t>(levelIndex + 1), m_renderer, disableError))
            {
                Log::Warning("Objects spawned into Local Level " + m_unloadingLevelRecord->levelID + " could not leave: " + disableError);
            }

            if(!m_worldPlay)
            {
                Log::Warning("Local Level '" + owner->GetCompositeWorld()->levels[levelIndex].name +
                    "' unloads during Play: references to its objects resolve empty.");
                ++m_playLevelUnloadWarnings;
            }
        }
        QueueLevelEvent(LevelEventType::Hidden, m_unloadingLevelRecord->levelID);
        QueueLevelEvent(LevelEventType::Unloading, m_unloadingLevelRecord->levelID);
        std::erase_if(m_levelRevealWaits, [&](const RevealWait& wait) { return wait.levelIndex == levelIndex; });
        m_levelCommitWaitFrames = 0;
    }
    else if(!streaming)
    {
        // 9f: during Play a staged level commits no earlier than PlayCommitDelayFrames after its request.
        if(playStreaming)
        {
            const auto requested = m_levelRequestFrames.find(m_stagedLevels.front().levelIndex);

            if(!m_worldPlay && requested != m_levelRequestFrames.end() && m_levelEventFrame < requested->second + PlayCommitDelayFrames)
            {
                return;
            }
        }

        // Its files are being looked up on a worker; the commit would otherwise do that here, object by object.
        if(const auto warming = m_levelAssetWarming.find(m_stagedLevels.front().sequence); warming != m_levelAssetWarming.end())
        {
            if(!warming->second.Finished())
            {
                return;
            }

            m_levelAssetWarming.erase(warming);
        }

        // Streaming phase 1 (p1-01): the level's materials join the material table before its first object binds one. Until they
        // have, the level stays staged, so its reveal waits too.
        if(m_stagedLevels.front().succeeded)
        {
            using Step = FileSceneAssetCatalog::MaterialAdmissionStep;
            const Step admitted = owner->m_assets.AdmitLevelMaterials(m_renderer, m_stagedLevels.front().manifest.materials,
                LevelCommitBudgetNs(), error);

            if(admitted == Step::Wait)
            {
                return;
            }

            if(admitted == Step::Failed)
            {
                Log::Warning("Staged Local Level " + m_stagedLevels.front().levelID + " was not committed: " + error);
                QueueLevelEvent(LevelEventType::Failed, m_stagedLevels.front().levelID, error);
                m_requestedLevels.erase(m_stagedLevels.front().levelIndex);
                m_stagedLevels.pop_front();
                return;
            }
        }

        StagedLevel staged = std::move(m_stagedLevels.front());
        m_stagedLevels.pop_front();
        m_requestedLevels.erase(staged.levelIndex);

        if(!owner->BeginStagedLevelCommit(staged, error))
        {
            Log::Warning("Staged Local Level " + staged.levelID + " was not committed: " + error);
            QueueLevelEvent(LevelEventType::Failed, staged.levelID, error);
            return;
        }

        m_committingLevelRecord = LevelCommitRecord{staged.sequence, staged.levelID, true, staged.contentHash, 0};
        m_levelCommitWaitFrames = 0;
        m_committingManifest = std::make_pair(staged.levelIndex, staged.manifest);
    }

    // A batch waits (up to four frames) for an outstanding mesh residency candidate rather than discarding it; C9: also for a
    // staged batch whose candidate is prepared next frame.
    if((m_meshResidencyPublication.HasCandidate() || (m_residencyPreparationWaiting && m_diagnosticMeshToken)) &&
        ++m_levelCommitWaitFrames < 4)
    {
        return;
    }

    // C7: the batch goes in the next frame when what ran before it took a quarter of its budget (not under the loading screen, whose
    // budget is a whole frame's). Never two frames in a row, so slow work before it every frame cannot hold a level back.
    static bool deferredLastFrame = false;

    if(const std::uint64_t budget = LevelCommitBudgetNs(); LevelBatchDeferEnabled() && !deferredLastFrame && budget != 0 &&
        !IsLoadingScreenShown() && static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - levelWorkStart).count()) * 4 >= budget)
    {
        deferredLastFrame = true;
        return;
    }

    deferredLastFrame = false;

    m_levelCommitWaitFrames = 0;
    // A spawned object's publication that gives way to the level is not one that failed.
    m_spawnResidencyDisplaced = m_spawnResidencyOutstanding && !m_spawnResidencyPublished;
    CancelMeshResidencyAcceptance();

    if(owner->m_runtime->IsLevelUnloading())
    {
        // 9f: during Play each batch's scripts and bodies leave the session before the deletion, the association after it.
        std::string sessionError;
        const auto beforeDelete = [&](std::span<const std::string> ids)
        {
            return !playStreaming || m_gameRuntime.OnLevelObjectsRemoving(*owner->m_runtime, ids, sessionError);
        };
        const std::uint64_t previousRevision = owner->GetScene().GetStructureRevision();
        const auto unloaded = owner->AdvanceCompositeLevelUnload(m_renderer, LevelCommitBudgetNs(), error, beforeDelete);
        m_editor.AcceptLevelStreaming(*owner, previousRevision, m_unloadingLevelRecord ? m_unloadingLevelRecord->levelID : std::string());
        m_renderedSceneStructureRevision = owner->GetScene().GetStructureRevision();
        AcceptStreamedMeshChange(*owner, previousRevision, {}, owner->m_runtime->GetLastLevelUnloadBatch());

        if(playStreaming && unloaded != FileSceneRuntime::LevelCommitStep::Failed &&
            !m_gameRuntime.OnLevelObjectsRemoved(*owner->m_runtime, m_renderer, owner->m_runtime->GetLastLevelUnloadBatch(), sessionError))
        {
            m_lastLevelStreamError = "unload session: " + sessionError;
            Log::Error("A Play-time level unload left the session inconsistent; stopping Game Play: " + sessionError);
            m_gameStopping = !m_gameRuntime.Stop(*owner->m_runtime, m_renderer);
        }

        if(!sessionError.empty() && error.empty())
        {
            error = sessionError;
        }

        if(unloaded == FileSceneRuntime::LevelCommitStep::Failed)
        {
            m_lastLevelStreamError = "unload: " + error;
            Log::Warning("Local Level " + (m_unloadingLevelRecord ? m_unloadingLevelRecord->levelID : std::string()) +
                " was not unloaded: " + error);

            if(m_unloadingLevelRecord)
            {
                QueueLevelEvent(LevelEventType::Failed, m_unloadingLevelRecord->levelID);
            }

            m_unloadingLevelRecord.reset();
        }
        else if(unloaded == FileSceneRuntime::LevelCommitStep::Done && m_unloadingLevelRecord)
        {
            QueueLevelEvent(LevelEventType::Unloaded, m_unloadingLevelRecord->levelID);

            // Its file is its content again.
            for(std::size_t level = 0; level < owner->GetCompositeWorld()->levels.size(); ++level)
            {
                if(owner->GetCompositeWorld()->levels[level].id == m_unloadingLevelRecord->levelID)
                {
                    m_unloadingLevelRecord->stateDigest = LevelStateDigest(*owner, level);
                    m_discardedLevels.erase(level);
                    owner->m_runtime->ClearChangedLevel(level + 1);
                }
            }

            // The level's manifest leaves the World's counts.
            for(auto manifest = m_levelManifests.begin(); manifest != m_levelManifests.end(); ++manifest)
            {
                if(manifest->first < owner->GetCompositeWorld()->levels.size() &&
                    owner->GetCompositeWorld()->levels[manifest->first].id == m_unloadingLevelRecord->levelID)
                {
                    manifest->second.SubtractFrom(m_levelAssetReferences);
                    m_levelManifests.erase(manifest);
                    break;
                }
            }

            AuditLevelReferences(*owner);
            m_levelCommitLog.Record(std::move(*m_unloadingLevelRecord));
            m_unloadingLevelRecord.reset();
        }

        // ECS phase 9 (9e-8): an unloaded level's BLASes are dead entries; past the threshold the next residency candidate (the
        // next load's first, for one) is a whole build over the compacted registry.
        if(unloaded == FileSceneRuntime::LevelCommitStep::Done)
        {
            m_renderer.EvaluateRayTracingRegistryCompaction(owner->GetScene());
        }

        return;
    }

    std::vector<RenderObjectID> pending;
    const std::uint64_t previousRevision = owner->GetScene().GetStructureRevision();
    // A batch that fails takes the earlier ones out again; during Play those have joined the session.
    std::string leaveError;
    const auto beforeDelete = [&](std::span<const std::string> ids)
    {
        return !playStreaming || m_gameRuntime.OnLevelObjectsRemoving(*owner->m_runtime, ids, leaveError);
    };
    const auto step = owner->AdvanceStagedLevelCommit(m_renderer, LevelCommitBudgetNs(), pending, error, beforeDelete);

    if(playStreaming && step == FileSceneRuntime::LevelCommitStep::Failed)
    {
        FinishCanceledLevelSession(*owner, leaveError);
    }

    StreamingTelemetry::PhaseClock batchParts;
    m_editor.AcceptLevelStreaming(*owner, previousRevision, {});
    batchParts.Mark(StreamingTelemetry::Sample::CommitEditor);

    // 9f: during Play the batch's objects join the session: bodies disabled, scripts constructed with OnStart deferred.
    if(playStreaming && step != FileSceneRuntime::LevelCommitStep::Failed && m_committingLevelRecord)
    {
        std::string sessionError;
        const auto levelIndex = static_cast<std::uint32_t>(m_committingManifest ? m_committingManifest->first + 1 : 0);
        const auto sessionStart = std::chrono::steady_clock::now();

        if(!m_gameRuntime.OnLevelObjectsInserted(*owner->m_runtime, m_renderer, levelIndex, owner->m_runtime->GetLastLevelCommitBatch(),
            sessionError))
        {
            m_lastLevelStreamError = "commit: " + sessionError;
            Log::Error("A Play-time level commit could not join the session; stopping Game Play: " + sessionError);
            m_gameStopping = !m_gameRuntime.Stop(*owner->m_runtime, m_renderer);
        }

        owner->m_runtime->CountLevelCommitSession(LevelCommitBudgetNs(), static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - sessionStart).count()));
    }

    batchParts.Mark(StreamingTelemetry::Sample::CommitSession);

    if(step == FileSceneRuntime::LevelCommitStep::Failed)
    {
        Log::Warning("Staged Local Level " + (m_committingLevelRecord ? m_committingLevelRecord->levelID : std::string()) +
            " was not committed: " + error);

        if(m_committingLevelRecord)
        {
            QueueLevelEvent(LevelEventType::Failed, m_committingLevelRecord->levelID, error);
        }

        m_committingLevelRecord.reset();
        m_renderedSceneStructureRevision = owner->GetScene().GetStructureRevision();
        return;
    }

    m_renderedSceneStructureRevision = owner->GetScene().GetStructureRevision();
    AcceptStreamedMeshChange(*owner, previousRevision, owner->m_runtime->GetLastLevelCommitBatch(), {});
    EnsureLevelMeshResidency(*owner);
    ScheduleInsertedMeshes(*owner, pending, m_committingManifest ? m_committingManifest->first : ResidencyOrder::NoLevel);
    batchParts.Mark(StreamingTelemetry::Sample::CommitMeshQueue);

    if(step == FileSceneRuntime::LevelCommitStep::Done && m_committingLevelRecord)
    {
        m_committingLevelRecord->stateDigest = m_committingManifest ? LevelStateDigest(*owner, m_committingManifest->first) : 0;
        QueueLevelEvent(LevelEventType::Committed, m_committingLevelRecord->levelID);

        // The level's manifest joins the World's counts; its reveal waits for its gate.
        if(m_committingManifest)
        {
            m_committingManifest->second.AddTo(m_levelAssetReferences);
            m_levelRevealWaits.push_back({m_committingManifest->first, 0});
            // p1-08: the level's objects and their materials are in the scene and not drawn yet; request what they need now
            // (a material kept from before changes no table revision, which is what the hint otherwise goes by).
            m_sceneTierHintScene = nullptr;
            UpdateSceneMaterialTierHint();
            m_levelManifests[m_committingManifest->first] = std::move(m_committingManifest->second);
            m_committingManifest.reset();
        }

        AuditLevelReferences(*owner);
        m_levelCommitLog.Record(std::move(*m_committingLevelRecord));
        m_committingLevelRecord.reset();
    }
}

void Engine::WarmLevelAssets(const StagedLevel& staged)
{
    const auto* owner = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

    if(!staged.succeeded || !owner || m_startup.mode != EngineStartup::Mode::Editor)
    {
        return;
    }

    std::vector<std::filesystem::path> files;
    // C9 (W-20b): the material files are also read and parsed on the worker (MaterialAssetSerializer::Preload).
    std::vector<std::filesystem::path> materials;

    for(const auto* references : {&staged.manifest.meshes, &staged.manifest.materials})
    {
        for(const auto& [reference, count] : *references)
        {
            const auto id = AssetID::ParseReference(reference);

            if(const AssetRecord* record = id ? m_projectAssetRegistry.Find(*id) : nullptr)
            {
                files.push_back(record->relativePath);

                if(references == &staged.manifest.materials && record->type == AssetType::Material &&
                    MaterialAssetSerializer::PreloadEnabled())
                {
                    materials.push_back(record->relativePath);
                }
            }
        }
    }

    // Levels unloaded or canceled before their commit.
    std::erase_if(m_levelAssetWarming, [](const auto& entry) { return entry.second.Finished(); });

    if(!files.empty())
    {
        m_levelAssetWarming[staged.sequence] = JobPool::Pool::Shared().Submit(JobPool::Priority::Load, 0,
            [root = owner->GetProjectRoot(), files = std::move(files), materials = std::move(materials)](const JobPool::Context&)
        {
            ProjectAssetResolver::Warm(root, files);

            for(const std::filesystem::path& material : materials)
            {
                if(const std::filesystem::path resolved = ProjectAssetResolver::ResolveForWarm(root, material); !resolved.empty())
                {
                    MaterialAssetSerializer::Preload(resolved);
                }
            }
        });
    }
}

void Engine::QueueLevelEvent(LevelEventType type, const std::string& levelID, const std::string& error)
{
    if(type == LevelEventType::Failed)
    {
        if(const std::optional<std::size_t> level = m_levelStreaming.FindLevel(levelID))
        {
            m_levelStreaming.ReportFailure(*level, m_levelStreamingSeconds, error);
        }
    }

    m_queuedLevelEvents.push_back({type, levelID, m_levelEventFrame});
}

bool Engine::AreLevelTexturesReady(const FileBackedDemoScene& owner, std::size_t levelIndex) const
{
    const auto manifest = m_levelManifests.find(levelIndex);
    return manifest == m_levelManifests.end() || std::ranges::all_of(manifest->second.materials, [&](const auto& material)
    {
        return owner.m_assets.AreMaterialTexturesReady(material.first);
    });
}

void Engine::AdvanceLevelReveals(FileBackedDemoScene& owner)
{
    // ECS phase 9 (9e-9): the reveal gate. Every mesh of the level resident (the residency path landed them) and every texture
    // bound (decal phase P3: its decals listed and their decal materials' textures resident), or the wait budget
    // spent (a mesh that cannot load does not hold its level hidden); its lights reach the extract with the reveal. Also the
    // pipelines its materials need first (p1-08), so the reveal compiles none on this thread. Matter MP6: its Matter substances
    // and sprite atlases loaded (its volumes and emitters start with the reveal). Play's activation frame stays fixed: it does not
    // follow compile timing.
    for(auto wait = m_levelRevealWaits.begin(); wait != m_levelRevealWaits.end();)
    {
        const std::size_t row = wait->levelIndex + 1;
        ++wait->frames;

        if(wait->published != m_automaticMeshResidency.published)
        {
            wait->published = m_automaticMeshResidency.published;
            wait->since = std::chrono::steady_clock::now();
        }

        // 9f: during Play the level activates a fixed number of frames after its last batch (the activation frame does not follow
        // residency timing); its bodies are enabled and its scripts start before the reveal.
        const bool playing = IsEditorGameOwningSimulation() || m_gameRuntime.IsActive();
        // Play in a World has no fixed frame: the sources decide what is active.
        const bool ready = playing && !m_worldPlay ? wait->frames >= PlayActivationDelayFrames &&
                !m_physicsSimulation.IsLevelAwaitingCollisions(*owner.m_runtime, static_cast<std::uint32_t>(row)) :
            (owner.m_runtime->AreLevelMeshesResident(row) && m_renderer.AreFirstUsePipelinesReady() &&
                !m_renderer.AreOpaqueRebuildsWaiting() && AreLevelTexturesReady(owner, wait->levelIndex) &&
                owner.m_runtime->AreLevelDecalsReady(row) && owner.m_runtime->IsLevelMatterReady(row)) ||
                std::chrono::steady_clock::now() - wait->since >= LevelRevealWait;

        // What was spawned into it earlier comes back first, a few objects per frame.
        if(ready && playing && m_gameRuntime.RestoreLevelSpawns(*owner.m_runtime, m_renderer, &owner.m_assets, static_cast<std::uint32_t>(row)))
        {
            ++wait;
        }
        else if(ready)
        {
            std::string enableError;

            if(m_worldPlay)
            {
                // Its activation is the controller's decision.
            }
            else if(playing && !m_gameRuntime.SetLevelEnabled(*owner.m_runtime, static_cast<std::uint32_t>(row), true, enableError))
            {
                Log::Warning("Local Level " + owner.GetCompositeWorld()->levels[wait->levelIndex].id + " could not join the simulation: " +
                    enableError);
            }
            else if(playing)
            {
                QueueLevelEvent(LevelEventType::Activated, owner.GetCompositeWorld()->levels[wait->levelIndex].id);
            }

            if(owner.m_runtime->RevealLevel(row, !m_worldPlay))
            {
                QueueLevelEvent(LevelEventType::Revealed, owner.GetCompositeWorld()->levels[wait->levelIndex].id);
            }

            wait = m_levelRevealWaits.erase(wait);
        }
        else
        {
            ++wait;
        }
    }
}

void Engine::AuditLevelReferences(const FileBackedDemoScene& owner) const
{
#ifndef NDEBUG
    if(!SceneEcsShadow::CheckEnabled() || !owner.m_runtime || !owner.GetCompositeWorld())
    {
        return;
    }

    // The aggregate's mesh and material counts equal the batch-committed levels' registry recount (scripts are not in the registry
    // recount; levels loaded whole are not in the aggregate).
    std::map<std::string, std::uint32_t> recount;

    for(const auto& [levelIndex, manifest] : m_levelManifests)
    {
        LevelManifest counted = owner.m_runtime->CountLevelReferences(levelIndex + 1);
        counted.scripts = manifest.scripts;
        counted.AddTo(recount);
    }

    if(recount != m_levelAssetReferences)
    {
        SceneEcsShadow::ReportFailure("AuditLevelReferences", "the World's level reference counts differ from the registry recount");
    }
#else
    (void)owner;
#endif
}

void Engine::AdvanceAssetWarmCache()
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

    if(!owner || !owner->m_runtime || !owner->GetCompositeWorld() || m_demoSceneManager.HasPendingSceneChange())
    {
        return;
    }

    FileSceneAssetCatalog& catalog = owner->m_assets;
    const CompositeWorld& world = *owner->GetCompositeWorld();

    // Nothing is about to bind an asset the sweep sees unbound: no level staging, commit or unload, no residency publication in
    // flight and no Editor operation pending.
    const bool quiescent = !owner->m_runtime->IsLevelStreaming() && m_stagedLevels.empty() && m_pendingLevelUnloads.empty() &&
        !m_committingLevelRecord && !m_unloadingLevelRecord && !m_meshResidencyPublication.HasCandidate() &&
        !m_meshResidencyAcceptance && !m_diagnosticMeshToken && !m_pendingEditorMembership && !m_pendingSceneObjectCreation &&
        !m_pendingSceneObjectDeletion && !m_pendingSceneObjectRestoration && !m_pendingMaterialAssignment &&
        !m_pendingEditorSceneOperation;

    if(quiescent)
    {
        // Row 0 is the World's own content; row i + 1 is levels[i]. References follow the loaded set (whole and batched loads,
        // unloads, the pre-Play restore), recounted from the registry when a level arrives.
        if(!catalog.HasLevelReferences(0))
        {
            const LevelManifest counted = owner->m_runtime->CountLevelReferences(0);
            catalog.SetLevelReferences(0, counted.meshes, counted.materials);
        }

        for(std::size_t index = 0; index < world.levels.size(); ++index)
        {
            const bool loaded = index < world.loaded.size() && world.loaded[index];
            const std::size_t row = index + 1;

            if(loaded && !catalog.HasLevelReferences(row))
            {
                const LevelManifest counted = owner->m_runtime->CountLevelReferences(row);
                catalog.SetLevelReferences(row, counted.meshes, counted.materials);
            }
            else if(!loaded && catalog.HasLevelReferences(row))
            {
                catalog.ReleaseLevelReferences(row);
            }
        }

        for(const std::size_t row : catalog.GetReferencedLevelRows())
        {
            if(row > world.levels.size())
            {
                catalog.ReleaseLevelReferences(row);
            }
        }
    }

    catalog.AdvanceWarmCache(m_renderer, owner->GetScene(), quiescent);
}

bool Engine::PlayStreamingActive() const noexcept
{
    return m_playLevelStreaming && m_gameRuntime.IsActive();
}

void Engine::RestorePrePlayLevels(FileBackedDemoScene& owner)
{
    // D1: after Stop the World returns to the levels loaded before Play (loads from their files, the saved state).
    const auto before = std::move(*m_prePlayLoadedLevels);
    m_prePlayLoadedLevels.reset();
    const auto& loaded = owner.GetCompositeWorld()->loaded;
    std::string error;

    for(std::size_t level = 0; level < loaded.size() && level < before.size(); ++level)
    {
        if(loaded[level] && !before[level] && !RequestCompositeLevelUnload(level, error))
        {
            Log::Warning("A Local Level loaded during Play could not be unloaded after Stop: " + error);
        }
        else if(!loaded[level] && before[level] && !RequestCompositeLevelLoad(level, error))
        {
            Log::Warning("A Local Level unloaded during Play could not be loaded again after Stop: " + error);
        }
    }
}

bool Engine::RequestCompositeLevelUnload(std::size_t levelIndex, std::string& error)
{
    error.clear();
    auto* owner = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

    if(!owner || !QueueLevelUnload(*owner, levelIndex, error))
    {
        return false;
    }

    KeepLevelLoaded(levelIndex, false);
    return true;
}

bool Engine::QueueLevelUnload(FileBackedDemoScene& scene, std::size_t levelIndex, std::string& error)
{
    const FileBackedDemoScene* owner = &scene;

    if(!owner->GetCompositeWorld() || (IsEditorGameOwningSimulation() && !PlayStreamingActive()) ||
        !owner->CanUnloadCompositeLevel(levelIndex, error, m_discardedLevels.contains(levelIndex)) ||
        std::find(m_pendingLevelUnloads.begin(), m_pendingLevelUnloads.end(), levelIndex) != m_pendingLevelUnloads.end())
    {
        if(error.empty())
        {
            error = "A Local Level unloads only from an open World, outside Game Play, once.";
        }

        return false;
    }

    m_pendingLevelUnloads.push_back(levelIndex);
    return true;
}

bool Engine::CancelLevelCommit(std::string& error)
{
    error.clear();
    auto* owner = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

    if(!owner || !owner->m_runtime || !owner->m_runtime->IsLevelCommitting())
    {
        return true;
    }

    m_committingLevelRecord.reset();
    m_levelCommitWaitFrames = 0;
    CancelMeshResidencyAcceptance();
    // During Play the batches that landed have joined the session: their scripts and bodies leave it as at an unload.
    const bool playStreaming = PlayStreamingActive();
    std::string sessionError;
    const auto beforeDelete = [&](std::span<const std::string> ids)
    {
        return !playStreaming || m_gameRuntime.OnLevelObjectsRemoving(*owner->m_runtime, ids, sessionError);
    };
    const bool cancelled = owner->CancelStagedLevelCommit(m_renderer, error, beforeDelete);
    m_renderedSceneStructureRevision = owner->GetScene().GetStructureRevision();

    if(playStreaming)
    {
        FinishCanceledLevelSession(*owner, sessionError);
    }

    return cancelled;
}

void Engine::FinishCanceledLevelSession(FileBackedDemoScene& owner, std::string sessionError)
{
    const std::vector<std::string>& removed = owner.m_runtime->GetLastLevelUnloadBatch();

    if(sessionError.empty() && (removed.empty() ||
        m_gameRuntime.OnLevelObjectsRemoved(*owner.m_runtime, m_renderer, removed, sessionError)))
    {
        if(!removed.empty())
        {
            Log::Info("A level load stopped part-way during Play: " + std::to_string(removed.size()) + " objects left the session.");
        }

        return;
    }

    m_lastLevelStreamError = "canceled load session: " + sessionError;
    Log::Error("A canceled Play-time level load left the session inconsistent; stopping Game Play: " + sessionError);
    m_gameStopping = !m_gameRuntime.Stop(*owner.m_runtime, m_renderer);
}

std::uint64_t Engine::LevelCommitBudgetNs() const
{
    static const std::optional<std::uint64_t> budget = []
    {
        const char* value = std::getenv("ENGINE_LEVEL_COMMIT_BUDGET_MS");
        return value && *value ? std::optional(static_cast<std::uint64_t>((std::max)(std::atof(value), 0.0) * 1.0e6)) : std::nullopt;
    }();
    constexpr std::uint64_t editingBudget = 1'000'000;
    // A batch and what its session does with it.
    constexpr std::uint64_t playBudget = 1'500'000;
    constexpr std::uint64_t loadingScreenBudget = 30'000'000;

    if(IsLoadingScreenShown())
    {
        return budget.value_or(loadingScreenBudget);
    }

    const bool editing = m_startup.mode == EngineStartup::Mode::Editor && !IsEditorGameOwningSimulation();
    return budget.value_or(editing ? editingBudget : playBudget);
}

void Engine::AcceptStreamedMeshChange(FileBackedDemoScene& owner, std::uint64_t previousRevision,
    std::span<const SceneStructureDelta::PlacedObject> inserted, std::span<const std::string> removed)
{
    const std::uint64_t revision = owner.GetScene().GetStructureRevision();
    AutomaticMeshResidency& scheduler = m_automaticMeshResidency;

    // Both lists already cover the scene before the batch: only the batch's own objects are looked at. The arriving meshes join
    // the import queue's end.
    if(m_meshImportPrefetchOrderRevision == previousRevision && m_meshImportPrefetchRuntime == owner.GetRuntimeIdentity())
    {
        if(m_meshImportPrefetchNext == m_meshImportPrefetchOrder.size())
        {
            m_meshImportPrefetchOrder.clear();
            m_meshImportPrefetchNext = 0;
        }

        for(const SceneStructureDelta::PlacedObject& placed : inserted)
        {
            const std::string& reference = placed.object.meshReference;

            if(!reference.empty() && std::find(m_meshImportPrefetchOrder.begin() + static_cast<std::ptrdiff_t>(m_meshImportPrefetchNext),
                m_meshImportPrefetchOrder.end(), reference) == m_meshImportPrefetchOrder.end() &&
                !owner.m_assets.FindRetainedMesh(reference))
            {
                m_meshImportPrefetchOrder.push_back(reference);
            }
        }

        m_meshImportPrefetchOrderRevision = revision;
    }

    // Objects that left need no scan for meshes to load. A recorded failure keeps the whole rescan, which forgets it.
    if(inserted.empty() && scheduler.enabled && scheduler.structureRevision == previousRevision && scheduler.failures.empty())
    {
        scheduler.structureRevision = revision;
        scheduler.eligible -= (std::min)(scheduler.eligible, removed.size());
    }
}

std::uint64_t Engine::LevelStateDigest(const FileBackedDemoScene& owner, std::size_t levelIndex) const
{
    // The level's row (id, state) and entity count: the same commits in the same order give the same digests.
    const SceneEcsShadow* shadow = owner.m_runtime->GetEcsShadow();
    const SceneLevels::LevelRow* row = owner.m_runtime->GetLevelTable().Find(levelIndex + 1);
    const std::string text = row ? row->id + ':' + SceneLevels::LevelStateName(row->state) + ':' +
        std::to_string(shadow ? shadow->LevelEntityCount(levelIndex + 1) : 0) : std::string();

    return LevelDigest(text);
}

void Engine::ScheduleInsertedMeshes(FileBackedDemoScene& owner, const std::vector<RenderObjectID>& slots, std::size_t level)
{
    if(slots.empty())
    {
        return;
    }

    // The inserted slots are looked at next; a scan in progress goes on after them.
    auto& scheduler = m_automaticMeshResidency;
    scheduler.structureRevision = owner.GetScene().GetStructureRevision();
    scheduler.pending.Add(ResidencyOrder::NearestFirst() ? level : ResidencyOrder::NoLevel, slots);

    if(scheduler.settled && scheduler.cursor != 0)
    {
        // A periodic look over a settled scene: nothing in it waits for a mesh.
        scheduler.cursor = 0;
        scheduler.slotsScanned = true;
    }

    scheduler.settled = false;
    scheduler.retryAfter = std::chrono::steady_clock::now();
    m_residencyPublicationHoldUntil = m_renderer.GetFrameSerial() + 2;
}

bool Engine::ReplayInsertionInPlace(IDemoScene& scene, const Editor::HistoryReplayRequest& request)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);

    if(!owner || !owner->m_runtime || !request.delta || request.deltaStamp != Editor::CaptureDeltaStamp(scene) || m_pendingEditorMembership || m_pendingSceneObjectCreation ||
        m_pendingSceneObjectDeletion || m_pendingSceneObjectRestoration || m_pendingMaterialAssignment ||
        m_pendingEditorSceneOperation || m_demoSceneManager.HasPendingSceneChange() || owner->IsArchiveActivation() ||
        owner->GetCompositeWorld() || !m_editor.MatchesPendingHistoryReplay(request.identity))
    {
        return false;
    }

    const SceneStructureDelta& delta = *request.delta;
    const auto& arriving = request.deltaRedo ? delta.added : delta.removed;
    const std::size_t fromCount = request.deltaRedo ? delta.beforeCount : delta.afterCount;

    // ECS phase 8 (8k-3c): the authored entity count is the document's object count.
    if(!owner->m_runtime->GetEcsShadow() || owner->m_runtime->GetEcsShadow()->AuthoredCount() != fromCount || arriving.empty() ||
        !CommitInsertionInPlace(*owner, arriving, request.deltaRedo ? "redo" : "undo"))
    {
        return false;
    }

    auto selection = request.identity.selectionID ? owner->GetObjectMetadata(*request.identity.selectionID) : std::nullopt;
    m_editor.PublishRestoredObjectSelection(*owner, std::move(selection), std::string(m_demoSceneManager.GetActiveSceneName()), false);
    m_editor.CompleteSceneHistoryReplay(request.identity, true, {});
    m_editor.SetSceneOperationPending(false);
    return true;
}

void Engine::CancelEditorMembership(const std::string& error)
{
    m_editorMembership.Cancel();
    if(!m_pendingEditorMembership) return;
    auto operation=std::move(*m_pendingEditorMembership); m_pendingEditorMembership.reset();
    if(operation.replay) m_editor.CompleteSceneHistoryReplay(operation.request.identity,false,error);
    else m_editor.CompleteObjectDeletionHistory(operation.request.identity.operationID,operation.request.identity.epoch,false,error);
    if(operation.deletion)
        if(auto* owner=m_demoSceneManager.TryGetActiveScene()) m_editor.OnSceneObjectDeletionCompleted(*owner,*operation.deletion,false,error);
    m_editor.SetSceneOperationPending(false);
}
bool Engine::AdvanceEditorMembership()
{
    if(!m_pendingEditorMembership) return true;
    try
    {
        auto& operation=*m_pendingEditorMembership;
        auto* owner=dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
        const auto identity=GetSceneObjectRestorationIdentity();
        if(!owner || !identity || *identity!=operation.identity || m_demoSceneManager.HasPendingSceneChange() ||
            !m_editor.CanPreserveSceneHistory(*owner,identity->projectIdentity,identity->historyEpoch) ||
            (operation.replay && !m_editor.MatchesPendingHistoryReplay(operation.request.identity)))
        { CancelEditorMembership("Scene/history changed before membership publication."); return true; }
        using Status=SceneMembershipPublication::Status;
        if(!operation.prepared)
        {
            const auto prepare=[&]
            {
                if(operation.request.hierarchy)
                {
                    SceneDocument current;
                    std::string error;

                    if(!owner->m_runtime->CaptureLiveDocument(current, &error) ||
                        !SceneHierarchy::SameObjects(operation.request.hierarchy->before, current))
                    {
                        return SceneMembershipPublication::Result{Status::Stale, "Hierarchy expected state changed."};
                    }

                    return m_editorMembership.PrepareDocument(m_renderer, *owner->m_runtime, owner->m_assets,
                        operation.request.hierarchy->after, 0, operation.request.hierarchy->bindingSources);
                }

                return operation.request.remove ?
                    m_editorMembership.PrepareRemoval(m_renderer,*owner->m_runtime,owner->m_assets,operation.request.object.id,0) :
                    m_editorMembership.PrepareInsertion(m_renderer,*owner->m_runtime,owner->m_assets,operation.request.object,
                        operation.request.insertionIndex,0,
                        operation.request.bindingSourceID ? std::string_view(*operation.request.bindingSourceID) : std::string_view{});
            };
            auto result=prepare();

            // Descriptor exhaustion is not a deferral: retrying unchanged every frame cannot
            // succeed. Reclaim idle Editor thumbnail descriptors once at this main-thread
            // boundary and retry immediately; if capacity is still short, cancel. Preparation
            // never touched the active scene, so cancellation leaves scene and history coherent.
            if(result.status==Status::ResourceExhausted && !operation.descriptorReclaimAttempted)
            {
                operation.descriptorReclaimAttempted=true;
                const auto reclaimed=m_renderer.ReclaimIdleEditorDescriptors();
                Log::Warning("Scene membership needs descriptors; reclaimed " + std::to_string(reclaimed) +
                    " idle Editor thumbnail descriptors and retrying once.");

                if(reclaimed)
                {
                    result=prepare();
                }
            }

            if(result.status==Status::ResourceExhausted)
            {
                const auto statistics=m_renderer.GetResourceDescriptorStatistics();
                CancelEditorMembership(result.message + " The scene was not changed (" +
                    std::to_string(statistics.allocated) + " of " + std::to_string(statistics.capacity) +
                    " descriptors in use).");
                return true;
            }

            if(result.status==Status::Retry) return true;
            if(result.status!=Status::Ready)
            { const bool safe=result.status!=Status::Failed; CancelEditorMembership(result.message); return safe; }
            operation.prepared=true;
            if(operation.request.identity.selectionID)
                operation.selection=m_editorMembership.GetPreparedSelection(*operation.request.identity.selectionID);
        }
        std::optional<std::size_t> mapped;
        const auto selection=operation.request.identity.selectionID ?
            std::optional<std::string_view>(*operation.request.identity.selectionID) : std::nullopt;
        auto result=m_editorMembership.PublishAtBoundary(m_renderer,owner->m_runtime,owner->m_assets,selection,mapped);
        if(result.status==Status::Retry) return true;
        if(result.status!=Status::Ready)
        { const bool safe=result.status!=Status::Failed; CancelEditorMembership(result.message); return safe; }
        // The coordinator published CPU/GPU order together. All selection payloads
        // and history storage were allocated before that point.
        auto completed=std::move(operation); m_pendingEditorMembership.reset();
        m_renderedSceneStructureRevision=owner->GetScene().GetStructureRevision();
        m_editor.PublishRestoredObjectSelection(*owner,std::move(completed.selection),std::move(completed.sceneName),false);
        if(completed.replay) m_editor.CompleteSceneHistoryReplay(completed.request.identity,true,{});
        else m_editor.CompleteObjectDeletionHistory(completed.request.identity.operationID,completed.request.identity.epoch,true,{});
        if(completed.deletion) m_editor.OnSceneObjectDeletionCompleted(*owner,*completed.deletion,true,{});
        m_editor.SetSceneOperationPending(false);
        ContinueAutomaticMeshResidencyAfterReplacement(completed.identity.runtimeIdentity);
        return true;
    }
    catch(const std::bad_alloc&) { CancelEditorMembership("Membership allocation failed; scene unchanged."); return true; }
    catch(const std::exception& e) { CancelEditorMembership(e.what()); return false; }
}


namespace
{
    // Ctrl+right-click creation: the object's origin goes `lift` metres off the surface along its normal (half a primitive's
    // size so it rests on the surface; eye height for a Camera). Rotation is left as creation set it.
    void PlaceOnSurface(SceneObjectDocument& object, const std::optional<Editor::SurfacePlacement>& placement, float lift)
    {
        if(placement)
        {
            object.transform.position = placement->point + placement->normal * lift;
        }
    }
}

bool Engine::BeginPrimitiveCreation(const Editor::PrimitiveCreationRequest& intent, std::string& error)
{
    const auto preparePrimitive = [&](const std::filesystem::path& project, const SceneDocument& document,
        SceneObjectDocument& object, std::string& prepareError)
    {
        std::string reference;

        if(!PrimitiveMeshAssets::Ensure(ProjectPaths(project), m_projectAssetRegistry, intent.primitive, reference, prepareError))
        {
            return false;
        }

        object = PreparePrimitiveObject(document, intent.primitive, reference);
        // Both primitives are one metre across, centred on their origin.
        PlaceOnSurface(object, intent.placement, 0.5f);
        return true;
    };

    return BeginObjectCreation(intent.runtimeIdentity, intent.historyEpoch, "Primitive", preparePrimitive, error);
}

bool Engine::BeginEmptyObjectCreation(const Editor::EmptyObjectCreationRequest& intent, std::string& error)
{
    // No asset work: an Empty Object references no mesh or material.
    const auto prepareEmpty = [placement = intent.placement](const std::filesystem::path&, const SceneDocument& document,
        SceneObjectDocument& object, std::string&)
    {
        object = PrepareEmptyObject(document);
        PlaceOnSurface(object, placement, 0.0f);
        return true;
    };

    return BeginObjectCreation(intent.runtimeIdentity, intent.historyEpoch, "Empty Object", prepareEmpty, error);
}

bool Engine::BeginCameraObjectCreation(const Editor::CameraObjectCreationRequest& intent, std::string& error)
{
    // The fly view is read only here, after BeginObjectCreation's eligibility checks pass, and is
    // never written: creation copies its pose into authored data.
    const auto prepareCamera = [this, placement = intent.placement](const std::filesystem::path&, const SceneDocument& document,
        SceneObjectDocument& object, std::string&)
    {
        const auto& view = m_demoSceneManager.TryGetActiveScene()->GetViewSettings().GetCamera();
        object = PrepareCameraObject(document, view.GetPosition(), view.GetTarget());
        // Eye height above the surface, still looking the way the Editor view looks.
        PlaceOnSurface(object, placement, 1.7f);
        return true;
    };

    return BeginObjectCreation(intent.runtimeIdentity, intent.historyEpoch, "Camera", prepareCamera, error);
}

bool Engine::BeginLightObjectCreation(const Editor::LightObjectCreationRequest& intent, std::string& error)
{
    // As for Cameras, the fly view is read only after the eligibility checks and never written.
    const auto prepareLight = [this, type = intent.type, placement = intent.placement](const std::filesystem::path&,
        const SceneDocument& document, SceneObjectDocument& object, std::string&)
    {
        const auto& view = m_demoSceneManager.TryGetActiveScene()->GetViewSettings().GetCamera();
        object = PrepareLightObject(document, type, view.GetPosition(), view.GetTarget());
        // Half a metre off the surface, so a Point Light is not buried in it; Spot/Area keep the view's direction.
        PlaceOnSurface(object, placement, 0.5f);
        return true;
    };

    return BeginObjectCreation(intent.runtimeIdentity, intent.historyEpoch, "Light", prepareLight, error);
}

bool Engine::BeginProbeVolumeObjectCreation(const Editor::ProbeVolumeObjectCreationRequest& intent, std::string& error)
{
    // As for Cameras, the fly view is read only after the eligibility checks and never written.
    const auto prepareProbeVolume = [this, placement = intent.placement](const std::filesystem::path&,
        const SceneDocument& document, SceneObjectDocument& object, std::string&)
    {
        const auto& view = m_demoSceneManager.TryGetActiveScene()->GetViewSettings().GetCamera();
        object = PrepareProbeVolumeObject(document, view.GetPosition());
        PlaceOnSurface(object, placement, 0.0f);

        return true;
    };

    return BeginObjectCreation(intent.runtimeIdentity, intent.historyEpoch, "Probe Volume", prepareProbeVolume, error);
}

bool Engine::BeginDecalObjectCreation(const Editor::DecalObjectCreationRequest& intent, std::string& error)
{
    const auto prepareDecal = [&intent](const std::filesystem::path&, const SceneDocument& document,
        SceneObjectDocument& object, std::string&)
    {
        object = PrepareDecalObject(document, intent.transform, intent.decal);
        return true;
    };

    return BeginObjectCreation(intent.runtimeIdentity, intent.historyEpoch, "Decal", prepareDecal, error);
}

bool Engine::BeginObjectCreation(std::uint64_t runtimeIdentity, std::uint64_t historyEpoch, const char* operationName,
    const PrepareCreatedObject& prepareObject, std::string& error)
{
    error.clear();
    try
    {
        auto* owner = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
        if(PhysicsBlocksSceneEdits() || m_editor.IsSceneEditingLocked() || m_state != EngineState::Running ||
            !owner || owner->IsArchiveActivation() || owner->GetRuntimeIdentity() != runtimeIdentity ||
            historyEpoch != m_editor.GetSceneHistoryEpoch() || m_pendingEditorMembership ||
            m_pendingSceneObjectCreation || m_pendingSceneObjectDeletion || m_pendingSceneObjectRestoration ||
            m_pendingMaterialAssignment || m_pendingEditorSceneOperation || m_demoSceneManager.HasPendingSceneChange() ||
            m_editor.HasBlockingObjectCreation() || m_editor.HasBlockingMaterialOperation() ||
            m_editor.HasPendingSceneHistoryOperation() || owner->m_objectMutationCandidate ||
            owner->m_runtime->HasPreparedScene() || owner->m_runtime->HasMaterialAssignment())
        {
            error = std::string(operationName) +
                " creation requires a stopped editable scene without pending operations or transform gestures.";
            return false;
        }
        const auto project = std::filesystem::canonical(owner->m_projectRoot);
        if(!m_editor.CanPreserveSceneHistory(*owner, project, historyEpoch))
        {
            error = std::string(operationName) + " creation belongs to a stale scene history session.";
            return false;
        }
        // ECS phase 6 (6b): a mesh-less root object goes in place into a retired slot when it can.
        if(CreateObjectInPlace(*owner, project, historyEpoch, prepareObject))
        {
            return true;
        }

        SceneDocument document;
        if(!owner->m_runtime->CaptureLiveDocument(document, &error)) return false;

        // The new object is appended, so existing scene and render-object indices are unchanged.
        Editor::HistoryReplayRequest request;

        if(!prepareObject(project, document, request.object, error))
        {
            return false;
        }

        request.insertionIndex = document.objects.size();
        request.membership = true;
        request.identity = {m_editor.AllocateSceneHistoryOperationID(), historyEpoch, false, request.object.id};
        const auto previous = owner->GetObjectMetadata(m_editor.GetSelectedObject());
        const auto selectionBefore = previous ? std::optional<std::string>{previous->objectID} : std::nullopt;
        request.hierarchy = SceneHierarchyEdit{document, document};
        request.hierarchy->after.objects.push_back(request.object);

        if(!m_editor.StageHierarchyHistory(*request.hierarchy, selectionBefore, request.object.id,
            request.identity.operationID, error))
        {
            return false;
        }

        const auto operationID = request.identity.operationID;
        if(!BeginEditorMembership(std::move(request), false, error))
        {
            m_editor.CompleteObjectDeletionHistory(operationID, historyEpoch, false, error);
            return false;
        }
        m_editor.SetSceneOperationPending(true);
        return true;
    }
    catch(const std::exception& exception)
    {
        error = exception.what();
        return false;
    }
}
