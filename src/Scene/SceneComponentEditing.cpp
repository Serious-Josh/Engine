#include "Scene/FileSceneRuntime.h"

#include "Ecs/EditTransaction.h"
#include "Scene/SceneEcsComponents.h"

#include <algorithm>
#include <array>
#include <string_view>
#include <vector>

// ECS phase 4: authored component edits on the registry (FileSceneRuntime.h, EditObjectComponents).

FileSceneRuntime::ComponentEditRules FileSceneRuntime::ComponentEditRules::Inspector(const char* operation,
    const char* idleMessage, const char* staleMessage, const char* changedMessage, bool liveTransform, bool compositeRules)
{
    ComponentEditRules rules;
    rules.operation = operation;
    rules.idleMessage = idleMessage;
    rules.staleMessage = staleMessage;
    rules.changedMessage = changedMessage;
    rules.liveTransform = liveTransform;
    rules.compositeRules = compositeRules;
    return rules;
}

namespace
{
    using Rules = FileSceneRuntime::ComponentEditRules;

    bool SameVector(const Vector3& left, const Vector3& right) noexcept
    {
        return left.x == right.x && left.y == right.y && left.z == right.z;
    }

    bool SameTransform(const Transform& left, const Transform& right) noexcept
    {
        return SameVector(left.position, right.position) && SameVector(left.rotation, right.rotation) &&
            SameVector(left.scale, right.scale);
    }

