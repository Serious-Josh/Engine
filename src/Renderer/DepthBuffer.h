#pragma once

#include <d3d12.h>

#include "ResourceStateTransaction.h"
#include "SceneDepth.h"
#include <climits>

class Camera;
class DescriptorHeap;

class DepthBuffer
{
    public:
    DepthBuffer() = default;

    DepthBuffer(const DepthBuffer&) = delete;
    DepthBuffer& operator=(const DepthBuffer&) = delete;

    bool Initialize(
        ID3D12Device* device,
        unsigned int width,
        unsigned int height,
        DescriptorHeap& dsvHeap,
        DescriptorHeap& resourceHeap,
        // The depth it is cleared to; shadow maps, which keep the ordinary convention, pass 1.
        float farDepth = SceneDepth::Far);

    void Shutdown();

    void Transition(
        ID3D12GraphicsCommandList* commandList,
        D3D12_RESOURCE_STATES newState);

    ID3D12Resource* GetResource() const;

    D3D12_CPU_DESCRIPTOR_HANDLE GetDSV() const;
    D3D12_CPU_DESCRIPTOR_HANDLE GetReadOnlyDSV() const;

    unsigned int GetSRVIndex() const;

    unsigned int GetWidth() const;
    unsigned int GetHeight() const;
    D3D12_RESOURCE_STATES GetState() const noexcept
    {
        return m_state.Get();
    }

    // CPU tracking only, after confirmed discard of this unchanged resource.
    void RestoreStateAfterAbort(D3D12_RESOURCE_STATES state) noexcept
    {
        m_state.Reset(state);
    }

    private:
    ID3D12Resource* m_resource = nullptr;

    DescriptorHeap* m_dsvHeap = nullptr;
    DescriptorHeap* m_resourceHeap = nullptr;

    unsigned int m_dsvIndex = UINT_MAX;
    unsigned int m_readOnlyDsvIndex = UINT_MAX;
    unsigned int m_srvIndex = UINT_MAX;

    unsigned int m_width = 0;
    unsigned int m_height = 0;

    TransactionalResourceState<D3D12_RESOURCE_STATES> m_state{D3D12_RESOURCE_STATE_DEPTH_WRITE};
};
