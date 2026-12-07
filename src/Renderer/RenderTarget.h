#pragma once

#include <d3d12.h>

#include "ResourceStateTransaction.h"
#include <dxgiformat.h>
#include <climits>
#include <array>

class DescriptorHeap;

class RenderTarget
{
    public:
    RenderTarget() = default;

    RenderTarget(const RenderTarget&) = delete;
    RenderTarget& operator=(const RenderTarget&) = delete;

    RenderTarget(RenderTarget&& other) noexcept;
    RenderTarget& operator=(RenderTarget&& other) noexcept;

    // extraFlags is added to ALLOW_RENDER_TARGET (UPSCALING.3C: ALLOW_UNORDERED_ACCESS for the DLSS output).
    bool Initialize(ID3D12Device* device, unsigned int width, unsigned int height, DXGI_FORMAT format,
                    DescriptorHeap& rtvHeap, DescriptorHeap& resourceHeap,
                    const std::array<float, 4>& optimizedClearColor = {0.0f, 0.0f, 0.0f, 1.0f},
                    D3D12_RESOURCE_FLAGS extraFlags = D3D12_RESOURCE_FLAG_NONE);

    void Shutdown();

    void Transition(
        ID3D12GraphicsCommandList* commandList,
        D3D12_RESOURCE_STATES newState);

    ID3D12Resource* GetResource() const;

    D3D12_CPU_DESCRIPTOR_HANDLE GetRTV() const;

    unsigned int GetSRVIndex() const;

    // An unordered-access view, for a target created with ALLOW_UNORDERED_ACCESS; freed with the target.
    bool CreateUAV(ID3D12Device* device);
    unsigned int GetUAVIndex() const;

    unsigned int GetWidth() const;
    unsigned int GetHeight() const;
    DXGI_FORMAT GetFormat() const;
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

    DescriptorHeap* m_rtvHeap = nullptr;
    DescriptorHeap* m_resourceHeap = nullptr;

    unsigned int m_rtvIndex = UINT_MAX;
    unsigned int m_srvIndex = UINT_MAX;
    unsigned int m_uavIndex = UINT_MAX;

    unsigned int m_width = 0;
    unsigned int m_height = 0;

    DXGI_FORMAT m_format = DXGI_FORMAT_UNKNOWN;

    TransactionalResourceState<D3D12_RESOURCE_STATES> m_state{D3D12_RESOURCE_STATE_RENDER_TARGET};
};