    // Per component kind, in ComponentValue order. Every text is the one the kind's own setter used before phase 4.
    std::array<Rules, std::variant_size_v<SceneEcs::ComponentValue>> MakeRules()
    {
        std::array<Rules, std::variant_size_v<SceneEcs::ComponentValue>> table;

        Rules& physics = table[0];
        physics = Rules::Inspector("SetObjectPhysics", "Physics authoring requires an idle editable scene.",
            "Physics target belongs to a stale scene selection.", "Physics component changed since inspection; edit rejected.",
            false, false);
        physics.sceneMessage = "Physics editing requires an initialized scene without pending structure changes.";
        physics.historyLabel = "Physics";

        Rules& trigger = table[1];
        trigger = Rules::Inspector("SetObjectTriggerCollider", "Trigger Collider authoring requires an idle editable scene.",
            "Trigger Collider target belongs to a stale scene selection.", "Trigger Collider changed since inspection; edit rejected.",
            false, false);
        trigger.sceneMessage = "Trigger Collider editing requires an initialized scene without pending structure changes.";
        trigger.historyLabel = "Trigger Collider";
        trigger.validateReplacement = [](const SceneEcs::ComponentValue& replacement, std::string* error)
        {
            const auto& collider = std::get<std::optional<Physics::TriggerColliderComponent>>(replacement);
            return !collider || Physics::ValidateTriggerColliderComponent(*collider, error);
        };

        Rules& controller = table[2];
        controller = Rules::Inspector("SetObjectCharacterController",
            "Character Controller authoring requires an idle editable scene.",
            "Character Controller target belongs to a stale scene selection.",
            "Character Controller changed since inspection; edit rejected.", true, false);
        controller.sceneMessage = "Character Controller editing requires an initialized scene without pending structure changes.";
        controller.historyLabel = "Character Controller";
        controller.validateReplacement = [](const SceneEcs::ComponentValue& replacement, std::string* error)
        {
            const auto& component = std::get<std::optional<Physics::CharacterControllerComponent>>(replacement);
            return !component || Physics::ValidateCharacterControllerComponent(*component, error);
        };

        Rules& camera = table[3];
        camera = Rules::Inspector("SetObjectCameras", "Camera authoring requires an idle editable scene.",
            "Camera target belongs to a stale scene selection.", "Camera changed since inspection; edit rejected.", true, true);
        camera.emptyMessage = "Camera edit names no objects.";
        camera.duplicateMessage = "Camera edit names the same object twice.";
        camera.sceneMessage = "Camera editing requires an initialized scene without pending structure changes.";
        camera.historyLabel = "Camera";

        Rules& light = table[4];
        light = Rules::Inspector("SetObjectLight", "Light authoring requires an idle editable scene.",
            "Light target belongs to a stale scene selection.", "Light changed since inspection; edit rejected.", true, true);
        light.sceneMessage = "Light editing requires an initialized scene without pending structure changes.";
        light.historyLabel = "Light";

        Rules& script = table[5];
        script = Rules::Inspector("SetObjectScript", "Script authoring requires an idle editable scene.",
            "Script target belongs to a stale scene selection.", "Script changed since inspection; edit rejected.", true, true);
        script.sceneMessage = "Script editing requires an initialized scene without pending structure changes.";
        script.historyLabel = "Script";

        Rules& audio = table[6];
        audio = Rules::Inspector("SetObjectAudio", "Audio authoring requires an idle editable scene.",
            "Audio target belongs to a stale scene selection.", "Audio components changed since inspection; edit rejected.",
            true, true);
        audio.sceneMessage = "Audio editing requires an initialized scene without pending structure changes.";
        audio.historyLabel = "Audio";
        table[7] = audio;

        Rules& acoustics = table[8];
        acoustics.operation = "SetObjectAcoustics";
        acoustics.identityMessage = "The object changed since inspection; edit rejected.";
        acoustics.changedMessage = "Acoustic settings changed since inspection; edit rejected.";
        acoustics.sceneMessage = "The scene is not ready for acoustic edits.";
        acoustics.historyLabel = "Acoustics";
        acoustics.validate = [](const SceneObjectDocument& candidate, std::string* error)
        {
            return !candidate.acoustics || ValidateAcousticSettings(*candidate.acoustics, error);
        };

        Rules& probeVolume = table[9];
        probeVolume.operation = "SetObjectProbeVolume";
        probeVolume.identityMessage = "The object changed since inspection; edit rejected.";
        probeVolume.changedMessage = "The Probe Volume changed since inspection; edit rejected.";
        probeVolume.sceneMessage = "The scene is not ready for Probe Volume edits.";
        probeVolume.historyLabel = "Probe Volume";
        probeVolume.validate = [](const SceneObjectDocument& candidate, std::string* error)
        {
            return !candidate.probeVolume || ValidateProbeVolume(*candidate.probeVolume, error);
        };

        Rules& voxel = table[10];
        voxel.operation = "SetObjectsVoxelSettings";
        voxel.missingMessage = "An object of the voxel edit no longer exists; edit rejected.";
        voxel.changedMessage = "Voxel settings changed since inspection; edit rejected.";
        voxel.sceneMessage = "The scene is not ready for voxel edits.";
        voxel.historyLabel = "Voxel settings";
        voxel.validateEachRequest = true;
        voxel.validate = [](const SceneObjectDocument& candidate, std::string* error)
        {
            return !candidate.voxel || ValidateVoxelSettings(*candidate.voxel, error);
        };

        Rules& airMotor = table[11];
        airMotor = Rules::Inspector("SetObjectAirMotor", "Air Motor authoring requires an idle editable scene.",
            "Air Motor target belongs to a stale scene selection.", "Air Motor changed since inspection; edit rejected.", true, true);
        airMotor.sceneMessage = "Air Motor editing requires an initialized scene without pending structure changes.";
        airMotor.historyLabel = "Air Motor";

        Rules& mistEmitter = table[12];
        mistEmitter = Rules::Inspector("SetObjectMistEmitter", "Mist Emitter authoring requires an idle editable scene.",
            "Mist Emitter target belongs to a stale scene selection.", "Mist Emitter changed since inspection; edit rejected.",
            true, true);
        mistEmitter.sceneMessage = "Mist Emitter editing requires an initialized scene without pending structure changes.";
        mistEmitter.historyLabel = "Mist Emitter";

        Rules& threadSet = table[13];
        threadSet = Rules::Inspector("SetObjectThreadSet", "Thread Set authoring requires an idle editable scene.",
            "Thread Set target belongs to a stale scene selection.", "Thread Set changed since inspection; edit rejected.",
            true, true);
        threadSet.sceneMessage = "Thread Set editing requires an initialized scene without pending structure changes.";
        threadSet.historyLabel = "Threads";

        Rules& streamingSource = table[14];
        streamingSource = Rules::Inspector("SetObjectStreaming", "Streaming authoring requires an idle editable scene.",
            "Streaming target belongs to a stale scene selection.", "The streaming component changed since inspection; edit rejected.",
            true, true);
        streamingSource.sceneMessage = "Streaming editing requires an initialized scene without pending structure changes.";
        streamingSource.historyLabel = "Streaming Source";
        table[15] = streamingSource;
        table[15].historyLabel = "Streaming Crossing";
        table[16] = streamingSource;
        table[16].historyLabel = "Save State";

        Rules& decal = table[17];
        decal = Rules::Inspector("SetObjectDecal", "Decal authoring requires an idle editable scene.",
            "Decal target belongs to a stale scene selection.", "The decal changed since inspection; edit rejected.", true, true);
        decal.sceneMessage = "Decal editing requires an initialized scene without pending structure changes.";
        decal.historyLabel = "Decal";

        Rules& postVolume = table[18];
        postVolume = Rules::Inspector("SetObjectPostVolume", "Post Volume authoring requires an idle editable scene.",
            "Post Volume target belongs to a stale scene selection.", "The Post Volume changed since inspection; edit rejected.", true,
            true);
        postVolume.sceneMessage = "Post Volume editing requires an initialized scene without pending structure changes.";
        postVolume.historyLabel = "Post Volume";

        Rules& renderOptions = table[19];
        renderOptions = Rules::Inspector("SetObjectRenderOptions", "Render Options authoring requires an idle editable scene.",
            "Render Options target belongs to a stale scene selection.", "The Render Options changed since inspection; edit rejected.",
            true, true);
        renderOptions.sceneMessage = "Render Options editing requires an initialized scene without pending structure changes.";
        renderOptions.historyLabel = "Render Options";

        // Matter MP0.
        Rules& matterVolume = table[20];
        matterVolume = Rules::Inspector("SetObjectMatterVolume", "Matter Volume authoring requires an idle editable scene.",
            "Matter Volume target belongs to a stale scene selection.", "The Matter Volume changed since inspection; edit rejected.",
            true, true);
        matterVolume.sceneMessage = "Matter Volume editing requires an initialized scene without pending structure changes.";
        matterVolume.historyLabel = "Matter Volume";

        Rules& matterEmitter = table[21];
        matterEmitter = Rules::Inspector("SetObjectMatterEmitter", "Matter Emitter authoring requires an idle editable scene.",
            "Matter Emitter target belongs to a stale scene selection.", "The Matter Emitter changed since inspection; edit rejected.",
            true, true);
        matterEmitter.sceneMessage = "Matter Emitter editing requires an initialized scene without pending structure changes.";
        matterEmitter.historyLabel = "Matter Emitter";

        // UV tiling per mesh and object (U2/U3).
        Rules& surfaceUV = table[22];
        surfaceUV = Rules::Inspector("SetObjectSurfaceUV", "UV tiling authoring requires an idle editable scene.",
            "UV tiling target belongs to a stale scene selection.", "The object's UV tiling changed since inspection; edit rejected.",
            true, true);
        surfaceUV.sceneMessage = "UV tiling editing requires an initialized scene without pending structure changes.";
        surfaceUV.historyLabel = "UV tiling";
        surfaceUV.validateReplacement = [](const SceneEcs::ComponentValue& replacement, std::string* error)
        {
            const auto& component = std::get<std::optional<SurfaceUVComponent>>(replacement);
            return !component || ValidateSurfaceUVComponent(*component, error);
        };

        // Matter MP4.
        Rules& matterSurface = table[23];
        matterSurface = Rules::Inspector("SetObjectMatterSurface", "Matter Surface authoring requires an idle editable scene.",
            "Matter Surface target belongs to a stale scene selection.", "The Matter Surface changed since inspection; edit rejected.",
            true, true);
        matterSurface.sceneMessage = "Matter Surface editing requires an initialized scene without pending structure changes.";
        matterSurface.historyLabel = "Matter Surface";

        return table;
    }
}

