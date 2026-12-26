#include "Scene/SceneEcsShadow.h"

#include "Core/Log.h"
#include "Ecs/EditTransaction.h"
#include "Ecs/DescribedValues.h"
#include "Scene/SceneEcsComponents.h"
#include "Scene/SceneDocumentAdapter.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <optional>
#include <type_traits>
#include <variant>

namespace
{
    // Logged mismatch messages per shadow; later ones are counted only.
    constexpr std::uint64_t MaximumReportedMismatches = 8;

    std::atomic<std::uint64_t> g_mirrors{0};
    std::atomic<std::uint64_t> g_checks{0};
    std::atomic<std::uint64_t> g_mismatches{0};
    std::atomic<std::uint64_t> g_registryReads{0};
    std::atomic<std::uint64_t> g_documentFallbacks{0};
    std::atomic<std::uint64_t> g_documentEvents[4]{};

    // ECS phase 8 (8g): per level index, extractions (a level extracted again) and cache hits. Main thread only.
    std::vector<std::uint64_t> g_levelExtractions;
    std::vector<std::uint64_t> g_levelCacheHits;

    std::string ExtractionSummary()
    {
        std::string text = ", extractions per level [";

        for(std::size_t level = 0; level < g_levelExtractions.size(); ++level)
        {
            text += (level ? " " : "") + std::to_string(g_levelExtractions[level]);
        }

        std::uint64_t hits = 0;

        for(const std::uint64_t count : g_levelCacheHits)
        {
            hits += count;
        }

        return text + "], " + std::to_string(hits) + " cached";
    }

    // One summary line when the process exits normally, so every verifier log shows whether the shadow ever disagreed.
    void LogSummaryAtExit()
    {
        const SceneEcsShadow::Statistics statistics = SceneEcsShadow::GlobalStatistics();
        const std::string summary = "ECS shadow: " + std::to_string(statistics.mirrors) + " mirrors, " +
            std::to_string(statistics.checks) + " checks, " + std::to_string(statistics.mismatches) + " mismatches, " +
            std::to_string(g_registryReads.load(std::memory_order_relaxed)) + " registry reads, " +
            std::to_string(g_documentFallbacks.load(std::memory_order_relaxed)) + " document fallbacks" + ExtractionSummary() +
            ", documents released " + std::to_string(g_documentEvents[0].load(std::memory_order_relaxed)) + " restored " +
            std::to_string(g_documentEvents[1].load(std::memory_order_relaxed)) + " kept " +
            std::to_string(g_documentEvents[2].load(std::memory_order_relaxed)) + " stale refusals " +
            std::to_string(g_documentEvents[3].load(std::memory_order_relaxed));

        if(statistics.mismatches == 0)
        {
            Log::Info(summary);
            return;
        }

        Log::Error(summary);

#if defined(ENGINE_HAS_VERIFICATION)
        // Verifier builds fail loudly: any mismatch turns the process's exit code into 3, whatever the verifier returned.
        std::cout.flush();
        std::cerr.flush();
        std::fflush(nullptr);
        std::_Exit(3);
#endif
    }

    void RegisterSummaryOnce()
    {
        static const bool registered = std::atexit(LogSummaryAtExit) == 0;
        (void)registered;
    }

    bool SwitchEnabled(const char* name)
    {
        const char* value = std::getenv(name);
        return value == nullptr || std::string_view(value) != "0";
    }

    // Bit-exact, so the check cannot be fooled by -0 == +0 (and a NaN never equals itself through operator==).
    bool SameBits(float first, float second) noexcept
    {
        return std::bit_cast<std::uint32_t>(first) == std::bit_cast<std::uint32_t>(second);
    }

    bool SameVector(const Vector3& first, const Vector3& second) noexcept
    {
        return SameBits(first.x, second.x) && SameBits(first.y, second.y) && SameBits(first.z, second.z);
    }

    bool SameTransform(const Transform& first, const Transform& second) noexcept
    {
        return SameVector(first.position, second.position) && SameVector(first.rotation, second.rotation) &&
            SameVector(first.scale, second.scale);
    }

    bool HasMeshRenderer(const SceneObjectDocument& object) noexcept
    {
        return !object.meshReference.empty() || !object.materialReference.empty() || !object.materialSlotBindings.empty();
    }

    SceneEcs::MeshRenderer MakeMeshRenderer(const SceneObjectDocument& object)
    {
        SceneEcs::MeshRenderer renderer;
        renderer.meshReference = object.meshReference;
        renderer.materialReference = object.materialReference;
        renderer.materialSlotBindings.assign(object.materialSlotBindings.begin(), object.materialSlotBindings.end());
        return renderer;
    }

    bool SameMeshRenderer(const SceneEcs::MeshRenderer& renderer, const SceneObjectDocument& object)
    {
        return renderer.meshReference == object.meshReference && renderer.materialReference == object.materialReference &&
            std::ranges::equal(renderer.materialSlotBindings, object.materialSlotBindings);
    }

    // Adds or replaces the component so it equals `value`; no write when it already does.
    template<typename Component>
    void MirrorValue(Ecs::Registry& registry, Ecs::Entity entity, const Component& value)
    {
        const Component* current = registry.TryGet<Component>(entity);

        if(current == nullptr)
        {
            registry.Add(entity, value);
        }
        else if(!(*current == value))
        {
            registry.Replace(entity, value);
        }
    }

    template<typename Component>
    void MirrorOptional(Ecs::Registry& registry, Ecs::Entity entity, const std::optional<Component>& value)
    {
        if(value)
        {
            MirrorValue(registry, entity, *value);
        }
        else if(registry.Has<Component>(entity))
        {
            registry.Remove<Component>(entity);
        }
    }

    template<typename Component>
    bool SameOptional(const Ecs::Registry& registry, Ecs::Entity entity, const std::optional<Component>& value)
    {
        const Component* current = registry.TryGet<Component>(entity);

        if(!value)
        {
            return current == nullptr;
        }

        return current != nullptr && *current == *value;
    }

    void MirrorAcoustics(Ecs::Registry& registry, Ecs::Entity entity, const std::optional<AcousticSettings>& value)
    {
        const SceneEcs::Acoustics* current = registry.TryGet<SceneEcs::Acoustics>(entity);

        if(!value)
        {
            if(current != nullptr)
            {
                registry.Remove<SceneEcs::Acoustics>(entity);
            }

            return;
        }

        SceneEcs::Acoustics boxed{std::make_shared<const AcousticSettings>(*value)};

        if(current == nullptr)
        {
            registry.Add(entity, std::move(boxed));
        }
        else if(!(*current->value == *value))
        {
            registry.Replace(entity, std::move(boxed));
        }
    }

    bool SameAcoustics(const Ecs::Registry& registry, Ecs::Entity entity, const std::optional<AcousticSettings>& value)
    {
        const SceneEcs::Acoustics* current = registry.TryGet<SceneEcs::Acoustics>(entity);

        if(!value)
        {
            return current == nullptr;
        }

        return current != nullptr && current->value && *current->value == *value;
    }

    // Stages Add, Replace or Remove so `entity`'s Component becomes the value `make()` returns, or absent.
    template<typename Component, typename Make>
    void StageValue(Ecs::EditTransaction& transaction, Ecs::Entity entity, bool present, Make&& make, const Ecs::Registry& registry)
    {
        const bool current = registry.Has<Component>(entity);

        if(present)
        {
            if(current)
            {
                transaction.Replace(entity, make());
            }
            else
            {
                transaction.Add(entity, make());
            }
        }
        else if(current)
        {
            transaction.Remove<Component>(entity);
        }
    }

    // ECS phase 8 (8g): the pools whose writes change what a level saves: every Authored component's (through the descriptors, so
    // a new component counts with no change here) and the document order.
    std::vector<Ecs::ComponentTypeId> SavedComponentTypes()
    {
        std::vector<Ecs::ComponentTypeId> types{Ecs::ComponentTypeIdOf<SceneEcs::DocumentOrder>()};

        for(const Ecs::ComponentDescriptor& descriptor : SceneEcs::Descriptors().All())
        {
            if(descriptor.persistence == Ecs::ComponentPersistence::Authored)
            {
                types.push_back(descriptor.storedTypeId != Ecs::InvalidComponentTypeId ? descriptor.storedTypeId : descriptor.typeId);
            }
        }

        return types;
    }

