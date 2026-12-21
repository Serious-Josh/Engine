#include "Scene/SceneTransformSystem.h"

#include "Ecs/Registry.h"
#include "Scene/FileSceneRuntime.h"
#include "Scene/SceneEcsComponents.h"
#include "Scene/SceneEcsShadow.h"
#include "Scene/SceneHierarchyTransforms.h"

#include "Core/Log.h"

#include <algorithm>
#include <string>
#include <cstring>
#include <string_view>

namespace
{
    bool SameMatrix(const Matrix4& left, const Matrix4& right) noexcept
    {
        return std::memcmp(left.m, right.m, sizeof(left.m)) == 0;
    }

    bool SamePose(const std::optional<Physics::Pose>& left, const std::optional<Physics::Pose>& right) noexcept
    {
        if(left.has_value() != right.has_value())
        {
            return false;
        }

        return !left || std::memcmp(&*left, &*right, sizeof(Physics::Pose)) == 0;
    }

    template<typename Component>
    void Store(Ecs::Registry& registry, Ecs::Entity entity, Component value)
    {
        if(registry.Has<Component>(entity))
        {
            registry.Replace(entity, std::move(value));
        }
        else
        {
            registry.Add(entity, std::move(value));
        }
    }

    template<typename Component>
    void Erase(Ecs::Registry& registry, Ecs::Entity entity)
    {
        if(registry.Has<Component>(entity))
        {
            registry.Remove<Component>(entity);
        }
    }
}

template<typename Call>
auto SceneTransformSystem::WithoutHook(Scene& scene, Call&& call)
{
    scene.SetTransformHook(nullptr);
    m_lightingChangesKnown = false;
    m_wireframeChangesKnown = false;
    m_decalChangesKnown = false;

    struct Reattach
    {
        Scene& scene;
        SceneTransformHook* hook;

        ~Reattach()
        {
            scene.SetTransformHook(hook);
        }
    } reattach{scene, this};

    return call();
}

namespace
{
    // Which check made a full sync fail, once per structure revision (a failed state is remembered, so this is rare).
    void LogSyncFailure(const char* reason, std::uint64_t structureRevision)
    {
        static std::uint64_t logged = ~0ull;

        if(logged != structureRevision)
        {
            logged = structureRevision;
            Log::Warning(std::string("Transform system: sync with the scene failed (") + reason + ", structure revision " +
                std::to_string(structureRevision) + "); the scene's own transform path is used until the scene changes.");
        }
    }
}

