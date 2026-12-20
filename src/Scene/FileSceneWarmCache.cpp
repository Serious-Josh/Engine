// Memory expansion phase C: per-level asset references and the warm cache (FileSceneAssetCatalog.h, World streaming design
// §7.1-7.2). Engine thread only.
#include "Scene/FileSceneAssetCatalog.h"
#include "Scene/Scene.h"
#include "Renderer/Renderer.h"
#include "Renderer/MemoryBudget.h"
#include "Core/Log.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <string>
#include <unordered_set>

namespace
{
    // Evictions per frame at most: each may shut down a mesh's buffers or prune a material's textures.
    constexpr std::size_t kWarmEvictionsPerFrame = 8;
    // Frames between sweeps while entries over the limit are blocked (renderer state still names them).
    constexpr std::uint64_t kWarmBlockedRetryFrames = 30;
    // The cap without a DXGI budget.
    constexpr std::uint64_t kWarmCacheDefaultBytes = 512ull << 20;

    // The asset ID of a project reference; empty for built-in, generated or malformed references.
    std::string ReferenceID(const std::string& reference)
    {
        const auto id = AssetID::ParseReference(reference);
        return id && id->ToReference() == reference ? id->ToString() : std::string{};
    }

    void Add(std::map<std::string, std::uint32_t, std::less<>>& aggregate, const std::string& reference, std::uint32_t count)
    {
        aggregate[reference] += count;
    }

    // Returns true when the count reached 0 (the reference is erased).
    bool Subtract(std::map<std::string, std::uint32_t, std::less<>>& aggregate, const std::string& reference,
        std::uint32_t count)
    {
        const auto found = aggregate.find(reference);

        if(found == aggregate.end())
        {
            return false;
        }

        if(found->second > count)
        {
            found->second -= count;
            return false;
        }

        aggregate.erase(found);
        return true;
    }
}

void FileSceneAssetCatalog::ChangeReferences(const LevelReferences& references, bool add)
{
    // A reference arriving while its asset waits in the warm cache is a hit (the level binds the same GPU data); one whose
    // asset was evicted is a miss (the level's load read and uploaded it again).
    const auto arrive = [&](const std::string& reference, bool mesh)
    {
        const std::string id = ReferenceID(reference);

        if(id.empty())
        {
            return;
        }

        auto& released = mesh ? m_releasedMeshes : m_releasedMaterials;
        auto& evicted = mesh ? m_evictedMeshes : m_evictedMaterials;
        released.erase(id);

        const auto warm = std::find_if(m_warmCache.begin(), m_warmCache.end(),
            [&](const auto& entry) { return entry.second.mesh == mesh && entry.second.id == id; });

        if(warm != m_warmCache.end())
        {
            m_warmStatistics.bytes -= (std::min)(m_warmStatistics.bytes, warm->second.bytes);
            m_warmCache.erase(warm);
            ++m_warmStatistics.hits;
        }
        else if(evicted.erase(id) != 0)
        {
            ++m_warmStatistics.misses;
        }
    };

    const auto leave = [&](const std::string& reference, bool mesh)
    {
        const std::string id = ReferenceID(reference);

        if(!id.empty())
        {
            (mesh ? m_releasedMeshes : m_releasedMaterials).insert(id);
        }
    };

    for(const auto& [reference, count] : references.meshes)
    {
        if(add)
        {
            if(!m_meshReferences.contains(reference))
            {
                arrive(reference, true);
            }

            Add(m_meshReferences, reference, count);
        }
        else if(Subtract(m_meshReferences, reference, count))
        {
            leave(reference, true);
        }
    }

    for(const auto& [reference, count] : references.materials)
    {
        if(add)
        {
            if(!m_materialReferences.contains(reference))
            {
                arrive(reference, false);
            }

            Add(m_materialReferences, reference, count);
        }
        else if(Subtract(m_materialReferences, reference, count))
        {
            leave(reference, false);
        }
    }
}

void FileSceneAssetCatalog::SetLevelReferences(std::size_t levelRow, const std::map<std::string, std::uint32_t>& meshes,
    const std::map<std::string, std::uint32_t>& materials)
{
    LevelReferences references{meshes, materials};
    // Add the new counts before dropping the old ones, so an asset the level keeps never passes through zero.
    ChangeReferences(references, true);

    const auto previous = m_levelReferences.find(levelRow);

    if(previous != m_levelReferences.end())
    {
        ChangeReferences(previous->second, false);
        previous->second = std::move(references);
    }
    else
    {
        m_levelReferences.emplace(levelRow, std::move(references));
    }

    m_warmStatistics.levels = m_levelReferences.size();
}