    // Marks (in `levels`) the level of every entity a change set or structural event of the saved pools names. An event of an
    // entity that no longer exists names no level: every path that destroys an authored entity marks its level itself.
    // True when any entity was named.
    bool MarkSavedChanges(const Ecs::Registry& registry, std::vector<bool>& levels)
    {
        static const std::vector<Ecs::ComponentTypeId> types = SavedComponentTypes();
        bool marked = false;
        const auto mark = [&](Ecs::Entity entity)
        {
            // ECS phase 7 (7c): gameplay-only entities never change what a level saves.
            if(registry.Has<SceneEcs::RuntimeEntity>(entity))
            {
                return;
            }

            const SceneEcs::LevelOwner* owner = registry.TryGet<SceneEcs::LevelOwner>(entity);
            marked = true;

            if(owner != nullptr)
            {
                if(owner->levelIndex >= levels.size())
                {
                    levels.resize(static_cast<std::size_t>(owner->levelIndex) + 1, false);
                }

                levels[owner->levelIndex] = true;
            }
        };

        for(const Ecs::ComponentTypeId type : types)
        {
            const Ecs::ComponentPoolBase* pool = registry.PoolOf(type);

            if(pool == nullptr)
            {
                continue;
            }

            const auto entities = pool->Entities();

            for(const std::uint32_t slot : pool->ChangedSlots())
            {
                mark(entities[slot]);
            }

            for(const Ecs::StructuralEvent& event : pool->StructuralEvents())
            {
                mark(event.entity);
            }
        }

        return marked;
    }

    std::string Describe(const SceneObjectDocument& object)
    {
        return "object '" + object.name + "' (" + object.id + ")";
    }
}

void SceneEcsShadow::CountDocumentFallback(std::string_view reader) noexcept
{
    RegisterSummaryOnce();

    if(g_documentFallbacks.fetch_add(1, std::memory_order_relaxed) < MaximumReportedMismatches)
    {
        try
        {
            Log::Info("ECS: " + std::string(reader) + " read the document (the registry is not current).");
        }
        catch(...)
        {
        }
    }
}

bool SceneEcsShadow::CheckEnabled()
{
#if defined(_DEBUG)
    static const bool enabled = SwitchEnabled("ENGINE_ECS_SHADOW_CHECK");
#else
    // Release compares only on request (ENGINE_ECS_SHADOW_CHECK=1): the registry still mirrors and takes edits.
    static const bool enabled = []
    {
        const char* value = std::getenv("ENGINE_ECS_SHADOW_CHECK");
        return value != nullptr && std::string_view(value) == "1";
    }();
#endif
    return enabled;
}

SceneEcsShadow::Statistics SceneEcsShadow::GlobalStatistics()
{
    Statistics statistics;
    statistics.mirrors = g_mirrors.load(std::memory_order_relaxed);
    statistics.checks = g_checks.load(std::memory_order_relaxed);
    statistics.mismatches = g_mismatches.load(std::memory_order_relaxed);
    return statistics;
}

void SceneEcsShadow::CountExtraction(std::size_t level, bool cached) noexcept
{
    try
    {
        auto& counts = cached ? g_levelCacheHits : g_levelExtractions;

        if(level >= g_levelExtractions.size())
        {
            g_levelExtractions.resize(level + 1, 0);
            g_levelCacheHits.resize(level + 1, 0);
        }

        ++counts[level];
    }
    catch(...)
    {
    }
}

SceneEcsShadow::ExtractionCounts SceneEcsShadow::GlobalExtractionCounts()
{
    return {g_levelExtractions, g_levelCacheHits};
}

void SceneEcsShadow::CountRegistryRead() noexcept
{
    g_registryReads.fetch_add(1, std::memory_order_relaxed);
}

void SceneEcsShadow::CountDocumentEvent(DocumentEvent event) noexcept
{
    g_documentEvents[static_cast<std::size_t>(event)].fetch_add(1, std::memory_order_relaxed);
}

void SceneEcsShadow::ReportFailure(std::string_view operation, std::string_view detail) noexcept
{
    g_mismatches.fetch_add(1, std::memory_order_relaxed);

    try
    {
        Log::Error("ECS shadow mismatch after " + std::string(operation) + ": the mirror failed: " + std::string(detail));
    }
    catch(...)
    {
        // Logging is best effort here; the failure is already counted.
    }
}

void SceneEcsShadow::SetLevels(std::vector<std::string> levelIDs)
{
    if(levelIDs == m_levelIDs)
    {
        return;
    }

    // ECS phase 9 (9d-2): appended levels keep every existing level's index, owner and id.
    const bool appends = !m_levelIDs.empty() && levelIDs.size() > m_levelIDs.size() &&
        std::equal(m_levelIDs.begin(), m_levelIDs.end(), levelIDs.begin());

    if(appends)
    {
        for(std::size_t level = m_levelIDs.size(); level < levelIDs.size(); ++level)
        {
            AddLevel(levelIDs[level]);
        }

        return;
    }

    // Owners and ids are derived from the level list, so a new list starts the mirror over.
    m_levelIDs = std::move(levelIDs);
    m_levelIndexes.clear();

    for(std::size_t level = 0; level < m_levelIDs.size(); ++level)
    {
        m_levelIndexes.emplace(m_levelIDs[level], static_cast<std::uint32_t>(level));
    }

    Reset();
}

#ifndef NDEBUG
void SceneEcsShadow::CheckOwnerThread(std::string_view operation) const noexcept
{
    if(std::this_thread::get_id() != m_ownerThread)
    {
        ReportFailure(operation, "a registry mutator ran off the shadow's owner thread");
    }
}
#endif

std::size_t SceneEcsShadow::AddLevel(std::string levelID)
{
#ifndef NDEBUG
    CheckOwnerThread("AddLevel");
#endif
    // A standalone scene's single unnamed level becomes row 0 of a list first.
    const std::size_t index = m_levelIDs.size();
    m_levelIndexes.emplace(levelID, static_cast<std::uint32_t>(index));
    m_levelIDs.push_back(std::move(levelID));
    const std::size_t levelCount = m_levelIDs.size();
    m_entitiesByGuid.resize((std::max)(m_entitiesByGuid.size(), levelCount));
    m_changedLevels.resize((std::max)(m_changedLevels.size(), levelCount), true);
    m_changedLevels[index] = true;

    if(m_extractions.size() > index)
    {
        m_extractions[index] = {};
    }

    BumpLevelRevision(index);
    return index;
}

void SceneEcsShadow::RemoveLevel(std::size_t levelIndex)
{
#ifndef NDEBUG
    CheckOwnerThread("RemoveLevel");
#endif
    if(levelIndex >= m_entitiesByGuid.size())
    {
        return;
    }

    for(const auto& [guid, entity] : m_entitiesByGuid[levelIndex])
    {
        if(m_registry->IsAlive(entity))
        {
            m_registry->Destroy(entity);
        }
    }

    m_entitiesByGuid[levelIndex].clear();

    if(levelIndex < m_extractions.size())
    {
        m_extractions[levelIndex] = {};
    }

    MarkLevelChanged(levelIndex);
    BumpLevelRevision(levelIndex);
}

