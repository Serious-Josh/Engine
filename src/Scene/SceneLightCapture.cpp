#include "Scene/FileSceneRuntime.h"
#include "Renderer/RenderSlotView.h"
#include "Scene/SceneLighting.h"
#include "Renderer/Renderer.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <limits>
#include <string_view>
#include <thread>
#include <unordered_map>

static_assert(EditorColliderOverlay::MaxColliders == 2 * MaximumResidentEntities,
    "The Editor overlay holds two optional colliders per object at the resident cap");

bool FileSceneRuntime::IsLevelDrawn(Ecs::Entity entity) const
{
    const auto* owner = m_ecsShadow->Registry().TryGet<SceneEcs::LevelOwner>(entity);
    const SceneLevels::LevelRow* row = owner ? m_levelTable.Find(owner->levelIndex) : nullptr;
    return (!row || row->Drawn()) && !IsObjectRemoved(entity);
}

std::vector<Ecs::Entity> FileSceneRuntime::CollectRuntimeLights() const
{
    std::vector<Ecs::Entity> lights;

    // None was ever spawned.
    if(m_runtimeLightRevision == 0 || !m_ecsShadow)
    {
        return lights;
    }

    const Ecs::Registry& registry = m_ecsShadow->Registry();

    if(const Ecs::ComponentPoolBase* pool = registry.PoolOf(Ecs::ComponentTypeIdOf<LightComponent>()))
    {
        for(const Ecs::Entity entity : pool->Entities())
        {
            if(registry.Has<SceneEcs::RuntimeEntity>(entity) && registry.Has<SceneEcs::WorldTransform>(entity))
            {
                lights.push_back(entity);
            }
        }
    }

    return lights;
}