bool SceneTransformSystem::Sync(Scene& scene) noexcept
{
    try
    {
        if(!m_runtime.EnsureEcsRegistryCurrent("transform system") || !m_runtime.m_ecsShadow)
        {
            m_synced.reset();
            return false;
        }

        SceneEcsShadow& shadow = *m_runtime.m_ecsShadow;
        Ecs::Registry& registry = shadow.MutableRegistry();
        const SyncKey key{&shadow, shadow.Generation(), scene.GetStructureRevision(), scene.GetHierarchyRevision(),
            m_runtime.m_objectMapping.structureRevision, shadow.AuthoredCount()};

        if(m_synced && *m_synced == key)
        {
            return true;
        }

        // A pass that failed for this exact state fails again: answer at once, so per-slot callers (the Hierarchy's icon
        // rebuild) stay linear while the scene is in a state the system does not cover.
        if(m_failed && *m_failed == key)
        {
            return false;
        }

        m_synced.reset();
        const auto fail = [&](const char* reason)
        {
            m_failed = key;
            LogSyncFailure(reason, key.structureRevision);
            return false;
        };
        const RenderSlotTable& objects = scene.m_slots;
        const auto& topology = scene.m_hierarchy;
        const bool hierarchy = scene.HasHierarchy();

        // One live slot per authored entity; deleted objects' slots have no entity. ECS phase 7 (7c): gameplay-only runtime
        // entities have no slot and are not counted. ECS phase 8 (8k-3a): the authored entities come from the registry.
        if(shadow.AuthoredCount() != scene.GetAuthoredSlotCount())
        {
            return fail("authored count differs from the scene's authored slot count");
        }

        // 1. Slots and entities.
        m_entityBySlot.assign(objects.size(), Ecs::NullEntity);
        std::vector<Ecs::Entity> authored;
        authored.reserve(shadow.AuthoredCount());
        registry.Each<SceneEcs::EntityGuid>([&](Ecs::Entity entity, const SceneEcs::EntityGuid&) { authored.push_back(entity); });

        for(const Ecs::Entity entity : authored)
        {
            const auto mapped = m_runtime.m_objectMapping.idToRuntimeIndex.find(shadow.EntityRuntimeID(entity));

            if(mapped == m_runtime.m_objectMapping.idToRuntimeIndex.end() || mapped->second >= objects.size() ||
                m_entityBySlot[mapped->second] != Ecs::NullEntity)
            {
                return fail(mapped == m_runtime.m_objectMapping.idToRuntimeIndex.end() ? "entity id has no runtime slot" :
                    mapped->second >= objects.size() ? "entity slot out of range" : "two entities map to one slot");
            }

            m_entityBySlot[mapped->second] = entity;
            Store(registry, entity, SceneEcs::RenderSlot{mapped->second});
        }

        // 2. Children links from the registry's parents, which must be the installed topology.
        for(const Ecs::Entity entity : m_entityBySlot)
        {
            if(entity != Ecs::NullEntity)
            {
                Store(registry, entity, SceneEcs::Children{});
            }
        }

        for(RenderObjectID slot = 0; slot < objects.size(); ++slot)
        {
            const Ecs::Entity entity = m_entityBySlot[slot];

            if(entity == Ecs::NullEntity)
            {
                // ECS phase 8 (8j): a runtime slot (a gameplay-spawned entity or a Thread Set cell) presents no authored
                // entity; only an authored live slot without one is a mismatch.
                const bool authoredLive = scene.IsSlotLive(slot) && !scene.IsRuntimeSlot(slot);

                if(authoredLive || (hierarchy && topology.parentSlots[slot]))
                {
                    return fail(authoredLive ? "live slot without an entity" : "parented slot without an entity");
                }

                continue;
            }

            const SceneEcs::Parent* parent = registry.TryGet<SceneEcs::Parent>(entity);
            const std::optional<RenderObjectID> parentSlot = hierarchy ? topology.parentSlots[slot] : std::nullopt;

            if((parent != nullptr) != parentSlot.has_value() || (parent && m_entityBySlot[*parentSlot] != parent->entity))
            {
                return fail("registry parent differs from the installed topology");
            }

            if(!parent)
            {
                continue;
            }

            SceneEcs::Children links = registry.Get<SceneEcs::Children>(entity);
            SceneEcs::Children parentLinks = registry.Get<SceneEcs::Children>(parent->entity);
            links.nextSibling = parentLinks.firstChild;
            parentLinks.firstChild = entity;
            registry.Replace(entity, links);
            registry.Replace(parent->entity, parentLinks);
        }

        // 3. Inputs and worlds as the scene presents them now.
        for(RenderObjectID slot = 0; slot < objects.size(); ++slot)
        {
            const Ecs::Entity entity = m_entityBySlot[slot];

            if(entity == Ecs::NullEntity)
            {
                continue;
            }

            Store(registry, entity, SceneEcs::LocalTransform{scene.m_slots.m_locals[slot]});

            if(scene.m_slots.m_runtimeLocals[slot])
            {
                Store(registry, entity, SceneEcs::RuntimeLocalTransform{*scene.m_slots.m_runtimeLocals[slot]});
            }
            else
            {
                Erase<SceneEcs::RuntimeLocalTransform>(registry, entity);
            }

            if(scene.m_slots.m_poses[slot])
            {
                Store(registry, entity, SceneEcs::SimulationPose{*scene.m_slots.m_poses[slot]});
            }
            else
            {
                Erase<SceneEcs::SimulationPose>(registry, entity);
            }

            // The authored world, without foliage wind's sway: the sway is rendering-only (Scene::EvaluatePresentedWorlds), and
            // a copy taken here would freeze one frame's sway into the world children and other readers place from.
            const PresentationTransform presented = scene.m_slots.GetUnswayedPresentationTransform(slot);
            Store(registry, entity, SceneEcs::WorldTransform{presented.currentModel, presented.previousModel});

            // A composite World's Local Level node: its placement, translation in double. 8b (D2): the level table's double
            // placement while the root's float position is its conversion (not moved since placed); else the edited float.
            const SceneEcs::LevelOwner* owner = registry.TryGet<SceneEcs::LevelOwner>(entity);
            const SceneEcs::EntityGuid* guid = registry.TryGet<SceneEcs::EntityGuid>(entity);

            if(owner && guid && owner->levelIndex > 0 && guid->id.empty())
            {
                const SceneLevels::LevelRow* row = m_runtime.GetLevelTable().Find(owner->levelIndex);
                const PlacementTranslation translation = row && row->placement.Presents(scene.m_slots.m_locals[slot].position) ?
                    row->placement : PlacementTranslation::FromFloat(scene.m_slots.m_locals[slot].position);
                SceneEcs::LevelRoot root;
                root.translation[0] = translation.x;
                root.translation[1] = translation.y;
                root.translation[2] = translation.z;
                root.rotation = scene.m_slots.m_locals[slot].rotation;
                Store(registry, entity, root);
            }
        }

        m_worldChanged.clear();
        m_worldChanged.reserve(objects.size());
        m_worldChangedFlag.assign(objects.size(), false);
        m_lightingChanged.clear();
        m_lightingChanged.reserve(objects.size());
        m_lightingChangedFlag.assign(objects.size(), false);
        m_wireframeChanged.clear();
        m_wireframeChanged.reserve(objects.size());
        m_wireframeChangedFlag.assign(objects.size(), false);
        m_decalChanged.clear();
        m_decalChanged.reserve(objects.size());
        m_decalChangedFlag.assign(objects.size(), false);
        // A resync may follow changes the system did not see.
        m_lightingChangesKnown = false;
        m_wireframeChangesKnown = false;
        m_decalChangesKnown = false;
        m_prepared = false;
        m_failed.reset();
        m_synced = key;
        // The key must describe the registry after this pass (Add changes nothing it holds).
        m_synced->entities = m_runtime.m_ecsShadow->AuthoredCount();
        return true;
    }
    catch(...)
    {
        m_synced.reset();
        return false;
    }
}

