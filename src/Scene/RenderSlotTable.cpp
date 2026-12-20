#include "Scene/RenderSlotTable.h"


#include <algorithm>
#include <cassert>
#include <cstring>
#include <utility>

bool RenderSlotTable::Presents(const Mesh* mesh) const noexcept
{
    return std::any_of(m_bindings.begin(), m_bindings.end(), [mesh](const RenderSlotBinding& binding)
    {
        return binding.mesh == mesh;
    });
}

bool RenderSlotTable::HasRenderableMeshes() const noexcept
{
    return std::any_of(m_bindings.begin(), m_bindings.end(), [](const RenderSlotBinding& binding)
    {
        return binding.mesh != nullptr;
    });
}

RenderSlotValue RenderSlotTable::GetValue(RenderObjectID slot) const
{
    return RenderSlotValue(m_bindings[slot], m_locals[slot]);
}

void RenderSlotTable::Replace(std::vector<RenderSlotValue>& objects, std::size_t changeCapacity)
{
    // Every allocation precedes the first change, so a failure leaves the table as it was.
    const std::size_t count = objects.size();
    std::vector<RenderSlotBinding> bindings;
    bindings.reserve(count);
    std::vector<Transform> locals;
    locals.reserve(count);

    for(const RenderSlotValue& object : objects)
    {
        locals.push_back(object.transform);
    }

    std::vector<Transform> previous = locals;
    std::vector<std::optional<Physics::Pose>> poses(count);
    std::vector<std::optional<Transform>> runtimeLocals(count);
    std::vector<std::optional<Matrix4>> previousPresented(count);
    std::vector<std::optional<Matrix4>> hierarchyWorlds(count);
    std::vector<std::optional<Matrix4>> previousHierarchyWorlds(count);
    std::vector<std::uint8_t> transformDirty(count, 0);
    std::vector<std::uint8_t> presentationDirty(count, 0);
    std::vector<RenderObjectID> changed;
    changed.reserve(changeCapacity);
    std::vector<SlotState> states(count, SlotState::Live);
    std::vector<std::uint64_t> fences(count, 0);
    std::vector<RenderSlotBinding> committed;
    committed.reserve(objects.capacity());
    std::vector<std::uint64_t> revisions;
    revisions.reserve(objects.capacity());
    ReserveTombstones(count);

    for(const RenderSlotValue& object : objects)
    {
        committed.push_back(object.binding);
        revisions.push_back(1); // A fresh runtime session.
    }

    for(RenderSlotValue& object : objects)
    {
        bindings.push_back(std::move(object.binding));
        object.binding = {};
    }

    m_bindings.swap(bindings);
    m_committedBindings.swap(committed);
    m_bindingRevisions.swap(revisions);
    m_locals.swap(locals);
    m_previousLocals.swap(previous);
    m_poses.swap(poses);
    m_runtimeLocals.swap(runtimeLocals);
    m_previousPresented.swap(previousPresented);
    m_hierarchyWorlds.swap(hierarchyWorlds);
    m_previousHierarchyWorlds.swap(previousHierarchyWorlds);
    m_transformDirty.swap(transformDirty);
    m_presentationDirty.swap(presentationDirty);
    m_changedTransforms.swap(changed);
    m_changedPresentation.clear();
    m_historyAll = true;
    m_states.swap(states);
    m_fences.swap(fences);
    ClearFreeState();
    m_liveSlots = count;
    ClearRuntimeSlots();
    // ECS phase 9 (9h-7): every new slot renders; the owner reapplies its mask (FileSceneRuntime::ApplyLevelRenderMask).
    m_hidden.clear();
    ClearWindSway();
}

void RenderSlotTable::Add(RenderSlotValue& object)
{
    m_committedBindings.push_back(object.binding);
    m_bindingRevisions.push_back(1);
    m_bindings.push_back(std::move(object.binding));
    object.binding = {};
    m_locals.push_back(object.transform);
    m_previousLocals.push_back(object.transform);
    m_poses.emplace_back();
    m_runtimeLocals.emplace_back();
    m_previousPresented.emplace_back();
    m_hierarchyWorlds.emplace_back();
    m_previousHierarchyWorlds.emplace_back();
    m_transformDirty.push_back(0);
    m_presentationDirty.push_back(0);
    m_states.push_back(SlotState::Live);
    m_fences.push_back(0);
    ReserveTombstones(m_states.size());
    ++m_liveSlots;
}

