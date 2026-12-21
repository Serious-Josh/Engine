#pragma once

// ECS phase 2: the Debug-only shadow registry of one FileSceneRuntime.
//
// The authored SceneDocument stays the source of truth and nothing reads the registry yet. After each mirror point (the end
// of every runtime operation that may change the document) the shadow brings its Ecs::Registry up to date with the document
// and, unless disabled, compares the whole registry with the document; the first difference is logged as an
// "ECS shadow mismatch" error and counted.
//
// Mirroring is a keyed resync: entities are found through a per-level id -> handle map, created and destroyed as objects
// appear and disappear, and only components whose values differ are replaced, so handles stay stable across edits within one
// runtime. The check builds its own index from the registry's EntityGuid/LevelOwner components rather than reusing that map.
//
// ECS phase 4: compiled in every build. The registry is authoritative for component edits (FileSceneRuntime::
// EditObjectComponents writes it and patches the document object in the same commit); the comparison runs in Debug only.
//
// Switch, read once per process: ENGINE_ECS_SHADOW_CHECK=0 skips the comparison in Debug (=1 turns it on in Release). The
// registry itself is always kept: since phase 4 component edits go through it (ENGINE_ECS_SHADOW is gone).

#include <thread>
#include "Ecs/Registry.h"
#include "Scene/SceneComponentEdit.h"
#include "Scene/SceneDocument.h"
#include "Scene/SceneEcsComponents.h"
#include "Scene/SceneStructureDelta.h"
#include "Scene/SharedIdList.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Ecs
{
    class EditTransaction;
}

class SceneEcsShadow
{
    public:
    // Identifies the document state a mirror saw; the same fingerprint FileSceneRuntime uses for its validated index.
    struct Stamp
    {
        const void* document = nullptr;
        const void* objects = nullptr;
        std::size_t objectCount = 0;
        std::uint64_t editRevision = 0;

        bool operator==(const Stamp&) const = default;
    };

    struct Statistics
    {
        std::uint64_t mirrors = 0;
        std::uint64_t checks = 0;
        std::uint64_t mismatches = 0;
    };

    static bool CheckEnabled();
    // ECS phase 7: a reader answered from the document because the registry was not current (activation transients until
    // phase 8 retires the document). Counted (in the exit summary) and logged once per reader.
    static void CountDocumentFallback(std::string_view reader) noexcept;
    // Process-wide totals over every shadow.
    static Statistics GlobalStatistics();
    // A mirror that threw: counted and logged as a mismatch. Never throws.
    static void ReportFailure(std::string_view operation, std::string_view detail) noexcept;
    // ECS phase 6 (6c): a reader answered from the registry instead of the document (counted in the exit summary).
    static void CountRegistryRead() noexcept;
    // ECS phase 8 (8k-3d): a scene document's objects released, restored for a whole-scene operation, kept (the registry did not
    // reproduce them), or an operation refused on a released document whose registry was not current; in the exit summary.
    enum class DocumentEvent { Released, Restored, Deferred, StaleRefusal };
    static void CountDocumentEvent(DocumentEvent event) noexcept;
    // ECS phase 8 (8g): one level extracted again (or served from its cache), counted per level index for the exit summary.
    static void CountExtraction(std::size_t level, bool cached) noexcept;

    struct ExtractionCounts
    {
        std::vector<std::uint64_t> extractions;
        std::vector<std::uint64_t> cacheHits;
    };

    static ExtractionCounts GlobalExtractionCounts();