std::shared_ptr<const SceneLightingSnapshot> FileSceneRuntime::CaptureSceneLightingShared(std::string& error) const
{
    error.clear();

    if(std::this_thread::get_id() != m_ownerThread)
    {
        error = "Scene lighting must be captured on the scene owner thread.";
        return nullptr;
    }

    constexpr RenderObjectID Unmapped = (std::numeric_limits<RenderObjectID>::max)();
    const RenderSlotView objects(m_scene);
    const auto& mapping = m_objectMapping.idToRuntimeIndex;
    const MetadataValidationPass::Fingerprint storage = CaptureMetadataFingerprint();
    const std::uint64_t editRevision = m_fileScene.GetEditRevision();
    const std::uint64_t hierarchyRevision = m_scene.GetHierarchyRevision();
    const SceneLightingSettings& lightingSettings = m_viewSettings.GetLightingSettings();

    // Reuse: the same document storage and content, hierarchy and settings, and every Light presented exactly where the
    // snapshot resolved it (physics poses, gameplay locals and hierarchy propagation all reach the presentation world).
    // ECS phase 6: the transform system says which slots moved, so only those Lights are compared; when only Point and Spot
    // Lights that the snapshot holds moved, they are updated in place (a patched snapshot) instead of rebuilding every Light.
    const bool sameInputs = m_lightingCache && m_lightingCache->storage == storage && m_lightingCache->editRevision == editRevision &&
        m_lightingCache->hierarchyRevision == hierarchyRevision && m_lightingCache->lightingSettings == lightingSettings &&
        m_lightingCache->levelRevealRevision == m_levelRevealRevision && m_lightingCache->runtimeLightRevision == m_runtimeLightRevision &&
        m_lightingCache->entryBySlot.size() == objects.Count();

    if(sameInputs)
    {
        LightingCache& cache = *m_lightingCache;
        std::vector<RenderObjectID> movedSlots;
        const bool known = m_transformSystem && m_transformSystem->TakeLightingChanges(movedSlots);
        std::vector<std::size_t> moved;

        const auto consider = [&](std::size_t entry)
        {
            const auto [slot, world] = cache.lightWorlds[entry];

            if(slot != Unmapped && slot < objects.Count())
            {
                const Matrix4 current = objects.GetPresentationModel(slot);

                if(std::memcmp(&current, &world, sizeof(Matrix4)) != 0)
                {
                    moved.push_back(entry);
                }
            }
        };

        if(known)
        {
            for(const RenderObjectID slot : movedSlots)
            {
                if(slot < cache.entryBySlot.size() && cache.entryBySlot[slot] >= 0)
                {
                    consider(static_cast<std::size_t>(cache.entryBySlot[slot]));
                }
            }

            std::sort(moved.begin(), moved.end());
        }
        else
        {
            for(std::size_t entry = 0; entry < cache.lightWorlds.size(); ++entry)
            {
                consider(entry);
            }
        }

        std::vector<std::size_t> movedRuntime;

        for(std::size_t index = 0; index < cache.runtimeLights.size(); ++index)
        {
            const Matrix4& current = m_ecsShadow->Registry().Get<SceneEcs::WorldTransform>(cache.runtimeLights[index].entity).current;

            if(std::memcmp(&current, &cache.runtimeLights[index].world, sizeof(Matrix4)) != 0)
            {
                movedRuntime.push_back(index);
            }
        }

        if(moved.empty() && movedRuntime.empty())
        {
            return cache.snapshot;
        }

        // Patchable: every moved Light is a disabled one (not in the snapshot) or a held Point or Spot Light that still
        // resolves at its new world.
        std::vector<std::pair<std::uint32_t, ResolvedSceneLight>> placed;
        bool patchable = true;

        for(const std::size_t entry : moved)
        {
            const std::int32_t index = cache.snapshotIndex[entry];

            if(index == LightingCache::Disabled)
            {
                continue;
            }

            // Area lights carry a panel frame the patch does not repack: a moved Area Light rebuilds the snapshot.
            if(index < 0 || cache.types[entry] == LightType::Directional || cache.types[entry] == LightType::Area)
            {
                patchable = false;
                break;
            }

            ResolvedSceneLight light = cache.snapshot->additionalLights[static_cast<std::size_t>(index)];

            if(!ResolveLightWorldPlacement(objects.GetPresentationModel(cache.lightWorlds[entry].first), light.type, light.position,
                light.direction))
            {
                patchable = false;
                break;
            }

            placed.emplace_back(static_cast<std::uint32_t>(index), std::move(light));
        }

        for(const std::size_t entry : movedRuntime)
        {
            const LightingCache::RuntimeLight& source = cache.runtimeLights[entry];

            if(source.snapshotIndex == LightingCache::Disabled)
            {
                continue;
            }

            ResolvedSceneLight light;

            if(source.snapshotIndex >= 0)
            {
                light = cache.snapshot->additionalLights[static_cast<std::size_t>(source.snapshotIndex)];
            }

            if(source.snapshotIndex < 0 || source.type == LightType::Directional || source.type == LightType::Area ||
                !ResolveLightWorldPlacement(m_ecsShadow->Registry().Get<SceneEcs::WorldTransform>(source.entity).current, light.type,
                    light.position, light.direction))
            {
                patchable = false;
                break;
            }

            placed.emplace_back(static_cast<std::uint32_t>(source.snapshotIndex), std::move(light));
        }

        if(patchable && LightExtractionEnabled())
        {
            for(const std::size_t entry : movedRuntime)
            {
                cache.runtimeLights[entry].world =
                    m_ecsShadow->Registry().Get<SceneEcs::WorldTransform>(cache.runtimeLights[entry].entity).current;
            }

            for(const std::size_t entry : moved)
            {
                cache.lightWorlds[entry].second = objects.GetPresentationModel(cache.lightWorlds[entry].first);
            }

            if(placed.empty())
            {
                return cache.snapshot;
            }

            // In place when the cache holds the only reference (consumers keep what they derived, not the snapshot).
            std::shared_ptr<SceneLightingSnapshot> patched = cache.snapshot.use_count() == 1 ?
                std::const_pointer_cast<SceneLightingSnapshot>(cache.snapshot) :
                std::make_shared<SceneLightingSnapshot>(*cache.snapshot);
            static std::atomic<std::uint64_t> nextPatchRevision{0};
            std::sort(placed.begin(), placed.end(), [](const auto& left, const auto& right) { return left.first < right.first; });
            patched->patchedFrom = patched->revision;
            patched->patchedLights.clear();
            patched->removedLights.clear();

            for(auto& [index, light] : placed)
            {
                patched->additionalLights[index] = std::move(light);
                patched->patchedLights.push_back(index);
            }

            // A patched revision never collides with a rebuilt one (rebuilt revisions count up from 1, patched ones down).
            patched->revision = UINT64_MAX - nextPatchRevision++;

#ifndef NDEBUG
            // ECS phase 6 Debug compare: the patched snapshot holds exactly what a whole rebuild captures.
            if(SceneEcsShadow::CheckEnabled() && m_ecsShadow)
            {
                SceneLightingSnapshot fresh;
                std::string freshError;

                if(!CaptureSceneLighting(fresh, freshError) || !SameSceneLightingContent(fresh, *patched))
                {
                    m_ecsShadow->ReportEditMismatch("light extract", "the patched lighting snapshot differs from a whole capture");
                }
            }
#endif

            cache.snapshot = patched;
            return cache.snapshot;
        }
    }

    auto snapshot = std::make_shared<SceneLightingSnapshot>();

    if(!CaptureSceneLighting(*snapshot, error))
    {
        m_lightingCache.reset();
        return nullptr;
    }

    static std::atomic<std::uint64_t> nextRevision{0};
    snapshot->revision = ++nextRevision;

    // The changes the rebuild covered.
    if(m_transformSystem)
    {
        std::vector<RenderObjectID> covered;
        m_transformSystem->TakeLightingChanges(covered);
    }

    LightingCache cache;
    cache.storage = storage;
    cache.editRevision = editRevision;
    cache.hierarchyRevision = hierarchyRevision;
    cache.levelRevealRevision = m_levelRevealRevision;
    cache.runtimeLightRevision = m_runtimeLightRevision;
    cache.lightingSettings = lightingSettings;
    cache.snapshot = snapshot;
    cache.entryBySlot.assign(objects.Count(), -1);

    std::unordered_map<std::string_view, std::int32_t> indexByID;
    indexByID.reserve(snapshot->additionalLights.size());

    for(std::size_t index = 0; index < snapshot->additionalLights.size(); ++index)
    {
        indexByID.emplace(snapshot->additionalLights[index].objectID, static_cast<std::int32_t>(index));
    }

    // ECS phase 8 (8i-2): the registry's Lights in document order.
    ForEachAuthored(&SceneObjectDocument::light, "lighting cache", [&](const std::string& objectID, const LightComponent& light)
    {
        // A hidden level's Light is not in the snapshot; moving it changes nothing (revealing the level rebuilds).
        std::int32_t index = LightingCache::Disabled;

        if(light.enabled && IsLevelDrawn(objectID))
        {
            const auto held = indexByID.find(objectID);
            index = held != indexByID.end() ? held->second :
                (snapshot->sunDirectional && snapshot->sunDirectional->objectID == objectID ? LightingCache::Sun :
                LightingCache::Rejected);
        }

        cache.snapshotIndex.push_back(index);
        cache.types.push_back(light.type);
        const auto found = mapping.find(objectID);

        if(found == mapping.end() || found->second >= objects.Count())
        {
            cache.lightWorlds.emplace_back(Unmapped, Matrix4::Identity());
            return true;
        }

        cache.entryBySlot[found->second] = static_cast<std::int32_t>(cache.lightWorlds.size());
        cache.lightWorlds.emplace_back(found->second, objects.GetPresentationModel(found->second));
        return true;
    });

    for(const Ecs::Entity entity : CollectRuntimeLights())
    {
        const Ecs::Registry& registry = m_ecsShadow->Registry();
        const LightComponent& light = registry.Get<LightComponent>(entity);
        const std::string id = m_ecsShadow->EntityRuntimeID(entity);
        const auto held = indexByID.find(id);
        cache.runtimeLights.push_back({entity, registry.Get<SceneEcs::WorldTransform>(entity).current,
            !light.enabled || !IsLevelDrawn(entity) ? LightingCache::Disabled : held != indexByID.end() ? held->second :
            LightingCache::Rejected, light.type});
    }

    m_lightingCache = std::move(cache);
    return snapshot;
}

