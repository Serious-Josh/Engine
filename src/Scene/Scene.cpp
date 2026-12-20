#include "Scene.h"
#include <atomic>

#include "Scene/SceneHierarchyTransforms.h"
#include "Scene/SceneEcsShadow.h"
#include "Core/Log.h"

#include <cassert>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <exception>
#include <limits>
#include <unordered_map>

RenderObjectID Scene::AddRenderObject(const RenderSlotValue& object)
{
    // Structural mutation invalidates the entire temporary registration and any
    // installed hierarchy; the owner must install a new topology for the new slots.
    ClearHierarchy();

    if (m_physicsPresentationActive)
    {
        PreparePresentationCommit();
        CommitPresentation({}, false);
    }
    const RenderObjectID id = m_slots.Count();
    // The table takes the binding and the authored local; history equals the local, with no presentation.
    RenderSlotValue value = object;
    m_slots.Add(value);
#ifndef NDEBUG
    m_bindingMirror.push_back(object.binding);
#endif
    ResetBindingJournal();

    ++m_structureRevision;

    return id;
}

void Scene::ClearRenderObjects()
{
    m_physicsPresentationActive = false;
    m_slots.Clear();
#ifndef NDEBUG
    m_bindingMirror.clear();
#endif
    ResetBindingJournal();
    m_hierarchy = {};

    ++m_structureRevision;
}

void Scene::ReplaceRenderObjects(std::vector<RenderSlotValue> objects)
{
    // A flat replacement cannot fail.
    ReplaceRenderObjects(std::move(objects), SceneHierarchyTopology{}, nullptr);
}

bool Scene::ReplaceRenderObjects(std::vector<RenderSlotValue> objects, SceneHierarchyTopology topology,
    std::string* error)
{
    // Validate and evaluate the candidate hierarchy against the incoming objects before any
    // committed state changes. An empty topology means the replacement is flat. New slots start with no carried-over world; a
    // copied donor object never keeps another slot's presentation.
    const size_t count = objects.size();
    const bool flat = topology.parentSlots.empty() && topology.parentBeforeChild.empty();
    std::vector<bool> hasChildren;
    bool hasEdges = false;

    if(!flat && !ValidateHierarchyTopology(topology, count, hasChildren, hasEdges, error))
    {
        return false;
    }

    std::vector<Matrix4> worlds;
    std::vector<const Transform*> overrides;

    if(hasEdges)
    {
        std::vector<Transform> locals;
        locals.reserve(count);

        for(const RenderSlotValue& object : objects)
        {
            locals.push_back(object.transform);
        }

        worlds.resize(count);
        overrides.assign(count, nullptr);
        HierarchyInputs authored;
        authored.useCommittedPoses = false;

        if(!EvaluateHierarchy(HierarchySource{locals, {}, {}}, topology, hasChildren, authored, worlds, error))
        {
            return false;
        }
    }

#ifndef NDEBUG
    std::vector<RenderSlotBinding> mirror;
    mirror.reserve(count);

    for(const RenderSlotValue& object : objects)
    {
        mirror.push_back(object.binding);
    }
#endif

    // The table's commit: its allocations precede its first change, so a failure changes nothing. It takes the bindings out of
    // `objects`, makes every slot live and reserves the hierarchy commit's changed transforms. Only swaps and allocation-free
    // copies follow.
    m_slots.Replace(objects, hasEdges ? count : 0);
#ifndef NDEBUG
    m_bindingMirror.swap(mirror);
#endif
    ResetBindingJournal();
    m_physicsPresentationActive = false;
    ++m_structureRevision;

    if(!hasEdges)
    {
        m_hierarchy = {};
        return true;
    }

    m_hierarchy = std::move(topology);
    m_hierarchyWorlds.swap(worlds);
    m_hierarchyLocalOverrides.swap(overrides);
    m_hierarchyHasChildren.swap(hasChildren);
    CommitHierarchyWorlds(true);
    return true;
}

void Scene::SetRenderObjectTransform(
    RenderObjectID id,
    const Transform& transform)
{
    if (id >= m_slots.Count())
    {
        return;
    }

    // Validate composition before changing authored scale while a pose is active.
    // A failed edit preserves both authored and presented state.
    if (m_slots.m_poses[id])
    {
        try
        {
            Physics::ComposeRuntimeModelMatrix(*m_slots.m_poses[id], transform.scale);
        }
        catch (const std::exception&)
        {
            return;
        }
    }

    // ECS phase 5: the transform system evaluates the moved subtree; this setter keeps marking the slot even when unchanged.
    if (m_transformHook)
    {
        const RenderObjectTransformUpdate update{id, transform};

        if (m_transformHook->SetLocalTransforms(*this, {&update, 1}))
        {
            MarkTransformDirty(id);
        }

        return;
    }

    // Every descendant world is evaluated against the candidate local before it is accepted.
    if (HasHierarchy())
    {
        m_hierarchyLocalOverrides[id] = &transform;
        const bool valid = EvaluateHierarchyEdit(nullptr);
        m_hierarchyLocalOverrides[id] = nullptr;

        if (!valid)
        {
            return;
        }
    }

    WriteLocal(id, transform);
    MarkTransformDirty(id);

    if (HasHierarchy())
    {
        CommitHierarchyWorlds(false);
    }
}

