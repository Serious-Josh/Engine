#pragma once

#include <climits>
#include <cstdint>
#include <d3d12.h>
#include <memory>

#include "ResourceStateTransaction.h"

class BLASMemoryAllocation;
class DescriptorHeap;
class ResourceUploader;

class Buffer
{
#if defined(ENGINE_HAS_VERIFICATION)
    // Memory expansion phase A census: buffer sizes (GetSize).
    friend class MemoryRegistryVerification;
#endif
    // Memory expansion phase C: Mesh::GetGPUBytes (the warm cache's mesh sizes).
    friend class Mesh;
    public:
    Buffer() = default;

    Buffer(const Buffer&) = delete;
    Buffer& operator=(const Buffer&) = delete;

    Buffer(Buffer&& other) noexcept;
    Buffer& operator=(Buffer&& other) noexcept;

    // meshData: a range of the shared mesh buffers (MeshArena.h), whose state is MeshArena::ReadState, where possible.
    bool Initialize(
        ID3D12Device* device,
        ResourceUploader& uploader,
        const void* data,
        size_t size,
        D3D12_RESOURCE_STATES finalState,
        bool meshData = false);

    bool InitializeGPUWritable(
        ID3D12Device* device,
        size_t capacityBytes);

    // Allocates once in COMMON and synchronously uploads the active prefix.
    // finalState applies within the upload submission; completed buffer state
    // is COMMON after decay, permitting subsequent read-state promotion.
    bool InitializeGPUWritableSeeded(
        ID3D12Device* device,
        ResourceUploader& uploader,
        const void* data,
        size_t size,
        size_t capacityBytes,
        D3D12_RESOURCE_STATES finalState);

    bool ReplaceData(
        ID3D12Device* device,
        ResourceUploader& uploader,
        const void* data,
        size_t size,
        D3D12_RESOURCE_STATES finalState);

    bool PrepareReplacement(
        ID3D12Device* device,
        ResourceUploader& uploader,
        const void* data,
        size_t size,
        D3D12_RESOURCE_STATES finalState,
        Buffer& destination) const;

    bool CommitReplacement(
        ID3D12Device* device,
        Buffer& prepared);

    bool CreateRawSRV(
        ID3D12Device* device,
        DescriptorHeap& descriptorHeap);
    // A structured SRV of `stride`-byte elements in place of the raw one (the whole allocation; the width must be a
    // multiple of the stride).
    bool CreateStructuredSRV(
        ID3D12Device* device,
        DescriptorHeap& descriptorHeap,
        std::uint32_t stride);
    bool CreateRawUAV(
        ID3D12Device* device,
        DescriptorHeap& descriptorHeap);
    // A structured UAV of `stride`-byte elements in place of the raw one (NVIDIA SHARC's RWStructuredBuffer bindings).
    bool CreateStructuredUAV(
        ID3D12Device* device,
        DescriptorHeap& descriptorHeap,
        std::uint32_t stride);
    void Shutdown();

    // The shared mesh buffer range this buffer lives in, if any; holding it keeps the data in place.
    const std::shared_ptr<const BLASMemoryAllocation>& GetMeshRange() const { return m_meshRange; }

    D3D12_GPU_VIRTUAL_ADDRESS GetGPUAddress() const;
    ID3D12Resource* GetResource() const;

    D3D12_RESOURCE_STATES GetResourceState() const;

    // CPU tracking only. Use only after discarding unsubmitted barriers. (R.1: discarded recordings also restore tracked
    // states automatically; this explicit restore is authoritative and ends the buffer's transaction.)
    void RestoreStateAfterAbort(D3D12_RESOURCE_STATES state)
    {
        m_resourceState.Reset(state);
    }

    // AIR async compute: CPU tracking only. Outside the work of an open recording, a buffer is in COMMON on the GPU (buffers decay
    // at the end of every ExecuteCommandLists), whatever state the tracking last recorded; a compute-queue list, which cannot name
    // graphics-only states such as PIXEL_SHADER_RESOURCE in a barrier, starts its transitions from there.
    void AssumeDecayedToCommon()
    {
        m_resourceState.Reset(D3D12_RESOURCE_STATE_COMMON);
    }

    void Transition(
        ID3D12GraphicsCommandList* commandList,
        D3D12_RESOURCE_STATES newState);

    // The transition to `newState` as a barrier for the caller to record in `commandList` (before any use in the new state),
    // tracked as done; false, with `barrier` untouched, when the buffer is already there.
    bool PrepareTransition(
        ID3D12GraphicsCommandList* commandList,
        D3D12_RESOURCE_STATES newState,
        D3D12_RESOURCE_BARRIER& barrier);

    unsigned int GetDescriptorIndex() const;
    unsigned int GetUAVDescriptorIndex() const;

    private:
    // placementAllowed: the buffer may be placed in Engine-owned memory (TextureMemoryAllocator.h); false keeps it
    // committed (seeded buffers, whose unwritten remainder owners may expect zeroed).
    bool AllocateGPUWritable(
      ID3D12Device* device,
      size_t capacityBytes,
      D3D12_RESOURCE_STATES initialState,
      bool placementAllowed = true);
    // The buffer's bytes within m_resource.
    std::uint64_t GetOffset() const;
    std::uint64_t GetSize() const;

    ID3D12Resource* m_resource = nullptr;
    std::shared_ptr<const BLASMemoryAllocation> m_meshRange;

    DescriptorHeap* m_descriptorHeap = nullptr;
    unsigned int m_descriptorIndex = UINT_MAX;
    unsigned int m_uavDescriptorIndex = UINT_MAX;

    TransactionalResourceState<D3D12_RESOURCE_STATES> m_resourceState{D3D12_RESOURCE_STATE_COMMON};
};
