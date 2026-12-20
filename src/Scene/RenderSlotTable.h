#pragma once

#include "Math/Matrix4.h"
#include "Physics/RuntimePoseSnapshot.h"
#include "Renderer/RenderSlotBinding.h"
#include "Scene/PresentationTransform.h"
#include "Scene/Transform.h"

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

class Mesh;
struct Material;

using RenderObjectID = std::size_t;

// ECS phase 9 (9h-7): a slot's value before it is a live slot (a prepared or candidate object, a donor copy, a structural insert):
// its resident binding and authored local, and the local its history starts from. Live slots are the table's columns; this
// replaces RenderSlotValue.
struct RenderSlotValue
{
    RenderSlotValue() = default;
    explicit RenderSlotValue(RenderSlotBinding initialBinding, const Transform& placement = {}) :
        binding(std::move(initialBinding)), transform(placement), previousTransform(placement) {}

    const RenderSlotBinding& GetBinding() const noexcept
    {
        return binding;
    }

    Mesh* GetMesh() const noexcept
    {
        return binding.mesh;
    }

    Material* GetMaterial() const noexcept
    {
        return binding.material;
    }

    bool AreMaterialsDeferred() const noexcept
    {
        return binding.materialsDeferred;
    }

    const std::map<std::string, Material*>& GetSlotMaterials() const noexcept
    {
        return binding.slotMaterials;
    }

    Material* GetSlotMaterial(const std::string& slotID) const noexcept
    {
        return binding.GetSlotMaterial(slotID);
    }

    // A copy of this value with another binding.
    RenderSlotValue WithBinding(RenderSlotBinding replacement) const
    {
        RenderSlotValue copy = *this;
        copy.binding = std::move(replacement);
        return copy;
    }

    RenderSlotBinding binding;
    Transform transform;
    Transform previousTransform;
};

// ECS phase 9 (9h-5): a scene's render slots as parallel columns, indexed by slot (the TLAS InstanceID). It holds each slot's
// resident binding, its authored and presented placement and their history, the slot states and free list, the render mask, and
// the change lists the frame boundary clears.
//
// The only store of a scene's slots (ECS phase 9, 9h-7: Scene's own copy is gone). Scene owns the table and drives its slot
// operations; CheckInvariants runs at every Debug frame boundary; RenderSlotTableTests holds golden digests of every column
// across its operation sequence.
class RenderSlotTable;

// One slot of a RenderSlotTable as a read-only row (what `table[slot]` and iteration give): the slot's columns by the same names
// RenderSlotValue used. Non-owning; valid while the table is unchanged.
class RenderSlotRow
{
public:
    RenderSlotRow(const RenderSlotTable& table, RenderObjectID slot) noexcept : m_table(&table), m_slot(slot) {}

    RenderObjectID GetSlot() const noexcept
    {
        return m_slot;
    }

    inline const RenderSlotBinding& GetBinding() const noexcept;
    inline Mesh* GetMesh() const noexcept;
    inline Material* GetMaterial() const noexcept;
    inline bool AreMaterialsDeferred() const noexcept;
    inline const std::map<std::string, Material*>& GetSlotMaterials() const noexcept;
    inline Material* GetSlotMaterial(const std::string& materialSlot) const noexcept;
    inline const Transform& GetLocalTransform() const noexcept;
    inline const Transform& GetPreviousLocalTransform() const noexcept;
    inline const std::optional<Physics::Pose>& GetPhysicsPresentationPose() const noexcept;
    inline PresentationTransform GetPresentationTransform() const;
    inline Matrix4 GetPresentationModel() const;

private:
    const RenderSlotTable* m_table;
    RenderObjectID m_slot;
};

class RenderSlotTable
{
public:
    enum class SlotState : std::uint8_t
    {
        Live,
        Tombstoned,
        Free
    };

    std::size_t Count() const noexcept
    {
        return m_bindings.size();
    }

    bool Empty() const noexcept
    {
        return m_bindings.empty();
    }

    // The range interface (size, empty, rows by slot, range-for over every slot's RenderSlotRow).
    std::size_t size() const noexcept
    {
        return m_bindings.size();
    }

    bool empty() const noexcept
    {
        return m_bindings.empty();
    }

    RenderSlotRow operator[](RenderObjectID slot) const noexcept
    {
        return {*this, slot};
    }

    class Iterator
    {
    public:
        using iterator_category = std::input_iterator_tag;
        using value_type = RenderSlotRow;
        using difference_type = std::ptrdiff_t;
        using pointer = void;
        using reference = RenderSlotRow;

