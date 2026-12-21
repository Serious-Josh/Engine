#include "TopLevelAccelerationStructure.h"
#include <utility>
#include <cassert>
#include "Debug/MemoryRegistry.h"
#include "Debug/StreamingTelemetry.h"
#include "Core/Log.h"
#include "BottomLevelAccelerationStructure.h"
#include "BLASMemoryPool.h"
#include "Renderer/TextureMemoryAllocator.h"
#include "Math/Matrix4.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <atomic>
#include <cstring>
#include <string>
#include <vector>

namespace
{
    uint64_t AllocateTLASRecordingIdentity()
    {
        static std::atomic<uint64_t> next{1};
        return AllocateTLASIdentity(next);
    }
} // namespace

namespace
{
    // RT perf round 9 (small-prop culling, diagnostic, off by default): ENGINE_RTPERF_SMALL_PROP_RADIUS=<metres> gives every
    // visible instance whose world bounding radius (the BLAS's object-space radius times the transform's largest axis scale)
    // is below it the instance mask 0x01 instead of 0xFF. Every ray that traces with 0xFF still hits it; the ReSTIR PT
    // kernels trace with 0xFE from points farther than ENGINE_RTPERF_SMALL_PROP_DISTANCE from the camera
    // (PathTraceRayMask), so distant surfaces skip small props. Fixed per instance (no per-frame mask changes, which would
    // count as geometry changes).
    float SmallPropRadius()
    {
        static const float radius = []
        {
            const char* value = std::getenv("ENGINE_RTPERF_SMALL_PROP_RADIUS");
            return value && *value ? static_cast<float>(std::atof(value)) : 0.0f;
        }();
        return radius;
    }

    UINT InstanceMaskFor(const RayTracingInstanceDescription& source, const BottomLevelAccelerationStructure& bottomLevel)
    {
        // F4 Cutout shadows: an instance of Cutout transparents is seen by shadow rays only (SceneRayMask.hlsli: every other
        // ray traces SCENE_RAY_MASK, which leaves out 0x04).
        if (source.unseenByRays)
        {
            return 0u;
        }

        if (source.shadowRaysOnly && source.mask != 0)
        {
            return 0x04u;
        }

        const float limit = SmallPropRadius();

        if (source.mask != 0xFF || !(limit > 0.0f) || !(bottomLevel.GetBoundingRadius() > 0.0f))
        {
            return source.mask;
        }

        float largestScale = 0.0f;

        for (std::size_t column = 0; column < 3; ++column)
        {
            float lengthSquared = 0.0f;

            for (std::size_t row = 0; row < 3; ++row)
            {
                lengthSquared += source.transform.m[row][column] * source.transform.m[row][column];
            }

            largestScale = (std::max)(largestScale, std::sqrt(lengthSquared));
        }

        return bottomLevel.GetBoundingRadius() * largestScale < limit ? 0x01u : source.mask;
    }
}

