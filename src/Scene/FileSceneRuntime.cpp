#include "assets/CookedScene.h"
#include "Scene/LevelWarnings.h"
#include "Core/Log.h"
#include "Debug/StreamingTelemetry.h"
#include "Scene/SceneSerializer.h"
#include "Scene/FileSceneRuntime.h"
#include "Scene/SceneEcsComponents.h"

#include <cassert>
#include <cstdlib>

#include <cassert>

#include "Scene/SceneAssetResolver.h"
#include "Scene/FileSceneAssetCatalog.h"
#include "Scene/SceneDocumentAdapter.h"
#include "Scene/SceneExtraction.h"
#include "Scene/SceneOrderMove.h"
#include "Ecs/EditTransaction.h"

#include <utility>
#include <atomic>
#include <type_traits>
#include <algorithm>
#include <cmath>
#include <cctype>
#include <unordered_map>
#include <limits>
#include "assets/AssetID.h"
#include "Renderer/Mesh.h"

namespace
{
    std::atomic<std::uint64_t> nextRuntimeIdentity{1};
    static_assert(std::is_nothrow_move_assignable_v<SceneHierarchy::State>);
}

bool FileSceneRuntime::WarmAfterCommitEnabled()
{
    static const bool enabled = []
    {
        const char* value = std::getenv("ENGINE_LOAD_WARM_STEPS");
        return !value || *value != '0';
    }();
    return enabled;
}

bool FileSceneRuntime::WarmAfterCommit(std::size_t step)
{
    switch(step)
    {
    case 0:
        (void)GetSlotEntity(0);
        return true;
    case 1:
        (void)GetHierarchySnapshot(nullptr);
        return true;
    case 2:
        // Only the registry's extraction is a cache (the document fallback is counted as a fallback).
        if(m_ecsShadow && IsEcsRegistryCurrent())
        {
            (void)GetLiveDocument();
        }

        return true;
    default:
        return false;
    }
}

FileSceneRuntime::~FileSceneRuntime()
{
    // T-15: a large scene's documents took tens of ms to free on the frame that replaced it. They are plain data; the
    // members that own engine resources are destroyed here as before.
    if(!m_fileScene.ObjectsReleased())
    {
        SceneDocument objects;
        objects.objects = m_fileScene.TakeObjects();
        FreeSceneDocumentOnWorker(std::move(objects));
    }

    DropPreparedHierarchy();

    if(m_preparedMetadata)
    {
        FreeSceneDocumentOnWorker(std::move(m_preparedMetadata->document));
    }

    FreeSceneDocumentOnWorker(std::move(m_liveDocument));
    FreeSceneDocumentOnWorker(std::move(m_verificationDocument));

    // The registry (every entity's components) and the saved-bytes serialization (its result, and the objects it was given)
    // are plain data too. Nothing reads them from here on: no member's destructor uses them.
    static const bool workerFree = []
    {
        const char* value = std::getenv("ENGINE_SCENE_DOCUMENT_WORKER_FREE");
        return !value || *value != '0';
    }();

    if(workerFree && (m_ecsShadow || m_savedBytes))
    {
        struct Released
        {
            std::unique_ptr<SceneEcsShadow> shadow;
            std::optional<std::shared_future<std::optional<std::string>>> savedBytes;
        };
        auto released = std::make_shared<Released>(Released{std::move(m_ecsShadow), std::move(m_savedBytes)});
        m_savedBytes.reset();

        try
        {
            JobPool::Pool::Shared().Submit(JobPool::Priority::Background, 0,
                [released = std::move(released)](const JobPool::Context&) mutable { released.reset(); });
        }
        catch(...)
        {
            // Not handed off: freed here by the unwind.
        }
    }
}

FileSceneRuntime::FileSceneRuntime()
    : m_instanceIdentity(nextRuntimeIdentity.fetch_add(1, std::memory_order_relaxed))
{
    m_transformSystem = std::make_unique<SceneTransformSystem>(*this);

    // ECS phase 5: every per-object transform change goes through the registry's transform system.
    m_scene.SetTransformHook(m_transformSystem.get());
}

bool NormalizeSceneObjectName(std::string& name, std::string* errorMessage)
{
    const auto whitespace = [](unsigned char character) { return std::isspace(character) != 0; };
    const auto first = std::find_if_not(name.begin(), name.end(), whitespace);
    const auto last = std::find_if_not(name.rbegin(), name.rend(), whitespace).base();

    if(first >= last)
    {
        if(errorMessage)
        {
            *errorMessage = "Object name cannot be empty or whitespace-only.";
        }

        return false;
    }

    name = std::string(first, last);
    return true;
}

bool FileSceneRuntime::MoveObjectInOrder(const SceneObjectOrderIdentity& identity, const std::string& objectID,
    const std::string& expectedPredecessor, const std::string& newPredecessor, std::string* errorMessage)
{
    const EcsShadowScope ecsShadow(*this, "MoveObjectInOrder");
    const auto fail = [errorMessage](const char* message)
    {
        if(errorMessage)
        {
            *errorMessage = message;
        }

        return false;
    };

    if(!m_readOnlyReason.empty())
    {
        return ReadOnlyError(errorMessage);
    }

    if(HasPreparedScene() || m_materialAssignment || m_scene.HasPhysicsPresentation())
    {
        return fail("Reordering is blocked by pending scene preparation or material assignment.");
    }

    if(identity.sceneID != GetSceneSettings()->id || identity.runtimeIdentity != m_instanceIdentity ||
        identity.structureRevision != m_scene.GetStructureRevision())
    {
        return fail("Hierarchy reorder belongs to a stale scene runtime.");
    }

    if(objectID == newPredecessor)
    {
        return fail("An object cannot follow itself.");
    }

    if(!EnsureEcsRegistryCurrent("MoveObjectInOrder") || m_hierarchy.GetRevision() == 0)
    {
        return fail("Hierarchy reorder needs the scene's registry and hierarchy state.");
    }

    // Positions in document order: the hierarchy state's forest holds the authored ids in that order.
    const SceneHierarchy::Forest& forest = m_hierarchy.GetForest();
    const std::size_t count = forest.objectIDs.size();
    const auto indexOf = [&](const std::string& id) -> std::size_t
    {
        const auto found = std::find(forest.objectIDs.begin(), forest.objectIDs.end(), id);
        return static_cast<std::size_t>(found - forest.objectIDs.begin());
    };
    const std::size_t from = indexOf(objectID);
    const std::size_t anchor = newPredecessor.empty() ? count : indexOf(newPredecessor);

    if(count != AuthoredObjectCount() || from == count || (!newPredecessor.empty() && anchor == count) ||
        (from == 0 ? !expectedPredecessor.empty() : forest.objectIDs[from - 1] != expectedPredecessor))
    {
        return fail("Hierarchy order changed outside this command; scene state was preserved.");
    }

    // The moved object's index after the move: first, or right after its new predecessor (counted without the moved object).
    const std::size_t to = newPredecessor.empty() ? 0 : (anchor < from ? anchor + 1 : anchor);

    if(to == from)
    {
        return true;
    }

    // Its neighbours in the new order (the object after the anchor, skipping the moved object itself).
    SceneEcsShadow& shadow = *m_ecsShadow;
    const Ecs::Registry& registry = shadow.Registry();
    const auto keyOf = [&](const std::string& id) -> std::optional<std::uint64_t>
    {
        const Ecs::Entity entity = shadow.FindEntity(id);
        const SceneEcs::DocumentOrder* order = entity != Ecs::NullEntity ? registry.TryGet<SceneEcs::DocumentOrder>(entity) : nullptr;
        return order ? std::optional<std::uint64_t>(order->key) : std::nullopt;
    };
    std::size_t following = newPredecessor.empty() ? 0 : anchor + 1;

    if(following == from)
    {
        ++following;
    }

    const std::optional<std::uint64_t> previousKey = newPredecessor.empty() ? std::optional<std::uint64_t>(0) : keyOf(newPredecessor);
    const std::optional<std::uint64_t> nextKey = following < count ? keyOf(forest.objectIDs[following]) :
        std::optional<std::uint64_t>(previousKey ? *previousKey + 2 * SceneEcsShadow::DocumentOrderGap : 0);
    const Ecs::Entity moved = shadow.FindEntity(objectID);
    const bool inPlace = shadow.Levels().empty() && moved != Ecs::NullEntity && previousKey && nextKey && *nextKey > *previousKey + 1;

    if(!inPlace)
    {
        // A World, or no key gap left between the neighbours: the whole reorder (which renumbers the keys).
        ++m_wholeReorders;
        std::vector<std::string> expected(forest.objectIDs.begin(), forest.objectIDs.end());
        std::vector<std::string> replacement = expected;

        if(!SceneOrderMove::Move(replacement, objectID, newPredecessor))
        {
            return fail("Hierarchy reorder target no longer exists.");
        }

        return ReorderObjects(identity, expected, replacement, errorMessage);
    }

    // Everything fallible before the commit: the moved hierarchy state, the removed-position mask and the moved row.
    SceneHierarchy::State hierarchy = m_hierarchy;

    if(!hierarchy.MoveObject(from, to))
    {
        return fail("The hierarchy state cannot move the object.");
    }

    // The validated index (slot -> entity) and the retained Hierarchy rows are unchanged by a move but for their keys and the
    // rows' order: kept under the new keys when they described the scene before it (the Hierarchy panel moves a root's rows with
    // its subtree, and rebuilds for a moved child).
    const auto storageBefore = CaptureMetadataFingerprint();
    const bool indexWasCurrent = m_validatedIndex && m_validatedIndex->valid && m_validatedIndex->storage == storageBefore &&
        m_validatedIndex->editRevision == m_fileScene.GetEditRevision() && m_validatedIndex->validityEpoch == m_validityEpoch;
    const bool hierarchyWasCurrent = indexWasCurrent && RetainedHierarchyCurrent();
    // A moved Light changes the light table's order: the lighting snapshot and wireframes are rebuilt then.
    const bool movesLight = registry.Has<LightComponent>(moved);
    InPlaceStructureEdit edit;
    edit.fromStructureRevision = m_scene.GetStructureRevision();
    edit.toStructureRevision = m_scene.GetStructureRevision();
    edit.fromEditRevision = m_fileScene.GetEditRevision();

    // Commit: the registry key, the document (while it holds objects), the hierarchy state and revision, then the caches.
    shadow.SetDocumentOrder(moved, *previousKey + (*nextKey - *previousKey) / 2);

    if(m_fileScene.ObjectsReleased())
    {
        m_fileScene.MarkEdited();
    }
    else
    {
        auto& objects = m_fileScene.EditDocument().objects;

        if(from < to)
        {
            std::rotate(objects.begin() + static_cast<std::ptrdiff_t>(from), objects.begin() + static_cast<std::ptrdiff_t>(from) + 1,
                objects.begin() + static_cast<std::ptrdiff_t>(to) + 1);
        }
        else
        {
            std::rotate(objects.begin() + static_cast<std::ptrdiff_t>(to), objects.begin() + static_cast<std::ptrdiff_t>(from),
                objects.begin() + static_cast<std::ptrdiff_t>(from) + 1);
        }
    }

    m_hierarchy = std::move(hierarchy);

    // Sibling order changes the evaluation order the forest describes, never the edges, slots or worlds: the installed topology
    // (any parent-first order) stays and takes the new revision.
    if(m_scene.HasHierarchy())
    {
        m_scene.m_hierarchy.hierarchyRevision = m_hierarchy.GetRevision();
    }

    // The transform system's evaluation state stays (edges and slots are the same): it adopts the revision without a resync.
    if(m_transformSystem)
    {
        m_transformSystem->OnHierarchyReordered(m_scene);
    }

    shadow.AdoptStamp(CurrentEcsShadowStamp());
    InvalidateValidatedObjects();

    if(indexWasCurrent)
    {
        m_validatedIndex->storage = CaptureMetadataFingerprint();
        m_validatedIndex->editRevision = m_fileScene.GetEditRevision();
        m_validatedIndex->validityEpoch = m_validityEpoch;
    }
    else
    {
        m_validatedIndex.reset();
    }

    PatchRetainedHierarchyMove(hierarchyWasCurrent, from, to);

    if(movesLight)
    {
        m_lightingCache.reset();
        m_lastInPlaceStructureEdit = {};
    }
    else
    {
        // No Light moved: the lighting snapshot and the wireframes keep their order under the new document state.
        edit.toEditRevision = m_fileScene.GetEditRevision();
        m_lastInPlaceStructureEdit = std::move(edit);

        if(m_lightingCache)
        {
            m_lightingCache->storage = CaptureMetadataFingerprint();
            m_lightingCache->editRevision = m_fileScene.GetEditRevision();
            m_lightingCache->hierarchyRevision = m_scene.GetHierarchyRevision();
        }
    }

#ifndef NDEBUG
    // Debug compare: the moved forest equals a whole build of the registry's order.
    if(SceneEcsShadow::CheckEnabled())
    {
        SceneHierarchy::Forest built;
        std::string buildError;

        if(!SceneHierarchy::Build(BuildRegistrySkeleton(), built, &buildError) || !(built == m_hierarchy.GetForest()))
        {
            SceneEcsShadow::ReportFailure("MoveObjectInOrder", "the moved hierarchy forest differs from a whole build " + buildError);
        }
    }
#endif

    ++m_inPlaceReorders;
    return true;
}

bool FileSceneRuntime::ReorderObjects(const SceneObjectOrderIdentity& identity,
    const std::vector<std::string>& expectedOrder, const std::vector<std::string>& replacementOrder,
    std::string* errorMessage)
{
    const EcsShadowScope ecsShadow(*this, "ReorderObjects");

    if(!m_readOnlyReason.empty())
    {
        return ReadOnlyError(errorMessage);
    }

    const auto fail = [errorMessage](const char* message)
    {
        if(errorMessage)
        {
            *errorMessage = message;
        }

        return false;
    };

    if(HasPreparedScene() || m_materialAssignment || m_scene.HasPhysicsPresentation())
    {
        return fail("Reordering is blocked by pending scene preparation or material assignment.");
    }

    SceneHierarchySnapshot snapshot;

    if(!ValidateHierarchyAssociation(errorMessage) || !BuildHierarchySnapshot(snapshot, errorMessage))
    {
        return false;
    }

    if(identity.sceneID != GetSceneSettings()->id || identity.runtimeIdentity != m_instanceIdentity ||
        identity.structureRevision != m_scene.GetStructureRevision())
    {
        return fail("Hierarchy reorder belongs to a stale scene runtime.");
    }

    if(expectedOrder.size() != snapshot.entries.size() || replacementOrder.size() != expectedOrder.size())
    {
        return fail("Hierarchy reorder object count changed; scene state was preserved.");
    }

    std::unordered_map<std::string, size_t> indices;
    indices.reserve(expectedOrder.size());

    for(size_t index = 0; index < expectedOrder.size(); ++index)
    {
        if(expectedOrder[index] != snapshot.entries[index].objectID)
        {
            return fail("Hierarchy order changed outside this command; scene state was preserved.");
        }

        indices.emplace(expectedOrder[index], index);
    }

    // ECS phase 8 (8k-3c): the objects from the live document (registry extraction).
    const auto liveDocument = GetLiveDocument();
    const auto& objects = liveDocument->objects;
    std::vector<SceneObjectDocument> reordered;
    reordered.reserve(objects.size());
    std::vector<bool> visited(objects.size(), false);

    for(const auto& id : replacementOrder)
    {
        const auto found = indices.find(id);

        if(found == indices.end() || visited[found->second])
        {
            return fail("Hierarchy reorder must contain each persistent object ID exactly once.");
        }

        visited[found->second] = true;
        reordered.push_back(objects[found->second]);
    }

    if(expectedOrder == replacementOrder)
    {
        return true;
    }

    auto hierarchy = m_hierarchy;
    SceneHierarchyTopology topology;

    if(!hierarchy.Update(reordered, errorMessage) ||
        !BuildHierarchyTopology(hierarchy, reordered, topology, errorMessage))
    {
        return false;
    }

    // Sibling order changes the evaluation order and revision, never the edges or slots. The
    // install is the last fallible step; worlds are unchanged, so no history is touched.
    if(!m_scene.InstallHierarchy(std::move(topology), false, errorMessage))
    {
        return false;
    }

    // Hierarchy revision changes; runtime slots and Scene structure revision do not. 8g-3: the registry first (order keys), then
    // the document, which the registry adopts as current (no mirror pass).
    const bool registryFirst = ApplyTopologyToRegistry(reordered);
    if(m_fileScene.ObjectsReleased())
    {
        m_fileScene.MarkEdited();
    }
    else
    {
        m_fileScene.EditDocument().objects.swap(reordered);
    }
    m_hierarchy = std::move(hierarchy);
    AdoptTopologyDocument(registryFirst, "ReorderObjects");
    return true;
}

bool FileSceneRuntime::ApplyTopologyToRegistry(std::span<const SceneObjectDocument> objects) noexcept
{
    SceneEcsShadow* shadow = m_ecsShadow.get();

    if(!shadow || !IsEcsRegistryCurrent())
    {
        CountDocumentFallback("topology edit");
        return false;
    }

    try
    {
        std::string error;

        if(shadow->ApplyTopology(objects, error))
        {
            return true;
        }

        SceneEcsShadow::ReportFailure("topology edit", error);
    }
    catch(const std::exception& exception)
    {
        SceneEcsShadow::ReportFailure("topology edit", exception.what());
    }
    catch(...)
    {
        SceneEcsShadow::ReportFailure("topology edit", "unknown exception");
    }

    // The registry may be half written: the next mirror point rebuilds what differs.
    return false;
}

void FileSceneRuntime::AdoptTopologyDocument(bool registryFirst, const char* operation) noexcept
{
    if(!registryFirst || !m_ecsShadow)
    {
        return;
    }

    (void)operation;
    m_ecsShadow->AdoptStamp(CurrentEcsShadowStamp());
}

bool FileSceneRuntime::SetObjectCamera(const SceneObjectMetadata& selection,
    const std::optional<CameraComponent>& expected,
    const std::optional<CameraComponent>& replacement, std::string* errorMessage)
{
    const SceneCameraChange change{selection, expected, replacement};
    return SetObjectCameras({&change, 1}, errorMessage);
}

bool FileSceneRuntime::SetObjectCameras(std::span<const SceneCameraChange> changes, std::string* errorMessage)
{
    std::vector<ComponentEditRequest> edits;
    edits.reserve(changes.size());

    for(const SceneCameraChange& change : changes)
    {
        edits.push_back({&change.selection, change.selection.objectID, change.expected, change.replacement});
    }

    return EditObjectComponents(edits, RulesFor(std::optional<CameraComponent>()), errorMessage);
}

bool FileSceneRuntime::SetObjectLight(const SceneObjectMetadata& selection,
    const std::optional<LightComponent>& expected,
    const std::optional<LightComponent>& replacement, std::string* errorMessage)
{
    const ComponentEditRequest edit{&selection, selection.objectID, expected, replacement};
    return EditObjectComponents({&edit, 1}, RulesFor(edit.replacement), errorMessage);
}

bool FileSceneRuntime::SetObjectAirMotor(const SceneObjectMetadata& selection,
    const std::optional<AirMotorComponent>& expected,
    const std::optional<AirMotorComponent>& replacement, std::string* errorMessage)
{
    const ComponentEditRequest edit{&selection, selection.objectID, expected, replacement};
    return EditObjectComponents({&edit, 1}, RulesFor(edit.replacement), errorMessage);
}

bool FileSceneRuntime::SetObjectMistEmitter(const SceneObjectMetadata& selection,
    const std::optional<MistEmitterComponent>& expected,
    const std::optional<MistEmitterComponent>& replacement, std::string* errorMessage)
{
    const ComponentEditRequest edit{&selection, selection.objectID, expected, replacement};
    return EditObjectComponents({&edit, 1}, RulesFor(edit.replacement), errorMessage);
}

