#pragma once

#include "RayTracingAccelerationStructure.h"

#include <d3d12.h>
#include <vector>
#include <cstdint>
#include <memory>

class BLASMemoryAllocation;
struct ClusterPoseState;

struct BLASRetirementBatchIdentity
{
    std::uint64_t ownerLifetime = 0;
    std::uint64_t batchID = 0;
};

class BottomLevelAccelerationStructure
{
#if defined(ENGINE_HAS_VERIFICATION)
    // Memory expansion phase A census: result, scratch and compaction state.
    friend class MemoryRegistryVerification;
#endif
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

    // Foliage wind: records an in-place update of a BLAS built with allowUpdate from its geometry's current vertices (same
    // buffers, counts and topology as the build). The vertices must be readable by the build; false without allowUpdate.
    // `barrier` false: the caller orders it before its readers (one UAV barrier after a batch of refits, which may overlap).
    bool Refit(ID3D12GraphicsCommandList4* commandList, bool barrier = true);
    bool AllowsUpdate() const { return m_allowUpdate; }

    // Foliage wind with Mega Geometry: a wind pose with clusters (Mesh::GetWindClusterInputs) is built from them, and built
    // again from its moved clusters in place of each refit: its build and every Refit only queue it, and RecordClusterPoses
    // records all queued ones at once (their clusters, a barrier, their BLASes, a barrier). Its result never moves.
    static bool RecordClusterPoses(ID3D12Device5* device, ID3D12GraphicsCommandList4* commandList);
    bool IsClusterPose() const { return m_clusterPose != nullptr; }
    // The memory of all cluster poses' BLASes and clusters (statistics).
    static std::uint64_t GetClusterPoseBytes();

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

    // Foliage wind with Mega Geometry: false where it does not apply (then refit from triangles).
    bool InitializeClusterPose(ID3D12Device5* device, ID3D12GraphicsCommandList4* commandList,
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
    // Foliage wind: what Refit records again (the build's triangle descriptions and flags).
    bool m_allowUpdate = false;
    std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> m_updateGeometries;
    // Foliage wind: an updatable BLAS with opacity micromaps keeps its NVAPI geometry descriptions for its refits (a
    // structure of the .cpp, which alone sees NVAPI).
    std::shared_ptr<void> m_updateMicromaps;
    // Foliage wind with Mega Geometry: what a cluster pose's builds read (a structure of the .cpp).
    std::shared_ptr<ClusterPoseState> m_clusterPose;
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS m_updateFlags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE;

    struct RetiredBatch
    {
        BLASRetirementBatchIdentity identity{};

        std::shared_ptr<const BLASMemoryAllocation> result;
        std::shared_ptr<const BLASMemoryAllocation> scratch;
    };

    std::uint64_t m_retirementLifetime = 0;

    std::vector<RetiredBatch> m_retiredBatches;
};