bool TopLevelAccelerationStructure::Initialize(
    ID3D12Device5* device,
    ID3D12GraphicsCommandList4* commandList,
    const RayTracingTopLevelDescription& description,
    const std::vector<const BottomLevelAccelerationStructure*>& bottomLevelStructures)
{
    // S0.0 diagnostics: CPU time to allocate and record one full TLAS build, and its instance count.
    const StreamingTelemetry::Scope buildTiming(StreamingTelemetry::Metric::TlasBuildNs, StreamingTelemetry::Metric::TlasBuilds);
    StreamingTelemetry::Add(StreamingTelemetry::Metric::TlasBuildInstances, description.instances.size());
    m_recordingIdentity = 0;
    m_geometryIdentity = 0;
    m_recordingSlot = UINT_MAX;
    m_refitBLASChanges = 0;
    m_rebuildNeeded = false;

    if (!device || !commandList || description.instances.empty() || bottomLevelStructures.empty() ||
        m_resource || m_scratchResource || m_instanceBuffers[0] || m_instanceBuffers[1] ||
        description.instances.size() > UINT_MAX)
    {
        return false;
    }

    const auto recordingIdentity = AllocateTLASRecordingIdentity();
    const auto geometryIdentity = AllocateTLASRecordingIdentity();

    if(!recordingIdentity || !geometryIdentity)
    {
        return false;
    }

    m_instanceDescriptions.clear();

    m_instanceDescriptions.resize(description.instances.size());
    m_instanceLevels.assign(description.instances.size(), 0);
    const bool checkReferences = AccelerationStructureLedger::Enabled();
    m_instanceAllocations.assign(checkReferences ? description.instances.size() : 0, 0);

    for (std::size_t i = 0; i < description.instances.size(); ++i)
    {
        const RayTracingInstanceDescription& sourceInstance = description.instances[i];

        const BottomLevelAccelerationStructure* bottomLevel = ResolveBottomLevel(sourceInstance, bottomLevelStructures);

        if (!bottomLevel || bottomLevel->GetGPUAddress() == 0)
        {
            return false;
        }

        D3D12_RAYTRACING_INSTANCE_DESC& instance = m_instanceDescriptions[i];
        m_instanceLevels[i] = description.instances[i].levelBottomLevel ? 1 : 0;

        for (std::size_t row = 0; row < 3; ++row)
        {
            for (std::size_t column = 0; column < 4; ++column)
            {
                instance.Transform[row][column] = sourceInstance.transform[row][column];
            }
        }

        instance.InstanceID = sourceInstance.instanceID;

        instance.InstanceMask = InstanceMaskFor(sourceInstance, *bottomLevel);

        instance.InstanceContributionToHitGroupIndex = 0;
        instance.Flags = static_cast<D3D12_RAYTRACING_INSTANCE_FLAGS>(sourceInstance.flags);

        instance.AccelerationStructure = bottomLevel->GetGPUAddress();

        if (checkReferences)
        {
            m_instanceAllocations[i] = AccelerationStructureLedger::FindAllocation(instance.AccelerationStructure);
        }
    }

    const UINT64 instanceBufferSize = sizeof(D3D12_RAYTRACING_INSTANCE_DESC) * m_instanceDescriptions.size();

    D3D12_HEAP_PROPERTIES uploadHeapProperties{};
    uploadHeapProperties.Type = D3D12_HEAP_TYPE_UPLOAD;

    D3D12_RESOURCE_DESC instanceBufferDescription{};
    instanceBufferDescription.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    instanceBufferDescription.Width = instanceBufferSize;
    instanceBufferDescription.Height = 1;

    instanceBufferDescription.DepthOrArraySize = 1;
    instanceBufferDescription.MipLevels = 1;
    instanceBufferDescription.Format = DXGI_FORMAT_UNKNOWN;
    instanceBufferDescription.SampleDesc.Count = 1;

    instanceBufferDescription.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    for (unsigned int i = 0; i < FrameCount; ++i)
    {
        HRESULT result = device->CreateCommittedResource(&uploadHeapProperties, D3D12_HEAP_FLAG_NONE,
                                                         &instanceBufferDescription, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                         nullptr, IID_PPV_ARGS(&m_instanceBuffers[i]));

        if (FAILED(result))
        {
            Log::Error("Failed to create initial TLAS instance buffer. HRESULT: " + std::to_string(result));
            Shutdown();
            return false;
        }

        MemoryRegistry::TrackResource(m_instanceBuffers[i]);
    }

    for (unsigned int frameIndex = 0; frameIndex < FrameCount; ++frameIndex)
    {
        void* mappedData = nullptr;

        HRESULT result = m_instanceBuffers[frameIndex]->Map(0, nullptr, &mappedData);

        if (FAILED(result))
        {
            Log::Error("Failed to map initial TLAS instance buffer. HRESULT: " + std::to_string(result));
            Shutdown();
            return false;
        }

        std::memcpy(mappedData, m_instanceDescriptions.data(), static_cast<std::size_t>(instanceBufferSize));

        m_instanceBuffers[frameIndex]->Unmap(0, nullptr);
    }

    for (unsigned int frameIndex = 0; frameIndex < FrameCount; ++frameIndex)
    {
        m_pendingInstanceUpdates[frameIndex].clear();

        m_pendingInstanceUpdates[frameIndex].resize(m_instanceDescriptions.size(), false);
    }

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS buildInputs{};
    buildInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;

    buildInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    buildInputs.NumDescs = static_cast<UINT>(m_instanceDescriptions.size());
    buildInputs.InstanceDescs = m_instanceBuffers[0]->GetGPUVirtualAddress();
    buildInputs.Flags = description.buildPreference == RayTracingAccelerationStructureBuildPreference::FastBuild
                            ? D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD
                            : D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;

    buildInputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;

    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuildInfo{};

    device->GetRaytracingAccelerationStructurePrebuildInfo(&buildInputs, &prebuildInfo);

    if (prebuildInfo.ResultDataMaxSizeInBytes == 0 || prebuildInfo.ScratchDataSizeInBytes == 0 ||

        prebuildInfo.UpdateScratchDataSizeInBytes == 0)
    {
        Shutdown();
        return false;
    }

    StreamingTelemetry::Add(StreamingTelemetry::Metric::TlasBuildBytes,
        prebuildInfo.ResultDataMaxSizeInBytes + prebuildInfo.ScratchDataSizeInBytes);

    D3D12_HEAP_PROPERTIES defaultHeapProperties{};
    defaultHeapProperties.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC resourceDescription{};

    resourceDescription.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    resourceDescription.Height = 1;
    resourceDescription.DepthOrArraySize = 1;
    resourceDescription.MipLevels = 1;

    resourceDescription.Format = DXGI_FORMAT_UNKNOWN;
    resourceDescription.SampleDesc.Count = 1;
    resourceDescription.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    resourceDescription.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    resourceDescription.Width =
        (std::max)(prebuildInfo.ScratchDataSizeInBytes, prebuildInfo.UpdateScratchDataSizeInBytes);
    // Scratch and result in Engine-owned memory (TextureMemoryAllocator.h), activated below before the build; committed
    // otherwise.
    const TextureMemoryAllocator::ActivatedBufferScope placement;
    const TextureMemoryAllocator::BudgetClassScope budgetClass(TextureMemoryAllocator::BudgetClass::AccelerationStructures);
    HRESULT result = TextureMemoryAllocator::CreateBuffer(device, resourceDescription, D3D12_RESOURCE_STATE_COMMON,
        &m_scratchResource);

    if (FAILED(result))
    {
        m_scratchResource = nullptr;
        result = device->CreateCommittedResource(&defaultHeapProperties, D3D12_HEAP_FLAG_NONE, &resourceDescription,
                                                 D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&m_scratchResource));
    }

    if (FAILED(result))
    {
        Log::Error("Failed to allocate TLAS scratch resource. HRESULT: " + std::to_string(result));
        Shutdown();
        return false;
    }

    MemoryRegistry::TrackResource(m_scratchResource, MemoryCategory::AccelerationStructures);

    resourceDescription.Width = prebuildInfo.ResultDataMaxSizeInBytes;

    result = TextureMemoryAllocator::CreateBuffer(device, resourceDescription,
        D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, &m_resource);

    if (FAILED(result))
    {
        m_resource = nullptr;
        result = device->CreateCommittedResource(&defaultHeapProperties, D3D12_HEAP_FLAG_NONE, &resourceDescription,
                                                 D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, nullptr,
                                                 IID_PPV_ARGS(&m_resource));
    }

    if (FAILED(result))
    {
        Log::Error("Failed to allocate TLAS result resource. HRESULT: " + std::to_string(result));
        Shutdown();
        return false;
    }

    MemoryRegistry::TrackResource(m_resource, MemoryCategory::AccelerationStructures);
    // The build writes both in full; a reused range needs only the aliasing barrier.
    TextureMemoryAllocator::RecordActivation(commandList, m_scratchResource, D3D12_RESOURCE_STATE_COMMON);
    TextureMemoryAllocator::RecordActivation(commandList, m_resource, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC buildDescription{};
    buildDescription.Inputs = buildInputs;
    buildDescription.ScratchAccelerationStructureData = m_scratchResource->GetGPUVirtualAddress();

    buildDescription.DestAccelerationStructureData = m_resource->GetGPUVirtualAddress();

    commandList->BuildRaytracingAccelerationStructure(&buildDescription, 0, nullptr);

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barrier.UAV.pResource = m_resource;

    commandList->ResourceBarrier(1, &barrier);

    m_instanceCount = description.instances.size();
    m_buildFlags = buildInputs.Flags;
    m_recordingIdentity = recordingIdentity;
    m_geometryIdentity = geometryIdentity;
    m_recordingSlot = 0;
    return true;
}