bool FileSceneRuntime::CaptureSceneLighting(SceneLightingSnapshot& snapshot, std::string& error) const
{
    error.clear();

    if(std::this_thread::get_id() != m_ownerThread)
    {
        error = "Scene lighting must be captured on the scene owner thread.";
        return false;
    }

    const RenderSlotView objects(m_scene);
    const auto& mapping = m_objectMapping.idToRuntimeIndex;

    // The accepted presentation world covers the hierarchy and accepted physics poses, and is
    // the same world the frame's meshes render with.
    const auto worldOf = [&](std::string_view id) -> std::optional<Matrix4>
    {
        const auto found = mapping.find(std::string(id));

        if(found == mapping.end() || found->second >= objects.Count())
        {
            const Ecs::Entity entity = m_ecsShadow ? m_ecsShadow->FindEntityOrSpawned(id) : Ecs::NullEntity;
            const auto* world = entity != Ecs::NullEntity ? m_ecsShadow->Registry().TryGet<SceneEcs::WorldTransform>(entity) : nullptr;
            return world ? std::optional<Matrix4>(world->current) : std::nullopt;
        }

        return objects.GetPresentationTransform(found->second).currentModel;
    };

    // ECS phase 8 (8i-2): the registry's Lights in document order.
    std::vector<std::string> ids;
    std::vector<const LightComponent*> values;
    ForEachAuthored(&SceneObjectDocument::light, "lighting snapshot", [&](const std::string& id, const LightComponent& light)
        {
            // ECS phase 9 (9b-1): a level that is not drawn (hidden, or out of the eye's view) leaves its Lights out of the extract.
            if(!IsLevelDrawn(id))
            {
                return true;
            }

            ids.push_back(id);
            values.push_back(&light);
            return true;
        });

    for(const Ecs::Entity entity : CollectRuntimeLights())
    {
        if(IsLevelDrawn(entity))
        {
            ids.push_back(m_ecsShadow->EntityRuntimeID(entity));
            values.push_back(&m_ecsShadow->Registry().Get<LightComponent>(entity));
        }
    }

    std::vector<SceneLightSource> lights(ids.size());

    for(std::size_t index = 0; index < ids.size(); ++index)
    {
        lights[index] = {ids[index], values[index]};
    }

    std::string buildError;

    if(!BuildSceneLightingSnapshot(lights, GetSceneSettings()->lightingSettings, worldOf,
        [&](std::string_view id) { return GetAuthoredName(std::string(id)); }, snapshot, &buildError))
    {
        error = buildError;
        return false;
    }

    snapshot.lightingSettings = m_viewSettings.GetLightingSettings();
    return true;
}

