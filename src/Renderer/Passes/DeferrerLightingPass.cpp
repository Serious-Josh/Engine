#include "DeferredLightingPass.h"
#include "ToneMapPass.h"

#include "Core/Log.h"

#include <cstring>
#include "Renderer/GBuffer.h"
#include "Renderer/RenderTarget.h"
#include "Renderer/StructuredBuffer.h"
#include "Renderer/Texture.h"
#include "Renderer/Shader/ShaderLibrary.h"

bool DeferredLightingPass::Initialize(
    ID3D12Device* device,
    ShaderLibrary& shaderLibrary)
{
    ShaderDescription vertexDescription{};
    vertexDescription.path = "DeferredLighting.hlsl";
    vertexDescription.entryPoint = "VSMain";
    vertexDescription.stage = ShaderStage::Vertex;

    Shader* vertexShader = shaderLibrary.Load(vertexDescription);

    if (!vertexShader)
    {
        Log::Error("Failed to load deferred lighting vertex shader.");
        return false;
    }

    ShaderDescription pixelDescription{};

    pixelDescription.path = "DeferredLighting.hlsl";
    pixelDescription.entryPoint = "PSMain";
    pixelDescription.stage = ShaderStage::Pixel;

    Shader* pixelShader = shaderLibrary.Load(pixelDescription);

    if (!pixelShader)
    {
        Log::Error("Failed to load deferred lighting pixel shader.");
        return false;
    }

    PipelineDescription pipelineDescription{};

    pipelineDescription.vertexShader = vertexShader;
    pipelineDescription.pixelShader = pixelShader;
    pipelineDescription.vertexLayout = nullptr;
    pipelineDescription.renderTargets.count = 1;

    pipelineDescription.renderTargets.formats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;

    pipelineDescription.sampler.filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;

    pipelineDescription.sampler.addressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;

    pipelineDescription.sampler.addressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;

    pipelineDescription.sampler.addressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;

    // L5: the layer maps' sampler (s1), the path tracer's material sampler (trilinear wrap): sampler0 clamps.
    D3D12_STATIC_SAMPLER_DESC materialSampler{};
    materialSampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    materialSampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    materialSampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    materialSampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    materialSampler.MaxAnisotropy = 1;
    materialSampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    materialSampler.MaxLOD = D3D12_FLOAT32_MAX;
    materialSampler.ShaderRegister = 1;
    materialSampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    pipelineDescription.additionalSamplers.push_back(materialSampler);

    pipelineDescription.rootParameters.push_back({RootParameterType::Constants, 0, 18, D3D12_SHADER_VISIBILITY_PIXEL});

    pipelineDescription.rootParameters.push_back(
        {RootParameterType::ConstantBuffer, 1, 0, D3D12_SHADER_VISIBILITY_PIXEL});

    pipelineDescription.rootParameters.push_back(
        {RootParameterType::ConstantBuffer, 2, 0, D3D12_SHADER_VISIBILITY_PIXEL});

    // LIGHT.1 unshadowed Point/Spot/additional Directional Light table (SceneLightConstants).
    pipelineDescription.rootParameters.push_back(
        {RootParameterType::ConstantBuffer, 3, 0, D3D12_SHADER_VISIBILITY_PIXEL});

    // L5: CompositeMaterialConstants (the OpenPBR direct light's decode inputs).
    pipelineDescription.rootParameters.push_back(
        {RootParameterType::ConstantBuffer, 4, 0, D3D12_SHADER_VISIBILITY_PIXEL});

    if (!m_pipeline.Initialize(device, pipelineDescription))
    {
        Log::Error("Failed to initialize deferred lighting pipeline.");
        return false;
    }

    ShaderDescription basePixelDescription{};
    basePixelDescription.path = "DeferredLightingBase.hlsl";
    basePixelDescription.entryPoint = "PSMain";
    basePixelDescription.stage = ShaderStage::Pixel;
    Shader* basePixelShader = shaderLibrary.Load(basePixelDescription);
    pipelineDescription.pixelShader = basePixelShader;

    if (!basePixelShader || !m_basePipeline.Initialize(device, pipelineDescription))
    {
        Log::Warning("The deferred lighting base OpenPBR tier is unavailable; the layered tier lights every frame.");
        m_basePipeline.Shutdown();
    }

    D3D12_HEAP_PROPERTIES uploadHeap{};
    uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bufferDescription{};
    bufferDescription.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufferDescription.Width = 256;
    bufferDescription.Height = 1;
    bufferDescription.DepthOrArraySize = 1;
    bufferDescription.MipLevels = 1;
    bufferDescription.SampleDesc.Count = 1;
    bufferDescription.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    if (FAILED(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &bufferDescription,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&m_defaultMaterialConstants))))
    {
        Log::Error("Failed to create the deferred lighting default material constants.");
        return false;
    }

    void* mapped = nullptr;
    const D3D12_RANGE noRead{0, 0};

    if (FAILED(m_defaultMaterialConstants->Map(0, &noRead, &mapped)))
    {
        Log::Error("Failed to map the deferred lighting default material constants.");
        return false;
    }

    const CompositeMaterialConstants defaults{};
    std::memcpy(mapped, &defaults, sizeof(defaults));
    m_defaultMaterialConstants->Unmap(0, nullptr);
    m_defaultMaterialConstants->SetName(L"Deferred Lighting Default Material Constants");
    return true;
}

