#include "Editor.h"
#include "SceneObjectDuplication.h"
#include "Scene/SceneDocumentAdapter.h"
#include "DemoContent/FileBackedDemoScene.h"
#include "Scene/SceneEcsComponents.h"
#include "Scene/SceneHierarchyEdits.h"
#include "Scene/SceneLighting.h"
#include "assets/AssetID.h"
#include <algorithm>
#include "imgui.h"
#include <utility>
#include <exception>
void Editor::HandleSceneObjectDuplication(IDemoScene& scene)
{
    if (IsSceneEditingLocked())
    {
        return;
    }

    const auto& io = ImGui::GetIO();
    const bool focused = (m_viewportFocused && !io.WantCaptureKeyboard) || m_hierarchyPanel.IsFocused();
    if(!io.KeyCtrl || io.KeyShift || io.KeyAlt || !ImGui::IsKeyPressed(ImGuiKey_D,false) ||
        !focused || HistoryReplayBlocked())
    {
        return;
    }
    const auto* owner=dynamic_cast<const FileBackedDemoScene*>(&scene);
    if(!owner || owner->IsArchiveActivation() || !m_historySession ||
        !CanPreserveSceneHistory(scene,m_historySession->projectIdentity,m_historyEpoch) ||
        m_selectionStructureRevision != scene.GetScene().GetStructureRevision())
    {
        return;
    }
    const auto selected=SelectedObjectMetadata(*owner);
    if(!selected)
    {
        return;
    }

    std::string error;

    if(!QueueSceneObjectDuplication(scene, *selected, error))
    {
        ReportSceneHistoryFailure(error);
    }
}