void FileSceneAssetCatalog::ReleaseLevelReferences(std::size_t levelRow)
{
    const auto found = m_levelReferences.find(levelRow);

    if(found == m_levelReferences.end())
    {
        return;
    }

    ChangeReferences(found->second, false);
    m_levelReferences.erase(found);
    m_warmStatistics.levels = m_levelReferences.size();
}

std::uint64_t FileSceneAssetCatalog::MaterialTextureBytes(const Material& material) const
{
    const Texture* textures[] = {material.texture, material.normalTexture, material.roughnessTexture,
        material.metallicTexture, material.armTexture, material.aoTexture, material.heightTexture,
        material.opacityTexture, material.emissionTexture, material.subsurfaceTexture, material.layersTexture,
        material.specularTexture, material.anisotropyTexture};
    std::uint64_t bytes = 0;

    for(std::size_t index = 0; index < std::size(textures); ++index)
    {
        const Texture* texture = textures[index];

        // Each distinct texture once; the catalog's white fallback is shared by every material and never freed.
        if(!texture || texture == &m_whiteTexture || !texture->GetResource() || !m_device ||
            std::find(textures, textures + index, texture) != textures + index)
        {
            continue;
        }

        const D3D12_RESOURCE_DESC description = texture->GetResource()->GetDesc();
        bytes += m_device->GetResourceAllocationInfo(0, 1, &description).SizeInBytes;
    }

    return bytes;
}

void FileSceneAssetCatalog::SweepReleasedAssets(const Scene& scene, std::uint64_t submissionFence)
{
    // What render slots bind now: World content, other levels' objects, runtime spawns and Editor assignments.
    std::unordered_set<const Mesh*> boundMeshes;
    std::unordered_set<const Material*> boundMaterials;

    for(const auto row : scene.GetSlots())
    {
        if(const Mesh* mesh = row.GetMesh())
        {
            boundMeshes.insert(mesh);
        }

        if(const Material* material = row.GetMaterial())
        {
            boundMaterials.insert(material);
        }

        for(const auto& [name, material] : row.GetSlotMaterials())
        {
            if(material)
            {
                boundMaterials.insert(material);
            }
        }
    }

    const auto meshBound = [&](const std::string& id, std::uint64_t* bytes)
    {
        bool found = false;
        bool bound = false;

        for(const auto& [key, asset] : m_projectMeshes)
        {
            if(std::get<1>(key) == id && asset->published)
            {
                found = true;
                bound = bound || boundMeshes.contains(&asset->mesh);

                if(bytes)
                {
                    *bytes += asset->mesh.GetGPUBytes();
                }
            }
        }

        return found ? (bound ? 1 : 0) : -1;
    };

    const auto materialBound = [&](const std::string& id, std::uint64_t* bytes)
    {
        bool found = false;
        bool bound = false;

        for(const auto& [key, material] : m_projectMaterials)
        {
            if(key.second == id)
            {
                found = true;
                bound = bound || boundMaterials.contains(&material);

                if(bytes)
                {
                    *bytes += MaterialTextureBytes(material);
                }
            }
        }

        return found ? (bound ? 1 : 0) : -1;
    };

    // Entries bound again (a spawn or an Editor assignment of a cached asset) leave the cache as hits.
    for(auto entry = m_warmCache.begin(); entry != m_warmCache.end();)
    {
        const int state = entry->second.mesh ? meshBound(entry->second.id, nullptr) :
            materialBound(entry->second.id, nullptr);

        if(state != 0)
        {
            m_warmStatistics.bytes -= (std::min)(m_warmStatistics.bytes, entry->second.bytes);
            m_warmStatistics.hits += state > 0 ? 1 : 0;
            entry = m_warmCache.erase(entry);
        }
        else
        {
            ++entry;
        }
    }

    const auto enter = [&](std::set<std::string, std::less<>>& released, bool mesh)
    {
        for(auto id = released.begin(); id != released.end();)
        {
            std::uint64_t bytes = 0;
            const int state = mesh ? meshBound(*id, &bytes) : materialBound(*id, &bytes);

            if(state > 0)
            {
                // Still bound (World content or a spawn using the asset): it waits in the released set.
                ++id;
                continue;
            }

            if(state == 0)
            {
                m_warmCache.emplace(++m_warmSequence, WarmEntry{mesh, *id, bytes, submissionFence});
                m_warmStatistics.bytes += bytes;
                ++m_warmStatistics.entered;
            }

            id = released.erase(id);
        }
    };

    enter(m_releasedMeshes, true);
    enter(m_releasedMaterials, false);
}