void DeferredLightingPass::Execute(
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
    unsigned int debugView,
    bool enableShadingNormalCorrection,
    D3D12_GPU_VIRTUAL_ADDRESS materialConstantsAddress,
    bool layeredLobes)
{
    gBuffer.GetMaterial().Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    gBuffer.GetSurface().Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    gBuffer.GetGeometricNormal().Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    gBuffer.GetMotion().Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    gBuffer.GetDepth().Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    reflectionTexture.Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    giIrradiance.Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

    if (!enableRTGI || rtgiContactAOStrength > 0.0f)
    {
        aoVisibility.Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }

    sceneColor.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);

    D3D12_CPU_DESCRIPTOR_HANDLE sceneColorRTV = sceneColor.GetRTV();

    const float clearColor[] = {0.0f, 0.0f, 0.0f, 1.0f};

    commandList->ClearRenderTargetView(sceneColorRTV, clearColor, 0, nullptr);

    commandList->OMSetRenderTargets(1, &sceneColorRTV, FALSE, nullptr);

    (!layeredLobes && m_basePipeline.IsInitialized() ? m_basePipeline : m_pipeline).Bind(commandList);

#ifdef NDEBUG
    enableShadingNormalCorrection = true;

    // This temporary diagnostic is selectable only in development builds.
    if (debugView == static_cast<unsigned int>(ToneMapDebugView::ShadingNormalViewHorizon))
    {
        debugView = 0u;
    }
#endif

    unsigned int resourceIndices[] = {
        gBuffer.GetMaterial().GetSRVIndex(),      gBuffer.GetSurface().GetSRVIndex(),
        gBuffer.GetDepth().GetSRVIndex(),         materialBuffer.GetDescriptorIndex(),
        environmentTexture.GetDescriptorIndex(),  environmentalCubemap.GetDescriptorIndex(),
        diffuseIrradiance.GetDescriptorIndex(),   brdfIntegrationLUT.GetDescriptorIndex(),
        ggxAverageAlbedoLUT.GetDescriptorIndex(), ggxMultiscatterIrradiance.GetDescriptorIndex(),
        shadowVisiblity.GetDescriptorIndex(),     reflectionTexture.GetDescriptorIndex(),
        giIrradiance.GetDescriptorIndex(),        enableRTGI ? 1u : 0u,
        aoVisibility.GetDescriptorIndex(),        debugView};

    commandList->SetGraphicsRoot32BitConstants(0, 16, resourceIndices, 0);

    commandList->SetGraphicsRoot32BitConstants(0, 1, &rtgiContactAOStrength, 16);
    const unsigned int correctionEnabled = enableShadingNormalCorrection ? 1u : 0u;
    commandList->SetGraphicsRoot32BitConstants(0, 1, &correctionEnabled, 17);
    commandList->SetGraphicsRootConstantBufferView(1, reconstructionConstantsAddress);
    commandList->SetGraphicsRootConstantBufferView(2, lightConstantsAddress);
    commandList->SetGraphicsRootConstantBufferView(3, sceneLightConstantsAddress);
    commandList->SetGraphicsRootConstantBufferView(4, materialConstantsAddress != 0 ? materialConstantsAddress :
        m_defaultMaterialConstants->GetGPUVirtualAddress());

    // The topology is the pass's own state: a command list split ahead of this pass (AIR's async compute) leaves it undefined.
    commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    commandList->DrawInstanced(3, 1, 0, 0);
}

void DeferredLightingPass::Shutdown()
{
    m_pipeline.Shutdown();
    m_basePipeline.Shutdown();
    m_defaultMaterialConstants.Reset();
}