const FileSceneRuntime::ComponentEditRules& FileSceneRuntime::RulesFor(const SceneEcs::ComponentValue& kind) noexcept
{
    static const auto table = MakeRules();
    return table[kind.index()];
}

const Transform* FileSceneRuntime::GetRegistryLocalTransform(std::string_view objectID) const noexcept
{
    if(!m_ecsShadow)
    {
        return nullptr;
    }

    try
    {
        const SceneEcs::LocalTransform* local = m_ecsShadow->Registry().TryGet<SceneEcs::LocalTransform>(
            m_ecsShadow->FindEntity(objectID));
        return local ? &local->value : nullptr;
    }
    catch(...)
    {
        return nullptr;
    }
}

const Physics::CharacterControllerComponent* FileSceneRuntime::GetRegistryCharacterController(std::string_view objectID) const noexcept
{
    if(!m_ecsShadow)
    {
        return nullptr;
    }

    try
    {
        return m_ecsShadow->Registry().TryGet<Physics::CharacterControllerComponent>(m_ecsShadow->FindEntity(objectID));
    }
    catch(...)
    {
        return nullptr;
    }
}

#if defined(ENGINE_HAS_VERIFICATION)
bool FileSceneRuntime::WriteComponentForVerification(const std::string& objectID, const SceneEcs::ComponentValue& value,
    std::string* error)
{
    const auto fail = [&](const std::string& message)
    {
        if(error)
        {
            *error = message;
        }

        return false;
    };

    if(!m_ecsShadow || !EnsureEcsRegistryCurrent("WriteComponentForVerification"))
    {
        return fail("The registry is not current.");
    }

    const Ecs::Entity entity = m_ecsShadow->FindEntity(objectID);
    const bool patchDocument = !m_fileScene.ObjectsReleased();
    const auto& objects = m_fileScene.GetDocument().objects;
    const auto object = std::ranges::find(objects, objectID, &SceneObjectDocument::id);

    if(entity == Ecs::NullEntity || (patchDocument && object == objects.end()))
    {
        return fail("No object " + objectID + ".");
    }

    Ecs::EditTransaction transaction;
    m_ecsShadow->StageComponent(transaction, entity, value);

    if(!m_ecsShadow->PrepareEdit(transaction) || !m_ecsShadow->CommitEdit(transaction))
    {
        return fail("The registry refused the write: " + transaction.Error());
    }

    if(patchDocument)
    {
        const std::size_t index = static_cast<std::size_t>(object - objects.begin());
        SceneEcs::WriteDocumentComponent(m_fileScene.EditDocument().objects[index], value);
    }
    else
    {
        m_fileScene.MarkEdited();
    }

    m_ecsShadow->AdoptStamp(CurrentEcsShadowStamp());
    return true;
}
#endif