bool Scene::SetRenderObjectTransforms(std::span<const RenderObjectTransformUpdate> updates)
{
    const auto finite = [](const Vector3& value)
    {
        return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
    };
    for(size_t index = 0; index < updates.size(); ++index)
    {
        const auto& update = updates[index];
        if(update.id >= m_slots.Count() || !finite(update.transform.position) ||
            !finite(update.transform.rotation) || !finite(update.transform.scale))
        {
            return false;
        }
        if (m_slots.m_poses[update.id])
        {
            try
            {
                Physics::ComposeRuntimeModelMatrix(*m_slots.m_poses[update.id], update.transform.scale);
            }
            catch (const std::exception&)
            {
                return false;
            }
        }
        for(size_t previous = 0; previous < index; ++previous)
        {
            if(updates[previous].id == update.id) return false;
        }
    }
    m_slots.m_changedTransforms.reserve(m_slots.m_changedTransforms.size() + updates.size());

    if(m_transformHook)
    {
        return m_transformHook->SetLocalTransforms(*this, updates);
    }

    if(!HasHierarchy())
    {
        for(const auto& update : updates)
        {
            SetRenderObjectTransform(update.id, update.transform);
        }

        return true;
    }

    // One evaluation covers the whole batch, so a group edit is accepted or rejected as a unit.
    for(const auto& update : updates)
    {
        m_hierarchyLocalOverrides[update.id] = &update.transform;
    }

    const bool valid = EvaluateHierarchyEdit(nullptr);

    for(const auto& update : updates)
    {
        m_hierarchyLocalOverrides[update.id] = nullptr;
    }

    if(!valid)
    {
        return false;
    }

    for(const auto& update : updates)
    {
        AssignLocalTransform(update.id, update.transform);
    }

    CommitHierarchyWorlds(false);
    return true;
}

void Scene::ClearChangedTransforms()
{
#ifndef NDEBUG
    if(SceneEcsShadow::CheckEnabled())
    {
        std::string bindingError;

        if(!CheckSlotBindings(&bindingError))
        {
            Log::Error("ECS binding check: " + bindingError);
            MirrorAllBindings();
        }
    }
#endif

    // Called only after a successful render. Deferred frames never advance this history. ECS phase 9 (9h-5): the advance is the
    // table's (RenderSlotTable::AdvanceHistory), which also clears the change lists.
    m_slots.AdvanceHistory();

#ifndef NDEBUG
    if(SceneEcsShadow::CheckEnabled())
    {
        std::string tableError;

        // Counted with the ECS mismatches (the exit summary), so a gate run fails on it.
        if(!CheckSlotTable(&tableError))
        {
            SceneEcsShadow::ReportFailure("the slot table check", tableError);
        }
    }
#endif

    if(m_transformHook)
    {
        m_transformHook->HistoryAdvanced(*this);
    }
}

bool Scene::SetRuntimeLocalTransform(RenderObjectID id, const std::optional<Transform>& local, std::string* error)
{
    const auto fail = [&](const char* message)
    {
        if (error)
        {
            *error = message;
        }

        return false;
    };

    if (id >= m_slots.Count())
    {
        return fail("Runtime transform target is not part of the scene.");
    }

    if (m_slots.m_poses[id])
    {
        return fail("A physics-driven object's transform belongs to the simulation.");
    }

    if (m_transformHook)
    {
        return m_transformHook->SetRuntimeLocal(*this, id, local, error);
    }

    // Prove the rendered hierarchy with the candidate before changing committed state.
    std::vector<Matrix4> worlds;
    const std::optional<Transform> previous = m_slots.m_runtimeLocals[id];

    if (HasHierarchy())
    {
        worlds.resize(m_slots.Count());
        m_slots.m_runtimeLocals[id] = local;
        const bool valid = EvaluateHierarchy(CommittedSource(), m_hierarchy, m_hierarchyHasChildren, HierarchyInputs{},
            worlds, error);
        m_slots.m_runtimeLocals[id] = previous;

        if (!valid)
        {
            return false;
        }
    }

    m_slots.m_changedPresentation.reserve(m_slots.Count());
    ApplyRuntimeLocal(id, local);

    if (HasHierarchy())
    {
        m_hierarchyWorlds.swap(worlds);
        CommitHierarchyWorlds(false);
    }

    return true;
}

const std::optional<Transform>& Scene::GetRuntimeLocalTransform(RenderObjectID id) const
{
    return m_slots.m_runtimeLocals.at(id);
}

