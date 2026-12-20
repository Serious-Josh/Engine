#pragma once

#include "Scene/SceneIdentity.h"
#include "Scene/Camera.h"
#include "Scene/DirectionalLight.h"
#include "Scene/SceneLightingSettings.h"
#include "Scene/CameraExposure.h"
#include "Scene/RenderSlotTable.h"
#include "Scene/RenderSlotTable.h"

#include <cstddef>
#include <cstdint>
#include <vector>
#include <array>
#include <optional>
#include <span>
#include <string>

struct RenderObjectTransformUpdate
{
    RenderObjectID id;
    Transform transform;
};

// Runtime-slot form of a validated SceneHierarchy::Forest. Built by FileSceneRuntime from
// the object-ID mapping; slots are never document positions.
struct SceneHierarchyTopology
{
    std::vector<std::optional<RenderObjectID>> parentSlots;
    std::vector<RenderObjectID> parentBeforeChild;
    std::uint64_t hierarchyRevision = 0;
    // ECS phase 7 (7d, W-07 prerequisite): slots whose parent is a composite World's Local Level node. Such a Local root still
    // counts as a root for simulation: an accepted physics pose is its world (empty, or false, for every other slot).
    std::vector<bool> levelNodeChildren;

    bool IsLevelNodeChild(RenderObjectID slot) const noexcept
    {
        return slot < levelNodeChildren.size() && levelNodeChildren[slot];
    }
};

class Scene;

// ECS phase 5: the incremental transform path. When installed (every FileSceneRuntime), Scene
// passes every per-object transform change to the hook after its own argument checks; the hook evaluates only the changed
// entities' subtrees (SceneTransformSystem) and commits the results through Scene's per-slot helpers. Structural changes
// (replacement, topology install) keep Scene's whole evaluation.
class SceneTransformHook
{
    public:
    virtual ~SceneTransformHook() = default;

    // Authored locals (Editor edits). Validates every moved subtree first; false changes nothing.
    virtual bool SetLocalTransforms(Scene& scene, std::span<const RenderObjectTransformUpdate> updates) = 0;
    // AS.6B gameplay locals.
    virtual bool SetRuntimeLocal(Scene& scene, RenderObjectID id, const std::optional<Transform>& local, std::string* error) = 0;
    virtual void ClearRuntimeLocals(Scene& scene) noexcept = 0;
    // Physics presentation: prepare proves every descendant of a changed pose; commit applies it.
    virtual bool PreparePresentation(Scene& scene, std::span<const std::optional<Physics::Pose>> poses) = 0;
    virtual void CommitPresentation(Scene& scene, std::span<const std::optional<Physics::Pose>> poses, bool active) noexcept = 0;
    // After a successful render, once ClearChangedTransforms advanced the presentation history.
    virtual void HistoryAdvanced(Scene& scene) noexcept = 0;
};

class Scene
{
    public:
    Scene() = default;
    SceneIdentity GetIdentity() const noexcept { return m_identity; }

    Scene(const Scene&) = delete;
    Scene& operator=(const Scene&) = delete;

    RenderObjectID AddRenderObject(const RenderSlotValue& object);

    void ClearRenderObjects();

    // Inactive scenes only, after checked renderer release. Allocates dirty flags
    // before mutation, then replaces CPU object storage without further allocation.
    void ReplaceRenderObjects(std::vector<RenderSlotValue> objects);

    // Same contract plus a hierarchy topology for the new slots. The topology is validated and
    // every authored world evaluated before any state changes; rejection leaves the scene intact.
    // History initializes to the new worlds.
    bool ReplaceRenderObjects(std::vector<RenderSlotValue> objects, SceneHierarchyTopology topology,
        std::string* error);

    void SetRenderObjectTransform(
        RenderObjectID id,
        const Transform& transform);

    // Validate and allocate dirty-list capacity before changing any object.
    bool SetRenderObjectTransforms(std::span<const RenderObjectTransformUpdate> updates);

    const std::vector<RenderObjectID>& GetChangedTransforms() const noexcept
    {
        return m_slots.GetChangedTransforms();
    }

    // ECS phase 6 (6d): the per-slot render mask behind the per-level render mask (a Local Level hidden from rendering). All
    // slots render by default and nothing hides any yet (the hook). A hidden slot keeps its TLAS instance with mask 0 (the next
    // TLAS update writes it: the slot is marked as a changed transform) and the geometry pass skips it.
    void SetSlotsRendered(std::span<const RenderObjectID> slots, bool rendered);
    bool IsSlotRendered(RenderObjectID slot) const noexcept
    {
        return m_slots.IsSlotRendered(slot);
    }
    std::span<const std::uint8_t> GetHiddenSlots() const noexcept
    {
        return m_slots.GetHiddenSlots();
    }
    void ClearChangedTransforms();