bool TopLevelAccelerationStructure::Update(
    ID3D12GraphicsCommandList4* commandList,
    unsigned int frameIndex,
    const ChunkedTable<RayTracingInstanceDescription>& instances,
    const std::vector<std::size_t>& changedInstanceIndices,
    const std::vector<const BottomLevelAccelerationStructure*>& bottomLevelStructures)
{
    // S0.0 diagnostics: CPU time to record one TLAS update, and how many instances changed.
    const StreamingTelemetry::Scope updateTiming(StreamingTelemetry::Metric::TlasUpdateNs, StreamingTelemetry::Metric::TlasUpdates);
    StreamingTelemetry::Add(StreamingTelemetry::Metric::TlasUpdateInstances, changedInstanceIndices.size());
    m_recordingIdentity = 0;
    const std::uint64_t previousGeometryIdentity = m_geometryIdentity;
    m_geometryIdentity = 0;
    m_recordingSlot = UINT_MAX;
    m_lastGeometryChanges.clear();
    m_lastUpdateSourceGeometry = previousGeometryIdentity;
    const auto recordingIdentity = AllocateTLASRecordingIdentity();

    if (recordingIdentity == 0)
    {
        return false;
    }

    if (frameIndex >= FrameCount ||
        !commandList ||
        !m_resource ||
        !m_scratchResource)
    {
        return false;
    }

    if (!m_instanceBuffers[frameIndex] ||
        instances.size() != m_instanceCount ||
        bottomLevelStructures.empty())
    {
        return false;
    }

    // Update the persistent native DXR descriptors for the instances whose scene transforms changed.
    bool geometryChanged = previousGeometryIdentity == 0;

    for (std::size_t instanceIndex : changedInstanceIndices)
    {
        if (instanceIndex >= instances.size() || instanceIndex >= m_instanceDescriptions.size())
        {
            return false;
        }

        const RayTracingInstanceDescription& sourceInstance = instances[instanceIndex];

        const BottomLevelAccelerationStructure* bottomLevel = ResolveBottomLevel(sourceInstance, bottomLevelStructures);

        if (!bottomLevel || bottomLevel->GetGPUAddress() == 0)
        {
            return false;
        }

        D3D12_RAYTRACING_INSTANCE_DESC& instance = m_instanceDescriptions[instanceIndex];

        for (std::size_t row = 0; row < 3; ++row)
        {
            for (std::size_t column = 0; column < 4; ++column)
            {
                instance.Transform[row][column] = sourceInstance.transform[row][column];
            }
        }

        const D3D12_RAYTRACING_INSTANCE_DESC before = instance;
        instance.InstanceID = sourceInstance.instanceID;

        instance.InstanceMask = InstanceMaskFor(sourceInstance, *bottomLevel);
        instance.InstanceContributionToHitGroupIndex = 0;
        instance.Flags = static_cast<D3D12_RAYTRACING_INSTANCE_FLAGS>(sourceInstance.flags);

        instance.AccelerationStructure = bottomLevel->GetGPUAddress();

        if (instanceIndex < m_instanceAllocations.size())
        {
            m_instanceAllocations[instanceIndex] = AccelerationStructureLedger::FindAllocation(instance.AccelerationStructure);
        }

        // Another level of detail of the same mesh is not a geometry change: temporal history stays valid.
        const std::uint8_t atLevel = sourceInstance.levelBottomLevel ? 1 : 0;
        const bool levelSwap = atLevel != 0 || m_instanceLevels[instanceIndex] != 0;
        m_instanceLevels[instanceIndex] = atLevel;
        const bool instanceGeometryChanged = instance.InstanceID != before.InstanceID ||
            instance.InstanceMask != before.InstanceMask ||
            instance.InstanceContributionToHitGroupIndex != before.InstanceContributionToHitGroupIndex ||
            (!levelSwap && (instance.Flags != before.Flags || instance.AccelerationStructure != before.AccelerationStructure));

        if (instance.AccelerationStructure != before.AccelerationStructure)
        {
            ++m_refitBLASChanges;
            // Another level of the same mesh fills the same space; another object in a reused slot may be anywhere.
            m_rebuildNeeded = m_rebuildNeeded || !levelSwap;
        }

        if (instanceGeometryChanged)
        {
            geometryChanged = true;
            m_lastGeometryChanges.push_back(before.InstanceID);

            if (instance.InstanceID != before.InstanceID)
            {
                m_lastGeometryChanges.push_back(instance.InstanceID);
            }
        }

        for (unsigned int pendingFrame = 0; pendingFrame < FrameCount; ++pendingFrame)
        {
            if (!m_pendingInstanceUpdates[pendingFrame][instanceIndex])
            {
                m_pendingInstanceUpdates[pendingFrame][instanceIndex] = true;

                m_pendingInstanceIndices[pendingFrame].push_back(instanceIndex);
            }
        }
    }

    void* mappedData = nullptr;

    HRESULT result = m_instanceBuffers[frameIndex]->Map(0, nullptr, &mappedData);

    if (FAILED(result))
    {
        Log::Error("Failed to map TLAS instance buffer for update. HRESULT: " + std::to_string(result));
        return false;
    }

    auto* mappedInstances = static_cast<D3D12_RAYTRACING_INSTANCE_DESC*>(mappedData);

    for (std::size_t instanceIndex : m_pendingInstanceIndices[frameIndex])
    {
        mappedInstances[instanceIndex] = m_instanceDescriptions[instanceIndex];

        m_pendingInstanceUpdates[frameIndex][instanceIndex] = false;
    }

    m_pendingInstanceIndices[frameIndex].clear();

    m_instanceBuffers[frameIndex]->Unmap(0, nullptr);

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS buildInputs{};

    buildInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    buildInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;

    buildInputs.NumDescs = static_cast<UINT>(m_instanceDescriptions.size());
    buildInputs.InstanceDescs = m_instanceBuffers[frameIndex]->GetGPUVirtualAddress();

    // A refit keeps the tree of the last build, whose nodes would stretch from the old object in a reused slot to the new one:
    // with a level streamed in, rays took several times as long. Building again in place needs no more memory (Initialize sized
    // the scratch for it). ENGINE_TLAS_REBUILD=0 always refits.
    const bool rebuild = std::exchange(m_rebuildNeeded, false) && RebuildsInPlace();
    buildInputs.Flags = m_buildFlags;

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC buildDescription{};

    if (rebuild)
    {
        m_refitBLASChanges = 0;
    }
    else
    {
        buildInputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
        buildDescription.SourceAccelerationStructureData = m_resource->GetGPUVirtualAddress();
    }

    buildDescription.Inputs = buildInputs;
    buildDescription.DestAccelerationStructureData = m_resource->GetGPUVirtualAddress();
    buildDescription.ScratchAccelerationStructureData = m_scratchResource->GetGPUVirtualAddress();

    commandList->BuildRaytracingAccelerationStructure(&buildDescription, 0, nullptr);

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barrier.UAV.pResource = m_resource;

    commandList->ResourceBarrier(1, &barrier);

    const std::uint64_t geometryIdentity = geometryChanged ? AllocateTLASRecordingIdentity() : previousGeometryIdentity;

    if (geometryIdentity == 0)
    {
        return false;
    }

    m_recordingIdentity = recordingIdentity;
    m_geometryIdentity = geometryIdentity;
    m_recordingSlot = frameIndex;
    return true;
}