void Scene::ClearRuntimeLocalTransforms() noexcept
{
    if (m_transformHook)
    {
        m_transformHook->ClearRuntimeLocals(*this);
        return;
    }

    bool cleared = false;

    for (RenderObjectID id = 0; id < m_slots.Count(); ++id)
    {

        if (!m_slots.m_runtimeLocals[id])
        {
            continue;
        }

        const auto before = m_slots.GetPresentationTransform(id);

        if (!m_slots.m_previousPresented[id])
        {
            WritePreviousPresented(id, before.previousModel);
        }

        WriteRuntimeLocal(id, std::nullopt);
        cleared = true;
        m_slots.MarkPresentationDirtyWithinCapacity(id);
    }

    // Authored local worlds were validated on every edit, so this evaluation cannot fail.
    if (cleared && HasHierarchy() && EvaluateHierarchy(CommittedSource(), m_hierarchy, m_hierarchyHasChildren,
        HierarchyInputs{}, m_hierarchyWorlds, nullptr))
    {
        CommitHierarchyWorlds(false);
    }
}

bool Scene::PreparePresentationCommit(std::span<const std::optional<Physics::Pose>> poses)
{
    m_slots.m_changedPresentation.reserve(m_slots.Count());

    if (m_transformHook)
    {
        return m_transformHook->PreparePresentation(*this, poses);
    }

    if (!HasHierarchy())
    {
        return true;
    }

    // Prove every descendant of a posed root is valid before the noexcept commit.
    HierarchyInputs inputs;
    inputs.poses = poses;
    inputs.useCommittedPoses = false;
    return EvaluateHierarchy(CommittedSource(), m_hierarchy, m_hierarchyHasChildren, inputs, m_hierarchyWorlds, nullptr);
}

void Scene::CommitPresentation(std::span<const std::optional<Physics::Pose>> poses, bool active) noexcept
{
    if (m_transformHook)
    {
        m_transformHook->CommitPresentation(*this, poses, active);
        m_physicsPresentationActive = active;
        return;
    }

    for (RenderObjectID index = 0; index < m_slots.Count(); ++index)
    {
        // ECS phase 8 (8j): a runtime slot is presented by Game Play (FileSceneRuntime::PresentRuntimeSlot).
        if (!IsRuntimeSlot(index))
        {
            ApplyPresentationPose(index, poses.empty() ? std::optional<Physics::Pose>{} : poses[index]);
        }
    }
    m_physicsPresentationActive = active;

    // Descendants follow the newly accepted root presentation. Preparation proved this
    // evaluation; authored worlds stay valid by construction when poses are cleared.
    const bool descendantsValid = HasHierarchy() && EvaluateHierarchy(CommittedSource(), m_hierarchy,
        m_hierarchyHasChildren, HierarchyInputs{}, m_hierarchyWorlds, nullptr);

    if (descendantsValid)
    {
        CommitHierarchyWorlds(false);
    }
}

uint64_t Scene::GetStructureRevision() const
{
    return m_structureRevision;
}

void Scene::SetSlotBinding(RenderObjectID slot, RenderSlotBinding binding)
{
    m_slots.m_bindings[slot] = std::move(binding);
    NoteBindingWrite(slot);
#ifndef NDEBUG
    m_bindingMirror[slot] = m_slots.m_bindings[slot];
#endif
}

void Scene::SetSlotMesh(RenderObjectID slot, Mesh* mesh)
{
    m_slots.m_bindings[slot].mesh = mesh;
    NoteBindingWrite(slot);
#ifndef NDEBUG
    m_bindingMirror[slot].mesh = mesh;
#endif
}

void Scene::SetSlotMaterial(RenderObjectID slot, Material* material)
{
    m_slots.m_bindings[slot].material = material;
    NoteBindingWrite(slot);
#ifndef NDEBUG
    m_bindingMirror[slot].material = material;
#endif
}

void Scene::SetSlotMaterialsDeferred(RenderObjectID slot, bool deferred)
{
    m_slots.m_bindings[slot].materialsDeferred = deferred;
    NoteBindingWrite(slot);
#ifndef NDEBUG
    m_bindingMirror[slot].materialsDeferred = deferred;
#endif
}

void Scene::SwapSlotMaterials(RenderObjectID slot, std::map<std::string, Material*>& materials)
{
    m_slots.m_bindings[slot].slotMaterials.swap(materials);
    NoteBindingWrite(slot);
#ifndef NDEBUG
    m_bindingMirror[slot].slotMaterials = m_slots.m_bindings[slot].slotMaterials;
#endif
}

void Scene::PlaceSlotObject(RenderObjectID slot, const RenderSlotValue& object)
{
    // The whole value, as a plain assignment (in-place create, slot reuse and their rollback).
    RenderSlotValue value = object;
    m_slots.Place(slot, value);
    NoteBindingWrite(slot);
#ifndef NDEBUG
    m_bindingMirror[slot] = object.binding;
#endif
}