    // A composite World's level asset ids: the World first, then CompositeWorld::levels in order. Empty for a standalone scene.
    // ECS phase 9 (9d-2): a list that only appends to the current one keeps the registry (existing levels keep their indices);
    // any other change starts the mirror over.
    void SetLevels(std::vector<std::string> levelIDs);
    // ECS phase 9 (9d-2): one more level at the end (its index), without Reset: existing levels, their entities and handles and the
    // registry generation are kept. Its entities come with the next mirror or InsertObjects.
    std::size_t AddLevel(std::string levelID);
    // ECS phase 9 (9d-2): the level's authored entities destroyed (when the caller has not removed them already), its GUID table
    // and extraction cache cleared and its revision advanced; its id and index stay (an unloaded level row). Runtime entities of
    // the level are the caller's to end first (none outside Play). Without Reset, as AddLevel.
    void RemoveLevel(std::size_t levelIndex);
    // The level's authored entity count (its GUID table).
    std::size_t LevelEntityCount(std::size_t levelIndex) const noexcept
    {
        return levelIndex < m_entitiesByGuid.size() ? m_entitiesByGuid[levelIndex].size() : 0;
    }

    const std::vector<std::string>& Levels() const noexcept
    {
        return m_levelIDs;
    }

    bool IsCurrent(const Stamp& stamp) const noexcept
    {
        return m_hasMirrored && m_stamp == stamp;
    }

    // Brings the registry up to date with `document`, then checks it. `operation` names the mirror point in messages.
    void Mirror(const SceneDocument& document, const Stamp& stamp, std::string_view operation);

    // The document changed without passing a mirror point (found when the next operation starts).
    void ReportUnmirroredChange(std::string_view operation);

    const Ecs::Registry& Registry() const noexcept
    {
        return *m_registry;
    }

    // ECS phase 5: the transform system's own components (Children, WorldTransform, ...) live in this registry too; the mirror
    // leaves them alone. Generation() changes whenever the registry is rebuilt from scratch (its entities are then new).
    Ecs::Registry& MutableRegistry() noexcept
    {
#ifndef NDEBUG
        CheckOwnerThread("MutableRegistry");
#endif
        return *m_registry;
    }

#ifndef NDEBUG
    // ECS phase 9 (9d-4): the registry and its levels change on the thread that created the shadow only (staged loads stage into
    // plain buffers on workers; the owner thread commits). A mutator called elsewhere is reported (Debug).
    void CheckOwnerThread(std::string_view operation) const noexcept;
#endif

    // T-15: a shadow built by a worker (a staged scene's open) is handed to the thread that calls this, once the worker has
    // finished with it.
    void AdoptOwnerThread() noexcept
    {
#ifndef NDEBUG
        m_ownerThread = std::this_thread::get_id();
#endif
    }

    std::uint64_t Generation() const noexcept
    {
        return m_generation;
    }

    // The live local transform of a document object (the scene's render object), or null to use the document's. LocalTransform
    // mirrors and compares the live value: Editor transform edits move the scene first and reach the document when captured.
    using LiveTransforms = std::function<const Transform*(const SceneObjectDocument& object)>;

    void SetLiveTransforms(LiveTransforms live)
    {
        m_live = std::move(live);
    }