void SceneTransformSystem::SubtreeRoots(std::span<const Ecs::Entity> entities, std::vector<Ecs::Entity>& roots) const
{
    const Ecs::Registry& registry = m_runtime.m_ecsShadow->Registry();
    roots.clear();

    for(const Ecs::Entity entity : entities)
    {
        bool covered = std::find(roots.begin(), roots.end(), entity) != roots.end();

        for(const SceneEcs::Parent* parent = registry.TryGet<SceneEcs::Parent>(entity); parent && !covered;
            parent = registry.TryGet<SceneEcs::Parent>(parent->entity))
        {
            covered = std::find(entities.begin(), entities.end(), parent->entity) != entities.end();
        }

        if(!covered)
        {
            roots.push_back(entity);
        }
    }
}

const char* SceneTransformSystem::ParentWorld(Ecs::Entity entity, Mode mode, Matrix4& world) const
{
    const Ecs::Registry& registry = m_runtime.m_ecsShadow->Registry();
    const SceneEcs::Parent& parent = registry.Get<SceneEcs::Parent>(entity);

    if(mode == Mode::Presented)
    {
        world = registry.Get<SceneEcs::WorldTransform>(parent.entity).current;
        return nullptr;
    }

    // Authored: recompose along the ancestor chain, root first (no poses, no gameplay locals).
    Ecs::Entity chain[256];
    std::size_t depth = 0;

    for(Ecs::Entity ancestor = parent.entity; ancestor != Ecs::NullEntity;)
    {
        if(depth == std::size(chain))
        {
            return "Hierarchy is deeper than the transform system's ancestor walk.";
        }

        chain[depth++] = ancestor;
        const SceneEcs::Parent* next = registry.TryGet<SceneEcs::Parent>(ancestor);
        ancestor = next ? next->entity : Ecs::NullEntity;
    }

    world = registry.Get<SceneEcs::LocalTransform>(chain[depth - 1]).value.GetModelMatrix();

    for(std::size_t index = depth - 1; index-- > 0;)
    {
        Matrix4 child;

        if(const char* failure = SceneHierarchy::EvaluateChildWorld(world, registry.Get<SceneEcs::LocalTransform>(chain[index]).value,
            child))
        {
            return failure;
        }

        world = child;
    }

    return nullptr;
}