void Scene::NoteBindingWrite(RenderObjectID slot) noexcept
{
    if(m_bindingJournal.empty())
    {
        m_bindingJournalFloor = ++m_bindingSequence;
        return;
    }

    m_bindingJournal[m_bindingSequence % m_bindingJournal.size()] = slot;
    ++m_bindingSequence;

    if(m_bindingSequence - m_bindingJournalFloor > m_bindingJournal.size())
    {
        m_bindingJournalFloor = m_bindingSequence - m_bindingJournal.size();
    }
}

void Scene::AdvanceStructureInPlace() noexcept
{
    if(m_structureKeptThrough != m_structureRevision)
    {
        m_structureKeptSince = m_structureRevision;
    }

    m_structureKeptThrough = ++m_structureRevision;
}

void Scene::ResetBindingJournal() noexcept
{
    // A reader's sequence is at most the current one; past the floor, none is answered.
    m_bindingJournalFloor = ++m_bindingSequence;
}

bool Scene::CollectBindingWrites(std::uint64_t since, std::vector<RenderObjectID>& slots) const
{
    slots.clear();

    if(since < m_bindingJournalFloor || since > m_bindingSequence)
    {
        return false;
    }

    slots.reserve(static_cast<std::size_t>(m_bindingSequence - since));

    for(std::uint64_t sequence = since; sequence < m_bindingSequence; ++sequence)
    {
        slots.push_back(m_bindingJournal[sequence % m_bindingJournal.size()]);
    }

    std::sort(slots.begin(), slots.end());
    slots.erase(std::unique(slots.begin(), slots.end()), slots.end());
    return true;
}

void Scene::SetBindingJournalCapacityForTesting(std::size_t capacity)
{
    m_bindingJournal.assign(capacity, 0);
    ResetBindingJournal();
}

bool Scene::CheckSlotBindings(std::string* error) const
{
#ifndef NDEBUG
    if(m_bindingMirror.size() != m_slots.Count())
    {
        if(error)
        {
            *error = "slot count " + std::to_string(m_slots.Count()) + " but " + std::to_string(m_bindingMirror.size()) +
                " written bindings";
        }

        return false;
    }

    for(std::size_t slot = 0; slot < m_slots.Count(); ++slot)
    {
        if(!(m_slots.m_bindings[slot] == m_bindingMirror[slot]))
        {
            if(error)
            {
                *error = "slot " + std::to_string(slot) + "'s binding was written outside the Scene binding API";
            }

            return false;
        }
    }
#else
    (void)error;
#endif

    return true;
}

#ifndef NDEBUG
void Scene::MirrorAllBindings()
{
    m_bindingMirror.assign(m_slots.m_bindings.begin(), m_slots.m_bindings.end());
}
#endif

void Scene::ResetSlotStates(std::size_t count)
{
    m_slots.ResetStates(count);
}

std::optional<RenderObjectID> Scene::TakeRuntimeSlot()
{
    // Sized before the slot is taken, so a failed allocation leaves every slot as it was.
    m_slots.ResizeRuntimeSlots();
    const std::optional<RenderObjectID> slot = TakeFreeSlot();

    if(slot)
    {
        m_slots.MarkRuntime(*slot);
    }

    return slot;
}

void Scene::TombstoneSlot(RenderObjectID id, std::uint64_t fence) noexcept
{
    // Inert: nothing draws, traces or casts from it. Its last presented world stays as history, as for a detached object. The
    // table clears its binding and presentation, records the fence and ends a runtime slot.
    if(!m_slots.Tombstone(id, fence))
    {
        return;
    }

    NoteBindingWrite(id);
#ifndef NDEBUG
    m_bindingMirror[id] = {};
#endif

    if(id < m_hierarchy.parentSlots.size())
    {
        m_hierarchy.parentSlots[id].reset();
    }

    MarkTransformDirty(id);
}

void Scene::RetireSlots(std::uint64_t completedFence) noexcept
{
    // ECS phase 9 (9e-7): only the tombstoned slots (in tombstone order; those still waiting stay).
    m_slots.Retire(completedFence);
}

std::optional<RenderObjectID> Scene::TakeFreeSlot() noexcept
{
    // ECS phase 9 (9e-7): the lowest free slot (deterministic reuse), live from here.
    return m_slots.TakeFree();
}

void Scene::MarkTransformDirty(RenderObjectID id) noexcept
{
    ++m_contentRevision;

    // Capacity for every slot is reserved before hierarchy commits, so this cannot allocate there.
    m_slots.MarkTransformDirty(id);
}

