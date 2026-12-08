#pragma once

#include "RayTracingAccelerationStructure.h"

#include <d3d12.h>
#include <vector>
#include <cstdint>
#include <memory>

class BLASMemoryAllocation;

struct BLASRetirementBatchIdentity
{
    std::uint64_t ownerLifetime = 0;
    std::uint64_t batchID = 0;
};

class BottomLevelAccelerationStructure
{
    public:
    BottomLevelAccelerationStructure() = default;

    BottomLevelAccelerationStructure(const BottomLevelAccelerationStructure&) = delete;
    BottomLevelAccelerationStructure& operator=(const BottomLevelAccelerationStructure&) = delete;

    bool Initialize(
        ID3D12Device5* device,
        ID3D12GraphicsCommandList4* commandList,
        const RayTracingBottomLevelDescription& description);
    bool Rebuild(
        ID3D12Device5* device,
        ID3D12GraphicsCommandList4* commandList,
        const RayTracingBottomLevelDescription& description);

    void ReleaseRetiredResources();
    // UNUSED selective path. Rejects overlapping batches, stale identities,
    // and duplicate releases. Identity is NOT GPU/reference-safety proof.
    BLASRetirementBatchIdentity GetExclusiveRetirementBatch() const;
    bool ValidateRetirementBatch(BLASRetirementBatchIdentity identity) const;
    bool ReleaseRetirementBatch(
        BLASRetirementBatchIdentity identity,
        bool gpuCompletionConfirmed,
        bool referencesSafe);

    size_t GetRetirementBatchCount() const
    {
        return m_retiredBatches.size();
    }

    void Shutdown();

    D3D12_GPU_VIRTUAL_ADDRESS GetGPUAddress() const;
    // The buffer that holds the result: a BLAS memory pool block shared with other BLASes, or a committed buffer of its
    // own without a pool. Not an identity: compare GetGPUAddress() instead.
    ID3D12Resource* GetResource() const;
    // A reference for independent candidate lifetime pinning; the registry retains ownership of the BLAS.
    const std::shared_ptr<const BLASMemoryAllocation>& GetResultAllocation() const { return m_result; }

    // Threads phase 8: built with ALLOW_COMPACTION and not yet replaced by its compacted copy.
    bool IsAwaitingCompaction() const { return m_awaitingCompaction; }
    // Records the COMPACT copy of this BLAS into a new result of compactedBytes (the size the build's post-build info
    // reported). The BLAS keeps its result until AdoptCompactedResult, after the copy's GPU completion.
    static std::shared_ptr<const BLASMemoryAllocation> RecordCompactedCopy(ID3D12Device5* device,
        ID3D12GraphicsCommandList4* commandList, BLASMemoryPool* pool, D3D12_GPU_VIRTUAL_ADDRESS source,
        std::uint64_t compactedBytes);
    // Takes the completed compacted copy as the result and releases the build scratch (a compacted BLAS is never refit).
    // Returns the previous result, which in-flight TLAS recordings may still reference.
    std::shared_ptr<const BLASMemoryAllocation> AdoptCompactedResult(std::shared_ptr<const BLASMemoryAllocation> compacted);
    void SkipCompaction() { m_awaitingCompaction = false; }

    // RT perf round 9: the description's object-space bounding radius (0: unknown).
    float GetBoundingRadius() const { return m_boundingRadius; }

    private:
    bool InitializeBuild(
        ID3D12Device5* device,
        ID3D12GraphicsCommandList4* commandList,
        const RayTracingBottomLevelDescription& description);

    // Mega Geometry (RayClusters.h). False, with nothing recorded, where it does not apply: build from triangles.
    bool InitializeClusterBuild(
        ID3D12Device5* device,
        ID3D12GraphicsCommandList4* commandList,
        const RayTracingBottomLevelDescription& description);

    std::shared_ptr<const BLASMemoryAllocation> m_result;
    std::shared_ptr<const BLASMemoryAllocation> m_scratch;
    float m_boundingRadius = 0.0f;
    bool m_awaitingCompaction = false;

    struct RetiredBatch
    {
        BLASRetirementBatchIdentity identity{};

        std::shared_ptr<const BLASMemoryAllocation> result;
        std::shared_ptr<const BLASMemoryAllocation> scratch;
    };

    std::uint64_t m_retirementLifetime = 0;

    std::vector<RetiredBatch> m_retiredBatches;
};