bool FileSceneRuntime::PrepareMeshRendererWrite(const std::string& objectID, const std::string& materialReference,
    const std::map<std::string, std::string>& slotBindings, Ecs::EditTransaction& transaction)
{
    if(!m_ecsShadow || !IsEcsRegistryCurrent())
    {
        CountDocumentFallback("material binding write");
        return false;
    }

    const Ecs::Entity entity = m_ecsShadow->FindEntity(objectID);
    const SceneEcs::MeshRenderer* current = entity != Ecs::NullEntity ?
        m_ecsShadow->Registry().TryGet<SceneEcs::MeshRenderer>(entity) : nullptr;
    SceneEcs::MeshRenderer renderer;
    renderer.meshReference = current ? current->meshReference : std::string();
    renderer.materialReference = materialReference;
    renderer.materialSlotBindings.assign(slotBindings.begin(), slotBindings.end());

    if(entity == Ecs::NullEntity)
    {
        return false;
    }

    if(current)
    {
        transaction.Replace(entity, std::move(renderer));
    }
    else
    {
        transaction.Add(entity, std::move(renderer));
    }

    return m_ecsShadow->PrepareEdit(transaction);
}

void FileSceneRuntime::CommitMeshRendererWrite(bool prepared, Ecs::EditTransaction& transaction, const char* operation) noexcept
{
    if(prepared && m_ecsShadow && m_ecsShadow->CommitEdit(transaction))
    {
        m_ecsShadow->AdoptStamp(CurrentEcsShadowStamp());
        return;
    }

    MirrorEcsShadow(operation);
}

bool FileSceneRuntime::LevelHasLiveTransformEdits(std::size_t levelIndex) const
{
    if(!m_ecsShadow)
    {
        return true;
    }

    const auto& objects = m_scene.GetSlots();

    for(const auto& [guid, entity] : m_ecsShadow->LevelEntities(levelIndex))
    {
        const SceneEcs::LocalTransform* stored = m_ecsShadow->Registry().TryGet<SceneEcs::LocalTransform>(entity);
        const auto slot = m_objectMapping.idToRuntimeIndex.find(m_ecsShadow->EntityRuntimeID(entity));

        if(!stored || slot == m_objectMapping.idToRuntimeIndex.end() || slot->second >= objects.size() ||
            !SameTransform(objects.GetLocalTransform(slot->second), stored->value))
        {
            return true;
        }
    }

    return false;
}

std::vector<bool> FileSceneRuntime::GetChangedLevels() const
{
    if(!m_ecsShadow || !m_fileScene.HasDocument())
    {
        return {};
    }

    std::vector<bool> levels = m_ecsShadow->ChangedLevels();

    // Gizmo and field transform edits move the runtime objects first; the document receives them when it is captured.
    const auto& objects = m_scene.GetSlots();
    Ecs::Entity unused = Ecs::NullEntity;
    std::string error;

    if(!ValidateObjectMetadataState(std::nullopt, unused, &error) || !m_validatedIndex || !m_validatedIndex->valid ||
        m_validatedIndex->byIndex.size() != objects.size())
    {
        levels.assign(levels.size(), true);
        return levels;
    }

    for(std::size_t runtimeIndex = 0; runtimeIndex < objects.size(); ++runtimeIndex)
    {
        // ECS phase 8 (8k-3c): the slot's entity and its registry transform (not the document's).
        const Ecs::Entity entity = m_validatedIndex->byIndex[runtimeIndex];
        const Transform& live = objects.GetLocalTransform(runtimeIndex);
        const SceneEcs::LocalTransform* stored = entity != Ecs::NullEntity ?
            m_ecsShadow->Registry().TryGet<SceneEcs::LocalTransform>(entity) : nullptr;

        if(entity == Ecs::NullEntity || (stored != nullptr && SameTransform(live, stored->value)))
        {
            continue;
        }

        const SceneEcs::LevelOwner* owner = m_ecsShadow->Registry().TryGet<SceneEcs::LevelOwner>(entity);

        if(owner == nullptr || owner->levelIndex >= levels.size())
        {
            levels.assign(levels.size(), true);
            break;
        }

        levels[owner->levelIndex] = true;
    }

    return levels;
}