bool FileSceneRuntime::SetObjectStreaming(const SceneObjectMetadata& selection, const SceneEcs::ComponentValue& expected,
    const SceneEcs::ComponentValue& replacement, std::string* errorMessage)
{
    const ComponentEditRequest edit{&selection, selection.objectID, expected, replacement};
    return EditObjectComponents({&edit, 1}, RulesFor(edit.replacement), errorMessage);
}

bool FileSceneRuntime::SetObjectMatter(const SceneObjectMetadata& selection, const SceneEcs::ComponentValue& expected,
    const SceneEcs::ComponentValue& replacement, std::string* errorMessage)
{
    const ComponentEditRequest edit{&selection, selection.objectID, expected, replacement};
    return EditObjectComponents({&edit, 1}, RulesFor(edit.replacement), errorMessage);
}

bool FileSceneRuntime::SetObjectDecal(const SceneObjectMetadata& selection, const std::optional<DecalComponent>& expected,
    const std::optional<DecalComponent>& replacement, std::string* errorMessage)
{
    const ComponentEditRequest edit{&selection, selection.objectID, expected, replacement};
    return EditObjectComponents({&edit, 1}, RulesFor(edit.replacement), errorMessage);
}

bool FileSceneRuntime::SetObjectPostVolume(const SceneObjectMetadata& selection, const std::optional<PostVolumeComponent>& expected,
    const std::optional<PostVolumeComponent>& replacement, std::string* errorMessage)
{
    const ComponentEditRequest edit{&selection, selection.objectID, expected, replacement};
    return EditObjectComponents({&edit, 1}, RulesFor(edit.replacement), errorMessage);
}

bool FileSceneRuntime::SetObjectThreadSet(const SceneObjectMetadata& selection,
    const std::optional<ThreadSetComponent>& expected,
    const std::optional<ThreadSetComponent>& replacement, std::string* errorMessage)
{
    const ComponentEditRequest edit{&selection, selection.objectID, expected, replacement};
    return EditObjectComponents({&edit, 1}, RulesFor(edit.replacement), errorMessage);
}

bool FileSceneRuntime::SetObjectScript(const SceneObjectMetadata& selection,
    const std::optional<ScriptComponent>& expected,
    const std::optional<ScriptComponent>& replacement, std::string* errorMessage)
{
    const ComponentEditRequest edit{&selection, selection.objectID, expected, replacement};
    return EditObjectComponents({&edit, 1}, RulesFor(edit.replacement), errorMessage);
}

bool FileSceneRuntime::SetObjectAudio(const SceneObjectMetadata& selection, const AudioComponentState& expected,
    const AudioComponentState& replacement, std::string* errorMessage)
{
    const ComponentEditRequest edits[] = {
        {&selection, selection.objectID, expected.source, replacement.source},
        {&selection, selection.objectID, expected.listener, replacement.listener},
    };
    return EditObjectComponents(edits, RulesFor(edits[0].replacement), errorMessage);
}

// M4: gameplay reads these at Play, so no renderer, physics or audio state changes here.
bool FileSceneRuntime::SetObjectAcoustics(const SceneObjectMetadata& selection, const std::optional<AcousticSettings>& expected,
    const std::optional<AcousticSettings>& replacement, std::string* errorMessage)
{
    const ComponentEditRequest edit{&selection, selection.objectID, expected, replacement};
    return EditObjectComponents({&edit, 1}, RulesFor(edit.replacement), errorMessage);
}

bool FileSceneRuntime::SetObjectsVoxelSettings(const std::vector<VoxelSettingsChange>& changes, std::string* errorMessage)
{
    std::vector<ComponentEditRequest> edits;
    edits.reserve(changes.size());

    for(const VoxelSettingsChange& change : changes)
    {
        edits.push_back({nullptr, change.objectID, change.expected, change.replacement});
    }

    return EditObjectComponents(edits, RulesFor(std::optional<VoxelSettings>()), errorMessage);
}

bool FileSceneRuntime::SetSceneVoxelBake(const std::optional<VoxelBakeSettings>& expected, const std::optional<VoxelBakeSettings>& replacement,
    std::string* errorMessage)
{
    const EcsShadowScope ecsShadow(*this, "SetSceneVoxelBake");

    if(!m_readOnlyReason.empty())
    {
        return ReadOnlyError(errorMessage);
    }

    if(GetSceneSettings()->voxelBake != expected)
    {
        if(errorMessage)
        {
            *errorMessage = "The scene's voxel bake changed meanwhile; edit rejected.";
        }

        return false;
    }

    if(replacement && !ValidateVoxelBakeSettings(*replacement, errorMessage))
    {
        return false;
    }

    if(expected != replacement)
    {
        EditSceneSettings("SetSceneVoxelBake", [&](SceneDocument& header) { header.voxelBake = replacement; }, false);
    }

    return true;
}

// AIR.4F F4.5.1b: read by the Engine each frame for the air's request, so nothing else changes here.
bool FileSceneRuntime::SetSceneEnvironmentalHaze(const std::optional<EnvironmentalHazeSettings>& expected,
    const std::optional<EnvironmentalHazeSettings>& replacement, std::string* errorMessage)
{
    const EcsShadowScope ecsShadow(*this, "SetSceneEnvironmentalHaze");

    if(!m_readOnlyReason.empty())
    {
        return ReadOnlyError(errorMessage);
    }

    if(GetSceneSettings()->environmentalHaze != expected)
    {
        if(errorMessage)
        {
            *errorMessage = "The scene's environmental haze changed meanwhile; edit rejected.";
        }

        return false;
    }

    if(replacement && !ValidateEnvironmentalHazeSettings(*replacement, errorMessage))
    {
        return false;
    }

    if(expected != replacement)
    {
        EditSceneSettings("SetSceneEnvironmentalHaze", [&](SceneDocument& header) { header.environmentalHaze = replacement; }, false);
    }

    return true;
}

bool FileSceneRuntime::SetScenePostLook(const std::optional<PostLook>& expected, const std::optional<PostLook>& replacement,
    std::string* errorMessage)
{
    const EcsShadowScope ecsShadow(*this, "SetScenePostLook");

    if(!m_readOnlyReason.empty())
    {
        return ReadOnlyError(errorMessage);
    }

    if(GetSceneSettings()->postLook != expected)
    {
        if(errorMessage)
        {
            *errorMessage = "The scene's post-processing look changed meanwhile; edit rejected.";
        }

        return false;
    }

    if(replacement && !PostProcessSettings::ValidateLook(*replacement, errorMessage))
    {
        return false;
    }

    if(expected != replacement)
    {
        EditSceneSettings("SetScenePostLook", [&](SceneDocument& header) { header.postLook = replacement; }, false);
    }

    return true;
}

bool FileSceneRuntime::SetSceneSky(const SceneSky& expected, const SceneSky& replacement, std::string* errorMessage)
{
    const EcsShadowScope ecsShadow(*this, "SetSceneSky");

    if(!m_readOnlyReason.empty())
    {
        return ReadOnlyError(errorMessage);
    }

    const std::shared_ptr<const SceneDocument> settings = GetSceneSettings();

    if(settings->skyType != expected.type || settings->physicalSky != expected.physical)
    {
        if(errorMessage)
        {
            *errorMessage = "The scene's sky changed meanwhile; edit rejected.";
        }

        return false;
    }

    if(replacement.type && !IsValidSkyType(*replacement.type))
    {
        if(errorMessage)
        {
            *errorMessage = "Invalid scene sky type.";
        }

        return false;
    }

    if(replacement.physical && !ValidatePhysicalSkySettings(*replacement.physical, errorMessage))
    {
        return false;
    }

    if(!(expected == replacement))
    {
        EditSceneSettings("SetSceneSky", [&](SceneDocument& header)
            {
                header.skyType = replacement.type;
                header.physicalSky = replacement.physical;
            }, false);
    }

    return true;
}

bool FileSceneRuntime::SetSceneAirEnvironment(const std::optional<AirEnvironmentSettings>& expected,
    const std::optional<AirEnvironmentSettings>& replacement, std::string* errorMessage)
{
    const EcsShadowScope ecsShadow(*this, "SetSceneAirEnvironment");

    if(!m_readOnlyReason.empty())
    {
        return ReadOnlyError(errorMessage);
    }

    if(GetSceneSettings()->airEnvironment != expected)
    {
        if(errorMessage)
        {
            *errorMessage = "The scene's air environment changed meanwhile; edit rejected.";
        }

        return false;
    }

    if(replacement && !ValidateAirEnvironmentSettings(*replacement, errorMessage))
    {
        return false;
    }

    if(expected != replacement)
    {
        EditSceneSettings("SetSceneAirEnvironment", [&](SceneDocument& header) { header.airEnvironment = replacement; }, false);
    }

    return true;
}

bool FileSceneRuntime::SetSceneAirSimulation(const std::optional<AirSimulationSettings>& expected,
    const std::optional<AirSimulationSettings>& replacement, std::string* errorMessage)
{
    const EcsShadowScope ecsShadow(*this, "SetSceneAirSimulation");

    if(!m_readOnlyReason.empty())
    {
        return ReadOnlyError(errorMessage);
    }

    if(GetSceneSettings()->airSimulation != expected)
    {
        if(errorMessage)
        {
            *errorMessage = "The scene's AIR simulation settings changed meanwhile; edit rejected.";
        }

        return false;
    }

    if(replacement && !ValidateAirSimulationSettings(*replacement, errorMessage))
    {
        return false;
    }

    if(expected != replacement)
    {
        EditSceneSettings("SetSceneAirSimulation", [&](SceneDocument& header) { header.airSimulation = replacement; }, false);
    }

    return true;
}

bool FileSceneRuntime::SetSceneWeather(const std::optional<WeatherSettings>& expected, const std::optional<WeatherSettings>& replacement,
    std::string* errorMessage)
{
    const EcsShadowScope ecsShadow(*this, "SetSceneWeather");

    if(!m_readOnlyReason.empty())
    {
        return ReadOnlyError(errorMessage);
    }

    if(GetSceneSettings()->weather != expected)
    {
        if(errorMessage)
        {
            *errorMessage = "The scene's weather changed meanwhile; edit rejected.";
        }

        return false;
    }

    if(replacement && !ValidateWeatherSettings(*replacement, errorMessage))
    {
        return false;
    }

    if(expected != replacement)
    {
        EditSceneSettings("SetSceneWeather", [&](SceneDocument& header) { header.weather = replacement; }, false);
    }

    return true;
}

// AIR.4F F4.4.1: read by the Engine each frame to build the mist's render request, so nothing else changes here.
bool FileSceneRuntime::SetSceneMistRendering(const std::optional<MistRenderSettings>& expected,
    const std::optional<MistRenderSettings>& replacement, std::string* errorMessage)
{
    const EcsShadowScope ecsShadow(*this, "SetSceneMistRendering");

    if(!m_readOnlyReason.empty())
    {
        return ReadOnlyError(errorMessage);
    }

    if(GetSceneSettings()->mistRendering != expected)
    {
        if(errorMessage)
        {
            *errorMessage = "The scene's mist rendering settings changed meanwhile; edit rejected.";
        }

        return false;
    }

    if(replacement && !ValidateMistRenderSettings(*replacement))
    {
        if(errorMessage)
        {
            *errorMessage = "Mist rendering settings out of range.";
        }

        return false;
    }

    if(expected != replacement)
    {
        EditSceneSettings("SetSceneMistRendering", [&](SceneDocument& header) { header.mistRendering = replacement; }, false);
    }

    return true;
}

// M7: like acoustics, read at Play and by generation, so no renderer, physics or audio state changes here.
bool FileSceneRuntime::SetObjectProbeVolume(const SceneObjectMetadata& selection, const std::optional<ProbeVolumeComponent>& expected,
    const std::optional<ProbeVolumeComponent>& replacement, std::string* errorMessage)
{
    const ComponentEditRequest edit{&selection, selection.objectID, expected, replacement};
    return EditObjectComponents({&edit, 1}, RulesFor(edit.replacement), errorMessage);
}

bool FileSceneRuntime::SetObjectPhysics(const SceneObjectMetadata& selection,
    const std::optional<Physics::PhysicsComponent>& expected,
    const std::optional<Physics::PhysicsComponent>& replacement, std::string* errorMessage)
{
    const ComponentEditRequest edit{&selection, selection.objectID, expected, replacement};
    return EditObjectComponents({&edit, 1}, RulesFor(edit.replacement), errorMessage);
}

bool FileSceneRuntime::RenameObject(const SceneObjectMetadata& selection, std::string_view expectedName,
    std::string name, std::string* errorMessage, SceneObjectNamePolicy policy)
{
    const EcsShadowScope ecsShadow(*this, "RenameObject");

    if(!m_readOnlyReason.empty())
    {
        return ReadOnlyError(errorMessage);
    }

    const auto fail = [errorMessage](const char* message)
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

    if(HasPreparedScene() || m_materialAssignment)
    {
        return fail("Finish or cancel pending scene preparation and material assignment before renaming.");
    }

    if(policy == SceneObjectNamePolicy::TrimmedInput && !NormalizeSceneObjectName(name, errorMessage))
    {
        return false;
    }

    const auto current = GetObjectMetadata(selection.objectID, errorMessage);

    if(!current)
    {
        return false;
    }

    if(current->sceneID != selection.sceneID || current->runtimeIdentity != selection.runtimeIdentity ||
        current->structureRevision != selection.structureRevision || current->runtimeIndex != selection.runtimeIndex ||
        current->name != expectedName)
    {
        return fail("Rename target or expected name is stale; scene state was preserved.");
    }

    if(current->name == name)
    {
        return true;
    }

    return RenameOnRegistry(*current, std::move(name), errorMessage);
}

bool FileSceneRuntime::BuildHierarchySnapshot(
    SceneHierarchySnapshot& snapshot, std::string* errorMessage) const
{
    const auto retained = GetHierarchySnapshot(errorMessage);

    if(!retained)
    {
        return false;
    }

    snapshot = *retained;
    return true;
}

std::shared_ptr<const SceneHierarchySnapshot> FileSceneRuntime::GetHierarchySnapshot(std::string* errorMessage) const
{
    if(errorMessage)
    {
        errorMessage->clear();
    }

    if(!m_fileScene.HasDocument())
    {
        if(errorMessage)
        {
            *errorMessage = "No scene document is loaded.";
        }

        return nullptr;
    }

    // The validated index has already checked everything the hierarchy needs: the document, the mapping's counts and
    // revision, one unique runtime index per document object, and the asset bindings. It repeats that whole-scene validation
    // only when storage or content changed, and the snapshot is rebuilt from it under the same key.
    const ValidatedObjectIndex& index = CurrentValidatedIndex();
    const bool current = m_retainedHierarchy && m_retainedHierarchy->storage == index.storage &&
        m_retainedHierarchy->editRevision == index.editRevision && m_retainedHierarchy->validityEpoch == index.validityEpoch;

    if(!current)
    {
        RetainedHierarchy rebuilt{index.storage, index.editRevision, index.validityEpoch};

        if(!index.valid)
        {
            rebuilt.error = index.error;
        }
        else
        {
            // ECS phase 8 (8k-3d prep): the entries come from the registry only (document order, names, parents, slots).
            auto snapshot = std::make_shared<SceneHierarchySnapshot>();
            snapshot->sceneName = GetSceneSettings()->name;

            if(!BuildHierarchyEntriesFromRegistry(snapshot->entries))
            {
                CountDocumentFallback("hierarchy snapshot");
                const auto& document = m_fileScene.GetDocument();
                snapshot->entries.clear();
                snapshot->entries.reserve(document.objects.size());

                for(const auto& object : document.objects)
                {
                    snapshot->entries.push_back({object.id, object.name, m_objectMapping.idToRuntimeIndex.at(object.id), object.parentID});
                }
            }

            if(m_hierarchy.GetRevision() != 0 && m_hierarchy.GetForest().objectIDs.size() == snapshot->entries.size())
            {
                snapshot->forest = m_hierarchy.GetSharedForest();
            }

            rebuilt.patchable = std::move(snapshot);
            rebuilt.snapshot = rebuilt.patchable;
        }

        m_retainedHierarchy = std::move(rebuilt);
    }
#ifndef NDEBUG
    else
    {
        // Diagnostic verification mode (ENGINE_DIAG_METADATA_CROSSCHECK): every reuse must equal a snapshot built now.
        static const bool crossCheck = std::getenv("ENGINE_DIAG_METADATA_CROSSCHECK") != nullptr;

        if(crossCheck && m_retainedHierarchy->snapshot)
        {
            const auto& document = m_fileScene.GetDocument();
            const auto& entries = m_retainedHierarchy->snapshot->entries;
            bool same = m_retainedHierarchy->snapshot->sceneName == document.name && entries.size() == document.objects.size();

            for(std::size_t position = 0; same && position < entries.size(); ++position)
            {
                const auto& object = document.objects[position];
                same = entries[position].objectID == object.id && entries[position].name == object.name &&
                    entries[position].parentID == object.parentID &&
                    entries[position].runtimeIndex == m_objectMapping.idToRuntimeIndex.at(object.id);
            }

            assert(same && "FileSceneRuntime retained hierarchy snapshot is stale: a mutation bypassed its invalidation");
        }
    }
#endif

    if(!m_retainedHierarchy->snapshot && errorMessage)
    {
        *errorMessage = m_retainedHierarchy->error;
    }

    return m_retainedHierarchy->snapshot;
}

std::optional<SceneObjectMetadata> FileSceneRuntime::GetObjectMetadata(
    RenderObjectID runtimeIndex,
    std::string* errorMessage) const
{
    // S0.0 diagnostics: every lookup revalidates the whole committed scene.
    const StreamingTelemetry::Scope lookupTiming(StreamingTelemetry::Metric::ObjectMetadataNs,
        StreamingTelemetry::Metric::ObjectMetadataCalls);

    if(errorMessage)
    {
        errorMessage->clear();
    }

    Ecs::Entity selected = Ecs::NullEntity;

    if(!ValidateObjectMetadataState(runtimeIndex, selected, errorMessage))
    {
        return std::nullopt;
    }

    if(selected == Ecs::NullEntity)
    {
        if(errorMessage)
        {
            *errorMessage = "Selected runtime object has no document metadata.";
        }

        return std::nullopt;
    }

    // ECS phase 8 (8k-3a): the object's fields from its entity (the validation above checked the slot and its bindings).
    const auto& mapping = m_objectMapping;
    const std::optional<SceneObjectDocument> entity = ExtractAuthoredObject(selected);

    if(!entity)
    {
        if(errorMessage)
        {
            *errorMessage = "The selected entity cannot be read from the registry.";
        }

        return std::nullopt;
    }

    return SceneObjectMetadata{entity->name, entity->meshReference, entity->materialReference, entity->id,
        GetSceneSettings()->id, runtimeIndex, m_instanceIdentity, mapping.structureRevision, entity->materialSlotBindings,
        m_scene.GetSlots().GetBindingRevision(runtimeIndex)};
}

bool FileSceneRuntime::ValidateObjectMetadataState(std::optional<RenderObjectID> selectedIndex,
    Ecs::Entity& selected, std::string* errorMessage) const
{
    // S0.3: inside a matching validation pass the whole-scene result is already known; only the index is resolved.
    if(m_metadataPass && m_metadataPass->Matches(*this))
    {
        return m_metadataPass->Resolve(selectedIndex, selected, errorMessage);
    }

    // Revised S0.3: otherwise the persistent validated index, rebuilt (one full validation) only when storage or content changed.
    const ValidatedObjectIndex& index = CurrentValidatedIndex();
    selected = Ecs::NullEntity;

    if(!index.valid)
    {
        if(errorMessage)
        {
            *errorMessage = index.error;
        }

        return false;
    }

    if(selectedIndex && *selectedIndex >= index.byIndex.size())
    {
        if(errorMessage)
        {
            *errorMessage = "Selected runtime object index is out of range.";
        }

        return false;
    }

    if(selectedIndex)
    {
        selected = index.byIndex[*selectedIndex];
    }

    return true;
}

