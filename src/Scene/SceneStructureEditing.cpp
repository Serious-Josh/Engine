#include "Debug/StreamingTelemetry.h"
#include <chrono>
#include "Scene/FileSceneRuntime.h"

#include "Ecs/Registry.h"
#include "Renderer/Renderer.h"
#include "Scene/SceneEcsComponents.h"
#include "Scene/SceneEcsShadow.h"
#include "Scene/FileSceneAssetCatalog.h"
#include "Scene/ResidencyPacing.h"
#include "Scene/SceneLighting.h"

#include <algorithm>
#include <atomic>
#include <string_view>
#include <unordered_set>
#include <vector>

// ECS phase 6 (step 6b): structural edits committed in place on stable slots (FileSceneRuntime.h, DeleteObjectsInPlace).

bool FileSceneRuntime::DeleteObjectsInPlace(Renderer& renderer, std::span<const std::string> objectIDs, std::string& error)
{
    error.clear();
    const auto ineligible = [&](const char* reason)
    {
        error = reason;
        return false;
    };

    // 1. Eligibility: an idle editable scene that the renderer presents, outside any recording or transaction. A composite World
    // keeps the membership path (its ownership rules check whole candidates).
    // ECS phase 9 (9f): during Play only a whole level's batches on the runtime streaming path.
    const bool playStreaming = m_wholeLevelEdit && m_playLevelStreaming;

    if((m_archiveScene && !m_wholeLevelEdit) || !m_readOnlyReason.empty() || HasPreparedScene() || m_materialAssignment ||
        (m_activePresentationAssociation && !playStreaming) ||
        (m_candidateValidator && !m_wholeLevelEdit) || !m_fileScene.HasDocument() || objectIDs.empty())
    {
        return ineligible("The scene is not eligible for an in-place deletion.");
    }

    if(renderer.m_scene->sceneResourceIdentity != m_scene.GetIdentity() || renderer.m_scene->sceneResourceLifetime == 0 ||
        renderer.m_commandRecordingGeneration || renderer.m_activeRecordingGeneration ||
        renderer.m_scene->sceneInitializationAttempt.candidate || renderer.m_commandSubmissionAttempted || renderer.m_scene->geometryUpdateFailed)
    {
        return ineligible("The renderer is not ready for an in-place deletion.");
    }

    auto& resources = renderer.m_scene->rayTracingScene;
    const auto& objects = m_scene.GetSlots();

    // ECS phase 9 (9f): a renderer without a ray-tracing membership (no slots: nothing to mask) takes the deletion too.
    if(!resources.m_membership || (!resources.m_membership->renderObjectToInstance.empty() &&
        resources.m_membership->renderObjectToInstance.size() != objects.size()))
    {
        error = "The scene's slots are not current (the membership has " +
            std::to_string(resources.m_membership ? resources.m_membership->renderObjectToInstance.size() : 0) + " slots, the scene " +
            std::to_string(objects.size()) + ").";
        return false;
    }

    if(!m_objectMapping.committed || m_objectMapping.structureRevision != m_scene.GetStructureRevision())
    {
        return ineligible("The scene's mapping is not current.");
    }

    if(!EnsureEcsRegistryCurrent("DeleteObjectsInPlace"))
    {
        return ineligible("The scene's registry is not current.");
    }

    // 2. The removed set: every id mapped to a live slot, closed under children (no surviving object loses its parent).
    std::unordered_set<std::string_view> removed(objectIDs.begin(), objectIDs.end());
    std::vector<RenderObjectID> slots;
    slots.reserve(objectIDs.size());

    for(const std::string& id : objectIDs)
    {
        const auto mapped = m_objectMapping.idToRuntimeIndex.find(id);

        if(mapped == m_objectMapping.idToRuntimeIndex.end() || !m_scene.IsSlotLive(mapped->second))
        {
            return ineligible("A deleted object is not a live scene object.");
        }

        slots.push_back(mapped->second);
    }

    const Ecs::Registry& registry = m_ecsShadow->Registry();

    for(const std::string& id : objectIDs)
    {
        const SceneEcs::Children* links = registry.TryGet<SceneEcs::Children>(m_ecsShadow->FindEntity(id));

        for(Ecs::Entity child = links ? links->firstChild : Ecs::NullEntity; child != Ecs::NullEntity;
            child = registry.Get<SceneEcs::Children>(child).nextSibling)
        {
            if(!removed.contains(m_ecsShadow->EntityRuntimeID(child)))
            {
                return ineligible("A deleted object keeps a surviving child.");
            }
        }
    }

    // Every id once, every one an authored object, by document position: the hierarchy state's forest (the authored ids in
    // document order), or (ECS phase 8, 8k-3d) the registry's entities in document order when the forest does not describe them.
    const std::size_t documentCount = AuthoredObjectCount();
    std::vector<std::uint8_t> removedByIndex(documentCount, 0);
    std::size_t present = 0;
    std::size_t positions = 0;

    if(m_hierarchy.GetRevision() != 0 && m_hierarchy.GetForest().objectIDs.size() == documentCount)
    {
        const auto& ids = m_hierarchy.GetForest().objectIDs;
        positions = ids.size();

        // A level's objects stand together and leave in batches from its end: look from where the last batch was, outwards, until
        // all are found.
        std::size_t above = (std::min)(m_lastRemovedPosition, ids.size());
        std::size_t below = above;
        const auto look = [&](std::size_t index)
        {
            removedByIndex[index] = removed.contains(ids[index]) ? 1 : 0;
            present += removedByIndex[index];

            if(removedByIndex[index])
            {
                m_lastRemovedPosition = index;
            }
        };

        while(present < objectIDs.size() && (below > 0 || above < ids.size()))
        {
            if(below > 0)
            {
                look(--below);
            }

            if(above < ids.size())
            {
                look(above++);
            }
        }
    }
    else
    {
        const std::vector<Ecs::Entity> ordered = m_ecsShadow->EntitiesInDocumentOrder();
        positions = ordered.size();
        // The removed entities, marked by entity index (no id string per entity).
        std::vector<std::uint8_t> removedEntity;

        for(const std::string& id : objectIDs)
        {
            const Ecs::Entity entity = m_ecsShadow->FindEntity(id);

            if(entity != Ecs::NullEntity)
            {
                removedEntity.resize((std::max)(removedEntity.size(), static_cast<std::size_t>(entity.index) + 1), 0);
                removedEntity[entity.index] = 1;
            }
        }

        for(std::size_t index = 0; index < ordered.size() && index < removedByIndex.size(); ++index)
        {
            const std::uint32_t entity = ordered[index].index;
            removedByIndex[index] = entity < removedEntity.size() ? removedEntity[entity] : 0;
            present += removedByIndex[index];
        }
    }

    if(removed.size() != objectIDs.size() || present != objectIDs.size() || present > documentCount ||
        positions != documentCount)
    {
        return ineligible("Deleted object ids repeat or are absent from the document.");
    }

    const std::uint64_t fence = renderer.m_commandContext.GetLastSubmissionFenceValue();
    const ValidatedObjectIndex& indexBefore = CurrentValidatedIndex();
    const bool indexWasValid = indexBefore.valid;
    const bool hierarchyWasCurrent = RetainedHierarchyCurrent();
    InPlaceStructureEdit edit;
    edit.fromStructureRevision = m_scene.GetStructureRevision();
    edit.fromEditRevision = m_fileScene.GetEditRevision();
    edit.removedSlots = slots;
    m_transformSystem->UnlinkSlots(slots);

    // 3. Commit. The registry and the document (while it holds its objects) lose the objects (order kept), their slots become
    // tombstones (inert, instance masked), the mapping and hierarchy state lose them. Nothing else moves.
    if(m_fileScene.ObjectsReleased())
    {
        m_fileScene.MarkEdited();
    }
    else
    {
        SceneDocument& document = m_fileScene.EditDocument();
        std::erase_if(document.objects, [&](const SceneObjectDocument& object) { return removed.contains(object.id); });
    }

    for(std::size_t index = 0; index < slots.size(); ++index)
    {
        const RenderObjectID slot = slots[index];
        m_objectMapping.idToRuntimeIndex.erase(objectIDs[index]);
        m_scene.MutableCommittedBinding(slot) = RenderSlotBinding{};
        m_scene.TombstoneSlot(slot, fence);
        resources.MaskInstance(slot);
    }

    m_scene.AdvanceStructureInPlace();
    m_objectMapping.structureRevision = m_scene.GetStructureRevision();
    InvalidateValidatedObjects();
    m_ecsShadow->RemoveObjects(objectIDs, CurrentEcsShadowStamp());

    // The forest without the removed objects (no rebuild when it describes the document as it was).
    const bool forestCurrent = m_hierarchy.GetRevision() != 0 && m_hierarchy.GetForest().objectIDs.size() == documentCount;

    if(!(forestCurrent && m_hierarchy.RemoveObjects(removedByIndex)) && !m_hierarchy.Update(BuildRegistrySkeleton(), &error))
    {
        // Cannot happen for a parent-closed removal of a validated forest; the next association check reports it.
        return true;
    }

    // ECS phase 9 (9d-3): a deletion that removes the last parent-child edge leaves a flat forest; the installed topology goes
    // too (the association check expects none for a flat forest). Found when a World's last loaded Local Level unloads; a
    // standalone scene losing its last parented pair is the same case.
    const auto& remaining = m_hierarchy.GetForest().parents;

    if(m_scene.HasHierarchy() && std::none_of(remaining.begin(), remaining.end(),
        [](const std::optional<std::size_t>& parent) { return parent.has_value(); }))
    {
        m_scene.ClearHierarchy();
    }

    if(m_scene.HasHierarchy())
    {
        m_scene.m_hierarchy.hierarchyRevision = m_hierarchy.GetRevision();
    }

    m_transformSystem->OnSlotsTombstoned(m_scene, slots);
    PatchValidatedIndex(indexWasValid, slots, {}, {});
    PatchRetainedHierarchy(hierarchyWasCurrent, &removedByIndex, {}, {});
    RemoveLightsFromCache(slots);
    edit.toStructureRevision = m_scene.GetStructureRevision();
    edit.toEditRevision = m_fileScene.GetEditRevision();
    m_lastInPlaceStructureEdit = std::move(edit);
    return true;
}

bool FileSceneRuntime::BuildHierarchyEntriesFromRegistry(std::vector<SceneHierarchyEntry>& entries) const
{
    entries.clear();

    // ECS phase 8 (8k-3d prep): Worlds too; a Local Level root's parent is its level node (the level root entity, whose runtime id
    // is the level's), as the document's parent id says.
    if(!m_ecsShadow || !m_ecsShadow->IsCurrent(CurrentEcsShadowStamp()))
    {
        return false;
    }

    GetSlotEntity(0);
    const Ecs::Registry& registry = m_ecsShadow->Registry();
    const std::vector<Ecs::Entity> ordered = m_ecsShadow->EntitiesInDocumentOrder();

    if(ordered.size() != m_ecsShadow->AuthoredCount() || ordered.size() != m_scene.GetAuthoredSlotCount())
    {
        return false;
    }

    entries.reserve(ordered.size());

    for(const Ecs::Entity entity : ordered)
    {
        const SceneEcs::Name* name = registry.TryGet<SceneEcs::Name>(entity);
        const SceneEcs::RenderSlot* slot = registry.TryGet<SceneEcs::RenderSlot>(entity);
        const SceneEcs::Parent* parent = registry.TryGet<SceneEcs::Parent>(entity);

        if(name == nullptr || slot == nullptr)
        {
            entries.clear();
            return false;
        }

        entries.push_back({m_ecsShadow->EntityRuntimeID(entity), name->value, slot->slot,
            parent != nullptr ? m_ecsShadow->EntityRuntimeID(parent->entity) : std::string()});
    }

    SceneEcsShadow::CountRegistryRead();
    return true;
}

