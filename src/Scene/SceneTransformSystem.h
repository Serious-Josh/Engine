#pragma once

// ECS phase 5: the transform system. Every per-object transform change of a file-backed scene (an Editor local, a gameplay
// runtime local, an accepted physics pose) marks its entity dirty; the system evaluates only the dirty entities' subtrees, in
// parent-before-child order through the registry's Children links, with Scene's own composition functions
// (Physics::ComposeRuntimeModelMatrix for a posed root, Transform::GetModelMatrix for other roots,
// SceneHierarchy::EvaluateChildWorld for children), so every world is bit-identical to Scene's whole evaluation. Results go to
// WorldTransform and, for parented objects, to the render objects through Scene's per-slot commit; their history advances in
// Scene::ClearChangedTransforms as before.
//
// Registry state (SceneEcsComponents.h): LocalTransform (authored, live), RuntimeLocalTransform, SimulationPose, WorldTransform,
// Children, RenderSlot, LevelRoot. It is rebuilt (one pass) when the scene's structure or topology changes; structural edits
// themselves keep Scene's whole evaluation (phase 6).
//
// Scene keeps its own whole evaluation for scenes without a registry (procedural demos), for structural changes, and as the
// fallback when the registry cannot be brought in line with the scene. In Debug, after every successful render each render
// object's presented world is compared bit for bit with Scene's whole evaluation; a difference is an ECS mismatch (verifier
// builds exit 3).

#include "Ecs/Entity.h"
#include "Scene/Scene.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

class FileSceneRuntime;

class SceneTransformSystem final : public SceneTransformHook
{
    public:
    explicit SceneTransformSystem(FileSceneRuntime& runtime) noexcept
        : m_runtime(runtime)
    {
    }

    bool SetLocalTransforms(Scene& scene, std::span<const RenderObjectTransformUpdate> updates) override;
    bool SetRuntimeLocal(Scene& scene, RenderObjectID id, const std::optional<Transform>& local, std::string* error) override;
    void ClearRuntimeLocals(Scene& scene) noexcept override;
    bool PreparePresentation(Scene& scene, std::span<const std::optional<Physics::Pose>> poses) override;
    void CommitPresentation(Scene& scene, std::span<const std::optional<Physics::Pose>> poses, bool active) noexcept override;
    void HistoryAdvanced(Scene& scene) noexcept override;

    // ECS phase 6 light extract: the slots whose presented world changed since the last call (each once). False when that is
    // not known (a resync or Scene's own path ran since): the caller must then treat every slot as changed.
    bool TakeLightingChanges(std::vector<RenderObjectID>& slots);

    // ECS phase 8 (8k-3a): the authored entity a slot presents (NullEntity for a tombstoned or free slot, or when the registry
    // cannot be synced with the scene).
    Ecs::Entity EntityOfSlot(Scene& scene, RenderObjectID slot);
    // ECS phase 6 (6c): the same feed for a second consumer, the Editor's light wireframes.
    bool TakeWireframeChanges(std::vector<RenderObjectID>& slots);

    // Decal phase P0: the same feed for the decal capture (FileSceneRuntime::CaptureSceneDecals), on its own schedule.
    bool TakeDecalChanges(std::vector<RenderObjectID>& slots);

    // ECS phase 6 (6b), around an in-place deletion of a parent-closed set of slots: before their entities are destroyed, unlinks
    // the deleted roots from their surviving parents' child lists; after, forgets the slots and adopts the scene's new structure,
    // without a resync.
    void UnlinkSlots(std::span<const RenderObjectID> slots) noexcept;
    void OnSlotsTombstoned(Scene& scene, std::span<const RenderObjectID> slots) noexcept;
    // A new root entity presented by `slot` (6b in-place creation): its transform state, without a resync.
    void OnSlotCreated(Scene& scene, RenderObjectID slot, Ecs::Entity entity) noexcept;
    // ECS phase 9 (9g-5): Sync on request (FileSceneRuntime::SyncTransformRegistry), before the first presented frame.
    bool SyncNow(Scene& scene) noexcept
    {
        return Sync(scene);
    }
    // ECS phase 6 (6f): the scene gained free slots (Scene::AppendFreeSlots); its structure revision is adopted.
    void OnSlotsAppended(Scene& scene) noexcept;
    // ECS phase 8 (incremental reorder): the scene's hierarchy revision advanced without any edge, slot or world changing (a sibling
    // order move); adopted without a resync.
    void OnHierarchyReordered(Scene& scene) noexcept;