const FileSceneRuntime::ValidatedObjectIndex& FileSceneRuntime::CurrentValidatedIndex() const
{
    const auto storage = CaptureMetadataFingerprint();
    const std::uint64_t editRevision = m_fileScene.GetEditRevision();
    const bool current = m_validatedIndex && m_validatedIndex->storage == storage && m_validatedIndex->editRevision == editRevision &&
        m_validatedIndex->validityEpoch == m_validityEpoch;

#ifndef NDEBUG
    // Diagnostic verification mode (ENGINE_DIAG_METADATA_CROSSCHECK): every reuse is compared with a fresh full validation.
    static const bool crossCheck = std::getenv("ENGINE_DIAG_METADATA_CROSSCHECK") != nullptr;

    if(current && crossCheck)
    {
        std::vector<Ecs::Entity> fresh(m_scene.GetSlots().Count(), Ecs::NullEntity);
        Ecs::Entity unused = Ecs::NullEntity;
        std::string error;
        const bool valid = ValidateObjectMetadataStateFully(std::nullopt, unused, &error, &fresh);
        assert(valid == m_validatedIndex->valid && (!valid || fresh == m_validatedIndex->byIndex) &&
            "FileSceneRuntime validated object index is stale: a mutation bypassed its invalidation");
    }
#endif

    if(current)
    {
        return *m_validatedIndex;
    }

    ValidatedObjectIndex rebuilt;
    rebuilt.storage = storage;
    rebuilt.editRevision = editRevision;
    rebuilt.validityEpoch = m_validityEpoch;
    rebuilt.byIndex.assign(m_scene.GetSlots().Count(), Ecs::NullEntity);
    Ecs::Entity unused = Ecs::NullEntity;
    rebuilt.valid = ValidateObjectMetadataStateFully(std::nullopt, unused, &rebuilt.error, &rebuilt.byIndex);
    m_validatedIndex = std::move(rebuilt);
    return *m_validatedIndex;
}

FileSceneRuntime::AuthoredStamp FileSceneRuntime::GetAuthoredStamp() const
{
    const auto storage = CaptureMetadataFingerprint();
    AuthoredStamp stamp;
    stamp.runtimeIdentity = m_instanceIdentity;
    stamp.document = storage.document;
    stamp.documentObjects = storage.documentObjects;
    stamp.documentObjectCount = storage.documentObjectCount;
    stamp.editRevision = m_fileScene.GetEditRevision();
    stamp.sceneStructureRevision = storage.sceneStructureRevision;
    stamp.renderObjectCount = storage.renderObjectCount;
    stamp.mappingStructureRevision = storage.mappingStructureRevision;
    stamp.committedObjects = storage.committedObjects;
    stamp.archive = storage.archive;
    return stamp;
}

bool FileSceneRuntime::ValidateObjectMapping(std::string* errorMessage) const
{
    const auto& index = CurrentValidatedIndex();

    if(!index.valid)
    {
        if(errorMessage)
        {
            *errorMessage = index.error;
        }

        return false;
    }

    // ECS phase 6: every live slot has its object; a tombstoned or free slot has none. ECS phase 8 (8j): a runtime slot (a spawned
    // entity) has no authored object either.
    bool complete = index.byIndex.size() == m_scene.GetSlots().Count();

    for(std::size_t slot = 0; complete && slot < index.byIndex.size(); ++slot)
    {
        complete = (index.byIndex[slot] != Ecs::NullEntity) == (m_scene.IsSlotLive(slot) && !m_scene.IsRuntimeSlot(slot));
    }

    if(!complete)
    {
        if(errorMessage)
        {
            *errorMessage = "A runtime object has no document metadata.";
        }

        return false;
    }

    return true;
}

FileSceneRuntime::MetadataValidationPass::Fingerprint FileSceneRuntime::CaptureMetadataFingerprint() const
{
    MetadataValidationPass::Fingerprint fingerprint;

    if(m_fileScene.HasDocument())
    {
        const auto& document = m_fileScene.GetDocument();
        // ECS phase 8 (8k-3d): not the document's object storage, which is released (the edit revision covers its changes).
        fingerprint.document = &document;
    }

    fingerprint.sceneStructureRevision = m_scene.GetStructureRevision();
    fingerprint.renderObjectCount = m_scene.GetSlots().Count();
    fingerprint.mappingStructureRevision = m_objectMapping.structureRevision;
    fingerprint.committedObjects = m_scene.GetSlots().GetCommittedBindings().data();
    fingerprint.archive = m_archiveScene.get();
    return fingerprint;
}

FileSceneRuntime::MetadataValidationPass::MetadataValidationPass(const FileSceneRuntime& runtime)
    : m_runtime(runtime), m_previous(runtime.m_metadataPass), m_thread(std::this_thread::get_id())
{
    // Nested inside an equivalent pass: that pass already holds the validated result.
    if(m_previous && m_previous->Matches(runtime))
    {
        return;
    }

    // Revised S0.3: the pass starts from the persistent validated object index, which repeats the full validation only when
    // storage or content changed since it was last built. A pass opened on an unchanged scene therefore costs one copy of the
    // index, not one whole-scene validation.
    const ValidatedObjectIndex& index = runtime.CurrentValidatedIndex();
    m_owner = true;
    m_fingerprint = index.storage;
    m_editRevision = index.editRevision;
    m_validityEpoch = index.validityEpoch;
    m_valid = index.valid;
    m_error = index.error;
    m_byIndex = std::move(runtime.m_metadataPassEntities);
    m_byIndex = index.byIndex;
    runtime.m_metadataPass = this;
}

FileSceneRuntime::MetadataValidationPass::~MetadataValidationPass()
{
    if(!m_owner)
    {
        return;
    }

#ifndef NDEBUG
    // A pass must not span a mutation. A document edit or binding change under an unchanged structure is caught by its
    // revision. The diagnostic cross-check mode also repeats the full validation, which must still give the same result.
    if(Matches(m_runtime))
    {
        assert(m_runtime.GetFileScene().GetEditRevision() == m_editRevision && m_runtime.m_validityEpoch == m_validityEpoch &&
            "FileSceneRuntime::MetadataValidationPass spanned a scene mutation");
        static const bool crossCheck = std::getenv("ENGINE_DIAG_METADATA_CROSSCHECK") != nullptr;

        if(crossCheck)
        {
            Ecs::Entity unused = Ecs::NullEntity;
            std::string error;
            assert(m_runtime.ValidateObjectMetadataStateFully(std::nullopt, unused, &error) == m_valid &&
                "FileSceneRuntime::MetadataValidationPass spanned a scene mutation");
        }
    }
#endif

    m_runtime.m_metadataPass = m_previous;
    m_runtime.m_metadataPassEntities = std::move(m_byIndex);
}

bool FileSceneRuntime::MetadataValidationPass::Matches(const FileSceneRuntime& runtime) const
{
    const MetadataValidationPass& active = m_owner || !m_previous ? *this : *m_previous;
    return &runtime == &active.m_runtime && std::this_thread::get_id() == active.m_thread &&
        runtime.CaptureMetadataFingerprint() == active.m_fingerprint;
}

bool FileSceneRuntime::MetadataValidationPass::Resolve(std::optional<RenderObjectID> selectedIndex,
    Ecs::Entity& selected, std::string* errorMessage) const
{
    selected = Ecs::NullEntity;

    if(!m_valid)
    {
        if(errorMessage)
        {
            *errorMessage = m_error;
        }

        return false;
    }

    if(selectedIndex && *selectedIndex >= m_byIndex.size())
    {
        if(errorMessage)
        {
            *errorMessage = "Selected runtime object index is out of range.";
        }

        return false;
    }

    if(selectedIndex)
    {
        selected = m_byIndex[*selectedIndex];
    }

    return true;
}

bool FileSceneRuntime::ValidateObjectMetadataStateFully(std::optional<RenderObjectID> selectedIndex,
    Ecs::Entity& selected, std::string* errorMessage, std::vector<Ecs::Entity>* byIndex) const
{
    selected = Ecs::NullEntity;

    const auto fail = [errorMessage](const char* message)
    {
        if(errorMessage)
        {
            *errorMessage = message;
        }

        return false;
    };

    if(!m_fileScene.HasDocument())
    {
        return fail("No file-backed scene document is loaded.");
    }

    if(m_archiveScene && !SceneDocumentHeadersEqual(*GetSceneSettings(), m_archiveScene->metadata.document))
    {
        return fail("Immutable packaged scene metadata changed; reload the archive scene.");
    }

    const auto& objects = m_scene.GetSlots();
    const auto& mapping = m_objectMapping;

    if(!mapping.committed || mapping.structureRevision != m_scene.GetStructureRevision())
    {
        return fail("Scene object metadata mapping is stale or belongs to another scene.");
    }

    if(selectedIndex && *selectedIndex >= objects.size())
    {
        return fail("Selected runtime object index is out of range.");
    }

    // ECS phase 8 (8k-3c): the registry's authored entities against the committed mapping: one live slot per entity (deleted
    // objects' slots stay in place, tombstoned or free), each with the bindings it was committed with.
    // A document edited raw (verifiers; impossible once the runtime holds no object list) is mirrored first, as the document
    // validation used to see it.
    if(m_fileScene.HasDocument() && (!m_ecsShadow || !IsEcsRegistryCurrent()))
    {
        const_cast<FileSceneRuntime*>(this)->MirrorEcsShadow("metadata validation");
    }

    const SceneEcsShadow* shadow = m_ecsShadow.get();

    if(!shadow || !IsEcsRegistryCurrent())
    {
        return fail("The scene's registry is not current.");
    }

    const Ecs::Registry& registry = shadow->Registry();
    const std::size_t authored = shadow->AuthoredCount();

    if(authored != m_scene.GetAuthoredSlotCount() || mapping.idToRuntimeIndex.size() != authored ||
       m_scene.GetSlots().GetCommittedBindings().size() != objects.size() || m_scene.GetSlots().GetBindingRevisions().size() != objects.size())
    {
        return fail("Scene object metadata count does not match the committed mapping.");
    }

    std::vector<bool> visited(objects.size(), false);
    bool failed = false;
    const char* failure = nullptr;
    // Each runs no structural change: the mutable registry is only what Each requires.
    const_cast<Ecs::Registry&>(registry).Each<SceneEcs::EntityGuid>([&](Ecs::Entity entity, const SceneEcs::EntityGuid&)
    {
        if(failed)
        {
            return;
        }

        const auto found = mapping.idToRuntimeIndex.find(shadow->EntityRuntimeID(entity));

        if(found == mapping.idToRuntimeIndex.end() || found->second >= objects.size() || visited[found->second] ||
            !m_scene.IsSlotLive(found->second) || m_scene.IsRuntimeSlot(found->second))
        {
            failed = true;
            failure = "Scene document object has an invalid or ambiguous runtime mapping.";
            return;
        }

        const auto index = found->second;
        visited[index] = true;

        if(byIndex)
        {
            (*byIndex)[index] = entity;
        }

        SceneObjectDocument bindings;
        const SceneEcs::MeshRenderer* renderer = registry.TryGet<SceneEcs::MeshRenderer>(entity);
        bindings.meshReference = renderer ? renderer->meshReference : std::string();

        if(!MatchesCommittedSceneObjectBindings(bindings, objects.GetBinding(index), m_scene.GetSlots().GetCommittedBinding(index)))
        {
            failed = true;
            failure = "Runtime asset bindings no longer match the committed scene objects.";
            return;
        }

        if(selectedIndex && index == *selectedIndex)
        {
            selected = entity;
        }
    });

    return failed ? fail(failure) : true;
}

namespace
{
    bool AssignmentError(std::string* error, std::string_view message)
    {
        if(error)
        {
            *error = message;
        }

        return false;
    }

    bool SameFileState(const FileScene& left, const FileScene& right)
    {
        return left.HasDocument() == right.HasDocument() && left.IsDirty() == right.IsDirty() &&
            left.GetPath() == right.GetPath() && SceneDocumentsEqual(left.GetDocument(), right.GetDocument());
    }

    void ApplyFallbackMaterial(RenderSlotBinding& object, Material* material,
        const std::map<std::string, std::string>& explicitBindings) noexcept
    {
        object.material = material;

        for(auto& [slotID, effectiveMaterial] : object.slotMaterials)
        {
            if(!explicitBindings.contains(slotID))
            {
                effectiveMaterial = material;
            }
        }
    }

    bool MatchesSlotAssignment(const RenderSlotBinding& object, Mesh* mesh, Material* fallback,
        const std::map<std::string, Material*>& expectedSlots, const std::string& slotID)
    {
        if (object.mesh != mesh || object.material != fallback || object.slotMaterials != expectedSlots)
        {
            return false;
        }

        if (!mesh)
        {
            return true; // Pending slots are separately validated against catalog evidence.
        }

        const auto& slots = mesh->GetMetadata().materialSlots;
        return std::any_of(slots.begin(), slots.end(), [&](const auto& slot) { return slot.id == slotID; });
    }

}

std::optional<SceneObjectMetadata> FileSceneRuntime::GetObjectMetadata(
    std::string_view objectID, std::string* errorMessage) const
{
    const auto found = m_objectMapping.idToRuntimeIndex.find(std::string(objectID));

    if(found == m_objectMapping.idToRuntimeIndex.end())
    {
        AssignmentError(errorMessage, "Scene object persistent ID is not present in the current runtime mapping.");
        return std::nullopt;
    }

    return GetObjectMetadata(found->second, errorMessage);
}

std::optional<MaterialAssignmentToken> FileSceneRuntime::PrepareMaterialAssignment(
    const SceneObjectMetadata& selection, std::string materialReference, std::string* errorMessage)
{
    const EcsShadowScope ecsShadow(*this, "PrepareMaterialAssignment");

    if(IsLevelStreaming())
    {
        AssignmentError(errorMessage, "A Local Level is loading or unloading; wait until it has finished.");
        return std::nullopt;
    }

    if(!m_readOnlyReason.empty())
    {
        ReadOnlyError(errorMessage);
        return std::nullopt;
    }

    if(errorMessage)
    {
        errorMessage->clear();
    }

    if(m_materialAssignment || HasPreparedScene() || m_nextMaterialAssignment == 0)
    {
        AssignmentError(errorMessage, "Another scene preparation/assignment is pending, or transaction identities exhausted.");
        return std::nullopt;
    }

    const auto metadata = GetObjectMetadata(selection.runtimeIndex, errorMessage);

    if(!metadata || metadata->sceneID != selection.sceneID || metadata->objectID != selection.objectID ||
       metadata->runtimeIdentity != selection.runtimeIdentity || metadata->structureRevision != selection.structureRevision ||
       metadata->bindingRevision != selection.bindingRevision || metadata->meshReference != selection.meshReference ||
       metadata->materialReference != selection.materialReference || metadata->materialSlotBindings != selection.materialSlotBindings)
    {
        AssignmentError(errorMessage, "Material assignment selection is stale or belongs to another scene object.");
        return std::nullopt;
    }

    if(materialReference != "builtin:default" && !AssetID::ParseReference(materialReference))
    {
        AssignmentError(errorMessage, "Material assignment requires builtin:default or a canonical asset reference.");
        return std::nullopt;
    }

    MaterialAssignment prepared;
    prepared.selection = *metadata;
    prepared.previousMaterial = m_scene.GetSlots().GetMaterial(selection.runtimeIndex);
    prepared.original = m_fileScene;
    prepared.candidate = m_fileScene;

    if(!CaptureLiveDocument(prepared.liveBefore, errorMessage))
    {
        return std::nullopt;
    }

    const bool noOp = metadata->materialReference == materialReference ||
        (metadata->materialReference.empty() && materialReference == "builtin:default");

    for(const auto& object : prepared.liveBefore.objects)
    {
        if(object.id == metadata->objectID)
        {
            prepared.slotBindings = object.materialSlotBindings;
            break;
        }
    }

    if(!noOp)
    {
        SceneDocument candidate = prepared.liveBefore;

        for(auto& object : candidate.objects)
        {
            if(object.id == metadata->objectID)
            {
                object.materialReference = materialReference;
            }
        }

        if(!(ValidateSceneDocument(candidate, errorMessage) && ValidateCompositeCandidate(candidate, errorMessage)))
        {
            return std::nullopt;
        }

        if(prepared.candidate.ObjectsReleased())
        {
            prepared.candidate.MarkEdited();
            prepared.candidateLive = std::move(candidate);
        }
        else
        {
            prepared.candidate.EditDocument() = std::move(candidate);
        }
    }

    prepared.token = {m_instanceIdentity, m_nextMaterialAssignment++, noOp};
    m_materialAssignment = std::move(prepared);
    return m_materialAssignment->token;
}

