#include "RayTracingSceneResources.h"

#include "Core/Log.h"
#include "Debug/MemoryRegistry.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/UploadBuffer.h"

#include <algorithm>
#include <utility>

// Levels of detail in the ray-traced scene (RayTracingSceneResources.h).

void RayTracingSceneResources::BeginLevels(ID3D12Device5* device, ID3D12GraphicsCommandList4* commandList)
{
    ++m_levelFrame;
    m_levelDevice = device;
    m_levelCommands = commandList;
    m_levelTrianglesLeft = LevelTrianglesPerFrame;
    m_levelResync = m_levelEpoch != m_materialBindingEpoch;
    m_levelEpoch = m_materialBindingEpoch;

    // Two frames may be in flight.
    std::erase_if(m_retiredLevelRecords, [&](RetiredLevelRecords& retired)
    {
        if (m_levelFrame < retired.frame + 4)
        {
            return false;
        }

        retired.records->Shutdown();
        return true;
    });

    // A candidate's instances may reference any BLAS the active membership's did.
    if (m_candidate)
    {
        return;
    }

    for (auto entry = m_levelBLAS.begin(); entry != m_levelBLAS.end();)
    {
        LevelBLAS& level = entry->second;

        if (level.buildGeneration != 0 || level.lastUsedFrame + UnusedLevelFrames >= m_levelFrame)
        {
            ++entry;
            continue;
        }

        // Its micromap BLAS goes with the next opacity pass.
        RetryMicromapDonations();

        BLASCompaction::Retired retired;
        retired.micromapArray = std::move(level.micromapArray);
        retired.micromapIndices = std::move(level.micromapIndices);
        retired.builder = std::shared_ptr<BottomLevelAccelerationStructure>(level.blas.release(),
            [](BottomLevelAccelerationStructure* blas)
            {
                blas->Shutdown();
                delete blas;
            });
        m_compaction.retired.push_back(std::move(retired));

        // A wind pose's build with micromaps, not swapped in yet.
        if (level.upgrade)
        {
            BLASCompaction::Retired upgrade;
            upgrade.micromapArray = std::move(level.upgradeArray);
            upgrade.micromapIndices = std::move(level.upgradeIndices);
            upgrade.builder = std::shared_ptr<BottomLevelAccelerationStructure>(level.upgrade.release(),
                [](BottomLevelAccelerationStructure* blas)
                {
                    blas->Shutdown();
                    delete blas;
                });
            m_compaction.retired.push_back(std::move(upgrade));
        }

        entry = m_levelBLAS.erase(entry);
    }
}

const BottomLevelAccelerationStructure* RayTracingSceneResources::FindLevelBLAS(const Mesh& level, bool use)
{
    const auto found = m_levelBLAS.find(level.GetLevelID());

    if (found == m_levelBLAS.end() || found->second.buildGeneration != 0)
    {
        return nullptr;
    }

    if (use)
    {
        found->second.lastUsedFrame = m_levelFrame;
    }

    return found->second.blas.get();
}

