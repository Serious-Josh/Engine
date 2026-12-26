#include "RayTracingSceneResources.h"
#include "Debug/MemoryRegistry.h"
#include "Debug/StreamingTelemetry.h"
#include "Scene/FileSceneRuntime.h"

#include "Renderer/Mesh.h"
#include "Renderer/RayTracing/BLASGeometryDescription.h"
#include "Renderer/CommandContext.h"
#include "Renderer/RayTracing/RayTracingAccelerationStructure.h"
#include "Scene/RenderSlotTable.h"
#include "Renderer/RenderSlotView.h"
#include "Scene/Scene.h"
#include "Renderer/Material.h"
#include "Renderer/ShaderData.h"
#include "Renderer/Vertex.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/Shader/ShaderLibrary.h"

#include <cstring>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <atomic>
#include <algorithm>
#include <chrono>
#include <limits>
#include "Core/Log.h"
#include <cstdlib>
#include "Scene/SceneEcsShadow.h"
#include "Renderer/RayTracing/BLASMemoryPool.h"
#include "Renderer/RayTracing/OpacityMicromapCache.h"

namespace
{
    std::uint64_t AllocateSceneRetirementLifetime()
    {
        static std::atomic<std::uint64_t> next{1};
        auto value = next.load(std::memory_order_relaxed);
        while (value != UINT64_MAX)
        {
            if (next.compare_exchange_weak(value, value + 1, std::memory_order_relaxed))
            {
                return value;
            }
        }

        return 0;
    }

    // M6: ENGINE_OMM_DONATE=0 keeps every mesh's opaque BLAS next to its micromap BLASes (the M5 layout, for A/B).
    bool MicromapDonationEnabled()
    {
        static const bool enabled = []
        {
            const char* value = std::getenv("ENGINE_OMM_DONATE");
            return !(value && value[0] == '0' && value[1] == 0);
        }();
        return enabled;
    }
} // namespace

bool RayTracingSceneResources::Initialize(
    ID3D12Device5* device,
    ID3D12GraphicsCommandList4* commandList,
    ResourceUploader& uploader,
    DescriptorHeap& descriptorHeap,
    const Scene& scene)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::AccelerationStructures);

    m_blasRegistry.retirementLifetime = 0;

    if (!device || !commandList)
    {
        return false;
    }

    const auto lifetime = AllocateSceneRetirementLifetime();

    if (lifetime == 0)
    {
        return false;
    }

    const RenderSlotView slots(scene);

    for (std::size_t slot = 0; slot < slots.Count(); ++slot)
    {
        Mesh* const mesh = slots.GetMesh(slot);

        if (!mesh)
        {
            continue;
        }

        if (m_blasRegistry.meshToBottomLevel.contains(mesh))
        {
            continue;
        }

        RayTracingBottomLevelDescription bottomLevelDescription{};

        RayTracingGeometryDescription geometryDescription{};
        geometryDescription.mesh = mesh;
        geometryDescription.opaque = true;

        bottomLevelDescription.geometries.push_back(geometryDescription);
        bottomLevelDescription.buildPreference = RayTracingAccelerationStructureBuildPreference::FastTrace;
        bottomLevelDescription.memoryPool = m_blasMemoryPool;
        bottomLevelDescription.allowCompaction = true;

        auto bottomLevel = std::make_unique<BottomLevelAccelerationStructure>();

        if (!bottomLevel->Initialize(device, commandList, bottomLevelDescription))
        {
            return false;
        }

        const std::size_t bottomLevelIndex = m_blasRegistry.bottomLevels.size();

        m_blasRegistry.meshToBottomLevel.emplace(mesh, bottomLevelIndex);

        m_blasRegistry.bottomLevels.push_back(std::move(bottomLevel));
    }

    if (m_blasRegistry.bottomLevels.empty())
    {
        return false;
    }

    if (!m_placeholderUploader)
    {
        SetPlaceholderSources(&uploader, &descriptorHeap);
    }

    if (!EnsurePlaceholder(device, commandList))
    {
        return false;
    }

    m_membership->topLevel.SetPlaceholder(m_placeholderBottomLevel.get());
    m_membership->instances.clear();

    m_membership->renderObjectToInstance.Assign(slots.Count(), InvalidInstanceIndex);

    std::vector<RayTracingInstanceData> instanceData(slots.Count());

    if(!InitializeMaterialSlots(device, uploader, descriptorHeap, scene, instanceData))
    {
        return false;
    }

    if (!BuildInstanceData(*m_membership, slots, m_blasRegistry.meshToBottomLevel, instanceData, slots.GetHiddenSlots()))
    {
        return false;
    }
    m_membership->instanceRecords.Assign(instanceData);

    if (!m_membership->instanceDataBuffer.Initialize(device, uploader, instanceData.data(), sizeof(RayTracingInstanceData),
        static_cast<unsigned int>(instanceData.size()), descriptorHeap, TableReadState))
    {
        return false;
    }

    RayTracingTopLevelDescription topLevelDescription{};
    topLevelDescription.instances = m_membership->instances;
    topLevelDescription.buildPreference = RayTracingAccelerationStructureBuildPreference::FastTrace;

    m_blasRegistry.bottomLevelPointers.clear();
    m_blasRegistry.bottomLevelPointers.reserve(m_blasRegistry.bottomLevels.size());

    for (const auto& bottomLevel : m_blasRegistry.bottomLevels)
    {
        m_blasRegistry.bottomLevelPointers.push_back(bottomLevel.get());
    }

    if (!m_membership->topLevel.Initialize(device, commandList, topLevelDescription, m_blasRegistry.bottomLevelPointers))
    {
        return false;
    }

    m_blasRegistry.retirementLifetime = lifetime;
    m_compaction.scan = true;
    return true;
}

void RayTracingSceneResources::MaskInstance(std::size_t renderObjectID) noexcept
{
    if(!m_membership || renderObjectID >= m_membership->renderObjectToInstance.size())
    {
        return;
    }

    const std::size_t instance = m_membership->renderObjectToInstance[renderObjectID];

    if(m_membership->maskedSlots.size() < m_membership->renderObjectToInstance.size())
    {
        m_membership->maskedSlots.resize(m_membership->renderObjectToInstance.size(), 0);
    }

    m_membership->maskedSlots[renderObjectID] = 1;

    if(instance != InvalidInstanceIndex && instance < m_membership->instances.size())
    {
        // ECS phase 9 (9e-0): a shared chunk is cloned first; without memory the mask comes from maskedSlots at the slot's next
        // transform update (its tombstone marks it changed).
        try
        {
            m_membership->instances.Mutable(instance).mask = 0;
        }
        catch(...)
        {
        }
    }
}

bool RayTracingSceneResources::AppendEmptySlots(std::size_t count)
{
    if(!m_membership)
    {
        return false;
    }

    MembershipSnapshot& membership = *m_membership;
    const std::size_t slots = membership.renderObjectToInstance.size();

    // ECS phase 9 (9f): no ray-tracing membership (no slots): nothing grows; the next build covers every slot.
    if(slots == 0 && membership.materialBindings.size() == 0 && membership.instances.empty())
    {
        return true;
    }

    if(membership.materialBindings.size() != slots || membership.slotMaterialIndices.size() != slots)
    {
        return false;
    }

    membership.renderObjectToInstance.AppendFill(count, InvalidInstanceIndex);
    membership.materialBindings.Append(count);
    membership.slotMaterialIndices.Append(count);

    if(membership.instanceRecords.size() == slots)
    {
        membership.instanceRecords.Append(count);
    }

    if(!membership.maskedSlots.empty())
    {
        membership.maskedSlots.resize(slots + count, 0);
    }

    return true;
}

int RayTracingSceneResources::GetInstanceMask(std::size_t renderObjectID) const noexcept
{
    if(!m_membership || renderObjectID >= m_membership->renderObjectToInstance.size())
    {
        return -1;
    }

    const std::size_t instance = m_membership->renderObjectToInstance[renderObjectID];
    return instance < m_membership->instances.size() ? m_membership->instances[instance].mask : -1;
}