std::size_t FileSceneRuntime::AuthoredObjectCount() const noexcept
{
    return m_fileScene.ObjectsReleased() && m_ecsShadow ? m_ecsShadow->AuthoredCount() : m_fileScene.GetDocument().objects.size();
}

std::vector<Ecs::Entity> FileSceneRuntime::AuthoredEntitiesInOrder() const
{
    if(!m_ecsShadow || !IsEcsRegistryCurrent())
    {
        return {};
    }

    SceneEcsShadow::CountRegistryRead();
    return m_ecsShadow->EntitiesInDocumentOrder();
}

std::vector<SceneObjectDocument> FileSceneRuntime::BuildRegistrySkeleton() const
{
    std::vector<SceneObjectDocument> objects;

    if(!m_ecsShadow)
    {
        return objects;
    }

    const Ecs::Registry& registry = m_ecsShadow->Registry();
    const std::vector<Ecs::Entity> ordered = m_ecsShadow->EntitiesInDocumentOrder();
    objects.resize(ordered.size());

    for(std::size_t index = 0; index < ordered.size(); ++index)
    {
        const SceneEcs::Name* name = registry.TryGet<SceneEcs::Name>(ordered[index]);
        const SceneEcs::Parent* parent = registry.TryGet<SceneEcs::Parent>(ordered[index]);
        objects[index].id = m_ecsShadow->EntityRuntimeID(ordered[index]);
        objects[index].name = name != nullptr ? name->value : std::string();
        objects[index].parentID = parent != nullptr ? m_ecsShadow->EntityRuntimeID(parent->entity) : std::string();
    }

    SceneEcsShadow::CountRegistryRead();
    return objects;
}

const Ecs::Registry* FileSceneRuntime::GetCurrentRegistry(std::vector<Ecs::Entity>& ordered) const
{
    ordered.clear();

    // ECS phase 8 (8k-3a): Worlds too (every level's authored entities), with the slots synced from the registry first.
    if(!LightExtractionEnabled() || !m_ecsShadow || !m_ecsShadow->IsCurrent(CurrentEcsShadowStamp()))
    {
        return nullptr;
    }

    GetSlotEntity(0);
    ordered = m_ecsShadow->EntitiesInDocumentOrder();
    const Ecs::Registry& registry = m_ecsShadow->Registry();

    if(ordered.size() != m_ecsShadow->AuthoredCount() || ordered.size() != m_scene.GetAuthoredSlotCount() ||
        !std::all_of(ordered.begin(), ordered.end(), [&](Ecs::Entity entity) { return registry.Has<SceneEcs::RenderSlot>(entity); }))
    {
        ordered.clear();
        return nullptr;
    }

    SceneEcsShadow::CountRegistryRead();
    return &registry;
}

std::uint64_t FileSceneRuntime::GetSlotOrderKey(RenderObjectID slot) const
{
    // ECS phase 8 (8k-3a): through the slot's entity.
    const Ecs::Entity entity = GetSlotEntity(slot);
    const SceneEcs::DocumentOrder* order = entity != Ecs::NullEntity ?
        m_ecsShadow->Registry().TryGet<SceneEcs::DocumentOrder>(entity) : nullptr;
    return order ? order->key : 0;
}

bool FileSceneRuntime::RetainedHierarchyCurrent() const
{
    if(!m_retainedHierarchy || !m_retainedHierarchy->patchable)
    {
        return false;
    }

    const ValidatedObjectIndex& index = CurrentValidatedIndex();
    return index.valid && m_retainedHierarchy->storage == index.storage && m_retainedHierarchy->editRevision == index.editRevision &&
        m_retainedHierarchy->validityEpoch == index.validityEpoch &&
        m_retainedHierarchy->patchable->entries.size() == AuthoredObjectCount();
}

void FileSceneRuntime::PatchRetainedHierarchyMove(bool wasCurrent, std::size_t from, std::size_t to) noexcept
{
    const ValidatedObjectIndex& index = CurrentValidatedIndex();

    if(!wasCurrent || !index.valid || !m_retainedHierarchy || !m_retainedHierarchy->patchable)
    {
        m_retainedHierarchy.reset();
        return;
    }

    try
    {
        SceneHierarchySnapshot& snapshot = *m_retainedHierarchy->patchable;

        if(from >= snapshot.entries.size() || to >= snapshot.entries.size())
        {
            m_retainedHierarchy.reset();
            return;
        }

        auto& entries = snapshot.entries;

        if(from < to)
        {
            std::rotate(entries.begin() + static_cast<std::ptrdiff_t>(from), entries.begin() + static_cast<std::ptrdiff_t>(from) + 1,
                entries.begin() + static_cast<std::ptrdiff_t>(to) + 1);
        }
        else
        {
            std::rotate(entries.begin() + static_cast<std::ptrdiff_t>(to), entries.begin() + static_cast<std::ptrdiff_t>(from),
                entries.begin() + static_cast<std::ptrdiff_t>(from) + 1);
        }

        SceneHierarchySnapshot::Patch patch;
        patch.fromRevision = snapshot.revision;
        patch.removedPositions.push_back(from);
        patch.insertedPositions.push_back(to);
        snapshot.forest = m_hierarchy.GetRevision() != 0 && m_hierarchy.GetForest().objectIDs.size() == entries.size() ?
            m_hierarchy.GetSharedForest() : nullptr;
        ++snapshot.revision;
        snapshot.lastPatch = std::move(patch);
        m_retainedHierarchy->storage = index.storage;
        m_retainedHierarchy->editRevision = index.editRevision;
        m_retainedHierarchy->validityEpoch = index.validityEpoch;

#ifndef NDEBUG
        if(SceneEcsShadow::CheckEnabled())
        {
            std::vector<SceneHierarchyEntry> rebuilt;
            bool same = BuildHierarchyEntriesFromRegistry(rebuilt) && entries.size() == rebuilt.size();

            for(std::size_t position = 0; same && position < rebuilt.size(); ++position)
            {
                same = entries[position].objectID == rebuilt[position].objectID && entries[position].name == rebuilt[position].name &&
                    entries[position].parentID == rebuilt[position].parentID && entries[position].runtimeIndex == rebuilt[position].runtimeIndex;
            }

            if(!same)
            {
                SceneEcsShadow::ReportFailure("PatchRetainedHierarchyMove", "the moved hierarchy rows differ from a rebuild");
                m_retainedHierarchy.reset();
            }
        }
#endif
    }
    catch(...)
    {
        m_retainedHierarchy.reset();
    }
}

void FileSceneRuntime::PatchRetainedHierarchy(bool wasCurrent, const std::vector<std::uint8_t>* removed,
    std::span<const std::size_t> insertedPositions, std::span<const SceneObjectDocument* const> insertedObjects) noexcept
{
    const ValidatedObjectIndex& index = CurrentValidatedIndex();

    if(!wasCurrent || !index.valid)
    {
        m_retainedHierarchy.reset();
        return;
    }

    try
    {
        SceneHierarchySnapshot& snapshot = *m_retainedHierarchy->patchable;
        SceneHierarchySnapshot::Patch patch;
        patch.fromRevision = snapshot.revision;

        if(removed)
        {
            if(removed->size() != snapshot.entries.size())
            {
                m_retainedHierarchy.reset();
                return;
            }

            std::size_t kept = 0;

            for(std::size_t position = 0; position < snapshot.entries.size(); ++position)
            {
                if((*removed)[position])
                {
                    patch.removedPositions.push_back(position);
                    continue;
                }

                if(kept != position)
                {
                    snapshot.entries[kept] = std::move(snapshot.entries[position]);
                }

                ++kept;
            }

            snapshot.entries.resize(kept);
        }

        if(insertedObjects.size() != insertedPositions.size())
        {
            m_retainedHierarchy.reset();
            return;
        }

        if(!insertedPositions.empty())
        {
            // Merge: the kept entries in order, the inserted objects at their positions.
            std::vector<SceneHierarchyEntry> merged;
            merged.reserve(snapshot.entries.size() + insertedPositions.size());
            std::size_t kept = 0;
            auto inserted = insertedPositions.begin();

            for(std::size_t position = 0; position < snapshot.entries.size() + insertedPositions.size(); ++position)
            {
                if(inserted != insertedPositions.end() && *inserted == position)
                {
                    const SceneObjectDocument& object = *insertedObjects[static_cast<std::size_t>(inserted - insertedPositions.begin())];
                    merged.push_back({object.id, object.name, m_objectMapping.idToRuntimeIndex.at(object.id), object.parentID});
                    ++inserted;
                    continue;
                }

                merged.push_back(std::move(snapshot.entries.at(kept++)));
            }

            snapshot.entries = std::move(merged);
            patch.insertedPositions.assign(insertedPositions.begin(), insertedPositions.end());
        }

        snapshot.forest = m_hierarchy.GetRevision() != 0 && m_hierarchy.GetForest().objectIDs.size() == snapshot.entries.size() ?
            m_hierarchy.GetSharedForest() : nullptr;
        ++snapshot.revision;
        snapshot.lastPatch = std::move(patch);
        m_retainedHierarchy->storage = index.storage;
        m_retainedHierarchy->editRevision = index.editRevision;
        m_retainedHierarchy->validityEpoch = index.validityEpoch;

#ifndef NDEBUG
        // ECS phase 6 Debug compare: the patched entries equal a whole rebuild (ECS phase 8, 8k-3d: from the registry).
        if(SceneEcsShadow::CheckEnabled())
        {
            std::vector<SceneHierarchyEntry> rebuilt;
            bool same = BuildHierarchyEntriesFromRegistry(rebuilt) && snapshot.entries.size() == rebuilt.size();

            for(std::size_t position = 0; same && position < rebuilt.size(); ++position)
            {
                const auto& object = rebuilt[position];
                const auto& entry = snapshot.entries[position];
                same = entry.objectID == object.objectID && entry.name == object.name && entry.parentID == object.parentID &&
                    entry.runtimeIndex == object.runtimeIndex;
            }

            if(!same)
            {
                SceneEcsShadow::ReportFailure("PatchRetainedHierarchy", "the patched hierarchy snapshot differs from a rebuild");
                m_retainedHierarchy.reset();
            }
        }
#endif
    }
    catch(...)
    {
        m_retainedHierarchy.reset();
    }
}