bool RayTracingSceneResources::SetInstanceLevel(std::size_t slot, const Mesh* level)
{
    if (!m_membership || slot >= m_membership->renderObjectToInstance.size())
    {
        return false;
    }

    const std::size_t instanceIndex = m_membership->renderObjectToInstance[slot];

    if (instanceIndex == InvalidInstanceIndex || instanceIndex >= m_membership->instances.size() ||
        slot >= m_membership->instanceRecords.size())
    {
        return false;
    }

    const RayTracingInstanceDescription& current = m_membership->instances[instanceIndex];

    if (current.IsPlaceholder() || current.bottomLevelIndex >= m_blasRegistry.bottomLevelPointers.size())
    {
        return false;
    }

    // Foliage wind: a wind pose's build with micromaps replaces its BLAS once its recording was submitted; the instances
    // that trace it take the new one below (their TLAS update follows).
    if (level && level->IsWindPose())
    {
        const auto found = m_levelBLAS.find(level->GetLevelID());

        if (found != m_levelBLAS.end() && found->second.upgrade && found->second.upgradeGeneration == 0 &&
            found->second.buildGeneration == 0)
        {
            LevelBLAS& entry = found->second;
            BLASCompaction::Retired retired;
            retired.micromapArray = std::exchange(entry.micromapArray, std::move(entry.upgradeArray));
            retired.micromapIndices = std::exchange(entry.micromapIndices, std::move(entry.upgradeIndices));
            retired.builder = std::shared_ptr<BottomLevelAccelerationStructure>(entry.blas.release(),
                [](BottomLevelAccelerationStructure* blas)
                {
                    blas->Shutdown();
                    delete blas;
                });
            m_compaction.retired.push_back(std::move(retired));
            entry.blas = std::move(entry.upgrade);
        }
    }

    const BottomLevelAccelerationStructure* const blas = level ? FindLevelBLAS(*level) : nullptr;

    if (level && !blas)
    {
        const std::size_t triangles = level->GetIndexCount() / 3;

        // The first build of a frame may exceed the budget, so every level is built in the end.
        if (m_levelBLAS.contains(level->GetLevelID()) || m_levelTrianglesLeft == 0 || !m_membership->recordingGeneration ||
            (triangles > m_levelTrianglesLeft && m_levelTrianglesLeft != LevelTrianglesPerFrame))
        {
            return false;
        }

        const MemoryCategoryScope memoryScope(MemoryCategory::AccelerationStructures);
        RayTracingBottomLevelDescription description{};
        description.geometries.push_back({level, true});
        description.buildPreference = RayTracingAccelerationStructureBuildPreference::FastTrace;
        description.memoryPool = m_blasMemoryPool;
        // Foliage wind: a pose moves every frame, so its BLAS is refit in place (RefitLevel) and never compacted.
        description.allowCompaction = !level->IsWindPose();
        description.allowUpdate = level->IsWindPose();
        // Whether an instance counts as a small prop must not depend on its level.
        description.boundingRadius = m_blasRegistry.bottomLevelPointers[current.bottomLevelIndex]->GetBoundingRadius();

        auto built = std::make_unique<BottomLevelAccelerationStructure>();

        if (built->Initialize(m_levelDevice, m_levelCommands, description))
        {
            m_levelTrianglesLeft -= (std::min)(m_levelTrianglesLeft, triangles);
            m_levelBLAS.emplace(level->GetLevelID(), LevelBLAS{std::move(built), m_membership->recordingGeneration, m_levelFrame, nullptr});
        }

        return false;
    }

    if (current.levelBottomLevel == blas && current.levelMesh == level)
    {
        if (m_levelResync && blas)
        {
            m_membership->pendingInstances.push_back(instanceIndex);
        }

        return true;
    }

    RayTracingInstanceDescription& instance = m_membership->instances.Mutable(instanceIndex);
    instance.levelMesh = level;
    instance.levelBottomLevel = blas;
    // Belongs to the previous level; the TLAS update assigns the new one's.
    instance.opacityMicromapBottomLevel = nullptr;
    m_membership->pendingInstances.push_back(instanceIndex);
    m_levelSwaps.push_back(static_cast<std::uint32_t>(slot));
    return true;
}

bool RayTracingSceneResources::RefitLevel(const Mesh& pose)
{
    const auto found = m_levelBLAS.find(pose.GetLevelID());

    if (!pose.IsWindPose() || !m_levelCommands || found == m_levelBLAS.end() || found->second.buildGeneration != 0)
    {
        return false;
    }

    return found->second.blas->Refit(m_levelCommands, false);
}

bool RayTracingSceneResources::FlushClusterPoses()
{
    return BottomLevelAccelerationStructure::RecordClusterPoses(m_levelDevice, m_levelCommands);
}

void RayTracingSceneResources::FinishRefits()
{
    if (!m_levelCommands)
    {
        return;
    }

    // One barrier on every UAV access: the refits' results (pool blocks shared with other BLASes) before traversals and
    // later builds.
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barrier.UAV.pResource = nullptr;
    m_levelCommands->ResourceBarrier(1, &barrier);
}

RayTracingInstanceData RayTracingSceneResources::LevelRecord(std::size_t slot) const
{
    RayTracingInstanceData record = m_membership->PatchedRecord(slot);
    const std::size_t instanceIndex = m_membership->renderObjectToInstance[slot];
    const Mesh* const level = instanceIndex < m_membership->instances.size() ?
        m_membership->instances[instanceIndex].levelMesh : nullptr;

    if (level)
    {
        record.vertexBufferIndex = level->GetVertexBufferDescriptorIndex();
        record.indexBufferIndex = level->GetIndexBufferDescriptorIndex();
        record.vertexStride = level->GetVertexStride();
        record.silhouetteEdgeBufferIndex = level->GetSilhouetteEdgeDescriptorIndex();
        record.vertexColorBufferIndex = level->GetVertexColorDescriptorIndex();
        record.triangleSlotBufferIndex = level->GetTriangleSlotDescriptorIndex();
        record.triangleSlotOffset = 0;

        // A displaced ray tracing mesh (§5.10): the records' index buffer keeps the base triangles the displaced leaves
        // replace (raster identities name them), and the vertices carry heights.
        if (level->IsDisplacedRayTracing())
        {
            record.indexBufferIndex = level->GetRayRecordIndexDescriptorIndex();
            record.displacement = RayTracingDisplacedHeights;
        }
    }

    return record;
}