bool TopLevelAccelerationStructure::HoldsGeometryOf(std::size_t index, const RayTracingInstanceDescription& instance,
    const std::vector<const BottomLevelAccelerationStructure*>& bottomLevelStructures) const noexcept
{
    const BottomLevelAccelerationStructure* const bottomLevel = ResolveBottomLevel(instance, bottomLevelStructures);
    return bottomLevel && index < m_instanceDescriptions.size() &&
        m_instanceDescriptions[index].AccelerationStructure == bottomLevel->GetGPUAddress();
}

bool TopLevelAccelerationStructure::RebuildsInPlace()
{
    static const bool allowed = []
    {
        const char* setting = std::getenv("ENGINE_TLAS_REBUILD");
        return !setting || setting[0] != '0';
    }();
    return allowed;
}

bool TopLevelAccelerationStructure::RefreshBLASReferences(
    ID3D12GraphicsCommandList4* commandList,
    unsigned int frameIndex,
    const ChunkedTable<RayTracingInstanceDescription>& instances,
    const std::vector<const BottomLevelAccelerationStructure*>& bottomLevelStructures)
{
    m_recordingIdentity = 0;
    m_recordingSlot = UINT_MAX;

    if (!commandList || frameIndex >= FrameCount || instances.size() != m_instanceCount)
    {
        return false;
    }

    std::vector<std::size_t> changedInstanceIndices;
    changedInstanceIndices.reserve(instances.size());

    for (std::size_t i = 0; i < instances.size(); ++i)
    {
        changedInstanceIndices.push_back(i);
    }

    return Update(commandList, frameIndex, instances, changedInstanceIndices, bottomLevelStructures);
}