void FileSceneRuntime::MarkInsertedLevelNodeChildren(std::span<const SceneStructureDelta::PlacedObject> arriving,
    std::span<const RenderObjectID> slots) noexcept
{
    // ECS phase 9 (9d-3): a committed Local Level's roots are children of its node; simulation still treats them as roots
    // (SceneHierarchyTopology::levelNodeChildren), as a whole installation marks them.
    for(std::size_t index = 0; index < arriving.size() && index < slots.size(); ++index)
    {
        if(arriving[index].object.parentIsLevelNode)
        {
            try
            {
                m_scene.m_hierarchy.levelNodeChildren.resize(m_scene.GetSlots().Count(), false);
            }
            catch(...)
            {
                return;
            }

            m_scene.m_hierarchy.levelNodeChildren[slots[index]] = true;
        }
    }
}

bool FileSceneRuntime::InstallInsertedEdges(std::span<const SceneStructureDelta::PlacedObject> arriving,
    std::span<const RenderObjectID> slots, std::string& error)
{
    const std::size_t count = m_scene.GetSlots().Count();
    SceneHierarchyTopology topology;

    // An installed hierarchy takes the new edges incrementally (only the new slots evaluated).
    if(m_scene.HasHierarchy())
    {
        std::unordered_map<std::string_view, RenderObjectID> arrivingSlots;
        std::vector<std::optional<RenderObjectID>> parents(arriving.size());

        for(std::size_t index = 0; index < arriving.size(); ++index)
        {
            arrivingSlots.emplace(arriving[index].object.id, slots[index]);
        }

        for(std::size_t index = 0; index < arriving.size(); ++index)
        {
            const std::string& parentID = arriving[index].object.parentID;

            if(parentID.empty())
            {
                continue;
            }

            if(const auto found = arrivingSlots.find(parentID); found != arrivingSlots.end())
            {
                parents[index] = found->second;
            }
            else if(const auto mapped = m_objectMapping.idToRuntimeIndex.find(parentID); mapped != m_objectMapping.idToRuntimeIndex.end())
            {
                parents[index] = mapped->second;
            }
            else
            {
                error = "an inserted object's parent has no slot";
                return false;
            }
        }

        if(!m_scene.InsertHierarchyEdges(slots, parents, &error))
        {
            return false;
        }

        MarkInsertedLevelNodeChildren(arriving, slots);
        return true;
    }

    if(m_scene.HasHierarchy())
    {
        topology = m_scene.m_hierarchy;
    }
    else
    {
        // A flat scene gains its first edges: every slot a root, in slot order.
        topology.parentBeforeChild.reserve(count);

        for(RenderObjectID slot = 0; slot < count; ++slot)
        {
            topology.parentBeforeChild.push_back(slot);
        }
    }

    topology.parentSlots.resize(count);

    if(!topology.levelNodeChildren.empty())
    {
        topology.levelNodeChildren.resize(count, false);
    }

    std::unordered_map<std::string_view, RenderObjectID> arrivingSlots;

    for(std::size_t index = 0; index < arriving.size(); ++index)
    {
        arrivingSlots.emplace(arriving[index].object.id, slots[index]);
    }

    const auto slotOf = [&](const std::string& id) -> std::optional<RenderObjectID>
    {
        if(const auto found = arrivingSlots.find(id); found != arrivingSlots.end())
        {
            return found->second;
        }

        const auto found = m_objectMapping.idToRuntimeIndex.find(id);
        return found != m_objectMapping.idToRuntimeIndex.end() ? std::optional<RenderObjectID>(found->second) : std::nullopt;
    };

    for(std::size_t index = 0; index < arriving.size(); ++index)
    {
        const std::string& parentID = arriving[index].object.parentID;
        topology.parentSlots[slots[index]] = parentID.empty() ? std::nullopt : slotOf(parentID);

        if(!parentID.empty() && !topology.parentSlots[slots[index]])
        {
            error = "an inserted object's parent has no slot";
            return false;
        }
    }

    // The new slots leave the evaluation order and rejoin at its end, each after its parent (the arriving order need not put
    // parents first).
    std::unordered_set<RenderObjectID> newSlots(slots.begin(), slots.end());
    std::erase_if(topology.parentBeforeChild, [&](RenderObjectID slot) { return newSlots.contains(slot); });
    std::unordered_set<RenderObjectID> placed;

    for(std::size_t round = 0; placed.size() < slots.size(); ++round)
    {
        if(round > slots.size())
        {
            error = "the inserted objects' parents form a cycle";
            return false;
        }

        for(const RenderObjectID slot : slots)
        {
            const std::optional<RenderObjectID> parent = topology.parentSlots[slot];

            if(!placed.contains(slot) && (!parent || !newSlots.contains(*parent) || placed.contains(*parent)))
            {
                topology.parentBeforeChild.push_back(slot);
                placed.insert(slot);
            }
        }
    }

    if(!m_scene.InstallHierarchy(std::move(topology), false, &error))
    {
        return false;
    }

    // A new object's history starts at its first presented world (previous equals current, as at load).
    m_scene.StartHierarchyHistory(slots);
    MarkInsertedLevelNodeChildren(arriving, slots);
    return true;
}