const char* SceneTransformSystem::Evaluate(Scene& scene, std::span<const Ecs::Entity> roots, Mode mode,
    std::span<const Override> overrides, std::vector<Evaluated>& worlds) const
{
    (void)scene;
    const Ecs::Registry& registry = m_runtime.m_ecsShadow->Registry();
    worlds.clear();

    struct Pending
    {
        Ecs::Entity entity;
        Matrix4 parentWorld;
        bool parented = false;
    };

    std::vector<Pending> pending;

    for(const Ecs::Entity root : roots)
    {
        Pending start{root, Matrix4::Identity(), registry.Has<SceneEcs::Parent>(root)};

        if(start.parented)
        {
            if(const char* failure = ParentWorld(root, mode, start.parentWorld))
            {
                return failure;
            }
        }

        pending.push_back(start);

        while(!pending.empty())
        {
            const Pending node = pending.back();
            pending.pop_back();

            const Override* candidate = nullptr;

            for(const Override& entry : overrides)
            {
                if(entry.entity == node.entity)
                {
                    candidate = &entry;
                    break;
                }
            }

            // Scene::EvaluateHierarchy's precedence: a candidate authored local, then a gameplay local, then the authored one.
            const SceneEcs::RuntimeLocalTransform* committedRuntime = registry.TryGet<SceneEcs::RuntimeLocalTransform>(node.entity);
            const Transform* runtimeLocal = nullptr;

            if(mode == Mode::Presented)
            {
                if(candidate && candidate->replacesRuntimeLocal)
                {
                    runtimeLocal = candidate->runtimeLocal ? &*candidate->runtimeLocal : nullptr;
                }
                else if(committedRuntime)
                {
                    runtimeLocal = &committedRuntime->value;
                }
            }

            const Transform& local = candidate && candidate->local ? *candidate->local :
                runtimeLocal ? *runtimeLocal : registry.Get<SceneEcs::LocalTransform>(node.entity).value;
            std::optional<Physics::Pose> pose;

            if(mode == Mode::Presented)
            {
                if(candidate && candidate->replacesPose)
                {
                    pose = candidate->pose;
                }
                else if(const SceneEcs::SimulationPose* committed = registry.TryGet<SceneEcs::SimulationPose>(node.entity))
                {
                    pose = committed->value;
                }
            }

            Evaluated result{node.entity, registry.Get<SceneEcs::RenderSlot>(node.entity).slot, Matrix4::Identity()};
            const char* failure = nullptr;

            if(!node.parented)
            {
                // Roots keep their existing composition exactly; a simulated root uses its accepted pose.
                if(pose)
                {
                    try
                    {
                        result.world = Physics::ComposeRuntimeModelMatrix(*pose, local.scale);
                    }
                    catch(...)
                    {
                        return "A hierarchy root has an invalid accepted pose.";
                    }
                }
                else
                {
                    result.world = local.GetModelMatrix();
                }
            }
            else if(pose && registry.Get<SceneEcs::Parent>(node.entity).levelNode)
            {
                // ECS phase 7 (7d, W-07 prerequisite): a Local root under its LevelRoot still counts as a root; physics simulates it
                // in world space and its accepted pose is its world (as Scene's whole evaluation does).
                try
                {
                    result.world = Physics::ComposeRuntimeModelMatrix(*pose, local.scale);
                }
                catch(...)
                {
                    return "A Local Level root has an invalid accepted pose.";
                }
            }
            else if(pose)
            {
                failure = "Simulation poses are root-only; a parented object received one.";
            }
            else
            {
                failure = SceneHierarchy::EvaluateChildWorld(node.parentWorld, local, result.world);
            }

            const SceneEcs::Children& links = registry.Get<SceneEcs::Children>(node.entity);

            if(!failure && links.firstChild != Ecs::NullEntity)
            {
                failure = SceneHierarchy::ValidateParentWorld(result.world);
            }

            if(failure)
            {
                return failure;
            }

            worlds.push_back(result);

            for(Ecs::Entity child = links.firstChild; child != Ecs::NullEntity;
                child = registry.Get<SceneEcs::Children>(child).nextSibling)
            {
                pending.push_back(Pending{child, result.world, true});
            }
        }
    }

    return nullptr;
}

void SceneTransformSystem::MarkWorldChanged(Ecs::Entity entity, RenderObjectID slot) noexcept
{
    (void)entity;

    if(slot < m_worldChangedFlag.size() && !m_worldChangedFlag[slot])
    {
        m_worldChangedFlag[slot] = true;
        m_worldChanged.push_back(slot);
    }

    if(slot < m_lightingChangedFlag.size() && !m_lightingChangedFlag[slot])
    {
        m_lightingChangedFlag[slot] = true;
        m_lightingChanged.push_back(slot);
    }

    if(slot < m_wireframeChangedFlag.size() && !m_wireframeChangedFlag[slot])
    {
        m_wireframeChangedFlag[slot] = true;
        m_wireframeChanged.push_back(slot);
    }

    if(slot < m_decalChangedFlag.size() && !m_decalChangedFlag[slot])
    {
        m_decalChangedFlag[slot] = true;
        m_decalChanged.push_back(slot);
    }
}

void SceneTransformSystem::UnlinkSlots(std::span<const RenderObjectID> slots) noexcept
{
    if(!m_synced || !m_runtime.m_ecsShadow)
    {
        return;
    }

    Ecs::Registry& registry = m_runtime.m_ecsShadow->MutableRegistry();

    for(const RenderObjectID slot : slots)
    {
        const Ecs::Entity entity = slot < m_entityBySlot.size() ? m_entityBySlot[slot] : Ecs::NullEntity;
        const SceneEcs::Parent* parent = entity != Ecs::NullEntity ? registry.TryGet<SceneEcs::Parent>(entity) : nullptr;

        // Only a deleted root of the set has a surviving parent; its next sibling takes its place in the parent's list.
        if(!parent || !registry.IsAlive(parent->entity))
        {
            continue;
        }

        const Ecs::Entity next = registry.Get<SceneEcs::Children>(entity).nextSibling;
        SceneEcs::Children parentLinks = registry.Get<SceneEcs::Children>(parent->entity);

        if(parentLinks.firstChild == entity)
        {
            parentLinks.firstChild = next;
            registry.Replace(parent->entity, parentLinks);
            continue;
        }

        for(Ecs::Entity sibling = parentLinks.firstChild; sibling != Ecs::NullEntity;)
        {
            SceneEcs::Children links = registry.Get<SceneEcs::Children>(sibling);

            if(links.nextSibling == entity)
            {
                links.nextSibling = next;
                registry.Replace(sibling, links);
                break;
            }

            sibling = links.nextSibling;
        }
    }
}

