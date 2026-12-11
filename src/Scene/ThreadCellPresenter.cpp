#include "Scene/ThreadCellPresenter.h"

#include "Core/Log.h"
#include "Ecs/Registry.h"
#include "Physics/PhysicsWorld.h"
#include "Scene/FileSceneAssetCatalog.h"
#include "Scene/FileSceneRuntime.h"
#include "Scene/SceneEcsComponents.h"
#include "Scene/SceneEcsShadow.h"
#include "Scene/ThreadSetGenerator.h"
#include "Scene/ThreadStrands.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <exception>

namespace
{
bool SameMatrix(const Matrix4& a, const Matrix4& b) noexcept
{
    return std::memcmp(a.m, b.m, sizeof(a.m)) == 0;
}

// A world matrix as a rigid pose and a scale (column lengths). Shear, which a non-uniformly scaled rotated parent can give, is
// dropped: the cells follow the rotation of the columns.
bool Decompose(const Matrix4& world, Physics::Pose& pose, Vector3& scale) noexcept
{
    float r[3][3];
    float lengths[3];

    for(int column = 0; column < 3; ++column)
    {
        const float x = world.m[0][column];
        const float y = world.m[1][column];
        const float z = world.m[2][column];
        lengths[column] = std::sqrt(x * x + y * y + z * z);

        if(!std::isfinite(lengths[column]) || lengths[column] < 1e-8f)
        {
            return false;
        }

        r[0][column] = x / lengths[column];
        r[1][column] = y / lengths[column];
        r[2][column] = z / lengths[column];
    }

    // Shepperd's method on the rotation part.
    Physics::Quaternion q;
    const float trace = r[0][0] + r[1][1] + r[2][2];

    if(trace > 0.0f)
    {
        const float s = std::sqrt(trace + 1.0f) * 2.0f;
        q.w = 0.25f * s;
        q.x = (r[2][1] - r[1][2]) / s;
        q.y = (r[0][2] - r[2][0]) / s;
        q.z = (r[1][0] - r[0][1]) / s;
    }
    else if(r[0][0] > r[1][1] && r[0][0] > r[2][2])
    {
        const float s = std::sqrt(1.0f + r[0][0] - r[1][1] - r[2][2]) * 2.0f;
        q.w = (r[2][1] - r[1][2]) / s;
        q.x = 0.25f * s;
        q.y = (r[0][1] + r[1][0]) / s;
        q.z = (r[0][2] + r[2][0]) / s;
    }
    else if(r[1][1] > r[2][2])
    {
        const float s = std::sqrt(1.0f + r[1][1] - r[0][0] - r[2][2]) * 2.0f;
        q.w = (r[0][2] - r[2][0]) / s;
        q.x = (r[0][1] + r[1][0]) / s;
        q.y = 0.25f * s;
        q.z = (r[1][2] + r[2][1]) / s;
    }
    else
    {
        const float s = std::sqrt(1.0f + r[2][2] - r[0][0] - r[1][1]) * 2.0f;
        q.w = (r[1][0] - r[0][1]) / s;
        q.x = (r[0][2] + r[2][0]) / s;
        q.y = (r[1][2] + r[2][1]) / s;
        q.z = 0.25f * s;
    }

    const float length = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);

    if(!std::isfinite(length) || length < 1e-6f)
    {
        return false;
    }

    q = {q.x / length, q.y / length, q.z / length, q.w / length};
    pose.position = {world.m[0][3], world.m[1][3], world.m[2][3]};
    pose.orientation = q;
    scale = {lengths[0], lengths[1], lengths[2]};
    return std::isfinite(pose.position.x) && std::isfinite(pose.position.y) && std::isfinite(pose.position.z);
}

// The object's presented world (its render slot's current model), or none when it has no live slot.
std::optional<Matrix4> ObjectWorld(FileSceneRuntime& runtime, const Ecs::Registry& registry, Ecs::Entity owner)
{
    const auto* held = registry.TryGet<SceneEcs::RenderSlot>(owner);
    const Scene& scene = runtime.GetScene();

    if(!held || held->slot >= scene.GetSlots().Count() || !scene.IsSlotLive(held->slot))
    {
        return std::nullopt;
    }

    return scene.GetSlots().GetUnswayedPresentationModel(held->slot);
}

std::string CellName(const std::string& owner, const Threads::CellKey& key)
{
    return owner + " (threads " + std::to_string(key.x) + ", " + std::to_string(key.y) + ", " + std::to_string(key.z) + ")";
}
} // namespace