bool FileSceneRuntime::InsertObjectsInPlace(Renderer& renderer, FileSceneAssetCatalog& catalog,
    std::span<const SceneStructureDelta::PlacedObject> arriving, std::vector<RenderObjectID>& pendingMeshSlots,
    std::string& error)
{
    error.clear();
    pendingMeshSlots.clear();
    StreamingTelemetry::PhaseClock commitParts;
    StreamingTelemetry::AddSample(StreamingTelemetry::Sample::CommitObjects, arriving.size());
    const bool timed = StreamingTelemetry::Enabled();
    std::uint64_t materialNanoseconds = 0;
    const auto ineligible = [&](const std::string& reason)
    {
        error = reason;
        return false;
    };

    // ECS phase 9 (9d-3): a whole composite level (CommitLevel) is eligible; its objects were validated as a whole by the
    // all-at-once build they come from.
    // ECS phase 9 (9f): during Play only a whole level's batches on the runtime streaming path.
    const bool playStreaming = m_wholeLevelEdit && m_playLevelStreaming;

    if(arriving.empty() || (m_archiveScene && !m_wholeLevelEdit) || !m_readOnlyReason.empty() || HasPreparedScene() || m_materialAssignment ||
        (m_activePresentationAssociation && !playStreaming) || (m_candidateValidator && !m_wholeLevelEdit) || !m_fileScene.HasDocument() ||
        !m_ecsShadow ||
        (!m_ecsShadow->Levels().empty() && !m_wholeLevelEdit))
    {
        return ineligible("The scene is not eligible for an in-place insertion.");
    }

    if(renderer.m_scene->sceneResourceIdentity != m_scene.GetIdentity() || renderer.m_scene->sceneResourceLifetime == 0 ||
        renderer.m_commandRecordingGeneration || renderer.m_activeRecordingGeneration ||
        renderer.m_scene->sceneInitializationAttempt.candidate || renderer.m_commandSubmissionAttempted || renderer.m_scene->geometryUpdateFailed)
    {
        return ineligible("The renderer is not ready for an in-place insertion.");
    }

    if(!m_objectMapping.committed || m_objectMapping.structureRevision != m_scene.GetStructureRevision() ||
        !EnsureEcsRegistryCurrent("InsertObjectsInPlace"))
    {
        return ineligible("The scene's mapping or registry is not current.");
    }

    const std::size_t finalCount = AuthoredObjectCount() + arriving.size();
    std::vector<RenderSlotValue> presented;
    presented.reserve(arriving.size());
    std::unordered_set<std::string_view> ids;
    bool addsLight = false;
    bool parented = false;

    for(const SceneStructureDelta::PlacedObject& placed : arriving)
    {
        ids.insert(placed.object.id);
    }

    if(ids.size() != arriving.size())
    {
        return ineligible("An inserted object id repeats.");
    }

    FileSceneAssetCatalog::SharedReferences references;
    FileSceneAssetCatalog::SharedReferences* const sharedReferences =
        ResidencyPacing::PreparedRecordsEnabled() ? &references : nullptr;
    bool componentsValidated = m_wholeLevelEdit && m_levelCommit && m_levelCommit->componentsValidated;
#ifndef NDEBUG
    componentsValidated = false;
#endif

    for(std::size_t index = 0; index < arriving.size(); ++index)
    {
        const SceneObjectDocument& object = arriving[index].object;
        std::string validation;

        // ECS phase 7 (7g-3): a parented object's parent is an existing object or arrives with it; simulation components stay
        // root-only (a parented one is left to the membership path's whole validation).
        const bool hasParent = !object.parentID.empty();
        const bool parentKnown = !hasParent || (object.parentID != object.id &&
            (m_objectMapping.idToRuntimeIndex.contains(object.parentID) || ids.contains(object.parentID)));
        // 9d-3: a whole level's objects passed the composite's rules (physics under the level root, the level-node parent flag,
        // the Main Camera policy) when it was built.
        const bool rootOnly = !m_wholeLevelEdit && hasParent && (object.physics || object.triggerCollider || object.characterController);
        parented = parented || hasParent;

        if(arriving[index].index >= finalCount || (index > 0 && arriving[index].index <= arriving[index - 1].index) ||
            !parentKnown || rootOnly || (object.parentIsLevelNode && !m_wholeLevelEdit) || object.id.empty() ||
            m_objectMapping.idToRuntimeIndex.contains(object.id) || (object.camera && object.camera->main && !m_wholeLevelEdit) ||
            (!componentsValidated && !ValidateSceneObjectComponents(object, &validation)))
        {
            return ineligible("An inserted object is not a valid new object: " + object.id);
        }

        // Presented as the membership path resolves it; a mesh stays pending until the residency path publishes it.
        ResolvedSceneObject resolved;
        const auto lookupStart = timed ? StreamingTelemetry::Clock::now() : StreamingTelemetry::Clock::time_point{};
        const bool prepared = catalog.PrepareEditorObject(object, resolved, &error, sharedReferences);
        materialNanoseconds += timed ? StreamingTelemetry::ElapsedNanoseconds(lookupStart) : 0;

        if(!prepared || !resolved.renderObject.GetMaterial())
        {
            return ineligible("An inserted object's material is not resident: " + object.id + (error.empty() ? "" : " (" + error + ")"));
        }

        // The slot materials (overrides included) stay: residency publishes the mesh with them.
        RenderSlotBinding binding = resolved.renderObject.GetBinding();

        if(!object.meshReference.empty())
        {
            binding.mesh = nullptr;
        }

        RenderSlotValue value = resolved.renderObject.WithBinding(std::move(binding));
        value.transform = object.transform;
        value.previousTransform = object.transform;
        presented.push_back(std::move(value));
        addsLight = addsLight || object.light.has_value();
    }

    // CommitChecks includes the lookups, which CommitMaterials gives on their own.
    commitParts.Mark(StreamingTelemetry::Sample::CommitChecks);
    StreamingTelemetry::AddSample(StreamingTelemetry::Sample::CommitMaterials, materialNanoseconds);
    StreamingTelemetry::AddSample(StreamingTelemetry::Sample::LookupMeshCheck, references.meshCheckNanoseconds);
    StreamingTelemetry::AddSample(StreamingTelemetry::Sample::LookupMeshFind, references.meshFindNanoseconds);
    StreamingTelemetry::AddSample(StreamingTelemetry::Sample::LookupMaterial, references.materialNanoseconds);

    // Streaming phase 1 (p1-01): every bound material is in the material table before a slot names it. A streamed level's were
    // admitted before its commit began (Engine::AdvanceLevelLoads); this covers the other callers.
    std::vector<Material*> bound;

    for(const RenderSlotValue& value : presented)
    {
        bound.push_back(value.GetMaterial());

        for(const auto& [slotID, material] : value.GetSlotMaterials())
        {
            bound.push_back(material);
        }
    }

    if(catalog.AdmitUnpublished(renderer, bound, error) != FileSceneAssetCatalog::MaterialAdmissionStep::Ready)
    {
        return ineligible("An inserted object's material could not join the material table: " + error);
    }

    commitParts.Mark(StreamingTelemetry::Sample::CommitAdmission);

    // Slots: retired ones first (lowest), else new ones with headroom (a sixteenth of the scene, at least 64).
    m_scene.RetireSlots(renderer.m_commandContext.GetCompletedFenceValue());
    // ECS phase 9 (9e-7): kept by the scene (no count over every slot per insertion).
    const std::size_t free = m_scene.CountFreeSlots();

    InPlaceStructureEdit edit;
    edit.fromStructureRevision = m_scene.GetStructureRevision();
    edit.fromEditRevision = m_fileScene.GetEditRevision();
    // Before any growth (which changes the index's key): whether the index and retained hierarchy describe the document.
    const ValidatedObjectIndex& indexBefore = CurrentValidatedIndex();
    const bool indexWasValid = indexBefore.valid;
    const bool hierarchyWasCurrent = RetainedHierarchyCurrent();
    const bool parentsWereChecked = ResidencyPacing::KeepSessionChecksEnabled() &&
        m_hierarchyAssociationKey == HierarchyAssociationKey();

    // A level joining Play takes none of the slots kept for spawns.
    const std::size_t needed = arriving.size() + m_playSlotReserve;

    if(free < needed)
    {
        const std::size_t grow = (std::max)(needed - free,
            (std::max)(std::size_t{64}, m_scene.GetSlots().Count() / 16));

        if(!renderer.m_scene->rayTracingScene.AppendEmptySlots(grow))
        {
            return ineligible("The renderer membership cannot grow its slots.");
        }

        // The appended slots' committed bindings and revisions are the table's (empty, revision 0).
        m_scene.AppendFreeSlots(grow);
        m_objectMapping.structureRevision = m_scene.GetStructureRevision();
        m_transformSystem->OnSlotsAppended(m_scene);

        if(m_lightingCache)
        {
            m_lightingCache->entryBySlot.resize(m_scene.GetSlots().Count(), -1);
        }

        ++m_lastSlotGrowth;
    }

    const bool forestCurrent = m_hierarchy.GetRevision() != 0 &&
        m_hierarchy.GetForest().objectIDs.size() == AuthoredObjectCount();
    std::vector<RenderObjectID> slots;

    for(std::size_t index = 0; index < arriving.size(); ++index)
    {
        slots.push_back(*m_scene.TakeFreeSlot());
    }

    // 7g-3: the new slots present their objects; a parented insertion installs the topology with the new edges (parents before
    // children in the evaluation order). The installation validates every world before it commits; when it refuses, the slots
    // go back to free and nothing else has changed.
    for(std::size_t index = 0; index < arriving.size(); ++index)
    {
        m_scene.PlaceSlotObject(slots[index], presented[index]);
        m_scene.MarkTransformDirty(slots[index]);
    }

    commitParts.Mark(StreamingTelemetry::Sample::CommitSlots);

    if(parented)
    {
        std::string topologyError;

        if(!InstallInsertedEdges(arriving, slots, topologyError))
        {
            for(const RenderObjectID slot : slots)
            {
                m_scene.PlaceSlotObject(slot, RenderSlotValue{});
                m_scene.TombstoneSlot(slot, 0);
            }

            m_scene.RetireSlots(renderer.m_commandContext.GetCompletedFenceValue());
            return ineligible("The inserted objects' hierarchy cannot be installed: " + topologyError);
        }
    }

    commitParts.Mark(StreamingTelemetry::Sample::CommitParents);

    // Commit.
    // Ascending positions: each insertion lands where the edit recorded it (only the objects after it move). ECS phase 8 (8k-3d):
    // the document takes them only while it holds its objects.
    std::vector<std::size_t> positions;
    std::vector<const SceneObjectDocument*> insertedObjects;

    if(m_fileScene.ObjectsReleased())
    {
        m_fileScene.MarkEdited();
    }
    else
    {
        SceneDocument& document = m_fileScene.EditDocument();

        if(document.objects.capacity() < finalCount)
        {
            document.objects.reserve(finalCount + finalCount / 8 + 128);
        }

        std::vector<std::size_t> places;
        std::vector<SceneObjectDocument> objects;
        objects.reserve(arriving.size());

        for(const SceneStructureDelta::PlacedObject& placed : arriving)
        {
            places.push_back(placed.index);
            objects.push_back(placed.object);
        }

        InsertPlaced(document.objects, places, objects);
    }

    for(const SceneStructureDelta::PlacedObject& placed : arriving)
    {
        positions.push_back(placed.index);
        insertedObjects.push_back(&placed.object);
    }

    commitParts.Mark(StreamingTelemetry::Sample::CommitDocument);

    for(std::size_t index = 0; index < arriving.size(); ++index)
    {
        const RenderObjectID slot = slots[index];
        m_objectMapping.idToRuntimeIndex.emplace(arriving[index].object.id, slot);
        m_scene.MutableCommittedBinding(slot) = presented[index].GetBinding();
        ++m_scene.MutableBindingRevision(slot);

        if(!arriving[index].object.meshReference.empty())
        {
            pendingMeshSlots.push_back(slot);
        }
    }

    m_scene.AdvanceStructureInPlace();
    m_objectMapping.structureRevision = m_scene.GetStructureRevision();
    InvalidateValidatedObjects();
    commitParts.Mark(StreamingTelemetry::Sample::CommitMapping);
    m_ecsShadow->InsertObjects(arriving, CurrentEcsShadowStamp(), forestCurrent ?
        &m_hierarchy.GetForest().objectIDs : nullptr);
    commitParts.Mark(StreamingTelemetry::Sample::CommitRegistry);

    std::vector<SceneHierarchy::State::InsertedObject> forestInserted;
    forestInserted.reserve(arriving.size());

    for(const SceneStructureDelta::PlacedObject& placed : arriving)
    {
        forestInserted.push_back({placed.index, placed.object.id, placed.object.parentID});
    }

    const bool insertedInTree = forestCurrent && m_hierarchy.InsertObjects(forestInserted);

    if(!insertedInTree)
    {
        m_hierarchy.Update(BuildRegistrySkeleton(), &error);
    }

    commitParts.Mark(StreamingTelemetry::Sample::CommitTree);

#ifndef NDEBUG
    // ECS phase 7 Debug compare: the incremental forest has a whole build's objects, parents, children and roots, and an
    // evaluation order that puts every parent first.
    if(SceneEcsShadow::CheckEnabled() && m_hierarchy.GetRevision() != 0)
    {
        SceneHierarchy::Forest built;
        std::string buildError;
        const SceneHierarchy::Forest& forest = m_hierarchy.GetForest();
        bool same = SceneHierarchy::Build(BuildRegistrySkeleton(), built, &buildError) && forest.objectIDs == built.objectIDs &&
            forest.parentIDs == built.parentIDs && forest.parents == built.parents && forest.children == built.children &&
            forest.roots == built.roots && forest.parentBeforeChild.size() == built.parentBeforeChild.size();
        std::vector<std::uint8_t> seen(forest.objectIDs.size(), 0);

        for(const std::size_t index : forest.parentBeforeChild)
        {
            same = same && index < seen.size() && !seen[index] && (!forest.parents[index] || seen[*forest.parents[index]]);
            seen[index < seen.size() ? index : 0] = 1;
        }

        if(!same)
        {
            SceneEcsShadow::ReportFailure("InsertObjectsInPlace", "the incremental forest differs from a whole build");
        }
    }
#endif

    if(m_scene.HasHierarchy())
    {
        m_scene.m_hierarchy.hierarchyRevision = m_hierarchy.GetRevision();
    }

    // The registry and the tree took the same parents for the new objects, and those of the others did not change.
    if(parentsWereChecked && insertedInTree)
    {
        m_hierarchyAssociationKey = HierarchyAssociationKey();
#ifndef NDEBUG
        if(SceneEcsShadow::CheckEnabled())
        {
            std::string parentError;
            m_hierarchyAssociationKey.clear();

            if(!ValidateHierarchyAssociation(&parentError))
            {
                SceneEcsShadow::ReportFailure("InsertObjectsInPlace", "the kept parent check differs from a whole one: " + parentError);
            }
        }
#endif
    }

    std::vector<Ecs::Entity> entities;
    entities.reserve(arriving.size());

    for(std::size_t index = 0; index < arriving.size(); ++index)
    {
        entities.push_back(m_ecsShadow->FindEntity(arriving[index].object.id));
        m_transformSystem->OnSlotCreated(m_scene, slots[index], entities.back());
    }

    PatchValidatedIndex(indexWasValid, {}, slots, entities);
    PatchRetainedHierarchy(hierarchyWasCurrent, nullptr, positions, insertedObjects);

    // A new Light changes the light table: the next capture rebuilds it. Otherwise the cache keeps its snapshot.
    if(addsLight)
    {
        m_lightingCache.reset();
    }
    else if(m_lightingCache)
    {
        m_lightingCache->storage = CaptureMetadataFingerprint();
        m_lightingCache->editRevision = m_fileScene.GetEditRevision();
        m_lightingCache->hierarchyRevision = m_scene.GetHierarchyRevision();

        for(const RenderObjectID slot : slots)
        {
            if(slot < m_lightingCache->entryBySlot.size())
            {
                m_lightingCache->entryBySlot[slot] = -1;
            }
        }
    }

    commitParts.Mark(StreamingTelemetry::Sample::CommitTables);

    edit.addedSlots = slots;
    edit.toStructureRevision = m_scene.GetStructureRevision();
    edit.toEditRevision = m_fileScene.GetEditRevision();
    m_lastInPlaceStructureEdit = std::move(edit);
    return true;
}