    // ECS phase 5: null restores Scene's own whole-scene evaluation for per-object changes.
    void SetTransformHook(SceneTransformHook* hook) noexcept
    {
        m_transformHook = hook;
    }

    // The installed topology (runtime slots), for the transform system's checks.
    const SceneHierarchyTopology& GetHierarchyTopology() const noexcept
    {
        return m_hierarchy;
    }

    bool HasPhysicsPresentation() const noexcept { return m_physicsPresentationActive; }
    const std::vector<RenderObjectID>& GetChangedPresentationTransforms() const noexcept
    {
        return m_slots.GetChangedPresentationTransforms();
    }

    // Foliage wind (build/wind/RC_Brief.md step 3): the slot's sway this frame (a rotation about its root placed in front of its
    // presented world; null for none), set by the renderer's wind system before each render. Presentation only: never saved,
    // never part of a slot's value; a changed sway is a changed presentation transform (TLAS update, motion).
    void SetWindSway(RenderObjectID slot, const Matrix4* sway)
    {
        m_slots.SetWindSway(slot, sway);
    }

    uint64_t GetStructureRevision() const;
    // ECS phase 6 (6f): advances with every transform change (MarkTransformDirty); a deferred replay compares it to refuse a
    // scene that changed after the replay was prepared.
    std::uint64_t GetContentRevision() const noexcept
    {
        return m_contentRevision;
    }

    // ECS phase 6 stable slots. A render-object index (RenderObjectID, the TLAS InstanceID) is a slot: live (presents a document
    // object), tombstoned (its object was deleted; inert: no mesh, no material, a root, until the GPU work that used it is done)
    // or free (retired, reusable). Slots never move, so deleting an object shifts nothing. Every loaded scene starts with every
    // slot live, in document order.
    using SlotState = RenderSlotTable::SlotState;

    SlotState GetSlotState(RenderObjectID id) const noexcept
    {
        return m_slots.GetSlotState(id);
    }

    bool IsSlotLive(RenderObjectID id) const noexcept
    {
        return m_slots.IsSlotLive(id);
    }

    std::size_t GetLiveSlotCount() const noexcept
    {
        return m_slots.GetLiveSlotCount();
    }

    // ECS phase 8 (8j): a live slot can present a gameplay-spawned runtime entity instead of an authored object. Runtime slots
    // never reach the authored mapping, saves or the Editor; taking and releasing one advances the runtime-slot revision, never the
    // structure revision (the authored caches stay valid).
    bool IsRuntimeSlot(RenderObjectID id) const noexcept
    {
        return m_slots.IsRuntimeSlot(id);
    }

    std::size_t GetRuntimeSlotCount() const noexcept
    {
        return m_slots.GetRuntimeSlotCount();
    }

    // The live slots that present authored objects.
    std::size_t GetAuthoredSlotCount() const noexcept
    {
        return m_slots.GetLiveSlotCount() - m_slots.GetRuntimeSlotCount();
    }

    std::uint64_t GetRuntimeSlotRevision() const noexcept
    {
        return m_slots.GetRuntimeSlotRevision();
    }

    // ECS phase 9 (9e-7): kept as slots change state (an insertion batch no longer counts every slot).
    std::size_t CountFreeSlots() const noexcept
    {
        return m_slots.CountFreeSlots();
    }

    // Revision of the installed hierarchy topology; 0 when the scene is flat.
    std::uint64_t GetHierarchyRevision() const noexcept
    {
        return m_hierarchy.hierarchyRevision;
    }

    bool HasHierarchy() const noexcept
    {
        return !m_hierarchy.parentSlots.empty();
    }

    // Every object's authored world, by slot: what the document describes, without physics presentation poses or gameplay-only runtime
    // locals. Roots use their transform's model matrix; parented objects are evaluated through the hierarchy exactly as authored
    // validation evaluates them (EvaluateHierarchyEdit). Outside gameplay it equals the presented world bit for bit. Acoustic validity
    // (probe and bake fingerprints) reads this, so a physics pose's rounding never makes generated or baked data look stale.
    bool ComputeAuthoredWorlds(std::vector<Matrix4>& worlds, std::string* error = nullptr) const;

    // True when the installed hierarchy gives this slot a parent.
    bool HasHierarchyParent(RenderObjectID id) const noexcept
    {
        return id < m_hierarchy.parentSlots.size() && m_hierarchy.parentSlots[id].has_value();
    }