void SceneTransformSystem::OnSlotsTombstoned(Scene& scene, std::span<const RenderObjectID> slots) noexcept
{
    if(!m_synced || !m_runtime.m_ecsShadow)
    {
        return;
    }

    Ecs::Registry& registry = m_runtime.m_ecsShadow->MutableRegistry();

    for(const RenderObjectID slot : slots)
    {
        if(slot < m_entityBySlot.size())
        {
            m_entityBySlot[slot] = Ecs::NullEntity;
        }
    }

    m_synced->structureRevision = scene.GetStructureRevision();
    m_synced->hierarchyRevision = scene.GetHierarchyRevision();
    m_synced->mappingRevision = m_runtime.m_objectMapping.structureRevision;
    m_synced->entities = m_runtime.m_ecsShadow->AuthoredCount();
    m_synced->generation = m_runtime.m_ecsShadow->Generation();
}

void SceneTransformSystem::OnHierarchyReordered(Scene& scene) noexcept
{
    if(m_synced)
    {
        m_synced->hierarchyRevision = scene.GetHierarchyRevision();
    }
}

void SceneTransformSystem::OnSlotsAppended(Scene& scene) noexcept
{
    if(!m_synced)
    {
        return;
    }

    try
    {
        const std::size_t count = scene.GetSlots().Count();
        m_entityBySlot.resize(count, Ecs::NullEntity);
        m_worldChangedFlag.resize(count, false);
        m_lightingChangedFlag.resize(count, false);
        m_wireframeChangedFlag.resize(count, false);
        m_decalChangedFlag.resize(count, false);
        m_synced->structureRevision = scene.GetStructureRevision();
    }
    catch(...)
    {
        m_synced.reset();
    }
}

void SceneTransformSystem::OnSlotCreated(Scene& scene, RenderObjectID slot, Ecs::Entity entity) noexcept
{
    if(!m_synced || !m_runtime.m_ecsShadow || slot >= m_entityBySlot.size())
    {
        m_synced.reset();
        return;
    }

    try
    {
        Ecs::Registry& registry = m_runtime.m_ecsShadow->MutableRegistry();
        // Unswayed, as in the full sync above.
        const PresentationTransform presented = scene.m_slots.GetUnswayedPresentationTransform(slot);
        m_entityBySlot[slot] = entity;
        Store(registry, entity, SceneEcs::RenderSlot{slot});

        // ECS phase 9 (9d-3): a committed Local Level's node takes its LevelRoot as the whole sync gives it (the row's double
        // placement while the float position is its conversion).
        const SceneEcs::LevelOwner* levelOwner = registry.TryGet<SceneEcs::LevelOwner>(entity);
        const SceneEcs::EntityGuid* levelGuid = registry.TryGet<SceneEcs::EntityGuid>(entity);

        if(levelOwner && levelGuid && levelOwner->levelIndex > 0 && levelGuid->id.empty())
        {
            const SceneLevels::LevelRow* row = m_runtime.GetLevelTable().Find(levelOwner->levelIndex);
            const PlacementTranslation translation = row && row->placement.Presents(scene.m_slots.m_locals[slot].position) ?
                row->placement : PlacementTranslation::FromFloat(scene.m_slots.m_locals[slot].position);
            SceneEcs::LevelRoot root;
            root.translation[0] = translation.x;
            root.translation[1] = translation.y;
            root.translation[2] = translation.z;
            root.rotation = scene.m_slots.m_locals[slot].rotation;
            Store(registry, entity, root);
        }

        // ECS phase 7 (7g-3): a new entity starts without children (a child created before it may already have linked itself);
        // a parented one links into its parent's children (the scene installed the matching topology).
        if(!registry.Has<SceneEcs::Children>(entity))
        {
            registry.Add(entity, SceneEcs::Children{});
        }

        if(const SceneEcs::Parent* parent = registry.TryGet<SceneEcs::Parent>(entity))
        {
            if(!registry.Has<SceneEcs::Children>(parent->entity))
            {
                registry.Add(parent->entity, SceneEcs::Children{});
            }

            SceneEcs::Children links = registry.Get<SceneEcs::Children>(entity);
            SceneEcs::Children parentLinks = registry.Get<SceneEcs::Children>(parent->entity);
            links.nextSibling = parentLinks.firstChild;
            parentLinks.firstChild = entity;
            registry.Replace(entity, links);
            registry.Replace(parent->entity, parentLinks);
        }

        Store(registry, entity, SceneEcs::WorldTransform{presented.currentModel, presented.previousModel});
        MarkWorldChanged(entity, slot);
        m_synced->structureRevision = scene.GetStructureRevision();
        m_synced->hierarchyRevision = scene.GetHierarchyRevision();
        m_synced->mappingRevision = m_runtime.m_objectMapping.structureRevision;
        m_synced->entities = m_runtime.m_ecsShadow->AuthoredCount();
        m_synced->generation = m_runtime.m_ecsShadow->Generation();
    }
    catch(...)
    {
        m_synced.reset();
    }
}

bool SceneTransformSystem::TakeLightingChanges(std::vector<RenderObjectID>& slots)
{
    slots.clear();

    for(const RenderObjectID slot : m_lightingChanged)
    {
        m_lightingChangedFlag[slot] = false;
    }

    slots.swap(m_lightingChanged);
    m_lightingChanged.clear();
    m_lightingChanged.reserve(m_lightingChangedFlag.size());
    const bool known = m_lightingChangesKnown && m_synced.has_value();
    m_lightingChangesKnown = m_synced.has_value();
    return known;
}