void TopLevelAccelerationStructure::TakeFrom(TopLevelAccelerationStructure& other) noexcept
{
    assert(!m_resource && !m_scratchResource && !m_instanceBuffers[0] && !m_instanceBuffers[1]);
    m_resource = std::exchange(other.m_resource, nullptr);
    m_scratchResource = std::exchange(other.m_scratchResource, nullptr);

    for (unsigned int i = 0; i < FrameCount; ++i)
    {
        m_instanceBuffers[i] = std::exchange(other.m_instanceBuffers[i], nullptr);
        m_pendingInstanceUpdates[i].swap(other.m_pendingInstanceUpdates[i]);
        m_pendingInstanceIndices[i].swap(other.m_pendingInstanceIndices[i]);
        other.m_pendingInstanceUpdates[i].clear();
        other.m_pendingInstanceIndices[i].clear();
    }

    m_instanceCount = std::exchange(other.m_instanceCount, 0);
    m_buildFlags = other.m_buildFlags;
    m_instanceDescriptions.swap(other.m_instanceDescriptions);
    m_instanceLevels.swap(other.m_instanceLevels);
    m_instanceAllocations.swap(other.m_instanceAllocations);
    other.m_instanceDescriptions.clear();
    m_recordingIdentity = std::exchange(other.m_recordingIdentity, 0);
    m_geometryIdentity = std::exchange(other.m_geometryIdentity, 0);
    m_recordingSlot = std::exchange(other.m_recordingSlot, UINT_MAX);
    m_lastGeometryChanges.swap(other.m_lastGeometryChanges);
    m_lastUpdateSourceGeometry = std::exchange(other.m_lastUpdateSourceGeometry, 0);
    m_placeholder = other.m_placeholder;
    m_refitBLASChanges = std::exchange(other.m_refitBLASChanges, 0);
    m_rebuildNeeded = std::exchange(other.m_rebuildNeeded, false);
}