bool Scene::ValidateHierarchyTopology(const SceneHierarchyTopology& topology, size_t count,
    std::vector<bool>& hasChildren, bool& hasEdges, std::string* error)
{
    const auto fail = [&](const char* message)
    {
        if (error)
        {
            *error = message;
        }

        return false;
    };

    hasEdges = false;

    if (topology.parentSlots.size() != count || topology.parentBeforeChild.size() != count)
    {
        return fail("Hierarchy topology does not cover every runtime slot.");
    }

    // The order must be a permutation that visits every parent before its children.
    constexpr size_t kUnvisited = (std::numeric_limits<size_t>::max)();
    std::vector<size_t> position(count, kUnvisited);

    for (size_t order = 0; order < count; ++order)
    {
        const RenderObjectID slot = topology.parentBeforeChild[order];

        if (slot >= count || position[slot] != kUnvisited)
        {
            return fail("Hierarchy evaluation order is not a permutation of runtime slots.");
        }

        position[slot] = order;
    }

    std::vector<bool> candidate(count, false);

    for (RenderObjectID slot = 0; slot < count; ++slot)
    {
        const auto parent = topology.parentSlots[slot];

        if (!parent)
        {
            continue;
        }

        if (*parent >= count || *parent == slot || position[*parent] >= position[slot])
        {
            return fail("Hierarchy evaluation order does not place every parent before its child.");
        }

        candidate[*parent] = true;
        hasEdges = true;
    }

    hasChildren.swap(candidate);
    return true;
}

bool Scene::EvaluateHierarchy(const HierarchySource& source, const SceneHierarchyTopology& topology,
    const std::vector<bool>& hasChildren, const HierarchyInputs& inputs, std::vector<Matrix4>& worlds,
    std::string* error) noexcept
{
    const auto fail = [&](const char* message)
    {
        if (error)
        {
            try
            {
                *error = message;
            }
            catch (...)
            {
            }
        }

        return false;
    };

    const size_t count = source.locals.size();
    const bool overridesMatch = !inputs.localOverrides || inputs.localOverrides->size() == count;

    if (topology.parentSlots.size() != count || topology.parentBeforeChild.size() != count ||
        worlds.size() != count || hasChildren.size() != count || !overridesMatch)
    {
        return fail("Hierarchy topology does not match the scene's runtime slots.");
    }

    for (const RenderObjectID slot : topology.parentBeforeChild)
    {
        const Transform* overrideLocal = inputs.localOverrides ? (*inputs.localOverrides)[slot] : nullptr;
        const Transform* runtimeLocal = inputs.useRuntimeLocals && !source.runtimeLocals.empty() && source.runtimeLocals[slot] ?
            &*source.runtimeLocals[slot] : nullptr;
        const Transform& local = overrideLocal ? *overrideLocal : runtimeLocal ? *runtimeLocal : source.locals[slot];
        std::optional<Physics::Pose> pose;

        if (inputs.useCommittedPoses)
        {
            pose = source.poses.empty() ? std::nullopt : source.poses[slot];
        }
        else if (!inputs.poses.empty())
        {
            pose = inputs.poses[slot];
        }

        Matrix4& world = worlds[slot];
        const auto parent = topology.parentSlots[slot];
        const char* failure = nullptr;

        if (!parent)
        {
            // Roots keep their existing composition exactly; a simulated root uses its accepted pose.
            if (pose)
            {
                try
                {
                    world = Physics::ComposeRuntimeModelMatrix(*pose, local.scale);
                }
                catch (...)
                {
                    return fail("A hierarchy root has an invalid accepted pose.");
                }
            }
            else
            {
                world = local.GetModelMatrix();
            }
        }
        else if (pose && topology.IsLevelNodeChild(slot))
        {
            // 7d: a Local root under its Local Level node is simulated in world space; its accepted pose is its world.
            try
            {
                world = Physics::ComposeRuntimeModelMatrix(*pose, local.scale);
            }
            catch (...)
            {
                return fail("A Local Level root has an invalid accepted pose.");
            }
        }
        else if (pose)
        {
            failure = "Simulation poses are root-only; a parented object received one.";
        }
        else
        {
            failure = SceneHierarchy::EvaluateChildWorld(worlds[*parent], local, world);
        }

        if (!failure && hasChildren[slot])
        {
            failure = SceneHierarchy::ValidateParentWorld(world);
        }

        if (failure)
        {
            return fail(failure);
        }
    }

    return true;
}

bool Scene::ComputeAuthoredWorlds(std::vector<Matrix4>& worlds, std::string* error) const
{
    worlds.resize(m_slots.Count());

    if(!HasHierarchy())
    {
        for(std::size_t slot = 0; slot < m_slots.Count(); ++slot)
        {
            worlds[slot] = m_slots.m_locals[slot].GetModelMatrix();
        }

        return true;
    }

    // The authored inputs of EvaluateHierarchyEdit.
    HierarchyInputs authored;
    authored.localOverrides = &m_hierarchyLocalOverrides;
    authored.useCommittedPoses = false;
    authored.useRuntimeLocals = false;
    return EvaluateHierarchy(CommittedSource(), m_hierarchy, m_hierarchyHasChildren, authored, worlds, error);
}