bool FileSceneAssetCatalog::EvictWarmMesh(Renderer& renderer, const std::string& id)
{
    std::vector<std::map<MeshCacheKey, std::unique_ptr<MeshAsset>>::iterator> assets;

    for(auto asset = m_projectMeshes.begin(); asset != m_projectMeshes.end(); ++asset)
    {
        if(std::get<1>(asset->first) == id && asset->second->published)
        {
            // Ray tracing (membership, BLAS registry, micromap requests), wind poses and displacement entries.
            if(renderer.IsMeshInUse(asset->second->mesh))
            {
                return false;
            }

            assets.push_back(asset);
        }
    }

    for(const auto& asset : assets)
    {
        renderer.NoteMeshEvicted(asset->second->mesh);
        // Placed buffers return their ranges to Engine's heaps after the frames that used them; descriptors likewise.
        asset->second->mesh.Shutdown();
        m_projectMeshes.erase(asset);
    }

    return true;
}

bool FileSceneAssetCatalog::EvictWarmMaterial(Renderer& renderer, const std::string& id)
{
    // A material the Editor is revising, or one with live versions, stays.
    if(m_savedRevisionJob)
    {
        return false;
    }

    for(const auto& version : m_materialVersions)
    {
        if(version->assetID && version->assetID->ToString() == id)
        {
            return false;
        }
    }

    auto found = std::find_if(m_projectMaterials.begin(), m_projectMaterials.end(),
        [&](const auto& entry) { return entry.first.second == id; });

    if(found == m_projectMaterials.end())
    {
        return true;
    }

    const MaterialCacheKey key = found->first;
    Material& material = found->second;

    if(renderer.IsMaterialInUse(material))
    {
        return false;
    }

    // Texture streaming still working for this material: wait until its textures settle.
    const auto settled = [](StreamingTexture::Phase phase)
    {
        return phase == StreamingTexture::Phase::Resident || phase == StreamingTexture::Phase::Failed ||
            phase == StreamingTexture::Phase::Superseded;
    };

    for(const auto& [textureKey, texture] : m_streamingTextures)
    {
        const bool bound = std::any_of(texture.bindings.begin(), texture.bindings.end(),
            [&](const StreamingBinding& binding) { return binding.material == key; });

        if(bound && !settled(texture.phase))
        {
            return false;
        }
    }

    // Streaming phase 1 (p1-01): the material leaves the table. Its slot gets a neutral record in a new table revision and is
    // reused once the frames recorded before have completed; that revision's leases keep every other material's textures. A
    // level that comes back resolves the material again and admits it before its objects bind it (AdmitLevelMaterials).
    std::vector<Texture*> used;
    std::vector<Texture::Dependency> leases;

    for(Material* other : GetMaterials())
    {
        if(other == &material)
        {
            continue;
        }

        Texture* textures[] = {other->texture, other->normalTexture, other->roughnessTexture, other->metallicTexture,
            other->armTexture, other->aoTexture, other->heightTexture, other->opacityTexture, other->emissionTexture,
            other->subsurfaceTexture, other->layersTexture, other->specularTexture, other->anisotropyTexture};

        for(Texture* texture : textures)
        {
            if(texture)
            {
                used.push_back(texture);
                leases.push_back(texture->Retain());
            }
        }
    }

    // Deferred (a recording in flight): the entry stays and is retried.
    if(std::string error; renderer.HasPublishedMaterial(material) &&
        !renderer.RetireMaterialSlot(material, std::move(leases), &error))
    {
        return false;
    }

    m_projectMaterials.erase(found);
    m_materialSources.erase(key);
    m_materialBindingRevisions.erase(key);
    m_admittedMaterialDigests.erase(id);

    for(auto entry = m_streamingTextures.begin(); entry != m_streamingTextures.end();)
    {
        auto& bindings = entry->second.bindings;
        std::erase_if(bindings, [&](const StreamingBinding& binding) { return binding.material == key; });

        if(bindings.empty() && settled(entry->second.phase))
        {
            entry = m_streamingTextures.erase(entry);
        }
        else
        {
            ++entry;
        }
    }

    // Textures no remaining material names: their memory returns to Engine's heaps once the old table revisions retire.
    PruneUnusedTextures(used);
    return true;
}

