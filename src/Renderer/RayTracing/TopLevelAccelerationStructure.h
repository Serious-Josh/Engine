#pragma once

#include "RayTracingAccelerationStructure.h"

#include <d3d12.h>
#include <vector>
#include <climits>
#include <atomic>

// Checked monotonic allocator for TLAS recording identities; refuses zero and exhaustion.
inline std::uint64_t AllocateTLASIdentity(std::atomic<std::uint64_t>& next) noexcept
{
    auto value = next.load(std::memory_order_relaxed);

    while(value != 0 && value != UINT64_MAX)
    {
        if(next.compare_exchange_weak(value, value + 1, std::memory_order_relaxed))
        {
            return value;
        }
    }

    return 0;
}

class BottomLevelAccelerationStructure;

class TopLevelAccelerationStructure
{
#if defined(ENGINE_HAS_VERIFICATION)
    // ECS phase 9 (9c-2): reads the recorded instance descriptors back.
    friend class ResidencyBatchVerification;
    // Memory expansion phase A census: result and scratch sizes.
    friend class MemoryRegistryVerification;
#endif
    public:
    TopLevelAccelerationStructure() = default;

    TopLevelAccelerationStructure(const TopLevelAccelerationStructure&) = delete;
    TopLevelAccelerationStructure& operator=(const TopLevelAccelerationStructure&) = delete;

    bool Initialize(
        ID3D12Device5* device,
        ID3D12GraphicsCommandList4* commandList,
        const RayTracingTopLevelDescription& description,
        const std::vector<const BottomLevelAccelerationStructure*>& bottomLevelStructures);
    bool Update(
        ID3D12GraphicsCommandList4* commandList,
        unsigned int frameIndex,
        const ChunkedTable<RayTracingInstanceDescription>& instances,
        const std::vector<std::size_t>& changedInstanceIndices,
        const std::vector<const BottomLevelAccelerationStructure*>& bottomLevelStructures);

    bool RefreshBLASReferences(
        ID3D12GraphicsCommandList4* commandList,
        unsigned int frameIndex,
        const ChunkedTable<RayTracingInstanceDescription>& instances,
        const std::vector<const BottomLevelAccelerationStructure*>& bottomLevelStructures);

    void Shutdown();

    // ECS phase 9 (9b-3): takes over `other`'s built TLAS (resources, instance descriptions, identities, the refit count),
    // leaving `other` empty, as after Shutdown. A membership adoption that keeps the live TLAS moves it into the new snapshot;
    // the retired snapshot then owns no TLAS resource. Requires this TLAS to be empty.
    void TakeFrom(TopLevelAccelerationStructure& other) noexcept;

    // Instances whose BLAS changed in updates since the last build (refits of placeholder <-> mesh instances degrade the BVH;
    // the membership rebuilds above a fraction of the instance count).
    std::size_t GetRefitBLASChanges() const noexcept
    {
        return m_refitBLASChanges;
    }

    // Whether an update that gives an instance other geometry builds the tree again in place (ENGINE_TLAS_REBUILD=0: refits).
    static bool RebuildsInPlace();

    std::size_t GetInstanceCount() const noexcept
    {
        return m_instanceCount;
    }

    // Whether instance `index`, as last written, names the geometry that `instance` resolves to now.
    bool HoldsGeometryOf(std::size_t index, const RayTracingInstanceDescription& instance,
        const std::vector<const BottomLevelAccelerationStructure*>& bottomLevelStructures) const noexcept;

    // ECS phase 9 (9b-3): the BLAS instances with bottomLevelIndex PlaceholderBottomLevel reference (set before a build).
    void SetPlaceholder(const BottomLevelAccelerationStructure* placeholder) noexcept
    {
        m_placeholder = placeholder;
    }

    D3D12_GPU_VIRTUAL_ADDRESS GetGPUAddress() const;

    // Diagnostics (AccelerationStructureLedger): the instances as last written, and the allocation each one's address belonged
    // to at that moment (0: none was live there; empty with the check off).
    const std::vector<D3D12_RAYTRACING_INSTANCE_DESC>& GetWrittenInstances() const noexcept
    {
        return m_instanceDescriptions;
    }

    const std::vector<std::uint64_t>& GetWrittenAllocations() const noexcept
    {
        return m_instanceAllocations;
    }

    // Identity of the last successful build or update recording, or 0 after a failed one. Diagnostics compare it to
    // detect whether a TLAS was recorded again.
    uint64_t GetRecordingIdentity() const
    {
        return m_recordingIdentity;
    }

    // PT.2A: identity of what the TLAS references, apart from instance transforms. A build allocates one; an update keeps
    // it when every changed instance kept its BLAS, instance ID, mask and flags (a transform-only update) and allocates a
    // new one otherwise (a rebuilt BLAS, a re-resolved reference). 0 after a failed recording.
    uint64_t GetGeometryIdentity() const
    {
        return m_geometryIdentity;
    }

    // ECS phase 9 (9b-2): the last Update's geometry change: the InstanceIDs (render slots) whose BLAS, instance ID, mask or
    // flags changed (both IDs when the ID itself changed), and the geometry identity the update started from (0: none).
    const std::vector<std::uint32_t>& GetLastUpdateGeometryChanges() const noexcept
    {
        return m_lastGeometryChanges;
    }

    uint64_t GetLastUpdateSourceGeometry() const noexcept
    {
        return m_lastUpdateSourceGeometry;
    }

    // Instance-upload slot of the last successful recording, or UINT_MAX.
    unsigned int GetRecordingSlot() const
    {
        return m_recordingSlot;
    }

    private:
    ID3D12Resource* m_resource = nullptr;
    ID3D12Resource* m_scratchResource = nullptr;

    static constexpr unsigned int FrameCount = 2;
    ID3D12Resource* m_instanceBuffers[FrameCount]{};

    std::size_t m_instanceCount = 0;
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS m_buildFlags =
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE;

    std::vector<D3D12_RAYTRACING_INSTANCE_DESC> m_instanceDescriptions;
    // Per instance: it last referenced a coarser level's BLAS.
    std::vector<std::uint8_t> m_instanceLevels;
    std::vector<std::uint64_t> m_instanceAllocations;
    std::vector<bool> m_pendingInstanceUpdates[FrameCount];
    std::vector<std::size_t> m_pendingInstanceIndices[FrameCount];
    uint64_t m_recordingIdentity = 0;
    uint64_t m_geometryIdentity = 0;
    unsigned int m_recordingSlot = UINT_MAX;
    std::vector<std::uint32_t> m_lastGeometryChanges;
    uint64_t m_lastUpdateSourceGeometry = 0;
    const BottomLevelAccelerationStructure* m_placeholder = nullptr;
    std::size_t m_refitBLASChanges = 0;
    // An instance's geometry was replaced since the last full build: the next Update builds again in place.
    bool m_rebuildNeeded = false;

    // The BLAS an instance references: its registry entry, its opacity-micromap BLAS (M5), or the placeholder.
    const BottomLevelAccelerationStructure* ResolveBottomLevel(const RayTracingInstanceDescription& instance,
        const std::vector<const BottomLevelAccelerationStructure*>& bottomLevelStructures) const noexcept
    {
        if (instance.IsPlaceholder())
        {
            return m_placeholder;
        }

        if (instance.opacityMicromapBottomLevel)
        {
            return instance.opacityMicromapBottomLevel;
        }

        if (instance.levelBottomLevel)
        {
            return instance.levelBottomLevel;
        }

        return instance.bottomLevelIndex < bottomLevelStructures.size() ? bottomLevelStructures[instance.bottomLevelIndex] : nullptr;
    }
};