namespace
{
    // Area lights: the overlay shape of a wireframe part.
    ColliderOverlayShape AreaWireframeOverlayShape(AreaLightWireframeShape shape)
    {
        return shape == AreaLightWireframeShape::Ring ? ColliderOverlayShape::Cylinder :
            shape == AreaLightWireframeShape::Arrows ? ColliderOverlayShape::Arrows : ColliderOverlayShape::Box;
    }

    // One Light's wireframe models (roles are set when drawn): false when its placement is invalid (the Light is rejected).
    bool BuildLightWireframeModels(const Matrix4& world, const LightComponent& light, std::vector<ColliderOverlayMarker>& markers)
    {
        markers.clear();
        Vector3 position;
        Vector3 direction;

        if(!ResolveLightWorldPlacement(world, light.type, position, direction))
        {
            return false;
        }

        if(light.type == LightType::Point)
        {
            markers.push_back({BuildPointLightWireframeModel(position, light.range), ColliderOverlayShape::Sphere,
                ColliderOverlayRole::Light, 0.0f});
            return true;
        }

        Matrix4 rigidWorld;

        if(!BuildLightRigidWorld(world, rigidWorld))
        {
            return false;
        }

        if(light.type == LightType::Directional)
        {
            markers.push_back({BuildDirectionalLightArrowsModel(rigidWorld), ColliderOverlayShape::Arrows, ColliderOverlayRole::Light,
                0.0f});
            return true;
        }

        // Area lights: the panel outline, its emission direction and its barn doors.
        if(light.type == LightType::Area)
        {
            for(const AreaLightWireframePart& part : BuildAreaLightWireframeModels(rigidWorld, light))
            {
                markers.push_back({part.model, AreaWireframeOverlayShape(part.shape), ColliderOverlayRole::Light, 0.0f});
            }

            return true;
        }

        markers.push_back({BuildSpotLightConeModel(rigidWorld, light.range, light.outerConeAngle), ColliderOverlayShape::Cone,
            ColliderOverlayRole::Light, 0.0f});

        if(light.innerConeAngle > 0.0f && light.innerConeAngle < light.outerConeAngle)
        {
            markers.push_back({BuildSpotLightConeModel(rigidWorld, light.range, light.innerConeAngle), ColliderOverlayShape::Cone,
                ColliderOverlayRole::Light, 0.0f});
        }

        return true;
    }
}