bool Scene::EvaluateHierarchyEdit(std::string* error) noexcept
{
    // Authored worlds must stay valid so that clearing poses (Stop) can never fail.
    HierarchyInputs authored;
    authored.localOverrides = &m_hierarchyLocalOverrides;
    authored.useCommittedPoses = false;
    authored.useRuntimeLocals = false;

    if (!EvaluateHierarchy(CommittedSource(), m_hierarchy, m_hierarchyHasChildren, authored, m_hierarchyWorlds, error))
    {
        return false;
    }

    const bool posesPresented = std::any_of(m_slots.m_poses.begin(), m_slots.m_poses.end(),
        [](const std::optional<Physics::Pose>& pose)
        {
            return pose.has_value();
        });

    if (!posesPresented)
    {
        return true;
    }

    // Leaves the rendered candidate in m_hierarchyWorlds for the commit.
    HierarchyInputs rendered;
    rendered.localOverrides = &m_hierarchyLocalOverrides;
    return EvaluateHierarchy(CommittedSource(), m_hierarchy, m_hierarchyHasChildren, rendered, m_hierarchyWorlds, error);
}

void Scene::CommitHierarchyWorlds(bool initializeHistory) noexcept
{
    for (RenderObjectID slot = 0; slot < m_slots.Count(); ++slot)
    {

        if (!m_hierarchy.parentSlots[slot])
        {
            // A detached object keeps its last presented world as previous until the next render.
            if (m_slots.m_hierarchyWorlds[slot])
            {
                WritePreviousHierarchyWorld(slot, m_slots.GetPresentationTransform(slot).previousModel);
                WriteHierarchyWorld(slot, std::nullopt);
                MarkTransformDirty(slot);
            }

            if (initializeHistory)
            {
                WritePreviousHierarchyWorld(slot, std::nullopt);
            }

            continue;
        }

        const Matrix4& world = m_hierarchyWorlds[slot];
        CommitParentedWorld(slot, world);

        if (initializeHistory)
        {
            WritePreviousHierarchyWorld(slot, world);
        }
    }
}

void Scene::CommitParentedWorld(RenderObjectID slot, const Matrix4& world) noexcept
{

    if (!m_slots.m_hierarchyWorlds[slot])
    {
        // Continue from the object's last presented history rather than its local matrix.
        WritePreviousHierarchyWorld(slot, m_slots.GetPresentationTransform(slot).previousModel);
        WriteHierarchyWorld(slot, world);
        MarkTransformDirty(slot);
    }
    else if (std::memcmp(m_slots.m_hierarchyWorlds[slot]->m, world.m, sizeof(world.m)) != 0)
    {
        WriteHierarchyWorld(slot, world);
        MarkTransformDirty(slot);
    }
}

void Scene::AssignLocalTransform(RenderObjectID slot, const Transform& transform) noexcept
{
    const auto& local = m_slots.m_locals[slot];

    if(std::memcmp(&local, &transform, sizeof(Transform)) != 0)
    {
        WriteLocal(slot, transform);
        MarkTransformDirty(slot);
    }
}

void Scene::ApplyPresentationPose(RenderObjectID slot, const std::optional<Physics::Pose>& pose) noexcept
{
    const auto before = m_slots.GetPresentationTransform(slot);

    if (pose || m_slots.m_poses[slot])
    {
        if (!m_slots.m_previousPresented[slot])
        {
            WritePreviousPresented(slot, before.previousModel);
        }
    }

    WritePose(slot, pose);
    const auto after = m_slots.GetPresentationTransform(slot);
    const bool modelChanged = std::memcmp(before.currentModel.m, after.currentModel.m, sizeof(before.currentModel.m)) != 0;

    if (modelChanged)
    {
        m_slots.MarkPresentationDirty(slot);
    }
}

void Scene::ApplyRuntimeLocal(RenderObjectID slot, const std::optional<Transform>& local) noexcept
{
    const auto before = m_slots.GetPresentationTransform(slot);

    // Continue motion history from the presented model, as accepted physics poses do.
    if (!m_slots.m_previousPresented[slot])
    {
        WritePreviousPresented(slot, before.previousModel);
    }

    WriteRuntimeLocal(slot, local);
    const auto after = m_slots.GetPresentationTransform(slot);

    if (std::memcmp(before.currentModel.m, after.currentModel.m, sizeof(before.currentModel.m)) != 0)
    {
        m_slots.MarkPresentationDirty(slot);
    }
}

bool Scene::EvaluatePresentedWorlds(std::vector<Matrix4>& worlds) const
{
    worlds.resize(m_slots.Count());

    if (!HasHierarchy())
    {
        // Foliage wind: the authored worlds, without the wind's sway (which only rendering presents).
        for (std::size_t slot = 0; slot < m_slots.Count(); ++slot)
        {
            worlds[slot] = m_slots.GetUnswayedPresentationModel(slot);
        }

        return true;
    }

    return EvaluateHierarchy(CommittedSource(), m_hierarchy, m_hierarchyHasChildren, HierarchyInputs{}, worlds, nullptr);
}