bool FileSceneRuntime::RenameOnRegistry(const SceneObjectMetadata& current, std::string name, std::string* errorMessage)
{
    const auto fail = [&](std::string_view message)
    {
        if(errorMessage)
        {
            *errorMessage = message;
        }

        return false;
    };

    const auto& objects = m_fileScene.GetDocument().objects;
    Ecs::Entity selectedEntity = Ecs::NullEntity;
    std::string error;
    // ECS phase 8 (8k-3c): the renamed object is its entity's.
    const auto selected = ValidateObjectMetadataState(current.runtimeIndex, selectedEntity, &error) ?
        ExtractAuthoredObject(selectedEntity) : std::nullopt;

    if(!selected || selected->id != current.objectID)
    {
        return fail("Rename target is absent from the scene document.");
    }

    // While the document holds its objects (8k-3d releases them), the renamed object's position in it.
    const bool patchDocument = !m_fileScene.ObjectsReleased();
    const auto documentObject = std::ranges::find(objects, selected->id, &SceneObjectDocument::id);

    if(patchDocument && documentObject == objects.end())
    {
        return fail("Rename target is absent from the scene document.");
    }

    const std::size_t index = patchDocument ? static_cast<std::size_t>(documentObject - objects.begin()) : 0;

    // A composite World checks the renamed entity against its ownership rules (a Local Level node holds only its placement).
    if(m_objectValidator)
    {
        SceneObjectDocument candidate = *selected;
        candidate.name = name;

        if(!m_objectValidator(candidate, error))
        {
            return fail(error);
        }
    }

    if(!EnsureEcsRegistryCurrent("RenameObject"))
    {
        return fail("The scene's entity registry is unavailable; edit rejected.");
    }

    const Ecs::Entity entity = m_ecsShadow->FindEntity(selected->id);

    if(!m_ecsShadow->Registry().IsAlive(entity))
    {
        return fail("The renamed object has no entity in the scene's registry; edit rejected.");
    }

    Ecs::EditTransaction transaction;
    transaction.Replace(entity, SceneEcs::Name{name});

    if(!m_ecsShadow->PrepareEdit(transaction))
    {
        return fail("The scene's entity registry refused the edit: " + transaction.Error());
    }

    // A name is not part of what the validated index checks; the hierarchy snapshot shows names and is rebuilt.
    const auto storage = CaptureMetadataFingerprint();
    const bool indexSurvives = m_validatedIndex && m_validatedIndex->valid && m_validatedIndex->storage == storage &&
        m_validatedIndex->editRevision == m_fileScene.GetEditRevision() && m_validatedIndex->validityEpoch == m_validityEpoch;

    // Commit: nothing below allocates or throws.
    if(!m_ecsShadow->CommitEdit(transaction))
    {
        return fail(std::string("The scene's entity registry refused the edit: ") + transaction.CommitFailure());
    }

    if(patchDocument)
    {
        m_fileScene.EditDocument().objects[index].name.swap(name);
    }
    else
    {
        m_fileScene.MarkEdited();
    }

    if(indexSurvives)
    {
        m_validatedIndex->editRevision = m_fileScene.GetEditRevision();
    }

    m_ecsShadow->AdoptStamp(CurrentEcsShadowStamp());

    if(patchDocument && SceneEcsShadow::CheckEnabled())
    {
        try
        {
            if(!m_ecsShadow->CheckObject(m_fileScene.GetDocument(), index, error))
            {
                m_ecsShadow->ReportEditMismatch("RenameObject", error);
            }
        }
        catch(...)
        {
            // The check is diagnostic; the rename is committed either way.
        }
    }

    return true;
}

void FileSceneRuntime::ClearChangedLevel(std::size_t level) const noexcept
{
    if(m_ecsShadow)
    {
        m_ecsShadow->ClearChangedLevel(level);
    }
}

bool FileSceneRuntime::EditObjectComponents(std::span<const ComponentEditRequest> edits, std::string* errorMessage)
{
    return edits.empty() || EditObjectComponents(edits, RulesFor(edits.front().replacement), errorMessage);
}