    // ECS phase 4 component edits (FileSceneRuntime::EditObjectComponents), on a registry that is current:
    // the entity of the document object `runtimeID` (NullEntity when none mirrors it);
    Ecs::Entity FindEntity(std::string_view runtimeID) const;
    // the document object id an entity mirrors;
    std::string EntityRuntimeID(Ecs::Entity entity) const;
    // FindEntity, and the entities spawned during Play.
    Ecs::Entity FindEntityOrSpawned(std::string_view runtimeID) const;
    // stages the Add, Replace or Remove that makes `entity`'s component of the value's kind equal the value (nothing when it
    // is absent and stays absent); may allocate, changes nothing;
    void StageComponent(Ecs::EditTransaction& transaction, Ecs::Entity entity, const SceneEcs::ComponentValue& value) const;
    // Prepare (may allocate, changes nothing) and the noexcept Commit of the staged edit;
    bool PrepareEdit(Ecs::EditTransaction& transaction);
    bool CommitEdit(Ecs::EditTransaction& transaction) noexcept;
    // after the document object was patched in the same commit: the stamp of the patched document, so the next mirror point
    // sees the registry current and resyncs nothing.
    void AdoptStamp(const Stamp& stamp) noexcept;
    // The Debug check after an edit: the registry holds one mapped entity per document object, and the entity of
    // document.objects[objectIndex] equals that object in every component.
    bool CheckObject(const SceneDocument& document, std::size_t objectIndex, std::string& error) const;
    void ReportEditMismatch(std::string_view operation, std::string_view detail);
    // ECS phase 6 (6b): destroys the entities of deleted document objects, then adopts the document's new stamp.
    void RemoveObjects(std::span<const std::string> runtimeIDs, const Stamp& stamp);
    // ... and creates the entity of a new root document object (standalone scenes), then adopts the new stamp.
    void AddObject(const SceneObjectDocument& object, const Stamp& stamp);
    // ECS phase 6 (6f): creates the entities of new objects at their positions of the document after the insertion (ascending
    // positions), each with a DocumentOrder key between its neighbours' (all keys renumbered when no gap is left), then adopts the
    // new stamp. ECS phase 8 (8k-3d): the neighbours are the registry's entities in document order (no document is read).
    // `existingIDs`: the authored objects' ids in document order before the insertion, when the caller has them.
    void InsertObjects(std::span<const SceneStructureDelta::PlacedObject> placed, const Stamp& stamp,
        const SharedIdList* existingIDs = nullptr);
    // ECS phase 8 (incremental reorder): the entity's DocumentOrder key replaced (a reorder's moved entity, between its new
    // neighbours' keys); its level's revision advances.
    void SetDocumentOrder(Ecs::Entity entity, std::uint64_t key);

    // ECS phase 7 (7c): gameplay-only entities spawned during Play. A runtime entity has RuntimeEntity{guid}, LevelOwner and Name
    // (and whatever its owner adds), mirrors no document object and survives mirrors; Reset drops it with every other entity (the
    // owner sees Generation change). Its id (EntityRuntimeID) is RuntimeID(levelIndex, guid).
    Ecs::Entity CreateRuntimeEntity(std::uint32_t levelIndex, std::string guid, std::string name);
    void DestroyRuntimeEntity(Ecs::Entity entity) noexcept;
    bool IsRuntimeEntity(Ecs::Entity entity) const noexcept
    {
        return m_registry->IsAlive(entity) && m_runtimeEntities.contains(entity.index);
    }

    std::size_t RuntimeEntityCount() const noexcept
    {
        return m_runtimeEntities.size();
    }

    // ECS phase 8 (8d, 19.7): the live entity of level `levelIndex` with GUID `guid` (an authored entity's EntityGuid, a runtime
    // entity's RuntimeEntity guid), or NullEntity. A lookup only: it never loads or mirrors anything.
    Ecs::Entity FindLevelEntity(std::size_t levelIndex, const std::string& guid) const;

    // ECS phase 8 (8f): level `level`'s settings (level 0: the mirrored document's scene-level settings), or null before the first
    // mirror.
    const SceneEcs::LevelSettings* GetLevelSettings(std::size_t level) const noexcept
    {
        return level < m_levelSettings.size() && m_levelSettings[level].header ? &m_levelSettings[level] : nullptr;
    }

    // 8g-3: the registry side of a topology edit (a hierarchy edit or a reorder), written before the document is patched: for
    // `objects`, the edit's whole result in its new order, each entity's Parent and LocalTransform become the object's, and the
    // DocumentOrder keys follow the new order (an entity keeps its key while it still comes after the previous one). Every other
    // component is untouched. False (error set, nothing consistent to adopt: the caller lets the next mirror rebuild) for an object
    // the registry does not hold. The caller then patches the document and adopts its stamp.
    bool ApplyTopology(std::span<const SceneObjectDocument> objects, std::string& error);

    // 8g-2: a level's settings replaced by an edit (a new immutable header): the level takes a new revision and counts as changed.
    void ReplaceLevelSettings(std::size_t level, std::shared_ptr<const SceneDocument> header);