bool RayTracingSceneResources::Update(
    ID3D12GraphicsCommandList4* commandList,
    unsigned int frameIndex,
    const Scene& scene)
{
    if (!commandList)
    {
        return false;
    }

    const RenderSlotView slots(scene);

    // Merge independent physics dirtiness without changing authored transform history.
    std::vector<RenderObjectID> changedTransforms = slots.GetChangedTransforms();
    const auto& changedPresentation = slots.GetChangedPresentationTransforms();
    changedTransforms.insert(changedTransforms.end(), changedPresentation.begin(), changedPresentation.end());
    std::sort(changedTransforms.begin(), changedTransforms.end());
    changedTransforms.erase(std::unique(changedTransforms.begin(), changedTransforms.end()), changedTransforms.end());

    if (slots.Count() != m_membership->renderObjectToInstance.size())
    {
        return false;
    }

    std::vector<std::size_t> changedInstanceIndices;
    changedInstanceIndices.reserve(changedTransforms.size() + m_membership->pendingInstances.size());

    // ECS phase 9 (9b-3): an adopted membership's changed instances (a mesh arriving in a placeholder, a placeholder replacing
    // a mesh), at their current presented transforms.
    for (const std::size_t instanceIndex : m_membership->pendingInstances)
    {
        if (instanceIndex >= m_membership->instances.size())
        {
            return false;
        }

        if (instanceIndex < slots.Count())
        {
            RayTracingInstanceDescription& pending = m_membership->instances.Mutable(instanceIndex);
            pending.transform = slots.GetPresentationTransform(instanceIndex).currentModel;

            // The mask too: a level revealed between a batch's preparation and its adoption left the batch's objects without ray
            // hits (no shadows, sky light inside rooms) until they next moved.
            if (!pending.IsPlaceholder())
            {
                const bool masked = !slots.IsRendered(instanceIndex) ||
                    (instanceIndex < m_membership->maskedSlots.size() && m_membership->maskedSlots[instanceIndex] != 0);
                pending.mask = masked ? 0 : 0xFF;
            }
        }

        changedInstanceIndices.push_back(instanceIndex);
    }

    for (RenderObjectID renderObjectID : changedTransforms)
    {
        if (renderObjectID >= slots.Count())
        {
            return false;
        }

        const std::size_t instanceIndex = m_membership->renderObjectToInstance[renderObjectID];

        if (instanceIndex == InvalidInstanceIndex)
        {
            continue;
        }

        if (instanceIndex >= m_membership->instances.size())
        {
            return false;
        }

        RayTracingInstanceDescription& changed = m_membership->instances.Mutable(instanceIndex);
        changed.transform = slots.GetPresentationTransform(renderObjectID).currentModel;
        // ECS phase 6 (6d): a hidden slot (render mask) or a tombstone (MaskInstance) gives no ray hits.
        const bool masked = !slots.IsRendered(renderObjectID) ||
            (renderObjectID < m_membership->maskedSlots.size() && m_membership->maskedSlots[renderObjectID] != 0);
        changed.mask = masked ? 0 : 0xFF;

        changedInstanceIndices.push_back(instanceIndex);
    }

    // Masked materials: each instance's opacity flags and (M5) opacity-micromap BLAS.
    const bool micromaps = m_opacityMicromaps && m_opacityMicromaps->IsEnabled();

    struct Way
    {
        std::size_t instanceIndex = 0;
        std::uint8_t flags = D3D12_RAYTRACING_INSTANCE_FLAG_NONE;
        const BottomLevelAccelerationStructure* opacityMicromaps = nullptr;
        std::shared_ptr<const BLASMemoryAllocation> array;
        // F4 Cutout shadows: every slot material forward, at least one Cutout (RayTracingInstanceDescription).
        bool shadowRaysOnly = false;
        // Every slot material uniformly transparent (OpacityMicromapCache::Answer::transparent).
        bool unseenByRays = false;
        // Some slot material is masked or forward.
        bool masked = false;
    };

    const auto wayOf = [&](std::size_t object, std::size_t instanceIndex)
    {
        Way way;
        way.instanceIndex = instanceIndex;
        const RayTracingInstanceDescription& instance = m_membership->instances[instanceIndex];

        if (!instance.IsPlaceholder())
        {
            const auto& slotMaterials = m_membership->slotMaterialIndices[object];
            bool allForward = !slotMaterials.empty();
            bool anyCutout = false;

            for (const unsigned int material : slotMaterials)
            {
                const std::uint8_t kind = material < m_maskedMaterials.size() ? m_maskedMaterials[material] : 0;

                if (kind != 0)
                {
                    way.flags = D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_NON_OPAQUE;
                }

                allForward = allForward && (kind == MaskedMaterialForward || kind == MaskedMaterialForwardCutout);
                anyCutout = anyCutout || kind == MaskedMaterialForwardCutout;
            }

            way.shadowRaysOnly = allForward && anyCutout;

            // M5: a ready OMM BLAS replaces the shared one (its geometry is non-opaque, so the instance needs no flag), and
            // an instance whose masked submeshes are uniformly solid keeps the shared (opaque) BLAS without the flag.
            way.masked = way.flags != D3D12_RAYTRACING_INSTANCE_FLAG_NONE;
            // Foliage wind: a wind pose's geometry moves every frame, which a static OMM BLAS would not follow; its instance
            // keeps the flag (any-hit alpha tests).
            const Mesh* const mesh = !way.masked || !micromaps || (instance.levelMesh && instance.levelMesh->IsWindPose()) ?
                nullptr : instance.levelMesh ? instance.levelMesh : slots.GetMesh(object);

            if (mesh && instance.bottomLevelIndex < m_blasRegistry.bottomLevelPointers.size())
            {
                OpacityMicromapCache::Answer answer = m_opacityMicromaps->Acquire(*mesh, instance.levelBottomLevel ?
                    instance.levelBottomLevel : m_blasRegistry.bottomLevelPointers[instance.bottomLevelIndex], slotMaterials);
                way.opacityMicromaps = answer.bottomLevel;
                way.array = std::move(answer.array);
                way.unseenByRays = answer.transparent;

                if (answer.bottomLevel || answer.opaque)
                {
                    way.flags = D3D12_RAYTRACING_INSTANCE_FLAG_NONE;
                }
            }

            // Foliage wind: a wind pose links its source's micromaps in its own BLAS (they live in UV space, which the wind
            // does not move), asked for here and built by UpgradePoseMicromaps; until then its instance keeps the flag.
            const Mesh* const pose = way.masked && micromaps && instance.levelMesh && instance.levelMesh->IsWindPose() ?
                instance.levelMesh : nullptr;

            if (pose && instance.bottomLevelIndex < m_blasRegistry.bottomLevelPointers.size())
            {
                const Mesh* const source = pose->GetWindSource();
                const BottomLevelAccelerationStructure* shared = FindLevelBLAS(*source, false);

                if (!shared && source == slots.GetMesh(object))
                {
                    shared = m_blasRegistry.bottomLevelPointers[instance.bottomLevelIndex];
                }

                const OpacityMicromapCache::Answer answer = shared ?
                    m_opacityMicromaps->Acquire(*source, shared, m_membership->slotMaterialIndices[object]) :
                    OpacityMicromapCache::Answer{};
                const auto level = m_levelBLAS.find(pose->GetLevelID());

                if (answer.opaque)
                {
                    way.flags = D3D12_RAYTRACING_INSTANCE_FLAG_NONE;
                }
                else if (answer.bottomLevel && answer.micromapIndices && level != m_levelBLAS.end())
                {
                    if (level->second.micromapArray == answer.array)
                    {
                        way.flags = D3D12_RAYTRACING_INSTANCE_FLAG_NONE;
                    }
                    else
                    {
                        m_poseMicromapRequests.push_back({pose, answer.attachment, answer.array, answer.micromapIndices});
                    }
                }
            }
        }

        return way;
    };

    const auto applyWay = [&](const Way& way, bool addressMoved)
    {
        const RayTracingInstanceDescription& instance = m_membership->instances[way.instanceIndex];
        std::uint8_t flags = way.flags;
        const BottomLevelAccelerationStructure* opacityMicromaps = way.opacityMicromaps;

        if (opacityMicromaps && instance.levelMesh)
        {
            const auto level = m_levelBLAS.find(instance.levelMesh->GetLevelID());

            if (level != m_levelBLAS.end() && level->second.micromapArray && level->second.micromapArray == way.array)
            {
                opacityMicromaps = nullptr;
                flags = D3D12_RAYTRACING_INSTANCE_FLAG_NONE;
            }
        }
        else if (opacityMicromaps && !instance.IsPlaceholder())
        {
            const auto donated = m_micromapDonations.find(instance.bottomLevelIndex);

            // The registry BLAS holds this very OMM BLAS's result: reference the registry BLAS (no flag).
            if (donated != m_micromapDonations.end() && donated->second.array && donated->second.array == way.array)
            {
                opacityMicromaps = nullptr;
                flags = D3D12_RAYTRACING_INSTANCE_FLAG_NONE;
            }
        }

        if (instance.flags != flags || instance.opacityMicromapBottomLevel != opacityMicromaps || addressMoved ||
            instance.shadowRaysOnly != way.shadowRaysOnly || instance.unseenByRays != way.unseenByRays)
        {
            RayTracingInstanceDescription& changed = m_membership->instances.Mutable(way.instanceIndex);
            changed.flags = flags;
            changed.shadowRaysOnly = way.shadowRaysOnly;
            changed.unseenByRays = way.unseenByRays;
            changed.opacityMicromapBottomLevel = opacityMicromaps;
            changedInstanceIndices.push_back(way.instanceIndex);

            // A moved result's old one is retired once no instance waits for its TLAS update (as for compaction).
            if (addressMoved)
            {
                m_membership->pendingInstances.push_back(way.instanceIndex);
            }
        }
    };

    // All of them when the masked set or the micromap cache changed or this membership has not applied them yet. P-17: when
    // only some meshes' micromap entries became ready or failed (NoteMicromapsChanged), only the instances of those meshes
    // (and their donations); otherwise only those whose level of detail changed.
    const bool fullOpacityPass = m_membership->maskedMaterialRevision != m_maskedMaterialRevision;
    // Without micromaps nothing answers differently per mesh (the flags follow the masked set alone).
    if (!micromaps)
    {
        m_micromapChangedMeshes.clear();
        m_micromapChangedMaterials.clear();
        m_micromapChangedLevels.clear();
    }

    const bool partialOpacityPass = !fullOpacityPass && micromaps &&
        (!m_micromapChangedMeshes.empty() || !m_micromapChangedMaterials.empty() || !m_micromapChangedLevels.empty());

    // The meshes drawn with a changed material join the changed meshes (all their instances are revisited).
    if (partialOpacityPass && !m_micromapChangedMaterials.empty())
    {
        const std::size_t objects = (std::min)(slots.Count(), m_membership->slotMaterialIndices.size());

        for (std::size_t object = 0; object < objects; ++object)
        {
            const auto& materials = m_membership->slotMaterialIndices[object];

            if (std::any_of(materials.begin(), materials.end(),
                    [&](unsigned int material) { return m_micromapChangedMaterials.contains(material); }))
            {
                if (const Mesh* const mesh = slots.GetMesh(object))
                {
                    m_micromapChangedMeshes.insert(mesh);
                }
            }
        }

        m_micromapChangedMaterials.clear();
    }
    // P-17: whether an object's mesh, or one of its levels, is among the changed meshes (every object in a full pass).
    std::unordered_map<const Mesh*, bool> revisitedMeshes;
    const auto revisit = [&](std::size_t object)
    {
        if (fullOpacityPass)
        {
            return true;
        }

        const Mesh* const mesh = slots.GetMesh(object);

        if (!mesh)
        {
            return false;
        }

        const auto [known, first] = revisitedMeshes.try_emplace(mesh, false);

        if (first)
        {
            bool changed = m_micromapChangedMeshes.contains(mesh);

            for (std::size_t level = 0; !changed && level < mesh->GetLevelCount(); ++level)
            {
                changed = m_micromapChangedMeshes.contains(&mesh->GetLevel(level)) ||
                    m_micromapChangedLevels.contains(mesh->GetLevel(level).GetLevelID());
            }

            known->second = changed;
        }

        return known->second;
    };
    // P-17 diagnostics: ENGINE_OMM_PASS_LOG=1 logs each opacity pass (OMMPASS|full or partial, objects visited, instances
    // changed, main-thread ms).
    static const bool opacityPassLog = [] { const char* value = std::getenv("ENGINE_OMM_PASS_LOG"); return value && *value == '1'; }();
    const auto opacityPassStart = opacityPassLog ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const std::size_t opacityPassChangesBefore = changedInstanceIndices.size();

    if (fullOpacityPass || partialOpacityPass)
    {
        const std::size_t objects = (std::min)(slots.Count(), m_membership->slotMaterialIndices.size());

        // A partial pass retires only its own meshes' unasked entries (the others are still wanted).
        if (micromaps)
        {
            if (fullOpacityPass)
            {
                m_opacityMicromaps->BeginAcquire();
            }
            else
            {
                m_opacityMicromaps->BeginPartialAcquire();
            }
        }

        // Building a donated mesh's opaque BLAS again waits its turn while nothing visible needs it (the instances of a level
        // not revealed yet): a level that arrives can ask for millions of triangles at once, over 20 ms of one frame.
        constexpr std::size_t OpaqueRebuildTriangles = 300'000;
        std::size_t rebuiltTriangles = 0;
        const auto rebuildWaits = [&](const Mesh* mesh, bool neededNow)
        {
            if (!neededNow && rebuiltTriangles >= OpaqueRebuildTriangles)
            {
                return true;
            }

            rebuiltTriangles += mesh ? mesh->GetIndexCount() / 3 : 0;
            return false;
        };

        // Each instance's way, then (M6) each registry BLAS's donation: an instance first takes its OMM BLAS as in M5.
        std::vector<Way> ways;
        // Per registry BLAS: the one OMM BLAS all its instances use (null after a disagreement or an instance without one).
        struct Use
        {
            const BottomLevelAccelerationStructure* source = nullptr;
            std::shared_ptr<const BLASMemoryAllocation> array;
            bool uniform = true;
            // A visible instance does not use the micromaps the shared BLAS holds now.
            bool neededNow = false;
            const Mesh* mesh = nullptr;
        };
        std::unordered_map<std::size_t, Use> uses;
        // The same per built coarser level, over all of the mesh's instances: any of them may take that level later.
        struct LevelUse : Use
        {
        };
        std::unordered_map<std::uint64_t, LevelUse> levelUses;

        const auto addUse = [](Use& use, bool first, const BottomLevelAccelerationStructure* source,
            const std::shared_ptr<const BLASMemoryAllocation>& array)
        {
            if (first)
            {
                use.source = source;
                use.array = array;
            }

            use.uniform = use.uniform && source && source == use.source;
        };

        std::set<std::pair<const Mesh*, std::vector<unsigned int>>> warmed;
        // The micromaps a registry BLAS holds now.
        const auto donatedArray = [&](std::size_t index) -> const BLASMemoryAllocation*
        {
            const auto donated = m_micromapDonations.find(index);
            return donated == m_micromapDonations.end() ? nullptr : donated->second.array.get();
        };
        // Meshes with coarser levels are asked for once per set of materials, so whether a set is visible is known first.
        std::set<std::pair<const Mesh*, std::vector<unsigned int>>> visible;

        for (std::size_t object = 0; object < objects && micromaps; ++object)
        {
            if (!revisit(object))
            {
                continue;
            }

            const std::size_t instanceIndex = m_membership->renderObjectToInstance[object];
            const Mesh* const mesh = instanceIndex < m_membership->instances.size() &&
                m_membership->instances[instanceIndex].mask != 0 && slots.IsRendered(object) ? slots.GetMesh(object) : nullptr;

            if (mesh && mesh->GetLevelCount() != 0)
            {
                visible.emplace(mesh, m_membership->slotMaterialIndices[object]);
            }
        }

        for (std::size_t object = 0; object < objects; ++object)
        {
            const std::size_t instanceIndex = m_membership->renderObjectToInstance[object];

            if (instanceIndex == InvalidInstanceIndex || instanceIndex >= m_membership->instances.size() || !revisit(object))
            {
                continue;
            }

            Way way = wayOf(object, instanceIndex);
            const RayTracingInstanceDescription& instance = m_membership->instances[instanceIndex];

            const Mesh* const mesh = instance.IsPlaceholder() || !micromaps ? nullptr : slots.GetMesh(object);

            if (!mesh || mesh->GetLevelCount() == 0)
            {
                // An object whose mesh is gone (its level was unloaded) does not decide: its meshes keep what they have until the
                // next membership drops them, instead of being built again without micromaps for nothing.
                if (!instance.IsPlaceholder() && slots.GetMesh(object))
                {
                    const auto [use, first] = uses.try_emplace(instance.bottomLevelIndex);
                    addUse(use->second, first, way.opacityMicromaps, way.array);
                    use->second.mesh = slots.GetMesh(object);
                    use->second.neededNow |= instance.mask != 0 && slots.IsRendered(object) &&
                        way.array.get() != donatedArray(instance.bottomLevelIndex);
                }
            }
            // Every built level's micromaps stay wanted, whichever level an instance has now: the cache drops the others.
            else if (instance.bottomLevelIndex < m_blasRegistry.bottomLevelPointers.size() &&
                warmed.emplace(mesh, m_membership->slotMaterialIndices[object]).second)
            {
                const auto& slotMaterials = m_membership->slotMaterialIndices[object];
                const bool seen = visible.contains({mesh, slotMaterials});
                const auto acquire = [&](const Mesh& geometry, const BottomLevelAccelerationStructure* blas)
                {
                    return way.masked ? m_opacityMicromaps->Acquire(geometry, blas, slotMaterials) : OpacityMicromapCache::Answer{};
                };

                OpacityMicromapCache::Answer answer = acquire(*mesh, m_blasRegistry.bottomLevelPointers[instance.bottomLevelIndex]);
                const auto [use, first] = uses.try_emplace(instance.bottomLevelIndex);
                addUse(use->second, first, answer.bottomLevel, answer.array);
                use->second.mesh = mesh;
                use->second.neededNow |= seen && answer.array.get() != donatedArray(instance.bottomLevelIndex);

                for (std::size_t level = 0; level < mesh->GetLevelCount(); ++level)
                {
                    const Mesh& geometry = mesh->GetLevel(level);

                    if (const auto* blas = FindLevelBLAS(geometry, false))
                    {
                        answer = acquire(geometry, blas);
                        const auto [levelUse, firstLevel] = levelUses.try_emplace(geometry.GetLevelID());
                        levelUse->second.mesh = &geometry;
                        addUse(levelUse->second, firstLevel, answer.bottomLevel, answer.array);
                        levelUse->second.neededNow |= seen && answer.array != m_levelBLAS.at(geometry.GetLevelID()).micromapArray;
                    }
                    else if (way.masked && m_opacityMicromaps->CanBakeToDisk())
                    {
                        m_opacityMicromaps->Acquire(geometry, m_blasRegistry.bottomLevelPointers[instance.bottomLevelIndex],
                            slotMaterials, true);
                    }
                }
            }

            ways.push_back(std::move(way));
        }

        // M6: donations follow the uses. A new donation waits while a candidate validates the BLAS addresses it pinned (as
        // compaction does); an undonation does not (its instances need the opaque BLAS now: the candidate fails and is
        // made again).
        std::vector<std::size_t> moved;
        bool deferred = false;

        for (const auto& [index, use] : uses)
        {
            // Donations are told apart by their micromap array (the donation keeps it alive, so its address is not reused;
            // an entry's BLAS may be destroyed and its address reused while its result stays donated).
            const auto donated = m_micromapDonations.find(index);
            const BLASMemoryAllocation* const current = donated == m_micromapDonations.end() ? nullptr :
                donated->second.array.get();
            const bool donate = MicromapDonationEnabled() && use.uniform && use.source && use.array;
            const BLASMemoryAllocation* wanted = donate ? use.array.get() : nullptr;

            // A new donation waits for the candidate (the current one, if any, stays: its instances take their own BLAS).
            if (wanted && wanted != current && m_candidate)
            {
                deferred = true;
                continue;
            }

            if (!wanted && current && rebuildWaits(use.mesh, use.neededNow))
            {
                deferred = true;
                continue;
            }

            if (wanted != current && ApplyMicromapDonation(commandList, index, wanted ? use.source : nullptr,
                    wanted ? use.array : nullptr))
            {
                moved.push_back(index);
            }
        }

        std::unordered_set<const BottomLevelAccelerationStructure*> movedLevels;

        for (const auto& [id, use] : levelUses)
        {
            LevelBLAS& level = m_levelBLAS.at(id);
            const bool donate = MicromapDonationEnabled() && use.uniform && use.source && use.array;

            if (level.micromapArray == (donate ? use.array : nullptr))
            {
                continue;
            }

            if (donate && level.blas->IsAwaitingCompaction())
            {
                continue;
            }

            if (donate && m_candidate)
            {
                deferred = true;
                continue;
            }

            if (!donate && rebuildWaits(use.mesh, use.neededNow))
            {
                deferred = true;
                continue;
            }

            if (ApplyLevelDonation(commandList, *use.mesh, level, donate ? use.source : nullptr, donate ? use.array : nullptr))
            {
                movedLevels.insert(level.blas.get());
            }
        }

        // Registry BLASes whose meshes have no instance in this membership any more keep their donation (the next membership
        // that uses them decides); they are rebuilt or released with the registry.

        for (const Way& way : ways)
        {
            const RayTracingInstanceDescription& instance = m_membership->instances[way.instanceIndex];
            applyWay(way, !instance.IsPlaceholder() && (movedLevels.contains(instance.levelBottomLevel) ||
                std::find(moved.begin(), moved.end(), instance.bottomLevelIndex) != moved.end()));
        }

        if (micromaps && fullOpacityPass)
        {
            m_opacityMicromaps->EndAcquire();
        }
        else if (micromaps)
        {
            // The revisited meshes and their levels: the meshes whose entries this pass asked for again.
            std::unordered_set<const Mesh*> revisited;

            for (const auto& [mesh, changed] : revisitedMeshes)
            {
                if (changed)
                {
                    revisited.insert(mesh);

                    for (std::size_t level = 0; level < mesh->GetLevelCount(); ++level)
                    {
                        revisited.insert(&mesh->GetLevel(level));
                    }
                }
            }

            m_opacityMicromaps->EndPartialAcquire(revisited);
        }

        m_opaqueRebuildsWaiting = deferred && rebuiltTriangles >= OpaqueRebuildTriangles;
        // A deferred donation is tried again next frame (a partial pass keeps its meshes for it).
        if (!deferred)
        {
            if (fullOpacityPass)
            {
                m_membership->maskedMaterialRevision = m_maskedMaterialRevision;
            }

            m_micromapChangedMeshes.clear();
            m_micromapChangedMaterials.clear();
            m_micromapChangedLevels.clear();
        }

        if (opacityPassLog)
        {
            Log::Info(std::string("OMMPASS|") + (fullOpacityPass ? "full" : "partial") + "|objects=" + std::to_string(objects) +
                "|visited=" + std::to_string(ways.size()) + "|changedInstances=" +
                std::to_string(changedInstanceIndices.size() - opacityPassChangesBefore) + "|ms=" +
                std::to_string(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - opacityPassStart).count()) +
                (deferred ? "|deferred" : ""));
        }
    }

    // Level-of-detail swaps: a full pass covered them.
    if (!fullOpacityPass)
    {
        for (const std::uint32_t slot : m_levelSwaps)
        {
            const std::size_t instanceIndex = slot < m_membership->renderObjectToInstance.size() ?
                m_membership->renderObjectToInstance[slot] : InvalidInstanceIndex;

            if (instanceIndex != InvalidInstanceIndex && instanceIndex < m_membership->instances.size() &&
                slot < m_membership->slotMaterialIndices.size())
            {
                applyWay(wayOf(slot, instanceIndex), false);
            }
        }
    }

    m_levelSwaps.clear();
    UpgradePoseMicromaps(commandList);

    std::sort(changedInstanceIndices.begin(), changedInstanceIndices.end());
    changedInstanceIndices.erase(std::unique(changedInstanceIndices.begin(), changedInstanceIndices.end()),
        changedInstanceIndices.end());

    if (!m_membership->topLevel.Update(commandList, frameIndex, m_membership->instances, changedInstanceIndices,
        m_blasRegistry.bottomLevelPointers))
    {
        return false;
    }

    m_membership->pendingInstances.clear();