        Iterator() = default;
        Iterator(const RenderSlotTable& table, RenderObjectID slot) noexcept : m_table(&table), m_slot(slot) {}

        RenderSlotRow operator*() const noexcept
        {
            return {*m_table, m_slot};
        }

        Iterator& operator++() noexcept
        {
            ++m_slot;
            return *this;
        }

        Iterator operator++(int) noexcept
        {
            Iterator before = *this;
            ++m_slot;
            return before;
        }

        bool operator==(const Iterator& other) const noexcept = default;

    private:
        const RenderSlotTable* m_table = nullptr;
        RenderObjectID m_slot = 0;
    };

    Iterator begin() const noexcept
    {
        return {*this, 0};
    }

    Iterator end() const noexcept
    {
        return {*this, Count()};
    }

    // The resident binding (mesh, material, deferred flag, per-slot materials).
    const RenderSlotBinding& GetBinding(RenderObjectID slot) const noexcept
    {
        return m_bindings[slot];
    }

    std::span<const RenderSlotBinding> GetBindings() const noexcept
    {
        return m_bindings;
    }

    Mesh* GetMesh(RenderObjectID slot) const noexcept
    {
        return m_bindings[slot].mesh;
    }

    Material* GetMaterial(RenderObjectID slot) const noexcept
    {
        return m_bindings[slot].material;
    }

    bool AreMaterialsDeferred(RenderObjectID slot) const noexcept
    {
        return m_bindings[slot].materialsDeferred;
    }

    const std::map<std::string, Material*>& GetSlotMaterials(RenderObjectID slot) const noexcept
    {
        return m_bindings[slot].slotMaterials;
    }

    // The material of a mesh material slot: its per-slot binding, else the object's material.
    Material* GetSlotMaterial(RenderObjectID slot, const std::string& materialSlot) const noexcept
    {
        return m_bindings[slot].GetSlotMaterial(materialSlot);
    }

    // Whether any slot presents `mesh`.
    bool Presents(const Mesh* mesh) const noexcept;
    bool HasRenderableMeshes() const noexcept;

    // ECS phase 9 (9h-7): the binding each slot's committed object holds (its resident GPU borrows and material borrows as the
    // last commit or residency publication left them), and the slot's binding revision (advanced by every binding change; a
    // fresh commit starts at 1, an appended slot at 0). Per slot, so they follow slot reuse and tombstones.
    const RenderSlotBinding& GetCommittedBinding(RenderObjectID slot) const noexcept
    {
        return m_committedBindings[slot];
    }

    std::span<const RenderSlotBinding> GetCommittedBindings() const noexcept
    {
        return m_committedBindings;
    }

    std::uint64_t GetBindingRevision(RenderObjectID slot) const noexcept
    {
        return m_bindingRevisions[slot];
    }

    std::span<const std::uint64_t> GetBindingRevisions() const noexcept
    {
        return m_bindingRevisions;
    }

    // The authored local transform, and its value at the last frame boundary.
    const Transform& GetLocalTransform(RenderObjectID slot) const noexcept
    {
        return m_locals[slot];
    }

    const Transform& GetPreviousLocalTransform(RenderObjectID slot) const noexcept
    {
        return m_previousLocals[slot];
    }

    // The authored local whose model matrix GetPresentationTransform gives as the current (previous) one, or null where that
    // one comes from a hierarchy, a pose or a gameplay local.
    const Transform* GetPresentedLocal(RenderObjectID slot) const noexcept
    {
        return m_hierarchyWorlds[slot] || m_poses[slot] || m_runtimeLocals[slot] || HasWindSway(slot) ? nullptr :
            &m_locals[slot];
    }

    const Transform* GetPreviousPresentedLocal(RenderObjectID slot) const noexcept
    {
        return m_hierarchyWorlds[slot] || m_previousHierarchyWorlds[slot] || m_previousPresented[slot] ||
            HasWindSway(slot) ? nullptr : &m_previousLocals[slot];
    }

    // Foliage wind: for a swaying slot whose unswayed world is its authored local (no hierarchy, pose or gameplay local), that
    // local, and its sway now (null for none): its presented model is the sway times the local's model. Null otherwise.
    const Transform* GetSwayedLocal(RenderObjectID slot) const noexcept
    {
        return HasWindSway(slot) && !m_hierarchyWorlds[slot] && !m_poses[slot] && !m_runtimeLocals[slot] ? &m_locals[slot] :
            nullptr;
    }

    const Matrix4* GetCurrentWindSway(RenderObjectID slot) const noexcept
    {
        return slot < m_windState.size() && (m_windState[slot] & WindCurrent) != 0 ? &m_windSway[slot] : nullptr;
    }