void SceneEcsShadow::Mirror(const SceneDocument& document, const Stamp& stamp, std::string_view operation)
{
#ifndef NDEBUG
    CheckOwnerThread("Mirror");
#endif
    RegisterSummaryOnce();
    g_mirrors.fetch_add(1, std::memory_order_relaxed);
    std::string error;

    if(!Update(document, error))
    {
        ReportMismatch(operation, "the document cannot be mirrored: " + error);
        Reset();
        return;
    }

    // 8f: the document's scene-level settings, replaced only when they changed.
    if(m_levelSettings.size() != 1 || !m_levelSettings[0].header || !SceneDocumentHeadersEqual(*m_levelSettings[0].header, document))
    {
        // T-15: the header alone (the objects were copied and cleared: tens of ms for a large scene).
        static const bool copyHeaderOnly = []
        {
            const char* value = std::getenv("ENGINE_SCENE_COPY_TRIM");
            return !value || *value != '0';
        }();
        auto header = std::make_shared<SceneDocument>(copyHeaderOnly ? CopySceneDocumentHeader(document) : document);
        header->objects.clear();
        header->objects.shrink_to_fit();
        m_levelSettings.assign(1, SceneEcs::LevelSettings{std::move(header)});
        BumpLevelRevision(0);
    }

    if(m_hasMirrored && stamp.editRevision != m_stamp.editRevision && !m_lastUpdateChangedEntities)
    {
        // Settings outside the objects (sky, haze, members) belong to the scene document itself: the World in a composite.
        MarkLevelChanged(0);
    }

    m_stamp = stamp;
    m_hasMirrored = true;

    if(!CheckEnabled())
    {
        return;
    }

    g_checks.fetch_add(1, std::memory_order_relaxed);

    if(!Compare(document, error))
    {
        ReportMismatch(operation, error);
    }
}

void SceneEcsShadow::ReportUnmirroredChange(std::string_view operation)
{
    ReportMismatch(operation, "the document changed outside a mirror point (noticed when this operation started)");
}

bool SceneEcsShadow::Locate(std::string_view runtimeID, ObjectKey& key, std::string& error) const
{
    if(m_levelIDs.empty())
    {
        key.levelIndex = 0;
        key.guid.assign(runtimeID);
        return true;
    }

    // Composite ids are "<level id>/<original id>"; a level root's id is its bare level id (CompositeWorld).
    const std::size_t separator = runtimeID.find('/');
    const std::string_view levelID = separator == std::string_view::npos ? runtimeID : runtimeID.substr(0, separator);
    const auto level = m_levelIndexes.find(levelID);

    if(level == m_levelIndexes.end())
    {
        error = "id '" + std::string(runtimeID) + "' belongs to no level of the World";
        return false;
    }

    key.levelIndex = level->second;
    key.guid = separator == std::string_view::npos ? std::string() : std::string(runtimeID.substr(separator + 1));
    return true;
}

std::string SceneEcsShadow::RuntimeID(std::uint32_t levelIndex, std::string_view guid) const
{
    if(m_levelIDs.empty())
    {
        return std::string(guid);
    }

    if(levelIndex >= m_levelIDs.size())
    {
        return "<level " + std::to_string(levelIndex) + " out of range>";
    }

    if(guid.empty())
    {
        return m_levelIDs[levelIndex];
    }

    return m_levelIDs[levelIndex] + "/" + std::string(guid);
}

bool SceneEcsShadow::Update(const SceneDocument& document, std::string& error)
{
    Ecs::Registry& registry = *m_registry;
    const std::size_t levelCount = (std::max)(m_levelIDs.size(), std::size_t{1});
    m_entitiesByGuid.resize(levelCount);
    m_changedLevels.resize(levelCount, true);
    m_lastUpdateChangedEntities = false;
    ++m_pass;

    std::vector<Ecs::Entity> objectEntities(document.objects.size());
    ObjectKey key;
    std::uint64_t orderKey = 0;

    // 1. Entities and their own components.
    for(std::size_t objectIndex = 0; objectIndex < document.objects.size(); ++objectIndex)
    {
        const SceneObjectDocument& object = document.objects[objectIndex];

        if(!Locate(object.id, key, error))
        {
            return false;
        }

        auto& entities = m_entitiesByGuid[key.levelIndex];
        const auto found = entities.find(key.guid);
        Ecs::Entity entity = Ecs::NullEntity;

        if(found != entities.end())
        {
            entity = found->second;

            if(entity.index < m_seenPass.size() && m_seenPass[entity.index] == m_pass)
            {
                error = Describe(object) + " appears twice";
                return false;
            }
        }
        else
        {
            entity = registry.Create();
            registry.Add(entity, SceneEcs::EntityGuid{key.guid});
            registry.Add(entity, SceneEcs::LevelOwner{key.levelIndex});
            entities.emplace(key.guid, entity);
        }

        if(entity.index >= m_seenPass.size())
        {
            m_seenPass.resize(static_cast<std::size_t>(entity.index) + 1, 0);
        }

        m_seenPass[entity.index] = m_pass;
        objectEntities[objectIndex] = entity;

        // Document order: an entity keeps its key while it still comes after the previous object's; otherwise (a new entity or a
        // reorder) it takes the next key past the previous one.
        if(const SceneEcs::DocumentOrder* order = registry.TryGet<SceneEcs::DocumentOrder>(entity); order == nullptr)
        {
            orderKey = NextOrderKey(orderKey, key.levelIndex);
            registry.Add(entity, SceneEcs::DocumentOrder{orderKey});
        }
        else if(order->key <= orderKey)
        {
            orderKey = NextOrderKey(orderKey, key.levelIndex);
            registry.Replace(entity, SceneEcs::DocumentOrder{orderKey});
        }
        else
        {
            orderKey = order->key;
        }

        MirrorValue(registry, entity, SceneEcs::Name{object.name});

        const SceneEcs::LocalTransform* transform = registry.TryGet<SceneEcs::LocalTransform>(entity);

        if(transform == nullptr)
        {
            registry.Add(entity, SceneEcs::LocalTransform{LiveTransform(object)});
        }
        else if(!SameTransform(transform->value, LiveTransform(object)))
        {
            registry.Replace(entity, SceneEcs::LocalTransform{LiveTransform(object)});
        }

        const SceneEcs::MeshRenderer* renderer = registry.TryGet<SceneEcs::MeshRenderer>(entity);

        if(!HasMeshRenderer(object))
        {
            if(renderer != nullptr)
            {
                registry.Remove<SceneEcs::MeshRenderer>(entity);
            }
        }
        else if(renderer == nullptr || !SameMeshRenderer(*renderer, object))
        {
            MirrorValue(registry, entity, MakeMeshRenderer(object));
        }

        MirrorOptional(registry, entity, object.physics);
        MirrorOptional(registry, entity, object.triggerCollider);
        MirrorOptional(registry, entity, object.characterController);
        MirrorOptional(registry, entity, object.camera);
        MirrorOptional(registry, entity, object.light);
        MirrorOptional(registry, entity, object.script);
        MirrorOptional(registry, entity, object.audioSource);
        MirrorOptional(registry, entity, object.audioListener);
        MirrorAcoustics(registry, entity, object.acoustics);
        MirrorOptional(registry, entity, object.probeVolume);
        MirrorOptional(registry, entity, object.voxel);
        MirrorOptional(registry, entity, object.airMotor);
        MirrorOptional(registry, entity, object.mistEmitter);
    MirrorOptional(registry, entity, object.threadSet);
    MirrorOptional(registry, entity, object.streamingSource);
    MirrorOptional(registry, entity, object.streamingCrossing);
    MirrorOptional(registry, entity, object.saveState);
    MirrorOptional(registry, entity, object.decal);
    MirrorOptional(registry, entity, object.postVolume);
    MirrorOptional(registry, entity, object.renderOptions);
    MirrorOptional(registry, entity, object.matterVolume);
    MirrorOptional(registry, entity, object.matterEmitter);
    MirrorOptional(registry, entity, object.surfaceUV);
    MirrorOptional(registry, entity, object.matterSurface);
    }

    m_lastOrderKey = orderKey;

    // 2. Entities whose objects are gone.
    for(auto& entities : m_entitiesByGuid)
    {
        for(auto entry = entities.begin(); entry != entities.end();)
        {
            const Ecs::Entity entity = entry->second;

            if(entity.index < m_seenPass.size() && m_seenPass[entity.index] == m_pass)
            {
                ++entry;
                continue;
            }

            // Its LevelOwner goes with it, so its level is marked here rather than from the change sets.
            const std::size_t level = static_cast<std::size_t>(&entities - m_entitiesByGuid.data());

            MarkLevelChanged(level);
            m_lastUpdateChangedEntities = true;
            registry.Destroy(entity);
            entry = entities.erase(entry);
        }
    }

    // 3. Parents, once every entity exists.
    for(std::size_t objectIndex = 0; objectIndex < document.objects.size(); ++objectIndex)
    {
        const SceneObjectDocument& object = document.objects[objectIndex];
        const Ecs::Entity entity = objectEntities[objectIndex];

        if(object.parentID.empty())
        {
            if(registry.Has<SceneEcs::Parent>(entity))
            {
                registry.Remove<SceneEcs::Parent>(entity);
            }

            continue;
        }

        if(!Locate(object.parentID, key, error))
        {
            error = Describe(object) + ": parent " + error;
            return false;
        }

        const auto& entities = m_entitiesByGuid[key.levelIndex];
        const auto parent = entities.find(key.guid);

        if(parent == entities.end())
        {
            error = Describe(object) + " has parent '" + object.parentID + "', which is not an object of the document";
            return false;
        }

        MirrorValue(registry, entity, SceneEcs::Parent{parent->second, object.parentIsLevelNode});
    }

    m_lastUpdateChangedEntities = ConsumeChanges() || m_lastUpdateChangedEntities;
    return true;
}