#ifndef NDEBUG
    // ECS phase 9 (9c-2): after an adoption's first update, every instance carries its slot's presented transform (a moved
    // instance missing from the update would trace at the candidate's old transform).
    if (m_checkTransformsAfterAdoption)
    {
        m_checkTransformsAfterAdoption = false;

        for (const auto& instance : m_membership->instances)
        {
            if (instance.IsPlaceholder() || instance.instanceID >= slots.Count() || !slots.IsLive(instance.instanceID))
            {
                continue;
            }

            const auto current = slots.GetPresentationModel(instance.instanceID);

            if (std::memcmp(current.m, instance.transform.m, sizeof(current.m)) != 0)
            {
                Log::Error("ECS phase 9 (9c-2): after an adoption's first TLAS update, instance " +
                    std::to_string(instance.instanceID) + " differs from its presented transform.");
                break;
            }
        }
    }
#endif

    // ECS phase 9 (9b-2): a mask or BLAS change (hide, reveal, delete) is a logged geometry step.
    const std::uint64_t from = m_membership->topLevel.GetLastUpdateSourceGeometry();
    const std::uint64_t to = m_membership->topLevel.GetGeometryIdentity();

    if (from != 0 && to != from)
    {
        std::vector<std::uint32_t> changed = m_membership->topLevel.GetLastUpdateGeometryChanges();
        LogGeometryChange(from, to, std::move(changed));
    }

    return true;
}

void RayTracingSceneResources::LogGeometryChange(std::uint64_t from, std::uint64_t to,
    std::vector<std::uint32_t>&& slots) noexcept
{
    GeometryChange& entry = m_geometryChanges[m_nextGeometryChange];
    entry.from = from;
    entry.to = to;
    entry.slots = std::move(slots);
    m_nextGeometryChange = (m_nextGeometryChange + 1) % GeometryChangeLogSize;
}

bool RayTracingSceneResources::CollectGeometryChanges(std::uint64_t since, std::vector<std::uint32_t>& slots) const
{
    if (!m_membership)
    {
        return false;
    }

    const std::uint64_t active = m_membership->topLevel.GetGeometryIdentity();
    std::uint64_t cursor = since;

    // At most one step per log entry; a cycle or a gap ends the walk.
    for (std::size_t step = 0; cursor != active && step < GeometryChangeLogSize; ++step)
    {
        const auto found = std::find_if(m_geometryChanges.begin(), m_geometryChanges.end(), [&](const GeometryChange& entry)
        {
            return entry.from == cursor && entry.from != 0 && entry.to != 0;
        });

        if (found == m_geometryChanges.end())
        {
            return false;
        }

        slots.insert(slots.end(), found->slots.begin(), found->slots.end());
        cursor = found->to;
    }

    return cursor == active && active != 0;
}

bool RayTracingSceneResources::UpdateTransformsAndRefreshTLASReferences(
    ID3D12GraphicsCommandList4* commandList,
    unsigned int frameIndex,
    const Scene& scene)
{
    if (!commandList || m_membership->instances.empty() || m_blasRegistry.bottomLevelPointers.empty())
    {
        return false;
    }

    const RenderSlotView slots(scene);

    if (slots.Count() != m_membership->renderObjectToInstance.size())
    {
        return false;
    }

    for (RenderObjectID id : slots.GetChangedTransforms())
    {
        if (id >= slots.Count())
        {

            return false;
        }
    }

    // Read all transforms, including instances not in the dirty list. Validate
    // registration before publishing any scene-level instance changes.

    auto instances = m_membership->instances;

    std::vector<std::size_t> allInstanceIndices;
    allInstanceIndices.reserve(instances.size());

    for (std::size_t objectIndex = 0; objectIndex < slots.Count(); ++objectIndex)
    {
        const Mesh* const mesh = slots.GetMesh(objectIndex);
        const std::size_t instanceIndex = m_membership->renderObjectToInstance[objectIndex];

        if (instanceIndex == InvalidInstanceIndex)
        {
            if (mesh)
            {
                return false; // Structural change requires scene reconstruction.
            }

            continue;
        }

        if (!mesh || instanceIndex >= instances.size() || instances[instanceIndex].instanceID != objectIndex)
        {
            return false;
        }

        const auto registered = m_blasRegistry.meshToBottomLevel.find(mesh);

        const std::size_t bottomLevelIndex = instances[instanceIndex].bottomLevelIndex;

        if (registered == m_blasRegistry.meshToBottomLevel.end() ||
            registered->second != bottomLevelIndex ||
            bottomLevelIndex >= m_blasRegistry.bottomLevelPointers.size() ||
            !m_blasRegistry.bottomLevelPointers[bottomLevelIndex])
        {
            return false;
        }

        if (m_blasRegistry.bottomLevelPointers[bottomLevelIndex]->GetGPUAddress() == 0)
        {
            return false;
        }

        instances.Mutable(instanceIndex).transform = slots.GetPresentationTransform(objectIndex).currentModel;
        allInstanceIndices.push_back(instanceIndex);
    }

    // ECS phase 9 (9b-3): the placeholder instances (unchanged) complete the set.
    for (std::size_t instanceIndex = 0; instanceIndex < instances.size(); ++instanceIndex)
    {
        if (instances[instanceIndex].IsPlaceholder())
        {
            allInstanceIndices.push_back(instanceIndex);
        }
    }

    if (allInstanceIndices.size() != instances.size())
    {
        return false;
    }

    // TLAS Update resolves current BLAS addresses for every supplied instance,
    // propagates pending entries to both slots, and maps only the selected slot
    // once before recording its single build and existing UAV barrier.

    m_membership->instances.swap(instances);
    return m_membership->topLevel.Update(commandList, frameIndex, m_membership->instances,
        allInstanceIndices, m_blasRegistry.bottomLevelPointers);
}

bool RayTracingSceneResources::RebuildMeshBLAS(
    ID3D12Device5* device,
    ID3D12GraphicsCommandList4* commandList,
    const Mesh* mesh)
{
    return RebuildMeshBLASInternal(device, commandList, mesh, std::nullopt);
}

bool RayTracingSceneResources::RebuildMeshBLAS(
    ID3D12Device5* device,
    ID3D12GraphicsCommandList4* commandList,
    const Mesh* mesh,
    const RayTracingGeometryCounts& counts)
{
    return RebuildMeshBLASInternal(device, commandList, mesh, counts);
}

bool RayTracingSceneResources::RebuildMeshBLASInternal(
    ID3D12Device5* device,
    ID3D12GraphicsCommandList4* commandList,
    const Mesh* mesh,
    const std::optional<RayTracingGeometryCounts>& countOverride)
{
    if (!device || !commandList || !mesh)
    {
        return false;
    }

    // M5: the mesh's opacity-micromap BLASes carry its previous geometry; its instances use the exact test until rebuilt.
    if (m_opacityMicromaps)
    {
        m_opacityMicromaps->InvalidateMesh(mesh);
    }

    const auto it = m_blasRegistry.meshToBottomLevel.find(mesh);

    if (it == m_blasRegistry.meshToBottomLevel.end())
    {
        return false;
    }

    const std::size_t bottomLevelIndex = it->second;

    if (bottomLevelIndex >= m_blasRegistry.bottomLevels.size() || !m_blasRegistry.bottomLevels[bottomLevelIndex])
    {
        return false;
    }

    RayTracingBottomLevelDescription description{};

    RayTracingGeometryDescription geometry{};
    geometry.mesh = mesh;
    geometry.opaque = true;
    geometry.countOverride = countOverride;

    description.geometries.push_back(geometry);

    description.buildPreference = RayTracingAccelerationStructureBuildPreference::FastTrace;
    description.memoryPool = m_blasMemoryPool;

    // RT perf round 9: the object-space bounding radius (small-prop culling).
    if (const MeshBounds& bounds = mesh->GetBounds(); bounds.valid)
    {
        const Vector3 extent = bounds.max - bounds.min;
        description.boundingRadius = 0.5f * std::sqrt(extent.x * extent.x + extent.y * extent.y + extent.z * extent.z);
    }

    auto& bottomLevel = *m_blasRegistry.bottomLevels[bottomLevelIndex];

    // M6: the rebuild replaces a donated result (retired by Rebuild); the micromap array it referenced is retired with it.
    DropMicromapDonation(bottomLevelIndex);
    return bottomLevel.Rebuild(device, commandList, description);
}

bool RayTracingSceneResources::RefreshTLASReferences(
    ID3D12GraphicsCommandList4* commandList,
    unsigned int frameIndex)
{
    if (!commandList || m_membership->instances.empty() || m_blasRegistry.bottomLevelPointers.empty())
    {
        return false;
    }

    return m_membership->topLevel.RefreshBLASReferences(commandList, frameIndex,
        m_membership->instances, m_blasRegistry.bottomLevelPointers);
}

void RayTracingSceneResources::ReleaseRetiredBLASResources()
{
    for (const auto& bottomLevel : m_blasRegistry.bottomLevels)
    {
        if (bottomLevel)
        {
            bottomLevel->ReleaseRetiredResources();
        }
    }
}