bool Scene::InstallHierarchy(SceneHierarchyTopology topology, bool initializeHistory, std::string* error,
    std::span<const RenderObjectTransformUpdate> updates)
{
    std::vector<bool> hasChildren;
    bool hasEdges = false;

    if (!ValidateHierarchyTopology(topology, m_slots.Count(), hasChildren, hasEdges, error))
    {
        return false;
    }

    const size_t count = m_slots.Count();
    std::vector<Matrix4> worlds(count);
    std::vector<const Transform*> overrides(count, nullptr);
    m_slots.m_changedTransforms.reserve(count);

    for(const auto& update : updates)
    {
        if(update.id >= count || overrides[update.id])
        {
            if(error)
            {
                *error = "Hierarchy local update contains an invalid or repeated runtime slot.";
            }

            return false;
        }

        overrides[update.id] = &update.transform;
    }

    HierarchyInputs authored;
    authored.useCommittedPoses = false;
    authored.localOverrides = &overrides;
    HierarchyInputs presented;
    presented.localOverrides = &overrides;

    if(!EvaluateHierarchy(CommittedSource(), topology, hasChildren, authored, worlds, error) ||
        !EvaluateHierarchy(CommittedSource(), topology, hasChildren, presented, worlds, error))
    {
        return false;
    }

    // Every allocation and evaluation precedes the combined local/topology publication.
    // Keep the old world as presentation history when detaching a child.
    if(!hasEdges)
    {
        ClearHierarchy();
    }

    for(const auto& update : updates)
    {
        const auto& local = m_slots.m_locals[update.id];

        if(std::memcmp(&local, &update.transform, sizeof(Transform)) != 0)
        {
            WriteLocal(update.id, update.transform);
            MarkTransformDirty(update.id);
        }
    }

    std::fill(overrides.begin(), overrides.end(), nullptr);

    if(!hasEdges)
    {
        return true;
    }

    // Commit point: only swaps and allocation-free copies follow.
    m_hierarchy = std::move(topology);
    m_hierarchyWorlds.swap(worlds);
    m_hierarchyLocalOverrides.swap(overrides);
    m_hierarchyHasChildren.swap(hasChildren);
    CommitHierarchyWorlds(initializeHistory);
    return true;
}

void Scene::ClearHierarchy() noexcept
{
    if (!HasHierarchy())
    {
        return;
    }

    // Detaching every slot reuses the commit path, which preserves presented history.
    for (auto& parent : m_hierarchy.parentSlots)
    {
        parent.reset();
    }

    CommitHierarchyWorlds(false);
    m_hierarchy.parentSlots.clear();
    m_hierarchy.parentBeforeChild.clear();
    m_hierarchy.levelNodeChildren.clear();
    m_hierarchy.hierarchyRevision = 0;
}

void Scene::SetSlotsRendered(std::span<const RenderObjectID> slots, bool rendered)
{
    for(const RenderObjectID slot : slots)
    {
        if(m_slots.SetRendered(slot, rendered))
        {
            MarkTransformDirty(slot);
        }
    }
}

bool Scene::InsertHierarchyEdges(std::span<const RenderObjectID> slots, std::span<const std::optional<RenderObjectID>> parents,
    std::string* error)
{
    const auto fail = [&](const char* message)
    {
        if(error)
        {
            *error = message;
        }

        return false;
    };
    const std::size_t count = m_slots.Count();

    if(!HasHierarchy() || slots.size() != parents.size() || m_hierarchy.parentSlots.size() != count ||
        m_hierarchyWorlds.size() != count || m_hierarchyHasChildren.size() != count)
    {
        return fail("Hierarchy edges need an installed hierarchy.");
    }

    std::unordered_map<RenderObjectID, std::size_t> fresh;

    for(std::size_t index = 0; index < slots.size(); ++index)
    {
        if(slots[index] >= count || !fresh.emplace(slots[index], index).second || m_hierarchy.parentSlots[slots[index]] ||
            (parents[index] && (*parents[index] >= count || *parents[index] == slots[index])))
        {
            return fail("Hierarchy edges name an invalid or repeated slot.");
        }
    }

    // Worlds, parents first (a new parent may follow its children in the given order).
    std::vector<Matrix4> worlds(slots.size());
    std::vector<std::uint8_t> evaluated(slots.size(), 0);
    std::vector<RenderObjectID> order;
    order.reserve(slots.size());

    for(std::size_t round = 0; order.size() < slots.size(); ++round)
    {
        if(round > slots.size())
        {
            return fail("Hierarchy edges form a cycle.");
        }

        for(std::size_t index = 0; index < slots.size(); ++index)
        {
            if(evaluated[index])
            {
                continue;
            }

            const auto parent = parents[index];
            const auto freshParent = parent ? fresh.find(*parent) : fresh.end();

            if(freshParent != fresh.end() && !evaluated[freshParent->second])
            {
                continue;
            }

            const RenderObjectID slot = slots[index];

            if(!parent)
            {
                worlds[index] = m_slots.GetUnswayedPresentationModel(slot);
            }
            else
            {
                // An existing parent presents its world; a new one was evaluated above.
                const Matrix4 parentWorld = freshParent != fresh.end() ? worlds[freshParent->second] :
                    m_slots.GetUnswayedPresentationModel(*parent);

                if(const char* failure = SceneHierarchy::ValidateParentWorld(parentWorld))
                {
                    return fail(failure);
                }

                if(const char* failure = SceneHierarchy::EvaluateChildWorld(parentWorld, m_slots.m_locals[slot], worlds[index]))
                {
                    return fail(failure);
                }
            }

            evaluated[index] = 1;
            order.push_back(slots[index]);
        }
    }

    // Allocations, then the commit (copies and flags only).
    std::vector<RenderObjectID> evaluation;
    evaluation.reserve(m_hierarchy.parentBeforeChild.size());

    for(const RenderObjectID slot : m_hierarchy.parentBeforeChild)
    {
        if(!fresh.contains(slot))
        {
            evaluation.push_back(slot);
        }
    }

    evaluation.insert(evaluation.end(), order.begin(), order.end());

    if(!m_hierarchy.levelNodeChildren.empty())
    {
        m_hierarchy.levelNodeChildren.resize(count, false);
    }

    m_hierarchy.parentBeforeChild.swap(evaluation);

    for(std::size_t index = 0; index < slots.size(); ++index)
    {
        const RenderObjectID slot = slots[index];
        m_hierarchy.parentSlots[slot] = parents[index];
        m_hierarchyWorlds[slot] = worlds[index];

        if(parents[index])
        {
            m_hierarchyHasChildren[*parents[index]] = true;
            CommitParentedWorld(slot, worlds[index]);
            WritePreviousHierarchyWorld(slot, worlds[index]);
        }
    }

    return true;
}