void RenderSlotTable::Clear() noexcept
{
    m_bindings.clear();
    m_committedBindings.clear();
    m_bindingRevisions.clear();
    m_locals.clear();
    m_previousLocals.clear();
    m_poses.clear();
    m_runtimeLocals.clear();
    m_previousPresented.clear();
    m_hierarchyWorlds.clear();
    m_previousHierarchyWorlds.clear();
    m_transformDirty.clear();
    m_presentationDirty.clear();
    m_changedTransforms.clear();
    m_changedPresentation.clear();
    m_historySlots.clear();
    m_states.clear();
    m_fences.clear();
    ClearFreeState();
    m_liveSlots = 0;
    ClearRuntimeSlots();
    // ECS phase 9 (9h-7): no slot keeps a mask from the cleared slots.
    m_hidden.clear();
    ClearWindSway();
}

void RenderSlotTable::AppendFree(std::size_t count)
{
    const std::size_t first = m_bindings.size();
    const std::size_t total = first + count;
    m_bindings.resize(total);
    m_committedBindings.resize(total);
    m_bindingRevisions.resize(total, 0);
    m_locals.resize(total);
    m_previousLocals.resize(total);
    m_poses.resize(total);
    m_runtimeLocals.resize(total);
    m_previousPresented.resize(total);
    m_hierarchyWorlds.resize(total);
    m_previousHierarchyWorlds.resize(total);
    m_transformDirty.resize(total, 0);
    m_presentationDirty.resize(total, 0);
    m_states.resize(total, SlotState::Free);
    m_fences.resize(total, 0);
    ReserveTombstones(total);
    m_freeSlotCount += count;
    m_freeSlotHint = (std::min)(m_freeSlotHint, first);

    if(!m_hidden.empty())
    {
        m_hidden.resize(total, 0);
    }
}

void RenderSlotTable::Place(RenderObjectID slot, RenderSlotValue& object)
{
    // A plain assignment of the whole value (in-place create, slot reuse and their rollback): its binding, local and history
    // start, with no presentation (a value never carries one).
    m_bindings[slot] = std::move(object.binding);
    object.binding = {};
    m_locals[slot] = object.transform;
    m_previousLocals[slot] = object.previousTransform;
    m_poses[slot].reset();
    m_runtimeLocals[slot].reset();
    m_previousPresented[slot].reset();
    m_hierarchyWorlds[slot].reset();
    m_previousHierarchyWorlds[slot].reset();
    DropWindSway(slot);
}

void RenderSlotTable::ResetStates(std::size_t count)
{
    ReserveTombstones(count);
    m_states.assign(count, SlotState::Live);
    m_fences.assign(count, 0);
    ClearFreeState();
    m_liveSlots = count;
    ClearRuntimeSlots();
}

void RenderSlotTable::ReserveTombstones(std::size_t slots)
{
    if(m_tombstoned.capacity() < slots)
    {
        m_tombstoned.reserve((std::max)(slots, m_tombstoned.capacity() * 2));
    }
}

void RenderSlotTable::ClearFreeState() noexcept
{
    m_freeSlotCount = 0;
    m_freeSlotHint = m_states.size();
    m_tombstoned.clear();
}

void RenderSlotTable::ClearRuntimeSlots() noexcept
{
    if(m_runtimeSlotCount != 0)
    {
        ++m_runtimeSlotRevision;
    }

    std::fill(m_runtimeSlots.begin(), m_runtimeSlots.end(), std::uint8_t{0});
    m_runtimeSlotCount = 0;
}

void RenderSlotTable::ResizeRuntimeSlots()
{
    if(m_runtimeSlots.size() < m_states.size())
    {
        m_runtimeSlots.resize(m_states.size(), 0);
    }
}