bool FileSceneRuntime::EditObjectComponents(std::span<const ComponentEditRequest> edits, const ComponentEditRules& rules,
    std::string* errorMessage)
{
    const EcsShadowScope ecsShadow(*this, rules.operation);

    if(!m_readOnlyReason.empty())
    {
        return ReadOnlyError(errorMessage);
    }

    const auto fail = [&](std::string_view message)
    {
        if(errorMessage)
        {
            *errorMessage = message;
        }

        return false;
    };

    if(errorMessage)
    {
        errorMessage->clear();
    }

    if(rules.idleMessage && (m_archiveScene || HasPreparedScene() || m_materialAssignment || m_activePresentationAssociation))
    {
        return fail(rules.idleMessage);
    }

    if(edits.empty())
    {
        return rules.emptyMessage ? fail(rules.emptyMessage) : true;
    }

    const auto validate = rules.validate ? rules.validate : +[](const SceneObjectDocument& candidate, std::string* error)
    {
        return ValidateSceneObjectComponents(candidate, error);
    };

    // 1. Each request: its object, its selection and its expected value. ECS phase 8 (8k-3d): the edited objects are their
    // entities' (extracted once each); `objectIndex` addresses this edit's own list, not the document.
    if(!EnsureEcsRegistryCurrent(rules.operation))
    {
        return fail("The scene's entity registry is unavailable; edit rejected.");
    }

    std::vector<SceneObjectDocument> objects;
    std::vector<Ecs::Entity> objectEntities;

    struct Target
    {
        std::size_t objectIndex = 0;
        std::optional<RenderObjectID> runtimeIndex;
    };

    std::vector<Target> targets;
    targets.reserve(edits.size());

    // The edit's own index of an entity's object (extracted on first use).
    const auto objectIndexOf = [&](Ecs::Entity entity) -> std::optional<std::size_t>
    {
        if(entity == Ecs::NullEntity)
        {
            return std::nullopt;
        }

        for(std::size_t index = 0; index < objectEntities.size(); ++index)
        {
            if(objectEntities[index] == entity)
            {
                return index;
            }
        }

        std::optional<SceneObjectDocument> object = ExtractAuthoredObject(entity);

        if(!object)
        {
            return std::nullopt;
        }

        objects.push_back(std::move(*object));
        objectEntities.push_back(entity);
        return objects.size() - 1;
    };

    // The object a runtime index maps to, through the validated index (no scan).
    const auto objectIndexOfSlot = [&](RenderObjectID runtimeIndex) -> std::optional<std::size_t>
    {
        Ecs::Entity selected = Ecs::NullEntity;
        std::string ignored;

        if(!ValidateObjectMetadataState(runtimeIndex, selected, &ignored) || selected == Ecs::NullEntity)
        {
            return std::nullopt;
        }

        return objectIndexOf(selected);
    };

    const auto candidateOf = [&](std::size_t request) -> SceneObjectDocument
    {
        // Every request on the same object, applied in order, so a combined edit (Audio Source and Listener) is checked whole.
        SceneObjectDocument candidate = objects[targets[request].objectIndex];

        for(std::size_t other = 0; other < targets.size(); ++other)
        {
            if(targets[other].objectIndex == targets[request].objectIndex)
            {
                SceneEcs::WriteDocumentComponent(candidate, edits[other].replacement);
            }
        }

        if(rules.liveTransform && targets[request].runtimeIndex)
        {
            candidate.transform = m_scene.GetSlots().GetLocalTransform(*targets[request].runtimeIndex);
        }

        return candidate;
    };

    for(std::size_t request = 0; request < edits.size(); ++request)
    {
        const ComponentEditRequest& edit = edits[request];
        Target target;

        if(rules.validateReplacement && !rules.validateReplacement(edit.replacement, errorMessage))
        {
            return false;
        }

        if(edit.selection)
        {
            const SceneObjectMetadata& selection = *edit.selection;
            const auto current = GetObjectMetadata(selection.objectID, errorMessage);

            if(rules.identityMessage)
            {
                if(!current || current->runtimeIdentity != selection.runtimeIdentity ||
                    current->structureRevision != selection.structureRevision)
                {
                    return fail(rules.identityMessage);
                }
            }
            else
            {
                if(!current)
                {
                    return false;
                }

                if(rules.staleMessage && (current->sceneID != selection.sceneID ||
                    current->runtimeIdentity != selection.runtimeIdentity ||
                    current->structureRevision != selection.structureRevision || current->runtimeIndex != selection.runtimeIndex))
                {
                    return fail(rules.staleMessage);
                }
            }

            const auto index = objectIndexOfSlot(current->runtimeIndex);

            if(!index || objects[*index].id != selection.objectID)
            {
                return fail(rules.changedMessage);
            }

            target.objectIndex = *index;
            target.runtimeIndex = current->runtimeIndex;
        }
        else
        {
            // By id alone: the mapped object when the scene state is valid, otherwise the entity of that id.
            const auto mapped = m_objectMapping.idToRuntimeIndex.find(std::string(edit.objectID));
            std::optional<std::size_t> index;

            if(mapped != m_objectMapping.idToRuntimeIndex.end())
            {
                index = objectIndexOfSlot(mapped->second);
                target.runtimeIndex = mapped->second;
            }

            if(!index || objects[*index].id != edit.objectID)
            {
                index = objectIndexOf(m_ecsShadow->FindEntity(edit.objectID));

                if(!index)
                {
                    return fail(rules.missingMessage ? rules.missingMessage : rules.changedMessage);
                }

                target.runtimeIndex.reset();
            }

            target.objectIndex = *index;
        }

        if(!SceneEcs::DocumentComponentEquals(objects[target.objectIndex], edit.expected))
        {
            return fail(rules.changedMessage);
        }

        if(rules.duplicateMessage)
        {
            for(std::size_t earlier = 0; earlier < targets.size(); ++earlier)
            {
                if(targets[earlier].objectIndex == target.objectIndex &&
                    edits[earlier].replacement.index() == edit.replacement.index())
                {
                    return fail(rules.duplicateMessage);
                }
            }
        }

        targets.push_back(target);

        if(rules.validateEachRequest)
        {
            SceneObjectDocument candidate = objects[target.objectIndex];
            SceneEcs::WriteDocumentComponent(candidate, edit.replacement);

            if(!validate(candidate, errorMessage))
            {
                return false;
            }
        }
    }

    // 2. The edited objects alone (no other object is copied or revalidated).
    struct Candidate
    {
        std::size_t objectIndex = 0;
        SceneObjectDocument object;
    };

    std::vector<Candidate> candidates;

    for(std::size_t request = 0; request < edits.size(); ++request)
    {
        const bool firstOnObject = std::none_of(targets.begin(), targets.begin() + static_cast<std::ptrdiff_t>(request),
            [&](const Target& earlier) { return earlier.objectIndex == targets[request].objectIndex; });

        if(!firstOnObject)
        {
            continue;
        }

        candidates.push_back(Candidate{targets[request].objectIndex, candidateOf(request)});

        if(!rules.validateEachRequest && !validate(candidates.back().object, errorMessage))
        {
            return false;
        }
    }

    // 3. Cross-entity rules, through the registry rather than the whole document.
    const bool camerasEdited = std::ranges::any_of(edits,
        [](const ComponentEditRequest& edit) { return std::holds_alternative<std::optional<CameraComponent>>(edit.replacement); });

    if(camerasEdited)
    {
        // One Main Camera per scene, disabled cameras included: the registry's cameras with this edit's values in place, in
        // document order (DocumentOrder keys) as the whole-scene validation reported them.
        std::vector<std::pair<std::uint64_t, std::string>> mains;
        const Ecs::Registry& registry = m_ecsShadow->Registry();
        const auto orderOf = [&](Ecs::Entity entity)
        {
            const SceneEcs::DocumentOrder* order = registry.TryGet<SceneEcs::DocumentOrder>(entity);
            return order ? order->key : 0;
        };

        for(const Candidate& candidate : candidates)
        {
            if(candidate.object.camera && candidate.object.camera->main)
            {
                mains.emplace_back(orderOf(objectEntities[candidate.objectIndex]), candidate.object.id);
            }
        }

        if(const auto* pool = registry.Pool<CameraComponent>())
        {
            const auto entities = pool->Entities();
            const auto values = pool->Values();

            for(std::size_t slot = 0; slot < entities.size(); ++slot)
            {
                if(!values[slot].main || registry.Has<SceneEcs::RuntimeEntity>(entities[slot]))
                {
                    continue;
                }

                const bool edited = std::ranges::any_of(candidates,
                    [&](const Candidate& candidate) { return objectEntities[candidate.objectIndex] == entities[slot]; });

                if(!edited)
                {
                    mains.emplace_back(orderOf(entities[slot]), m_ecsShadow->EntityRuntimeID(entities[slot]));
                }
            }
        }

        if(mains.size() > 1)
        {
            std::ranges::sort(mains);
            return fail("Multiple Main Cameras: " + mains[0].second + " and " + mains[1].second);
        }
    }

    if(rules.compositeRules && m_objectValidator)
    {
        std::string error;

        for(const Candidate& candidate : candidates)
        {
            if(!m_objectValidator(candidate.object, error))
            {
                return fail(error);
            }
        }
    }

    const bool changed = std::ranges::any_of(edits,
        [](const ComponentEditRequest& edit) { return !(edit.expected == edit.replacement); });

    if(!changed)
    {
        return true;
    }

    // 4. Prepare: stage the registry change, copy the document values and decide whether the validated index survives. Every
    // allocation happens here.
    Ecs::EditTransaction transaction;
    std::vector<SceneEcs::ComponentValue> documentValues;
    documentValues.reserve(edits.size());

    for(std::size_t request = 0; request < edits.size(); ++request)
    {
        const Ecs::Entity entity = objectEntities[targets[request].objectIndex];

        if(!m_ecsShadow->Registry().IsAlive(entity))
        {
            return fail("The edited object has no entity in the scene's registry; edit rejected.");
        }

        m_ecsShadow->StageComponent(transaction, entity, edits[request].replacement);
        documentValues.push_back(edits[request].replacement);
    }

    if(!m_ecsShadow->PrepareEdit(transaction))
    {
        return fail("The scene's entity registry refused the edit: " + transaction.Error());
    }

    // The validated object index (and the hierarchy snapshot derived from it) describe this scene; a component edit that passed
    // the checks above keeps every invariant they validated (the stored-transform form is checked here), so they stay current
    // instead of revalidating the whole scene on the next read.
    const auto storage = CaptureMetadataFingerprint();
    const std::uint64_t revision = m_fileScene.GetEditRevision();
    bool indexSurvives = m_validatedIndex && m_validatedIndex->valid && m_validatedIndex->storage == storage &&
        m_validatedIndex->editRevision == revision && m_validatedIndex->validityEpoch == m_validityEpoch;

    for(std::size_t candidate = 0; indexSurvives && candidate < candidates.size(); ++candidate)
    {
        SceneObjectDocument stored = candidates[candidate].object;
        stored.transform = objects[candidates[candidate].objectIndex].transform;
        indexSurvives = ValidateSceneObjectComponents(stored, nullptr);
    }

    const bool hierarchySurvives = m_retainedHierarchy && m_retainedHierarchy->storage == storage &&
        m_retainedHierarchy->editRevision == revision && m_retainedHierarchy->validityEpoch == m_validityEpoch;

    // While the document still holds its objects (until the runtime releases them, 8k-3d), each edited object's position in it:
    // the document is patched after the registry. A component that cannot be move-constructed without allocating gets its
    // document slot now, so the commit only assigns; when the commit fails, the slots are released again.
    const bool patchDocument = !m_fileScene.ObjectsReleased();
    std::vector<std::size_t> documentIndex(objects.size(), 0);

    if(patchDocument)
    {
        const auto& documentObjects = m_fileScene.GetDocument().objects;

        for(std::size_t index = 0; index < objects.size(); ++index)
        {
            const auto found = std::ranges::find(documentObjects, objects[index].id, &SceneObjectDocument::id);

            if(found == documentObjects.end())
            {
                return fail("The edited object is absent from the scene document; edit rejected.");
            }

            documentIndex[index] = static_cast<std::size_t>(found - documentObjects.begin());
        }
    }

    std::vector<std::size_t> reserved;

    const auto releaseReserved = [&]() noexcept
    {
        if(!patchDocument)
        {
            return;
        }

        SceneDocument& document = m_fileScene.EditDocument();

        for(const std::size_t request : reserved)
        {
            SceneEcs::ReleaseDocumentComponent(document.objects[documentIndex[targets[request].objectIndex]], edits[request].replacement);
        }
    };

    for(std::size_t request = 0; patchDocument && request < edits.size(); ++request)
    {
        const std::size_t position = documentIndex[targets[request].objectIndex];

        if(!SceneEcs::NeedsDocumentReservation(m_fileScene.GetDocument().objects[position], edits[request].replacement))
        {
            continue;
        }

        try
        {
            reserved.reserve(edits.size());
            SceneEcs::ReserveDocumentComponent(m_fileScene.EditDocument().objects[position], edits[request].replacement);
            reserved.push_back(request);
        }
        catch(...)
        {
            releaseReserved();
            throw;
        }
    }

    // 5. Commit: nothing below allocates or throws.
    if(!m_ecsShadow->CommitEdit(transaction))
    {
        releaseReserved();
        return fail(std::string("The scene's entity registry refused the edit: ") + transaction.CommitFailure());
    }

    if(patchDocument)
    {
        SceneDocument& document = m_fileScene.EditDocument();

        for(std::size_t request = 0; request < edits.size(); ++request)
        {
            SceneEcs::MoveDocumentComponent(document.objects[documentIndex[targets[request].objectIndex]],
                std::move(documentValues[request]));
        }
    }
    else
    {
        m_fileScene.MarkEdited();
    }

    const std::uint64_t committedRevision = m_fileScene.GetEditRevision();

    if(indexSurvives)
    {
        m_validatedIndex->editRevision = committedRevision;
    }

    if(hierarchySurvives && indexSurvives)
    {
        m_retainedHierarchy->editRevision = committedRevision;
    }

    m_ecsShadow->AdoptStamp(CurrentEcsShadowStamp());

    // 6. The Debug check, while the document holds objects: each patched object equals its entity.
    if(patchDocument && SceneEcsShadow::CheckEnabled())
    {
        try
        {
            std::string error;

            for(const Target& target : targets)
            {
                if(!m_ecsShadow->CheckObject(m_fileScene.GetDocument(), documentIndex[target.objectIndex], error))
                {
                    m_ecsShadow->ReportEditMismatch(rules.operation, error);
                    break;
                }
            }
        }
        catch(...)
        {
            // The check is diagnostic; the edit is committed either way.
        }
    }

    return true;
}
