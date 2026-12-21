// Decal phase P3 (DC9): the runtime decal ring. Decals a running game spawns live here, apart from the scene's authored decals:
// they are not scene objects, have no undo and are gone when the game stops. Every operation visits only the decals it changes
// (a spawn, a fade, a level's reveal or unload), never the whole ring.
#include "Scene/FileSceneRuntime.h"
#include "Core/Log.h"
#include "Scene/FileSceneAssetCatalog.h"
#include "assets/AssetRecord.h"
#include "assets/ProjectAssetRegistry.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>

namespace
{
    // Once the ring is full each spawn evicts its oldest decal. Decals this many spawns ahead of the cursor start fading then,
    // so the one a spawn finally replaces has (usually) faded out already.
    constexpr std::uint32_t EvictionLead = 256;
    constexpr float EvictionFadeSeconds = 0.5f;
    // A fading decal is handed to the renderer again only when its opacity moved by a step (record rewrites, not every frame).
    constexpr float FadeOpacityStep = 1.0f / 32.0f;

    constexpr std::uint32_t HandleSlot(std::uint64_t handle)
    {
        return static_cast<std::uint32_t>(handle & 0xFFFFFFFFull) - 1u;
    }

    constexpr std::uint32_t HandleGeneration(std::uint64_t handle)
    {
        return static_cast<std::uint32_t>(handle >> 32);
    }

    float FadeFactor(double clock, double start, double end)
    {
        if(end <= start)
        {
            return 0.0f;
        }

        return static_cast<float>(std::clamp(1.0 - (clock - start) / (end - start), 0.0, 1.0));
    }

    float QuantizedOpacity(float opacity)
    {
        return std::round(opacity / FadeOpacityStep) * FadeOpacityStep;
    }
}

bool FileSceneRuntime::RuntimeDecalWorld(const Vector3& position, const Vector3& normal, float size, float rotation,
    Matrix4& world)
{
    if(normal.Length() < 1e-6f || !(size > 0.0f) || !std::isfinite(position.x + position.y + position.z) ||
        !std::isfinite(rotation))
    {
        return false;
    }

    // Local +Z along the normal (the decal projects along -Z, into the surface); +Y upright on walls, along world +Z on floors.
    const Vector3 axisZ = normal.Normalized();
    const Vector3 reference = std::abs(axisZ.y) < 0.95f ? Vector3(0.0f, 1.0f, 0.0f) : Vector3(0.0f, 0.0f, 1.0f);
    const Vector3 uprightY = (reference - axisZ * Vector3::Dot(axisZ, reference)).Normalized();
    const Vector3 uprightX = Vector3::Cross(uprightY, axisZ);
    const Vector3 axisX = uprightX * std::cos(rotation) + uprightY * std::sin(rotation);
    const Vector3 axisY = uprightY * std::cos(rotation) - uprightX * std::sin(rotation);
    const float depth = (std::max)(size * 0.5f, 0.1f);
    const Vector3 columns[3] = {axisX * size, axisY * size, axisZ * depth};
    world = Matrix4::Identity();

    for(int column = 0; column < 3; ++column)
    {
        world.m[0][column] = columns[column].x;
        world.m[1][column] = columns[column].y;
        world.m[2][column] = columns[column].z;
    }

    world.m[0][3] = position.x;
    world.m[1][3] = position.y;
    world.m[2][3] = position.z;
    return true;
}