bool RenderSlotTable::Tombstone(RenderObjectID slot, std::uint64_t fence) noexcept
{
    if(slot >= m_states.size() || m_states[slot] != SlotState::Live)
    {
        return false;
    }

    // Inert: nothing draws, traces or casts from it. Its last presented world stays as history, as for a detached object.
    m_bindings[slot] = {};
    m_poses[slot].reset();
    m_runtimeLocals[slot].reset();
    m_previousPresented[slot].reset();
    m_hierarchyWorlds[slot].reset();
    m_previousHierarchyWorlds[slot].reset();
    DropWindSway(slot);
    m_states[slot] = SlotState::Tombstoned;
    m_fences[slot] = fence;
    // Room for every slot was reserved as slots were added (ReserveTombstones), so this never allocates.
    m_tombstoned.push_back(slot);
    --m_liveSlots;

    if(IsRuntimeSlot(slot))
    {
        m_runtimeSlots[slot] = 0;
        --m_runtimeSlotCount;
        ++m_runtimeSlotRevision;
    }

    return true;
}

void RenderSlotTable::Retire(std::uint64_t completedFence) noexcept
{
    // Only the tombstoned slots, in tombstone order; those still waiting stay.
    std::size_t kept = 0;

    for(const RenderObjectID slot : m_tombstoned)
    {
        if(slot < m_states.size() && m_states[slot] == SlotState::Tombstoned && m_fences[slot] <= completedFence)
        {
            m_states[slot] = SlotState::Free;
            ++m_freeSlotCount;
            m_freeSlotHint = (std::min)(m_freeSlotHint, slot);
        }
        else if(slot < m_states.size() && m_states[slot] == SlotState::Tombstoned)
        {
            m_tombstoned[kept++] = slot;
        }
    }

    m_tombstoned.resize(kept);
}

std::optional<RenderObjectID> RenderSlotTable::TakeFree() noexcept
{
#ifndef NDEBUG
    assert(m_freeSlotCount == static_cast<std::size_t>(std::count(m_states.begin(), m_states.end(), SlotState::Free)) &&
        "RenderSlotTable free-slot count differs from the slot states");
#endif

    if(m_freeSlotCount == 0)
    {
        return std::nullopt;
    }

    // The lowest free slot, from the hint (every slot below it is not free).
    for(RenderObjectID slot = m_freeSlotHint; slot < m_states.size(); ++slot)
    {
        if(m_states[slot] == SlotState::Free)
        {
            m_states[slot] = SlotState::Live;
            --m_freeSlotCount;
            m_freeSlotHint = slot + 1;
            ++m_liveSlots;
            return slot;
        }
    }

    return std::nullopt;
}

void RenderSlotTable::MarkRuntime(RenderObjectID slot) noexcept
{
    m_runtimeSlots[slot] = 1;
    ++m_runtimeSlotCount;
    ++m_runtimeSlotRevision;
}

bool RenderSlotTable::SetRendered(RenderObjectID slot, bool rendered)
{
    if(slot >= m_bindings.size() || IsSlotRendered(slot) == rendered)
    {
        return false;
    }

    if(m_hidden.size() < m_bindings.size())
    {
        m_hidden.resize(m_bindings.size(), 0);
    }

    m_hidden[slot] = rendered ? 0 : 1;
    return true;
}

bool RenderSlotTable::MarkTransformDirty(RenderObjectID slot) noexcept
{
    // Capacity for every slot is reserved before hierarchy commits, so this cannot allocate there.
    if(m_transformDirty[slot])
    {
        return false;
    }

    m_transformDirty[slot] = 1;
    m_changedTransforms.push_back(slot);
    return true;
}

void RenderSlotTable::MarkPresentationDirty(RenderObjectID slot) noexcept
{
    if(!m_presentationDirty[slot])
    {
        m_presentationDirty[slot] = 1;
        m_changedPresentation.push_back(slot);
    }
}

void RenderSlotTable::MarkPresentationDirtyWithinCapacity(RenderObjectID slot) noexcept
{
    if(!m_presentationDirty[slot] && m_changedPresentation.size() < m_changedPresentation.capacity())
    {
        m_presentationDirty[slot] = 1;
        m_changedPresentation.push_back(slot);
    }
}

void RenderSlotTable::ReserveChanges(std::size_t transforms, std::size_t presentation)
{
    m_changedTransforms.reserve(transforms);
    m_changedPresentation.reserve(presentation);
}

void RenderSlotTable::NoteHistory(RenderObjectID slot) noexcept
{
    try
    {
        if(m_historySlots.empty() || m_historySlots.back() != slot)
        {
            m_historySlots.push_back(slot);
        }
    }
    catch(...)
    {
        m_historyAll = true;
    }
}