bool SceneTransformSystem::TakeDecalChanges(std::vector<RenderObjectID>& slots)
{
    slots.clear();

    for(const RenderObjectID slot : m_decalChanged)
    {
        m_decalChangedFlag[slot] = false;
    }

    slots.swap(m_decalChanged);
    m_decalChanged.clear();
    m_decalChanged.reserve(m_decalChangedFlag.size());
    const bool known = m_decalChangesKnown && m_synced.has_value();
    m_decalChangesKnown = m_synced.has_value();
    return known;
}

bool SceneTransformSystem::TakeWireframeChanges(std::vector<RenderObjectID>& slots)
{
    slots.clear();

    for(const RenderObjectID slot : m_wireframeChanged)
    {
        m_wireframeChangedFlag[slot] = false;
    }

    slots.swap(m_wireframeChanged);
    m_wireframeChanged.clear();
    m_wireframeChanged.reserve(m_wireframeChangedFlag.size());
    const bool known = m_wireframeChangesKnown && m_synced.has_value();
    m_wireframeChangesKnown = m_synced.has_value();
    return known;
}

void SceneTransformSystem::CommitWorlds(Scene& scene, std::span<const Evaluated> worlds) noexcept
{
    Ecs::Registry& registry = m_runtime.m_ecsShadow->MutableRegistry();
    const bool hierarchy = scene.HasHierarchy();

    for(const Evaluated& evaluated : worlds)
    {
        if(hierarchy && scene.m_hierarchy.parentSlots[evaluated.slot])
        {
            scene.CommitParentedWorld(evaluated.slot, evaluated.world);
        }

        const SceneEcs::WorldTransform& world = registry.Get<SceneEcs::WorldTransform>(evaluated.entity);

        if(!SameMatrix(world.current, evaluated.world))
        {
            registry.Replace(evaluated.entity, SceneEcs::WorldTransform{evaluated.world, world.previous});
            MarkWorldChanged(evaluated.entity, evaluated.slot);
        }
    }
}

Ecs::Entity SceneTransformSystem::EntityOfSlot(Scene& scene, RenderObjectID slot)
{
    if(!Sync(scene) || slot >= m_entityBySlot.size())
    {
        return Ecs::NullEntity;
    }

    return m_entityBySlot[slot];
}

bool SceneTransformSystem::SetLocalTransforms(Scene& scene, std::span<const RenderObjectTransformUpdate> updates)
{
    if(!Sync(scene))
    {
        return WithoutHook(scene, [&] { return scene.SetRenderObjectTransforms(updates); });
    }

    Ecs::Registry& registry = m_runtime.m_ecsShadow->MutableRegistry();

    if(!scene.HasHierarchy())
    {
        // Scene's flat path: every update is written and marked, changed or not.
        for(const auto& update : updates)
        {
            const Ecs::Entity entity = m_entityBySlot[update.id];
            scene.WriteLocal(update.id, update.transform);
            scene.MarkTransformDirty(update.id);
            registry.Replace(entity, SceneEcs::LocalTransform{update.transform});
            // Foliage wind: the world without the wind's sway (rendering alone presents that).
            const Evaluated evaluated{entity, update.id, scene.m_slots.GetUnswayedPresentationModel(update.id)};
            CommitWorlds(scene, {&evaluated, 1});
        }

        return true;
    }

    // Only the moved subtrees are evaluated: the authored candidate always (so clearing poses can never fail) and, while poses
    // are presented, the rendered one, which is what gets committed.
    std::vector<Override> overrides;
    std::vector<Ecs::Entity> moved;
    overrides.reserve(updates.size());
    moved.reserve(updates.size());

    for(const auto& update : updates)
    {
        Override entry;
        entry.entity = m_entityBySlot[update.id];
        entry.local = &update.transform;
        overrides.push_back(entry);
        moved.push_back(entry.entity);
    }

    std::vector<Ecs::Entity> roots;
    SubtreeRoots(moved, roots);
    std::vector<Evaluated> authored;

    if(Evaluate(scene, roots, Mode::Authored, overrides, authored))
    {
        return false;
    }

    const auto* poses = registry.Pool<SceneEcs::SimulationPose>();
    const bool posesPresented = poses != nullptr && poses->Size() > 0;
    std::vector<Evaluated> presented;

    if(posesPresented && Evaluate(scene, roots, Mode::Presented, overrides, presented))
    {
        return false;
    }

    m_worldChanged.reserve(scene.m_slots.Count());

    // Commit: value copies only.
    for(const auto& update : updates)
    {
        scene.AssignLocalTransform(update.id, update.transform);
        registry.Replace(m_entityBySlot[update.id], SceneEcs::LocalTransform{update.transform});
    }

    CommitWorlds(scene, posesPresented ? presented : authored);
    return true;
}