bool SceneEcsShadow::ConsumeChanges()
{
    // ECS phase 4: the change sets decide which levels may differ from their saved documents. 8g: each level they name takes a
    // new change revision (the key of its extraction cache).
    std::vector<bool> touched((std::max)(m_changedLevels.size(), std::size_t{1}), false);
    const bool marked = MarkSavedChanges(*m_registry, touched);
    m_registry->EndFrame();

    for(std::size_t level = 0; level < touched.size(); ++level)
    {
        if(touched[level])
        {
            if(level >= m_changedLevels.size())
            {
                m_changedLevels.resize(level + 1, true);
            }

            MarkLevelChanged(level);
        }
    }

    return marked;
}

void SceneEcsShadow::MarkLevelChanged(std::size_t level) noexcept
{
    if(level < m_changedLevels.size())
    {
        m_changedLevels[level] = true;
    }

    BumpLevelRevision(level);
}

void SceneEcsShadow::BumpLevelRevision(std::size_t level) noexcept
{
    // Revisions come from one clock, so a level's revision never repeats (also across Reset).
    try
    {
        if(level >= m_levelRevisions.size())
        {
            m_levelRevisions.resize(level + 1, 0);
        }

        m_levelRevisions[level] = ++m_revisionClock;
    }
    catch(...)
    {
        // Without a revision slot the cache cannot be trusted: drop it.
        m_extractions.clear();
    }
}

std::uint64_t SceneEcsShadow::LevelRevision(std::size_t level) const noexcept
{
    return level < m_levelRevisions.size() ? m_levelRevisions[level] : 0;
}

void SceneEcsShadow::ClearChangedLevel(std::size_t level) noexcept
{
    if(level < m_changedLevels.size())
    {
        m_changedLevels[level] = false;
    }
}

bool SceneEcsShadow::Compare(const SceneDocument& document, std::string& error) const
{
    // An index built from the registry's own components, independent of the mirror's map. Each is non-const only because it
    // guards the registry against structural changes; the comparison changes nothing.
    Ecs::Registry& registry = *m_registry;
    const std::size_t levelCount = (std::max)(m_levelIDs.size(), std::size_t{1});
    std::vector<std::unordered_map<std::string, Ecs::Entity>> index(levelCount);
    std::size_t indexed = 0;
    bool indexValid = true;

    registry.Each<SceneEcs::EntityGuid, SceneEcs::LevelOwner>(
        [&](Ecs::Entity entity, const SceneEcs::EntityGuid& guid, const SceneEcs::LevelOwner& owner)
        {
            if(!indexValid)
            {
                return;
            }

            if(owner.levelIndex >= levelCount || !index[owner.levelIndex].emplace(guid.id, entity).second)
            {
                error = "entity '" + RuntimeID(owner.levelIndex, guid.id) + "' has an invalid or duplicate level and id";
                indexValid = false;
                return;
            }

            ++indexed;
        });

    if(!indexValid)
    {
        return false;
    }

    if(AuthoredCount() != document.objects.size() || indexed != document.objects.size())
    {
        error = "the registry holds " + std::to_string(AuthoredCount()) + " authored entities (" + std::to_string(indexed) +
            " identified) for " + std::to_string(document.objects.size()) + " document objects";
        return false;
    }

    ObjectKey key;
    std::uint64_t previousOrder = 0;

    for(const SceneObjectDocument& object : document.objects)
    {
        if(!Locate(object.id, key, error))
        {
            return false;
        }

        const auto found = index[key.levelIndex].find(key.guid);

        if(found == index[key.levelIndex].end())
        {
            error = Describe(object) + " has no entity";
            return false;
        }

        if(!CompareObject(object, found->second, error))
        {
            return false;
        }

        // ECS phase 6 (6c): document order.
        const SceneEcs::DocumentOrder* order = registry.TryGet<SceneEcs::DocumentOrder>(found->second);

        if(order == nullptr || order->key <= previousOrder || order->key > m_lastOrderKey)
        {
            error = Describe(object) + ": document_order is out of the document's order";
            return false;
        }

        previousOrder = order->key;
    }

    return true;
}

std::vector<Ecs::Entity> SceneEcsShadow::EntitiesInDocumentOrder() const
{
    std::vector<std::pair<std::uint64_t, Ecs::Entity>> keyed;
    keyed.reserve(m_registry->AliveCount());
    m_registry->Each<SceneEcs::DocumentOrder>([&](Ecs::Entity entity, const SceneEcs::DocumentOrder& order)
    {
        keyed.emplace_back(order.key, entity);
    });
    std::sort(keyed.begin(), keyed.end(), [](const auto& left, const auto& right) { return left.first < right.first; });
    std::vector<Ecs::Entity> entities;
    entities.reserve(keyed.size());

    for(const auto& [orderKey, entity] : keyed)
    {
        entities.push_back(entity);
    }

    return entities;
}

std::vector<Ecs::Entity> SceneEcsShadow::LevelEntitiesInDocumentOrder(std::size_t levelIndex) const
{
    std::vector<std::pair<std::uint64_t, Ecs::Entity>> keyed;
    keyed.reserve(LevelEntityCount(levelIndex));

    for(const auto& [guid, entity] : LevelEntities(levelIndex))
    {
        if(const SceneEcs::DocumentOrder* order = m_registry->TryGet<SceneEcs::DocumentOrder>(entity))
        {
            keyed.emplace_back(order->key, entity);
        }
    }

    std::sort(keyed.begin(), keyed.end(), [](const auto& left, const auto& right) { return left.first < right.first; });
    std::vector<Ecs::Entity> entities;
    entities.reserve(keyed.size());

    for(const auto& [orderKey, entity] : keyed)
    {
        entities.push_back(entity);
    }

    return entities;
}