    // The slot of this slot's parent; nothing for a root.
    std::optional<RenderObjectID> GetHierarchyParent(RenderObjectID id) const noexcept
    {
        return HasHierarchyParent(id) ? m_hierarchy.parentSlots[id] : std::nullopt;
    }

    // ECS phase 9 (9h-5): the render slots (bindings, placement, presentation, states, mask, change lists). Every reader outside
    // Scene reads slots here.
    const RenderSlotTable& GetSlots() const noexcept
    {
        return m_slots;
    }

    // Debug: the table's invariants (RenderSlotTable::CheckInvariants) and the hierarchy covering its slots. Always true in
    // Release builds.
    bool CheckSlotTable(std::string* error = nullptr) const;

    // ECS phase 9 (9a-2): the slot binding write API. Every change to a live slot's binding (mesh, material, deferred flag,
    // per-slot materials) goes through these; with the ECS check on (Debug), ClearChangedTransforms compares every slot's
    // binding with the last one written here and logs any other write.
    void SetSlotBinding(RenderObjectID slot, RenderSlotBinding binding);
    void SetSlotMesh(RenderObjectID slot, Mesh* mesh);
    void SetSlotMaterial(RenderObjectID slot, Material* material);
    void SetSlotMaterialsDeferred(RenderObjectID slot, bool deferred);
    void SwapSlotMaterials(RenderObjectID slot, std::map<std::string, Material*>& materials);
    // An in-place change to a slot's binding (`edit(RenderSlotBinding&)`), for publications that must not allocate (swaps,
    // fallback updates). The Debug mirror copies the result.
    template <typename Edit>
    void EditSlotBinding(RenderObjectID slot, Edit&& edit)
    {
        edit(m_slots.m_bindings[slot]);
        NoteBindingWrite(slot);
#ifndef NDEBUG
        m_bindingMirror[slot] = m_slots.m_bindings[slot];
#endif
    }
    // ECS phase 9 (9h-7): a slot's committed binding and binding revision (RenderSlotTable::GetCommittedBinding), changed in place
    // by the runtime's commits and residency and material publications.
    RenderSlotBinding& MutableCommittedBinding(RenderObjectID slot) noexcept
    {
        return m_slots.m_committedBindings[slot];
    }

    std::uint64_t& MutableBindingRevision(RenderObjectID slot) noexcept
    {
        return m_slots.m_bindingRevisions[slot];
    }

    // A new value for a slot (in-place create, slot reuse and their rollback): the whole object, as a plain assignment.
    void PlaceSlotObject(RenderObjectID slot, const RenderSlotValue& object);
    // True when every slot's binding is the last one the API (or a structural replacement) wrote. Debug only (always true
    // in Release builds).
    bool CheckSlotBindings(std::string* error = nullptr) const;

    // ECS phase 9 (9e-0): the binding journal. Every binding write above (and a tombstone) records its slot, so a reader that
    // knows the bindings as of a sequence (GetBindingSequence) lists the slots written since instead of comparing every slot.
    // A structural change (slots added, replaced or cleared) resets it; a reader older than the reset, or more writes back than
    // the journal holds, is not answered (false): it compares every slot instead.
    std::uint64_t GetBindingSequence() const noexcept
    {
        return m_bindingSequence;
    }

    // The slots written since `since` (sorted, each once), or false when the journal cannot answer.
    bool CollectBindingWrites(std::uint64_t since, std::vector<RenderObjectID>& slots) const;

    // Whether a table by slot taken at this structure revision still holds for every slot that was not written since (objects only
    // came and went in place). Slots may have been added at the end.
    bool StructureKeptSlots(std::uint64_t since) const noexcept
    {
        return since == m_structureRevision || (since >= m_structureKeptSince && m_structureKeptThrough == m_structureRevision);
    }
    // Harnesses: a smaller journal (0 answers nothing), to force the overflow fallback.
    void SetBindingJournalCapacityForTesting(std::size_t capacity);

    bool HasRenderableMeshes() const noexcept
    {
        return m_slots.HasRenderableMeshes();
    }

    // ECS phase 9 (9h-3): camera, viewport exposure, lighting settings, environment reference and the demo sun moved to
    // SceneViewSettings, owned by the scene's owner.