bool RayTracingSceneResources::RecordLevelRecords(DescriptorHeap& descriptorHeap, UploadBuffer& uploadBuffer,
    const std::vector<std::uint32_t>& leveledSlots)
{
    m_levelRecordsActive = false;

    if (!m_membership || !m_membership->instanceDataBuffer.GetResource() || leveledSlots.empty())
    {
        m_levelRecordsValid = false;
        return true;
    }

    StructuredBuffer& source = m_membership->instanceDataBuffer;
    const std::uint64_t bytes = source.GetResource()->GetDesc().Width;
    const auto count = static_cast<unsigned int>(bytes / sizeof(RayTracingInstanceData));

    if (m_levelResync && m_maskedMaterialRevision != 0)
    {
        m_membership->maskedMaterialRevision = 0;
    }

    if (!m_levelRecords || m_levelRecords->GetResource()->GetDesc().Width < bytes)
    {
        if (m_levelRecords)
        {
            m_retiredLevelRecords.push_back({std::move(m_levelRecords), m_levelFrame});
        }

        m_levelRecordsValid = false;
        m_levelRecords = std::make_unique<StructuredBuffer>();

        if (!m_levelRecords->InitializeStorage(m_levelDevice, sizeof(RayTracingInstanceData), count + count / 4 + 64, descriptorHeap))
        {
            m_levelRecords.reset();
            Log::Error("Failed to create the instance records of the mesh levels.");
            return false;
        }
    }

    const bool refilled = std::any_of(m_tableCopyJobs.begin(), m_tableCopyJobs.end(), [&](const auto& job)
    {
        return job->recordedGeneration && job->recordedGeneration == m_membership->recordingGeneration;
    });
    const bool whole = !m_levelRecordsValid || refilled || m_levelRecordsSource != source.GetResource() ||
        m_levelRecordsEpoch != m_materialBindingEpoch;
    std::vector<std::uint32_t> changed = whole ? leveledSlots : m_levelSwaps;
    std::sort(changed.begin(), changed.end());
    changed.erase(std::unique(changed.begin(), changed.end()), changed.end());
    std::erase_if(changed, [&](std::uint32_t slot) { return slot >= count || slot >= m_membership->instanceRecords.size(); });
    m_levelRecordsActive = true;

    if (!whole && changed.empty())
    {
        return true;
    }

    // Buffers rest in COMMON between submissions and nothing on this list has read the destination yet.
    ID3D12Resource* const destination = m_levelRecords->GetResource();

    if (whole)
    {
        m_levelCommands->CopyBufferRegion(destination, 0, source.GetResource(), 0, bytes);
    }

    if (!changed.empty())
    {
        std::vector<RayTracingInstanceData> records;
        records.reserve(changed.size());

        for (const std::uint32_t slot : changed)
        {
            records.push_back(LevelRecord(slot));
        }

        UploadLocation upload;

        if (uploadBuffer.Allocate(records.data(), records.size() * sizeof(RayTracingInstanceData), 16, upload) == 0)
        {
            m_levelRecordsValid = false;
            Log::Error("Failed to upload the instance records of the mesh levels.");
            return false;
        }

        for (std::size_t first = 0; first < changed.size();)
        {
            std::size_t last = first + 1;

            while (last < changed.size() && changed[last] == changed[last - 1] + 1)
            {
                ++last;
            }

            m_levelCommands->CopyBufferRegion(destination, changed[first] * sizeof(RayTracingInstanceData), upload.resource,
                upload.offset + first * sizeof(RayTracingInstanceData), (last - first) * sizeof(RayTracingInstanceData));
            first = last;
        }
    }

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = destination;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    m_levelCommands->ResourceBarrier(1, &barrier);
    m_levelRecordsValid = true;
    m_levelRecordsSource = source.GetResource();
    m_levelRecordsEpoch = m_materialBindingEpoch;
    return true;
}

void RayTracingSceneResources::ConfirmLevels(std::uint64_t generation)
{
    for (auto& [id, level] : m_levelBLAS)
    {
        if (level.buildGeneration == generation)
        {
            level.buildGeneration = 0;
            m_compaction.scan = true;

            // P-17: a level's micromaps are asked for once its BLAS can be referenced (the opacity pass skips levels
            // without one), so the meshes with this level are revisited.
            if (m_maskedMaterialRevision != 0)
            {
                m_micromapChangedLevels.insert(id);
            }
        }

        if (level.upgrade && level.upgradeGeneration == generation)
        {
            level.upgradeGeneration = 0;
        }
    }
}