bool FileSceneRuntime::RefreshLightWireframeCache() const
{
    // ECS phase 8 (8k-3a): the Lights come from the registry (its generation is part of the key).
    if(!m_ecsShadow || !IsEcsRegistryCurrent())
    {
        return false;
    }

    const RenderSlotView objects(m_scene);
    const std::uint64_t generation = m_ecsShadow->Generation();
    std::vector<RenderObjectID> moved;
    const bool known = m_transformSystem && m_transformSystem->TakeWireframeChanges(moved);
    const bool sameInputs = m_lightWireframeCache && m_lightWireframeCache->scene == m_scene.GetIdentity() &&
        m_lightWireframeCache->structureRevision == m_scene.GetStructureRevision() &&
        m_lightWireframeCache->editRevision == m_fileScene.GetEditRevision() &&
        m_lightWireframeCache->registryGeneration == generation &&
        m_lightWireframeCache->entryBySlot.size() == objects.Count();
    const InPlaceStructureEdit& edit = m_lastInPlaceStructureEdit;
    const bool patchable = !sameInputs && m_lightWireframeCache && m_lightWireframeCache->scene == m_scene.GetIdentity() &&
        m_lightWireframeCache->structureRevision == edit.fromStructureRevision &&
        m_lightWireframeCache->editRevision == edit.fromEditRevision && m_scene.GetStructureRevision() == edit.toStructureRevision &&
        m_fileScene.GetEditRevision() == edit.toEditRevision && m_lightWireframeCache->entryBySlot.size() <= objects.Count() &&
        m_lightWireframeCache->registryGeneration == generation &&
        std::none_of(edit.addedSlots.begin(), edit.addedSlots.end(), [&](RenderObjectID slot)
        {
            const Ecs::Entity entity = GetSlotEntity(slot);
            return entity == Ecs::NullEntity || m_ecsShadow->Registry().Has<LightComponent>(entity);
        });

    if(patchable)
    {
        // The removed Lights leave; the rest keep their models and order. The added objects have no Light (an insertion with one
        // rebuilds); grown slots have no entry.
        LightWireframeCache& cache = *m_lightWireframeCache;
        cache.entryBySlot.resize(objects.Count(), -1);

        for(const RenderObjectID slot : edit.removedSlots)
        {
            if(slot < cache.entryBySlot.size() && cache.entryBySlot[slot] >= 0)
            {
                cache.entries[static_cast<std::size_t>(cache.entryBySlot[slot])].mapped = false;
                cache.entries[static_cast<std::size_t>(cache.entryBySlot[slot])].slot = objects.Count();
            }
        }

        std::erase_if(cache.entries, [&](const LightWireframeCache::Entry& entry) { return entry.slot >= objects.Count(); });
        std::fill(cache.entryBySlot.begin(), cache.entryBySlot.end(), -1);
        bool positioned = true;

        for(std::size_t entry = 0; positioned && entry < cache.entries.size(); ++entry)
        {
            LightWireframeCache::Entry& value = cache.entries[entry];
            positioned = !value.mapped || GetSlotEntity(value.slot) == value.entity;

            if(positioned && value.mapped)
            {
                cache.entryBySlot[value.slot] = static_cast<std::int32_t>(entry);
            }
        }

        if(positioned)
        {
            cache.structureRevision = m_scene.GetStructureRevision();
            cache.editRevision = m_fileScene.GetEditRevision();

            if(!known)
            {
                for(LightWireframeCache::Entry& value : cache.entries)
                {
                    value.dirty = true;
                }
            }
        }
        else
        {
            m_lightWireframeCache.reset();
        }
    }

    if(!patchable && !sameInputs)
    {
        // The registry's Lights in document order, all to build.
        LightWireframeCache cache;
        cache.scene = m_scene.GetIdentity();
        cache.structureRevision = m_scene.GetStructureRevision();
        cache.editRevision = m_fileScene.GetEditRevision();
        cache.registryGeneration = generation;
        cache.entryBySlot.assign(objects.Count(), -1);
        const auto& mapping = m_objectMapping.idToRuntimeIndex;

        ForEachAuthored(&SceneObjectDocument::light, "light wireframes", [&](const std::string& id, const LightComponent&)
        {
            LightWireframeCache::Entry entry;
            entry.id = id;
            entry.entity = m_ecsShadow->FindEntity(id);
            const auto found = mapping.find(id);
            entry.mapped = found != mapping.end() && found->second < objects.Count();
            entry.slot = entry.mapped ? found->second : objects.Count();

            if(entry.mapped)
            {
                cache.entryBySlot[entry.slot] = static_cast<std::int32_t>(cache.entries.size());
            }

            cache.entries.push_back(std::move(entry));
            return true;
        });

        m_lightWireframeCache = std::move(cache);
    }
    else if(sameInputs && !known)
    {
        for(LightWireframeCache::Entry& value : m_lightWireframeCache->entries)
        {
            value.dirty = true;
        }
    }

    if(!m_lightWireframeCache)
    {
        return false;
    }

    LightWireframeCache& cache = *m_lightWireframeCache;

    for(const RenderObjectID slot : moved)
    {
        if(slot < cache.entryBySlot.size() && cache.entryBySlot[slot] >= 0)
        {
            cache.entries[static_cast<std::size_t>(cache.entryBySlot[slot])].dirty = true;
        }
    }

    for(LightWireframeCache::Entry& entry : cache.entries)
    {
        if(!entry.dirty)
        {
            continue;
        }

        entry.dirty = false;
        entry.markers.clear();
        const LightComponent& light = m_ecsShadow->Registry().Get<LightComponent>(entry.entity);
        entry.componentValid = ValidateLightComponent(light);
        entry.enabled = light.enabled;
        entry.placed = false;

        if(entry.mapped)
        {
            const Matrix4 world = objects.GetPresentationTransform(entry.slot).currentModel;
            entry.origin = {world.m[0][3], world.m[1][3], world.m[2][3]};

            if(entry.componentValid)
            {
                entry.placed = BuildLightWireframeModels(world, light, entry.markers);
            }
        }
    }

    return true;
}