void ThreadCellPresenter::Reset(FileSceneRuntime* runtime, Renderer* renderer) noexcept
{
    if(runtime && renderer && runtime->GetRuntimeIdentity() == m_runtimeIdentity && runtime->GetEcsShadow() &&
        runtime->GetEcsShadow()->Generation() == m_shadowGeneration)
    {
        for(const Set& set : m_sets)
        {
            for(const Cell& cell : set.cells)
            {
                ReleaseCell(*runtime, *renderer, cell);
            }
        }
    }

    m_sets.clear();
    m_statistics = {};
}

std::optional<std::size_t> ThreadCellPresenter::OwnerRenderSlot(const FileSceneRuntime& runtime, std::size_t slot) const noexcept
{
    const SceneEcsShadow* shadow = runtime.GetEcsShadow();
    const std::optional<Ecs::Entity> owner = OwnerOfSlot(slot);

    if(!owner || !shadow || runtime.GetRuntimeIdentity() != m_runtimeIdentity || shadow->Generation() != m_shadowGeneration)
    {
        return std::nullopt;
    }

    const auto* held = shadow->Registry().TryGet<SceneEcs::RenderSlot>(*owner);
    return held ? std::optional<std::size_t>(held->slot) : std::nullopt;
}

std::optional<Ecs::Entity> ThreadCellPresenter::OwnerOfSlot(std::size_t slot) const noexcept
{
    for(const Set& set : m_sets)
    {
        for(const Cell& cell : set.cells)
        {
            if(cell.slot == slot)
            {
                return set.owner;
            }
        }
    }

    return std::nullopt;
}

void ThreadCellPresenter::ReleaseCell(FileSceneRuntime& runtime, Renderer& renderer, const Cell& cell) noexcept
{
    SceneEcsShadow* shadow = runtime.GetEcsShadow();

    // The slot rests until the last submitted frame completes; the entity goes now (the slot no longer names it).
    runtime.ReleaseRuntimeSlot(cell.slot, FileSceneRuntime::LastSubmissionFence(renderer), &renderer);

    if(shadow && shadow->IsRuntimeEntity(cell.entity))
    {
        shadow->DestroyRuntimeEntity(cell.entity);
    }
}

bool ThreadCellPresenter::PoseCells(FileSceneRuntime& runtime, Set& set, const Matrix4& world)
{
    Physics::Pose pose;
    Vector3 scale;

    if(!Decompose(world, pose, scale))
    {
        return true;
    }

    const auto similar = [](float a, float b) { return std::fabs(a - b) <= 1e-5f * (std::max)(1.0f, std::fabs(b)); };

    if(!set.cells.empty() && !(similar(scale.x, set.scale.x) && similar(scale.y, set.scale.y) && similar(scale.z, set.scale.z)))
    {
        return false;
    }

    for(const Cell& cell : set.cells)
    {
        runtime.PresentRuntimeSlot(cell.slot, pose);
    }

    set.world = world;
    set.posed = true;
    return true;
}