void TopLevelAccelerationStructure::Shutdown()
{
    // The caller proves that no submitted GPU work still references these resources (membership snapshots retire on
    // their last-use fence; scene teardown drains the GPU).
    m_recordingIdentity = 0;
    m_geometryIdentity = 0;
    m_recordingSlot = UINT_MAX;

    for (unsigned int i = 0; i < FrameCount; ++i)
    {
        if (m_instanceBuffers[i])
        {
            m_instanceBuffers[i]->Release();
            m_instanceBuffers[i] = nullptr;
        }
    }

    if (m_scratchResource)
    {
        m_scratchResource->Release();
        m_scratchResource = nullptr;
    }

    if (m_resource)
    {
        m_resource->Release();

        m_resource = nullptr;
    }

    m_instanceDescriptions.clear();

    for (unsigned int frameIndex = 0; frameIndex < FrameCount; ++frameIndex)
    {
        m_pendingInstanceUpdates[frameIndex].clear();

        m_pendingInstanceIndices[frameIndex].clear();
    }

    m_instanceCount = 0;

    m_buildFlags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE;
}

D3D12_GPU_VIRTUAL_ADDRESS TopLevelAccelerationStructure::GetGPUAddress() const
{
    return m_resource ? m_resource->GetGPUVirtualAddress() : 0;
}