bool SceneTransformSystem::SetRuntimeLocal(Scene& scene, RenderObjectID id, const std::optional<Transform>& local,
    std::string* error)
{
    if(!Sync(scene))
    {
        return WithoutHook(scene, [&] { return scene.SetRuntimeLocalTransform(id, local, error); });
    }

    Ecs::Registry& registry = m_runtime.m_ecsShadow->MutableRegistry();
    const Ecs::Entity entity = m_entityBySlot[id];
    std::vector<Evaluated> worlds;

    if(scene.HasHierarchy())
    {
        Override candidate;
        candidate.entity = entity;
        candidate.replacesRuntimeLocal = true;
        candidate.runtimeLocal = local;

        if(const char* failure = Evaluate(scene, {&entity, 1}, Mode::Presented, {&candidate, 1}, worlds))
        {
            if(error)
            {
                *error = failure;
            }

            return false;
        }
    }
    else
    {
        Transform presented = local ? *local : scene.m_slots.m_locals[id];
        worlds.push_back({entity, id, presented.GetModelMatrix()});
    }

    scene.m_slots.m_changedPresentation.reserve(scene.m_slots.Count());
    m_worldChanged.reserve(scene.m_slots.Count());

    // Commit.
    scene.ApplyRuntimeLocal(id, local);

    if(local)
    {
        Store(registry, entity, SceneEcs::RuntimeLocalTransform{*local});
    }
    else
    {
        Erase<SceneEcs::RuntimeLocalTransform>(registry, entity);
    }

    CommitWorlds(scene, worlds);
    return true;
}

void SceneTransformSystem::ClearRuntimeLocals(Scene& scene) noexcept
{
    try
    {
        if(!Sync(scene))
        {
            WithoutHook(scene, [&] { scene.ClearRuntimeLocalTransforms(); return 0; });
            return;
        }

        Ecs::Registry& registry = m_runtime.m_ecsShadow->MutableRegistry();
        std::vector<Ecs::Entity> cleared;

        for(RenderObjectID slot = 0; slot < scene.m_slots.Count(); ++slot)
        {

            if(!scene.m_slots.m_runtimeLocals[slot])
            {
                continue;
            }

            // Scene::ClearRuntimeLocalTransforms' per-object step.
            const auto before = scene.m_slots.GetPresentationTransform(slot);

            if(!scene.m_slots.m_previousPresented[slot])
            {
                scene.WritePreviousPresented(slot, before.previousModel);
            }

            scene.WriteRuntimeLocal(slot, std::nullopt);
            scene.m_slots.MarkPresentationDirtyWithinCapacity(slot);

            Erase<SceneEcs::RuntimeLocalTransform>(registry, m_entityBySlot[slot]);
            cleared.push_back(m_entityBySlot[slot]);
        }

        if(cleared.empty())
        {
            return;
        }

        std::vector<Ecs::Entity> roots;
        SubtreeRoots(cleared, roots);
        std::vector<Evaluated> worlds;

        // Authored locals were validated on every edit, so this evaluation cannot fail.
        if(!Evaluate(scene, roots, Mode::Presented, {}, worlds))
        {
            CommitWorlds(scene, worlds);
        }
    }
    catch(...)
    {
        // Allocation failure: the next structural sync rebuilds the registry state from the scene.
        m_synced.reset();
    }
}

bool SceneTransformSystem::PreparePresentation(Scene& scene, std::span<const std::optional<Physics::Pose>> poses)
{
    m_prepared = false;

    if(!Sync(scene))
    {
        return WithoutHook(scene, [&] { return scene.PreparePresentationCommit(poses); });
    }

    m_preparedPoseSlots.clear();
    m_preparedPoses.clear();
    std::vector<Override> overrides;
    std::vector<Ecs::Entity> changed;

    for(RenderObjectID slot = 0; slot < scene.m_slots.Count(); ++slot)
    {
        const std::optional<Physics::Pose> pose = poses.empty() ? std::nullopt : poses[slot];

        // ECS phase 8 (8j): a runtime slot (a spawned entity) is presented by Game Play, not by the authored presentation.
        if(scene.IsRuntimeSlot(slot) || SamePose(pose, scene.m_slots.m_poses[slot]))
        {
            continue;
        }

        m_preparedPoseSlots.push_back(slot);
        m_preparedPoses.push_back(pose);
        Override entry;
        entry.entity = m_entityBySlot[slot];
        entry.replacesPose = true;
        entry.pose = pose;
        overrides.push_back(entry);
        changed.push_back(entry.entity);
    }

    m_preparedWorlds.clear();

    if(scene.HasHierarchy())
    {
        std::vector<Ecs::Entity> roots;
        SubtreeRoots(changed, roots);

        if(Evaluate(scene, roots, Mode::Presented, overrides, m_preparedWorlds))
        {
            return false;
        }
    }
    else
    {
        for(std::size_t index = 0; index < m_preparedPoseSlots.size(); ++index)
        {
            const RenderObjectID slot = m_preparedPoseSlots[index];
            Matrix4 world;

            try
            {
                const Transform& local = scene.m_slots.m_locals[slot];
                const std::optional<Transform>& runtimeLocal = scene.m_slots.m_runtimeLocals[slot];
                world = m_preparedPoses[index] ? Physics::ComposeRuntimeModelMatrix(*m_preparedPoses[index], local.scale) :
                    (runtimeLocal ? runtimeLocal->GetModelMatrix() : local.GetModelMatrix());
            }
            catch(...)
            {
                return false;
            }

            m_preparedWorlds.push_back({m_entityBySlot[slot], slot, world});
        }
    }

    m_worldChanged.reserve(scene.m_slots.Count());
    m_prepared = true;
    return true;
}