bool FileSceneRuntime::CreateObjectInPlace(Renderer& renderer, const SceneObjectDocument& object, const RenderSlotValue& prepared,
    std::string& error)
{
    error.clear();
    const auto ineligible = [&](const char* reason)
    {
        error = reason;
        return false;
    };

    if(m_archiveScene || !m_readOnlyReason.empty() || HasPreparedScene() || m_materialAssignment || m_activePresentationAssociation ||
        m_candidateValidator || !m_fileScene.HasDocument() || !object.parentID.empty() || !object.meshReference.empty() ||
        !object.materialReference.empty() || !object.materialSlotBindings.empty() || object.light ||
        (object.camera && object.camera->main) || prepared.GetMesh() || !prepared.GetMaterial() || !prepared.GetSlotMaterials().empty())
    {
        return ineligible("The object or scene is not eligible for an in-place creation.");
    }

    if(renderer.m_scene->sceneResourceIdentity != m_scene.GetIdentity() || renderer.m_scene->sceneResourceLifetime == 0 ||
        renderer.m_commandRecordingGeneration || renderer.m_activeRecordingGeneration ||
        renderer.m_scene->sceneInitializationAttempt.candidate || renderer.m_commandSubmissionAttempted || renderer.m_scene->geometryUpdateFailed)
    {
        return ineligible("The renderer is not ready for an in-place creation.");
    }

    std::string validation;

    if(object.id.empty() || m_objectMapping.idToRuntimeIndex.contains(object.id) ||
        !ValidateSceneObjectComponents(object, &validation) ||
        !m_objectMapping.committed || m_objectMapping.structureRevision != m_scene.GetStructureRevision() ||
        !EnsureEcsRegistryCurrent("CreateObjectInPlace"))
    {
        return ineligible("The new object is invalid or the scene's mapping or registry is not current.");
    }

    // A slot whose last GPU use completed; without one the membership path grows the scene.
    m_scene.RetireSlots(renderer.m_commandContext.GetCompletedFenceValue());
    const ValidatedObjectIndex& indexBefore = CurrentValidatedIndex();
    const bool indexWasValid = indexBefore.valid;
    const bool forestCurrent = m_hierarchy.GetRevision() != 0 &&
        m_hierarchy.GetForest().objectIDs.size() == AuthoredObjectCount();
    const bool hierarchyWasCurrent = RetainedHierarchyCurrent();
    InPlaceStructureEdit edit;
    edit.fromStructureRevision = m_scene.GetStructureRevision();
    edit.fromEditRevision = m_fileScene.GetEditRevision();
    SceneObjectDocument added = object;
    RenderSlotValue presented = prepared;
    presented.transform = object.transform;
    presented.previousTransform = object.transform;
    m_objectMapping.idToRuntimeIndex.reserve(m_objectMapping.idToRuntimeIndex.size() + 1);
    const std::optional<RenderObjectID> slot = m_scene.TakeFreeSlot();

    if(!slot)
    {
        return ineligible("No retired slot is free.");
    }

    // Commit. The slot presents the new object from this frame: its history starts here (previous equals current, as at load).
    if(m_fileScene.ObjectsReleased())
    {
        m_fileScene.MarkEdited();
    }
    else
    {
        m_fileScene.EditDocument().objects.push_back(std::move(added));
    }

    m_scene.PlaceSlotObject(*slot, presented);
    m_scene.MarkTransformDirty(*slot);
    m_objectMapping.idToRuntimeIndex.emplace(object.id, *slot);
    m_scene.MutableCommittedBinding(*slot) = presented.GetBinding();
    ++m_scene.MutableBindingRevision(*slot);
    m_scene.AdvanceStructureInPlace();
    m_objectMapping.structureRevision = m_scene.GetStructureRevision();
    InvalidateValidatedObjects();
    m_ecsShadow->AddObject(object, CurrentEcsShadowStamp());

    if(!(forestCurrent && m_hierarchy.AppendRoot(object.id)))
    {
        m_hierarchy.Update(BuildRegistrySkeleton(), &error);
    }

    if(m_scene.HasHierarchy())
    {
        m_scene.m_hierarchy.hierarchyRevision = m_hierarchy.GetRevision();
    }

    m_transformSystem->OnSlotCreated(m_scene, *slot, m_ecsShadow->FindEntity(object.id));
    RebuildValidatedIndexAfterDeletion(indexWasValid);
    const std::size_t appendedPosition = AuthoredObjectCount() - 1;
    const SceneObjectDocument* const appendedObject = &object;
    PatchRetainedHierarchy(hierarchyWasCurrent, nullptr, std::span<const std::size_t>(&appendedPosition, 1),
        std::span<const SceneObjectDocument* const>(&appendedObject, 1));
    edit.addedSlots.push_back(*slot);
    edit.toStructureRevision = m_scene.GetStructureRevision();
    edit.toEditRevision = m_fileScene.GetEditRevision();
    m_lastInPlaceStructureEdit = std::move(edit);

    // No Light was added: the lighting cache keeps its snapshot under the new document state.
    if(m_lightingCache)
    {
        m_lightingCache->storage = CaptureMetadataFingerprint();
        m_lightingCache->editRevision = m_fileScene.GetEditRevision();
        m_lightingCache->hierarchyRevision = m_scene.GetHierarchyRevision();

        if(*slot < m_lightingCache->entryBySlot.size())
        {
            m_lightingCache->entryBySlot[*slot] = -1;
        }
    }

    return true;
}

namespace
{
    // 8j Debug check: what a runtime slot change must leave alone.
    struct AuthoredState
    {
        std::uint64_t structureRevision = 0;
        std::uint64_t mappingRevision = 0;
        std::uint64_t editRevision = 0;
        std::size_t authoredSlots = 0;
        std::size_t mapped = 0;

        bool operator==(const AuthoredState&) const = default;
    };
}

std::uint64_t FileSceneRuntime::LastSubmissionFence(const Renderer& renderer) noexcept
{
    return renderer.m_commandContext.GetLastSubmissionFenceValue();
}

std::size_t FileSceneRuntime::RuntimeSlotCapacity(Renderer& renderer) noexcept
{
    m_scene.RetireSlots(renderer.m_commandContext.GetCompletedFenceValue());
    return m_scene.CountFreeSlots();
}

bool FileSceneRuntime::ReserveRuntimeSlots(Renderer& renderer, std::size_t count, std::string& error)
{
    const std::size_t free = RuntimeSlotCapacity(renderer);

    if(free >= count)
    {
        return true;
    }

    if(HasPreparedScene() || m_materialAssignment || !m_objectMapping.committed ||
        m_objectMapping.structureRevision != m_scene.GetStructureRevision() || renderer.m_scene->sceneResourceIdentity != m_scene.GetIdentity() ||
        renderer.m_commandRecordingGeneration || renderer.m_activeRecordingGeneration)
    {
        error = "The scene cannot grow its render slots now.";
        return false;
    }

    // As an in-place insertion grows (6f): the renderer membership first, then the scene and the per-slot tables.
    // Optimization sweep t3-03 (T2-D2 step 1): at least 256 slots, so a small reserve (a Thread Set's cells, Play's 64) leaves
    // room for the next one and rebuilds the scene's slot tables once instead of per batch. Growing by half the scene was
    // measured and rejected: the empty slots cost every per-slot loop (DenseForest +2.4 ms main thread, +50 MiB).
    const std::size_t grow = (std::max)(count - free, std::size_t{256});

    if(!renderer.m_scene->rayTracingScene.AppendEmptySlots(grow))
    {
        error = "The renderer membership cannot grow its slots.";
        return false;
    }

    const ValidatedObjectIndex& indexBefore = CurrentValidatedIndex();
    const bool indexWasValid = indexBefore.valid;
    // The appended slots' committed bindings and revisions are the table's (empty, revision 0).
    m_scene.AppendFreeSlots(grow);
    m_objectMapping.structureRevision = m_scene.GetStructureRevision();
    m_transformSystem->OnSlotsAppended(m_scene);

    if(m_lightingCache)
    {
        m_lightingCache->entryBySlot.resize(m_scene.GetSlots().Count(), -1);
    }

    ++m_lastSlotGrowth;
    InvalidateValidatedObjects();
    RebuildValidatedIndexAfterDeletion(indexWasValid);
    return true;
}

std::optional<RenderObjectID> FileSceneRuntime::TakeRuntimeSlot(Ecs::Entity entity, const Transform& transform)
{
    if(!m_ecsShadow || !m_ecsShadow->IsRuntimeEntity(entity) || !m_objectMapping.committed ||
        m_scene.GetSlots().GetCommittedBindings().size() != m_scene.GetSlots().Count())
    {
        return std::nullopt;
    }

    const AuthoredState before{m_scene.GetStructureRevision(), m_objectMapping.structureRevision, m_fileScene.GetEditRevision(),
        m_scene.GetAuthoredSlotCount(), m_objectMapping.idToRuntimeIndex.size()};
    const std::uint64_t runtimeRevision = m_scene.GetRuntimeSlotRevision();
    // ECS phase 9 (9c-3): room for the slot's entity (slots never grow during Play; the size follows the scene's slots).
    m_runtimeSlotEntities.resize((std::max)(m_runtimeSlotEntities.size(), m_scene.GetSlots().Count()), Ecs::NullEntity);
    // The component first (it may allocate): a failure leaves every slot as it was.
    m_ecsShadow->MutableRegistry().Add(entity, SceneEcs::RenderSlot{0});
    const std::optional<RenderObjectID> slot = m_scene.TakeRuntimeSlot();

    if(!slot)
    {
        m_ecsShadow->MutableRegistry().Remove<SceneEcs::RenderSlot>(entity);
        return std::nullopt;
    }

    m_ecsShadow->MutableRegistry().Replace(entity, SceneEcs::RenderSlot{*slot});
    RenderSlotValue presented;
    presented.transform = transform;
    presented.previousTransform = transform;
    m_scene.PlaceSlotObject(*slot, presented);
    m_scene.MarkTransformDirty(*slot);
    m_scene.MutableCommittedBinding(*slot) = presented.GetBinding();
    m_runtimeSlotEntities[*slot] = entity;

#ifndef NDEBUG
    const AuthoredState after{m_scene.GetStructureRevision(), m_objectMapping.structureRevision, m_fileScene.GetEditRevision(),
        m_scene.GetAuthoredSlotCount(), m_objectMapping.idToRuntimeIndex.size()};
    const auto& changed = m_scene.GetChangedTransforms();

    if(after != before || m_scene.GetRuntimeSlotRevision() == runtimeRevision || !m_scene.IsRuntimeSlot(*slot) ||
        std::find(changed.begin(), changed.end(), *slot) == changed.end())
    {
        SceneEcsShadow::ReportFailure("TakeRuntimeSlot", "a runtime slot changed the authored state or was not presented");
    }
#else
    (void)before;
    (void)runtimeRevision;
#endif

    return slot;
}

bool FileSceneRuntime::CommitLevel(Renderer& renderer, FileSceneAssetCatalog& catalog, std::size_t levelRow,
    const PlacementTranslation& placement, std::span<const SceneObjectDocument> slice, std::vector<RenderObjectID>& pendingMeshSlots,
    std::string& error)
{
    // ECS phase 9 (9e-7): one batch of everything (the batched commit with no frame budget).
    pendingMeshSlots.clear();

    if(!BeginLevelCommit(levelRow, placement, std::vector<SceneObjectDocument>(slice.begin(), slice.end()), error))
    {
        return false;
    }

    LevelCommitStep step = LevelCommitStep::Progress;

    while(step == LevelCommitStep::Progress)
    {
        step = AdvanceLevelCommit(renderer, catalog, 0, pendingMeshSlots, error);
    }

    return step == LevelCommitStep::Done;
}