    // 8f: every authored entity as the document object it mirrors, in document order: identity, name, local transform, mesh
    // renderer and parent here, every other Authored component through its descriptor (Ecs::CopyPersistentComponents into the
    // object's field of that key). False (error set) for an entity that cannot be expressed as a document object.
    // 8g: per level, from a cache keyed by the level's change revision (pending writes are consumed first, so every registry write
    // since the last extraction has bumped its level); only the levels whose revision moved are extracted again (counted per level
    // in the exit summary), and the levels' objects are merged by DocumentOrder key. Debug (check on): every cached level is also
    // extracted fresh and must equal its cache.
    bool ExtractObjects(std::vector<SceneObjectDocument>& objects, std::string& error);

    // 8k-3a: one authored entity as the document object it mirrors (ExtractObjects' per-entity part).
    bool ExtractEntity(Ecs::Entity entity, SceneObjectDocument& object, std::string& error) const
    {
        return ExtractObject(entity, object, error);
    }

    // 8g: the level's change revision: a new value whenever a write that changes what the level saves was consumed (0: never).
    std::uint64_t LevelRevision(std::size_t level) const noexcept;

    // The id an entity of this level with this guid has (a document object's runtime id; a runtime entity's physics id).
    std::string LevelObjectID(std::uint32_t levelIndex, std::string_view guid) const
    {
        return RuntimeID(levelIndex, guid);
    }

    // The entities that mirror document objects: every alive entity but the runtime ones.
    std::size_t AuthoredCount() const noexcept
    {
        return m_registry->AliveCount() - m_runtimeEntities.size();
    }

    // ECS phase 6 (6c): the registry's entities in document order (by their DocumentOrder keys); on a current registry this is
    // the document's object order.
    std::vector<Ecs::Entity> EntitiesInDocumentOrder() const;
    // One level's authored entities in document order.
    std::vector<Ecs::Entity> LevelEntitiesInDocumentOrder(std::size_t levelIndex) const;

    // A level's authored entities by GUID, in no order.
    const std::unordered_map<std::string, Ecs::Entity>& LevelEntities(std::size_t levelIndex) const noexcept
    {
        static const std::unordered_map<std::string, Ecs::Entity> none;
        return levelIndex < m_entitiesByGuid.size() ? m_entitiesByGuid[levelIndex] : none;
    }

    // ECS phase 8 (8k-3a): the largest DocumentOrder key held (the last authored entity in document order).
    std::uint64_t LastOrderKey() const noexcept
    {
        return m_lastOrderKey;
    }

    // The gap between consecutive DocumentOrder keys when they are assigned.
    static constexpr std::uint64_t DocumentOrderGap = std::uint64_t{1} << 20;

    // The next key after `previous` for an entity of this level. Each level's keys start at their own block, so a level that
    // loads between two others finds room there and no other entity is renumbered.
    static constexpr std::uint64_t NextOrderKey(std::uint64_t previous, std::uint32_t levelIndex) noexcept
    {
        const std::uint64_t next = previous + DocumentOrderGap;
        const std::uint64_t block = static_cast<std::uint64_t>(levelIndex & 0xFFFFFu) << 43;
        return next > block ? next : block;
    }

    // Per level (the World first, as SetLevels; one level for a standalone scene): whether any of its entities changed (a
    // component, a name, a parent, a transform as stored, a creation or deletion), or, for level 0, the document's own settings,
    // since the level was last cleared. A level never marked holds exactly what it held when cleared; a marked one may still
    // equal its saved document (an edit and its undo). Starts all marked.
    const std::vector<bool>& ChangedLevels() const noexcept
    {
        return m_changedLevels;
    }

    // Also gives the level a new change revision (8g).
    void MarkLevelChanged(std::size_t level) noexcept;
    void ClearChangedLevel(std::size_t level) noexcept;

    // 8k-3d: public for the release check's log detail.
    bool CompareObject(const SceneObjectDocument& object, Ecs::Entity entity, std::string& error) const;
    private:
    struct ObjectKey
    {
        std::uint32_t levelIndex = 0;
        std::string guid;
    };