std::shared_ptr<BottomLevelAccelerationStructure> RayTracingSceneResources::BuildOpaqueBLAS(
    ID3D12GraphicsCommandList4* commandList, const Mesh& mesh, float boundingRadius)
{
    Microsoft::WRL::ComPtr<ID3D12Device5> device;

    if (FAILED(commandList->GetDevice(IID_PPV_ARGS(&device))))
    {
        return nullptr;
    }

    RayTracingBottomLevelDescription description{};
    description.geometries.push_back({&mesh, true});
    description.buildPreference = RayTracingAccelerationStructureBuildPreference::FastTrace;
    description.memoryPool = m_blasMemoryPool;
    description.boundingRadius = boundingRadius;
    std::shared_ptr<BottomLevelAccelerationStructure> builder(new BottomLevelAccelerationStructure(),
        [](BottomLevelAccelerationStructure* built)
        {
            built->Shutdown();
            delete built;
        });

    if (!builder->Initialize(device.Get(), commandList, description))
    {
        Log::Error("Opacity micromaps: rebuilding a mesh's opaque BLAS after its micromap donation failed.");
        return nullptr;
    }

    return builder;
}

bool RayTracingSceneResources::ApplyLevelDonation(ID3D12GraphicsCommandList4* commandList, const Mesh& mesh, LevelBLAS& level,
    const BottomLevelAccelerationStructure* source, std::shared_ptr<const BLASMemoryAllocation> array)
{
    BLASCompaction::Retired retired;

    if (!source)
    {
        retired.builder = BuildOpaqueBLAS(commandList, mesh, level.blas->GetBoundingRadius());
    }

    const BottomLevelAccelerationStructure* const built = source ? source : retired.builder.get();
    std::shared_ptr<const BLASMemoryAllocation> result = built ? built->GetResultAllocation() : nullptr;

    if (!result)
    {
        return false;
    }

    retired.result = level.blas->AdoptCompactedResult(std::move(result));
    retired.micromapArray = std::exchange(level.micromapArray, std::move(array));
    m_compaction.retired.push_back(std::move(retired));
    RepinActiveDependency(level.blas.get());
    return true;
}

bool RayTracingSceneResources::ApplyMicromapDonation(ID3D12GraphicsCommandList4* commandList, std::size_t bottomLevelIndex,
    const BottomLevelAccelerationStructure* source, std::shared_ptr<const BLASMemoryAllocation> array)
{
    if (bottomLevelIndex >= m_blasRegistry.bottomLevels.size() || !m_blasRegistry.bottomLevels[bottomLevelIndex])
    {
        return false;
    }

    BottomLevelAccelerationStructure& blas = *m_blasRegistry.bottomLevels[bottomLevelIndex];
    std::shared_ptr<const BLASMemoryAllocation> result;
    std::shared_ptr<BottomLevelAccelerationStructure> builder;

    if (source)
    {
        result = source->GetResultAllocation();

        if (!result || !array || blas.IsAwaitingCompaction())
        {
            return false;
        }
    }
    else
    {
        // Undonation: the mesh's opaque BLAS again, built into this frame's list (its build ends in a UAV barrier, so the
        // TLAS update that follows sees it). Its builder keeps the scratch until the frame's fence completed.
        const Mesh* mesh = nullptr;

        for (const auto& [registered, index] : m_blasRegistry.meshToBottomLevel)
        {
            if (index == bottomLevelIndex)
            {
                mesh = registered;
                break;
            }
        }

        builder = mesh ? BuildOpaqueBLAS(commandList, *mesh, blas.GetBoundingRadius()) : nullptr;

        if (!builder)
        {
            return false;
        }

        result = builder->GetResultAllocation();
    }

    // The registry BLAS adopts the new result; the previous one (and a previous donation's array) retire once the TLAS
    // updates that drop them were submitted and completed.
    BLASCompaction::Retired retired;
    retired.result = blas.AdoptCompactedResult(std::move(result));
    retired.builder = std::move(builder);

    if (const auto previous = m_micromapDonations.find(bottomLevelIndex); previous != m_micromapDonations.end())
    {
        retired.micromapArray = std::move(previous->second.array);
        m_micromapDonations.erase(previous);
    }

    m_compaction.retired.push_back(std::move(retired));

    if (source)
    {
        m_micromapDonations[bottomLevelIndex] = {source, std::move(array)};
    }

    RepinActiveDependency(&blas);
    return true;
}

void RayTracingSceneResources::DropMicromapDonation(std::size_t bottomLevelIndex)
{
    if (const auto donated = m_micromapDonations.find(bottomLevelIndex); donated != m_micromapDonations.end())
    {
        BLASCompaction::Retired retired;
        retired.micromapArray = std::move(donated->second.array);
        m_compaction.retired.push_back(std::move(retired));
        m_micromapDonations.erase(donated);
    }
}

std::string RayTracingSceneResources::OpacityStateSummaryForTesting() const
{
    if (!m_membership)
    {
        return "none";
    }

    std::uint64_t hash = 1469598103934665603ull;
    std::size_t own = 0;
    std::size_t donated = 0;
    std::size_t forced = 0;
    const auto mix = [&](std::uint64_t value)
    {
        hash = (hash ^ value) * 1099511628211ull;
    };

    for (std::size_t index = 0; index < m_membership->instances.size(); ++index)
    {
        const RayTracingInstanceDescription& instance = m_membership->instances[index];
        bool viaDonation = false;

        if (instance.levelMesh)
        {
            const auto level = m_levelBLAS.find(instance.levelMesh->GetLevelID());
            viaDonation = level != m_levelBLAS.end() && level->second.micromapArray != nullptr;
        }
        else if (!instance.IsPlaceholder())
        {
            const auto donation = m_micromapDonations.find(instance.bottomLevelIndex);
            viaDonation = donation != m_micromapDonations.end() && donation->second.array != nullptr;
        }

        const bool viaOwn = instance.opacityMicromapBottomLevel != nullptr;
        own += viaOwn ? 1 : 0;
        donated += viaDonation && !viaOwn ? 1 : 0;
        forced += instance.flags != 0 ? 1 : 0;
        mix(index);
        mix(instance.flags | (std::uint64_t(instance.mask) << 8) | (std::uint64_t(instance.shadowRaysOnly) << 16) |
            (std::uint64_t(instance.unseenByRays) << 17) | (std::uint64_t(viaOwn) << 18) | (std::uint64_t(viaDonation) << 19));
    }

    char text[160];
    std::snprintf(text, sizeof(text), "instances=%zu|forceNonOpaque=%zu|ownOMM=%zu|donatedOMM=%zu|hash=%016llx",
        m_membership->instances.size(), forced, own, donated, static_cast<unsigned long long>(hash));
    return text;
}

void RayTracingSceneResources::RetryMicromapDonations()
{
    if (m_membership && m_maskedMaterialRevision != 0)
    {
        m_membership->maskedMaterialRevision = 0;
    }
}

bool RayTracingSceneResources::IsCompactionEntryCurrent(const BLASCompaction::Entry& entry) const
{
    if (entry.level != 0)
    {
        const auto level = m_levelBLAS.find(entry.level);
        return level != m_levelBLAS.end() && level->second.blas.get() == entry.blas && entry.source &&
            entry.blas->GetGPUAddress() == entry.source->GetGPUAddress();
    }

    const auto registered = m_blasRegistry.meshToBottomLevel.find(entry.mesh);

    return registered != m_blasRegistry.meshToBottomLevel.end() && registered->second < m_blasRegistry.bottomLevels.size() &&
        m_blasRegistry.bottomLevels[registered->second].get() == entry.blas && entry.source &&
        entry.blas->GetGPUAddress() == entry.source->GetGPUAddress();
}

void RayTracingSceneResources::AdvanceBLASCompaction(ID3D12Device5* device, ID3D12GraphicsCommandList4* commandList,
    std::uint64_t submissionLifetime, std::uint64_t lastSubmittedFence, std::uint64_t completedFence)
{
    auto& compaction = m_compaction;

    if (!device || !commandList || !m_membership)
    {
        return;
    }

    const auto completed = [&](std::uint64_t lifetime, std::uint64_t fence)
    {
        // A new submission lifetime means the previous context was drained.
        return lifetime != submissionLifetime || fence <= completedFence;
    };

    // Replaced results: stamped once no instance waits for its TLAS update (that update was recorded by a frame now
    // submitted), released once the stamp's fence completed.
    for (auto& retired : compaction.retired)
    {
        if (!retired.stamped && !HasPendingInstanceChanges())
        {
            retired.stamped = true;
            retired.submissionLifetime = submissionLifetime;
            retired.fence = lastSubmittedFence;
        }
    }

    std::erase_if(compaction.retired, [&](const BLASCompaction::Retired& retired)
    {
        return retired.stamped && completed(retired.submissionLifetime, retired.fence);
    });

    switch (compaction.stage)
    {
    case BLASCompaction::Stage::SizesRecorded:
    case BLASCompaction::Stage::CopiesRecorded:
        // The previous recording never reached submission: its command list was reset, so the step starts over.
        compaction.batch.clear();
        compaction.stage = BLASCompaction::Stage::Idle;
        break;
    case BLASCompaction::Stage::SizesSubmitted:
        if (completed(compaction.submissionLifetime, compaction.fence))
        {
            RecordCompactionCopies(device, commandList);
        }

        return;
    case BLASCompaction::Stage::CopiesSubmitted:
        // A candidate validates the BLAS addresses it pinned: the swap waits for it.
        if (!m_candidate && completed(compaction.submissionLifetime, compaction.fence))
        {
            AdoptCompactionCopies();
        }

        return;
    default:
        break;
    }

    if (compaction.scan && !m_candidate)
    {
        compaction.scan = RecordCompactionSizes(device, commandList);
    }
}