void Scene::StartHierarchyHistory(std::span<const RenderObjectID> slots) noexcept
{
    for(const RenderObjectID slot : slots)
    {
        if(slot < m_slots.Count() && m_slots.m_hierarchyWorlds[slot])
        {
            WritePreviousHierarchyWorld(slot, m_slots.m_hierarchyWorlds[slot]);
        }
    }
}

void Scene::AppendFreeSlots(std::size_t count)
{
    const std::size_t first = m_slots.Count();
    m_slots.AppendFree(count);
#ifndef NDEBUG
    m_bindingMirror.resize(first + count);
#endif

    for(RenderObjectID slot = first; slot < first + count; ++slot)
    {
        NoteBindingWrite(slot);
    }

    if(HasHierarchy())
    {
        m_hierarchy.parentSlots.resize(first + count);

        for(RenderObjectID slot = first; slot < first + count; ++slot)
        {
            m_hierarchy.parentBeforeChild.push_back(slot);
        }

        // ECS phase 7 (7g-3): the evaluation's per-slot state covers the new slots too (the whole evaluation requires it).
        if(!m_hierarchy.levelNodeChildren.empty())
        {
            m_hierarchy.levelNodeChildren.resize(first + count, false);
        }

        m_hierarchyWorlds.resize(first + count, Matrix4::Identity());
        m_hierarchyLocalOverrides.resize(first + count, nullptr);
        m_hierarchyHasChildren.resize(first + count, false);
    }

    AdvanceStructureInPlace();
}

// One placement value of one slot (the table's column).
void Scene::WriteLocal(RenderObjectID slot, const Transform& value) noexcept
{
    m_slots.m_locals[slot] = value;
}

void Scene::WritePreviousLocal(RenderObjectID slot, const Transform& value) noexcept
{
    m_slots.m_previousLocals[slot] = value;
}

void Scene::WritePose(RenderObjectID slot, const std::optional<Physics::Pose>& value) noexcept
{
    m_slots.m_poses[slot] = value;
}

void Scene::WriteRuntimeLocal(RenderObjectID slot, const std::optional<Transform>& value) noexcept
{
    m_slots.m_runtimeLocals[slot] = value;
}

void Scene::WritePreviousPresented(RenderObjectID slot, const std::optional<Matrix4>& value) noexcept
{
    m_slots.m_previousPresented[slot] = value;
    m_slots.NoteHistory(slot);
}

void Scene::WriteHierarchyWorld(RenderObjectID slot, const std::optional<Matrix4>& value) noexcept
{
    m_slots.m_hierarchyWorlds[slot] = value;
    m_slots.NoteHistory(slot);
}

void Scene::WritePreviousHierarchyWorld(RenderObjectID slot, const std::optional<Matrix4>& value) noexcept
{
    m_slots.m_previousHierarchyWorlds[slot] = value;
    m_slots.NoteHistory(slot);
}

bool Scene::CheckSlotTable(std::string* error) const
{
    // ECS phase 9 (9h-7): the table is the only store; its own invariants, plus the hierarchy covering its slots.
    if(!m_slots.CheckInvariants(error))
    {
        return false;
    }

    if(!m_hierarchy.parentSlots.empty() && m_hierarchy.parentSlots.size() != m_slots.Count())
    {
        if(error)
        {
            *error = "the hierarchy topology does not cover the table's slots";
        }

        return false;
    }

    return true;
}

SceneIdentity Scene::NextIdentity() noexcept
{
    static std::atomic<SceneIdentity> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}