bool FileSceneRuntime::BeginLevelCommit(std::size_t levelRow, const PlacementTranslation& placement,
    std::vector<SceneObjectDocument>&& slice, std::string& error, bool componentsValidated)
{
    error.clear();
    SceneLevels::LevelRow* row = m_levelTable.Find(levelRow);

    if(levelRow == 0 || !row || !m_ecsShadow || levelRow >= m_ecsShadow->Levels().size() || slice.empty() ||
        slice.front().id != row->id || (m_activePresentationAssociation && !m_playLevelStreaming) ||
        row->state != SceneLevels::LevelState::Unloaded || m_levelCommit || m_levelUnload)
    {
        error = "The level cannot be committed (unknown, already loaded, another level committing, or Game Play is running).";
        return false;
    }

    LevelCommitJob job;
    job.levelRow = levelRow;
    job.slice = std::move(slice);
    job.componentsValidated = componentsValidated && ResidencyPacing::PreparedRecordsEnabled();
    job.batch = m_levelCommitBatchForTesting ? m_levelCommitBatchForTesting : LevelCommitFirstBatch;

    // Composite order: after the World's objects and every loaded level's before this one (the registry's per-level counts).
    for(std::size_t level = 0; level < levelRow; ++level)
    {
        job.position += m_ecsShadow->LevelEntityCount(level);
    }

    m_levelCommit = std::move(job);
    m_levelTable.SetState(levelRow, SceneLevels::LevelState::Loading);
    m_levelTable.SetState(levelRow, SceneLevels::LevelState::Committing);
    // The root's LevelRoot reads the row's double placement. Not revealed (hidden, its lights out of the extract) until its last batch.
    row->placement = placement;
    row->revealed = false;
    row->active = false;
    return true;
}

void FileSceneRuntime::CountLevelCommitSession(std::uint64_t budgetNs, std::uint64_t sessionNs)
{
    if(budgetNs == 0 || m_levelCommitBatchForTesting || m_lastLevelCommitBatch.empty())
    {
        return;
    }

    const double perObject = static_cast<double>((std::max)(m_lastLevelCommitNs + sessionNs, std::uint64_t{1})) /
        static_cast<double>(m_lastLevelCommitBatch.size());

    if(m_levelCommit)
    {
        m_levelCommit->batch = LevelBatchSize(budgetNs, perObject);
    }

    m_firstCommitNsPerObject = m_lastLevelCommitWasFirst ? perObject : m_firstCommitNsPerObject;
}

FileSceneRuntime::LevelCommitStep FileSceneRuntime::AdvanceLevelCommit(Renderer& renderer, FileSceneAssetCatalog& catalog,
    std::uint64_t budgetNs, std::vector<RenderObjectID>& pendingMeshSlots, std::string& error, bool reveal,
    const std::function<bool(std::span<const std::string>)>& beforeDelete)
{
    error.clear();
    m_lastLevelUnloadBatch.clear();

    if(!m_levelCommit)
    {
        error = "No level is committing.";
        return LevelCommitStep::Failed;
    }

    LevelCommitJob& job = *m_levelCommit;
    const std::size_t levelRow = job.levelRow;
    const std::size_t remaining = job.slice.size() - job.next;
    const bool firstBatch = job.next == 0;

    if(firstBatch && budgetNs != 0 && !m_levelCommitBatchForTesting && m_firstCommitNsPerObject > 0.0)
    {
        job.batch = LevelBatchSize(budgetNs, m_firstCommitNsPerObject);
    }

    const std::size_t count = budgetNs == 0 && !m_levelCommitBatchForTesting ? remaining : (std::min)(job.batch, remaining);
    std::vector<SceneStructureDelta::PlacedObject> arriving;
    arriving.reserve(count);

    for(std::size_t index = job.next; index < job.next + count; ++index)
    {
        arriving.push_back({job.position + index, std::move(job.slice[index])});
    }

    const auto started = std::chrono::steady_clock::now();
    std::vector<RenderObjectID> batchPending;
    m_wholeLevelEdit = true;
    const bool inserted = InsertObjectsInPlace(renderer, catalog, arriving, batchPending, error);
    m_wholeLevelEdit = false;

    if(!inserted)
    {
        // What earlier batches inserted is removed; the row ends Unloaded.
        const std::string insertError = error;
        std::string unloadError;
        CancelLevelCommit(renderer, unloadError, beforeDelete);
        error = insertError + (unloadError.empty() ? "" : " (unwinding: " + unloadError + ")");
        return LevelCommitStep::Failed;
    }

    // The committing level stays hidden until its last batch (its slots draw nothing; its lights stay out of the extract).
    if(!m_levelTable.IsDrawn(levelRow))
    {
        m_scene.SetSlotsRendered(m_lastInPlaceStructureEdit.addedSlots, false);
    }

    pendingMeshSlots.insert(pendingMeshSlots.end(), batchPending.begin(), batchPending.end());
    // ECS phase 9 (9f): the batch, for a Play session to register.
    m_lastLevelCommitBatch = std::move(arriving);
    job.next += count;
    const auto elapsed = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());

    // W6.4: the next batch sized to the budget from this one's time per object.
    if(m_levelCommitBatchForTesting)
    {
        job.batch = m_levelCommitBatchForTesting;
    }
    else if(budgetNs != 0)
    {
        const double perObject = static_cast<double>((std::max)(elapsed, std::uint64_t{1})) / static_cast<double>((std::max)(count, std::size_t{1}));
        job.batch = LevelBatchSize(budgetNs, perObject);
        m_firstCommitNsPerObject = firstBatch ? perObject : m_firstCommitNsPerObject;
    }

    m_lastLevelCommitNs = elapsed;
    m_lastLevelCommitWasFirst = firstBatch;
    StreamingTelemetry::Add(StreamingTelemetry::Metric::LevelCommitBatches, 1);
    StreamingTelemetry::AddSample(StreamingTelemetry::Sample::LevelCommitBatch, elapsed);

    if(job.next < job.slice.size())
    {
        return LevelCommitStep::Progress;
    }

    const std::size_t committed = job.slice.size();
    m_levelCommit.reset();
    // Resident; revealed now (the synchronous commit) or by RevealLevel once its reveal gate passes (9e-9).
    m_levelTable.SetState(levelRow, SceneLevels::LevelState::Resident);

    if(reveal)
    {
        RevealLevel(levelRow);
    }

#ifndef NDEBUG
    // The registry holds exactly the slice for the level (its GUID table), each entity as its object.
    if(SceneEcsShadow::CheckEnabled() && m_ecsShadow->LevelEntityCount(levelRow) != committed)
    {
        SceneEcsShadow::ReportFailure("CommitLevel", "the level's GUID table does not hold its committed objects");
    }
#else
    (void)committed;
#endif

    return LevelCommitStep::Done;
}

bool FileSceneRuntime::RevealLevel(std::size_t levelRow, bool activate)
{
    SceneLevels::LevelRow* row = m_levelTable.Find(levelRow);

    if(!row || row->state != SceneLevels::LevelState::Resident)
    {
        return false;
    }

    m_levelTable.SetState(levelRow, SceneLevels::LevelState::Revealed);

    // Outside Play a revealed level is active.
    if(activate)
    {
        m_levelTable.SetState(levelRow, SceneLevels::LevelState::Active);
        row->active = true;
    }

    row->revealed = true;
    ApplyLevelRenderMask(levelRow);
    ++m_levelRevealRevision;
    return true;
}

bool FileSceneRuntime::AreLevelMeshesResident(std::size_t levelRow) const
{
    if(!m_ecsShadow)
    {
        return false;
    }

    const Ecs::Registry& registry = m_ecsShadow->Registry();
    const auto& objects = m_scene.GetSlots();
    bool resident = true;

    for(const auto& [guid, entity] : m_ecsShadow->LevelEntities(levelRow))
    {
        const SceneEcs::MeshRenderer* renderer = registry.TryGet<SceneEcs::MeshRenderer>(entity);

        if(!renderer || renderer->meshReference.empty())
        {
            continue;
        }

        const auto slot = m_objectMapping.idToRuntimeIndex.find(m_ecsShadow->EntityRuntimeID(entity));
        resident = slot != m_objectMapping.idToRuntimeIndex.end() && slot->second < objects.size() &&
            objects[slot->second].GetMesh() != nullptr;

        if(!resident)
        {
            break;
        }
    }

    return resident;
}

LevelManifest FileSceneRuntime::CountLevelReferences(std::size_t levelRow) const
{
    LevelManifest manifest;

    if(!m_ecsShadow)
    {
        return manifest;
    }

    const Ecs::Registry& registry = m_ecsShadow->Registry();

    for(const auto& [guid, entity] : m_ecsShadow->LevelEntities(levelRow))
    {
        if(const SceneEcs::MeshRenderer* renderer = registry.TryGet<SceneEcs::MeshRenderer>(entity))
        {
            if(!renderer->meshReference.empty())
            {
                ++manifest.meshes[renderer->meshReference];
            }

            if(!renderer->materialReference.empty())
            {
                ++manifest.materials[renderer->materialReference];
            }

            for(const auto& [slot, reference] : renderer->materialSlotBindings)
            {
                ++manifest.materials[reference];
            }
        }
    }

    return manifest;
}

bool FileSceneRuntime::CancelLevelCommit(Renderer& renderer, std::string& error,
    const std::function<bool(std::span<const std::string>)>& beforeDelete)
{
    error.clear();
    m_lastLevelUnloadBatch.clear();

    if(!m_levelCommit)
    {
        return true;
    }

    const std::size_t levelRow = m_levelCommit->levelRow;
    const bool anyInserted = m_levelCommit->next != 0;
    m_levelCommit.reset();

    if(!anyInserted)
    {
        m_levelTable.SetState(levelRow, SceneLevels::LevelState::Unloading);
        m_levelTable.SetState(levelRow, SceneLevels::LevelState::Unloaded);
        return true;
    }

    // The inserted part is unloaded as a loaded level is (Committing -> Unloading -> Unloaded).
    return UnloadLevel(renderer, levelRow, error, beforeDelete);
}

bool FileSceneRuntime::UnloadLevel(Renderer& renderer, std::size_t levelRow, std::string& error,
    const std::function<bool(std::span<const std::string>)>& beforeDelete)
{
    // ECS phase 9 (9e-8): one batch of everything (the batched unload with no frame budget).
    if(!BeginLevelUnload(levelRow, error))
    {
        return false;
    }

    LevelCommitStep step = LevelCommitStep::Progress;
    std::vector<std::string> removed;

    while(step == LevelCommitStep::Progress)
    {
        step = AdvanceLevelUnload(renderer, 0, error, beforeDelete);
        removed.insert(removed.end(), m_lastLevelUnloadBatch.begin(), m_lastLevelUnloadBatch.end());
    }

    // Every object that left, also when a later batch failed.
    m_lastLevelUnloadBatch = std::move(removed);

    return step == LevelCommitStep::Done;
}

void FileSceneRuntime::SetLevelActivityState(std::size_t levelIndex, bool active)
{
    const SceneLevels::LevelRow* row = m_levelTable.Find(levelIndex);

    if(row && row->revealed)
    {
        m_levelTable.SetState(levelIndex, active ? SceneLevels::LevelState::Active : SceneLevels::LevelState::Revealed);
    }
}