bool RayTracingSceneResources::RecordCompactionSizes(ID3D12Device5* device, ID3D12GraphicsCommandList4* commandList)
{
    auto& compaction = m_compaction;
    std::vector<D3D12_GPU_VIRTUAL_ADDRESS> sources;
    std::uint64_t sourceBytes = 0;

    // False once the batch is full.
    const auto add = [&](const Mesh* mesh, BottomLevelAccelerationStructure* blas, std::uint64_t level)
    {
        if (!blas || !blas->IsAwaitingCompaction() || !blas->GetResultAllocation())
        {
            return true;
        }

        const std::uint64_t bytes = blas->GetResultAllocation()->GetSize();

        if (compaction.batch.size() >= CompactionSlots || (!compaction.batch.empty() && sourceBytes + bytes > CompactionBatchBytes))
        {
            return false;
        }

        compaction.batch.push_back({mesh, blas, blas->GetResultAllocation(), nullptr, level});
        sources.push_back(blas->GetGPUAddress());
        sourceBytes += bytes;
        return true;
    };

    for (const auto& [mesh, index] : m_blasRegistry.meshToBottomLevel)
    {
        if (!add(mesh, index < m_blasRegistry.bottomLevels.size() ? m_blasRegistry.bottomLevels[index].get() : nullptr, 0))
        {
            break;
        }
    }

    for (const auto& [id, level] : m_levelBLAS)
    {
        if (level.buildGeneration == 0 && !add(nullptr, level.blas.get(), id))
        {
            break;
        }
    }

    if (compaction.batch.empty())
    {
        return false;
    }

    if (!compaction.sizes)
    {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC description{};
        description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        description.Width = CompactionSlots * sizeof(D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE_DESC);
        description.Height = 1;
        description.DepthOrArraySize = 1;
        description.MipLevels = 1;
        description.SampleDesc.Count = 1;
        description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        description.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES readbackHeap{};
        readbackHeap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC readbackDescription = description;
        readbackDescription.Flags = D3D12_RESOURCE_FLAG_NONE;

        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &description, D3D12_RESOURCE_STATE_COMMON,
                nullptr, IID_PPV_ARGS(&compaction.sizes))) ||
            FAILED(device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &readbackDescription,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&compaction.readback))))
        {
            Log::Warning("BLAS compaction is off: its size buffers could not be created.");
            compaction.sizes.Reset();
            compaction.readback.Reset();
            compaction.batch.clear();

            for (const auto& [mesh, index] : m_blasRegistry.meshToBottomLevel)
            {
                if (index < m_blasRegistry.bottomLevels.size() && m_blasRegistry.bottomLevels[index])
                {
                    m_blasRegistry.bottomLevels[index]->SkipCompaction();
                }
            }

            return false;
        }

        compaction.sizes->SetName(L"BLAS compaction sizes");
        compaction.readback->SetName(L"BLAS compaction size readback");
    }

    // The sizes buffer rests in COMMON between steps (buffers decay to it after each submission).
    const auto transition = [&](D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
    {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = compaction.sizes.Get();
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = before;
        barrier.Transition.StateAfter = after;
        commandList->ResourceBarrier(1, &barrier);
    };

    transition(D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC info{};
    info.DestBuffer = compaction.sizes->GetGPUVirtualAddress();
    info.InfoType = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE;
    commandList->EmitRaytracingAccelerationStructurePostbuildInfo(&info, static_cast<UINT>(sources.size()), sources.data());
    transition(D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    commandList->CopyBufferRegion(compaction.readback.Get(), 0, compaction.sizes.Get(), 0,
        sources.size() * sizeof(D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE_DESC));
    transition(D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    compaction.stage = BLASCompaction::Stage::SizesRecorded;
    // Scanned again after this batch, for what did not fit; a scan that finds nothing ends the scanning.
    return true;
}

void RayTracingSceneResources::RecordCompactionCopies(ID3D12Device5* device, ID3D12GraphicsCommandList4* commandList)
{
    auto& compaction = m_compaction;
    const std::size_t count = compaction.batch.size();
    std::vector<D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE_DESC> sizes(count);
    const D3D12_RANGE read{0, count * sizeof(sizes[0])};
    void* mapped = nullptr;

    if (FAILED(compaction.readback->Map(0, &read, &mapped)))
    {
        for (auto& entry : compaction.batch)
        {
            if (IsCompactionEntryCurrent(entry))
            {
                entry.blas->SkipCompaction();
            }
        }

        compaction.batch.clear();
        compaction.stage = BLASCompaction::Stage::Idle;
        return;
    }

    std::memcpy(sizes.data(), mapped, count * sizeof(sizes[0]));
    const D3D12_RANGE written{0, 0};
    compaction.readback->Unmap(0, &written);
    std::vector<BLASCompaction::Entry> copies;

    for (std::size_t index = 0; index < count; ++index)
    {
        auto& entry = compaction.batch[index];
        const std::uint64_t bytes = sizes[index].CompactedSizeInBytes;

        if (!IsCompactionEntryCurrent(entry))
        {
            continue; // Rebuilt or no longer resident: nothing to replace.
        }

        // A compacted copy no smaller than its source (or no size) saves nothing.
        if (bytes == 0 || bytes >= entry.source->GetSize())
        {
            entry.blas->SkipCompaction();
            continue;
        }

        entry.compacted = BottomLevelAccelerationStructure::RecordCompactedCopy(device, commandList, m_blasMemoryPool,
            entry.source->GetGPUAddress(), bytes);

        if (!entry.compacted)
        {
            entry.blas->SkipCompaction();
            continue;
        }

        copies.push_back(std::move(entry));
    }

    compaction.batch = std::move(copies);
    compaction.stage = compaction.batch.empty() ? BLASCompaction::Stage::Idle : BLASCompaction::Stage::CopiesRecorded;
    RetryMicromapDonations();
}

void RayTracingSceneResources::AdoptCompactionCopies()
{
    auto& compaction = m_compaction;
    std::vector<std::size_t> indices;
    std::unordered_set<const BottomLevelAccelerationStructure*> levels;

    for (auto& entry : compaction.batch)
    {
        // A copy of a BLAS that was since rebuilt or released is dropped: nothing references it.
        if (!IsCompactionEntryCurrent(entry))
        {
            continue;
        }

        const std::uint64_t sourceBytes = entry.source->GetSize();
        const std::uint64_t compactedBytes = entry.compacted->GetSize();
        compaction.retired.push_back({entry.blas->AdoptCompactedResult(std::move(entry.compacted))});
        RepinActiveDependency(entry.blas);
        BLASMemoryPool::RecordCompaction(m_blasMemoryPool, sourceBytes, compactedBytes);

        if (entry.level != 0)
        {
            levels.insert(entry.blas);
        }
        else
        {
            indices.push_back(m_blasRegistry.meshToBottomLevel.at(entry.mesh));
        }
    }

    compaction.batch.clear();
    compaction.stage = BLASCompaction::Stage::Idle;
    RetryMicromapDonations();

    if (indices.empty() && levels.empty())
    {
        return;
    }

    // The next TLAS update writes the new addresses (TopLevelAccelerationStructure::Update reads them from the registry).
    std::sort(indices.begin(), indices.end());
    auto& membership = *m_membership;

    for (std::size_t instance = 0; instance < membership.instances.size(); ++instance)
    {
        const auto& description = membership.instances[instance];

        if (!description.IsPlaceholder() && (levels.contains(description.levelBottomLevel) ||
            std::binary_search(indices.begin(), indices.end(), description.bottomLevelIndex)))
        {
            membership.pendingInstances.push_back(instance);
        }
    }
}

void RayTracingSceneResources::CommitBLASCompactionSubmission(bool executed, std::uint64_t submissionLifetime,
    std::uint64_t fence)
{
    auto& compaction = m_compaction;

    if (compaction.stage != BLASCompaction::Stage::SizesRecorded && compaction.stage != BLASCompaction::Stage::CopiesRecorded)
    {
        return;
    }

    if (!executed)
    {
        // The commands may still run: their sources and copies stay pinned until the drained Shutdown. The BLASes stay
        // awaiting compaction and are scanned again.
        for (auto& entry : compaction.batch)
        {
            compaction.uncertain.push_back(std::move(entry.source));

            if (entry.compacted)
            {
                compaction.uncertain.push_back(std::move(entry.compacted));
            }
        }

        compaction.batch.clear();
        compaction.stage = BLASCompaction::Stage::Idle;
        compaction.scan = true;
        return;
    }

    compaction.stage = compaction.stage == BLASCompaction::Stage::SizesRecorded ? BLASCompaction::Stage::SizesSubmitted :
        BLASCompaction::Stage::CopiesSubmitted;
    compaction.submissionLifetime = submissionLifetime;
    compaction.fence = fence;
}

SceneBLASRetirementBatchIdentity RayTracingSceneResources::GetExclusiveRetirementBatch(const Mesh* mesh) const
{
    if (!mesh || m_blasRegistry.retirementLifetime == 0)
    {
        return {};
    }

    const auto registered = m_blasRegistry.meshToBottomLevel.find(mesh);

    if (registered == m_blasRegistry.meshToBottomLevel.end() || registered->second >= m_blasRegistry.bottomLevels.size())
    {
        return {};
    }

    const auto* expected = m_blasRegistry.bottomLevels[registered->second].get();

    if (!expected)
    {
        return {};
    }

    for (const auto& bottomLevel : m_blasRegistry.bottomLevels)
    {
        if (!bottomLevel || (bottomLevel.get() != expected && bottomLevel->GetRetirementBatchCount() != 0))
        {
            return {};
        }
    }

    const auto batch = expected->GetExclusiveRetirementBatch();

    if (!expected->ValidateRetirementBatch(batch))
    {
        return {};
    }

    return {m_blasRegistry.retirementLifetime, batch};
}

bool RayTracingSceneResources::ValidateRetirementBatch(

    const Mesh* mesh,
    SceneBLASRetirementBatchIdentity identity) const
{
    const auto current = GetExclusiveRetirementBatch(mesh);

    return identity.sceneLifetime != 0 && identity.sceneLifetime == current.sceneLifetime &&

           identity.blas.ownerLifetime != 0 && identity.blas.ownerLifetime == current.blas.ownerLifetime &&

           identity.blas.batchID != 0 && identity.blas.batchID == current.blas.batchID;
}

bool RayTracingSceneResources::ReleaseRetirementBatch(
    const Mesh* mesh,
    SceneBLASRetirementBatchIdentity identity,
    bool gpuCompletionConfirmed,
    bool referencesSafe)
{
    if (!gpuCompletionConfirmed || !referencesSafe || !ValidateRetirementBatch(mesh, identity))
    {
        return false;
    }

    const auto registered = m_blasRegistry.meshToBottomLevel.find(mesh);

    return m_blasRegistry.bottomLevels[registered->second]->ReleaseRetirementBatch(identity.blas, gpuCompletionConfirmed,
        referencesSafe);
}

void RayTracingSceneResources::MembershipSnapshot::Shutdown()
{
    topLevel.Shutdown();

    instanceDataBuffer.Shutdown();
    triangleSlots.Shutdown();
    slotMaterials.Shutdown();

    slotGeometry.clear();
    materialBindings.clear();
    slotMaterialIndices.clear();
    instanceRecords.clear();
    residentInstances = static_cast<std::size_t>(-1);
    bindingScene = 0;
    // The instances are gone, so the next ones start without opacity flags: the next Update must apply the masked set again
    // (a scene rebuilt in this snapshot, such as entering Play, would otherwise trace masked materials opaque).
    maskedMaterialRevision = 0;

    // ECS phase 9 (9e-8): the dead BLASes a compaction retired with this membership.
    for(auto& blas : retiredBLAS)
    {
        if(blas)
        {
            blas->Shutdown();
        }
    }

    retiredBLAS.clear();

    instances.clear();
    renderObjectToInstance.clear();

    recordingGeneration = 0;
    lastUseFence = 0;
    fenceLifetime = 0;
    submissionUncertain = false;

    dependencyOwner.reset();
}

void RayTracingSceneResources::StableBLASRegistry::Shutdown()
{
    retirementLifetime = 0;

    for (auto& bottomLevel : bottomLevels)
    {
        bottomLevel->Shutdown();
    }

    bottomLevelPointers.clear();
    bottomLevels.clear();
    meshToBottomLevel.clear();
}

void RayTracingSceneResources::Shutdown()
{
    // Caller retains the existing GPU-drain/recording-abandonment obligation.
    // No TLAS or membership descriptor may outlive its referenced BLAS/meshes.
    m_blasRegistry.retirementLifetime = 0;

    // M5: the opacity-micromap BLASes of this scene's meshes (drained like everything else here).
    if (m_opacityMicromaps)
    {
        m_opacityMicromaps->ReleaseEntries();
    }
    ShutdownReplacementCandidate();
    for(auto& bindings : m_retiredMaterialBindings)
        bindings.reset();
    for(auto& table : m_tablePool)
        table->Shutdown();
    m_tablePool.clear();
    m_membership->Shutdown();

    for (auto& snapshot : m_retiredMemberships)
    {
        if (snapshot)
        {
            snapshot->Shutdown();
            snapshot.reset();
        }
    }

    // Threads phase 8: drained, so every pinned compaction source, copy and replaced result is released.
    m_compaction.batch.clear();
    m_compaction.retired.clear();
    m_compaction.uncertain.clear();
    m_compaction.stage = BLASCompaction::Stage::Idle;
    m_compaction.scan = false;
    m_micromapDonations.clear();
    ShutdownLevels();
    m_blasRegistry.Shutdown();
    m_tableCopyJobs.clear();

    if (m_recordFixupReady)
    {
        m_recordFixupPipeline.Shutdown();
        m_recordFixupReady = false;
    }

    if (m_placeholderBottomLevel)
    {
        m_placeholderBottomLevel->Shutdown();
        m_placeholderBottomLevel.reset();
    }

    if (m_placeholderMesh)
    {
        m_placeholderMesh->Shutdown();
        m_placeholderMesh.reset();
    }
}

const TopLevelAccelerationStructure& RayTracingSceneResources::GetTopLevel() const
{
    return m_membership->topLevel;
}

unsigned int RayTracingSceneResources::GetInstanceDataDescriptorIndex() const
{
#ifndef NDEBUG
    // ECS phase 9 (9b-4): a pass reading the tables while a queued fill is not recorded on the current recording would read
    // unfilled buffers (the fill is recorded when the recording begins).
    for (const auto& job : m_tableCopyJobs)
    {
        if (m_membership->recordingGeneration && !job->fence &&
            (!job->recordedGeneration || job->recordedGeneration != m_membership->recordingGeneration))
        {
            Log::Error("ECS phase 9 (9b-4): a pass reads the lookup tables before their queued fill was recorded on this recording.");
            break;
        }
    }
#endif

    return m_levelRecordsActive ? m_levelRecords->GetDescriptorIndex() : m_membership->instanceDataBuffer.GetDescriptorIndex();
}

std::size_t RayTracingSceneResources::GetInstanceCount() const
{
    return ResidentInstanceCount(*m_membership);
}

void RayTracingSceneResources::RecordTableCopies(ID3D12GraphicsCommandList4* commands, std::uint64_t generation) noexcept
{
    if (!commands || !generation || !m_recordFixupReady)
    {
        return;
    }

    // An unrecorded fill is valid only while its destinations are the membership's live tables (a later publication merges
    // into it, keeping that). A scene build or a membership adoption that replaced the tables meanwhile drops it: its
    // retired sources go back to their own fence.
    std::erase_if(m_tableCopyJobs, [&](const std::unique_ptr<TableCopyJob>& job)
    {
        const bool stale = !job->recordedGeneration && !job->fence && (!m_membership ||
            job->destinationRecords.Get() != m_membership->instanceDataBuffer.GetResource() ||
            job->destinationSlots.Get() != m_membership->slotMaterials.GetResource());

        if (stale && job->retired)
        {
            job->retired->fence = job->retiredFence;
        }

        return stale;
    });

    const auto transition = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
    {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = resource;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = before;
        barrier.Transition.StateAfter = after;
        commands->ResourceBarrier(1, &barrier);
    };
    bool heapsSet = false;

    // In queue order: a later job copies from an earlier one's destinations, which it has filled above on this list.
    for (const auto& job : m_tableCopyJobs)
    {
        if (job->recordedGeneration || job->fence)
        {
            continue;
        }

        commands->CopyBufferRegion(job->destinationRecords.Get(), 0, job->sourceRecords.Get(), 0, job->recordPrefixBytes);
        commands->CopyBufferRegion(job->destinationSlots.Get(), 0, job->sourceSlots.Get(), 0, job->slotPrefixBytes);

        // In publication order: a later patch of the same record overwrites an earlier one.
        for (const auto& patch : job->recordPatches)
        {
            commands->CopyBufferRegion(job->destinationRecords.Get(), patch.record * sizeof(RayTracingInstanceData),
                job->staging[patch.staging].Get(), job->staging[patch.staging].offset + patch.offset, sizeof(RayTracingInstanceData));
        }

        for (const auto& tail : job->slotTails)
        {
            commands->CopyBufferRegion(job->destinationSlots.Get(), tail.destinationOffset, job->staging[tail.staging].Get(),
                job->staging[tail.staging].offset + tail.offset, tail.bytes);
        }

        transition(job->destinationSlots.Get(), D3D12_RESOURCE_STATE_COPY_DEST, TableReadState);
        transition(job->destinationRecords.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        if (!heapsSet)
        {
            ID3D12DescriptorHeap* const heaps[] = {m_placeholderDescriptorHeap->GetHeap()};
            commands->SetDescriptorHeaps(1, heaps);
            heapsSet = true;
        }

        m_recordFixupPipeline.Bind(commands);
        commands->SetComputeRootConstantBufferView(0, job->fixupConstants.GetGPUAddress());
        commands->Dispatch((job->recordCount + 63) / 64, 1, 1);
        transition(job->destinationRecords.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, TableReadState);
        job->recordedGeneration = generation;
    }
}

bool RayTracingSceneResources::ReferencesMesh(const Mesh* mesh) const
{
    return DescribeMeshReference(mesh) != nullptr;
}

const char* RayTracingSceneResources::DescribeMeshReference(const Mesh* mesh) const
{
    if(!mesh)
    {
        return nullptr;
    }

    if(m_candidate)
    {
        return "candidate";
    }

    if(std::any_of(m_retiredMemberships.begin(), m_retiredMemberships.end(), [](const auto& retired) { return retired != nullptr; }))
    {
        return "retired membership";
    }

    if(m_blasRegistry.meshToBottomLevel.contains(mesh))
    {
        return "BLAS registry";
    }

    if(std::any_of(m_compaction.batch.begin(), m_compaction.batch.end(),
        [mesh](const BLASCompaction::Entry& entry) { return entry.mesh == mesh; }))
    {
        return "BLAS compaction";
    }

    if(std::any_of(m_poseMicromapRequests.begin(), m_poseMicromapRequests.end(),
        [mesh](const PoseMicromapRequest& request) { return request.pose == mesh; }))
    {
        return "micromap request";
    }

    if(!m_membership)
    {
        return nullptr;
    }

    if(m_membership->slotGeometry.contains(mesh) || m_membership->triangleOffsets.contains(mesh))
    {
        return "membership geometry";
    }

    for(std::size_t index = 0; index < m_membership->materialBindings.size(); ++index)
    {
        if(m_membership->materialBindings[index].mesh == mesh)
        {
            return "membership binding";
        }
    }

    return nullptr;
}

bool RayTracingSceneResources::ReferencesMaterial(const Material* material) const
{
    if(!material)
    {
        return false;
    }

    if(m_candidate || std::any_of(m_retiredMemberships.begin(), m_retiredMemberships.end(),
        [](const auto& retired) { return retired != nullptr; }))
    {
        return true;
    }

    if(!m_membership)
    {
        return false;
    }

    for(std::size_t index = 0; index < m_membership->materialBindings.size(); ++index)
    {
        const RenderSlotBinding& binding = m_membership->materialBindings[index];

        if(binding.material == material || std::any_of(binding.slotMaterials.begin(), binding.slotMaterials.end(),
            [material](const auto& entry) { return entry.second == material; }))
        {
            return true;
        }
    }

    return false;
}

bool RayTracingSceneResources::EvaluateRegistryCompaction(const Scene& scene)
{
    if(m_compactRegistry || m_blasRegistry.bottomLevels.empty())
    {
        return m_compactRegistry;
    }

    std::unordered_set<const Mesh*> bound;

    for(const RenderSlotRow object : scene.GetSlots())
    {
        if(object.GetMesh())
        {
            bound.insert(object.GetMesh());
        }
    }

    std::uint64_t total = 0;
    std::uint64_t dead = 0;

    for(const auto& [mesh, index] : m_blasRegistry.meshToBottomLevel)
    {
        const auto& allocation = index < m_blasRegistry.bottomLevels.size() && m_blasRegistry.bottomLevels[index] ?
            m_blasRegistry.bottomLevels[index]->GetResultAllocation() : nullptr;
        const std::uint64_t bytes = allocation ? allocation->GetSize() : 0;
        total += bytes;
        dead += bound.contains(mesh) ? 0 : bytes;
    }

    m_compactRegistry = m_forceRegistryCompactionForTesting ||
        (dead >= CompactionMinBytes && static_cast<double>(dead) > CompactionFraction * static_cast<double>(total));
    StreamingTelemetry::Add(StreamingTelemetry::Metric::RegistryCompactionRequests, m_compactRegistry ? 1 : 0);
    return m_compactRegistry;
}

bool RayTracingSceneResources::AcquireTable(ID3D12Device* device, DescriptorHeap& heap, bool unordered, std::size_t elementSize,
    unsigned int count, StructuredBuffer& table)
{
    table.Shutdown();
    // A/B: ENGINE_9E0_NO_TABLE_POOL=1 creates every table fresh (the readback checks compare both against the CPU copies).
    static const bool poolDisabled = std::getenv("ENGINE_9E0_NO_TABLE_POOL") != nullptr;

    for(auto pooled = m_tablePool.begin(); !poolDisabled && pooled != m_tablePool.end(); ++pooled)
    {
        StructuredBuffer& candidate = **pooled;
        const bool kind = (candidate.GetUAVDescriptorIndex() != UINT_MAX) == unordered && candidate.GetElementSize() == elementSize;

        if(kind && candidate.GetElementCount() >= count && candidate.GetElementCount() <= (std::max)(count, 64u) * 2)
        {
            table.Swap(candidate);
            m_tablePool.erase(pooled);
            StreamingTelemetry::Add(StreamingTelemetry::Metric::PooledTableReuses, 1);
            return true;
        }
    }

    const unsigned int capacity = count + (std::max)(count / 4, 64u);
    const StreamingTelemetry::SampleScope sample(StreamingTelemetry::Sample::CandidateTableCreate);
    StreamingTelemetry::Add(StreamingTelemetry::Metric::PooledTableCreations, 1);
    return unordered ? table.InitializeUnorderedStorage(device, elementSize, capacity, heap) :
        table.InitializeStorage(device, elementSize, capacity, heap);
}

void RayTracingSceneResources::ReturnTable(StructuredBuffer& table) noexcept
{
    ID3D12Resource* resource = table.GetResource();

    if(!resource)
    {
        return;
    }

    D3D12_HEAP_PROPERTIES properties{};
    D3D12_HEAP_FLAGS flags{};
    const bool defaultHeap = SUCCEEDED(resource->GetHeapProperties(&properties, &flags)) && properties.Type == D3D12_HEAP_TYPE_DEFAULT;

    // Only a table nothing else holds (a queued table fill or a candidate pins its sources with references of their own).
    resource->AddRef();
    const ULONG references = resource->Release();

    if(!defaultHeap || references != 1)
    {
        table.Shutdown();
        return;
    }

    try
    {
        auto pooled = std::make_unique<StructuredBuffer>();
        pooled->Swap(table);
        m_tablePool.push_back(std::move(pooled));

        // The oldest go first past the depth of a kind.
        const bool unordered = m_tablePool.back()->GetUAVDescriptorIndex() != UINT_MAX;
        const std::size_t elementSize = m_tablePool.back()->GetElementSize();
        std::size_t ofKind = 0;

        for(const auto& entry : m_tablePool)
        {
            ofKind += (entry->GetUAVDescriptorIndex() != UINT_MAX) == unordered && entry->GetElementSize() == elementSize ? 1 : 0;
        }

        for(auto entry = m_tablePool.begin(); ofKind > TablePoolDepth && entry != m_tablePool.end();)
        {
            if(((*entry)->GetUAVDescriptorIndex() != UINT_MAX) == unordered && (*entry)->GetElementSize() == elementSize)
            {
                (*entry)->Shutdown();
                entry = m_tablePool.erase(entry);
                --ofKind;
            }
            else
            {
                ++entry;
            }
        }
    }
    catch(const std::bad_alloc&)
    {
        table.Shutdown();
    }
}

bool RayTracingSceneResources::AllocateStaging(ID3D12Device* device, std::uint64_t bytes, StagingSpan& span, void** mapped)
{
    span.Reset();

    if(!device || bytes == 0)
    {
        return false;
    }

    if(!m_stagingRing.IsInitialized() && m_stagingRing.Initialize(device, StagingRingBytes))
    {
        MemoryRegistry::TrackResource(m_stagingRing.GetResource());
    }

    if(m_stagingRing.Allocate(bytes, span, mapped))
    {
        StreamingTelemetry::Add(StreamingTelemetry::Metric::StagingRingRanges, 1);
        return true;
    }

    // Too large for the ring, or the ring full of live staging: an upload buffer of its own (kept mapped; released with it).
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    description.Width = bytes;
    description.Height = 1;
    description.DepthOrArraySize = 1;
    description.MipLevels = 1;
    description.SampleDesc.Count = 1;
    description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const D3D12_RANGE none{0, 0};
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;

    if(FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &description, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
        IID_PPV_ARGS(&resource))) || FAILED(resource->Map(0, &none, mapped)))
    {
        return false;
    }

    MemoryRegistry::TrackResource(resource);
    StreamingTelemetry::Add(StreamingTelemetry::Metric::StagingFallbacks, 1);
    span.resource = std::move(resource);
    span.offset = 0;
    return true;
}

bool RayTracingSceneResources::EnsureRecordFixup(ID3D12Device* device)
{
    if (m_recordFixupReady || m_recordFixupFailed)
    {
        return m_recordFixupReady;
    }

    const Shader* shader = m_shaderLibrary ?
        m_shaderLibrary->Load({"RayTracingRecordFixup.hlsl", "main", ShaderStage::Compute}) : nullptr;
    ComputePipelineDescription description{};
    description.computeShader = shader;
    RootParameterDescription constants{};
    constants.type = RootParameterType::ConstantBuffer;
    constants.shaderRegister = 0;
    constants.visibility = D3D12_SHADER_VISIBILITY_ALL;
    description.rootParameters.push_back(constants);

    if (!shader || !m_recordFixupPipeline.Initialize(device, description))
    {
        Log::Error("ECS phase 9 (9b-4): the record fix-up pass is unavailable; residency candidates upload whole tables.");
        m_recordFixupFailed = true;
        return false;
    }

    m_recordFixupReady = true;
    return true;
}

bool RayTracingSceneResources::EnsurePlaceholder(ID3D12Device5* device, ID3D12GraphicsCommandList4* commandList)
{
    if (m_placeholderBottomLevel)
    {
        return true;
    }

    if (!device || !commandList || !m_placeholderUploader || !m_placeholderDescriptorHeap)
    {
        return false;
    }

    ResourceUploader& uploader = *m_placeholderUploader;
    DescriptorHeap& descriptorHeap = *m_placeholderDescriptorHeap;

    // A degenerate (zero-area), finite triangle: never hit, and its instances may switch to and from real BLASes in updates.
    const Vertex vertices[3]{};
    const unsigned int indices[3]{0, 1, 2};
    auto mesh = std::make_unique<Mesh>();

    if (!mesh->Initialize(device, uploader, descriptorHeap, vertices, 3, CreateVertexLayout(), indices, 3))
    {
        return false;
    }

    RayTracingBottomLevelDescription description{};
    RayTracingGeometryDescription geometry{};
    geometry.mesh = mesh.get();
    geometry.opaque = true;
    description.geometries.push_back(geometry);
    description.buildPreference = RayTracingAccelerationStructureBuildPreference::FastTrace;
    auto bottomLevel = std::make_unique<BottomLevelAccelerationStructure>();

    if (!bottomLevel->Initialize(device, commandList, description))
    {
        mesh->Shutdown();
        return false;
    }

    m_placeholderMesh = std::move(mesh);
    m_placeholderBottomLevel = std::move(bottomLevel);
    return true;
}

bool RayTracingSceneResources::InitializeMaterialSlots(ID3D12Device5* device, ResourceUploader& uploader,
    DescriptorHeap& heap, const Scene& scene, std::vector<RayTracingInstanceData>& instances)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::AccelerationStructures);

    std::vector<unsigned int> triangles{0};
    std::vector<unsigned int> materials;

    if (!BuildMaterialSlotData(*m_membership, RenderSlotView(scene), instances, triangles, materials))
    {
        return false;
    }

    if(materials.empty() ||
        !m_membership->triangleSlots.Initialize(device, uploader, triangles.data(), sizeof(unsigned int),
            static_cast<unsigned int>(triangles.size()), heap, TableReadState) ||
        !m_membership->slotMaterials.Initialize(device, uploader, materials.data(), sizeof(unsigned int),
            static_cast<unsigned int>(materials.size()), heap, TableReadState))
    {
        Log::Error("Failed to allocate DXR material-slot lookup buffers.");
        return false;
    }

    PatchTableDescriptors(*m_membership, instances);
    // ECS phase 9 (9b-4): the dense table, kept for candidates that copy it.
    m_membership->slotMaterialTable.Assign(materials);
    m_membership->slotMaterialLive = materials.size();

    return true;
}