    // The same at the last frame boundary: the previous local (where nothing else gave the previous world) and sway.
    const Transform* GetPreviousSwayedLocal(RenderObjectID slot) const noexcept
    {
        return HasWindSway(slot) && !m_hierarchyWorlds[slot] && !m_previousHierarchyWorlds[slot] && !m_previousPresented[slot] ?
            &m_previousLocals[slot] : nullptr;
    }

    const Matrix4* GetPreviousWindSway(RenderObjectID slot) const noexcept
    {
        return slot < m_windState.size() && (m_windState[slot] & WindPrevious) != 0 ? &m_previousWindSway[slot] : nullptr;
    }

    // Foliage wind (build/wind/RC_Brief.md step 3): whether the slot sways now or swayed at the last frame boundary. A swaying
    // slot presents its world with the sway in front (a rotation about its root), for every reader alike: raster, culling,
    // ray tracing and motion.
    bool HasWindSway(RenderObjectID slot) const noexcept
    {
        return slot < m_windState.size() && (m_windState[slot] & (WindCurrent | WindPrevious)) != 0;
    }

    // The physics pose presented for the slot (Play, a simulated body), else none.
    const std::optional<Physics::Pose>& GetPhysicsPresentationPose(RenderObjectID slot) const noexcept
    {
        return m_poses[slot];
    }

    // AS.6B gameplay-only local transform (never authored); exclusive with a pose.
    const std::optional<Transform>& GetRuntimeLocalTransform(RenderObjectID slot) const noexcept
    {
        return m_runtimeLocals[slot];
    }

    // The committed rendered world, current and previous. Parented slots present the Scene-evaluated hierarchy world; roots
    // compose their pose, gameplay local or authored local. (RenderSlotValue::GetPresentationTransform, per column.)
    PresentationTransform GetPresentationTransform(RenderObjectID slot) const;
    // The current model alone (no previous-model composition), for per-frame readers such as Editor overlays.
    Matrix4 GetPresentationModel(RenderObjectID slot) const;
    // Both without the wind's sway (where the sway pivots, for the wind system itself).
    PresentationTransform GetUnswayedPresentationTransform(RenderObjectID slot) const;
    Matrix4 GetUnswayedPresentationModel(RenderObjectID slot) const;

    // The slot's value as a new slot would take it: binding and authored local (a donor copy or a prepared candidate's value).
    RenderSlotValue GetValue(RenderObjectID slot) const;

    // Stable slots: live (presents an object), tombstoned (deleted, inert until the GPU work that used it is done) or free.
    SlotState GetSlotState(RenderObjectID slot) const noexcept
    {
        return slot < m_states.size() ? m_states[slot] : SlotState::Free;
    }

    bool IsSlotLive(RenderObjectID slot) const noexcept
    {
        return GetSlotState(slot) == SlotState::Live;
    }

    std::size_t GetLiveSlotCount() const noexcept
    {
        return m_liveSlots;
    }

    std::size_t CountFreeSlots() const noexcept
    {
        return m_freeSlotCount;
    }

    bool IsRuntimeSlot(RenderObjectID slot) const noexcept
    {
        return slot < m_runtimeSlots.size() && m_runtimeSlots[slot] != 0;
    }

    std::size_t GetRuntimeSlotCount() const noexcept
    {
        return m_runtimeSlotCount;
    }

    std::uint64_t GetRuntimeSlotRevision() const noexcept
    {
        return m_runtimeSlotRevision;
    }

    // The render mask: 1 for a slot hidden from rendering (empty: every slot renders).
    bool IsSlotRendered(RenderObjectID slot) const noexcept
    {
        return slot >= m_hidden.size() || m_hidden[slot] == 0;
    }

    std::span<const std::uint8_t> GetHiddenSlots() const noexcept
    {
        return m_hidden;
    }

    // The slots whose transform, binding or mask changed since the last frame boundary (TLAS updates, motion vectors), and the
    // slots whose presented model changed through a pose or a gameplay local.
    const std::vector<RenderObjectID>& GetChangedTransforms() const noexcept
    {
        return m_changedTransforms;
    }

    const std::vector<RenderObjectID>& GetChangedPresentationTransforms() const noexcept
    {
        return m_changedPresentation;
    }

private:
    friend class Scene;
    friend class SceneTransformSystem;
    // ECS phase 9 (9h-7): the golden digests read every column.
    friend class RenderSlotTableTests;