std::uint64_t FileSceneRuntime::SpawnRuntimeDecal(const RuntimeDecalSpawn& spawn)
{
    RuntimeDecalPool& pool = m_runtimeDecals;
    const SceneLevels::LevelRow* level = m_levelTable.Find(spawn.owner);

    if(spawn.material.empty() || (spawn.owner != 0 && (!level || !m_levelTable.IsLoaded(spawn.owner))))
    {
        return 0;
    }

    if(pool.slots.empty())
    {
        pool.slots.resize(RuntimeDecalCapacity);
    }

    const std::uint32_t slot = pool.cursor;

    // The ring is full: its oldest decal leaves now (it began fading EvictionLead spawns ago).
    if(pool.slots[slot].alive)
    {
        RemoveRuntimeDecal(slot);
    }

    RuntimeDecal& decal = pool.slots[slot];
    const std::uint32_t generation = decal.generation + 1;
    // The slot's entries in `changed` and `fading` stay valid for the new decal (each slot is listed at most once).
    const bool queued = decal.queued;
    const bool listedFading = decal.listedFading;
    decal = RuntimeDecal{};
    decal.generation = generation;
    decal.queued = queued;
    decal.listedFading = listedFading;
    decal.alive = true;
    decal.spawn = spawn;
    decal.expires = spawn.lifetime > 0.0f ? pool.clock + spawn.lifetime : std::numeric_limits<double>::infinity();
    decal.instance.key = DecalInstanceKey("runtime-decal/" + std::to_string(slot) + "/" + std::to_string(generation));
    ++pool.live;
    pool.byOwner[spawn.owner].insert(slot);

    if(!pool.ownerDrawn.contains(spawn.owner))
    {
        pool.ownerDrawn[spawn.owner] = !level || level->Drawn();
    }

    if(spawn.lifetime > 0.0f)
    {
        pool.deadlines.emplace(decal.expires, std::pair(slot, generation));
    }

    QueueRuntimeDecal(slot);
    pool.cursor = (pool.cursor + 1) % RuntimeDecalCapacity;

    const std::uint32_t ahead = (pool.cursor + EvictionLead) % RuntimeDecalCapacity;

    if(pool.slots[ahead].alive && !pool.slots[ahead].fading)
    {
        StartRuntimeDecalFade(ahead, EvictionFadeSeconds);
    }

    return (static_cast<std::uint64_t>(generation) << 32) | (std::uint64_t{slot} + 1);
}

bool FileSceneRuntime::IsRuntimeDecalAlive(std::uint64_t handle) const
{
    const std::uint32_t slot = HandleSlot(handle);
    const RuntimeDecalPool& pool = m_runtimeDecals;
    return handle != 0 && slot < pool.slots.size() && pool.slots[slot].alive && pool.slots[slot].generation == HandleGeneration(handle);
}

bool FileSceneRuntime::FadeRuntimeDecal(std::uint64_t handle, float seconds)
{
    if(!IsRuntimeDecalAlive(handle))
    {
        return false;
    }

    const std::uint32_t slot = HandleSlot(handle);

    if(!(seconds > 0.0f))
    {
        RemoveRuntimeDecal(slot);
        return true;
    }

    StartRuntimeDecalFade(slot, seconds);
    return true;
}

void FileSceneRuntime::StartRuntimeDecalFade(std::uint32_t slot, float seconds) const
{
    RuntimeDecalPool& pool = m_runtimeDecals;
    RuntimeDecal& decal = pool.slots[slot];
    const double end = pool.clock + seconds;

    // A fade already under way ends no later than it would have.
    if(decal.fading && decal.fadeEnd <= end)
    {
        return;
    }

    const float current = decal.fading ? FadeFactor(pool.clock, decal.fadeStart, decal.fadeEnd) : 1.0f;
    // A shorter fade starts from the opacity the decal shows now.
    decal.fadeStart = end - seconds / (std::max)(current, 1e-3f);
    decal.fadeEnd = end;

    decal.fading = true;

    if(!decal.listedFading)
    {
        decal.listedFading = true;
        pool.fading.push_back(slot);
    }
}

void FileSceneRuntime::AdvanceRuntimeDecals(double deltaSeconds)
{
    RuntimeDecalPool& pool = m_runtimeDecals;

    if(pool.live == 0)
    {
        return;
    }

    pool.clock += (std::max)(deltaSeconds, 0.0);

    while(!pool.deadlines.empty() && pool.deadlines.begin()->first <= pool.clock)
    {
        const auto [slot, generation] = pool.deadlines.begin()->second;
        pool.deadlines.erase(pool.deadlines.begin());
        const RuntimeDecal& decal = pool.slots[slot];

        if(decal.alive && decal.generation == generation)
        {
            StartRuntimeDecalFade(slot, decal.spawn.fadeSeconds);
        }
    }

    std::vector<std::uint32_t> stillFading;

    for(const std::uint32_t slot : pool.fading)
    {
        RuntimeDecal& decal = pool.slots[slot];

        if(!decal.alive || !decal.fading)
        {
            decal.listedFading = false;
            continue;
        }

        const float factor = FadeFactor(pool.clock, decal.fadeStart, decal.fadeEnd);

        if(factor <= 0.0f)
        {
            decal.listedFading = false;
            RemoveRuntimeDecal(slot);
            continue;
        }

        stillFading.push_back(slot);
        const float opacity = QuantizedOpacity(decal.spawn.opacity * factor);

        if(decal.published && opacity != decal.instance.opacity)
        {
            QueueRuntimeDecal(slot);
        }
    }

    pool.fading = std::move(stillFading);
}