bool RayTracingSceneResources::ValidateMaterialBindings(const Scene& scene) const
{
    const RenderSlotView slots(scene);

    if(!scene.HasRenderableMeshes() && m_membership->instances.empty())
    {
        return true;
    }

    if(slots.Count() != m_membership->materialBindings.size())
    {
        return false;
    }

    const auto slotValid = [&](size_t i)
    {
        const Mesh* const mesh = slots.GetMesh(i);
        const auto& previous = m_membership->materialBindings[i];

        if(!mesh && i < m_membership->maskedSlots.size() && m_membership->maskedSlots[i] != 0)
        {
            return true;
        }

        if (mesh != previous.mesh)
        {
            return false;
        }

        // Pending authored bindings have no shader-visible instance or lookup
        // entries. Candidate validation separately checks their current epochs,
        // full binding maps and eventual material indices before publication.
        if (!mesh)
        {
            return true;
        }

        if (slots.GetMaterial(i) != previous.material || slots.GetSlotMaterials(i) != previous.slotMaterials)
        {
            return false;
        }

        const auto& current = mesh->GetMetadata();
        const auto& original = *m_membership->slotGeometry.at(mesh);

        if(current.materialSlots != original.materialSlots ||
            (current.materialSlots.size() > 1 && current.submeshes != original.submeshes))
        {
            return false;
        }

        if(current.materialSlots.size() == 1)
        {
            const auto count = mesh->IsIndexed() ? mesh->GetIndexCount() : mesh->GetVertexCount();

            if(current.submeshes.size() != 1 || current.submeshes.front().firstIndex != 0 ||
                current.submeshes.front().materialSlot != 0 || current.submeshes.front().indexCount != count ||
                count == 0 || count % 3 != 0)
            {
                return false;
            }
        }

        for(size_t slot = 0; slot < current.materialSlots.size(); ++slot)
        {
            const auto* material = slots.GetSlotMaterial(i, current.materialSlots[slot].id);

            if(!material || material->gpuIndex != m_membership->slotMaterialIndices[i][slot])
            {
                return false;
            }
        }

        return true;
    };

    // ECS phase 9 (9e-0): only the slots the scene's binding journal wrote since the membership's bindings were taken (every
    // other slot holds them, and a mesh's metadata is fixed once it is resident). Unknown: every slot.
    bool journaled = false;

    try
    {
        journaled = m_membership->bindingScene == scene.GetIdentity() && m_membership->materialIndexStamp == m_materialIndexStamp &&
            scene.CollectBindingWrites(m_membership->bindingSequence, m_bindingWrites);
    }
    catch(const std::bad_alloc&)
    {
        journaled = false;
    }

    bool valid = true;

    if(journaled)
    {
        for(const RenderObjectID slot : m_bindingWrites)
        {
            if(slot < slots.Count() && !slotValid(slot))
            {
                valid = false;
                break;
            }
        }
    }

#ifndef NDEBUG
    // Debug compare (ECS check on): the whole compare agrees.
    const bool compareWhole = journaled && valid && SceneEcsShadow::CheckEnabled();
#else
    const bool compareWhole = false;
#endif

    if(!journaled || compareWhole)
    {
        for(size_t i = 0; i < slots.Count(); ++i)
        {
            if(!slotValid(i))
            {
                if(compareWhole)
                {
                    Log::Error("ECS phase 9 (9e-0): the binding journal missed slot " + std::to_string(i) +
                        " (the material-binding validation).");
                }

                valid = false;
                break;
            }
        }
    }

    return valid;
}