    // Structure (Scene's structural changes). Each takes the new slots' bindings and authored locals from `objects`, moving
    // the bindings out (the values keep none), with history equal to the locals and no presentation. Replace makes every slot
    // live, commits each binding at revision 1 (room for `objects.capacity()` slots, the commit's insertion headroom) and
    // reserves `changeCapacity` changed transforms (the hierarchy commit that follows). Add commits its binding at revision 1;
    // appended free slots have an empty committed binding at revision 0; Place leaves both to the caller. Replace and Clear
    // also clear the render mask, so a reused slot index never starts hidden.
    void Replace(std::vector<RenderSlotValue>& objects, std::size_t changeCapacity);
    void Add(RenderSlotValue& object);
    void Clear() noexcept;
    void AppendFree(std::size_t count);
    void Place(RenderObjectID slot, RenderSlotValue& object);

    // Slot states (Scene's TombstoneSlot, RetireSlots, TakeFreeSlot, TakeRuntimeSlot; none allocates once the columns exist).
    void ResetStates(std::size_t count);
    void ReserveTombstones(std::size_t slots);
    void ClearFreeState() noexcept;
    void ClearRuntimeSlots() noexcept;
    void ResizeRuntimeSlots();
    // The state part of a tombstone: inert binding and presentation, state, fence. False when the slot is not live.
    bool Tombstone(RenderObjectID slot, std::uint64_t fence) noexcept;
    void Retire(std::uint64_t completedFence) noexcept;
    std::optional<RenderObjectID> TakeFree() noexcept;
    void MarkRuntime(RenderObjectID slot) noexcept;
    // False when nothing changed.
    bool SetRendered(RenderObjectID slot, bool rendered);

    // Foliage wind (Scene::SetWindSway): the slot's sway this frame, null for none. A change marks the presentation dirty; the
    // sway becomes the previous one at AdvanceHistory. Structural changes drop the sway of the slots they touch.
    void SetWindSway(RenderObjectID slot, const Matrix4* sway);
    void ClearWindSway() noexcept;
    void DropWindSway(RenderObjectID slot) noexcept;
    void AdvanceWindSway() noexcept;

    // Change lists.
    bool MarkTransformDirty(RenderObjectID slot) noexcept;
    void MarkPresentationDirty(RenderObjectID slot) noexcept;
    // Marks only while the list has room (ClearRuntimeLocalTransforms' rule).
    void MarkPresentationDirtyWithinCapacity(RenderObjectID slot) noexcept;
    void ReserveChanges(std::size_t transforms, std::size_t presentation);

    // Debug: the columns' lengths, the counts against the slot states, the tombstone list and the change lists against their
    // flags. Always true in Release builds.
    bool CheckInvariants(std::string* error) const;

    // The frame boundary, after a successful render: every slot's presented history advances to its current world, the
    // changed slots' previous locals to their locals, and both change lists clear. (Scene::ClearChangedTransforms.)
    void AdvanceHistory() noexcept;

    // Columns.
    std::vector<RenderSlotBinding> m_bindings;
    std::vector<RenderSlotBinding> m_committedBindings;
    std::vector<std::uint64_t> m_bindingRevisions;
    std::vector<Transform> m_locals;
    std::vector<Transform> m_previousLocals;
    std::vector<std::optional<Physics::Pose>> m_poses;
    std::vector<std::optional<Transform>> m_runtimeLocals;
    std::vector<std::optional<Matrix4>> m_previousPresented;
    // H.3 derived values, written only by Scene's hierarchy commit; present only for parented slots. The previous value advances
    // only in AdvanceHistory and may outlive the current one for one render after detachment.
    std::vector<std::optional<Matrix4>> m_hierarchyWorlds;
    std::vector<std::optional<Matrix4>> m_previousHierarchyWorlds;
    // Foliage wind: per slot the current and previous sway (valid where m_windState's bits say: WindCurrent, WindPrevious),
    // sized on the first sway, and the listed slots (each that had a sway since the last frame boundary). Not part of a slot's
    // value: presentation only.
    static constexpr std::uint8_t WindCurrent = 1;
    static constexpr std::uint8_t WindPrevious = 2;
    // In m_windSlots (at most once).
    static constexpr std::uint8_t WindListed = 4;
    std::vector<Matrix4> m_windSway;
    std::vector<Matrix4> m_previousWindSway;
    std::vector<std::uint8_t> m_windState;
    std::vector<RenderObjectID> m_windSlots;