bool ThreadCellPresenter::Regenerate(FileSceneRuntime& runtime, FileSceneAssetCatalog& catalog, Renderer& renderer, Set& set,
    const ThreadSetComponent& component)
{
    const auto start = std::chrono::steady_clock::now();
    SceneEcsShadow* shadow = runtime.GetEcsShadow();
    Ecs::Registry& registry = shadow->MutableRegistry();

    // 1. Geometry, on the CPU: threads, tubes, cells, and one catalog mesh per cell (an unchanged cell finds its mesh again).
    std::vector<Threads::CellMesh> cells;
    std::vector<std::string> materials;
    std::size_t threadCount = 0;

    if(component.enabled)
    {
        std::string error;

        if(!Threads::ValidateThreadSetData(component.data, error))
        {
            Log::Warning("Thread Set is not drawn: " + error);
        }
        else
        {
            // The same cells Build Game bakes (Threads::BuildSetCells), with the settled shapes when the sidecar matches.
            std::string unsettled;
            cells = Threads::BuildSetCells(component.data, catalog.GetProjectRoot(), materials, &threadCount, &unsettled);

            if(!unsettled.empty())
            {
                Log::Info("Thread Set drawn unsettled: " + unsettled);
            }
        }
    }

    std::vector<std::string> references(cells.size());

    for(std::size_t i = 0; i < cells.size(); ++i)
    {
        ImportedMesh geometry;
        geometry.vertices = std::move(cells[i].vertices);
        geometry.indices = std::move(cells[i].indices);
        geometry.metadata = cells[i].metadata;
        geometry.boundsMin = cells[i].boundsMin;
        geometry.boundsMax = cells[i].boundsMax;
        Threads::AttachCellWind(cells[i], geometry);
        std::string error;
        const std::optional<std::string> reference = catalog.RegisterGeneratedMesh(std::move(geometry), &error, cells[i].widening);

        if(!reference)
        {
            Log::Warning("A Thread Set cell is not drawn: " + error);
            continue;
        }

        references[i] = *reference;
    }

    // 2. Cells kept (same key and geometry), cells released, cells to create.
    std::vector<Cell> kept;
    std::vector<std::size_t> created;

    for(std::size_t i = 0; i < cells.size(); ++i)
    {
        if(references[i].empty())
        {
            continue;
        }

        const auto existing = std::ranges::find_if(set.cells, [&](const Cell& cell)
        {
            return cell.key == cells[i].key && cell.reference == references[i];
        });

        if(existing != set.cells.end())
        {
            kept.push_back(*existing);
            existing->reference.clear();
        }
        else
        {
            created.push_back(i);
        }
    }

    // Free slots for the new cells first (a structural growth, refused while a transaction is pending): nothing changes until
    // they are there.
    std::string error;

    if(!created.empty() && runtime.RuntimeSlotCapacity(renderer) < created.size() &&
        !runtime.ReserveRuntimeSlots(renderer, created.size(), error))
    {
        return false;
    }

    for(const Cell& cell : set.cells)
    {
        if(!cell.reference.empty())
        {
            ReleaseCell(runtime, renderer, cell);
        }
    }

    set.cells = std::move(kept);

    // 3. New cells: a runtime entity in the owner's level with a MeshRenderer naming the cell mesh and the slot materials, a
    // runtime slot posed at the owner's world, presented pending (the spawn residency draws it once its materials are admitted).
    const auto* level = registry.TryGet<SceneEcs::LevelOwner>(set.owner);
    const auto* name = registry.TryGet<SceneEcs::Name>(set.owner);
    const std::uint32_t levelIndex = level ? level->levelIndex : 0;
    const std::string ownerName = name ? name->value : std::string("Thread Set");

    for(const std::size_t i : created)
    {
        Cell cell;
        cell.key = cells[i].key;
        cell.reference = references[i];
        cell.threads = cells[i].threadCount;
        cell.triangles = static_cast<std::uint32_t>(cells[i].metadata.submeshes.empty() ? 0 :
            (cells[i].metadata.submeshes.back().firstIndex + cells[i].metadata.submeshes.back().indexCount) / 3);

        try
        {
            cell.entity = shadow->CreateRuntimeEntity(levelIndex, "threads-" + std::to_string(m_nextGuid++), CellName(ownerName, cell.key));
            SceneEcs::MeshRenderer meshRenderer;
            meshRenderer.meshReference = cell.reference;

            for(std::size_t slot = 0; slot < cells[i].materials.size(); ++slot)
            {
                const std::string& material = materials[cells[i].materials[slot]];

                if(!material.empty())
                {
                    meshRenderer.materialSlotBindings.emplace_back(cells[i].metadata.materialSlots[slot].id, material);
                }
            }

            std::ranges::sort(meshRenderer.materialSlotBindings);
            registry.Add(cell.entity, std::move(meshRenderer));
        }
        catch(const std::exception& exception)
        {
            Log::Warning(std::string("A Thread Set cell entity could not be made: ") + exception.what());

            if(cell.entity != Ecs::NullEntity)
            {
                shadow->DestroyRuntimeEntity(cell.entity);
            }

            continue;
        }

        Transform placement;
        Physics::Pose pose;
        const std::optional<Matrix4> world = ObjectWorld(runtime, registry, set.owner);
        const bool decomposed = world && Decompose(*world, pose, placement.scale);
        set.scale = placement.scale;
        const std::optional<std::size_t> slot = runtime.TakeRuntimeSlot(cell.entity, placement);

        if(!slot)
        {
            Log::Warning("A Thread Set cell found no free render slot.");
            shadow->DestroyRuntimeEntity(cell.entity);
            continue;
        }

        cell.slot = *slot;

        if(decomposed)
        {
            runtime.PresentRuntimeSlot(cell.slot, pose);
        }

        // Admitted materials: pending now. Otherwise the spawn prerequisites admit them first.
        bool admitted = true;
        const auto& meshRenderer = registry.Get<SceneEcs::MeshRenderer>(cell.entity);

        for(const auto& [slotID, material] : meshRenderer.materialSlotBindings)
        {
            admitted = admitted && catalog.FindPublishedMaterial(material, renderer);
        }

        std::string pendingError;
        const bool presented = admitted ? runtime.PresentRuntimeSlotPending(cell.slot, catalog, pendingError) :
            runtime.AwaitRuntimeSlotBinding(cell.slot, pendingError);

        if(!presented)
        {
            Log::Warning("A Thread Set cell cannot be drawn: " + pendingError);
            ReleaseCell(runtime, renderer, cell);
            continue;
        }

        set.cells.push_back(std::move(cell));
    }

    set.component = component;
    set.posed = false;
    m_statistics.lastGenerationMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    (void)threadCount;
    return true;
}