    // Where a document object id lives: its level and its id inside that level. False for an id no level owns.
    bool Locate(std::string_view runtimeID, ObjectKey& key, std::string& error) const;
    // The document id an entity with this level and guid mirrors.
    std::string RuntimeID(std::uint32_t levelIndex, std::string_view guid) const;

    bool Update(const SceneDocument& document, std::string& error);
    bool Compare(const SceneDocument& document, std::string& error) const;
    void ReportMismatch(std::string_view operation, std::string_view detail);
    // Marks the levels the registry's change sets name, then clears the change sets (EndFrame). True when any entity changed.
    bool ConsumeChanges();
    void Reset();

    // Owned through a pointer so Reset can drop every entity at once.
    std::unique_ptr<Ecs::Registry> m_registry = std::make_unique<Ecs::Registry>();
    std::vector<std::string> m_levelIDs;
    // Level id -> its place in m_levelIDs (every id lookup starts with its level).
    struct LevelIDHash
    {
        using is_transparent = void;
        std::size_t operator()(std::string_view id) const noexcept
        {
            return std::hash<std::string_view>{}(id);
        }
    };
    std::unordered_map<std::string, std::uint32_t, LevelIDHash, std::equal_to<>> m_levelIndexes;
    // Per level: entity guid -> handle.
    std::vector<std::unordered_map<std::string, Ecs::Entity>> m_entitiesByGuid;
#ifndef NDEBUG
    std::thread::id m_ownerThread = std::this_thread::get_id();
#endif
    // Per entity index: the mirror pass that last saw it (stale entities are destroyed).
    std::vector<std::uint64_t> m_seenPass;
    std::uint64_t m_pass = 0;
    std::vector<bool> m_changedLevels;
    std::uint64_t m_generation = 0;
    // 7c: the entity indices of the alive runtime entities.
    std::unordered_set<std::uint32_t> m_runtimeEntities;
    // 8g: per level, its change revision (from one clock) and its extraction cache.
    struct ExtractedObject
    {
        std::uint64_t orderKey = 0;
        SceneObjectDocument object;
    };

    struct LevelExtraction
    {
        bool valid = false;
        std::uint64_t generation = 0;
        std::uint64_t revision = 0;
        std::vector<ExtractedObject> objects;
    };

    void BumpLevelRevision(std::size_t level) noexcept;
    bool ExtractObject(Ecs::Entity entity, SceneObjectDocument& object, std::string& error) const;
    // Fresh extraction of the levels marked in `levels`, each in document order.
    bool ExtractLevels(const std::vector<bool>& levels, std::vector<std::vector<ExtractedObject>>& extracted, std::string& error) const;

    std::vector<std::uint64_t> m_levelRevisions;
    std::uint64_t m_revisionClock = 0;
    std::vector<LevelExtraction> m_extractions;
    // 8f: per level, its settings (one level today: the mirrored document's).
    std::vector<SceneEcs::LevelSettings> m_levelSettings;
    // 8d: runtime entities by level and guid (authored entities are in m_entitiesByGuid).
    std::vector<std::unordered_map<std::string, Ecs::Entity>> m_runtimeByGuid;
    LiveTransforms m_live;

    const Transform& LiveTransform(const SceneObjectDocument& object) const
    {
        const Transform* live = m_live ? m_live(object) : nullptr;
        return live ? *live : object.transform;
    }
    bool m_lastUpdateChangedEntities = false;
    // 6f: one new root entity with its components and key (no stamp, no change consumption).
    Ecs::Entity CreateRootEntity(const SceneObjectDocument& object, std::uint64_t orderKey);
    // The largest DocumentOrder key held (a created object's key goes past it).
    std::uint64_t m_lastOrderKey = 0;
    Stamp m_stamp;
    bool m_hasMirrored = false;
    // One message per shadow per kind keeps a broken mirror from flooding the log; every mismatch is still counted.
    std::uint64_t m_reportedMismatches = 0;
};