    // Slot states and the free list.
    std::vector<SlotState> m_states;
    std::vector<std::uint64_t> m_fences;
    std::vector<RenderObjectID> m_tombstoned;
    std::size_t m_freeSlotCount = 0;
    RenderObjectID m_freeSlotHint = 0;
    std::size_t m_liveSlots = 0;
    std::vector<std::uint8_t> m_runtimeSlots;
    std::size_t m_runtimeSlotCount = 0;
    std::uint64_t m_runtimeSlotRevision = 0;
    std::vector<std::uint8_t> m_hidden;

    // Change lists.
    std::vector<RenderObjectID> m_changedTransforms;
    std::vector<std::uint8_t> m_transformDirty;
    std::vector<RenderObjectID> m_changedPresentation;
    std::vector<std::uint8_t> m_presentationDirty;
    // Slots whose hierarchy world or presentation history was written since the history last advanced (repeats allowed): the only
    // ones it has to move on. All of them when the list could not grow.
    std::vector<RenderObjectID> m_historySlots;
    bool m_historyAll = false;
    void NoteHistory(RenderObjectID slot) noexcept;
};

// Inline, as RenderSlotValue's were: per-slot readers in the renderer call these for every slot each frame.
inline PresentationTransform RenderSlotTable::GetUnswayedPresentationTransform(RenderObjectID slot) const
{
    if(m_hierarchyWorlds[slot])
    {
        return {*m_hierarchyWorlds[slot], m_previousHierarchyWorlds[slot].value_or(*m_hierarchyWorlds[slot])};
    }

    return {GetUnswayedPresentationModel(slot), m_previousHierarchyWorlds[slot].value_or(
        m_previousPresented[slot].value_or(m_previousLocals[slot].GetModelMatrix()))};
}

inline Matrix4 RenderSlotTable::GetUnswayedPresentationModel(RenderObjectID slot) const
{
    if(m_hierarchyWorlds[slot])
    {
        return *m_hierarchyWorlds[slot];
    }

    return m_poses[slot]
        ? Physics::ComposeRuntimeModelMatrix(*m_poses[slot], m_locals[slot].scale)
        : (m_runtimeLocals[slot] ? m_runtimeLocals[slot]->GetModelMatrix() : m_locals[slot].GetModelMatrix());
}

inline PresentationTransform RenderSlotTable::GetPresentationTransform(RenderObjectID slot) const
{
    PresentationTransform presentation = GetUnswayedPresentationTransform(slot);

    if(HasWindSway(slot))
    {
        const std::uint8_t state = m_windState[slot];

        if((state & WindCurrent) != 0)
        {
            presentation.currentModel = m_windSway[slot] * presentation.currentModel;
        }

        if((state & WindPrevious) != 0)
        {
            presentation.previousModel = m_previousWindSway[slot] * presentation.previousModel;
        }
    }

    return presentation;
}

inline Matrix4 RenderSlotTable::GetPresentationModel(RenderObjectID slot) const
{
    const Matrix4 model = GetUnswayedPresentationModel(slot);
    return HasWindSway(slot) && (m_windState[slot] & WindCurrent) != 0 ? m_windSway[slot] * model : model;
}

inline const RenderSlotBinding& RenderSlotRow::GetBinding() const noexcept
{
    return m_table->GetBinding(m_slot);
}

inline Mesh* RenderSlotRow::GetMesh() const noexcept
{
    return m_table->GetMesh(m_slot);
}

inline Material* RenderSlotRow::GetMaterial() const noexcept
{
    return m_table->GetMaterial(m_slot);
}

inline bool RenderSlotRow::AreMaterialsDeferred() const noexcept
{
    return m_table->AreMaterialsDeferred(m_slot);
}

inline const std::map<std::string, Material*>& RenderSlotRow::GetSlotMaterials() const noexcept
{
    return m_table->GetSlotMaterials(m_slot);
}

inline Material* RenderSlotRow::GetSlotMaterial(const std::string& materialSlot) const noexcept
{
    return m_table->GetSlotMaterial(m_slot, materialSlot);
}

inline const Transform& RenderSlotRow::GetLocalTransform() const noexcept
{
    return m_table->GetLocalTransform(m_slot);
}

inline const Transform& RenderSlotRow::GetPreviousLocalTransform() const noexcept
{
    return m_table->GetPreviousLocalTransform(m_slot);
}

inline const std::optional<Physics::Pose>& RenderSlotRow::GetPhysicsPresentationPose() const noexcept
{
    return m_table->GetPhysicsPresentationPose(m_slot);
}

inline PresentationTransform RenderSlotRow::GetPresentationTransform() const
{
    return m_table->GetPresentationTransform(m_slot);
}

inline Matrix4 RenderSlotRow::GetPresentationModel() const
{
    return m_table->GetPresentationModel(m_slot);
}