    private:
    // Which inputs an evaluation reads.
    enum class Mode
    {
        // The document's locals only (validation of authored edits: no poses, no gameplay locals).
        Authored,
        // What is rendered: accepted poses on roots, gameplay locals, authored locals otherwise.
        Presented
    };

    // A candidate input replacing the committed one for one entity.
    struct Override
    {
        Ecs::Entity entity;
        const Transform* local = nullptr;
        // Presented mode: the gameplay local to use (nullopt: none) when `replacesRuntimeLocal`.
        bool replacesRuntimeLocal = false;
        std::optional<Transform> runtimeLocal;
        // Presented mode: the pose to use when `replacesPose`.
        bool replacesPose = false;
        std::optional<Physics::Pose> pose;
    };

    struct Evaluated
    {
        Ecs::Entity entity;
        RenderObjectID slot = 0;
        Matrix4 world;
    };

    // Brings the registry's transform state up to date with the scene's structure; false when it cannot (the caller then uses
    // Scene's own path).
    bool Sync(Scene& scene) noexcept;
    // The topmost of `entities`: those without an ancestor among them.
    void SubtreeRoots(std::span<const Ecs::Entity> entities, std::vector<Ecs::Entity>& roots) const;
    // Every world of the subtrees of `roots` under `mode` with `overrides`, parents first. Nullptr on success, else the reason.
    const char* Evaluate(Scene& scene, std::span<const Ecs::Entity> roots, Mode mode, std::span<const Override> overrides,
        std::vector<Evaluated>& worlds) const;
    // The world of `entity`'s parent under `mode` (authored: recomposed along the ancestor chain).
    const char* ParentWorld(Ecs::Entity entity, Mode mode, Matrix4& world) const;
    // Commits evaluated worlds: render objects of parented slots and WorldTransform. Cannot fail.
    void CommitWorlds(Scene& scene, std::span<const Evaluated> worlds) noexcept;
    void MarkWorldChanged(Ecs::Entity entity, RenderObjectID slot) noexcept;
    // Scene's own path for one call, with the hook detached.
    template<typename Call>
    auto WithoutHook(Scene& scene, Call&& call);
    void CompareWithWholeEvaluation(Scene& scene) noexcept;

    FileSceneRuntime& m_runtime;

    struct SyncKey
    {
        const void* shadow = nullptr;
        std::uint64_t generation = 0;
        std::uint64_t structureRevision = 0;
        std::uint64_t hierarchyRevision = 0;
        std::uint64_t mappingRevision = 0;
        std::size_t entities = 0;
        bool operator==(const SyncKey&) const = default;
    };

    std::optional<SyncKey> m_synced;
    // The last state a full pass failed for; cleared by the next successful pass.
    std::optional<SyncKey> m_failed;
    std::vector<Ecs::Entity> m_entityBySlot;
    // Slots whose WorldTransform changed since the last history advance.
    std::vector<RenderObjectID> m_worldChanged;
    std::vector<bool> m_worldChangedFlag;
    // The same for the lighting capture, which consumes it on its own schedule.
    std::vector<RenderObjectID> m_lightingChanged;
    std::vector<bool> m_lightingChangedFlag;
    bool m_lightingChangesKnown = false;
    std::vector<RenderObjectID> m_wireframeChanged;
    std::vector<bool> m_wireframeChangedFlag;
    bool m_wireframeChangesKnown = false;
    std::vector<RenderObjectID> m_decalChanged;
    std::vector<bool> m_decalChangedFlag;
    bool m_decalChangesKnown = false;
    // PreparePresentation's evaluation, applied by the matching CommitPresentation.
    std::vector<RenderObjectID> m_preparedPoseSlots;
    std::vector<std::optional<Physics::Pose>> m_preparedPoses;
    std::vector<Evaluated> m_preparedWorlds;
    bool m_prepared = false;
};