std::optional<MaterialAssignmentToken> FileSceneRuntime::PrepareMaterialSlotAssignment(
    const SceneObjectMetadata& selection, std::string slotID, const std::optional<AssetID>& materialID,
    Material& effectiveMaterial, std::string* errorMessage, FileSceneAssetCatalog* catalog)
{
    const EcsShadowScope ecsShadow(*this, "PrepareMaterialSlotAssignment");

    if(IsLevelStreaming())
    {
        AssignmentError(errorMessage, "A Local Level is loading or unloading; wait until it has finished.");
        return std::nullopt;
    }

    if(errorMessage)
    {
        errorMessage->clear();
    }

    if(m_materialAssignment || HasPreparedScene() || m_nextMaterialAssignment == 0)
    {
        AssignmentError(errorMessage, "Another scene preparation/assignment is pending, or transaction identities exhausted.");
        return std::nullopt;
    }

    const auto metadata = GetObjectMetadata(selection.objectID, errorMessage);

    if(!metadata || metadata->runtimeIndex != selection.runtimeIndex || metadata->sceneID != selection.sceneID ||
        metadata->runtimeIdentity != selection.runtimeIdentity || metadata->structureRevision != selection.structureRevision ||
        metadata->meshReference != selection.meshReference || metadata->materialReference != selection.materialReference ||
        metadata->materialSlotBindings != selection.materialSlotBindings || metadata->bindingRevision != selection.bindingRevision)
    {
        AssignmentError(errorMessage, "Material slot assignment object, mesh, or bindings are stale.");
        return std::nullopt;
    }

    const auto& object = m_scene.GetSlots()[metadata->runtimeIndex];
    std::string validation;

    std::optional<MeshResidencyCandidate> pendingSource;

    if (!object.GetMesh())
    {
        Mesh* retained = catalog ? catalog->FindRetainedMesh(metadata->meshReference) : nullptr;

        if (!retained)
        {
            AssignmentError(errorMessage, "Material slots await verified mesh metadata; authored overrides are retained.");
            return std::nullopt;
        }

        pendingSource = catalog->DescribeMeshResidencyCandidate(metadata->meshReference, *retained, errorMessage);

        if (!pendingSource)
        {
            return std::nullopt;
        }
    }

    const Mesh* slotMesh = object.GetMesh() ? object.GetMesh() : pendingSource->mesh;

    if (!object.GetMaterial() || !ValidateMeshMetadata(slotMesh->GetMetadata(), slotMesh->GetIndexCount(), validation))
    {
        AssignmentError(errorMessage, "Material slot assignment requires verified mesh-slot metadata. " + validation);
        return std::nullopt;
    }

    const auto& slots = slotMesh->GetMetadata().materialSlots;
    const auto slotExists = [&](const std::string& id)
    {
        return std::any_of(slots.begin(), slots.end(), [&](const auto& slot) { return slot.id == id; });
    };

    if(!slotExists(slotID) || (object.GetMesh() && object.GetSlotMaterials().size() != slots.size()) ||
        (!object.GetMesh() && object.GetSlotMaterials().size() != metadata->materialSlotBindings.size()))
    {
        AssignmentError(errorMessage, "Unknown mesh slot or incomplete effective runtime material mapping: " + slotID);
        return std::nullopt;
    }

    for(const auto& slot : slots)
    {
        if (!object.GetMesh() && !metadata->materialSlotBindings.contains(slot.id))
        {
            continue;
        }

        const auto binding = object.GetSlotMaterials().find(slot.id);

        if(binding == object.GetSlotMaterials().end() || !binding->second)
        {
            AssignmentError(errorMessage, "A mesh slot has no resolved runtime material: " + slot.id);
            return std::nullopt;
        }
    }

    for(const auto& [id, reference] : metadata->materialSlotBindings)
    {
        if(!slotExists(id) || !AssetID::ParseReference(reference))
        {
            AssignmentError(errorMessage, "Existing material-slot bindings contain an unknown slot or invalid material reference.");
            return std::nullopt;
        }
    }

    if(!materialID && &effectiveMaterial != object.GetMaterial())
    {
        AssignmentError(errorMessage, "Clearing a slot override must restore the object's existing fallback material.");
        return std::nullopt;
    }

    const auto previousBinding = metadata->materialSlotBindings.find(slotID);
    const bool noOp = materialID ? previousBinding != metadata->materialSlotBindings.end() &&
        previousBinding->second == materialID->ToReference() : previousBinding == metadata->materialSlotBindings.end();

    if(noOp && &effectiveMaterial != object.GetSlotMaterial(slotID))
    {
        AssignmentError(errorMessage, "An unchanged slot binding must retain its existing runtime material.");
        return std::nullopt;
    }

    MaterialAssignment prepared;
    prepared.selection = *metadata;
    prepared.original = m_fileScene;
    prepared.candidate = m_fileScene;

    prepared.slotID = std::move(slotID);
    prepared.expectedMesh = object.GetMesh();
    prepared.previousMaterial = object.GetMaterial();
    prepared.stagedMaterial = &effectiveMaterial;

    prepared.originalSlots = object.GetSlotMaterials();
    prepared.stagedRuntimeSlots = object.GetSlotMaterials();
    if (object.GetMesh() || materialID)
    {
        prepared.stagedRuntimeSlots.insert_or_assign(*prepared.slotID, &effectiveMaterial);
    }
    else
    {
        prepared.stagedRuntimeSlots.erase(*prepared.slotID);
    }

    prepared.stagedCommittedSlots = prepared.stagedRuntimeSlots;
    prepared.expectedAppliedSlots = prepared.stagedRuntimeSlots;
    prepared.pendingSlotSource = std::move(pendingSource);
    prepared.pendingSlotCatalog = catalog;

    if(!CaptureLiveDocument(prepared.liveBefore, errorMessage))
    {
        return std::nullopt;
    }

    if(!noOp)
    {
        SceneDocument candidate = prepared.liveBefore;
        const auto target = std::find_if(candidate.objects.begin(), candidate.objects.end(),
            [&](const auto& entry) { return entry.id == metadata->objectID; });

        if(target == candidate.objects.end())
        {
            AssignmentError(errorMessage, "Persistent object ID disappeared during material-slot preparation.");
            return std::nullopt;
        }

        if(materialID)
        {
            target->materialSlotBindings[*prepared.slotID] = materialID->ToReference();
        }
        else
        {
            target->materialSlotBindings.erase(*prepared.slotID);
        }

        if(!(ValidateSceneDocument(candidate, errorMessage) && ValidateCompositeCandidate(candidate, errorMessage)))
        {
            return std::nullopt;
        }

        if(prepared.candidate.ObjectsReleased())
        {
            prepared.candidate.MarkEdited();
            prepared.candidateLive = std::move(candidate);
        }
        else
        {
            prepared.candidate.EditDocument() = std::move(candidate);
        }
    }

    prepared.token = {m_instanceIdentity, m_nextMaterialAssignment++, noOp};
    // Optional construction may allocate map sentinels. Failure leaves the optional
    // disengaged and the published scene untouched; Engine reports preparation failure.
    m_materialAssignment = std::move(prepared);
    return m_materialAssignment->token;
}

Material* FileSceneRuntime::GetPreparedMaterialAssignmentMaterial(const MaterialAssignmentToken& token) const noexcept
{
    return m_materialAssignment && m_materialAssignment->token == token ? m_materialAssignment->stagedMaterial : nullptr;
}

bool FileSceneRuntime::CommitMaterialAssignment(
    const MaterialAssignmentToken& token, Material& retainedSceneMaterial, std::string* errorMessage)
{
    const EcsShadowScope ecsShadow(*this, "CommitMaterialAssignment");

    InvalidateValidatedObjects(); // Revised S0.3: runtime bindings or the document may change here.

    if (m_scene.HasPhysicsPresentation())
        return AssignmentError(errorMessage, "Clear physics presentation before legacy material assignment; use coordinated publication to retain overrides.");
    if(errorMessage)
    {
        errorMessage->clear();
    }

    if(!m_materialAssignment || m_materialAssignment->token != token || m_materialAssignment->applied)
    {
        return AssignmentError(errorMessage, "Material assignment token is invalid or already applied.");
    }

    auto& assignment = *m_materialAssignment;
    const auto metadata = GetObjectMetadata(assignment.selection.runtimeIndex, errorMessage);
    SceneDocument live;

    if(!metadata || metadata->runtimeIdentity != token.runtimeIdentity || metadata->sceneID != assignment.selection.sceneID ||
       metadata->objectID != assignment.selection.objectID || metadata->structureRevision != assignment.selection.structureRevision ||
       metadata->bindingRevision != assignment.selection.bindingRevision ||
       !SameFileState(m_fileScene, assignment.original) ||
       !CaptureLiveDocument(live, errorMessage) ||
       !SceneDocumentsEqual(live, assignment.liveBefore))
    {
        return AssignmentError(errorMessage, "Scene/document/live state changed after material assignment preparation.");
    }

    const auto index = assignment.selection.runtimeIndex;

    if(assignment.slotID && (metadata->meshReference != assignment.selection.meshReference ||
        &retainedSceneMaterial != assignment.stagedMaterial ||
        !MatchesSlotAssignment(m_scene.GetSlots().GetBinding(index), assignment.expectedMesh, assignment.previousMaterial,
            assignment.originalSlots, *assignment.slotID)))
    {
        return AssignmentError(errorMessage, "Prepared material slot, mesh identity, or retained material changed before commit.");
    }

    std::optional<MeshResidencySourceLock> slotSource;

    if (assignment.pendingSlotSource)
    {
        if (!assignment.pendingSlotCatalog)
        {
            return AssignmentError(errorMessage, "Pending slot metadata catalog lifetime is unavailable.");
        }

        slotSource.emplace(assignment.pendingSlotCatalog->ValidateMeshResidencyCandidate(
            *assignment.pendingSlotSource, metadata->meshReference, errorMessage));

        if (!*slotSource)
        {
            return false;
        }
    }

    if(token.noOp)
    {
        Material* expected = assignment.slotID ? assignment.stagedMaterial : assignment.previousMaterial;

        if(&retainedSceneMaterial != expected)
        {
            return AssignmentError(errorMessage, "A no-op assignment cannot replace the runtime material.");
        }
    }
    else
    {
        // Reserve an epoch for this edit and a possible rollback (ABA protection).
        if(m_scene.GetSlots().GetBindingRevision(index) > (std::numeric_limits<std::uint64_t>::max)() - 2)
        {
            return AssignmentError(errorMessage, "Object binding revision identities are exhausted.");
        }

        // Complete fallible copies before publication. FileScene moves preserve exact dirty/path state. ECS phase 8 (8k-3c): the
        // object's MeshRenderer is staged for the registry here too (it may allocate) and committed after the document.
        FileScene candidate = assignment.candidate;
        Ecs::EditTransaction registryEdit;
        bool registryFirst = false;
        {
            const auto& objects = assignment.CandidateDocument().objects;
            const auto assigned = std::ranges::find(objects, assignment.selection.objectID, &SceneObjectDocument::id);
            registryFirst = assigned != objects.end() && PrepareMeshRendererWrite(assigned->id, assigned->materialReference,
                assigned->materialSlotBindings, registryEdit);
        }
        static_assert(std::is_nothrow_move_assignable_v<FileScene>);
        m_fileScene = std::move(candidate);
        CommitMeshRendererWrite(registryFirst, registryEdit, "CommitMaterialAssignment");

        if(assignment.slotID)
        {
            // Both maps were allocated during preparation. Swaps publish without allocation
            // and retain the exact original maps for a nonallocating checked rollback.
            static_assert(std::is_nothrow_swappable_v<std::map<std::string, Material*>>);
            m_scene.SwapSlotMaterials(index, assignment.stagedRuntimeSlots);
            m_scene.MutableCommittedBinding(index).slotMaterials.swap(assignment.stagedCommittedSlots);
        }
        else
        {
            m_scene.EditSlotBinding(index, [&](RenderSlotBinding& binding)
            {
                ApplyFallbackMaterial(binding, &retainedSceneMaterial, assignment.slotBindings);
            });
            ApplyFallbackMaterial(m_scene.MutableCommittedBinding(index), &retainedSceneMaterial, assignment.slotBindings);
        }

        ++m_scene.MutableBindingRevision(index);
    }

    assignment.appliedMaterial = &retainedSceneMaterial;
    assignment.applied = true;
    return true;
}

bool FileSceneRuntime::RollbackMaterialAssignment(const MaterialAssignmentToken& token, std::string* errorMessage)
{
    const EcsShadowScope ecsShadow(*this, "RollbackMaterialAssignment");

    InvalidateValidatedObjects(); // Revised S0.3: runtime bindings or the document may change here.

    if(errorMessage)
    {
        errorMessage->clear();
    }

    if(!m_materialAssignment || m_materialAssignment->token != token || !m_materialAssignment->applied)
    {
        return AssignmentError(errorMessage, "Rollback requires the exact applied material assignment.");
    }

    auto& assignment = *m_materialAssignment;
    const auto metadata = GetObjectMetadata(assignment.selection.runtimeIndex, errorMessage);
    SceneDocument live;
    const auto& expectedLive = token.noOp ? assignment.liveBefore : assignment.CandidateDocument();

    if(!metadata || metadata->runtimeIdentity != token.runtimeIdentity || metadata->sceneID != assignment.selection.sceneID ||
       metadata->objectID != assignment.selection.objectID || metadata->structureRevision != assignment.selection.structureRevision ||
       m_scene.GetSlots().GetMaterial(assignment.selection.runtimeIndex) !=
           (assignment.slotID ? assignment.previousMaterial : assignment.appliedMaterial) ||
       !SameFileState(m_fileScene, assignment.candidate) ||
       !CaptureLiveDocument(live, errorMessage) ||
       !SceneDocumentsEqual(live, expectedLive))
    {
        return AssignmentError(errorMessage, "Rollback rejected: scene/document/live state changed after assignment.");
    }

    const auto index = assignment.selection.runtimeIndex;

    if(assignment.slotID && (metadata->meshReference != assignment.selection.meshReference ||
        !MatchesSlotAssignment(m_scene.GetSlots().GetBinding(index), assignment.expectedMesh, assignment.previousMaterial,
            token.noOp ? assignment.originalSlots : assignment.expectedAppliedSlots, *assignment.slotID)))
    {
        return AssignmentError(errorMessage, "Rollback rejected: mesh or complete runtime slot mapping changed after assignment.");
    }

    if(!token.noOp && m_scene.GetSlots().GetBindingRevision(index) == (std::numeric_limits<std::uint64_t>::max)())
    {
        return AssignmentError(errorMessage, "Object binding revision identities are exhausted before rollback.");
    }

    // ECS phase 8 (8k-3c): the registry's MeshRenderer goes back with the document.
    Ecs::EditTransaction registryEdit;
    bool registryFirst = false;
    {
        const auto& objects = assignment.OriginalObjects();
        const auto restored = std::ranges::find(objects, assignment.selection.objectID, &SceneObjectDocument::id);
        registryFirst = restored != objects.end() && PrepareMeshRendererWrite(restored->id, restored->materialReference,
            restored->materialSlotBindings, registryEdit);
    }

    m_fileScene = std::move(assignment.original);
    CommitMeshRendererWrite(registryFirst, registryEdit, "RollbackMaterialAssignment");

    if(assignment.slotID)
    {
        m_scene.SwapSlotMaterials(index, assignment.stagedRuntimeSlots);
        m_scene.MutableCommittedBinding(index).slotMaterials.swap(assignment.stagedCommittedSlots);
    }
    else
    {
        m_scene.EditSlotBinding(index, [&](RenderSlotBinding& binding)
        {
            ApplyFallbackMaterial(binding, assignment.previousMaterial, assignment.slotBindings);
        });
        ApplyFallbackMaterial(m_scene.MutableCommittedBinding(index), assignment.previousMaterial, assignment.slotBindings);
    }

    if(!token.noOp)
    {
        ++m_scene.MutableBindingRevision(index);
    }

    m_materialAssignment.reset();
    return true;
}

bool FileSceneRuntime::FinishMaterialAssignment(const MaterialAssignmentToken& token, std::string* errorMessage)
{
    const EcsShadowScope ecsShadow(*this, "FinishMaterialAssignment");

    InvalidateValidatedObjects(); // Revised S0.3: runtime bindings or the document may change here.

    if(errorMessage)
    {
        errorMessage->clear();
    }

    if(!m_materialAssignment || m_materialAssignment->token != token || !m_materialAssignment->applied)
    {
        return AssignmentError(errorMessage, "Finishing requires the exact applied assignment; use Cancel before commit.");
    }

    const auto& selection = m_materialAssignment->selection;
    const auto metadata = GetObjectMetadata(selection.runtimeIndex, errorMessage);

    if(!metadata || metadata->runtimeIdentity != selection.runtimeIdentity ||
       metadata->structureRevision != selection.structureRevision || metadata->sceneID != selection.sceneID ||
       metadata->objectID != selection.objectID)
    {
        return AssignmentError(errorMessage, "Cannot finish an assignment after unexpected scene identity/structure changes.");
    }

    const auto& assignment = *m_materialAssignment;

    if(assignment.slotID && (metadata->meshReference != selection.meshReference ||
        !SameFileState(m_fileScene, assignment.candidate) ||
        !MatchesSlotAssignment(m_scene.GetSlots().GetBinding(selection.runtimeIndex), assignment.expectedMesh,
            assignment.previousMaterial, token.noOp ? assignment.originalSlots : assignment.expectedAppliedSlots, *assignment.slotID)))
    {
        return AssignmentError(errorMessage, "Cannot finish after the committed document, mesh, or slot mapping changed.");
    }

    m_materialAssignment.reset();
    return true;
}

bool FileSceneRuntime::CancelMaterialAssignment(const MaterialAssignmentToken& token, std::string* errorMessage)
{
    const EcsShadowScope ecsShadow(*this, "CancelMaterialAssignment");

    InvalidateValidatedObjects(); // Revised S0.3: runtime bindings or the document may change here.

    if(errorMessage)
    {
        errorMessage->clear();
    }

    if(!m_materialAssignment || m_materialAssignment->token != token || m_materialAssignment->applied)
    {
        return AssignmentError(errorMessage, "Cancel requires the exact uncommitted assignment; use checked rollback after commit.");
    }

    m_materialAssignment.reset();
    return true;
}

bool FileSceneRuntime::Prepare(
    SceneAssetResolver& resolver,
    std::string* errorMessage)
{
    const EcsShadowScope ecsShadow(*this, "Prepare");

    if(m_materialAssignment)
    {
        return AssignmentError(errorMessage, "Finish/cancel/rollback the material assignment before scene lifecycle operations.");
    }

    // ECS phase 9 (9e-7): a Local Level commits in batches; its partial state is not a scene to prepare from.
    if(IsLevelStreaming())
    {
        return AssignmentError(errorMessage, "A Local Level is loading or unloading; wait until it has finished.");
    }

    if (!m_fileScene.HasDocument())
    {
        if (errorMessage)
        {
            *errorMessage = "No file-backed scene document is loaded.";
        }

        return false;
    }

    PreparedScene prepared;

    if(!RestoreDocumentObjects("Prepare", errorMessage))
    {
        return false;
    }

    if (!PrepareScene(
            m_fileScene.GetDocument(),
            resolver,
            prepared,
            errorMessage))
    {
        return false;
    }

    m_preparedMetadata.reset();
    CancelMeshResidency();
    m_preparedScene = std::move(prepared);
    return true;
}

bool FileSceneRuntime::Commit(std::string* errorMessage)
{
    const EcsShadowScope ecsShadow(*this, "Commit");

    InvalidateValidatedObjects(); // Revised S0.3: runtime bindings or the document may change here.

    if(m_materialAssignment)
    {
        return AssignmentError(errorMessage, "Finish/cancel/rollback the material assignment before scene lifecycle operations.");
    }

    if (!m_preparedScene)
    {
        if (errorMessage)
        {
            *errorMessage = "No prepared scene is available.";
        }

        return false;
    }

    if(!RestoreDocumentObjects("Commit", errorMessage))
    {
        return false;
    }

    // Raw document edits may occur after preparation. Recheck authored components,
    // including scene-wide Main uniqueness, before publishing any runtime objects.
    if(!ValidateSceneDocument(m_fileScene.GetDocument(), errorMessage))
    {
        return false;
    }

    // The validated forest becomes the committed topology in the same replacement.
    auto hierarchy = m_hierarchy;
    SceneHierarchyTopology topology;
    std::vector<std::string_view> slotIDs;
    slotIDs.reserve(m_preparedScene->objects.size());

    for(const auto& object : m_preparedScene->objects)
    {
        slotIDs.push_back(object.id);
    }

    if(!PrepareCommitHierarchy(hierarchy, m_fileScene.GetDocument().objects, slotIDs, topology, errorMessage))
    {
        return false;
    }

    if (!CommitPreparedScene(
            *m_preparedScene,
            m_scene,
            m_viewSettings,
            m_objectMapping,
            errorMessage,
            std::move(topology)))
    {
        return false;
    }

    m_hierarchy = std::move(hierarchy);
    DiscardPreparedScene();
    // ECS phase 9 (9h-7): the commit cleared the render mask; hidden levels hide their new slots again.
    ApplyLevelRenderMask();
    return true;
}

bool FileSceneRuntime::LoadArchive(std::shared_ptr<const CookedScene::ArchiveScene> source, std::string* error)
{
    const EcsShadowScope ecsShadow(*this, "LoadArchive");

    InvalidateValidatedObjects(); // Revised S0.3: runtime bindings or the document may change here.

    if(m_objectMapping.committed || m_materialAssignment || !source || !source->ValidateReferences(error))
        return AssignmentError(error,"Archive load requires an inactive runtime and a validated source.");
    if(!m_fileScene.LoadDocument(source->metadata.document,error)) return false;
    DiscardPreparedScene();
    m_objectMapping = {};
    m_hierarchy.Reset();
    m_archiveScene = std::move(source);
    return true;
}

bool FileSceneRuntime::PrepareMetadata(FileSceneAssetCatalog& catalog, std::string* error)
{
    const EcsShadowScope ecsShadow(*this, "PrepareMetadata");

    if(m_materialAssignment || !m_fileScene.HasDocument())
    {
        return AssignmentError(error, "Metadata preparation requires an open document without a material assignment.");
    }

    PreparedMetadataScene prepared;

    if(!RestoreDocumentObjects("PrepareMetadata", error))
    {
        return false;
    }

    if(!PrepareSceneMetadata(m_fileScene.GetDocument(), catalog, prepared, error))
    {
        return false;
    }

    m_preparedScene.reset();
    CancelMeshResidency();
    DropPreparedHierarchy();
    m_preparedMetadata = std::move(prepared);
    StartPreparedHierarchy();
    return true;
}