    private:
    friend class FileSceneRuntime;
    // ECS phase 5: the per-slot commit helpers below.
    friend class SceneTransformSystem;
#if defined(ENGINE_HAS_VERIFICATION)
    friend class PresentationTransformVerification;
    // ECS phase 9 (9c-2): commits a moving presentation while a residency candidate is in flight.
    friend class ResidencyBatchVerification;
    friend class ColliderVisualizationVerification;
    friend class MarqueeSelectionVerification;
    friend class SceneHierarchyVerification;
    friend class ViewportGridSnapVerification;
    // ECS phase 9 (9e-0): tombstones a slot to check the binding journal.
    friend class SceneBindingJournalVerification;
    // ECS phase 9 (9h-5): drives every slot operation to compare the table with Scene's own values.
    friend class RenderSlotTableTests;
#endif
    // AS.6B gameplay-only local transform of an object without a simulation pose. Descendants
    // follow through hierarchy evaluation, which is proven valid before anything changes.
    // nullopt removes it. Authored transforms and authored hierarchy validation never see it.
    bool SetRuntimeLocalTransform(RenderObjectID id, const std::optional<Transform>& local, std::string* error = nullptr);
    const std::optional<Transform>& GetRuntimeLocalTransform(RenderObjectID id) const;
    // Removes every runtime local transform (Game Play Stop); cannot fail.
    void ClearRuntimeLocalTransforms() noexcept;
    // Preparation allocates before acceptance and, for hierarchy scenes, proves that every
    // descendant world under these poses is valid. Commit only copies value types.
    bool PreparePresentationCommit(std::span<const std::optional<Physics::Pose>> poses = {});
    void CommitPresentation(std::span<const std::optional<Physics::Pose>> poses, bool active) noexcept;

    // Installs a topology after evaluating every world under it. Rejection leaves the
    // committed topology, matrices, history and dirty lists unchanged. initializeHistory
    // sets previous = current, as for a newly committed scene.
    bool InstallHierarchy(SceneHierarchyTopology topology, bool initializeHistory, std::string* error,
        std::span<const RenderObjectTransformUpdate> updates = {});

    // Detaches every parented object. Its last presented world stays as previous history
    // until the next successful render. Capacity was reserved by InstallHierarchy.
    void ClearHierarchy() noexcept;

    // Where each candidate local transform and pose comes from during evaluation.
    struct HierarchyInputs
    {
        const std::vector<const Transform*>* localOverrides = nullptr;
        std::span<const std::optional<Physics::Pose>> poses;
        bool useCommittedPoses = true;
        // Gameplay runtime local transforms apply to rendered worlds, never to authored validation.
        bool useRuntimeLocals = true;
    };

    // Checks that the order is a parent-before-child permutation of every slot.
    static bool ValidateHierarchyTopology(const SceneHierarchyTopology& topology, size_t count,
        std::vector<bool>& hasChildren, bool& hasEdges, std::string* error);

    // The per-slot inputs an evaluation reads: authored locals, committed poses and gameplay locals (empty spans: none).
    struct HierarchySource
    {
        std::span<const Transform> locals;
        std::span<const std::optional<Physics::Pose>> poses;
        std::span<const std::optional<Transform>> runtimeLocals;
    };

    HierarchySource CommittedSource() const noexcept
    {
        return {m_slots.m_locals, m_slots.m_poses, m_slots.m_runtimeLocals};
    }

    // Computes every slot's world into `worlds` in parent-before-child order. Reads only its
    // arguments, so candidates can be evaluated before they replace committed state.
    static bool EvaluateHierarchy(const HierarchySource& source, const SceneHierarchyTopology& topology,
        const std::vector<bool>& hasChildren, const HierarchyInputs& inputs, std::vector<Matrix4>& worlds,
        std::string* error) noexcept;

    // Validates both the authored candidate and, while poses are presented, the rendered one.
    bool EvaluateHierarchyEdit(std::string* error) noexcept;

    // Copies m_hierarchyWorlds into parented objects and marks changed slots dirty.
    void CommitHierarchyWorlds(bool initializeHistory) noexcept;
    void MarkTransformDirty(RenderObjectID id) noexcept;

    // Per-slot parts of the commits above, shared with the transform system (each exactly one slot's step of them):
    // one parented slot's evaluated world (CommitHierarchyWorlds without history initialization); an authored local
    // (SetRenderObjectTransforms); an accepted pose (CommitPresentation's loop body); a gameplay local after validation.
    void CommitParentedWorld(RenderObjectID slot, const Matrix4& world) noexcept;
    void AssignLocalTransform(RenderObjectID slot, const Transform& transform) noexcept;
    void ApplyPresentationPose(RenderObjectID slot, const std::optional<Physics::Pose>& pose) noexcept;
    void ApplyRuntimeLocal(RenderObjectID slot, const std::optional<Transform>& local) noexcept;