bool FileSceneRuntime::CaptureEditorLightWireframes(const Renderer& renderer, EditorColliderOverlay& overlay,
    std::span<const size_t> selectedRuntimeIndices, std::vector<std::string>& rejected, std::string& error) const
{
    if(!LightExtractionEnabled())
    {
        return CaptureEditorLightWireframesWhole(renderer, overlay, selectedRuntimeIndices, rejected, error);
    }

#ifndef NDEBUG
    // ECS phase 6 Debug compare: the cached build equals the whole build (run first, on a copy of the overlay).
    const bool compare = SceneEcsShadow::CheckEnabled();
    EditorColliderOverlay wholeOverlay;
    std::vector<std::string> wholeRejected;
    std::string wholeError;
    bool wholeResult = false;

    if(compare)
    {
        wholeOverlay = overlay;
        wholeResult = CaptureEditorLightWireframesWhole(renderer, wholeOverlay, selectedRuntimeIndices, wholeRejected, wholeError);
    }
#endif

    rejected.clear();
    error.clear();
    const bool ownsActiveRendererScene = renderer.m_scene->sceneResourceIdentity == m_scene.GetIdentity() && renderer.m_scene->sceneResourceLifetime != 0;
    bool result = false;

    if(m_archiveScene || std::this_thread::get_id() != m_ownerThread || !ownsActiveRendererScene)
    {
        error = "Light wireframes require the active editable scene.";
    }
    else if(overlay.scene != 0 && !overlay.Matches(m_scene, renderer.m_scene->sceneResourceLifetime))
    {
        error = "Light wireframes cannot join an overlay captured for another scene.";
    }
    else if(!RefreshLightWireframeCache())
    {
        return CaptureEditorLightWireframesWhole(renderer, overlay, selectedRuntimeIndices, rejected, error);
    }
    else
    {
        const LightWireframeCache& cache = *m_lightWireframeCache;
        const auto isSelected = [&](RenderObjectID slot)
        {
            return std::find(selectedRuntimeIndices.begin(), selectedRuntimeIndices.end(), slot) != selectedRuntimeIndices.end();
        };
        // The same budget as the whole build: the selected Lights and the nearest LightWireframeBudget others.
        constexpr std::size_t LightWireframeBudget = 1024;
        std::vector<std::uint8_t> chosen;

        if(cache.entries.size() > LightWireframeBudget)
        {
            const Matrix4& view = renderer.GetRecordedView();
            const Vector3 camera{
                -(view.m[0][0] * view.m[0][3] + view.m[1][0] * view.m[1][3] + view.m[2][0] * view.m[2][3]),
                -(view.m[0][1] * view.m[0][3] + view.m[1][1] * view.m[1][3] + view.m[2][1] * view.m[2][3]),
                -(view.m[0][2] * view.m[0][3] + view.m[1][2] * view.m[1][3] + view.m[2][2] * view.m[2][3])};
            std::vector<std::pair<float, std::size_t>> distances;
            distances.reserve(cache.entries.size());

            for(std::size_t entry = 0; entry < cache.entries.size(); ++entry)
            {
                const LightWireframeCache::Entry& value = cache.entries[entry];

                if(!value.mapped || isSelected(value.slot) || !IsLevelDrawn(value.id))
                {
                    continue;
                }

                const Vector3 offset{value.origin.x - camera.x, value.origin.y - camera.y, value.origin.z - camera.z};
                distances.emplace_back(offset.x * offset.x + offset.y * offset.y + offset.z * offset.z, entry);
            }

            chosen.assign(cache.entries.size(), 0);
            const std::size_t kept = (std::min)(LightWireframeBudget, distances.size());
            std::nth_element(distances.begin(), distances.begin() + static_cast<std::ptrdiff_t>(kept), distances.end());

            for(std::size_t index = 0; index < kept; ++index)
            {
                chosen[distances[index].second] = 1;
            }
        }

        std::vector<ColliderOverlayMarker> wireframes;
        std::vector<ColliderOverlayMarker> selectedWireframes;

        for(std::size_t entry = 0; entry < cache.entries.size(); ++entry)
        {
            const LightWireframeCache::Entry& value = cache.entries[entry];
            const bool selected = value.mapped && isSelected(value.slot);

            if((!chosen.empty() && !chosen[entry] && !selected) || !IsLevelDrawn(value.id))
            {
                continue;
            }

            if(!value.mapped || !value.componentValid || !value.placed)
            {
                rejected.push_back(GetAuthoredName(value.id));
                continue;
            }

            auto role = selected ? ColliderOverlayRole::LightSelected : ColliderOverlayRole::Light;

            if(!value.enabled)
            {
                role = ColliderOverlayRole::LightDisabled;
            }

            auto& target = selected ? selectedWireframes : wireframes;

            for(ColliderOverlayMarker marker : value.markers)
            {
                marker.role = role;
                target.push_back(marker);
            }
        }

        wireframes.insert(wireframes.end(), selectedWireframes.begin(), selectedWireframes.end());
        result = true;

        if(!wireframes.empty())
        {
            if(wireframes.size() > EditorColliderOverlay::MaxColliders - (std::min)(overlay.GetColliderCount(),
                EditorColliderOverlay::MaxColliders))
            {
                error = "Light wireframes exceed the Editor overlay capacity.";
                result = false;
            }
            else
            {
                if(overlay.scene == 0)
                {
                    overlay.scene = m_scene.GetIdentity();
                    overlay.structureRevision = m_scene.GetStructureRevision();
                    overlay.rendererLifetime = renderer.m_scene->sceneResourceLifetime;
                }

                overlay.lightWireframes = std::move(wireframes);
            }
        }
    }

#ifndef NDEBUG
    if(compare)
    {
        const auto sameMarkers = [](const std::vector<ColliderOverlayMarker>& left, const std::vector<ColliderOverlayMarker>& right)
        {
            return left.size() == right.size() && std::equal(left.begin(), left.end(), right.begin(),
                [](const ColliderOverlayMarker& a, const ColliderOverlayMarker& b)
                {
                    return std::memcmp(&a.colliderWorldTransform, &b.colliderWorldTransform, sizeof(Matrix4)) == 0 &&
                        a.shape == b.shape && a.role == b.role && a.halfCylinderHeightInRadii == b.halfCylinderHeightInRadii;
                });
        };

        if(result != wholeResult || error != wholeError || rejected != wholeRejected ||
            !sameMarkers(overlay.lightWireframes, wholeOverlay.lightWireframes))
        {
            SceneEcsShadow::ReportFailure("CaptureEditorLightWireframes", "the cached light wireframes differ from a whole build");
            m_lightWireframeCache.reset();
            overlay = std::move(wholeOverlay);
            rejected = std::move(wholeRejected);
            error = std::move(wholeError);
            return wholeResult;
        }
    }
#endif

    return result;
}