void FileSceneRuntime::QueueRuntimeDecal(std::uint32_t slot) const
{
    RuntimeDecal& decal = m_runtimeDecals.slots[slot];

    if(!decal.queued)
    {
        decal.queued = true;
        m_runtimeDecals.changed.push_back(slot);
    }
}

void FileSceneRuntime::RemoveRuntimeDecal(std::uint32_t slot) const
{
    RuntimeDecalPool& pool = m_runtimeDecals;
    RuntimeDecal& decal = pool.slots[slot];

    if(!decal.alive)
    {
        return;
    }

    if(decal.published)
    {
        pool.removals.push_back(decal.instance.key);
    }

    const auto owner = pool.byOwner.find(decal.spawn.owner);

    if(owner != pool.byOwner.end())
    {
        owner->second.erase(slot);

        if(owner->second.empty())
        {
            pool.byOwner.erase(owner);
            pool.ownerDrawn.erase(decal.spawn.owner);
        }
    }

    // Entries in `changed`, `fading`, `waiting` and `deadlines` find it dead (or a newer generation) and pass over it.
    decal.alive = false;
    decal.published = false;
    decal.fading = false;
    --pool.live;
}

void FileSceneRuntime::ClearRuntimeDecals()
{
    RuntimeDecalPool& pool = m_runtimeDecals;

    for(const auto& [owner, slots] : std::map(pool.byOwner))
    {
        for(const std::uint32_t slot : slots)
        {
            RemoveRuntimeDecal(slot);
        }
    }

    for(RuntimeDecal& decal : pool.slots)
    {
        decal.listedFading = false;
    }

    pool.cursor = 0;
    pool.clock = 0.0;
    pool.fading.clear();
    pool.deadlines.clear();
    pool.waiting.clear();
}

void FileSceneRuntime::CollectSavedRuntimeDecals(std::uint32_t owner, std::vector<RuntimeDecalSpawn>& decals) const
{
    const RuntimeDecalPool& pool = m_runtimeDecals;
    const DecalMaterialLibrary& library = m_decalMaterialLibrary;
    const auto found = pool.byOwner.find(owner);

    if(found == pool.byOwner.end())
    {
        return;
    }

    for(const std::uint32_t slot : found->second)
    {
        const RuntimeDecal& decal = pool.slots[slot];
        // Only a resolved material says whether it is kept (one still loading is not).
        const bool saved = decal.materialRow < library.saveRuntimeDecals.size() && library.saveRuntimeDecals[decal.materialRow] != 0;

        if(!saved || decal.fading)
        {
            continue;
        }

        RuntimeDecalSpawn kept = decal.spawn;
        kept.lifetime = std::isinf(decal.expires) ? 0.0f : static_cast<float>((std::max)(decal.expires - pool.clock, 0.01));
        decals.push_back(std::move(kept));
    }
}

bool FileSceneRuntime::PrepareRuntimeDecal(std::uint32_t slot, FileSceneAssetCatalog& catalog,
    const std::filesystem::path& projectRoot, const ProjectAssetRegistry& registry, DecalCaptureFailures& failures) const
{
    RuntimeDecalPool& pool = m_runtimeDecals;
    RuntimeDecal& decal = pool.slots[slot];

    // A project path becomes its asset reference once (saved games then keep the reference).
    if(!decal.spawn.material.starts_with("asset:"))
    {
        const AssetRecord* record = registry.FindByPath(decal.spawn.material);
        decal.spawn.material = record ? record->id.ToReference() : "asset:missing/" + decal.spawn.material;
    }

    std::uint32_t row = 0;
    bool loading = false;
    std::string error;

    if(!ResolveDecalMaterial(decal.spawn.material, catalog, projectRoot, registry, row, loading, error))
    {
        if(loading)
        {
            pool.waiting.push_back(slot);
            return false;
        }

        if(failures.count++ == 0)
        {
            failures.first = "runtime decal material " + decal.spawn.material + ": " + error;
        }

        RemoveRuntimeDecal(slot);
        return false;
    }

    const DecalMaterialLibrary& library = m_decalMaterialLibrary;
    const float factor = decal.fading ? FadeFactor(pool.clock, decal.fadeStart, decal.fadeEnd) : 1.0f;
    DecalInstance& instance = decal.instance;
    decal.materialRow = row;
    instance.owner = decal.spawn.owner;
    instance.world = decal.spawn.world;
    instance.priority = decal.spawn.priority;
    instance.receiverMask = decal.spawn.receiverMask;
    instance.opacity = decal.fading ? QuantizedOpacity(decal.spawn.opacity * factor) : decal.spawn.opacity;
    instance.materialRow = row;
    instance.blendMode = library.blendModes[row];
    const auto drawn = pool.ownerDrawn.find(decal.spawn.owner);
    instance.visible = drawn == pool.ownerDrawn.end() || drawn->second;
    // Runtime decals never move, so they join the static cell hash (which adds and removes only their own cells); the small
    // dynamic hash stays for decals attached to moving objects.
    instance.dynamic = false;
    return true;
}