void RenderSlotTable::AdvanceHistory() noexcept
{
    // Called only after a successful render. Deferred frames never advance this history.
    for(const RenderObjectID slot : m_changedPresentation)
    {
        m_presentationDirty[slot] = 0;
    }

    const auto advance = [this](RenderObjectID slot)
    {
        // Hierarchy history advances only here, once per successful render.
        m_previousHierarchyWorlds[slot] = m_hierarchyWorlds[slot];

        if(m_previousPresented[slot])
        {
            if(m_poses[slot] || m_runtimeLocals[slot])
            {
                m_previousPresented[slot] = GetPresentationModel(slot);
            }
            else
            {
                m_previousPresented[slot].reset();
            }
        }
    };

    if(std::exchange(m_historyAll, false))
    {
        m_historySlots.clear();

        for(RenderObjectID slot = 0; slot < m_bindings.size(); ++slot)
        {
            advance(slot);

            if(m_previousPresented[slot])
            {
                NoteHistory(slot);
            }
        }
    }
    else
    {
        std::sort(m_historySlots.begin(), m_historySlots.end());
        m_historySlots.erase(std::unique(m_historySlots.begin(), m_historySlots.end()), m_historySlots.end());
        std::size_t kept = 0;

        for(const RenderObjectID slot : m_historySlots)
        {
            if(slot >= m_bindings.size())
            {
                continue;
            }

            advance(slot);

            // A pose's history moves on every frame it lasts.
            if(m_previousPresented[slot])
            {
                m_historySlots[kept++] = slot;
            }
        }

        m_historySlots.resize(kept);
    }

#ifndef NDEBUG
    for(RenderObjectID slot = 0; slot < m_bindings.size(); ++slot)
    {
        const std::optional<Matrix4>& world = m_hierarchyWorlds[slot];
        const std::optional<Matrix4>& previous = m_previousHierarchyWorlds[slot];
        assert(world.has_value() == previous.has_value() && (!world || std::memcmp(world->m, previous->m, sizeof(world->m)) == 0));
        assert(m_presentationDirty[slot] == 0);
    }
#endif

    m_changedPresentation.clear();

    for(const RenderObjectID slot : m_changedTransforms)
    {
        m_previousLocals[slot] = m_locals[slot];
        m_transformDirty[slot] = 0;
    }

    m_changedTransforms.clear();
    AdvanceWindSway();
}

void RenderSlotTable::SetWindSway(RenderObjectID slot, const Matrix4* sway)
{
    if(slot >= m_bindings.size())
    {
        return;
    }

    if(sway && m_windState.size() < m_bindings.size())
    {
        m_windSway.resize(m_bindings.size());
        m_previousWindSway.resize(m_bindings.size());
        m_windState.resize(m_bindings.size(), 0);
    }

    if(slot >= m_windState.size())
    {
        return;
    }

    std::uint8_t& state = m_windState[slot];
    const bool swaying = (state & WindCurrent) != 0;

    if(!sway)
    {
        if(swaying)
        {
            state &= static_cast<std::uint8_t>(~WindCurrent);
            MarkPresentationDirty(slot);
        }

        return;
    }

    if(swaying && std::memcmp(m_windSway[slot].m, sway->m, sizeof(sway->m)) == 0)
    {
        return;
    }

    if((state & WindListed) == 0)
    {
        m_windSlots.push_back(slot);
        state |= WindListed;

        // Room for AdvanceWindSway's marks (noexcept): every swaying slot may change its history once more.
        if(m_changedPresentation.capacity() < m_windSlots.size() * 2)
        {
            m_changedPresentation.reserve(m_windSlots.size() * 2);
        }
    }

    m_windSway[slot] = *sway;
    state |= WindCurrent;
    MarkPresentationDirty(slot);
}

void RenderSlotTable::ClearWindSway() noexcept
{
    m_windSway.clear();
    m_previousWindSway.clear();
    m_windState.clear();
    m_windSlots.clear();
}

void RenderSlotTable::DropWindSway(RenderObjectID slot) noexcept
{
    // The slot stays listed until AdvanceWindSway passes it.
    if(slot < m_windState.size())
    {
        m_windState[slot] &= WindListed;
    }
}