bool RayTracingSceneResources::BeginMembershipRecording(std::uint64_t generation)
{
    if (!generation || !m_membership || m_membership->recordingGeneration || m_membership->submissionUncertain)
    {
        return false;
    }

    m_membership->recordingGeneration = generation;
    m_lastRecordingGeneration = generation;
    return true;
}

bool RayTracingSceneResources::AttemptMembershipSubmission(std::uint64_t generation)
{
    if (!m_membership || !generation || m_membership->recordingGeneration != generation ||
        m_membership->submissionUncertain)
    {
        return false;
    }

    // Arm BEFORE Execute: signal failure cannot expose the previous fence as
    // proof that this recording is complete (or that it was never submitted).
    if (!AttemptCandidateSubmission(generation))
    {
        return false;
    }

    m_membership->submissionUncertain = true;
    return true;
}

bool RayTracingSceneResources::ConfirmMembershipSubmission(std::uint64_t generation, const CommandContext& context)
{
    const auto fence = context.GetLastSubmissionFenceValue();
    const auto lifetime = context.GetSubmissionLifetime();

    if (!m_membership || !generation || m_membership->recordingGeneration != generation ||
        !m_membership->submissionUncertain || !fence || !lifetime ||
        (m_membership->fenceLifetime && m_membership->fenceLifetime != lifetime) ||
        fence <= m_membership->lastUseFence)
    {
        return false;
    }

    if (!ConfirmCandidateSubmission(generation, context))
    {
        return false;
    }

    m_membership->lastUseFence = fence;
    m_membership->fenceLifetime = lifetime;

    m_membership->recordingGeneration = 0;
    m_membership->submissionUncertain = false;

    // ECS phase 9 (9b-4): the table fills this recording made complete with it; their retired sources go after that fence.
    for (const auto& job : m_tableCopyJobs)
    {
        if (job->recordedGeneration == generation && !job->fence)
        {
            job->fence = fence;
            job->lifetime = lifetime;

            if (job->retired)
            {
                job->retired->fence = fence;
                job->retired->lifetime = lifetime;
            }
        }
    }

    ConfirmLevels(generation);
    return true;
}

void RayTracingSceneResources::MembershipNotSubmitted(std::uint64_t generation)
{
    CandidateNotSubmitted(generation);
    if (m_membership && generation && m_membership->recordingGeneration == generation)
    {
        // ExecuteReserved explicitly proved no ExecuteCommandLists call.
        // Keep the recording pinned until successful abort or resubmission.
        m_membership->submissionUncertain = false;
    }
}

void RayTracingSceneResources::DiscardMembershipRecording(std::uint64_t generation)
{
    DiscardCandidateRecording(generation);
    DiscardLevels(generation);

    // ECS phase 9 (9b-4): a discarded recording's table fills are recorded again by the next one.
    for (const auto& job : m_tableCopyJobs)
    {
        if (job->recordedGeneration == generation && !job->fence)
        {
            job->recordedGeneration = 0;
        }
    }

    if (m_membership && generation && m_membership->recordingGeneration == generation &&
        !m_membership->submissionUncertain)
    {
        // Renderer calls this only after a proven abort.
        m_membership->recordingGeneration = 0;
    }
}

bool RayTracingSceneResources::CanRetireActiveMembership() const
{
    if (!m_membership || m_membership->recordingGeneration || m_membership->submissionUncertain)
    {
        return false;
    }

    return std::any_of(m_retiredMemberships.begin(), m_retiredMemberships.end(),
        [](const auto& snapshot) { return !snapshot; });
}

bool RayTracingSceneResources::RetireMembership(std::unique_ptr<MembershipSnapshot>& snapshot)
{
    if (!snapshot || snapshot.get() == m_membership.get() || snapshot->recordingGeneration ||
        snapshot->submissionUncertain)
    {
        return false;
    }

    for (auto& retired : m_retiredMemberships)
    {
        if (!retired)
        {
            retired = std::move(snapshot);
            return true;
        }
    }

    return false; // Defer publication; the caller still owns the snapshot.
}

void RayTracingSceneResources::CollectRetiredMemberships(const CommandContext& context)
{
    CollectReplacementCandidate(context);
    const auto completed = context.GetCompletedFenceValue();
    const auto lifetime = context.GetSubmissionLifetime();

    if (!lifetime || !completed || completed == UINT64_MAX)
    {
        return; // Device loss and unavailable fences are never completion proof.
    }

    ReleaseAdoptedStaging(lifetime, completed);

    for(auto& bindings : m_retiredMaterialBindings)
    {
        if(bindings && bindings->lifetime == lifetime && completed >= bindings->fence)
        {
            // ECS phase 9 (9e-0): their tables back to the pool.
            ReturnTable(bindings->instances);
            ReturnTable(bindings->slots);
            bindings.reset();
        }
    }

    // ECS phase 9 (9b-4): completed table fills (their staging and pins).
    std::erase_if(m_tableCopyJobs, [&](const std::unique_ptr<TableCopyJob>& job)
    {
        return job->fence && job->lifetime == lifetime && completed >= job->fence;
    });

    for (auto& snapshot : m_retiredMemberships)
    {
        if (!snapshot || snapshot->recordingGeneration || snapshot->submissionUncertain ||
            !snapshot->lastUseFence || snapshot->fenceLifetime != lifetime || completed < snapshot->lastUseFence)
        {
            continue;
        }

        ReturnTable(snapshot->instanceDataBuffer);
        ReturnTable(snapshot->slotMaterials);
        snapshot->Shutdown();
        snapshot.reset();
    }
}

bool RayTracingSceneResources::BuildMaterialSlotData(MembershipSnapshot& snapshot,
    const RenderSlotView& objects, std::vector<RayTracingInstanceData>& instances,
    std::vector<unsigned int>& triangles, std::vector<unsigned int>& materials)
{
    std::unordered_map<const Mesh*, unsigned int> triangleOffsets;
    snapshot.materialBindings.AssignFrom(objects.Count(), [&](std::size_t slot) -> const RenderSlotBinding& { return objects.GetBinding(slot); });
    snapshot.slotMaterialIndices.Resize(objects.Count());

    for(size_t i = 0; i < objects.Count(); ++i)
    {
        Mesh* const mesh = objects.GetMesh(i);

        if(!mesh)
        {
            continue;
        }

        const auto& metadata = mesh->GetMetadata();
        const size_t indexCount = mesh->IsIndexed() ? mesh->GetIndexCount() : mesh->GetVertexCount();

        // W6.2: validated and copied once per unique mesh; every object of the mesh shares the copy.
        if(!snapshot.slotGeometry.contains(mesh))
        {
            std::string error;

            if(!ValidateMeshMetadata(metadata, indexCount, error))
            {
                Log::Error("Invalid DXR mesh slot metadata: " + error);
                return false;
            }

            snapshot.slotGeometry.emplace(mesh, std::make_shared<const MeshMetadata>(metadata));
        }

        if(metadata.materialSlots.size() > UINT_MAX - materials.size())
        {
            Log::Error("DXR material-slot table exceeds 32-bit addressing.");
            return false;
        }

        auto& instance = instances[i];
        instance.slotMaterialOffset = static_cast<unsigned int>(materials.size());
        instance.triangleSlotBufferIndex = UINT_MAX;
        auto& slotIndices = snapshot.slotMaterialIndices.Mutable(i);

        for(const auto& slot : metadata.materialSlots)
        {
            const auto* material = objects.GetSlotMaterial(i, slot.id);

            if(!material || !material->pipeline || !material->texture)
            {
                Log::Error("DXR object has an unresolved material slot: " + slot.id);
                return false;
            }

            materials.push_back(material->gpuIndex);
            slotIndices.push_back(material->gpuIndex);
        }

        instance.materialIndex = materials[instance.slotMaterialOffset];

        if(metadata.materialSlots.size() == 1)
        {
            continue; // Dynamic single-slot geometry needs no primitive lookup.
        }

        auto offset = triangleOffsets.find(mesh);

        if(offset == triangleOffsets.end())
        {
            const size_t triangleCount = indexCount / 3;

            if(triangleCount > UINT_MAX - triangles.size())
            {
                Log::Error("DXR triangle-slot table exceeds 32-bit addressing.");
                return false;
            }

            const auto firstTriangle = static_cast<unsigned int>(triangles.size());
            triangles.resize(triangles.size() + triangleCount);

            for(const auto& submesh : metadata.submeshes)
            {
                const auto begin = triangles.begin() + firstTriangle + submesh.firstIndex / 3;
                std::fill_n(begin, submesh.indexCount / 3, submesh.materialSlot);
            }

            offset = triangleOffsets.emplace(mesh, firstTriangle).first;
        }

        instance.triangleSlotOffset = offset->second;
        instance.triangleSlotBufferIndex = 0; // Patched after successful GPU allocation.
    }

    // W6.2: kept so a later candidate extends the triangle table instead of rebuilding it.
    snapshot.triangleTable.Assign(triangles);
    snapshot.triangleOffsets = std::move(triangleOffsets);
    return !materials.empty();
}

void RayTracingSceneResources::PatchTableDescriptors(const MembershipSnapshot& snapshot,
    std::vector<RayTracingInstanceData>& instances)
{
    for(auto& instance : instances)
    {
        instance.slotMaterialBufferIndex = snapshot.slotMaterials.GetDescriptorIndex();

        if(instance.triangleSlotBufferIndex != UINT_MAX)
        {
            instance.triangleSlotBufferIndex = snapshot.triangleSlots.GetDescriptorIndex();
        }
    }

}

bool RayTracingSceneResources::BuildInstanceRecord(const Mesh* mesh, const Material* material, RayTracingInstanceData& record)
{
    if (!mesh || !material)
    {
        return false;
    }

    unsigned int normalOffset = UINT_MAX;
    unsigned int uvOffset = UINT_MAX;
    unsigned int tangentOffset = UINT_MAX;

    for (const VertexAttribute& attribute : mesh->GetVertexLayout().GetAttributes())
    {
        if (std::strcmp(attribute.semantic, "NORMAL") == 0 && attribute.semanticIndex == 0 &&
            attribute.type == VertexAttributeType::UInt)
        {
            normalOffset = attribute.offset;
        }

        if (std::strcmp(attribute.semantic, "TEXCOORD") == 0 && attribute.semanticIndex == 0 &&
            attribute.type == VertexAttributeType::Float2)
        {
            uvOffset = attribute.offset;
        }

        if (std::strcmp(attribute.semantic, "TANGENT") == 0 && attribute.semanticIndex == 0 &&
            attribute.type == VertexAttributeType::UInt)
        {
            tangentOffset = attribute.offset;
        }
    }

    if (normalOffset == UINT_MAX || uvOffset == UINT_MAX)
    {
        return false;
    }

    record.vertexBufferIndex = mesh->GetVertexBufferDescriptorIndex();
    record.indexBufferIndex = mesh->IsIndexed() ? mesh->GetIndexBufferDescriptorIndex() : UINT_MAX;
    record.vertexStride = mesh->GetVertexStride();
    record.normalOffset = normalOffset;
    record.uvOffset = uvOffset;
    record.tangentOffset = tangentOffset;
    record.indexed = mesh->IsIndexed() ? 1u : 0u;
    record.silhouetteEdgeBufferIndex = mesh->GetSilhouetteEdgeDescriptorIndex();
    record.vertexColorBufferIndex = mesh->GetVertexColorDescriptorIndex();
    return true;
}

bool RayTracingSceneResources::BuildInstanceData(MembershipSnapshot& snapshot,
    const RenderSlotView& objects, const std::unordered_map<const Mesh*, std::size_t>& meshIndices,
    std::vector<RayTracingInstanceData>& instances, std::span<const std::uint8_t> hiddenSlots)
{
    // ECS phase 9 (9b-3): instance i is slot i. A slot without a mesh, and the headroom beyond the last slot, is a placeholder
    // at the slot's world position (mask 0); a membership with no resident mesh has no TLAS (no instances), as before.
    snapshot.instances.clear();
    snapshot.renderObjectToInstance.Assign(objects.Count(), InvalidInstanceIndex);
    bool resident = false;

    for (unsigned int i = 0; i < objects.Count() && !resident; ++i)
    {
        resident = objects.GetMesh(i) != nullptr;
    }

    if (!resident)
    {
        return true;
    }

    snapshot.instances.Resize(TLASInstanceCapacity(objects.Count()));

    for (std::size_t i = 0; i < snapshot.instances.size(); ++i)
    {
        RayTracingInstanceDescription& instanceDescription = snapshot.instances.Mutable(i);
        instanceDescription.instanceID = static_cast<std::uint32_t>(i);
        instanceDescription.transform = i < objects.Count() ? objects.GetPresentationTransform(i).currentModel :
            Matrix4::Identity();
        instanceDescription.mask = 0;
        instanceDescription.bottomLevelIndex = PlaceholderBottomLevel;

        const Mesh* const mesh = i < objects.Count() ? objects.GetMesh(i) : nullptr;

        if (!mesh)
        {
            continue;
        }

        const auto bottomLevelIt = meshIndices.find(mesh);

        if (bottomLevelIt == meshIndices.end() || !BuildInstanceRecord(mesh, objects.GetMaterial(i), instances[i]))
        {
            return false;
        }

        instanceDescription.mask = i < hiddenSlots.size() && hiddenSlots[i] ? 0 : 0xFF;
        instanceDescription.bottomLevelIndex = bottomLevelIt->second;
        snapshot.renderObjectToInstance.Mutable(i) = i;
    }

    return true;
}