void FileSceneRuntime::StartPreparedHierarchy()
{
    static const bool enabled = []
    {
        const char* value = std::getenv("ENGINE_HIERARCHY_PREPARE_WORKER");
        return !value || *value != '0';
    }();

    DropPreparedHierarchy();

    if(!enabled || !m_preparedMetadata)
    {
        return;
    }

    try
    {
        auto prepared = std::make_shared<PreparedCommitHierarchy>();
        prepared->base = m_hierarchy;
        prepared->state = m_hierarchy;
        const std::vector<SceneObjectDocument>* objects = &m_preparedMetadata->document.objects;
        m_preparedHierarchyJob = JobPool::Pool::Shared().Submit(JobPool::Priority::Load, 0,
            [prepared, objects](const JobPool::Context&)
            {
                std::vector<std::string_view> slotIDs;
                slotIDs.reserve(objects->size());

                for(const auto& object : *objects)
                {
                    slotIDs.push_back(object.id);
                }

                prepared->succeeded = PrepareCommitHierarchy(prepared->state, *objects, slotIDs, prepared->topology,
                    &prepared->error);
            });
        m_preparedHierarchy = std::move(prepared);
    }
    catch(...)
    {
        DropPreparedHierarchy();
    }
}

void FileSceneRuntime::DropPreparedHierarchy() noexcept
{
    if(m_preparedHierarchyJob.Valid())
    {
        try
        {
            m_preparedHierarchyJob.Cancel();
            m_preparedHierarchyJob.Wait();
        }
        catch(...)
        {
        }
    }

    m_preparedHierarchyJob = {};
    m_preparedHierarchy.reset();
}

bool FileSceneRuntime::CommitMetadata(FileSceneAssetCatalog& catalog, std::string* error)
{
    const EcsShadowScope ecsShadow(*this, "CommitMetadata");

    InvalidateValidatedObjects(); // Revised S0.3: runtime bindings or the document may change here.

    if(m_materialAssignment || !m_preparedMetadata || !m_fileScene.HasDocument())
    {
        return AssignmentError(error, "Metadata commit requires a prepared metadata scene without a material assignment.");
    }

    if(!RestoreDocumentObjects("CommitMetadata", error))
    {
        return false;
    }

    if(!SceneDocumentsEqual(m_fileScene.GetDocument(), m_preparedMetadata->document))
    {
        return AssignmentError(error, "Authored document changed after metadata preparation.");
    }

    // Resolve/validate current registry and containment again before any scene
    // mutation. A changed material borrow cannot silently replace the prepared one.
    PreparedMetadataScene verified;

    if(!PrepareSceneMetadata(m_fileScene.GetDocument(), catalog, verified, error))
    {
        return false;
    }

    for(size_t index = 0; index < verified.objects.size(); ++index)
    {
        if(!MatchesCommittedSceneObjectBindings(verified.document.objects[index],
            verified.objects[index].renderObject.GetBinding(), m_preparedMetadata->objects[index].renderObject.GetBinding()))
        {
            return AssignmentError(error, "Prepared metadata material bindings changed before commit.");
        }
    }

    // Archive and loose metadata commits install the same validated forest atomically.
    SceneHierarchy::State hierarchy;
    SceneHierarchyTopology topology;
    bool hierarchyPrepared = false;

    // T-15: the worker's build, when it started from this hierarchy and its slots are these objects (its document equals
    // this one: checked above).
    if(m_preparedHierarchy)
    {
        m_preparedHierarchyJob.Wait();
        PreparedCommitHierarchy& prepared = *m_preparedHierarchy;
        const auto& preparedObjects = m_preparedMetadata->document.objects;
        bool usable = m_preparedHierarchyJob.GetState() == JobPool::State::Succeeded &&
            prepared.base.GetRevision() == m_hierarchy.GetRevision() &&
            prepared.base.GetSharedForest() == m_hierarchy.GetSharedForest() &&
            preparedObjects.size() == verified.objects.size();

        for(std::size_t index = 0; usable && index < verified.objects.size(); ++index)
        {
            usable = verified.objects[index].id == preparedObjects[index].id;
        }

        if(usable)
        {
            if(!prepared.succeeded)
            {
                if(error)
                {
                    *error = prepared.error;
                }

                return false;
            }

            hierarchy = std::move(prepared.state);
            topology = std::move(prepared.topology);
            hierarchyPrepared = true;
        }
    }

    if(!hierarchyPrepared)
    {
        hierarchy = m_hierarchy;
        std::vector<std::string_view> slotIDs;
        slotIDs.reserve(verified.objects.size());

        for(const auto& object : verified.objects)
        {
            slotIDs.push_back(object.id);
        }

        if(!PrepareCommitHierarchy(hierarchy, verified.document.objects, slotIDs, topology, error))
        {
            return false;
        }
    }

    // T-15: PrepareSceneMetadata above validated this document (it copied it into `verified` after its validation), so the
    // commit does not validate it again. ENGINE_SCENE_COPY_TRIM=0: validated twice, as before.
    static const bool validatedOnce = []
    {
        const char* value = std::getenv("ENGINE_SCENE_COPY_TRIM");
        return !value || *value != '0';
    }();

    if(!CommitPreparedMetadataScene(verified, m_scene, m_viewSettings, m_objectMapping, error, std::move(topology), validatedOnce))
    {
        return false;
    }

    m_hierarchy = std::move(hierarchy);
    DiscardPreparedScene();
    // ECS phase 9 (9h-7): the commit cleared the render mask; hidden levels hide their new slots again.
    ApplyLevelRenderMask();
    // T-15: the verified copy of the document is no longer needed (freed on a worker).
    FreeSceneDocumentOnWorker(std::move(verified.document));
    FreeResolvedObjectsOnWorker(std::move(verified.objects));
    return true;
}

bool FileSceneRuntime::New(
    std::string sceneID,
    std::string sceneName)
{
    const EcsShadowScope ecsShadow(*this, "New");

    InvalidateValidatedObjects(); // Revised S0.3: runtime bindings or the document may change here.

    if(m_materialAssignment || m_archiveScene)
    {
        return false;
    }

    if (!m_fileScene.New(
            std::move(sceneID),
            std::move(sceneName)))
    {
        return false;
    }

    DiscardPreparedScene();
    m_objectMapping = {};
    m_hierarchy.Reset();
    if (m_scene.HasPhysicsPresentation()) m_scene.CommitPresentation({}, false);
    m_activePresentationAssociation.reset();
    return true;
}

bool FileSceneRuntime::Open(
    const std::filesystem::path& path,
    std::string* errorMessage)
{
    const EcsShadowScope ecsShadow(*this, "Open");

    InvalidateValidatedObjects(); // Revised S0.3: runtime bindings or the document may change here.

    if(m_materialAssignment)
    {
        return AssignmentError(errorMessage, "Finish/cancel/rollback the material assignment before scene lifecycle operations.");
    }

    if(m_archiveScene) return AssignmentError(errorMessage,"Archive runtime cannot open a loose scene.");
    if (!m_fileScene.Open(path, errorMessage))
    {
        return false;
    }

    DiscardPreparedScene();
    m_objectMapping = {};
    m_hierarchy.Reset();
    if (m_scene.HasPhysicsPresentation()) m_scene.CommitPresentation({}, false);
    m_activePresentationAssociation.reset();
    return true;
}

bool FileSceneRuntime::LoadUnsavedDocument(
    SceneDocument document,
    std::string* errorMessage)
{
    const EcsShadowScope ecsShadow(*this, "LoadUnsavedDocument");

    InvalidateValidatedObjects(); // Revised S0.3: runtime bindings or the document may change here.

    if(m_materialAssignment)
    {
        return AssignmentError(errorMessage, "Finish/cancel/rollback the material assignment before scene lifecycle operations.");
    }

    if(m_archiveScene)
    {
        return AssignmentError(errorMessage, "Archive runtime cannot load a loose scene document.");
    }

    if(!m_fileScene.LoadDocument(std::move(document), errorMessage))
    {
        return false;
    }

    // Same reset as Open: nothing from a previous document survives.
    DiscardPreparedScene();
    m_objectMapping = {};
    m_hierarchy.Reset();

    if(m_scene.HasPhysicsPresentation())
    {
        m_scene.CommitPresentation({}, false);
    }

    m_activePresentationAssociation.reset();
    return true;
}

// W4: a composite World preview is read-only until W5 gives each level its own editing context; every document mutation and
// save path refuses here, independently of what the Editor UI allows.
void FileSceneRuntime::SetReadOnly(std::string reason)
{
    m_readOnlyReason = std::move(reason);
}

bool FileSceneRuntime::ReadOnlyError(std::string* errorMessage) const
{
    if(errorMessage)
    {
        *errorMessage = m_readOnlyReason;
    }

    return false;
}

bool FileSceneRuntime::ValidateCompositeCandidate(const SceneDocument& candidate, std::string* errorMessage) const
{
    if(!m_candidateValidator)
    {
        return true;
    }

    std::string error;

    if(m_candidateValidator(candidate, error))
    {
        return true;
    }

    if(errorMessage)
    {
        *errorMessage = error;
    }

    return false;
}

void FileSceneRuntime::SetCompositeHooks(CandidateValidator validator, NewEntityPolicy newEntity, ObjectValidator objectValidator)
{
    m_candidateValidator = std::move(validator);
    m_newEntityPolicy = std::move(newEntity);
    m_objectValidator = std::move(objectValidator);
}

void FileSceneRuntime::SetEcsShadowLevels(std::vector<std::string> levelIDs, const std::vector<PlacementTranslation>& placements)
{
    // ECS phase 8 (8a): a new level list starts a new level table (every level resident, active and drawn).
    if(levelIDs != m_ecsShadowLevels || m_levelTable.Size() != (std::max)(levelIDs.size(), std::size_t{1}))
    {
        m_levelTable.Reset(levelIDs.empty() ? std::vector<std::string>{std::string()} : levelIDs);
    }

    // 8b: the rows' double placements (before the mirror, which builds the LevelRoot components from them).
    for(std::size_t level = 0; level < m_levelTable.Size(); ++level)
    {
        m_levelTable.Find(level)->placement = level < placements.size() ? placements[level] : PlacementTranslation{};
    }

    m_ecsShadowLevels = std::move(levelIDs);
    MirrorEcsShadow("SetEcsShadowLevels");
}

bool FileSceneRuntime::SetLevelActive(std::size_t levelIndex, bool active) noexcept
{
    SceneLevels::LevelRow* row = m_levelTable.Find(levelIndex);

    if(!row)
    {
        return false;
    }

    row->active = active;
    return true;
}

bool FileSceneRuntime::SetLevelDisplay(std::size_t levelIndex, bool revealed, bool eyeVisible)
{
    SceneLevels::LevelRow* row = m_levelTable.Find(levelIndex);

    if(!row)
    {
        return false;
    }

    if(row->revealed == revealed && row->eyeVisible == eyeVisible)
    {
        return true;
    }

    // ECS phase 9 (9b-1, eye rule 9c): the level's Lights follow its drawn state (revealed and eye-visible).
    if(row->revealed != revealed || row->eyeVisible != eyeVisible)
    {
        ++m_levelRevealRevision;
    }

    row->revealed = revealed;
    row->eyeVisible = eyeVisible;
    ApplyLevelRenderMask(levelIndex);
    return true;
}

void FileSceneRuntime::MarkLevelUnloaded(std::size_t levelIndex)
{
    if(m_levelTable.SetState(levelIndex, SceneLevels::LevelState::Unloading))
    {
        m_levelTable.Find(levelIndex)->revealed = false;
        m_levelTable.SetState(levelIndex, SceneLevels::LevelState::Unloaded);
    }
}

std::optional<ScenePlacement> FileSceneRuntime::GetLevelPlacement(std::size_t levelIndex) const
{
    const SceneLevels::LevelRow* row = m_levelTable.Find(levelIndex);

    if(!row || !m_ecsShadow || !IsEcsRegistryCurrent())
    {
        return std::nullopt;
    }

    const Ecs::Entity root = m_ecsShadow->FindEntity(row->id);
    const auto* placement = root != Ecs::NullEntity ? m_ecsShadow->Registry().TryGet<SceneEcs::LevelRoot>(root) : nullptr;

    if(!placement)
    {
        return std::nullopt;
    }

    return ScenePlacement{{placement->translation[0], placement->translation[1], placement->translation[2]}, placement->rotation};
}

namespace
{
    Vector3 TransformPoint(const Matrix4& model, float x, float y, float z)
    {
        return Vector3(model.m[0][0] * x + model.m[0][1] * y + model.m[0][2] * z + model.m[0][3],
            model.m[1][0] * x + model.m[1][1] * y + model.m[1][2] * z + model.m[1][3],
            model.m[2][0] * x + model.m[2][1] * y + model.m[2][2] * z + model.m[2][3]);
    }

    LevelBounds Union(const LevelBounds& left, const LevelBounds& right)
    {
        return {Vector3((std::min)(left.minimum.x, right.minimum.x), (std::min)(left.minimum.y, right.minimum.y),
            (std::min)(left.minimum.z, right.minimum.z)), Vector3((std::max)(left.maximum.x, right.maximum.x),
            (std::max)(left.maximum.y, right.maximum.y), (std::max)(left.maximum.z, right.maximum.z))};
    }

    // A slot's mesh in the space `toLevel` leads to; none without a mesh.
    std::optional<LevelBounds> MeshBoundsIn(const Matrix4& toLevel, const Mesh* mesh, const Matrix4& presented)
    {
        if(!mesh || !mesh->GetBounds().valid)
        {
            return std::nullopt;
        }

        const Matrix4 model = toLevel * presented;
        const MeshBounds local = mesh->GetRenderBounds();
        std::optional<LevelBounds> bounds;

        for(int corner = 0; corner < 8; ++corner)
        {
            const Vector3 point = TransformPoint(model, (corner & 1) ? local.max.x : local.min.x, (corner & 2) ? local.max.y : local.min.y,
                (corner & 4) ? local.max.z : local.min.z);
            bounds = bounds ? Union(*bounds, {point, point}) : LevelBounds{point, point};
        }

        return bounds;
    }
}

std::optional<LevelBounds> FileSceneRuntime::ComputeLevelBounds(std::size_t levelIndex) const
{
    const SceneLevels::LevelRow* row = m_levelTable.Find(levelIndex);

    if(!row || !m_ecsShadow || !IsEcsRegistryCurrent())
    {
        return std::nullopt;
    }

    const auto& slots = m_scene.GetSlots();
    const auto root = m_objectMapping.idToRuntimeIndex.find(row->id);

    if(root == m_objectMapping.idToRuntimeIndex.end())
    {
        return std::nullopt;
    }

    const Matrix4 toLevel = slots[root->second].GetPresentationModel().Inverse();
    std::optional<LevelBounds> bounds;
    bool complete = true;

    m_ecsShadow->MutableRegistry().Each<SceneEcs::LevelOwner>([&](Ecs::Entity entity, const SceneEcs::LevelOwner& owner)
    {
        if(owner.levelIndex != levelIndex)
        {
            return;
        }

        const auto slot = m_objectMapping.idToRuntimeIndex.find(m_ecsShadow->EntityRuntimeID(entity));

        if(slot == m_objectMapping.idToRuntimeIndex.end() || slot->second == root->second)
        {
            return;
        }

        const Matrix4 presented = slots[slot->second].GetPresentationModel();
        std::optional<LevelBounds> box = MeshBoundsIn(toLevel, slots[slot->second].GetMesh(), presented);

        if(!box)
        {
            const auto* renderer = m_ecsShadow->Registry().TryGet<SceneEcs::MeshRenderer>(entity);
            complete = complete && (!renderer || renderer->meshReference.empty());
            const Vector3 pivot = TransformPoint(toLevel * presented, 0.0f, 0.0f, 0.0f);
            box = LevelBounds{pivot, pivot};
        }

        bounds = bounds ? Union(*bounds, *box) : *box;
    });

    return complete ? bounds : std::nullopt;
}

std::map<std::string, LevelBounds, std::less<>> FileSceneRuntime::ComputeEntityBounds(std::size_t levelIndex) const
{
    std::map<std::string, LevelBounds, std::less<>> result;
    const SceneLevels::LevelRow* row = m_levelTable.Find(levelIndex);

    if(!row || !m_ecsShadow || !IsEcsRegistryCurrent())
    {
        return result;
    }

    const auto& slots = m_scene.GetSlots();
    Matrix4 toLevel = Matrix4::Identity();

    if(levelIndex != 0)
    {
        const auto root = m_objectMapping.idToRuntimeIndex.find(row->id);

        if(root == m_objectMapping.idToRuntimeIndex.end())
        {
            return result;
        }

        toLevel = slots[root->second].GetPresentationModel().Inverse();
    }

    for(const auto& [id, entity] : m_ecsShadow->LevelEntities(levelIndex))
    {
        const auto slot = m_objectMapping.idToRuntimeIndex.find(m_ecsShadow->EntityRuntimeID(entity));

        if(slot == m_objectMapping.idToRuntimeIndex.end())
        {
            continue;
        }

        if(const auto box = MeshBoundsIn(toLevel, slots[slot->second].GetMesh(), slots[slot->second].GetPresentationModel()))
        {
            result.emplace(id, *box);
        }
    }

    return result;
}

std::vector<LevelContents> FileSceneRuntime::CaptureLevelContents() const
{
    std::vector<LevelContents> result;

    if(!m_ecsShadow || !IsEcsRegistryCurrent())
    {
        return result;
    }

    const auto at = [&result](std::size_t levelIndex) -> LevelContents&
    {
        result.resize((std::max)(result.size(), levelIndex + 1));
        return result[levelIndex];
    };
    const auto& slots = m_scene.GetSlots();

    m_ecsShadow->MutableRegistry().Each<SceneEcs::LevelOwner>([&](Ecs::Entity entity, const SceneEcs::LevelOwner& owner)
    {
        LevelContents& contents = at(owner.levelIndex);
        const auto* renderer = m_ecsShadow->Registry().TryGet<SceneEcs::MeshRenderer>(entity);

        if(!renderer || renderer->meshReference.empty())
        {
            return;
        }

        ++contents.meshObjects;
        const auto slot = m_objectMapping.idToRuntimeIndex.find(m_ecsShadow->EntityRuntimeID(entity));
        const Mesh* mesh = slot != m_objectMapping.idToRuntimeIndex.end() ? slots[slot->second].GetMesh() : nullptr;
        contents.triangles += mesh ? mesh->GetIndexCount() / 3 : 0;
    });

    std::vector<StreamingInstance<StreamingSourceComponent>> sources;
    std::vector<StreamingInstance<const StreamingCrossingComponent*>> crossings;
    CaptureStreamingSources(sources);
    CaptureStreamingCrossings(crossings);
    const auto place = [&](const std::string& id) -> std::pair<LevelContents*, std::string>
    {
        const Ecs::Entity entity = m_ecsShadow->FindEntityOrSpawned(id);
        const auto* owner = entity != Ecs::NullEntity ? m_ecsShadow->Registry().TryGet<SceneEcs::LevelOwner>(entity) : nullptr;
        const auto* name = entity != Ecs::NullEntity ? m_ecsShadow->Registry().TryGet<SceneEcs::Name>(entity) : nullptr;
        return {owner ? &at(owner->levelIndex) : nullptr, name ? name->value : id};
    };

    for(const auto& source : sources)
    {
        if(const auto [contents, name] = place(source.objectID); contents)
        {
            contents->streamingSources.push_back(name);
            contents->drivesCrossings = contents->drivesCrossings || (source.component.enabled && source.component.drivesCrossings);
        }
    }

    for(const auto& crossing : crossings)
    {
        if(const auto [contents, name] = place(crossing.objectID); contents)
        {
            contents->crossings.push_back({name, crossing.component->load, crossing.component->unload});
        }
    }

    return result;
}

bool FileSceneRuntime::IsLevelDrawn(const std::string& objectID) const
{
    if(m_levelRevealRevision == 0)
    {
        return true; // No level was ever hidden.
    }

    const SceneEcsShadow* shadow = m_ecsShadow.get();

    if(!shadow)
    {
        return true;
    }

    const Ecs::Entity entity = shadow->FindEntity(objectID);
    const auto* owner = entity != Ecs::NullEntity ? shadow->Registry().TryGet<SceneEcs::LevelOwner>(entity) : nullptr;
    const SceneLevels::LevelRow* row = owner ? m_levelTable.Find(owner->levelIndex) : nullptr;
    return (!row || row->Drawn()) && !IsObjectRemoved(entity);
}