bool Editor::QueueSceneObjectDuplication(IDemoScene& scene, const SceneObjectMetadata& target, std::string& error)
{
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);

    if(!owner || owner->IsArchiveActivation() || !m_historySession || IsSceneEditingLocked() ||
        !SceneObjectDeletionMatches(scene, target) ||
        !CanPreserveSceneHistory(scene, m_historySession->projectIdentity, m_historyEpoch) ||
        HasPendingSceneHistoryOperation() || m_sceneOperationPending || HasBlockingObjectCreation())
    {
        error = "Duplication requires a stopped, current scene without pending edits.";
        return false;
    }

    if(owner->GetCompositeWorld() && target.objectID.find('/') == std::string::npos)
    {
        error = "A level cannot be duplicated: a World holds each level once.";
        return false;
    }

    try
    {
        // ECS phase 6 (6f), phase 7 (7g-3): any object or subtree in a standalone scene: the copies and the history delta are
        // built directly with DuplicateSubtree's rules (fresh identities, duplicate names, descriptor duplication rules, parents
        // remapped inside the copy, the copies after the subtree's last object in document order); Engine inserts them in place.
        // ECS phase 8 (8k-3c): the live document (registry extraction).
        const auto liveDocument = owner->m_runtime->GetLiveDocument();
        const auto& document = *liveDocument;
        const auto position = std::find_if(document.objects.begin(), document.objects.end(),
            [&](const SceneObjectDocument& object) { return object.id == target.objectID; });

        if(!owner->GetCompositeWorld() && position != document.objects.end() && LightExtractionEnabled())
        {
            // The subtree, closed over children.
            std::unordered_set<std::string> subtree{target.objectID};

            for(bool grown = true; grown;)
            {
                grown = false;

                for(const SceneObjectDocument& object : document.objects)
                {
                    if(!object.parentID.empty() && subtree.contains(object.parentID) && subtree.insert(object.id).second)
                    {
                        grown = true;
                    }
                }
            }

            const auto& mapping = owner->m_runtime->GetObjectMapping().idToRuntimeIndex;
            const auto& objects = owner->GetScene().GetSlots();
            std::unordered_map<std::string, std::string> remap;
            std::unordered_set<std::string> names;
            std::size_t insertion = 0;

            for(std::size_t index = 0; index < document.objects.size(); ++index)
            {
                names.insert(document.objects[index].name);

                if(subtree.contains(document.objects[index].id))
                {
                    insertion = index + 1;
                }
            }

            for(const std::string& id : subtree)
            {
                std::string fresh;

                do
                {
                    const auto generated = AssetID::Generate();

                    if(!generated)
                    {
                        error = "Cannot generate a duplicate identity.";
                        return false;
                    }

                    fresh = generated->ToString();
                }
                while(mapping.contains(fresh) || std::any_of(remap.begin(), remap.end(),
                    [&](const auto& entry) { return entry.second == fresh; }));

                remap.emplace(id, std::move(fresh));
            }

            SceneStructureDelta delta;
            delta.beforeCount = document.objects.size();
            delta.afterCount = document.objects.size() + subtree.size();

            for(const SceneObjectDocument& object : document.objects)
            {
                if(!subtree.contains(object.id))
                {
                    continue;
                }

                SceneObjectDocument copy = object;
                const auto slot = mapping.find(object.id);

                if(slot != mapping.end() && slot->second < objects.size())
                {
                    copy.transform = objects.GetLocalTransform(slot->second);
                }

                SceneEcs::PrepareComponentsForDuplicate(copy);
                copy.id = remap.at(object.id);
                copy.name = SceneHierarchy::DuplicateName(copy.name, names);
                names.insert(copy.name);

                if(const auto parent = remap.find(copy.parentID); parent != remap.end())
                {
                    copy.parentID = parent->second;
                }

                delta.bindingSources.emplace(copy.id, object.id);
                delta.added.push_back({insertion + delta.added.size(), std::move(copy)});
            }

            // The copy of the target (the subtree's root) is the request's object and the selection after.
            const std::string rootID = remap.at(target.objectID);
            const SceneObjectDocument copy = std::find_if(delta.added.begin(), delta.added.end(),
                [&](const SceneStructureDelta::PlacedObject& placed) { return placed.object.id == rootID; })->object;
            HistoryReplayRequest request;
            request.object = copy;
            request.insertionIndex = insertion;
            request.bindingSourceID = target.objectID;
            request.identity = {AllocateSceneHistoryOperationID(), m_historyEpoch, false, copy.id};
            request.membership = true;
            request.delta = delta;
            request.deltaRedo = true;
            request.deltaStamp = CaptureDeltaStamp(scene);

            if(!StageStructureHistory(std::move(delta), target.objectID, copy.id, request.identity.operationID, error))
            {
                return false;
            }

            m_duplicationRequest = std::move(request);
            m_sceneHistoryStatus = "Duplicating scene object...";
            return true;
        }

        HistoryReplayRequest request;
        request.hierarchy.emplace();
        std::string duplicateRoot;

        if(!owner->m_runtime->CaptureLiveDocument(request.hierarchy->before, &error) ||
            !SceneHierarchy::DuplicateSubtree(request.hierarchy->before, target.objectID,
                request.hierarchy->after, duplicateRoot, error, &request.hierarchy->bindingSources))
        {
            return false;
        }

        const auto root = std::find_if(request.hierarchy->after.objects.begin(), request.hierarchy->after.objects.end(),
            [&](const auto& object) { return object.id == duplicateRoot; });
        request.object = *root;
        request.insertionIndex = static_cast<size_t>(root - request.hierarchy->after.objects.begin());
        request.bindingSourceID = target.objectID;
        request.identity = {AllocateSceneHistoryOperationID(), m_historyEpoch, false, duplicateRoot};
        request.membership = true;

        if(!StageHierarchyHistory(*request.hierarchy, target.objectID, duplicateRoot,
            request.identity.operationID, error))
        {
            return false;
        }

        m_duplicationRequest = std::move(request);
        m_sceneHistoryStatus = "Duplicating scene object...";
        return true;
    }
    catch(const std::exception& exception)
    {
        error = exception.what();
        return false;
    }
}
std::optional<Editor::HistoryReplayRequest> Editor::TakeSceneDuplicationRequest()
{
    return std::exchange(m_duplicationRequest, std::nullopt);
}