FileSceneAssetCatalog::MaterialAdmissionStep FileSceneAssetCatalog::AdmitLevelMaterials(Renderer& renderer,
    const std::map<std::string, std::uint32_t>& references, std::uint64_t budgetNs, std::string& error)
{
    error.clear();
    const auto started = std::chrono::steady_clock::now();
    std::vector<Material*> unpublished;

    for(const auto& [reference, count] : references)
    {
        if(FindPublishedMaterial(reference, renderer))
        {
            continue;
        }

        if(!FindRetainedMaterial(reference))
        {
            // Reading a material's file costs main-thread time: the rest of the level's go on next frame.
            const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started);

            if(budgetNs != 0 && static_cast<std::uint64_t>(elapsed.count()) >= budgetNs)
            {
                return MaterialAdmissionStep::Wait;
            }

            if(!ResolveMaterial(reference))
            {
                continue; // The commit reports the object that names it.
            }
        }

        if(Material* material = FindRetainedMaterial(reference))
        {
            unpublished.push_back(material);
        }
    }

    return AdmitUnpublished(renderer, unpublished, error);
}

FileSceneAssetCatalog::MaterialAdmissionStep FileSceneAssetCatalog::AdmitUnpublished(Renderer& renderer,
    const std::vector<Material*>& materials, std::string& error)
{
    std::vector<Material*> batch;

    for(Material* material : materials)
    {
        if(material && !renderer.HasPublishedMaterial(*material) &&
            std::find(batch.begin(), batch.end(), material) == batch.end())
        {
            batch.push_back(material);
        }
    }

    // Until a level's references arrive they count as released: if nothing binds them (a canceled or failed commit), the next
    // sweep moves them into the warm cache.
    for(const auto& [key, material] : m_projectMaterials)
    {
        if(std::find(batch.begin(), batch.end(), &material) != batch.end() && !m_materialReferences.contains("asset:" + key.second))
        {
            m_releasedMaterials.insert(key.second);
        }
    }

    if(batch.empty())
    {
        return MaterialAdmissionStep::Ready;
    }

    switch(renderer.AdmitStreamedMaterials(batch, error))
    {
    case MaterialSlotTable::PlanStatus::Ready:
        return MaterialAdmissionStep::Ready;
    case MaterialSlotTable::PlanStatus::Wait:
        return MaterialAdmissionStep::Wait;
    default:
        return MaterialAdmissionStep::Failed;
    }
}

std::uint64_t FileSceneAssetCatalog::WarmCacheLimitBytes() const
{
#ifndef NDEBUG
    // Debug: ENGINE_WARM_CACHE_MIB replaces the budget (0: evict everything as soon as the renderer lets it).
    if(const char* value = std::getenv("ENGINE_WARM_CACHE_MIB"); value && *value)
    {
        return std::strtoull(value, nullptr, 10) << 20;
    }
#endif

    if(!MemoryBudget::IsBudgetAvailable())
    {
        return kWarmCacheDefaultBytes;
    }

    // The warm cache shrinks first: nothing is kept under memory pressure.
    const MemoryBudget::Snapshot snapshot = MemoryBudget::GetSnapshot();

    if(snapshot.pressure != MemoryBudget::Pressure::None)
    {
        return 0;
    }

    return snapshot.categories[static_cast<std::size_t>(MemoryBudget::Category::WarmCache)].budgetBytes;
}