void FileSceneRuntime::RemoveObjects(std::span<const Ecs::Entity> entities)
{
    if(entities.empty())
    {
        return;
    }

    for(const Ecs::Entity entity : entities)
    {
        m_removedEntities.insert(EntityKey(entity));
    }

    std::vector<RenderObjectID> slots;

    for(const Ecs::Entity entity : entities)
    {
        const auto slot = m_objectMapping.idToRuntimeIndex.find(m_ecsShadow->EntityRuntimeID(entity));

        if(slot != m_objectMapping.idToRuntimeIndex.end())
        {
            slots.push_back(slot->second);
        }
    }

    m_scene.SetSlotsRendered(slots, false);
    // Their Lights leave the extract.
    ++m_levelRevealRevision;
    RecordEntityAvailability();
}

void FileSceneRuntime::RestoreRemovedObjects()
{
    if(m_removedEntities.empty())
    {
        return;
    }

    m_removedEntities.clear();
    ApplyLevelRenderMask();
    ++m_levelRevealRevision;
    RecordEntityAvailability();
}

void FileSceneRuntime::ForgetRemovedObjects(std::span<const Ecs::Entity> entities) noexcept
{
    for(const Ecs::Entity entity : entities)
    {
        m_removedEntities.erase(EntityKey(entity));
    }
}

Ecs::Entity FileSceneRuntime::ResolveEntityRef(const Ecs::EntityRef& ref, std::size_t ownerLevel) const
{
    SceneEcsShadow* shadow = m_ecsShadow.get();

    if(!shadow || !IsEcsRegistryCurrent())
    {
        return Ecs::NullEntity;
    }

    // The session's level ids: a World's (the World first), or the standalone scene's own id.
    const std::vector<std::string> standalone{m_fileScene.HasDocument() ? m_fileScene.GetDocument().id : std::string()};
    const std::vector<std::string>& levelIDs = m_ecsShadowLevels.empty() ? standalone : m_ecsShadowLevels;
    const std::optional<std::size_t> level = Ecs::ResolveRefLevel(ref, ownerLevel, levelIDs);
    const SceneLevels::LevelRow* row = level ? m_levelTable.Find(*level) : nullptr;

    // Only a resident level's entities resolve (every loaded level is resident until W7 streams them).
    const bool resident = row && row->state != SceneLevels::LevelState::Unloaded && row->state != SceneLevels::LevelState::Loading &&
        row->state != SceneLevels::LevelState::Committing && row->state != SceneLevels::LevelState::Unloading;
    const Ecs::Entity entity = resident ? shadow->FindLevelEntity(*level, ref.id) : Ecs::NullEntity;
    return entity != Ecs::NullEntity && IsObjectRemoved(entity) ? Ecs::NullEntity : entity;
}

std::uint32_t FileSceneRuntime::WatchEntityRef(Ecs::EntityRef ref, std::size_t ownerLevel)
{
    return m_entityAvailability.Watch(std::move(ref), ownerLevel, [this](const Ecs::EntityRef& watched, std::size_t level)
    {
        return ResolveEntityRef(watched, level);
    });
}

bool FileSceneRuntime::UnwatchEntityRef(std::uint32_t watch)
{
    return m_entityAvailability.Unwatch(watch);
}

void FileSceneRuntime::RecordEntityAvailability()
{
    if(m_entityAvailability.WatchCount() == 0)
    {
        return;
    }

    m_entityAvailability.Record([this](const Ecs::EntityRef& watched, std::size_t level)
    {
        return ResolveEntityRef(watched, level);
    });
}

std::vector<Ecs::AvailabilityEvent> FileSceneRuntime::DrainEntityAvailability()
{
    // A structural change that recorded nothing (an edit outside the mirror points) is caught here, before the frame reads.
    RecordEntityAvailability();
    return m_entityAvailability.Drain();
}

void FileSceneRuntime::ApplyLevelRenderMask(std::size_t levelIndex)
{
    if(!m_ecsShadow || !IsEcsRegistryCurrent() || m_levelTable.Size() <= 1)
    {
        ApplyLevelRenderMask();
        return;
    }

    std::vector<RenderObjectID> slots;

    for(const auto& [guid, entity] : m_ecsShadow->LevelEntities(levelIndex))
    {
        if(IsObjectRemoved(entity))
        {
            continue;
        }

        const auto slot = m_objectMapping.idToRuntimeIndex.find(m_ecsShadow->EntityRuntimeID(entity));

        if(slot != m_objectMapping.idToRuntimeIndex.end())
        {
            slots.push_back(slot->second);
        }
    }

    m_scene.SetSlotsRendered(slots, m_levelTable.IsDrawn(levelIndex));
}

void FileSceneRuntime::ApplyLevelRenderMask()
{
    bool anyHidden = false;

    for(std::size_t level = 0; level < m_levelTable.Size(); ++level)
    {
        anyHidden = anyHidden || !m_levelTable.IsDrawn(level);
    }

    if(!anyHidden && m_scene.GetHiddenSlots().empty())
    {
        return;
    }

    // Every mapped object's slot follows its level's row (the registry's LevelOwner, through the object mapping).
    std::vector<RenderObjectID> shown;
    std::vector<RenderObjectID> hidden;
    SceneEcsShadow* shadow = m_ecsShadow.get();

    if(!shadow || !IsEcsRegistryCurrent())
    {
        CountDocumentFallback("level render mask");
        return;
    }

    Ecs::Registry& registry = shadow->MutableRegistry();
    registry.Each<SceneEcs::LevelOwner>([&](Ecs::Entity entity, const SceneEcs::LevelOwner& owner)
    {
        const auto slot = m_objectMapping.idToRuntimeIndex.find(shadow->EntityRuntimeID(entity));

        if(slot != m_objectMapping.idToRuntimeIndex.end())
        {
            (m_levelTable.IsDrawn(owner.levelIndex) && !IsObjectRemoved(entity) ? shown : hidden).push_back(slot->second);
        }
    });
    m_scene.SetSlotsRendered(shown, true);
    m_scene.SetSlotsRendered(hidden, false);
}

namespace
{
    SceneEcsShadow::Stamp EcsShadowStamp(const FileScene& scene) noexcept
    {
        const SceneDocument& document = scene.GetDocument();
        SceneEcsShadow::Stamp stamp;
        stamp.document = &document;
        stamp.objects = document.objects.data();
        stamp.objectCount = document.objects.size();
        stamp.editRevision = scene.GetEditRevision();
        return stamp;
    }
}

void FileSceneRuntime::BeginEcsShadowOperation(const char* operation) noexcept
{
    ++m_ecsShadowDepth;

    const bool outermost = m_ecsShadowDepth == 1;

    // ECS phase 8 (8k-3d): on a released document a registry that is not current is refused by each operation (RefuseStaleRegistry).
    if(!outermost || !m_ecsShadow || m_ecsShadowExternalEdit || !m_fileScene.HasDocument() || m_fileScene.ObjectsReleased())
    {
        return;
    }

    if(!m_ecsShadow->IsCurrent(EcsShadowStamp(m_fileScene)))
    {
        try
        {
            m_ecsShadow->ReportUnmirroredChange(operation);
        }
        catch(...)
        {
            // Reporting is diagnostic only; the operation proceeds either way.
        }
    }
}

void FileSceneRuntime::EndEcsShadowOperation(const char* operation) noexcept
{
    --m_ecsShadowDepth;

    if(m_ecsShadowDepth == 0)
    {
        MirrorEcsShadow(operation);
        SettleDocument(operation);

        if(const std::uint64_t unscoped = m_fileScene.TakeUnscopedReleasedWrites())
        {
            // A released document is written for its header only, through EditSceneSettings.
            SceneEcsShadow::ReportFailure(operation, std::to_string(unscoped) +
                " document write(s) outside EditSceneSettings after the objects were released");
        }
    }
}

void FileSceneRuntime::MirrorEcsShadow(const char* operation) noexcept
{
    try
    {
        if(!m_fileScene.HasDocument())
        {
            m_ecsShadow.reset();
            m_ecsShadowExternalEdit = false;
            return;
        }

        const SceneEcsShadow::Stamp stamp = EcsShadowStamp(m_fileScene);

        // ECS phase 8 (8k-3d): a released document has no objects to mirror; the registry holds the scene and every writer keeps
        // it current. One that is not is refused loudly (nothing is mirrored, the registry is kept).
        if(m_fileScene.ObjectsReleased())
        {
            if(!m_ecsShadow || m_ecsShadowExternalEdit || !m_ecsShadow->IsCurrent(stamp))
            {
                RefuseStaleRegistry(operation);
            }

            return;
        }

        if(!m_ecsShadow)
        {
            m_ecsShadow = std::make_unique<SceneEcsShadow>();
            m_ecsShadow->SetLiveTransforms([this](const SceneObjectDocument& object) -> const Transform*
                {
                    // The scene's render object for this document object, when the mapping belongs to the current scene.
                    if(!m_objectMapping.committed || m_objectMapping.structureRevision != m_scene.GetStructureRevision())
                    {
                        return nullptr;
                    }

                    const auto mapped = m_objectMapping.idToRuntimeIndex.find(object.id);
                    const auto& objects = m_scene.GetSlots();
                    return mapped != m_objectMapping.idToRuntimeIndex.end() && mapped->second < objects.size() ?
                        &objects.GetLocalTransform(mapped->second) : nullptr;
                });
        }

        m_ecsShadow->SetLevels(m_ecsShadowLevels);

        if(m_ecsShadowExternalEdit || !m_ecsShadow->IsCurrent(stamp))
        {
            m_ecsShadow->Mirror(m_fileScene.GetDocument(), stamp, operation);
            // 8d: a mirror is a structural change for watched EntityRefs.
            RecordEntityAvailability();
        }

        m_ecsShadowExternalEdit = false;
    }
    catch(const std::exception& error)
    {
        // The shadow is diagnostic: a failure drops it (the next mirror point rebuilds it) and never fails the operation.
        SceneEcsShadow::ReportFailure(operation, error.what());
        m_ecsShadow.reset();
    }
    catch(...)
    {
        SceneEcsShadow::ReportFailure(operation, "unknown exception");
        m_ecsShadow.reset();
    }
}

const std::string* FileSceneRuntime::SavedBytes() const
{
    if(!m_savedBytes)
    {
        return nullptr;
    }

    const std::optional<std::string>& bytes = m_savedBytes->get();
    return bytes ? &*bytes : nullptr;
}

void FileSceneRuntime::SettleDocument(const char* operation) noexcept
{
    if(!m_fileScene.HasDocument() || m_fileScene.ObjectsReleased() || m_archiveScene || !m_readOnlyReason.empty() ||
        HasPreparedScene() || m_materialAssignment || m_ecsShadowDepth != 0 || !m_ecsShadow || m_ecsShadowExternalEdit ||
        !m_ecsShadow->IsCurrent(CurrentEcsShadowStamp()) || !m_ecsShadow->GetLevelSettings(0) || !m_objectMapping.committed ||
        m_objectMapping.structureRevision != m_scene.GetStructureRevision())
    {
        return;
    }

    try
    {
        // The registry is current (its stamp), so it holds the document's objects. Debug: every document object's entity must
        // equal it (the shadow's own compare: live transforms, which may be ahead of the document's, are the registry's) before
        // the registry is their only holder (once per release; Release builds rely on the stamp).
        std::string error;
#ifndef NDEBUG
        for(const SceneObjectDocument& object : m_fileScene.GetDocument().objects)
        {
            const Ecs::Entity entity = m_ecsShadow->FindEntity(object.id);

            if(entity == Ecs::NullEntity || !m_ecsShadow->CompareObject(object, entity, error))
            {
                SceneEcsShadow::CountDocumentEvent(SceneEcsShadow::DocumentEvent::Deferred);

                if(m_releaseCounts.deferred++ < 4)
                {
                    Log::Warning(std::string("ECS phase 8: the scene document keeps its objects after ") + operation +
                        ": the registry does not reproduce '" + object.id + "' (" + (error.empty() ? "no entity" : error) + ")");
                }

                return;
            }
        }

        error.clear();
#endif

        // A clean standalone scene: the bytes its file holds, for the dirty check (a composite World's baselines are its own).
        // H1: the released objects go to a worker with a copy of the header and are serialized there; the bytes are the same.
        std::optional<std::shared_future<std::optional<std::string>>> savedBytes;

        if(!m_fileScene.IsDirty() && m_ecsShadowLevels.empty())
        {
            auto probe = std::make_shared<SceneDocument>();
            std::vector<SceneObjectDocument> objects = m_fileScene.TakeObjects();

            try
            {
                // The header only: the document's objects are now released (empty).
                *probe = m_fileScene.GetDocument();
                probe->objects = std::move(objects);
                // T-15: the task drops its document when it has serialized it (the task's state lives as long as the bytes,
                // so the objects were otherwise freed with the runtime, on the main thread).
                savedBytes = std::async(std::launch::async, [probe]() mutable -> std::optional<std::string>
                {
                    try
                    {
                        std::string bytes;
                        const bool serialized = SerializeSceneDocument(*probe, bytes, nullptr);
                        probe.reset();
                        return serialized ? std::optional<std::string>(std::move(bytes)) : std::nullopt;
                    }
                    catch(...)
                    {
                        probe.reset();
                        return std::nullopt;
                    }
                }).share();
            }
            catch(...)
            {
                // Not handed off: the document keeps its objects; a later operation tries again.
                m_fileScene.RestoreObjects(objects.empty() ? std::move(probe->objects) : std::move(objects));
                return;
            }
        }
        else
        {
            m_fileScene.ReleaseObjects();
        }

        m_savedBytes = std::move(savedBytes);
        ++m_savedBytesSerial;
        m_ecsShadow->AdoptStamp(CurrentEcsShadowStamp());
        ++m_releaseCounts.releases;
        SceneEcsShadow::CountDocumentEvent(SceneEcsShadow::DocumentEvent::Released);
    }
    catch(...)
    {
        // The document keeps its objects; a later operation tries again.
    }
}

bool FileSceneRuntime::RestoreDocumentObjects(const char* operation, std::string* errorMessage)
{
    if(!m_fileScene.ObjectsReleased())
    {
        return true;
    }

    SceneDocument extracted;

    if(!m_ecsShadow || m_ecsShadowExternalEdit || !m_ecsShadow->IsCurrent(CurrentEcsShadowStamp()) ||
        !ExtractSceneDocument(*m_ecsShadow, m_scene, m_viewSettings, m_objectMapping, extracted, errorMessage))
    {
        return RefuseStaleRegistry(operation, errorMessage);
    }

    m_fileScene.RestoreObjects(std::move(extracted.objects));
    m_savedBytes.reset();
    ++m_savedBytesSerial;
    m_ecsShadow->AdoptStamp(CurrentEcsShadowStamp());
    ++m_releaseCounts.restorations;
    SceneEcsShadow::CountDocumentEvent(SceneEcsShadow::DocumentEvent::Restored);
    return true;
}

#if defined(ENGINE_HAS_VERIFICATION)
const SceneDocument& FileSceneRuntime::GetVerificationDocument() const
{
    if(!m_fileScene.ObjectsReleased())
    {
        return m_fileScene.GetDocument();
    }

    // The authored header (the document's, which settings edits keep current) with the registry's objects, as the document
    // held them before the release.
    const auto live = GetLiveDocument();
    m_verificationDocument = m_fileScene.GetDocument();

    if(live)
    {
        m_verificationDocument.objects = live->objects;
    }

    return m_verificationDocument;
}
#endif

void FileSceneRuntime::CountDocumentFallback(std::string_view reader) const
{
    if(m_fileScene.ObjectsReleased())
    {
        RefuseStaleRegistry(reader);
        return;
    }

    SceneEcsShadow::CountDocumentFallback(reader);
}

bool FileSceneRuntime::RefuseStaleRegistry(std::string_view operation, std::string* errorMessage) const
{
    const std::string message = "ECS registry is not current on a released scene document: " + std::string(operation) +
        " refused (nothing was written).";

    SceneEcsShadow::CountDocumentEvent(SceneEcsShadow::DocumentEvent::StaleRefusal);

    if(m_releaseCounts.staleRefusals++ < 16)
    {
        Log::Error(message);
    }

    if(errorMessage)
    {
        *errorMessage = message;
    }

    return false;
}

void FileSceneRuntime::CopyEcsShadowSession(const FileSceneRuntime& source)
{
    m_ecsShadowLevels = source.m_ecsShadowLevels;
    m_levelTable = source.m_levelTable;
}

SceneEcsShadow::Stamp FileSceneRuntime::CurrentEcsShadowStamp() const noexcept
{
    return EcsShadowStamp(m_fileScene);
}

bool FileSceneRuntime::EnsureEcsRegistryCurrent(const char* operation) noexcept
{
    if(!m_fileScene.HasDocument())
    {
        return false;
    }

    if(!m_ecsShadow || m_ecsShadowExternalEdit || !m_ecsShadow->IsCurrent(EcsShadowStamp(m_fileScene)))
    {
        MirrorEcsShadow(operation);
    }

    return m_ecsShadow && !m_ecsShadowExternalEdit && m_ecsShadow->IsCurrent(EcsShadowStamp(m_fileScene));
}

std::shared_ptr<const SceneDocument> FileSceneRuntime::GetLiveDocument() const
{
    if(!m_fileScene.HasDocument())
    {
        return nullptr;
    }

    const auto documentItself = [&]
    {
        // A released document: the header alone (no objects), and the stale registry is reported.
        if(m_fileScene.ObjectsReleased())
        {
            RefuseStaleRegistry("live document");
            return std::shared_ptr<const SceneDocument>(std::shared_ptr<const SceneDocument>(), &m_fileScene.GetDocument());
        }

        CountDocumentFallback("live document");
        return std::shared_ptr<const SceneDocument>(std::shared_ptr<const SceneDocument>(), &m_fileScene.GetDocument());
    };
    SceneEcsShadow* shadow = m_ecsShadow.get();

    if(!shadow || !IsEcsRegistryCurrent())
    {
        return documentItself();
    }

    std::vector<std::uint64_t> key{shadow->Generation()};

    for(std::size_t level = 0; level < (std::max)(m_ecsShadowLevels.size(), std::size_t{1}); ++level)
    {
        key.push_back(shadow->LevelRevision(level));
    }

    if(m_liveDocument && key == m_liveDocumentKey)
    {
        return m_liveDocument;
    }

    auto extracted = std::make_shared<SceneDocument>();
    std::string captureError;

    if(!CaptureLiveDocument(*extracted, &captureError))
    {
        // ECS phase 9 (9c-1): a current registry whose objects form no valid document (a component written past validation) is not
        // a stale registry: report what the capture refused. The header alone, as for a stale registry.
        if(m_fileScene.ObjectsReleased() && IsEcsRegistryCurrent())
        {
            Log::Error("The live scene document could not be captured from the current registry: " + captureError);
            return std::shared_ptr<const SceneDocument>(std::shared_ptr<const SceneDocument>(), &m_fileScene.GetDocument());
        }

        return documentItself();
    }

    m_liveDocument = std::move(extracted);
    m_liveDocumentKey = std::move(key);
    return m_liveDocument;
}

Ecs::Entity FileSceneRuntime::GetSlotEntity(RenderObjectID slot) const
{
    // The transform system's slot index, synced on demand (a cache refresh: the scene is not changed).
    if(!m_transformSystem || !m_ecsShadow || !IsEcsRegistryCurrent())
    {
        return Ecs::NullEntity;
    }

    return m_transformSystem->EntityOfSlot(const_cast<Scene&>(m_scene), slot);
}