void SceneTransformSystem::CommitPresentation(Scene& scene, std::span<const std::optional<Physics::Pose>> poses, bool active) noexcept
{
    // The prepared evaluation applies only to exactly the poses it was prepared for.
    bool matches = m_prepared && m_synced;

    for(std::size_t index = 0; matches && index < m_preparedPoseSlots.size(); ++index)
    {
        const RenderObjectID slot = m_preparedPoseSlots[index];
        matches = SamePose(poses.empty() ? std::nullopt : poses[slot], m_preparedPoses[index]);
    }

    m_prepared = false;

    if(!matches)
    {
        // Scene's own commit (it is noexcept and evaluates the whole hierarchy), then a fresh sync.
        m_lightingChangesKnown = false;
        m_wireframeChangesKnown = false;
        m_decalChangesKnown = false;
        scene.SetTransformHook(nullptr);
        scene.CommitPresentation(poses, active);
        scene.SetTransformHook(this);
        m_synced.reset();
        return;
    }

    Ecs::Registry& registry = m_runtime.m_ecsShadow->MutableRegistry();

    for(std::size_t index = 0; index < m_preparedPoseSlots.size(); ++index)
    {
        const RenderObjectID slot = m_preparedPoseSlots[index];
        scene.ApplyPresentationPose(slot, m_preparedPoses[index]);
        const Ecs::Entity entity = m_entityBySlot[slot];

        try
        {
            if(m_preparedPoses[index])
            {
                Store(registry, entity, SceneEcs::SimulationPose{*m_preparedPoses[index]});
            }
            else
            {
                Erase<SceneEcs::SimulationPose>(registry, entity);
            }
        }
        catch(...)
        {
            m_synced.reset();
        }
    }

    CommitWorlds(scene, m_preparedWorlds);
}

void SceneTransformSystem::HistoryAdvanced(Scene& scene) noexcept
{
    // Kept in sync every frame (a key compare unless the structure changed), so the Debug compare covers every frame.
    if(!Sync(scene))
    {
        return;
    }

    Ecs::Registry& registry = m_runtime.m_ecsShadow->MutableRegistry();

    for(const RenderObjectID slot : m_worldChanged)
    {
        const Ecs::Entity entity = m_entityBySlot[slot];
        const SceneEcs::WorldTransform& world = registry.Get<SceneEcs::WorldTransform>(entity);
        registry.Replace(entity, SceneEcs::WorldTransform{world.current, world.current});
        m_worldChangedFlag[slot] = false;
    }

    m_worldChanged.clear();

    if(SceneEcsShadow::CheckEnabled())
    {
        CompareWithWholeEvaluation(scene);
    }
}

void SceneTransformSystem::CompareWithWholeEvaluation(Scene& scene) noexcept
{
    try
    {
        std::vector<Matrix4> worlds;

        if(!scene.EvaluatePresentedWorlds(worlds))
        {
            m_runtime.m_ecsShadow->ReportEditMismatch("transform system", "Scene's whole evaluation failed on the committed state");
            return;
        }

        const Ecs::Registry& registry = m_runtime.m_ecsShadow->Registry();

        for(RenderObjectID slot = 0; slot < worlds.size(); ++slot)
        {
            if(m_entityBySlot[slot] == Ecs::NullEntity)
            {
                continue;
            }

            const bool parented = scene.HasHierarchy() && scene.m_hierarchy.parentSlots[slot].has_value();
            const Matrix4 presented = scene.m_slots.GetUnswayedPresentationModel(slot);
            const SceneEcs::WorldTransform* world = registry.TryGet<SceneEcs::WorldTransform>(m_entityBySlot[slot]);
            const bool same = SameMatrix(presented, worlds[slot]) && (!parented || scene.m_slots.m_hierarchyWorlds[slot]) &&
                world != nullptr && SameMatrix(world->current, worlds[slot]);

            if(!same)
            {
                m_runtime.m_ecsShadow->ReportEditMismatch("transform system", "render slot " + std::to_string(slot) +
                    " presents a world that differs from Scene's whole evaluation");
                return;
            }
        }
    }
    catch(...)
    {
        // Diagnostic only.
    }
}
