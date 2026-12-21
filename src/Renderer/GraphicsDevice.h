#pragma once

#include <d3d12.h>

struct IDXGIFactory4;

class GraphicsDevice
{
    public:
    GraphicsDevice() = default;

    GraphicsDevice(const GraphicsDevice&) = delete;
    GraphicsDevice& operator=(const GraphicsDevice&) = delete;

    bool Initialize();
    void Shutdown();

    // Whether GPU breadcrumbs and page faults are recorded: always in Debug, with ENGINE_DIAG_DRED=1 in Release.
    static bool IsDredEnabled();
    static void ReportDeviceRemovedData(
        ID3D12Device* device,
        const char* operationContext);

    ID3D12Device* GetDevice() const;
    IDXGIFactory4* GetFactory() const;

    bool SupportsRayTracing() const;

    ID3D12Device5* GetRayTracingDevice() const;

    // Reported at initialization; the path tracer's library selection reads them (SER S6B).
    D3D12_RAYTRACING_TIER GetRayTracingTier() const;
    D3D_SHADER_MODEL GetHighestShaderModel() const;
    bool ShaderExecutionReorderingActuallyReorders() const;
    // NVIDIA SHARC's requirements (SharcCache::CapabilityFailure). Reported at initialization, never required.
    bool SupportsInt64ShaderOps() const;
    bool SupportsNative16BitShaderOps() const;
    bool SupportsAtomicInt64OnDescriptorHeapResources() const;
    // M5 (opacity micromaps): NVAPI reports OMM support and every pipeline created after Initialize honours OMMs
    // (NVAPI ENABLE_OMM_SUPPORT, set once for the device). False without NVAPI, on other vendors, or when NVAPI refused.
    bool SupportsOpacityMicromaps() const;
    // Mega Geometry (RayClusters.h), where requested and supported. Before any pipeline that traces rays is created.
    void EnableRayClusters();

    private:
    void EnableOpacityMicromaps();
    void QueryShaderCapabilities();

    IDXGIFactory4* m_factory = nullptr;

    ID3D12Device* m_device = nullptr;

    ID3D12Device5* m_rayTracingDevice = nullptr;

    D3D12_RAYTRACING_TIER m_rayTracingTier = D3D12_RAYTRACING_TIER_NOT_SUPPORTED;

    // 0 when the query failed.
    D3D_SHADER_MODEL m_highestShaderModel = static_cast<D3D_SHADER_MODEL>(0);
    bool m_serActuallyReorders = false;
    bool m_int64ShaderOps = false;
    bool m_native16BitShaderOps = false;
    bool m_atomicInt64OnDescriptorHeapResources = false;
    bool m_opacityMicromaps = false;
};