void ThreadCellPresenter::Advance(FileSceneRuntime& runtime, FileSceneAssetCatalog& catalog, Renderer& renderer, bool mayRestructure)
{
    SceneEcsShadow* shadow = runtime.GetEcsShadow();

    if(!shadow || catalog.IsArchiveActivation())
    {
        m_sets.clear();
        m_statistics = {};
        return;
    }

    // A new scene: its slots are not ours to release. A rebuilt registry dropped our entities: release their slots (the slot
    // numbers are still ours) and start again.
    if(runtime.GetRuntimeIdentity() != m_runtimeIdentity)
    {
        m_sets.clear();
        m_runtimeIdentity = runtime.GetRuntimeIdentity();
        m_shadowGeneration = shadow->Generation();
    }
    else if(shadow->Generation() != m_shadowGeneration)
    {
        for(const Set& set : m_sets)
        {
            for(const Cell& cell : set.cells)
            {
                runtime.ReleaseRuntimeSlot(cell.slot, FileSceneRuntime::LastSubmissionFence(renderer), &renderer);
            }
        }

        m_sets.clear();
        m_shadowGeneration = shadow->Generation();
    }

    // Every Thread Set in the registry, against what was presented.
    Ecs::Registry& registry = shadow->MutableRegistry();
    const auto* pool = registry.Pool<ThreadSetComponent>();
    std::vector<std::pair<Ecs::Entity, const ThreadSetComponent*>> present;

    if(pool)
    {
        const auto entities = pool->Entities();
        const auto values = pool->Values();

        for(std::size_t i = 0; i < entities.size(); ++i)
        {
            if(!shadow->IsRuntimeEntity(entities[i]))
            {
                present.emplace_back(entities[i], &values[i]);
            }
        }
    }

    // Sets whose object is gone (deleted, or its component removed).
    for(auto set = m_sets.begin(); mayRestructure && set != m_sets.end();)
    {
        const bool alive = std::ranges::any_of(present, [&](const auto& entry) { return entry.first == set->owner; });

        if(alive)
        {
            ++set;
            continue;
        }

        for(const Cell& cell : set->cells)
        {
            ReleaseCell(runtime, renderer, cell);
        }

        set = m_sets.erase(set);
    }

    // Copies first: regeneration adds components, which may move the pool's values.
    std::vector<std::pair<Ecs::Entity, ThreadSetComponent>> work;

    for(const auto& [entity, component] : present)
    {
        const auto set = std::ranges::find_if(m_sets, [&](const Set& candidate) { return candidate.owner == entity; });

        if(mayRestructure && (set == m_sets.end() || set->retry || !(set->component == *component)))
        {
            work.emplace_back(entity, *component);
        }
    }

    for(auto& [entity, component] : work)
    {
        auto set = std::ranges::find_if(m_sets, [&](const Set& candidate) { return candidate.owner == entity; });

        if(set == m_sets.end())
        {
            m_sets.push_back(Set{});
            set = std::prev(m_sets.end());
            set->owner = entity;
        }

        set->retry = !Regenerate(runtime, catalog, renderer, *set, component);
    }

    // Cells follow their owner's presented world.
    m_statistics = Statistics{m_sets.size(), 0, 0, 0, m_statistics.lastGenerationMs};

    for(Set& set : m_sets)
    {
        const std::optional<Matrix4> world = ObjectWorld(runtime, registry, set.owner);

        if(world && (!set.posed || !SameMatrix(*world, set.world)) && !PoseCells(runtime, set, *world))
        {
            // The scale changed (a slot keeps the scale it was taken with): new slots next frame.
            for(const Cell& cell : set.cells)
            {
                ReleaseCell(runtime, renderer, cell);
            }

            set.cells.clear();
            set.retry = true;
        }

        for(const Cell& cell : set.cells)
        {
            ++m_statistics.cells;
            m_statistics.threads += cell.threads;
            m_statistics.triangles += cell.triangles;
        }
    }
}