bool SceneEcsShadow::CompareObject(const SceneObjectDocument& object, Ecs::Entity entity, std::string& error) const
{
    const Ecs::Registry& registry = *m_registry;
    const auto fail = [&](const char* component)
    {
        error = Describe(object) + ": " + component + " differs from the document";
        return false;
    };

    if(RuntimeID(registry.Get<SceneEcs::LevelOwner>(entity).levelIndex,
        registry.Get<SceneEcs::EntityGuid>(entity).id) != object.id)
    {
        return fail("entity_guid/level_owner");
    }

    const SceneEcs::Name* name = registry.TryGet<SceneEcs::Name>(entity);

    if(name == nullptr || name->value != object.name)
    {
        return fail("name");
    }

    const SceneEcs::LocalTransform* transform = registry.TryGet<SceneEcs::LocalTransform>(entity);

    if(transform == nullptr || !SameTransform(transform->value, LiveTransform(object)))
    {
        return fail("local_transform");
    }

    const SceneEcs::MeshRenderer* renderer = registry.TryGet<SceneEcs::MeshRenderer>(entity);
    const bool rendererMatches = HasMeshRenderer(object) ? renderer != nullptr && SameMeshRenderer(*renderer, object) :
        renderer == nullptr;

    if(!rendererMatches)
    {
        return fail("mesh_renderer");
    }

    const bool optionalsMatch[] = {
        SameOptional(registry, entity, object.physics),
        SameOptional(registry, entity, object.triggerCollider),
        SameOptional(registry, entity, object.characterController),
        SameOptional(registry, entity, object.camera),
        SameOptional(registry, entity, object.light),
        SameOptional(registry, entity, object.script),
        SameOptional(registry, entity, object.audioSource),
        SameOptional(registry, entity, object.audioListener),
        SameAcoustics(registry, entity, object.acoustics),
        SameOptional(registry, entity, object.probeVolume),
        SameOptional(registry, entity, object.voxel),
        SameOptional(registry, entity, object.airMotor),
        SameOptional(registry, entity, object.mistEmitter),
        SameOptional(registry, entity, object.threadSet),
        SameOptional(registry, entity, object.streamingSource),
        SameOptional(registry, entity, object.streamingCrossing),
        SameOptional(registry, entity, object.saveState),
        SameOptional(registry, entity, object.decal),
        SameOptional(registry, entity, object.postVolume),
        SameOptional(registry, entity, object.renderOptions),
        SameOptional(registry, entity, object.matterVolume),
        SameOptional(registry, entity, object.matterEmitter),
        SameOptional(registry, entity, object.surfaceUV),
        SameOptional(registry, entity, object.matterSurface),
    };
    static constexpr const char* optionalNames[] = {"physics", "trigger_collider", "character_controller", "camera",
        "light", "script", "audio_source", "audio_listener", "acoustics", "probe_volume", "voxel", "air_motor",
        "mist_emitter", "thread_set", "streaming_source", "streaming_crossing", "save_state", "decal", "post_volume", "render_options", "matter_volume", "matter_emitter",
        "surface_uv", "matter_surface"};

    for(std::size_t component = 0; component < std::size(optionalsMatch); ++component)
    {
        if(!optionalsMatch[component])
        {
            return fail(optionalNames[component]);
        }
    }

    const SceneEcs::Parent* parent = registry.TryGet<SceneEcs::Parent>(entity);

    if(object.parentID.empty())
    {
        if(parent != nullptr || object.parentIsLevelNode)
        {
            return fail("parent");
        }

        return true;
    }

    const bool parentMatches = parent != nullptr && registry.IsAlive(parent->entity) &&
        parent->levelNode == object.parentIsLevelNode &&
        registry.Has<SceneEcs::EntityGuid>(parent->entity) &&
        RuntimeID(registry.Get<SceneEcs::LevelOwner>(parent->entity).levelIndex,
            registry.Get<SceneEcs::EntityGuid>(parent->entity).id) == object.parentID;

    if(!parentMatches)
    {
        return fail("parent");
    }

    return true;
}

Ecs::Entity SceneEcsShadow::FindEntity(std::string_view runtimeID) const
{
    ObjectKey key;
    std::string error;

    if(!Locate(runtimeID, key, error) || key.levelIndex >= m_entitiesByGuid.size())
    {
        return Ecs::NullEntity;
    }

    const auto& entities = m_entitiesByGuid[key.levelIndex];
    const auto found = entities.find(key.guid);
    return found == entities.end() ? Ecs::NullEntity : found->second;
}

std::string SceneEcsShadow::EntityRuntimeID(Ecs::Entity entity) const
{
    const SceneEcs::LevelOwner* owner = m_registry->TryGet<SceneEcs::LevelOwner>(entity);

    if(owner == nullptr)
    {
        return {};
    }

    if(const SceneEcs::EntityGuid* guid = m_registry->TryGet<SceneEcs::EntityGuid>(entity))
    {
        return RuntimeID(owner->levelIndex, guid->id);
    }

    const SceneEcs::RuntimeEntity* runtime = m_registry->TryGet<SceneEcs::RuntimeEntity>(entity);
    return runtime != nullptr ? RuntimeID(owner->levelIndex, runtime->guid) : std::string();
}

Ecs::Entity SceneEcsShadow::CreateRuntimeEntity(std::uint32_t levelIndex, std::string guid, std::string name)
{
    m_runtimeEntities.reserve(m_runtimeEntities.size() + 1);
    m_runtimeByGuid.resize((std::max)(m_runtimeByGuid.size(), static_cast<std::size_t>(levelIndex) + 1));
    auto& byGuid = m_runtimeByGuid[levelIndex];
    const Ecs::Entity entity = m_registry->Create();
    bool indexed = false;

    try
    {
        indexed = byGuid.emplace(guid, entity).second;
        m_registry->Add(entity, SceneEcs::RuntimeEntity{std::move(guid)});
        m_registry->Add(entity, SceneEcs::LevelOwner{levelIndex});
        m_registry->Add(entity, SceneEcs::Name{std::move(name)});
    }
    catch(...)
    {
        if(indexed)
        {
            std::erase_if(byGuid, [entity](const auto& entry) { return entry.second == entity; });
        }

        m_registry->Destroy(entity);
        throw;
    }

    m_runtimeEntities.insert(entity.index);
    return entity;
}

void SceneEcsShadow::DestroyRuntimeEntity(Ecs::Entity entity) noexcept
{
    if(IsRuntimeEntity(entity))
    {
        const SceneEcs::RuntimeEntity* runtime = m_registry->TryGet<SceneEcs::RuntimeEntity>(entity);
        const SceneEcs::LevelOwner* owner = m_registry->TryGet<SceneEcs::LevelOwner>(entity);

        if(runtime && owner && owner->levelIndex < m_runtimeByGuid.size())
        {
            auto& byGuid = m_runtimeByGuid[owner->levelIndex];
            const auto found = byGuid.find(runtime->guid);

            if(found != byGuid.end() && found->second == entity)
            {
                byGuid.erase(found);
            }
        }

        m_runtimeEntities.erase(entity.index);
        m_registry->Destroy(entity);
    }
}

bool SceneEcsShadow::ApplyTopology(std::span<const SceneObjectDocument> objects, std::string& error)
{
    Ecs::Registry& registry = *m_registry;
    ObjectKey key;
    std::vector<Ecs::Entity> entities(objects.size());

    for(std::size_t index = 0; index < objects.size(); ++index)
    {
        if(!Locate(objects[index].id, key, error) || key.levelIndex >= m_entitiesByGuid.size())
        {
            return false;
        }

        const auto found = m_entitiesByGuid[key.levelIndex].find(key.guid);

        if(found == m_entitiesByGuid[key.levelIndex].end())
        {
            error = Describe(objects[index]) + " is not in the registry";
            return false;
        }

        entities[index] = found->second;
    }

    std::uint64_t orderKey = 0;

    for(std::size_t index = 0; index < objects.size(); ++index)
    {
        const SceneObjectDocument& object = objects[index];
        const Ecs::Entity entity = entities[index];
        const SceneEcs::LocalTransform* transform = registry.TryGet<SceneEcs::LocalTransform>(entity);

        if(transform == nullptr || !SameTransform(transform->value, object.transform))
        {
            if(transform == nullptr)
            {
                registry.Add(entity, SceneEcs::LocalTransform{object.transform});
            }
            else
            {
                registry.Replace(entity, SceneEcs::LocalTransform{object.transform});
            }
        }

        if(object.parentID.empty())
        {
            if(registry.Has<SceneEcs::Parent>(entity))
            {
                registry.Remove<SceneEcs::Parent>(entity);
            }
        }
        else
        {
            if(!Locate(object.parentID, key, error))
            {
                error = Describe(object) + ": parent " + error;
                return false;
            }

            const auto parent = m_entitiesByGuid[key.levelIndex].find(key.guid);

            if(parent == m_entitiesByGuid[key.levelIndex].end())
            {
                error = Describe(object) + " has parent '" + object.parentID + "', which the registry does not hold";
                return false;
            }

            MirrorValue(registry, entity, SceneEcs::Parent{parent->second, object.parentIsLevelNode});
        }

        // Document order, as the mirror assigns it.
        if(const SceneEcs::DocumentOrder* order = registry.TryGet<SceneEcs::DocumentOrder>(entity); order == nullptr)
        {
            orderKey = NextOrderKey(orderKey, registry.Get<SceneEcs::LevelOwner>(entity).levelIndex);
            registry.Add(entity, SceneEcs::DocumentOrder{orderKey});
        }
        else if(order->key <= orderKey)
        {
            orderKey = NextOrderKey(orderKey, registry.Get<SceneEcs::LevelOwner>(entity).levelIndex);
            registry.Replace(entity, SceneEcs::DocumentOrder{orderKey});
        }
        else
        {
            orderKey = order->key;
        }
    }

    m_lastOrderKey = (std::max)(m_lastOrderKey, orderKey);
    ConsumeChanges();
    return true;
}