std::uint64_t RayTracingSceneResources::ReserveBLASRegistryLifetime() const
{
    // Metadata-only scenes have no BLAS registry lifetime yet. Reserve identity
    // before future acceptance; do not publish it into the active registry here.
    if (m_blasRegistry.retirementLifetime)
    {
        return m_blasRegistry.retirementLifetime;
    }

    return AllocateSceneRetirementLifetime();
}

#ifndef NDEBUG
std::size_t RayTracingSceneResources::ValidateStagedRecords(const std::vector<GPUMaterial>& publishedMaterials,
    std::size_t limit, std::string& report) const
{
    std::size_t findings = 0;
    const auto note = [&](const std::string& finding)
    {
        if(findings < limit)
        {
            report += "\n    " + finding;
        }

        ++findings;
    };

    if(!m_membership)
    {
        return 0;
    }

    const MembershipSnapshot& membership = *m_membership;
    const unsigned int triangleSlotDescriptor = membership.triangleSlots.GetDescriptorIndex();
    const unsigned int slotMaterialDescriptor = membership.slotMaterials.GetDescriptorIndex();
    const auto invalidDescriptor = [](unsigned int index)
    {
        return index == 0u || index == UINT_MAX;
    };

    for(const RayTracingInstanceDescription& instance : membership.instances)
    {
        if(instance.IsPlaceholder())
        {
            continue;
        }

        const std::uint32_t object = instance.instanceID;
        const std::string name = "instance " + std::to_string(object);

        if(object >= membership.instanceRecords.size())
        {
            note(name + ": no instance record (" + std::to_string(membership.instanceRecords.size()) + " records)");
            continue;
        }

        // ECS phase 9 (9e-0): the record as uploaded (the CPU copy's table descriptors patched).
        const RayTracingInstanceData record = membership.PatchedRecord(object);

        if(invalidDescriptor(record.vertexBufferIndex))
        {
            note(name + ": vertex buffer descriptor " + std::to_string(record.vertexBufferIndex));
        }

        if(record.indexed != 0u && invalidDescriptor(record.indexBufferIndex))
        {
            note(name + ": index buffer descriptor " + std::to_string(record.indexBufferIndex));
        }

        if(record.slotMaterialBufferIndex != slotMaterialDescriptor)
        {
            note(name + ": slot material buffer " + std::to_string(record.slotMaterialBufferIndex) + ", membership's " +
                std::to_string(slotMaterialDescriptor));
        }

        if(record.triangleSlotBufferIndex != UINT_MAX && record.triangleSlotBufferIndex != triangleSlotDescriptor)
        {
            note(name + ": triangle slot buffer " + std::to_string(record.triangleSlotBufferIndex) + ", membership's " +
                std::to_string(triangleSlotDescriptor));
        }

        if(object >= membership.slotMaterialIndices.size() || membership.slotMaterialIndices[object].empty())
        {
            note(name + ": no slot materials");
            continue;
        }

        for(const unsigned int material : membership.slotMaterialIndices[object])
        {
            if(material >= publishedMaterials.size())
            {
                note(name + ": slot material " + std::to_string(material) + " is not published (" +
                    std::to_string(publishedMaterials.size()) + " published this recording)");
                continue;
            }

            const GPUMaterial& record2 = publishedMaterials[material];
            const unsigned int textures[] = {record2.textureIndex, record2.normalTextureIndex, record2.roughnessTextureIndex,
                record2.metallicTextureIndex, record2.armTextureIndex, record2.aoTextureIndex, record2.heightTextureIndex,
                record2.opacityTextureIndex, record2.emissionTextureIndex, record2.subsurfaceTextureIndex,
                record2.layersTextureIndex, record2.specularTextureIndex, record2.anisotropyTextureIndex};
            const char* names[] = {"base color", "normal", "roughness", "metallic", "ARM", "AO", "height", "opacity",
                "emission", "subsurface", "layers", "specular", "anisotropy"};

            for(std::size_t index = 0; index < std::size(textures); ++index)
            {
                if(textures[index] == 0u)
                {
                    note(name + ": material " + std::to_string(material) + " " + names[index] +
                        " texture index 0 (descriptor 0 stays empty)");
                }
            }
        }
    }

    return findings;
}
#endif

struct RayTracingSceneResources::ReferenceCheck
{
    static constexpr std::size_t DetailLimit = 120;

    std::uint64_t frames = 0;
    std::uint64_t instances = 0;
    // Findings, one per instance and frame.
    std::uint64_t freedVisible = 0;
    std::uint64_t freedHidden = 0;
    std::uint64_t reusedVisible = 0;
    std::uint64_t reusedHidden = 0;
    std::uint64_t otherVisible = 0;
    std::uint64_t otherHidden = 0;
    std::uint64_t staleDescriptions = 0;
    std::uint64_t descriptors = 0;
    std::uint64_t framesWithFreed = 0;
    // Distinct findings already logged.
    std::set<std::pair<std::size_t, std::uint64_t>> seen;
    std::size_t details = 0;
    std::vector<std::uint8_t> released;
};

void RayTracingSceneResources::CheckGPUReferences(const DescriptorHeap& heap, const std::vector<GPUMaterial>& materials)
{
    if (!m_membership)
    {
        return;
    }

    if (!m_referenceCheck)
    {
        m_referenceCheck = std::make_shared<ReferenceCheck>();
        Log::Info("TLAS check on: instance addresses, records and materials are compared with live memory every frame.");
    }

    ReferenceCheck& check = *m_referenceCheck;
    const MembershipSnapshot& membership = *m_membership;
    const auto& written = membership.topLevel.GetWrittenInstances();
    const auto& allocations = membership.topLevel.GetWrittenAllocations();
    const std::uint64_t frame = AccelerationStructureLedger::GetFrame();
    ++check.frames;

    // A description may name a retired detail level: only pointers known to be alive are followed.
    std::unordered_set<const BottomLevelAccelerationStructure*> levels;

    for (const auto& [id, level] : m_levelBLAS)
    {
        levels.insert(level.blas.get());
    }

    const auto report = [&](std::size_t index, std::uint64_t key, const std::string& text)
    {
        if (!check.seen.emplace(index, key).second || check.details >= ReferenceCheck::DetailLimit)
        {
            return;
        }

        ++check.details;
        const RayTracingInstanceDescription& instance = membership.instances[index];
        const Mesh* const mesh = index < membership.materialBindings.size() ? membership.materialBindings[index].mesh : nullptr;
        Log::Warning("TLAS check: frame " + std::to_string(frame) + ", slot " + std::to_string(index) + " (" +
            (written[index].InstanceMask != 0 ? "visible" : "hidden") + ", at " +
            std::to_string(instance.transform.m[0][3]) + " " + std::to_string(instance.transform.m[1][3]) + " " +
            std::to_string(instance.transform.m[2][3]) + ", " + (instance.IsPlaceholder() ? std::string("placeholder") :
            mesh ? "mesh of " + std::to_string(mesh->GetIndexCount() / 3) + " triangles, " +
            (instance.levelMesh ? "level of " + std::to_string(instance.levelMesh->GetIndexCount() / 3) : std::string("full detail")) :
            std::string("mesh gone")) + "): " + text);
    };

    const std::size_t count = (std::min)((std::min)(written.size(), allocations.size()), membership.instances.size());
    check.instances = count;
    bool freedThisFrame = false;

    if (AccelerationStructureLedger::SelfTest() && check.frames == 600)
    {
        for (std::size_t index = 0; index < count; ++index)
        {
            if (written[index].InstanceMask != 0)
            {
                Log::Info("TLAS check self-test: the geometry of slot " + std::to_string(index) + " counts as freed from now on.");
                AccelerationStructureLedger::PretendFreed(allocations[index]);
                break;
            }
        }
    }

    for (std::size_t index = 0; index < count; ++index)
    {
        const RayTracingInstanceDescription& instance = membership.instances[index];
        const bool visible = written[index].InstanceMask != 0;
        const auto fate = AccelerationStructureLedger::GetFate(allocations[index]);

        if (!fate.known || (!fate.live && fate.freedFrame < frame))
        {
            freedThisFrame = true;
            ++(visible ? check.freedVisible : check.freedHidden);

            if (fate.reused)
            {
                ++(visible ? check.reusedVisible : check.reusedHidden);
            }

            report(index, allocations[index] * 4, fate.known ? "its geometry memory (" + std::to_string(fate.bytes) +
                " bytes) was freed in frame " + std::to_string(fate.freedFrame) + (fate.reused ? " and holds other data now" : "") :
                "its address was not allocated when it was written");
        }

        // What the description resolves to (TopLevelAccelerationStructure::ResolveBottomLevel), micromap structures aside.
        if (instance.IsPlaceholder() || instance.opacityMicromapBottomLevel)
        {
            continue;
        }

        const BottomLevelAccelerationStructure* expected = nullptr;

        if (instance.levelBottomLevel)
        {
            if (!levels.contains(instance.levelBottomLevel))
            {
                ++check.staleDescriptions;
                report(index, allocations[index] * 4 + 1, "its description names a retired detail level");
                continue;
            }

            expected = instance.levelBottomLevel;
        }
        else if (instance.bottomLevelIndex < m_blasRegistry.bottomLevelPointers.size())
        {
            expected = m_blasRegistry.bottomLevelPointers[instance.bottomLevelIndex];
        }

        if (expected && expected->GetGPUAddress() != written[index].AccelerationStructure)
        {
            ++(visible ? check.otherVisible : check.otherHidden);
            report(index, allocations[index] * 4 + 2, "it names other geometry than its description");
        }
    }

    check.framesWithFreed += freedThisFrame ? 1 : 0;

    // Descriptors the hit shaders (and the guides made from them) read for the visible instances.
    heap.CollectReleased(check.released);
    const auto isReleased = [&](unsigned int index)
    {
        return index != UINT_MAX && (index >= check.released.size() || check.released[index] != 0);
    };
    std::unordered_set<unsigned int> used;

    for (std::size_t slot = 0; slot < count && slot < membership.instanceRecords.size(); ++slot)
    {
        if (written[slot].InstanceMask == 0 || membership.instances[slot].IsPlaceholder() ||
            membership.renderObjectToInstance.size() <= slot || membership.renderObjectToInstance[slot] != slot)
        {
            continue;
        }

        const RayTracingInstanceData record = m_levelRecordsActive ? LevelRecord(slot) : membership.PatchedRecord(slot);
        const std::pair<const char*, unsigned int> buffers[] = {{"vertex", record.vertexBufferIndex},
            {"index", record.indexBufferIndex}, {"silhouette edge", record.silhouetteEdgeBufferIndex},
            {"vertex color", record.vertexColorBufferIndex}, {"slot material", record.slotMaterialBufferIndex},
            {"triangle slot", record.triangleSlotBufferIndex}};

        for (const auto& [name, index] : buffers)
        {
            if (isReleased(index))
            {
                ++check.descriptors;
                report(slot, std::uint64_t(index) * 4 + 3, std::string("its ") + name + " buffer descriptor " +
                    std::to_string(index) + " is released");
            }
        }

        if (slot < membership.slotMaterialIndices.size())
        {
            used.insert(membership.slotMaterialIndices[slot].begin(), membership.slotMaterialIndices[slot].end());
        }
    }

    for (const unsigned int index : used)
    {
        if (index >= materials.size())
        {
            ++check.descriptors;
            continue;
        }

        const GPUMaterial& material = materials[index];

        for (const unsigned int texture : {material.textureIndex, material.normalTextureIndex, material.roughnessTextureIndex,
            material.metallicTextureIndex, material.armTextureIndex, material.aoTextureIndex, material.heightTextureIndex,
            material.opacityTextureIndex, material.emissionTextureIndex, material.subsurfaceTextureIndex,
            material.layersTextureIndex, material.specularTextureIndex, material.anisotropyTextureIndex})
        {
            if (isReleased(texture))
            {
                ++check.descriptors;

                if (check.seen.emplace(SIZE_MAX - index, texture).second && check.details < ReferenceCheck::DetailLimit)
                {
                    ++check.details;
                    Log::Warning("TLAS check: frame " + std::to_string(frame) + ", material " + std::to_string(index) +
                        ": texture descriptor " + std::to_string(texture) + " is released");
                }
            }
        }
    }

    if (check.frames % 600 == 0)
    {
        Log::Info("TLAS check totals: " + std::to_string(check.frames) + " frames, " + std::to_string(check.instances) +
            " instances; freed memory: " + std::to_string(check.freedVisible) + " visible, " + std::to_string(check.freedHidden) +
            " hidden, in " + std::to_string(check.framesWithFreed) + " frames (holding other data: " +
            std::to_string(check.reusedVisible) + " visible, " + std::to_string(check.reusedHidden) + " hidden); other geometry: " +
            std::to_string(check.otherVisible) + " visible, " + std::to_string(check.otherHidden) + " hidden; retired levels " +
            std::to_string(check.staleDescriptions) + "; released descriptors " + std::to_string(check.descriptors) +
            "; allocations " + std::to_string(AccelerationStructureLedger::GetCounts().allocated) + " made, " +
            std::to_string(AccelerationStructureLedger::GetCounts().live) + " live.");
    }
}