std::optional<SceneObjectDocument> FileSceneRuntime::ExtractAuthoredObject(Ecs::Entity entity) const
{
    SceneObjectDocument object;
    std::string error;

    if(!m_ecsShadow || entity == Ecs::NullEntity || !m_ecsShadow->ExtractEntity(entity, object, error))
    {
        return std::nullopt;
    }

    return object;
}

std::string FileSceneRuntime::GetAuthoredName(const std::string& runtimeID) const
{
    const SceneEcsShadow* shadow = m_ecsShadow.get();

    if(shadow && IsEcsRegistryCurrent())
    {
        const Ecs::Entity entity = shadow->FindEntity(runtimeID);
        const SceneEcs::Name* name = entity != Ecs::NullEntity ? shadow->Registry().TryGet<SceneEcs::Name>(entity) : nullptr;
        return name ? name->value : std::string();
    }

    CountDocumentFallback("authored name");

    for(const SceneObjectDocument& object : m_fileScene.GetDocument().objects)
    {
        if(object.id == runtimeID)
        {
            return object.name;
        }
    }

    return {};
}

std::shared_ptr<const SceneDocument> FileSceneRuntime::GetSceneSettings() const
{
    if(!m_fileScene.HasDocument())
    {
        return nullptr;
    }

    const SceneEcsShadow* shadow = m_ecsShadow.get();
    const SceneEcs::LevelSettings* settings = shadow ? shadow->GetLevelSettings(0) : nullptr;

    if(settings && IsEcsRegistryCurrent())
    {
        return settings->header;
    }

    // Not owned: the document outlives every reader of one call.
    CountDocumentFallback("scene settings");
    return std::shared_ptr<const SceneDocument>(std::shared_ptr<const SceneDocument>(), &m_fileScene.GetDocument());
}

void FileSceneRuntime::EditSceneSettings(const char* operation, const std::function<void(SceneDocument& header)>& edit,
    bool discardPrepared)
{
    if(discardPrepared)
    {
        DiscardPreparedScene();
    }

    SceneEcsShadow* shadow = m_ecsShadow.get();
    const SceneEcs::LevelSettings* settings = shadow ? shadow->GetLevelSettings(0) : nullptr;

    if(!settings || !IsEcsRegistryCurrent())
    {
        if(m_fileScene.ObjectsReleased())
        {
            RefuseStaleRegistry(operation);
            return;
        }

        CountDocumentFallback(operation);
        edit(m_fileScene.EditDocument());
        return;
    }

    auto header = std::make_shared<SceneDocument>(*settings->header);
    edit(*header);
    const FileScene::HeaderEditScope headerEdit(m_fileScene);
    edit(m_fileScene.EditDocument());
    shadow->ReplaceLevelSettings(0, std::move(header));
    shadow->AdoptStamp(EcsShadowStamp(m_fileScene));
}

SceneDocument& FileSceneRuntime::EditDocument()
{
    // The caller edits the document after this returns; the next mirror point picks the change up without reporting it.
    m_ecsShadowExternalEdit = true;

    if(m_archiveScene) throw std::logic_error("Packaged scenes are immutable.");
    if(!m_readOnlyReason.empty()) throw std::logic_error(m_readOnlyReason);
    // ECS phase 8 (8k-3d): the registry holds the scene's objects; they are edited through its API only.
    if(m_fileScene.ObjectsReleased()) throw std::logic_error("Scene objects are edited through the registry (the document's are released).");
    DiscardPreparedScene();
    return m_fileScene.EditDocument();
}

bool FileSceneRuntime::Save(std::string* errorMessage)
{
    return SaveAs(m_fileScene.GetPath(), errorMessage);
}

bool FileSceneRuntime::SaveAs(
    const std::filesystem::path& path,
    std::string* errorMessage,
    bool replaceExisting)
{
    const EcsShadowScope ecsShadow(*this, "SaveAs");

    if(!m_readOnlyReason.empty())
    {
        return ReadOnlyError(errorMessage);
    }

    if(m_archiveScene) return AssignmentError(errorMessage,"Archive scenes are read-only; no loose scene save path.");
    if(m_materialAssignment)
    {
        return AssignmentError(errorMessage, "Finish/cancel/rollback the material assignment before scene lifecycle operations.");
    }

    SceneDocument candidate;

    if(!CaptureDocumentForSave(candidate, errorMessage))
    {
        return false;
    }

    return m_fileScene.SaveCaptured(std::move(candidate), path, errorMessage, replaceExisting);
}

bool FileSceneRuntime::CaptureDocumentForSave(SceneDocument& captured, std::string* errorMessage) const
{
    if(!m_readOnlyReason.empty())
    {
        return ReadOnlyError(errorMessage);
    }

    if(m_archiveScene) return AssignmentError(errorMessage,"Archive scenes are read-only; no loose scene save path.");
    if(m_materialAssignment)
    {
        return AssignmentError(errorMessage, "Finish/cancel/rollback the material assignment before scene lifecycle operations.");
    }

    // A raw EditDocument parent change must not reach disk as if it were the presented graph.
    if(!ValidateHierarchyAssociation(errorMessage))
    {
        return false;
    }

    return CaptureLiveDocument(captured, errorMessage);
}

bool FileSceneRuntime::CaptureLiveDocument(SceneDocument& captured, std::string* errorMessage) const
{
    if(!m_fileScene.HasDocument())
    {
        return false;
    }

    // ECS phase 8 (8f, 8i): the live document is extracted from the registry.
    SceneEcsShadow* shadow = m_ecsShadow.get();

    if(!shadow || !IsEcsRegistryCurrent() || !shadow->GetLevelSettings(0))
    {
        if(m_fileScene.ObjectsReleased())
        {
            return RefuseStaleRegistry("live document capture", errorMessage);
        }

        CountDocumentFallback(!shadow ? "live document capture (no registry)" :
            m_ecsShadowExternalEdit ? "live document capture (raw document edit)" : "live document capture (stale registry)");
        return ::CaptureSceneDocument(m_fileScene.GetDocument(), m_scene, m_viewSettings,
            m_objectMapping, captured, errorMessage);
    }

    SceneDocument extracted;

    if(!ExtractSceneDocument(*shadow, m_scene, m_viewSettings, m_objectMapping, extracted, errorMessage))
    {
        return false;
    }

    captured = std::move(extracted);
    return true;
}

bool FileSceneRuntime::CheckUnsavedChanges(
    bool& dirty,
    std::string* errorMessage) const
{
    // A read-only runtime (W4 composite preview) can never be saved, so it never holds unsaved changes to lose.
    if(!m_readOnlyReason.empty() && m_fileScene.HasDocument())
    {
        dirty = false;
        return true;
    }

    if(!m_fileScene.HasDocument())
    {
        return false;
    }

    // ECS phase 8 (8g-3): the same answer as the capture compare, with the registry's revision as the fast path. A document edit
    // leaves the scene dirty until it is saved (as before); otherwise, when level 0's revision has not moved since the registry
    // last matched the document, only the live scene settings (camera, lighting, environment) can differ, which the header shows.
    SceneEcsShadow* shadow = m_ecsShadow.get();
    const bool registry = shadow && IsEcsRegistryCurrent() && shadow->GetLevelSettings(0);

    if(registry && m_fileScene.IsDirty())
    {
        dirty = true;
        return true;
    }

    // T-15: a check prepared for this very revision gives the clean revision (waiting for its worker if needed).
    if(registry)
    {
        HarvestPreparedDirtyCheck(true);
    }

    if(registry && m_cleanRevision && m_cleanRevision->first == shadow->Generation() &&
        m_cleanRevision->second == shadow->LevelRevision(0))
    {
        SceneDocument header = *shadow->GetLevelSettings(0)->header;
        CaptureLiveSceneSettings(*shadow->GetLevelSettings(0)->header, m_viewSettings, header);
        dirty = !SceneDocumentHeadersEqual(header, m_fileScene.GetDocument());
        ++m_dirtyFastChecks;
        return true;
    }

    SceneDocument candidate;

    if(registry ? !ExtractSceneDocument(*shadow, m_scene, m_viewSettings, m_objectMapping, candidate, errorMessage) :
        !CaptureLiveDocument(candidate, errorMessage))
    {
        return false;
    }

    bool objectsEqual = false;

    if(m_fileScene.ObjectsReleased())
    {
        // ECS phase 8 (8k-3d): the objects against the saved file's exact bytes (kept when the clean document was released): the
        // captured objects under the document's own header serialize to those bytes exactly when they are unchanged. The live
        // header is compared as before.
        const bool headerEqual = SceneDocumentHeadersEqual(candidate, m_fileScene.GetDocument());
        SceneDocument probe = m_fileScene.GetDocument();
        probe.objects = std::move(candidate.objects);
        std::string bytes;
        const std::string* savedBytes = m_fileScene.IsDirty() ? nullptr : SavedBytes();
        objectsEqual = savedBytes && SerializeSceneDocument(probe, bytes, nullptr) && bytes == *savedBytes;
        dirty = !objectsEqual || !headerEqual;
    }
    else
    {
        objectsEqual = candidate.objects.size() == m_fileScene.GetDocument().objects.size() &&
            std::ranges::equal(candidate.objects, m_fileScene.GetDocument().objects, SceneObjectDocumentsEqual);
        dirty = m_fileScene.IsDirty() || !objectsEqual || !SceneDocumentHeadersEqual(candidate, m_fileScene.GetDocument());
    }

    ++m_dirtyFullChecks;

    // The registry's objects match the (saved) document at this revision: later checks need only the header until it moves.
    if(registry && objectsEqual && !m_fileScene.IsDirty())
    {
        m_cleanRevision = std::pair{shadow->Generation(), shadow->LevelRevision(0)};
    }

    return true;
}

void FileSceneRuntime::HarvestPreparedDirtyCheck(bool wait) const
{
    if(!m_preparedDirtyCheck)
    {
        return;
    }

    SceneEcsShadow* shadow = m_ecsShadow.get();
    const bool current = shadow && IsEcsRegistryCurrent() && !m_fileScene.IsDirty() && m_fileScene.ObjectsReleased() &&
        m_savedBytesSerial == m_preparedDirtyCheck->savedBytesSerial &&
        m_preparedDirtyCheck->revision == std::pair{shadow->Generation(), shadow->LevelRevision(0)};
    JobPool::Handle& job = m_preparedDirtyCheck->job;

    if(current && !job.Finished())
    {
        if(!wait)
        {
            return;
        }

        job.Wait();
    }

    // A stale one is dropped (cancelled if still queued; a running one finishes unobserved).
    if(!current)
    {
        job.Cancel();
    }

    const bool equal = current && job.GetState() == JobPool::State::Succeeded && m_preparedDirtyCheck->objectsEqual->load() == 1;

    if(equal)
    {
        m_cleanRevision = m_preparedDirtyCheck->revision;
        ++m_dirtyFullChecks;
    }

    m_preparedDirtyCheck.reset();
}

void FileSceneRuntime::PrepareDirtyCheck()
{
    static const bool enabled = []
    {
        const char* value = std::getenv("ENGINE_DIRTY_CHECK_PREPARE");
        return !value || *value != '0';
    }();

    if(!enabled)
    {
        return;
    }

    HarvestPreparedDirtyCheck(false);
    SceneEcsShadow* shadow = m_ecsShadow.get();

    if(m_preparedDirtyCheck || !m_readOnlyReason.empty() || !m_fileScene.HasDocument() || !m_fileScene.ObjectsReleased() ||
        m_fileScene.IsDirty() || !m_savedBytes || !shadow || !IsEcsRegistryCurrent() || !shadow->GetLevelSettings(0))
    {
        return;
    }

    const std::pair revision{shadow->Generation(), shadow->LevelRevision(0)};

    if(m_cleanRevision == revision)
    {
        return;
    }

    // Only once the registry has kept this revision for a second (not while edits or streaming move it).
    const auto now = std::chrono::steady_clock::now();

    if(revision != m_dirtyCheckStableRevision)
    {
        m_dirtyCheckStableRevision = revision;
        m_dirtyCheckStableSince = now;
        return;
    }

    if(now - m_dirtyCheckStableSince < std::chrono::seconds(1))
    {
        return;
    }

    // The same compare as CheckUnsavedChanges' released-document path: the captured objects under the document's own header
    // serialize to the saved bytes exactly when they are unchanged.
    try
    {
        SceneDocument candidate;

        if(!ExtractSceneDocument(*shadow, m_scene, m_viewSettings, m_objectMapping, candidate, nullptr))
        {
            m_dirtyCheckStableSince = now;
            return;
        }

        auto probe = std::make_shared<SceneDocument>(m_fileScene.GetDocument());
        probe->objects = std::move(candidate.objects);
        PreparedDirtyCheck prepared;
        prepared.revision = revision;
        prepared.savedBytesSerial = m_savedBytesSerial;
        prepared.objectsEqual = std::make_shared<std::atomic<int>>(-1);
        // The admission estimate: the serialized text and its copy (SavedBytes would wait for the bytes here).
        const std::uint64_t bytes = static_cast<std::uint64_t>(probe->objects.size()) * 2048;
        prepared.job = JobPool::Pool::Shared().Submit(JobPool::Priority::Background, bytes,
            [probe, savedBytes = *m_savedBytes, result = prepared.objectsEqual](const JobPool::Context& context)
        {
            std::string serialized;
            const std::optional<std::string>& saved = savedBytes.get();
            const bool equal = saved && !context.CancelRequested() && SerializeSceneDocument(*probe, serialized, nullptr) &&
                serialized == *saved;
            result->store(equal ? 1 : 0);
        });
        m_preparedDirtyCheck = std::move(prepared);
    }
    catch(...)
    {
        // Nothing prepared: the dirty check compares on its own frame, as before.
        m_dirtyCheckStableSince = now;
    }
}

std::unique_ptr<FileSceneRuntime> FileSceneRuntime::PrepareObjectCreation(
    SceneAssetResolver& resolver, std::string meshReference, const Transform& transform,
    std::string materialReference, std::string name, std::string& objectID,
    std::string* errorMessage, const std::map<std::string, std::string>& defaultSlotMaterials) const
{
    objectID.clear();

    if(errorMessage)
    {
        errorMessage->clear();
    }

    if(!m_fileScene.HasDocument() || m_materialAssignment || HasPreparedScene())
    {
        AssignmentError(errorMessage, "Object creation requires a committed scene without pending preparation/assignment.");
        return nullptr;
    }

    if(!AssetID::ParseReference(meshReference) ||
        (materialReference != "builtin:default" && !AssetID::ParseReference(materialReference)))
    {
        AssignmentError(errorMessage, "Creation requires a canonical mesh asset reference and a valid material reference.");
        return nullptr;
    }

    SceneDocument document;

    if(!CaptureLiveDocument(document, errorMessage))
    {
        return nullptr;
    }

    SceneObjectDocument added;
    added.name = name.empty() ? "Object" : std::move(name);
    added.transform = transform;
    added.meshReference = std::move(meshReference);
    added.materialReference = std::move(materialReference);

    for(unsigned int attempt = 0; attempt < 8; ++attempt)
    {
        const auto id = AssetID::Generate();

        if(!id)
        {
            break;
        }

        const bool collision = std::any_of(document.objects.begin(), document.objects.end(),
            [&](const SceneObjectDocument& object) { return object.id == id->ToString(); });

        if(!collision)
        {
            added.id = id->ToString();
            break;
        }
    }

    if(added.id.empty())
    {
        AssignmentError(errorMessage, "Cannot generate a unique persistent scene-object ID after bounded retries.");
        return nullptr;
    }

    // W5: in a composite World the new entity joins the editing context's level (namespaced id, level root as parent).
    ApplyNewEntityPolicy(added);
    document.objects.push_back(added);

    if(!(ValidateSceneDocument(document, errorMessage) && ValidateCompositeCandidate(document, errorMessage)))
    {
        return nullptr;
    }

    // Resolve only the new object. Re-resolving existing material references could
    // discard assigned material versions or live working parameter changes.
    SceneDocument addition = document;
    addition.objects = {added};

    // Asset resolution sees this object alone, so its parent edge would dangle here. The full
    // document, edge included, was validated above and is validated again at commit.
    addition.objects.front().parentID.clear();
    std::vector<ResolvedSceneObject> resolved;

    if (auto* catalog = dynamic_cast<FileSceneAssetCatalog*>(&resolver))
    {
        ResolvedSceneObject object;

        if (!catalog->PrepareEditorObject(addition.objects.front(), object, errorMessage))
        {
            return nullptr;
        }

        resolved.push_back(std::move(object));
    }
    else if (!ResolveSceneObjects(addition, resolver, resolved, errorMessage))
    {
        return nullptr;
    }

    // Asset editor tabs AE6: the mesh's default materials, for the slots the resolved mesh has (a default for a slot a
    // reimport removed is skipped), become the object's slot bindings; the object is resolved again with them.
    if(!defaultSlotMaterials.empty() && resolved.front().renderObject.GetMesh())
    {
        std::map<std::string, std::string> bindings;

        for(const auto& slot : resolved.front().renderObject.GetMesh()->GetMetadata().materialSlots)
        {
            if(const auto binding = defaultSlotMaterials.find(slot.id); binding != defaultSlotMaterials.end())
            {
                bindings.insert(*binding);
            }
        }

        if(!bindings.empty())
        {
            added.materialSlotBindings = bindings;
            document.objects.back().materialSlotBindings = bindings;
            addition.objects.front().materialSlotBindings = std::move(bindings);
            resolved.clear();

            if(!(ValidateSceneDocument(document, errorMessage) && ValidateCompositeCandidate(document, errorMessage)))
            {
                return nullptr;
            }

            if (auto* catalog = dynamic_cast<FileSceneAssetCatalog*>(&resolver))
            {
                ResolvedSceneObject object;

                if (!catalog->PrepareEditorObject(addition.objects.front(), object, errorMessage))
                {
                    return nullptr;
                }

                resolved.push_back(std::move(object));
            }
            else if (!ResolveSceneObjects(addition, resolver, resolved, errorMessage))
            {
                return nullptr;
            }
        }
    }

    PreparedScene prepared;
    prepared.environmentReference = document.environmentReference;
    prepared.camera = document.camera;
    prepared.lightingSettings = document.lightingSettings;
    prepared.objects.reserve(document.objects.size());

    // ECS phase 8 (8k-3c): the existing objects are the captured (registry) document's, the added one last.
    for(std::size_t position = 0; position + 1 < document.objects.size(); ++position)
    {
        const auto& object = document.objects[position];
        const auto index = m_objectMapping.idToRuntimeIndex.at(object.id);
        prepared.objects.push_back({object.id, object.name, m_scene.GetSlots().GetValue(index),
            object.meshReference.empty()});
    }

    prepared.objects.push_back(std::move(resolved.front()));
    auto candidate = std::make_unique<FileSceneRuntime>();
    candidate->m_fileScene = m_fileScene;
    // The candidate replaces this runtime on acceptance, so it keeps the session's policies (composite hooks, read-only state).
    candidate->m_candidateValidator = m_candidateValidator;
    candidate->m_newEntityPolicy = m_newEntityPolicy;
    candidate->m_readOnlyReason = m_readOnlyReason;
    candidate->m_fileScene.ReplaceDocument(std::move(document));

    if (auto* owner = dynamic_cast<FileSceneAssetCatalog*>(&resolver); owner &&
        !owner->ValidateEditorBindings(candidate->m_fileScene.GetDocument(), prepared, errorMessage))
    {
        return nullptr;
    }

    // Continue this runtime's revision sequence so the adopted candidate reports the changed
    // membership, and install its forest in the same replacement as its new slots.
    candidate->m_hierarchy = m_hierarchy;
    SceneHierarchyTopology topology;
    std::vector<std::string_view> slotIDs;
    slotIDs.reserve(prepared.objects.size());

    for(const auto& object : prepared.objects)
    {
        slotIDs.push_back(object.id);
    }

    if(!PrepareCommitHierarchy(candidate->m_hierarchy, candidate->m_fileScene.GetDocument().objects, slotIDs,
        topology, errorMessage))
    {
        return nullptr;
    }

    if(!CommitPreparedEditorScene(prepared, candidate->m_fileScene.GetDocument(),
        candidate->m_scene, candidate->m_viewSettings, candidate->m_objectMapping, errorMessage, std::move(topology)))
    {
        return nullptr;
    }

    // Capture preserves the document's saved aspect ratio. Keep the live viewport
    // aspect in the runtime so insertion does not momentarily change projection.
    candidate->m_viewSettings.GetCamera() = m_viewSettings.GetCamera();
    objectID = std::move(added.id);
    // ECS phase 2: the candidate's document is final; its shadow is built now, before it can replace this runtime.
    candidate->CopyEcsShadowSession(*this);
    candidate->MirrorEcsShadow("PrepareObjectCreation");
    return candidate;
}

