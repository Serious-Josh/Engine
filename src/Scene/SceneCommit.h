#pragma once

#include "Scene/PreparedScene.h"
#include "Scene/Scene.h"
#include "Scene/SceneViewSettings.h"
#include "Scene/SceneMeshResidency.h"

#include <string>
#include <unordered_map>

struct SceneObjectMapping
{
    std::unordered_map<std::string, RenderObjectID> idToRuntimeIndex;

    // ECS phase 9 (9h-7): the committed bindings and the per-object binding revisions are the slot table's columns
    // (RenderSlotTable::GetCommittedBinding, GetBindingRevision). Residency never changes the structural revision.
    std::uint64_t structureRevision = 0;
    // Whether a commit produced this mapping (for its runtime's own scene; was the committed Scene's identity).
    bool committed = false;
};

// Authored references/overrides belong to the document, including while pending.
// Do not infer an empty assignment from a null runtime mesh, or silently accept
// an uncommitted pointer/slot-map change as a residency transition.
// ECS phase 9 (9h-5): `runtime` is the slot's resident binding (a table row's, or a prepared object's).
inline bool MatchesCommittedSceneObjectBindings(const SceneObjectDocument& authored,
    const RenderSlotBinding& runtime, const RenderSlotBinding& committed)
{
    if(!(runtime == committed))
    {
        return false;
    }

    const auto residency = GetSceneMeshResidency(authored.meshReference, runtime.mesh);

    if(!residency)
    {
        return false;
    }

    return *residency != SceneMeshResidency::Empty || runtime.slotMaterials.empty();
}

// Replaces the runtime scene contents with prepared data.
// Call only when the scene is not actively being used by the renderer.
// `hierarchy` addresses the new runtime slots (slot i = prepared.objects[i]); empty = flat.
// It is evaluated before the scene changes, so a rejected hierarchy leaves the scene intact.
// ECS phase 9 (9h-3): `settings` (the scene owner's) receives the prepared camera, lighting, exposure and environment.
bool CommitPreparedScene(
    const PreparedScene& prepared,
    Scene& scene,
    SceneViewSettings& settings,
    SceneObjectMapping& mapping,
    std::string* errorMessage = nullptr,
    SceneHierarchyTopology hierarchy = {});

// Separate pending-only transaction. Same inactive scene / checked GPU-safety
// precondition as full commit. Use FileSceneRuntime::CommitMetadata for catalog
// revalidation. No geometry upload or renderer publication occurs here.
// T-15: `documentValidated` when the caller has just validated exactly this document (PrepareSceneMetadata in the same call):
// its persistence validation is not run a second time.
bool CommitPreparedMetadataScene(const PreparedMetadataScene& prepared, Scene& scene, SceneViewSettings& settings,
    SceneObjectMapping& mapping, std::string* errorMessage = nullptr, SceneHierarchyTopology hierarchy = {},
    bool documentValidated = false);

// Editor-only replacement: validates each prepared binding against the authored
// document. Resident borrows must come from retained catalog geometry; pending
// slots contain exactly authored overrides. Same inactive/GPU-safe precondition.
bool CommitPreparedEditorScene(const PreparedScene& prepared, const SceneDocument& document,
    Scene& scene, SceneViewSettings& settings, SceneObjectMapping& mapping, std::string* errorMessage = nullptr,
    SceneHierarchyTopology hierarchy = {});