void RayTracingSceneResources::UpgradePoseMicromaps(ID3D12GraphicsCommandList4* commandList)
{
    // At most this many triangles of wind poses are built again with micromaps a frame.
    constexpr std::size_t UpgradeTrianglesPerFrame = 500'000;
    std::size_t trianglesLeft = UpgradeTrianglesPerFrame;
    std::vector<PoseMicromapRequest> requests = std::move(m_poseMicromapRequests);
    m_poseMicromapRequests.clear();

    if (!m_levelDevice || !commandList || !m_membership || m_membership->recordingGeneration == 0)
    {
        return;
    }

    for (PoseMicromapRequest& request : requests)
    {
        const auto found = m_levelBLAS.find(request.pose->GetLevelID());

        if (found == m_levelBLAS.end() || found->second.buildGeneration != 0)
        {
            continue;
        }

        LevelBLAS& level = found->second;
        const std::size_t triangles = request.pose->GetIndexCount() / 3;

        // Already linked, or being built with these micromaps (an instance per user asks once each).
        if (level.micromapArray == request.array || (level.upgrade && level.upgradeArray == request.array) ||
            triangles > trianglesLeft)
        {
            continue;
        }

        RayTracingGeometryDescription geometry{};
        geometry.mesh = request.pose;
        // Non-opaque geometry: micro-triangles the micromaps call unknown reach the alpha test.
        geometry.opaque = false;
        geometry.opacityMicromaps = &request.attachment;
        RayTracingBottomLevelDescription description{};
        description.geometries.push_back(geometry);
        description.buildPreference = RayTracingAccelerationStructureBuildPreference::FastTrace;
        description.memoryPool = m_blasMemoryPool;
        description.allowUpdate = true;
        description.boundingRadius = level.blas->GetBoundingRadius();
        auto built = std::make_unique<BottomLevelAccelerationStructure>();

        if (!built->Initialize(m_levelDevice, commandList, description))
        {
            continue;
        }

        trianglesLeft -= triangles;

        // A build with other micromaps, not swapped in yet, goes.
        if (level.upgrade)
        {
            BLASCompaction::Retired retired;
            retired.micromapArray = std::move(level.upgradeArray);
            retired.micromapIndices = std::move(level.upgradeIndices);
            retired.builder = std::shared_ptr<BottomLevelAccelerationStructure>(level.upgrade.release(),
                [](BottomLevelAccelerationStructure* blas)
                {
                    blas->Shutdown();
                    delete blas;
                });
            m_compaction.retired.push_back(std::move(retired));
        }

        level.upgrade = std::move(built);
        level.upgradeGeneration = m_membership->recordingGeneration;
        level.upgradeArray = std::move(request.array);
        level.upgradeIndices = std::move(request.indices);
    }

    // Mega Geometry: the cluster builds of the poses built here (their recording is this one).
    BottomLevelAccelerationStructure::RecordClusterPoses(m_levelDevice, commandList);
}

void RayTracingSceneResources::DiscardLevels(std::uint64_t generation)
{
    m_levelRecordsValid = false;

    std::erase_if(m_levelBLAS, [&](auto& entry)
    {
        // Foliage wind: a pose's build with micromaps recorded in the discarded recording.
        if (generation != 0 && entry.second.upgrade && entry.second.upgradeGeneration == generation)
        {
            entry.second.upgrade->Shutdown();
            entry.second.upgrade.reset();
            entry.second.upgradeArray.reset();
            entry.second.upgradeIndices.Reset();
        }

        if (generation == 0 || entry.second.buildGeneration != generation)
        {
            return false;
        }

        entry.second.blas->Shutdown();
        return true;
    });
}

void RayTracingSceneResources::ShutdownLevels()
{
    for (auto& [id, level] : m_levelBLAS)
    {
        level.blas->Shutdown();

        if (level.upgrade)
        {
            level.upgrade->Shutdown();
        }
    }

    m_levelBLAS.clear();
    m_poseMicromapRequests.clear();
    m_levelSwaps.clear();

    for (RetiredLevelRecords& retired : m_retiredLevelRecords)
    {
        retired.records->Shutdown();
    }

    m_retiredLevelRecords.clear();

    if (m_levelRecords)
    {
        m_levelRecords->Shutdown();
        m_levelRecords.reset();
    }

    m_levelRecordsValid = false;
    m_levelRecordsActive = false;
}