void RenderSlotTable::AdvanceWindSway() noexcept
{
    std::size_t kept = 0;

    for(const RenderObjectID slot : m_windSlots)
    {
        if(slot >= m_windState.size())
        {
            continue;
        }

        std::uint8_t& state = m_windState[slot];

        if((state & WindCurrent) == 0)
        {
            // The sway stopped this frame: its previous one goes too, which changes the presented history once more.
            if((state & WindPrevious) != 0)
            {
                MarkPresentationDirtyWithinCapacity(slot);
            }

            state = 0;
            continue;
        }

        // A sway set this frame becomes the previous one: the presented history changes once more (a slot the wind holds still
        // next frame must not keep this frame's motion in the readers that follow changes).
        if((state & WindPrevious) == 0 || std::memcmp(m_previousWindSway[slot].m, m_windSway[slot].m, sizeof(m_windSway[slot].m)) != 0)
        {
            MarkPresentationDirtyWithinCapacity(slot);
        }

        m_previousWindSway[slot] = m_windSway[slot];
        state = WindCurrent | WindPrevious | WindListed;
        m_windSlots[kept++] = slot;
    }

    m_windSlots.resize(kept);
}

bool RenderSlotTable::CheckInvariants(std::string* error) const
{
#ifndef NDEBUG
    const auto fail = [&](const std::string& what)
    {
        if(error)
        {
            *error = what;
        }

        return false;
    };
    const std::size_t count = m_bindings.size();

    if(m_committedBindings.size() != count || m_bindingRevisions.size() != count ||
        m_locals.size() != count || m_previousLocals.size() != count || m_poses.size() != count ||
        m_runtimeLocals.size() != count ||
        m_previousPresented.size() != count || m_hierarchyWorlds.size() != count || m_previousHierarchyWorlds.size() != count ||
        m_transformDirty.size() != count || m_presentationDirty.size() != count || m_states.size() != count ||
        m_fences.size() != count)
    {
        return fail("the table's columns differ in length");
    }

    std::size_t live = 0;
    std::size_t free = 0;
    std::size_t runtime = 0;
    std::size_t tombstoned = 0;

    for(RenderObjectID slot = 0; slot < count; ++slot)
    {
        live += m_states[slot] == SlotState::Live ? 1 : 0;
        free += m_states[slot] == SlotState::Free ? 1 : 0;
        tombstoned += m_states[slot] == SlotState::Tombstoned ? 1 : 0;

        if(IsRuntimeSlot(slot))
        {
            ++runtime;

            if(m_states[slot] != SlotState::Live)
            {
                return fail("slot " + std::to_string(slot) + " is a runtime slot but not live");
            }
        }

        if(m_states[slot] == SlotState::Free && slot < m_freeSlotHint)
        {
            return fail("free slot " + std::to_string(slot) + " lies below the free hint");
        }
    }

    if(live != m_liveSlots || free != m_freeSlotCount || runtime != m_runtimeSlotCount || tombstoned != m_tombstoned.size())
    {
        return fail("the live, free, runtime or tombstone count differs from the slot states");
    }

    std::vector<std::uint8_t> listed(count, 0);

    for(const RenderObjectID slot : m_tombstoned)
    {
        if(slot >= count || listed[slot] || m_states[slot] != SlotState::Tombstoned)
        {
            return fail("the tombstone list names a slot that is not tombstoned, or one twice");
        }

        listed[slot] = 1;
    }

    // The change lists: each listed slot flagged, each flagged slot listed once.
    for(const auto* list : {&m_changedTransforms, &m_changedPresentation})
    {
        const std::vector<std::uint8_t>& flags = list == &m_changedTransforms ? m_transformDirty : m_presentationDirty;
        std::fill(listed.begin(), listed.end(), std::uint8_t{0});

        for(const RenderObjectID slot : *list)
        {
            if(slot >= count || listed[slot] || !flags[slot])
            {
                return fail("a change list and its flags disagree");
            }

            listed[slot] = 1;
        }

        if(static_cast<std::size_t>(std::count(flags.begin(), flags.end(), std::uint8_t{1})) != list->size())
        {
            return fail("a flagged slot is not in its change list");
        }
    }
#else
    (void)error;
#endif

    return true;
}