bool FileSceneRuntime::BeginLevelUnload(std::size_t levelRow, std::string& error)
{
    error.clear();
    SceneLevels::LevelRow* row = m_levelTable.Find(levelRow);

    if(levelRow == 0 || !row || !m_ecsShadow || !m_levelTable.IsLoaded(levelRow) ||
        (m_activePresentationAssociation && !m_playLevelStreaming) || m_levelCommit || m_levelUnload)
    {
        error = "The level cannot be unloaded (unknown, not loaded, a level streaming, or Game Play is running).";
        return false;
    }

    // Every authored entity of the level, in document order (the root is the level's first), then reversed: a parent comes after
    // its children, so each batch's objects have no child left behind.
    LevelUnloadJob job;
    job.levelRow = levelRow;
    job.before = row->state;
    job.batch = m_levelCommitBatchForTesting ? m_levelCommitBatchForTesting : LevelCommitFirstBatch;

    for(const Ecs::Entity entity : m_ecsShadow->LevelEntitiesInDocumentOrder(levelRow))
    {
        job.ids.push_back(m_ecsShadow->EntityRuntimeID(entity));
    }

    std::reverse(job.ids.begin(), job.ids.end());
    m_levelUnload = std::move(job);
    m_levelTable.SetState(levelRow, SceneLevels::LevelState::Unloading);
    // Hidden from the first batch (its remaining objects draw nothing, its lights leave the extract).
    row->revealed = false;
    row->active = false;
    ApplyLevelRenderMask(levelRow);
    ++m_levelRevealRevision;
    return true;
}

FileSceneRuntime::LevelCommitStep FileSceneRuntime::AdvanceLevelUnload(Renderer& renderer, std::uint64_t budgetNs, std::string& error,
    const std::function<bool(std::span<const std::string>)>& beforeDelete)
{
    error.clear();

    if(!m_levelUnload)
    {
        error = "No level is unloading.";
        return LevelCommitStep::Failed;
    }

    LevelUnloadJob& job = *m_levelUnload;
    const std::size_t levelRow = job.levelRow;
    const std::size_t remaining = job.ids.size() - job.next;
    const bool firstBatch = job.next == 0;

    if(firstBatch && budgetNs != 0 && !m_levelCommitBatchForTesting && m_firstUnloadNsPerObject > 0.0)
    {
        job.batch = LevelBatchSize(budgetNs, m_firstUnloadNsPerObject);
    }

    const std::size_t count = budgetNs == 0 && !m_levelCommitBatchForTesting ? remaining : (std::min)(job.batch, remaining);
    const auto started = std::chrono::steady_clock::now();
    bool deleted = count == 0;

    m_lastLevelUnloadBatch.clear();

    if(count != 0)
    {
        const std::span<const std::string> batch(job.ids.data() + job.next, count);

        if(beforeDelete && !beforeDelete(batch))
        {
            m_levelUnload.reset();

            if(error.empty())
            {
                error = "The Play session could not release the level's objects.";
            }

            return LevelCommitStep::Failed;
        }

        m_wholeLevelEdit = true;
        deleted = DeleteObjectsInPlace(renderer, batch, error);
        m_wholeLevelEdit = false;

        if(deleted)
        {
            m_lastLevelUnloadBatch.assign(batch.begin(), batch.end());
        }
    }

    if(!deleted)
    {
        // Nothing of this batch was removed. Before the first batch the row returns to where it was (Unloading allows no way
        // back, so it is set directly); after it, the level stays Unloading with what is left, and a later unload resumes it.
        if(job.next == 0)
        {
            m_levelTable.Find(levelRow)->state = job.before;
            m_levelTable.Find(levelRow)->revealed = true;
            m_levelTable.Find(levelRow)->active = true;
            ApplyLevelRenderMask(levelRow);
            ++m_levelRevealRevision;
        }

        m_levelUnload.reset();
        return LevelCommitStep::Failed;
    }

    job.next += count;
    const auto elapsed = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());

    if(m_levelCommitBatchForTesting)
    {
        job.batch = m_levelCommitBatchForTesting;
    }
    else if(budgetNs != 0 && count != 0)
    {
        const double perObject = static_cast<double>((std::max)(elapsed, std::uint64_t{1})) / static_cast<double>(count);
        job.batch = LevelBatchSize(budgetNs, perObject);
        m_firstUnloadNsPerObject = firstBatch ? perObject : m_firstUnloadNsPerObject;
    }

    StreamingTelemetry::Add(StreamingTelemetry::Metric::LevelUnloadBatches, 1);
    StreamingTelemetry::AddSample(StreamingTelemetry::Sample::LevelUnloadBatch, elapsed);

    if(job.next < job.ids.size())
    {
        return LevelCommitStep::Progress;
    }

    m_levelUnload.reset();
    m_ecsShadow->RemoveLevel(levelRow);
    m_levelTable.SetState(levelRow, SceneLevels::LevelState::Unloaded);
    ++m_levelRevealRevision;
    return LevelCommitStep::Done;
}

std::optional<SceneObjectMetadata> FileSceneRuntime::GetRuntimeSlotMetadata(RenderObjectID slot, std::string* error) const
{
    const auto refuse = [&](const char* message) -> std::optional<SceneObjectMetadata>
    {
        if(error)
        {
            *error = message;
        }

        return std::nullopt;
    };

    if(!m_ecsShadow || slot >= m_scene.GetSlots().Count() || !m_scene.IsRuntimeSlot(slot) || !m_scene.IsSlotLive(slot) ||
        slot >= m_runtimeSlotEntities.size() || slot >= m_scene.GetSlots().GetBindingRevisions().size())
    {
        return refuse("The render slot is not a live runtime slot.");
    }

    const Ecs::Entity entity = m_runtimeSlotEntities[slot];
    const Ecs::Registry& registry = m_ecsShadow->Registry();
    const auto* held = entity != Ecs::NullEntity && registry.IsAlive(entity) ? registry.TryGet<SceneEcs::RenderSlot>(entity) : nullptr;

    if(!held || held->slot != slot || !m_ecsShadow->IsRuntimeEntity(entity))
    {
        return refuse("The runtime slot's entity no longer holds it.");
    }

    SceneObjectMetadata metadata;
    metadata.entity = entity;
    metadata.objectID = m_ecsShadow->EntityRuntimeID(entity);

    if(metadata.objectID.empty())
    {
        metadata.objectID = "runtime-slot-" + std::to_string(slot);
    }

    if(const auto* name = registry.TryGet<SceneEcs::Name>(entity))
    {
        metadata.name = name->value;
    }

    if(const auto* renderer = registry.TryGet<SceneEcs::MeshRenderer>(entity))
    {
        metadata.meshReference = renderer->meshReference;
        metadata.materialReference = renderer->materialReference;
        metadata.materialSlotBindings.insert(renderer->materialSlotBindings.begin(), renderer->materialSlotBindings.end());
    }

    const auto settings = GetSceneSettings();
    metadata.sceneID = settings ? settings->id : std::string();
    metadata.runtimeIndex = slot;
    metadata.runtimeIdentity = m_instanceIdentity;
    metadata.structureRevision = m_objectMapping.structureRevision;
    metadata.bindingRevision = m_scene.GetSlots().GetBindingRevision(slot);
    return metadata;
}

bool FileSceneRuntime::PresentRuntimeSlotPending(RenderObjectID slot, FileSceneAssetCatalog& catalog, std::string& error)
{
    const auto metadata = GetRuntimeSlotMetadata(slot, &error);

    if(!metadata)
    {
        return false;
    }

    if(metadata->meshReference.empty() || m_scene.GetSlots().GetMesh(slot) ||
        slot >= m_scene.GetSlots().GetCommittedBindings().size())
    {
        error = "A pending runtime slot needs a mesh reference and no resident mesh.";
        return false;
    }

    // Resolved as an inserted authored object is (CreateObjectInPlace): the catalog's admitted materials, the slot overrides
    // kept for residency, no mesh.
    SceneObjectDocument object;
    object.id = metadata->objectID;
    object.name = metadata->name;
    object.meshReference = metadata->meshReference;
    object.materialReference = metadata->materialReference;
    object.materialSlotBindings = metadata->materialSlotBindings;
    ResolvedSceneObject resolved;

    if(!catalog.PrepareEditorObject(object, resolved, &error) || !resolved.renderObject.GetMaterial())
    {
        error = "A runtime slot's material is not resident" + (error.empty() ? std::string() : " (" + error + ")");
        return false;
    }

    RenderSlotBinding binding = resolved.renderObject.GetBinding();
    binding.mesh = nullptr;

    if(m_scene.GetSlots().GetBindingRevision(slot) == (std::numeric_limits<std::uint64_t>::max)())
    {
        error = "The runtime slot's binding revisions are exhausted.";
        return false;
    }

    // ECS phase 9 (9c-4): the slot awaits its mesh (the spawn residency); room first, so the commit below cannot fail.
    m_runtimeSlotsAwaitingMesh.reserve(m_runtimeSlotsAwaitingMesh.size() + 1);
    // A slot that waited for its materials keeps its entry (and its spawn time); it is bound now.
    const auto waiting = std::ranges::find_if(m_runtimeSlotsAwaitingMesh, [&](const RuntimeSlotAwaitingMesh& entry)
    {
        return entry.slot == slot && entry.entity == metadata->entity;
    });

    if(waiting != m_runtimeSlotsAwaitingMesh.end())
    {
        waiting->bound = true;
    }
    else
    {
        m_runtimeSlotsAwaitingMesh.push_back({slot, metadata->entity, std::chrono::steady_clock::now(), m_runtimeSlotFrame, 0, true});
    }

    const std::uint64_t structure = m_scene.GetStructureRevision();
    m_scene.MutableCommittedBinding(slot) = binding;
    m_scene.SetSlotBinding(slot, std::move(binding));
    ++m_scene.MutableBindingRevision(slot);
    InvalidateValidatedObjects();

#ifndef NDEBUG
    if(m_scene.GetStructureRevision() != structure)
    {
        SceneEcsShadow::ReportFailure("PresentRuntimeSlotPending", "a runtime slot's pending binding changed the structure revision");
    }
#else
    (void)structure;
#endif

    return true;
}

bool FileSceneRuntime::AwaitRuntimeSlotBinding(RenderObjectID slot, std::string& error)
{
    const auto metadata = GetRuntimeSlotMetadata(slot, &error);

    if(!metadata || metadata->meshReference.empty())
    {
        if(error.empty())
        {
            error = "A runtime slot awaiting its binding needs a mesh reference.";
        }

        return false;
    }

    m_runtimeSlotsAwaitingMesh.push_back({slot, metadata->entity, std::chrono::steady_clock::now(), m_runtimeSlotFrame, 0, false});
    return true;
}

void FileSceneRuntime::PruneRuntimeSlotsAwaitingMesh(const std::function<void(const RuntimeSlotAwaitingMesh&)>& drawn)
{
    std::erase_if(m_runtimeSlotsAwaitingMesh, [&](const RuntimeSlotAwaitingMesh& entry)
    {
        const bool held = entry.slot < m_runtimeSlotEntities.size() && m_runtimeSlotEntities[entry.slot] == entry.entity &&
            m_scene.IsRuntimeSlot(entry.slot) && m_scene.IsSlotLive(entry.slot);

        if(held && m_scene.GetSlots().GetMesh(entry.slot))
        {
            if(drawn)
            {
                drawn(entry);
            }

            return true;
        }

        return !held;
    });
}