void FileSceneAssetCatalog::AdvanceWarmCache(Renderer& renderer, const Scene& scene, bool quiescent)
{
    if(!m_initialized)
    {
        return;
    }

    ++m_warmFrame;
    const std::uint64_t limit = WarmCacheLimitBytes();
    m_warmStatistics.limitBytes = limit;

    // Released assets the last sweep found still bound (a spawn or a stand-in uses them) do not call for a sweep every frame.
    const std::size_t waiting = m_releasedMeshes.size() + m_releasedMaterials.size();
    const bool released = waiting != 0 && (waiting != m_warmStillBound || m_warmFrame >= m_warmBoundRetryFrame);
    const bool over = m_warmStatistics.bytes > limit && !m_warmCache.empty();

    if(!quiescent || (!released && !over) || (!released && m_warmFrame < m_warmRetryFrame))
    {
        MemoryBudget::SetWarmCacheBytes(m_warmStatistics.bytes);
        PublishWarmCacheActivity();
        return;
    }

    ++m_warmSweeps;
    SweepReleasedAssets(scene, renderer.GetEditorSubmissionFence());
    m_warmStillBound = m_releasedMeshes.size() + m_releasedMaterials.size();
    m_warmBoundRetryFrame = m_warmFrame + kWarmBoundRetryFrames;

    const std::uint64_t completed = renderer.GetEditorCompletedFence();
    std::size_t evictions = 0;
    std::size_t blocked = 0;

    for(auto entry = m_warmCache.begin(); entry != m_warmCache.end() && m_warmStatistics.bytes > limit;)
    {
        if(evictions == kWarmEvictionsPerFrame)
        {
            break;
        }

        const WarmEntry& warm = entry->second;
        const bool evicted = completed >= warm.fence &&
            (warm.mesh ? EvictWarmMesh(renderer, warm.id) : EvictWarmMaterial(renderer, warm.id));

        if(!evicted)
        {
            ++blocked;
            ++entry;
            continue;
        }

        (warm.mesh ? m_evictedMeshes : m_evictedMaterials).insert(warm.id);
        m_warmStatistics.bytes -= (std::min)(m_warmStatistics.bytes, warm.bytes);
        m_warmStatistics.evictedBytes += warm.bytes;
        ++m_warmStatistics.evictions;
        ++evictions;
        entry = m_warmCache.erase(entry);
    }

    m_warmStatistics.blocked = blocked;
    m_warmRetryFrame = blocked != 0 && evictions == 0 ? m_warmFrame + kWarmBlockedRetryFrames : 0;
    m_warmStatistics.meshes = static_cast<std::size_t>(std::count_if(m_warmCache.begin(), m_warmCache.end(),
        [](const auto& entry) { return entry.second.mesh; }));
    m_warmStatistics.materials = m_warmCache.size() - m_warmStatistics.meshes;
    MemoryBudget::SetWarmCacheBytes(m_warmStatistics.bytes);
    PublishWarmCacheActivity();
}

void FileSceneAssetCatalog::PublishWarmCacheActivity() const
{
    const WarmCacheStatistics& statistics = m_warmStatistics;
    MemoryBudget::SetWarmCacheActivity({true, statistics.levels, statistics.meshes, statistics.materials, statistics.bytes,
        statistics.limitBytes, statistics.hits, statistics.misses, statistics.evictions, statistics.evictedBytes,
        statistics.blocked});
}

void FileSceneAssetCatalog::ShutdownWarmCache()
{
    // Catalog Shutdown releases every asset itself; only the bookkeeping goes here.
    if(!m_warmCache.empty() || m_warmStatistics.entered != 0)
    {
        Log::Info("Warm cache: " + std::to_string(m_warmStatistics.entered) + " entered, " +
            std::to_string(m_warmStatistics.hits) + " hits, " + std::to_string(m_warmStatistics.misses) + " misses, " +
            std::to_string(m_warmStatistics.evictions) + " evictions (" +
            std::to_string(m_warmStatistics.evictedBytes >> 20) + " MiB).");
    }

    m_levelReferences.clear();
    m_meshReferences.clear();
    m_materialReferences.clear();
    m_warmCache.clear();
    m_releasedMeshes.clear();
    m_releasedMaterials.clear();
    m_evictedMeshes.clear();
    m_evictedMaterials.clear();
    m_warmStatistics = {};
    m_warmSequence = 0;
    m_warmSweeps = 0;
    m_warmFrame = 0;
    m_warmRetryFrame = 0;
    m_warmStillBound = 0;
    m_warmBoundRetryFrame = 0;
    MemoryBudget::SetWarmCacheBytes(0);
    MemoryBudget::SetWarmCacheActivity({});
}