void SceneEcsShadow::SetDocumentOrder(Ecs::Entity entity, std::uint64_t key)
{
    m_registry->Replace(entity, SceneEcs::DocumentOrder{key});
    m_lastOrderKey = (std::max)(m_lastOrderKey, key);
    ConsumeChanges();
}

void SceneEcsShadow::ReplaceLevelSettings(std::size_t level, std::shared_ptr<const SceneDocument> header)
{
    if(level >= m_levelSettings.size())
    {
        m_levelSettings.resize(level + 1);
    }

    m_levelSettings[level].header = std::move(header);
    MarkLevelChanged(level);
}

bool SceneEcsShadow::ExtractObjects(std::vector<SceneObjectDocument>& objects, std::string& error)
{
    // Pending writes take their revisions first.
    ConsumeChanges();
    const std::size_t levelCount = (std::max)(m_levelIDs.size(), std::size_t{1});
    m_extractions.resize(levelCount);
    const bool check = CheckEnabled();
    std::vector<bool> stale(levelCount, false);
    std::vector<bool> extract(levelCount, false);
    bool any = false;

    for(std::size_t level = 0; level < levelCount; ++level)
    {
        const LevelExtraction& cached = m_extractions[level];
        stale[level] = !cached.valid || cached.generation != m_generation || cached.revision != LevelRevision(level);
        extract[level] = stale[level] || check;
        any = any || extract[level];
    }

    std::vector<std::vector<ExtractedObject>> fresh(levelCount);

    if(any && !ExtractLevels(extract, fresh, error))
    {
        return false;
    }

    std::size_t total = 0;

    for(std::size_t level = 0; level < levelCount; ++level)
    {
        LevelExtraction& cached = m_extractions[level];

        if(stale[level])
        {
            cached = LevelExtraction{true, m_generation, LevelRevision(level), std::move(fresh[level])};
            CountExtraction(level, false);
        }
        else
        {
            CountExtraction(level, true);

            // The guard: an unchanged revision must mean an unchanged level.
            if(check)
            {
                const auto& now = fresh[level];
                bool same = now.size() == cached.objects.size();

                for(std::size_t index = 0; same && index < now.size(); ++index)
                {
                    same = now[index].orderKey == cached.objects[index].orderKey &&
                        SceneObjectDocumentsEqual(now[index].object, cached.objects[index].object);
                }

                if(!same)
                {
                    ReportMismatch("extraction cache", "level " + std::to_string(level) + " changed without a new revision");
                    cached = LevelExtraction{true, m_generation, LevelRevision(level), std::move(fresh[level])};
                }
            }
        }

        total += cached.objects.size();
    }

    // Merged by document order key (the levels' entities may interleave in a World's document order).
    std::vector<std::size_t> next(levelCount, 0);
    std::vector<SceneObjectDocument> merged;
    merged.reserve(total);

    while(merged.size() < total)
    {
        std::size_t best = levelCount;

        for(std::size_t level = 0; level < levelCount; ++level)
        {
            const auto& list = m_extractions[level].objects;

            if(next[level] < list.size() && (best == levelCount ||
                list[next[level]].orderKey < m_extractions[best].objects[next[best]].orderKey))
            {
                best = level;
            }
        }

        merged.push_back(m_extractions[best].objects[next[best]++].object);
    }

    objects = std::move(merged);
    return true;
}

bool SceneEcsShadow::ExtractLevels(const std::vector<bool>& levels, std::vector<std::vector<ExtractedObject>>& extracted,
    std::string& error) const
{
    const Ecs::Registry& registry = *m_registry;
    std::vector<std::vector<std::pair<std::uint64_t, Ecs::Entity>>> keyed(levels.size());
    m_registry->Each<SceneEcs::DocumentOrder>([&](Ecs::Entity entity, const SceneEcs::DocumentOrder& order)
    {
        const SceneEcs::LevelOwner* owner = registry.TryGet<SceneEcs::LevelOwner>(entity);

        if(owner != nullptr && owner->levelIndex < levels.size() && levels[owner->levelIndex] &&
            !registry.Has<SceneEcs::RuntimeEntity>(entity))
        {
            keyed[owner->levelIndex].emplace_back(order.key, entity);
        }
    });

    for(std::size_t level = 0; level < levels.size(); ++level)
    {
        auto& entities = keyed[level];
        std::sort(entities.begin(), entities.end(), [](const auto& left, const auto& right) { return left.first < right.first; });
        auto& out = extracted[level];
        out.clear();
        out.reserve(entities.size());

        for(const auto& [orderKey, entity] : entities)
        {
            ExtractedObject& item = out.emplace_back();
            item.orderKey = orderKey;

            if(!ExtractObject(entity, item.object, error))
            {
                return false;
            }
        }
    }

    return true;
}

bool SceneEcsShadow::ExtractObject(Ecs::Entity entity, SceneObjectDocument& object, std::string& error) const
{
    // The components this function extracts itself (they are object fields, not component blocks).
    static constexpr std::string_view ObjectFields[] = {"entity_guid", "name", "level_owner", "parent", "local_transform",
        "mesh_renderer"};
    const Ecs::Registry& registry = *m_registry;

    {
        const SceneEcs::EntityGuid* guid = registry.TryGet<SceneEcs::EntityGuid>(entity);
        const SceneEcs::LevelOwner* owner = registry.TryGet<SceneEcs::LevelOwner>(entity);
        const SceneEcs::Name* name = registry.TryGet<SceneEcs::Name>(entity);
        const SceneEcs::LocalTransform* transform = registry.TryGet<SceneEcs::LocalTransform>(entity);

        if(guid == nullptr || owner == nullptr || name == nullptr || transform == nullptr)
        {
            error = "entity " + std::to_string(entity.index) + " lacks its identity, name or transform";
            return false;
        }

        object.id = RuntimeID(owner->levelIndex, guid->id);
        object.name = name->value;
        object.transform = transform->value;

        if(const SceneEcs::MeshRenderer* renderer = registry.TryGet<SceneEcs::MeshRenderer>(entity))
        {
            object.meshReference = renderer->meshReference;
            object.materialReference = renderer->materialReference;
            object.materialSlotBindings.insert(renderer->materialSlotBindings.begin(), renderer->materialSlotBindings.end());
        }

        if(!Ecs::CopyPersistentComponents(registry, SceneEcs::Descriptors(), entity, ObjectFields,
            [&](const Ecs::ComponentDescriptor& descriptor) -> void*
            {
                const SceneEcs::DocumentComponentSlot* slot = SceneEcs::FindDocumentComponentSlot(descriptor.key);
                return slot != nullptr ? slot->emplace(object) : nullptr;
            }, error))
        {
            error = Describe(object) + ": " + error;
            return false;
        }

        if(const SceneEcs::Parent* parent = registry.TryGet<SceneEcs::Parent>(entity))
        {
            const SceneEcs::EntityGuid* parentGuid = registry.IsAlive(parent->entity) ?
                registry.TryGet<SceneEcs::EntityGuid>(parent->entity) : nullptr;
            const SceneEcs::LevelOwner* parentOwner = parentGuid ? registry.TryGet<SceneEcs::LevelOwner>(parent->entity) : nullptr;

            if(parentOwner == nullptr)
            {
                error = Describe(object) + ": its parent is not an authored entity";
                return false;
            }

            object.parentID = RuntimeID(parentOwner->levelIndex, parentGuid->id);
            object.parentIsLevelNode = parent->levelNode;
        }
    }

    return true;
}

