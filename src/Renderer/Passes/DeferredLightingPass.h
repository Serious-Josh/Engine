#pragma once

#include "Renderer/Pipeline.h"

#include <d3d12.h>
#include <wrl/client.h>

class ShaderLibrary;
class RenderTarget;
class GBuffer;
class StructuredBuffer;
class Texture;

class DeferredLightingPass
{
    public:
    bool Initialize(
      ID3D12Device* device,
      ShaderLibrary& shaderLibrary);
    void Execute(
        ID3D12GraphicsCommandList* commandList,
        GBuffer& gBuffer,
        StructuredBuffer& materialBuffer,
        Texture& environmentTexture,
        Texture& environmentalCubemap,
        Texture& diffuseIrradiance,
        Texture& brdfIntegrationLUT,
        Texture& ggxAverageAlbedoLUT,
        Texture& ggxMultiscatterIrradiance,
        Texture& shadowVisiblity,
        Texture& reflectionTexture,
        Texture& giIrradiance,
        Texture& aoVisibility,
        bool enableRTGI,
        float rtgiContactAOStrength,
        RenderTarget& sceneColor,
        D3D12_GPU_VIRTUAL_ADDRESS reconstructionConstantsAddress,
        D3D12_GPU_VIRTUAL_ADDRESS lightConstantsAddress,
        D3D12_GPU_VIRTUAL_ADDRESS sceneLightConstantsAddress,
        unsigned int debugView = 0,
        bool enableShadingNormalCorrection = true,
        D3D12_GPU_VIRTUAL_ADDRESS materialConstantsAddress = 0,
        bool layeredLobes = true);

    void Shutdown();

    private:
    // L5: the layered OpenPBR tier (DeferredLighting.hlsl) and the base tier (DeferredLightingBase.hlsl). The base pipeline
    // is optional: without it every frame uses the layered one.
    Pipeline m_pipeline;
    Pipeline m_basePipeline;
    // CompositeMaterialConstants with the OpenPBR direct light off, for callers that pass no constants (diagnostics).
    Microsoft::WRL::ComPtr<ID3D12Resource> m_defaultMaterialConstants;
};

// L5: DeferredLighting.hlsl's CompositeMaterialConstants (b4).
struct CompositeMaterialConstants
{
    float inverseCameraRelativeViewProjection[16];
    unsigned int layerMapUVIndex = 0xFFFFFFFFu;
    unsigned int vertexColorIndex = 0xFFFFFFFFu;
    unsigned int materialTableIndex = 0xFFFFFFFFu;
    unsigned int materialAverageTableIndex = 0xFFFFFFFFu;
    unsigned int materialTableCosineMapping = 0;
    unsigned int openPBRDirect = 0;
    unsigned int resolution[2]{};
};

static_assert(sizeof(CompositeMaterialConstants) == 96);