bool FileSceneRuntime::CaptureEditorLightWireframesWhole(const Renderer& renderer, EditorColliderOverlay& overlay,
    std::span<const size_t> selectedRuntimeIndices, std::vector<std::string>& rejected, std::string& error) const
{
    rejected.clear();
    error.clear();

    // Editor-only, owner-thread, current-renderer capture, as for collider overlays and frusta.
    const bool ownsActiveRendererScene = renderer.m_scene->sceneResourceIdentity == m_scene.GetIdentity() &&
        renderer.m_scene->sceneResourceLifetime != 0;

    if(m_archiveScene || std::this_thread::get_id() != m_ownerThread || !ownsActiveRendererScene)
    {
        error = "Light wireframes require the active editable scene.";
        return false;
    }

    if(overlay.scene != 0 && !overlay.Matches(m_scene, renderer.m_scene->sceneResourceLifetime))
    {
        error = "Light wireframes cannot join an overlay captured for another scene.";
        return false;
    }

    const RenderSlotView objects(m_scene);
    const auto& mapping = m_objectMapping.idToRuntimeIndex;
    // ECS phase 8 (8k-3a): the registry's Lights in document order.
    struct LightSource
    {
        std::string id;
        const LightComponent* light = nullptr;
    };
    std::vector<LightSource> lights;
    ForEachAuthored(&SceneObjectDocument::light, "light wireframes (whole)", [&](const std::string& id, const LightComponent& light)
    {
        lights.push_back({id, &light});
        return true;
    });
    std::vector<ColliderOverlayMarker> wireframes;
    // Selected wireframes (any style) draw last, so with equal depth they stay on top.
    std::vector<ColliderOverlayMarker> selectedWireframes;
    const auto isSelected = [&](RenderObjectID slot)
    {
        return std::find(selectedRuntimeIndices.begin(), selectedRuntimeIndices.end(), slot) != selectedRuntimeIndices.end();
    };

    // M3.5: with more Lights than LightWireframeBudget, only the selected Lights and the nearest LightWireframeBudget others
    // (to the viewport camera of the last recorded frame) are drawn, rather than tens of thousands of overlays nobody can
    // read. A cheap first pass ranks Lights by distance; the loop below then builds wireframes for the chosen ones only.
    // Below the budget every Light is drawn exactly as before.
    constexpr std::size_t LightWireframeBudget = 1024;
    std::vector<bool> chosen;
    const std::size_t lightCount = lights.size();

    if(lightCount > LightWireframeBudget)
    {
        // The camera position of a world-to-view matrix [R | t]: -R^T t.
        const Matrix4& view = renderer.GetRecordedView();
        const Vector3 camera{
            -(view.m[0][0] * view.m[0][3] + view.m[1][0] * view.m[1][3] + view.m[2][0] * view.m[2][3]),
            -(view.m[0][1] * view.m[0][3] + view.m[1][1] * view.m[1][3] + view.m[2][1] * view.m[2][3]),
            -(view.m[0][2] * view.m[0][3] + view.m[1][2] * view.m[1][3] + view.m[2][2] * view.m[2][3])};
        std::vector<std::pair<float, std::size_t>> distances;
        distances.reserve(lightCount);

        for(std::size_t index = 0; index < lights.size(); ++index)
        {
            const auto found = mapping.find(lights[index].id);

            if(found == mapping.end() || found->second >= objects.Count() || isSelected(found->second) ||
                !IsLevelDrawn(lights[index].id))
            {
                continue;
            }

            const Matrix4 world = objects.GetPresentationTransform(found->second).currentModel;
            const Vector3 offset{world.m[0][3] - camera.x, world.m[1][3] - camera.y, world.m[2][3] - camera.z};
            distances.emplace_back(offset.x * offset.x + offset.y * offset.y + offset.z * offset.z, index);
        }

        chosen.assign(lights.size(), false);
        const std::size_t kept = (std::min)(LightWireframeBudget, distances.size());
        std::nth_element(distances.begin(), distances.begin() + static_cast<std::ptrdiff_t>(kept), distances.end());

        for(std::size_t index = 0; index < kept; ++index)
        {
            chosen[distances[index].second] = true;
        }
    }

    for(std::size_t index = 0; index < lights.size(); ++index)
    {
        const LightComponent& light = *lights[index].light;
        const auto found = mapping.find(lights[index].id);
        const bool selected = found != mapping.end() && isSelected(found->second);

        // Not drawn (beyond the budget and not selected, or in a hidden level): not checked either.
        if((!chosen.empty() && !chosen[index] && !selected) || !IsLevelDrawn(lights[index].id))
        {
            continue;
        }

        if(found == mapping.end() || found->second >= objects.Count() || !ValidateLightComponent(light))
        {
            rejected.push_back(GetAuthoredName(lights[index].id));
            continue;
        }

        const Matrix4 world = objects.GetPresentationTransform(found->second).currentModel;
        auto role = selected ? ColliderOverlayRole::LightSelected : ColliderOverlayRole::Light;

        if(!light.enabled)
        {
            role = ColliderOverlayRole::LightDisabled;
        }

        auto& target = selected ? selectedWireframes : wireframes;

        // The same placement rules as lighting, so a Light that cannot illuminate never draws.
        Vector3 position;
        Vector3 direction;

        if(!ResolveLightWorldPlacement(world, light.type, position, direction))
        {
            rejected.push_back(GetAuthoredName(lights[index].id));
            continue;
        }

        if(light.type == LightType::Point)
        {
            target.push_back({BuildPointLightWireframeModel(position, light.range), ColliderOverlayShape::Sphere, role, 0.0f});
            continue;
        }

        Matrix4 rigidWorld;

        if(!BuildLightRigidWorld(world, rigidWorld))
        {
            rejected.push_back(GetAuthoredName(lights[index].id));
            continue;
        }

        if(light.type == LightType::Directional)
        {
            target.push_back({BuildDirectionalLightArrowsModel(rigidWorld), ColliderOverlayShape::Arrows, role, 0.0f});
            continue;
        }

        // Area lights: the panel outline, its emission direction and its barn doors.
        if(light.type == LightType::Area)
        {
            for(const AreaLightWireframePart& part : BuildAreaLightWireframeModels(rigidWorld, light))
            {
                target.push_back({part.model, AreaWireframeOverlayShape(part.shape), role, 0.0f});
            }

            continue;
        }

        target.push_back({BuildSpotLightConeModel(rigidWorld, light.range, light.outerConeAngle),
            ColliderOverlayShape::Cone, role, 0.0f});

        // The inner cone is drawn only when it is a distinct, visible cone inside the outer one.
        if(light.innerConeAngle > 0.0f && light.innerConeAngle < light.outerConeAngle)
        {
            target.push_back({BuildSpotLightConeModel(rigidWorld, light.range, light.innerConeAngle),
                ColliderOverlayShape::Cone, role, 0.0f});
        }
    }

    wireframes.insert(wireframes.end(), selectedWireframes.begin(), selectedWireframes.end());

    // A scene without drawable Lights never creates an overlay of its own.
    if(wireframes.empty())
    {
        return true;
    }

    if(wireframes.size() > EditorColliderOverlay::MaxColliders - (std::min)(overlay.GetColliderCount(),
        EditorColliderOverlay::MaxColliders))
    {
        error = "Light wireframes exceed the Editor overlay capacity.";
        return false;
    }

    if(overlay.scene == 0)
    {
        overlay.scene = m_scene.GetIdentity();
        overlay.structureRevision = m_scene.GetStructureRevision();
        overlay.rendererLifetime = renderer.m_scene->sceneResourceLifetime;
    }

    overlay.lightWireframes = std::move(wireframes);
    return true;
}