Ecs::Entity SceneEcsShadow::FindEntityOrSpawned(std::string_view runtimeID) const
{
    ObjectKey key;
    std::string error;
    return Locate(runtimeID, key, error) ? FindLevelEntity(key.levelIndex, key.guid) : Ecs::NullEntity;
}

Ecs::Entity SceneEcsShadow::FindLevelEntity(std::size_t levelIndex, const std::string& guid) const
{
    if(guid.empty())
    {
        return Ecs::NullEntity;
    }

    if(levelIndex < m_entitiesByGuid.size())
    {
        const auto found = m_entitiesByGuid[levelIndex].find(guid);

        if(found != m_entitiesByGuid[levelIndex].end() && m_registry->IsAlive(found->second))
        {
            return found->second;
        }
    }

    if(levelIndex < m_runtimeByGuid.size())
    {
        const auto found = m_runtimeByGuid[levelIndex].find(guid);

        if(found != m_runtimeByGuid[levelIndex].end() && m_registry->IsAlive(found->second))
        {
            return found->second;
        }
    }

    return Ecs::NullEntity;
}

void SceneEcsShadow::StageComponent(Ecs::EditTransaction& transaction, Ecs::Entity entity,
    const SceneEcs::ComponentValue& value) const
{
    std::visit(
        [&](const auto& component)
        {
            using Component = typename std::remove_cvref_t<decltype(component)>::value_type;

            if constexpr(std::is_same_v<Component, AcousticSettings>)
            {
                StageValue<SceneEcs::Acoustics>(transaction, entity, component.has_value(),
                    [&] { return SceneEcs::Acoustics{std::make_shared<const AcousticSettings>(*component)}; }, *m_registry);
            }
            else
            {
                StageValue<Component>(transaction, entity, component.has_value(), [&] { return *component; }, *m_registry);
            }
        },
        value);
}

bool SceneEcsShadow::PrepareEdit(Ecs::EditTransaction& transaction)
{
    return transaction.Prepare(*m_registry);
}

bool SceneEcsShadow::CommitEdit(Ecs::EditTransaction& transaction) noexcept
{
    if(!transaction.Commit(*m_registry))
    {
        return false;
    }

    try
    {
        ConsumeChanges();
    }
    catch(...)
    {
        // Marking is bookkeeping; a level left unmarked is still compared when its dirty state is next confirmed.
        m_changedLevels.assign(m_changedLevels.size(), true);
    }

    return true;
}

void SceneEcsShadow::AdoptStamp(const Stamp& stamp) noexcept
{
    m_stamp = stamp;
}

bool SceneEcsShadow::CheckObject(const SceneDocument& document, std::size_t objectIndex, std::string& error) const
{
    g_checks.fetch_add(1, std::memory_order_relaxed);
    std::size_t mapped = 0;

    for(const auto& entities : m_entitiesByGuid)
    {
        mapped += entities.size();
    }

    // The cheap whole-registry part: one entity per document object, each reachable by its level and id.
    if(AuthoredCount() != document.objects.size() || mapped != document.objects.size())
    {
        error = "the registry holds " + std::to_string(AuthoredCount()) + " authored entities (" + std::to_string(mapped) +
            " mapped) for " + std::to_string(document.objects.size()) + " document objects";
        return false;
    }

    const SceneObjectDocument& object = document.objects[objectIndex];
    const Ecs::Entity entity = FindEntity(object.id);

    if(!m_registry->IsAlive(entity))
    {
        error = Describe(object) + " has no entity";
        return false;
    }

    return CompareObject(object, entity, error);
}

void SceneEcsShadow::RemoveObjects(std::span<const std::string> runtimeIDs, const Stamp& stamp)
{
    ObjectKey key;
    std::string error;

    for(const std::string& id : runtimeIDs)
    {
        if(!Locate(id, key, error) || key.levelIndex >= m_entitiesByGuid.size())
        {
            continue;
        }

        auto& entities = m_entitiesByGuid[key.levelIndex];
        const auto found = entities.find(key.guid);

        if(found == entities.end())
        {
            continue;
        }

        MarkLevelChanged(key.levelIndex);
        m_registry->Destroy(found->second);
        entities.erase(found);
    }

    ConsumeChanges();
    m_stamp = stamp;
}

void SceneEcsShadow::InsertObjects(std::span<const SceneStructureDelta::PlacedObject> placed, const Stamp& stamp,
    const SharedIdList* existingIDs)
{
#ifndef NDEBUG
    CheckOwnerThread("InsertObjects");
#endif
    try
    {
        Ecs::Registry& registry = *m_registry;
        // The entities before the insertion, in document order: final position p of the i-th placed object has the existing
        // entities existing[0, p - i) before it.
        // The ids the caller knows to be in that order save the sort of every entity.
        const std::size_t existingCount = AuthoredCount();
        const bool named = existingIDs != nullptr && existingIDs->size() == existingCount;
        std::vector<Ecs::Entity> ordered = named ? std::vector<Ecs::Entity>{} : EntitiesInDocumentOrder();
        const auto existing = [&](std::size_t position)
        {
            return named ? FindEntity((*existingIDs)[position]) : ordered[position];
        };
        const std::size_t finalCount = existingCount + placed.size();

        for(std::size_t index = 0; index < placed.size(); ++index)
        {
            // ECS phase 7 (7g-3): parented objects too (their parents exist or arrive with them). ECS phase 9 (9d-3): a whole
            // composite level's Local roots arrive with their level node (the marker mirrors as the whole mirror gives it).
            if(placed[index].index >= finalCount || (index > 0 && placed[index].index <= placed[index - 1].index) ||
                (placed[index].object.parentIsLevelNode && m_levelIDs.empty()))
            {
                Reset();
                return;
            }
        }

        const auto keyOf = [&](Ecs::Entity entity) -> std::uint64_t
        {
            const SceneEcs::DocumentOrder* order = registry.TryGet<SceneEcs::DocumentOrder>(entity);
            return order != nullptr ? order->key : 0;
        };
        bool renumber = false;
        std::vector<Ecs::Entity> created;
        created.reserve(placed.size());

        for(std::size_t index = 0; index < placed.size(); ++index)
        {
            // The nearest existing (or already inserted) object before it, and the nearest existing one after it.
            const std::size_t position = placed[index].index;
            const std::size_t existingBefore = position - index;
            std::uint64_t previous = 0;

            if(position > 0)
            {
                previous = index > 0 && placed[index - 1].index == position - 1 ? keyOf(created.back()) :
                    keyOf(existing(existingBefore - 1));
            }

            ObjectKey objectKey;
            std::string keyError;
            const std::uint64_t next = NextOrderKey(previous, Locate(placed[index].object.id, objectKey, keyError) ?
                objectKey.levelIndex : 0);
            const std::uint64_t following = existingBefore < existingCount ? keyOf(existing(existingBefore)) :
                next + DocumentOrderGap;
            const bool gap = following > previous + 1;
            const std::uint64_t orderKey = next < following ? next : gap ? previous + (following - previous) / 2 : previous + 1;
            renumber = renumber || !gap;
            created.push_back(CreateRootEntity(placed[index].object, orderKey));
            m_lastOrderKey = (std::max)(m_lastOrderKey, orderKey);
        }

        // Parents, once every new entity exists.
        for(const SceneStructureDelta::PlacedObject& arriving : placed)
        {
            const SceneObjectDocument& object = arriving.object;

            if(object.parentID.empty())
            {
                continue;
            }

            const Ecs::Entity parent = FindEntity(object.parentID);

            if(parent == Ecs::NullEntity)
            {
                Reset();
                return;
            }

            registry.Add(FindEntity(object.id), SceneEcs::Parent{parent, object.parentIsLevelNode});
        }

        if(renumber)
        {
            // The final order: the existing entities with the created ones merged in at their positions.
            std::uint64_t orderKey = 0;

            if(named)
            {
                for(const std::string& id : *existingIDs)
                {
                    ordered.push_back(FindEntity(id));
                }
            }

            std::size_t next = 0;
            std::size_t kept = 0;

            for(std::size_t position = 0; position < finalCount; ++position)
            {
                const bool isNew = next < placed.size() && placed[next].index == position;
                const Ecs::Entity entity = isNew ? created[next++] : ordered[kept++];
                orderKey = NextOrderKey(orderKey, registry.Get<SceneEcs::LevelOwner>(entity).levelIndex);
                registry.Replace(entity, SceneEcs::DocumentOrder{orderKey});
            }

            m_lastOrderKey = orderKey;
        }

        ConsumeChanges();
        m_stamp = stamp;
    }
    catch(...)
    {
        Reset();
    }
}