    // Debug only (the transform system's compare): every slot's world under the committed presentation inputs.
    bool EvaluatePresentedWorlds(std::vector<Matrix4>& worlds) const;

    SceneTransformHook* m_transformHook = nullptr;

    // Stable slots (above). TombstoneSlot makes a live slot inert and records the fence of the last frame that may still read
    // it; RetireSlots frees the tombstones whose fence completed; TakeFreeSlot returns the lowest free slot (deterministic reuse)
    // and marks it live. None of them allocates once the slot vectors exist.
    void TombstoneSlot(RenderObjectID id, std::uint64_t fence) noexcept;
    void RetireSlots(std::uint64_t completedFence) noexcept;
    std::optional<RenderObjectID> TakeFreeSlot() noexcept;
    // 8j: the lowest free slot, live as a runtime slot (TombstoneSlot ends it as for any slot).
    std::optional<RenderObjectID> TakeRuntimeSlot();
    // ECS phase 6 (6f): `count` free (inert) slots after the last, for in-place insertions when no free slot is left. The
    // installed hierarchy keeps its topology (the new slots are roots, evaluated last). Raises the structure revision.
    void AppendFreeSlots(std::size_t count);
    // ECS phase 7 (7g-3): new parented slots start their presentation history at their first hierarchy world.
    void StartHierarchyHistory(std::span<const RenderObjectID> slots) noexcept;
    // ECS phase 7 (7g-3): the edges of newly presented slots (`parents[i]` for `slots[i]`, nullopt for a root) added to the
    // installed topology without a whole evaluation: only the new slots' worlds are evaluated (from their parents' presented
    // worlds, parents first), with the whole evaluation's rules. Requires an installed hierarchy; false (nothing changed) when
    // an edge or world is invalid.
    bool InsertHierarchyEdges(std::span<const RenderObjectID> slots, std::span<const std::optional<RenderObjectID>> parents,
        std::string* error);
    void ResetSlotStates(std::size_t count);

    std::uint64_t m_contentRevision = 0;

    SceneHierarchyTopology m_hierarchy;
    std::vector<Matrix4> m_hierarchyWorlds;
    std::vector<const Transform*> m_hierarchyLocalOverrides;
    std::vector<bool> m_hierarchyHasChildren;
    bool m_physicsPresentationActive = false;
    // ECS phase 9 (9h-5, 9h-7): the slots, the only store (states, free list, mask, bindings, placement, change lists). The Write
    // helpers set one placement value of one slot.
    RenderSlotTable m_slots;
    void WriteLocal(RenderObjectID slot, const Transform& value) noexcept;
    void WritePreviousLocal(RenderObjectID slot, const Transform& value) noexcept;
    void WritePose(RenderObjectID slot, const std::optional<Physics::Pose>& value) noexcept;
    void WriteRuntimeLocal(RenderObjectID slot, const std::optional<Transform>& value) noexcept;
    void WritePreviousPresented(RenderObjectID slot, const std::optional<Matrix4>& value) noexcept;
    void WriteHierarchyWorld(RenderObjectID slot, const std::optional<Matrix4>& value) noexcept;
    void WritePreviousHierarchyWorld(RenderObjectID slot, const std::optional<Matrix4>& value) noexcept;
    // ECS phase 9 (9e-0): the binding journal (a ring of written slots: sequence s is entry s % size, for s in [floor, sequence)).
    static constexpr std::size_t BindingJournalCapacity = 4096;
    std::vector<RenderObjectID> m_bindingJournal = std::vector<RenderObjectID>(BindingJournalCapacity);
    std::uint64_t m_bindingSequence = 1;
    std::uint64_t m_bindingJournalFloor = 1;
    void NoteBindingWrite(RenderObjectID slot) noexcept;
    void ResetBindingJournal() noexcept;
#ifndef NDEBUG
    // ECS phase 9 (9a-2): every slot's binding as the write API last set it (CheckSlotBindings).
    std::vector<RenderSlotBinding> m_bindingMirror;
    void MirrorAllBindings();
#endif

    uint64_t m_structureRevision = 0;
    // Since this revision every structure change kept the slots in place.
    uint64_t m_structureKeptSince = 0;
    uint64_t m_structureKeptThrough = 0;
    // Structure changes that keep every other slot's content: the slots they touched are in the binding journal and the changed
    // transforms.
    void AdvanceStructureInPlace() noexcept;
    // ECS phase 9 (9h-2): see SceneIdentity.
    static SceneIdentity NextIdentity() noexcept;
    const SceneIdentity m_identity = NextIdentity();
};