void FileSceneRuntime::CaptureRuntimeDecals(DecalFrameInput& frame, bool full, FileSceneAssetCatalog& catalog,
    const std::filesystem::path& projectRoot, const ProjectAssetRegistry& registry, DecalCaptureFailures& failures) const
{
    RuntimeDecalPool& pool = m_runtimeDecals;
    const DecalMaterialLibrary& library = m_decalMaterialLibrary;

    if(pool.slots.empty())
    {
        return;
    }

    // Levels that unloaded take their decals; levels revealed or hidden show or hide theirs (visited per owning level).
    const std::uint64_t structure = m_scene.GetStructureRevision();

    if(pool.observedReveal != m_levelRevealRevision || pool.observedStructure != structure)
    {
        pool.observedReveal = m_levelRevealRevision;
        pool.observedStructure = structure;

        std::vector<std::uint32_t> owners;

        for(const auto& [owner, slots] : pool.byOwner)
        {
            owners.push_back(owner);
        }

        for(const std::uint32_t owner : owners)
        {
            const SceneLevels::LevelRow* level = m_levelTable.Find(owner);

            if(owner != 0 && (!level || !m_levelTable.IsLoaded(owner)))
            {
                // Removing edits the owner's set: walk a copy.
                for(const std::uint32_t slot : std::set(pool.byOwner[owner]))
                {
                    RemoveRuntimeDecal(slot);
                }

                continue;
            }

            const bool drawn = !level || level->Drawn();

            if(pool.ownerDrawn[owner] != drawn)
            {
                pool.ownerDrawn[owner] = drawn;

                for(const std::uint32_t slot : pool.byOwner[owner])
                {
                    QueueRuntimeDecal(slot);
                }
            }
        }
    }

    // Decals whose material turned ready (or failed) since: they join (or leave) now.
    if(pool.readySerial != library.readySerial)
    {
        pool.readySerial = library.readySerial;
        std::vector<std::uint32_t> waiting = std::move(pool.waiting);
        pool.waiting.clear();

        for(const std::uint32_t slot : waiting)
        {
            if(pool.slots[slot].alive)
            {
                QueueRuntimeDecal(slot);
            }
        }
    }

    if(full)
    {
        // The complete set: every live decal (materials may have reloaded, so each resolves again).
        for(std::uint32_t slot = 0; slot < pool.slots.size(); ++slot)
        {
            pool.slots[slot].queued = false;
            pool.slots[slot].published = false;
        }

        pool.changed.clear();
        pool.removals.clear();
        pool.waiting.clear();

        for(const auto& [owner, slots] : std::map(pool.byOwner))
        {
            for(const std::uint32_t slot : slots)
            {
                if(PrepareRuntimeDecal(slot, catalog, projectRoot, registry, failures))
                {
                    pool.slots[slot].published = true;
                    frame.decals.push_back(pool.slots[slot].instance);
                }
            }
        }

        return;
    }

    std::vector<std::uint32_t> changed = std::move(pool.changed);
    pool.changed.clear();

    for(const std::uint32_t slot : changed)
    {
        RuntimeDecal& decal = pool.slots[slot];
        decal.queued = false;

        if(decal.alive && PrepareRuntimeDecal(slot, catalog, projectRoot, registry, failures))
        {
            decal.published = true;
            frame.decals.push_back(decal.instance);
        }
    }

    frame.removals.insert(frame.removals.end(), pool.removals.begin(), pool.removals.end());
    pool.removals.clear();
}