Ecs::Entity SceneEcsShadow::CreateRootEntity(const SceneObjectDocument& object, std::uint64_t orderKey)
{
    ObjectKey key;
    std::string error;

    if(!Locate(object.id, key, error))
    {
        throw std::runtime_error(error);
    }

    Ecs::Registry& registry = *m_registry;
    m_entitiesByGuid.resize((std::max)(m_entitiesByGuid.size(), static_cast<std::size_t>(key.levelIndex) + 1));
    const Ecs::Entity entity = registry.Create();
    registry.Add(entity, SceneEcs::EntityGuid{key.guid});
    registry.Add(entity, SceneEcs::LevelOwner{key.levelIndex});
    registry.Add(entity, SceneEcs::Name{object.name});
    registry.Add(entity, SceneEcs::LocalTransform{LiveTransform(object)});
    registry.Add(entity, SceneEcs::DocumentOrder{orderKey});

    if(HasMeshRenderer(object))
    {
        registry.Add(entity, MakeMeshRenderer(object));
    }

    MirrorOptional(registry, entity, object.physics);
    MirrorOptional(registry, entity, object.triggerCollider);
    MirrorOptional(registry, entity, object.characterController);
    MirrorOptional(registry, entity, object.camera);
    MirrorOptional(registry, entity, object.light);
    MirrorOptional(registry, entity, object.script);
    MirrorOptional(registry, entity, object.audioSource);
    MirrorOptional(registry, entity, object.audioListener);
    MirrorAcoustics(registry, entity, object.acoustics);
    MirrorOptional(registry, entity, object.probeVolume);
    MirrorOptional(registry, entity, object.voxel);
    MirrorOptional(registry, entity, object.airMotor);
    MirrorOptional(registry, entity, object.mistEmitter);
    MirrorOptional(registry, entity, object.threadSet);
    MirrorOptional(registry, entity, object.streamingSource);
    MirrorOptional(registry, entity, object.streamingCrossing);
    MirrorOptional(registry, entity, object.saveState);
    MirrorOptional(registry, entity, object.decal);
    MirrorOptional(registry, entity, object.postVolume);
    MirrorOptional(registry, entity, object.renderOptions);
    MirrorOptional(registry, entity, object.matterVolume);
    MirrorOptional(registry, entity, object.matterEmitter);
    MirrorOptional(registry, entity, object.surfaceUV);
    MirrorOptional(registry, entity, object.matterSurface);
    m_entitiesByGuid[key.levelIndex].emplace(key.guid, entity);

    if(entity.index >= m_seenPass.size())
    {
        m_seenPass.resize(static_cast<std::size_t>(entity.index) + 1, 0);
    }

    m_seenPass[entity.index] = m_pass;
    MarkLevelChanged(key.levelIndex);
    return entity;
}

void SceneEcsShadow::AddObject(const SceneObjectDocument& object, const Stamp& stamp)
{
    ObjectKey key;
    std::string error;

    if(!Locate(object.id, key, error) || !object.parentID.empty())
    {
        Reset();
        return;
    }

    Ecs::Registry& registry = *m_registry;
    m_entitiesByGuid.resize((std::max)(m_entitiesByGuid.size(), static_cast<std::size_t>(key.levelIndex) + 1));
    const Ecs::Entity entity = registry.Create();
    registry.Add(entity, SceneEcs::EntityGuid{key.guid});
    registry.Add(entity, SceneEcs::LevelOwner{key.levelIndex});
    registry.Add(entity, SceneEcs::Name{object.name});
    registry.Add(entity, SceneEcs::LocalTransform{LiveTransform(object)});
    m_lastOrderKey += DocumentOrderGap;
    registry.Add(entity, SceneEcs::DocumentOrder{m_lastOrderKey});

    if(HasMeshRenderer(object))
    {
        registry.Add(entity, MakeMeshRenderer(object));
    }

    MirrorOptional(registry, entity, object.physics);
    MirrorOptional(registry, entity, object.triggerCollider);
    MirrorOptional(registry, entity, object.characterController);
    MirrorOptional(registry, entity, object.camera);
    MirrorOptional(registry, entity, object.light);
    MirrorOptional(registry, entity, object.script);
    MirrorOptional(registry, entity, object.audioSource);
    MirrorOptional(registry, entity, object.audioListener);
    MirrorAcoustics(registry, entity, object.acoustics);
    MirrorOptional(registry, entity, object.probeVolume);
    MirrorOptional(registry, entity, object.voxel);
    MirrorOptional(registry, entity, object.airMotor);
    MirrorOptional(registry, entity, object.mistEmitter);
    MirrorOptional(registry, entity, object.threadSet);
    MirrorOptional(registry, entity, object.streamingSource);
    MirrorOptional(registry, entity, object.streamingCrossing);
    MirrorOptional(registry, entity, object.saveState);
    MirrorOptional(registry, entity, object.decal);
    MirrorOptional(registry, entity, object.postVolume);
    MirrorOptional(registry, entity, object.renderOptions);
    MirrorOptional(registry, entity, object.matterVolume);
    MirrorOptional(registry, entity, object.matterEmitter);
    MirrorOptional(registry, entity, object.surfaceUV);
    MirrorOptional(registry, entity, object.matterSurface);
    m_entitiesByGuid[key.levelIndex].emplace(key.guid, entity);

    if(entity.index >= m_seenPass.size())
    {
        m_seenPass.resize(static_cast<std::size_t>(entity.index) + 1, 0);
    }

    m_seenPass[entity.index] = m_pass;
    MarkLevelChanged(key.levelIndex);
    ConsumeChanges();
    m_stamp = stamp;
}

void SceneEcsShadow::ReportEditMismatch(std::string_view operation, std::string_view detail)
{
    ReportMismatch(operation, detail);
}

void SceneEcsShadow::ReportMismatch(std::string_view operation, std::string_view detail)
{
    g_mismatches.fetch_add(1, std::memory_order_relaxed);
    ++m_reportedMismatches;

    if(m_reportedMismatches > MaximumReportedMismatches)
    {
        return;
    }

    Log::Error("ECS shadow mismatch after " + std::string(operation) + ": " + std::string(detail));
}

void SceneEcsShadow::Reset()
{
    ++m_generation;
    m_registry = std::make_unique<Ecs::Registry>();
    m_runtimeEntities.clear();
    m_runtimeByGuid.clear();
    m_levelSettings.clear();
    m_extractions.clear();
    m_entitiesByGuid.clear();
    m_changedLevels.clear();
    m_seenPass.clear();
    m_hasMirrored = false;
}