std::unique_ptr<FileSceneRuntime> FileSceneRuntime::PrepareObjectDeletion(
    std::string_view objectID, std::string* errorMessage, FileSceneAssetCatalog* catalog) const
{
    if(errorMessage)
    {
        errorMessage->clear();
    }

    if(!m_fileScene.HasDocument() || m_materialAssignment || HasPreparedScene())
    {
        AssignmentError(errorMessage, "Object deletion requires a committed scene without pending preparation/assignment.");
        return nullptr;
    }

    if(objectID.empty() || !GetObjectMetadata(objectID, errorMessage))
    {
        AssignmentError(errorMessage, "Object deletion requires a current persistent scene-object ID.");
        return nullptr;
    }

    SceneDocument document;

    if(!CaptureLiveDocument(document, errorMessage))
    {
        return nullptr;
    }

    const auto removed = std::find_if(document.objects.begin(), document.objects.end(),
        [objectID](const SceneObjectDocument& object) { return object.id == objectID; });

    if(removed == document.objects.end())
    {
        AssignmentError(errorMessage, "The requested scene object no longer exists.");
        return nullptr;
    }

    document.objects.erase(removed);

    if(!(ValidateSceneDocument(document, errorMessage) && ValidateCompositeCandidate(document, errorMessage)))
    {
        return nullptr;
    }

    PreparedScene prepared;
    prepared.environmentReference = document.environmentReference;
    prepared.camera = document.camera;
    prepared.lightingSettings = document.lightingSettings;
    prepared.objects.reserve(document.objects.size());

    for(const auto& object : document.objects)
    {
        const auto index = m_objectMapping.idToRuntimeIndex.at(object.id);
        prepared.objects.push_back({object.id, object.name, m_scene.GetSlots().GetValue(index),
            object.meshReference.empty()});
    }

    auto candidate = std::make_unique<FileSceneRuntime>();
    candidate->m_fileScene = m_fileScene;
    // The candidate replaces this runtime on acceptance, so it keeps the session's policies (composite hooks, read-only state).
    candidate->m_candidateValidator = m_candidateValidator;
    candidate->m_newEntityPolicy = m_newEntityPolicy;
    candidate->m_readOnlyReason = m_readOnlyReason;
    candidate->m_fileScene.ReplaceDocument(std::move(document));

    if (auto* owner = catalog; owner &&
        !owner->ValidateEditorBindings(candidate->m_fileScene.GetDocument(), prepared, errorMessage))
    {
        return nullptr;
    }

    // Continue this runtime's revision sequence so the adopted candidate reports the changed
    // membership, and install its forest in the same replacement as its new slots.
    candidate->m_hierarchy = m_hierarchy;
    SceneHierarchyTopology topology;
    std::vector<std::string_view> slotIDs;
    slotIDs.reserve(prepared.objects.size());

    for(const auto& object : prepared.objects)
    {
        slotIDs.push_back(object.id);
    }

    if(!PrepareCommitHierarchy(candidate->m_hierarchy, candidate->m_fileScene.GetDocument().objects, slotIDs,
        topology, errorMessage))
    {
        return nullptr;
    }

    if(!CommitPreparedEditorScene(prepared, candidate->m_fileScene.GetDocument(),
        candidate->m_scene, candidate->m_viewSettings, candidate->m_objectMapping, errorMessage, std::move(topology)))
    {
        return nullptr;
    }

    candidate->m_viewSettings.GetCamera() = m_viewSettings.GetCamera();
    // ECS phase 2: the candidate's document is final; its shadow is built now, before it can replace this runtime.
    candidate->CopyEcsShadowSession(*this);
    candidate->MirrorEcsShadow("PrepareObjectDeletion");
    return candidate;
}

std::unique_ptr<FileSceneRuntime> FileSceneRuntime::PrepareObjectRestoration(SceneAssetResolver& resolver,
    const SceneObjectDocument& restored, size_t insertionIndex, std::string* errorMessage) const
{
    if(errorMessage)
    {
        errorMessage->clear();
    }

    if(!m_fileScene.HasDocument() || m_materialAssignment || HasPreparedScene())
    {
        AssignmentError(errorMessage, "Object restoration requires a committed scene without pending preparation/assignment.");
        return nullptr;
    }

    SceneDocument document;

    if(!CaptureLiveDocument(document, errorMessage))
    {
        return nullptr;
    }

    if(restored.id.empty() || m_objectMapping.idToRuntimeIndex.contains(restored.id))
    {
        AssignmentError(errorMessage, "Restoration requires a nonempty persistent object ID that is absent from the scene.");
        return nullptr;
    }

    if(insertionIndex > document.objects.size())
    {
        AssignmentError(errorMessage, "Restoration document insertion index is out of range.");
        return nullptr;
    }

    document.objects.insert(document.objects.begin() + insertionIndex, restored);

    if(!(ValidateSceneDocument(document, errorMessage) && ValidateCompositeCandidate(document, errorMessage)))
    {
        return nullptr;
    }

    // Resolve only the restored instance. Surviving objects keep their exact live
    // catalog borrows, including previously assigned material versions and overrides.
    SceneDocument addition = document;
    addition.objects = {restored};

    // Asset resolution sees this object alone, so its parent edge would dangle here. The full
    // document, edge included, was validated above and is validated again at commit.
    addition.objects.front().parentID.clear();
    std::vector<ResolvedSceneObject> resolved;

    if (auto* catalog = dynamic_cast<FileSceneAssetCatalog*>(&resolver))
    {
        ResolvedSceneObject object;

        if (!catalog->PrepareEditorObject(addition.objects.front(), object, errorMessage))
        {
            return nullptr;
        }

        resolved.push_back(std::move(object));
    }
    else if (!ResolveSceneObjects(addition, resolver, resolved, errorMessage))
    {
        return nullptr;
    }

    PreparedScene prepared;
    prepared.environmentReference = document.environmentReference;
    prepared.camera = document.camera;
    prepared.lightingSettings = document.lightingSettings;
    prepared.objects.reserve(document.objects.size());

    for(const auto& object : document.objects)
    {
        if(object.id == restored.id)
        {
            prepared.objects.push_back(std::move(resolved.front()));
            continue;
        }

        const auto index = m_objectMapping.idToRuntimeIndex.at(object.id);
        prepared.objects.push_back({object.id, object.name, m_scene.GetSlots().GetValue(index),
            object.meshReference.empty()});
    }

    auto candidate = std::make_unique<FileSceneRuntime>();
    candidate->m_fileScene = m_fileScene;
    // The candidate replaces this runtime on acceptance, so it keeps the session's policies (composite hooks, read-only state).
    candidate->m_candidateValidator = m_candidateValidator;
    candidate->m_newEntityPolicy = m_newEntityPolicy;
    candidate->m_readOnlyReason = m_readOnlyReason;
    candidate->m_fileScene.ReplaceDocument(std::move(document));

    if (auto* owner = dynamic_cast<FileSceneAssetCatalog*>(&resolver); owner &&
        !owner->ValidateEditorBindings(candidate->m_fileScene.GetDocument(), prepared, errorMessage))
    {
        return nullptr;
    }

    // Continue this runtime's revision sequence so the adopted candidate reports the changed
    // membership, and install its forest in the same replacement as its new slots.
    candidate->m_hierarchy = m_hierarchy;
    SceneHierarchyTopology topology;
    std::vector<std::string_view> slotIDs;
    slotIDs.reserve(prepared.objects.size());

    for(const auto& object : prepared.objects)
    {
        slotIDs.push_back(object.id);
    }

    if(!PrepareCommitHierarchy(candidate->m_hierarchy, candidate->m_fileScene.GetDocument().objects, slotIDs,
        topology, errorMessage))
    {
        return nullptr;
    }

    if(!CommitPreparedEditorScene(prepared, candidate->m_fileScene.GetDocument(),
        candidate->m_scene, candidate->m_viewSettings, candidate->m_objectMapping, errorMessage, std::move(topology)))
    {
        return nullptr;
    }

    candidate->m_viewSettings.GetCamera() = m_viewSettings.GetCamera();
    // ECS phase 2: the candidate's document is final; its shadow is built now, before it can replace this runtime.
    candidate->CopyEcsShadowSession(*this);
    candidate->MirrorEcsShadow("PrepareObjectRestoration");
    return candidate;
}

bool FileSceneRuntime::CaptureObjectDeletionSnapshot(std::string_view objectID,
    SceneObjectDocument& object, size_t& documentIndex, std::string* errorMessage) const
{
    SceneDocument captured;

    if(!m_fileScene.HasDocument() ||
        !CaptureLiveDocument(captured, errorMessage))
    {
        return false;
    }

    const auto found = std::find_if(captured.objects.begin(), captured.objects.end(),
        [objectID](const SceneObjectDocument& entry) { return entry.id == objectID; });

    if(found == captured.objects.end())
    {
        return AssignmentError(errorMessage, "Deletion snapshot target no longer exists.");
    }

    documentIndex = static_cast<size_t>(found - captured.objects.begin());
    object = *found;
    return true;
}

namespace
{
    // Of ValidateSceneObjectComponents, only the Character Controller rule reads the transform.
    bool InspectionRuntimeTransformValid(const SceneObjectDocument& entry, const Transform& transform)
    {
        const auto finite = [](const Vector3& value)
        {
            return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
        };

        return finite(transform.position) && finite(transform.rotation) && finite(transform.scale) &&
            (!entry.characterController ||
                Physics::ValidateCharacterControllerTransform(*entry.characterController, transform));
    }

    // The scene-level fields CaptureSceneDocument substitutes from the runtime, validated without the objects.
    bool InspectionRuntimeHeaderValid(const SceneDocument& source, const SceneViewSettings& scene)
    {
        SceneDocument header;
        header.schemaVersion = source.schemaVersion;
        header.id = source.id;
        header.environmentReference = scene.GetEnvironmentReference();
        header.camera = source.camera;
        const Camera& camera = scene.GetCamera();
        header.camera.position = camera.GetPosition();
        header.camera.target = camera.GetTarget();
        header.camera.verticalFov = camera.GetVerticalFov();
        header.camera.nearPlane = camera.GetNearPlane();
        header.camera.farPlane = camera.GetFarPlane();
        header.lightingSettings = scene.GetLightingSettings();
        header.camera.exposure = scene.GetViewportExposure();
        return ValidateSceneDocument(header);
    }
}

bool FileSceneRuntime::CaptureObjectInspection(std::string_view objectID, SceneObjectDocument& object) const
{
    if(!m_fileScene.HasDocument())
    {
        return false;
    }

    // ECS phase 8 (8k-3c): the live document (registry extraction).
    const auto liveSource = GetLiveDocument();
    const SceneDocument& source = *liveSource;

    // Connected branches validate their transforms against the runtime transforms as a forest; keep the full capture.
    if(std::any_of(source.objects.begin(), source.objects.end(),
        [](const SceneObjectDocument& entry) { return !entry.parentID.empty(); }))
    {
        size_t documentIndex = 0;
        return CaptureObjectDeletionSnapshot(objectID, object, documentIndex);
    }

    // CaptureSceneDocument's checks in its order. Its second validation sees the source with the runtime environment,
    // camera, light and transforms in place; every other field is the source's, already validated here.
    const auto& objects = m_scene.GetSlots();
    const auto& mapping = m_objectMapping;

    if(!ValidateSceneDocument(source) || !mapping.committed ||
        mapping.structureRevision != m_scene.GetStructureRevision() || m_scene.GetAuthoredSlotCount() != source.objects.size() ||
        mapping.idToRuntimeIndex.size() != source.objects.size() || m_scene.GetSlots().GetCommittedBindings().size() != objects.size())
    {
        return false;
    }

    std::vector<bool> visited(objects.size(), false);
    const SceneObjectDocument* inspected = nullptr;
    size_t inspectedIndex = 0;

    for(const SceneObjectDocument& entry : source.objects)
    {
        const auto found = mapping.idToRuntimeIndex.find(entry.id);

        if(found == mapping.idToRuntimeIndex.end() || found->second >= objects.size() || visited[found->second] ||
            !m_scene.IsSlotLive(found->second) || m_scene.IsRuntimeSlot(found->second))
        {
            return false;
        }

        const size_t index = found->second;
        visited[index] = true;

        if(!MatchesCommittedSceneObjectBindings(entry, objects.GetBinding(index), m_scene.GetSlots().GetCommittedBinding(index)) ||
            !InspectionRuntimeTransformValid(entry, objects.GetLocalTransform(index)))
        {
            return false;
        }

        if(!inspected && entry.id == objectID)
        {
            inspected = &entry;
            inspectedIndex = index;
        }
    }

    if(!inspected || !InspectionRuntimeHeaderValid(source, m_viewSettings))
    {
        return false;
    }

    object = *inspected;
    object.transform = objects.GetLocalTransform(inspectedIndex);
    return true;
}

// The pre-revision inspection (one whole-scene validation and a capture per call). Packaged archive activations still use it, and
// the Debug cross-check (ENGINE_DIAG_METADATA_CROSSCHECK) compares every fast inspection with it.
bool FileSceneRuntime::InspectSelectedObjectFully(RenderObjectID runtimeIndex, SceneObjectMetadata& metadata,
    SceneObjectDocument& object) const
{
    if(!m_fileScene.HasDocument())
    {
        return false;
    }

    // ECS phase 8 (8k-3c): the live document (registry extraction).
    const auto liveSource = GetLiveDocument();
    const SceneDocument& source = *liveSource;

    // Archive and hierarchy documents carry checks the flat pass below does not repeat; compose the two reads.
    if(m_archiveScene || std::any_of(source.objects.begin(), source.objects.end(),
        [](const SceneObjectDocument& entry) { return !entry.parentID.empty(); }))
    {
        const auto current = GetObjectMetadata(runtimeIndex);

        if(!current || !CaptureObjectInspection(current->objectID, object))
        {
            return false;
        }

        metadata = *current;
        return true;
    }

    // GetObjectMetadata's checks, then CaptureObjectInspection's runtime checks, sharing one document validation and
    // one mapping/binding traversal. Both reads validate the same document, mapping and bindings.
    const auto& objects = m_scene.GetSlots();
    const auto& mapping = m_objectMapping;

    if(!mapping.committed || mapping.structureRevision != m_scene.GetStructureRevision() ||
        runtimeIndex >= objects.size() || source.objects.size() != m_scene.GetAuthoredSlotCount() ||
        mapping.idToRuntimeIndex.size() != source.objects.size() || m_scene.GetSlots().GetCommittedBindings().size() != objects.size() ||
        m_scene.GetSlots().GetBindingRevisions().size() != objects.size() || !ValidateSceneDocument(source))
    {
        return false;
    }

    std::vector<bool> visited(objects.size(), false);
    const SceneObjectDocument* selected = nullptr;

    for(const SceneObjectDocument& entry : source.objects)
    {
        const auto found = mapping.idToRuntimeIndex.find(entry.id);

        if(found == mapping.idToRuntimeIndex.end() || found->second >= objects.size() || visited[found->second] ||
            !m_scene.IsSlotLive(found->second) || m_scene.IsRuntimeSlot(found->second))
        {
            return false;
        }

        const size_t index = found->second;
        visited[index] = true;

        if(!MatchesCommittedSceneObjectBindings(entry, objects.GetBinding(index), m_scene.GetSlots().GetCommittedBinding(index)) ||
            !InspectionRuntimeTransformValid(entry, objects.GetLocalTransform(index)))
        {
            return false;
        }

        if(index == runtimeIndex)
        {
            selected = &entry;
        }
    }

    if(!selected || !InspectionRuntimeHeaderValid(source, m_viewSettings))
    {
        return false;
    }

    metadata = SceneObjectMetadata{selected->name, selected->meshReference, selected->materialReference,
        selected->id, source.id, runtimeIndex, m_instanceIdentity, mapping.structureRevision,
        selected->materialSlotBindings, m_scene.GetSlots().GetBindingRevision(runtimeIndex)};
    object = *selected;
    object.transform = objects.GetLocalTransform(runtimeIndex);
    return true;
}

// Revised S0.3: one object read through the validated index (no whole-scene validation, no scene capture). The returned object is
// a copy of that one validated document object with its runtime transform, the same fields the capture returned for it.
bool FileSceneRuntime::InspectSelectedObject(RenderObjectID runtimeIndex, SceneObjectMetadata& metadata,
    SceneObjectDocument& object) const
{
    if(!m_fileScene.HasDocument() || m_archiveScene)
    {
        return InspectSelectedObjectFully(runtimeIndex, metadata, object);
    }

    const auto current = GetObjectMetadata(runtimeIndex);
    Ecs::Entity selected = Ecs::NullEntity;

    if(!current || !ValidateObjectMetadataState(runtimeIndex, selected, nullptr) || selected == Ecs::NullEntity)
    {
        return false;
    }

    // ECS phase 8 (8k-3a): the inspected object is the entity's; ECS phase 5: its live authored local from the registry.
    std::optional<SceneObjectDocument> inspected = ExtractAuthoredObject(selected);

    if(!inspected)
    {
        return false;
    }

    const Transform* registryLocal = GetRegistryLocalTransform(inspected->id);
    const Transform& local = registryLocal ? *registryLocal : m_scene.GetSlots().GetLocalTransform(runtimeIndex);

    if(!InspectionRuntimeTransformValid(*inspected, local) || !InspectionRuntimeHeaderValid(*GetSceneSettings(), m_viewSettings))
    {
        return false;
    }

    metadata = *current;
    object = std::move(*inspected);
    object.transform = local;

#ifndef NDEBUG
    static const bool crossCheck = std::getenv("ENGINE_DIAG_METADATA_CROSSCHECK") != nullptr;

    if(crossCheck)
    {
        SceneObjectMetadata fullMetadata;
        SceneObjectDocument fullObject;
        const bool full = InspectSelectedObjectFully(runtimeIndex, fullMetadata, fullObject);
        SceneDocument left;
        SceneDocument right;
        left.objects = {object};
        right.objects = {fullObject};
        assert(!full || (fullMetadata.objectID == metadata.objectID && SceneDocumentsEqual(left, right)) &&
            "fast inspection differs from the full inspection");
    }
#endif

    return true;
}

std::optional<PresentationTransform> FileSceneRuntime::GetObjectPresentation(
    const SceneObjectMetadata& identity, std::string* errorMessage) const
{
    const auto current = GetObjectMetadata(identity.objectID, errorMessage);
    if (!current)
    {
        return std::nullopt;
    }
    if (current->sceneID != identity.sceneID || current->runtimeIdentity != identity.runtimeIdentity ||
        current->structureRevision != identity.structureRevision || current->runtimeIndex != identity.runtimeIndex ||
        current->bindingRevision != identity.bindingRevision)
    {
        if (errorMessage)
        {
            *errorMessage = "Presentation read belongs to a stale scene object or binding.";
        }
        return std::nullopt;
    }

    return m_scene.GetSlots().GetPresentationTransform(current->runtimeIndex);
}

bool FileSceneRuntime::SyncTransformRegistry()
{
    return m_transformSystem && m_transformSystem->SyncNow(m_scene);
}