std::optional<SceneObjectMetadata> FileSceneRuntime::ResolveResidencyIdentity(std::string_view objectID, Ecs::Entity entity,
    RenderObjectID slot, std::string* error) const
{
    if(entity == Ecs::NullEntity)
    {
        return GetObjectMetadata(objectID, error);
    }

    auto current = GetRuntimeSlotMetadata(slot, error);

    // The same entity (handle and generation) on the same slot: a destroyed spawn's slot reused by a new spawn never matches.
    if(current && (current->entity != entity || current->objectID != objectID))
    {
        if(error)
        {
            *error = "The runtime slot now presents another entity.";
        }

        return std::nullopt;
    }

    return current;
}

std::optional<SceneObjectMetadata> FileSceneRuntime::ResolveResidencySelection(const SceneObjectMetadata& expected,
    std::string* error) const
{
    return ResolveResidencyIdentity(expected.objectID, expected.entity, expected.runtimeIndex, error);
}

void FileSceneRuntime::ReleaseRuntimeSlot(RenderObjectID slot, std::uint64_t fence, Renderer* renderer) noexcept
{
    if(!m_scene.IsRuntimeSlot(slot))
    {
        return;
    }

    const AuthoredState before{m_scene.GetStructureRevision(), m_objectMapping.structureRevision, m_fileScene.GetEditRevision(),
        m_scene.GetAuthoredSlotCount(), m_objectMapping.idToRuntimeIndex.size()};
    const std::uint64_t runtimeRevision = m_scene.GetRuntimeSlotRevision();
    const bool drawn = m_scene.GetSlots().GetMesh(slot) != nullptr;
    m_scene.TombstoneSlot(slot, fence);

    if(slot < m_scene.GetSlots().GetCommittedBindings().size())
    {
        m_scene.MutableCommittedBinding(slot) = RenderSlotBinding{};
    }

    // ECS phase 9 (9c-3): a drawn slot's instance gives no ray hits from now on (MaskInstance, as for an in-place deletion).
    if(drawn && renderer)
    {
        renderer->m_scene->rayTracingScene.MaskInstance(slot);
    }
#ifndef NDEBUG
    else if(drawn)
    {
        SceneEcsShadow::ReportFailure("ReleaseRuntimeSlot", "a drawn runtime slot was released without its renderer");
    }
#endif

    if(slot < m_runtimeSlotEntities.size())
    {
        m_runtimeSlotEntities[slot] = Ecs::NullEntity;
    }

#ifndef NDEBUG
    const AuthoredState after{m_scene.GetStructureRevision(), m_objectMapping.structureRevision, m_fileScene.GetEditRevision(),
        m_scene.GetAuthoredSlotCount(), m_objectMapping.idToRuntimeIndex.size()};

    if(after != before || m_scene.GetRuntimeSlotRevision() == runtimeRevision || m_scene.IsSlotLive(slot))
    {
        SceneEcsShadow::ReportFailure("ReleaseRuntimeSlot", "a runtime slot release changed the authored state");
    }
#else
    (void)before;
    (void)runtimeRevision;
#endif
}

void FileSceneRuntime::PresentRuntimeSlot(RenderObjectID slot, const std::optional<Physics::Pose>& pose) noexcept
{
    if(m_scene.IsRuntimeSlot(slot))
    {
        m_scene.ApplyPresentationPose(slot, pose);
    }
}

void FileSceneRuntime::PatchValidatedIndex(bool wasValid, std::span<const RenderObjectID> removed,
    std::span<const RenderObjectID> added, std::span<const Ecs::Entity> addedEntities) noexcept
{
    if(!wasValid || !m_validatedIndex || !m_validatedIndex->valid || added.size() != addedEntities.size())
    {
        RebuildValidatedIndexAfterDeletion(wasValid);
        return;
    }

    try
    {
        ValidatedObjectIndex& index = *m_validatedIndex;
        index.byIndex.resize(m_scene.GetSlots().Count(), Ecs::NullEntity);

        for(const RenderObjectID slot : removed)
        {
            index.byIndex[slot] = Ecs::NullEntity;
        }

        for(std::size_t position = 0; position < added.size(); ++position)
        {
            index.byIndex[added[position]] = addedEntities[position];
        }

        index.storage = CaptureMetadataFingerprint();
        index.editRevision = m_fileScene.GetEditRevision();
        index.validityEpoch = m_validityEpoch;

#ifndef NDEBUG
        if(SceneEcsShadow::CheckEnabled())
        {
            const std::vector<Ecs::Entity> patched = index.byIndex;
            RebuildValidatedIndexAfterDeletion(true);

            if(!m_validatedIndex || m_validatedIndex->byIndex != patched)
            {
                SceneEcsShadow::ReportFailure("PatchValidatedIndex", "the patched slot index differs from a rebuild");
            }
        }
#endif
    }
    catch(...)
    {
        m_validatedIndex.reset();
    }
}

void FileSceneRuntime::RebuildValidatedIndexAfterDeletion(bool wasValid) noexcept
{
    if(!wasValid)
    {
        m_validatedIndex.reset();
        return;
    }

    try
    {
        ValidatedObjectIndex rebuilt;
        rebuilt.storage = CaptureMetadataFingerprint();
        rebuilt.editRevision = m_fileScene.GetEditRevision();
        rebuilt.validityEpoch = m_validityEpoch;
        rebuilt.byIndex.assign(m_scene.GetSlots().Count(), Ecs::NullEntity);

        // ECS phase 8 (8k-3c): slot -> authored entity, from the registry.
        if(!m_ecsShadow)
        {
            m_validatedIndex.reset();
            return;
        }

        m_ecsShadow->MutableRegistry().Each<SceneEcs::EntityGuid>([&](Ecs::Entity entity, const SceneEcs::EntityGuid&)
        {
            rebuilt.byIndex[m_objectMapping.idToRuntimeIndex.at(m_ecsShadow->EntityRuntimeID(entity))] = entity;
        });

        rebuilt.valid = true;
        m_validatedIndex = std::move(rebuilt);
    }
    catch(...)
    {
        m_validatedIndex.reset();
    }
}

void FileSceneRuntime::RemoveLightsFromCache(std::span<const RenderObjectID> slots) noexcept
{
    if(!m_lightingCache)
    {
        return;
    }

    try
    {
        LightingCache& cache = *m_lightingCache;
        std::vector<std::size_t> entries;

        for(const RenderObjectID slot : slots)
        {
            if(slot < cache.entryBySlot.size() && cache.entryBySlot[slot] >= 0)
            {
                entries.push_back(static_cast<std::size_t>(cache.entryBySlot[slot]));
            }
        }

        std::sort(entries.begin(), entries.end());
        std::vector<std::uint32_t> removed;

        for(const std::size_t entry : entries)
        {
            const std::int32_t index = cache.snapshotIndex[entry];

            if(index == LightingCache::Disabled)
            {
                continue;
            }

            // A Directional (the sun owner among them) or a rejected Light changes more than one entry: rebuild.
            if(index < 0 || cache.types[entry] == LightType::Directional)
            {
                m_lightingCache.reset();
                return;
            }

            removed.push_back(static_cast<std::uint32_t>(index));
        }

        // The cache without the deleted Lights' entries; held indices after a removed one move down.
        std::vector<std::uint8_t> drop(cache.lightWorlds.size(), 0);

        for(const std::size_t entry : entries)
        {
            drop[entry] = 1;
        }

        LightingCache next;
        next.lightingSettings = cache.lightingSettings;
        next.entryBySlot.assign(m_scene.GetSlots().Count(), -1);
        std::sort(removed.begin(), removed.end());
        // ECS phase 7 (7g-3): sized once (a deletion of one Light in a scene of thousands rebuilt these by reallocation).
        next.lightWorlds.reserve(cache.lightWorlds.size());
        next.snapshotIndex.reserve(cache.lightWorlds.size());
        next.types.reserve(cache.lightWorlds.size());

        for(std::size_t entry = 0; entry < cache.lightWorlds.size(); ++entry)
        {
            if(drop[entry])
            {
                continue;
            }

            std::int32_t index = cache.snapshotIndex[entry];

            if(index >= 0 && !removed.empty())
            {
                index -= static_cast<std::int32_t>(std::lower_bound(removed.begin(), removed.end(),
                    static_cast<std::uint32_t>(index)) - removed.begin());
            }

            if(cache.lightWorlds[entry].first < next.entryBySlot.size())
            {
                next.entryBySlot[cache.lightWorlds[entry].first] = static_cast<std::int32_t>(next.lightWorlds.size());
            }

            next.lightWorlds.push_back(cache.lightWorlds[entry]);
            next.snapshotIndex.push_back(index);
            next.types.push_back(cache.types[entry]);
        }

        if(removed.empty())
        {
            next.snapshot = cache.snapshot;
        }
        else
        {
            // ECS phase 7 (7g-3): a snapshot only the cache holds is patched in place (copying thousands of Lights to drop one
            // dominated a Light's deletion); a shared one (a frame still reading it) is copied.
            const std::uint64_t patchedFrom = cache.snapshot->revision;
            auto patched = cache.snapshot.use_count() == 1 ? std::const_pointer_cast<SceneLightingSnapshot>(cache.snapshot) :
                std::make_shared<SceneLightingSnapshot>(*cache.snapshot);
            static std::atomic<std::uint64_t> nextRemovalRevision{0};

            for(auto index = removed.rbegin(); index != removed.rend(); ++index)
            {
                patched->additionalLights.erase(patched->additionalLights.begin() + *index);
            }

            patched->patchedFrom = patchedFrom;
            patched->patchedLights.clear();
            patched->removedLights = removed;
            patched->revision = (UINT64_MAX / 2) - nextRemovalRevision++;
            next.snapshot = patched;
        }

        next.storage = CaptureMetadataFingerprint();
        next.editRevision = m_fileScene.GetEditRevision();
        next.hierarchyRevision = m_scene.GetHierarchyRevision();
        next.levelRevealRevision = cache.levelRevealRevision;
        next.runtimeLightRevision = cache.runtimeLightRevision;
        next.runtimeLights = cache.runtimeLights;

        for(LightingCache::RuntimeLight& light : next.runtimeLights)
        {
            if(light.snapshotIndex >= 0)
            {
                light.snapshotIndex -= static_cast<std::int32_t>(std::lower_bound(removed.begin(), removed.end(),
                    static_cast<std::uint32_t>(light.snapshotIndex)) - removed.begin());
            }
        }

#ifndef NDEBUG
        // ECS phase 6 Debug compare: the patched snapshot holds exactly what a whole capture of the edited scene holds.
        if(SceneEcsShadow::CheckEnabled() && m_ecsShadow && !removed.empty())
        {
            SceneLightingSnapshot fresh;
            std::string freshError;

            if(!CaptureSceneLighting(fresh, freshError) || !SameSceneLightingContent(fresh, *next.snapshot))
            {
                m_ecsShadow->ReportEditMismatch("light extract", "the lighting snapshot after a deletion differs from a whole capture");
            }
        }
#endif

        m_lightingCache = std::move(next);
    }
    catch(...)
    {
        m_lightingCache.reset();
    }
}
