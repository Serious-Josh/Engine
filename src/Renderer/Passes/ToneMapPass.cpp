#include "ToneMapPass.h"

#include "Core/Log.h"
#include "Renderer/GBuffer.h"
#include "Renderer/RenderTarget.h"
#include "Renderer/Texture.h"
#include "Renderer/Shader/ShaderLibrary.h"

bool ToneMapPass::Initialize(
    ID3D12Device* device,
    ShaderLibrary& shaderLibrary)
{
    ShaderDescription vertexDescription{};
    vertexDescription.path = "ToneMap.hlsl";
    vertexDescription.entryPoint = "VSMain";
    vertexDescription.stage = ShaderStage::Vertex;

    Shader* vertexShader = shaderLibrary.Load(vertexDescription);

    if (!vertexShader)
    {
        Log::Error("Failed to load tone map vertex shader.");
        return false;
    }

    ShaderDescription pixelDescription{};

    pixelDescription.path = "ToneMap.hlsl";
    pixelDescription.entryPoint = "PSMain";
    pixelDescription.stage = ShaderStage::Pixel;

    Shader* pixelShader = shaderLibrary.Load(pixelDescription);

    if (!pixelShader)
    {
        Log::Error("Failed to load tone map pixel shader.");
        return false;
    }

    PipelineDescription pipelineDescription{};

    pipelineDescription.vertexShader = vertexShader;
    pipelineDescription.pixelShader = pixelShader;
    pipelineDescription.vertexLayout = nullptr;
    pipelineDescription.renderTargets.count = 1;

    pipelineDescription.renderTargets.formats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;

    pipelineDescription.rootParameters.push_back({RootParameterType::Constants, 0, 16, D3D12_SHADER_VISIBILITY_PIXEL});

    if (!m_pipeline.Initialize(device, pipelineDescription))
    {
        Log::Error("Failed to initialize tone map pipeline.");
        return false;
    }

    return true;
}

void ToneMapPass::Execute(

    ID3D12GraphicsCommandList* commandList,
    RenderTarget& sceneColor,
    D3D12_CPU_DESCRIPTOR_HANDLE outputRTV,
    Texture* debugTexture,
    ToneMapDebugView debugView,
    float nrdDenoisingRange,
    RenderTarget* debugRenderTarget,
    RenderTarget* selectionMask,
    const Vector3& outlineColor,
    unsigned int outlineThickness,
    unsigned int debugDepthIndex,
    ToneMapOperator toneMapOperator,
    unsigned int exposureStateIndex,
    GBuffer* psrGBuffer,
    bool psrReplacementRan)
{
    sceneColor.Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

    if (psrGBuffer)
    {
        psrGBuffer->GetSurface().Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        psrGBuffer->GetMaterial().Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        psrGBuffer->GetIdentity().Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }

    if (debugTexture)
    {
        debugTexture->Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }

    if (debugRenderTarget)
    {
        debugRenderTarget->Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }

    if (selectionMask)
    {
        selectionMask->Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }

    commandList->OMSetRenderTargets(1, &outputRTV, FALSE, nullptr);

    m_pipeline.Bind(commandList);

    struct ToneMapConstants
    {
        unsigned int sceneColorIndex;
        unsigned int exposureStateIndex;
        unsigned int debugTextureIndex;
        unsigned int debugView;
        float nrdDenoisingRange;

        unsigned int selectionMaskIndex;
        unsigned int outlineThickness;
        unsigned int debugDepthIndex;
        float outlineColor[3];
        unsigned int toneMapOperator;

        unsigned int psrSurfaceIndex;
        unsigned int psrMaterialIndex;
        unsigned int psrIdentityIndex;
        unsigned int psrReplacementRan;
    };

#ifdef NDEBUG
    if (debugView == ToneMapDebugView::ShadingNormalViewHorizon)
    {
        debugView = ToneMapDebugView::None;
    }
#endif

    ToneMapConstants constants{};
    constants.sceneColorIndex = sceneColor.GetSRVIndex();
    constants.exposureStateIndex = exposureStateIndex;
    constants.debugDepthIndex = debugDepthIndex;
    constants.debugTextureIndex =
        debugRenderTarget ? debugRenderTarget->GetSRVIndex() : (debugTexture ? debugTexture->GetDescriptorIndex() : 0);
    const bool lightingDebug =
        debugView == ToneMapDebugView::EnvironmentSpecularOnly || debugView == ToneMapDebugView::DirectLightingOnly ||
        debugView == ToneMapDebugView::HDRIDiffuseAmbientOnly ||
        debugView == ToneMapDebugView::HDRIDiffuseAmbientWithoutAO ||
        debugView == ToneMapDebugView::HDRIDiffuseAmbientDirectIntegral ||
        debugView == ToneMapDebugView::IrradianceCubemapMinusDirectIntegral ||
        debugView == ToneMapDebugView::HDRIIrradianceTangentFrameDifference ||
        debugView == ToneMapDebugView::HDRIDiffuseAmbientMultiOrientation ||
        debugView == ToneMapDebugView::MultiOrientationMinusSingleOrientation ||
        debugView == ToneMapDebugView::HDRIDirectIntegralMip0 ||
        debugView == ToneMapDebugView::HDRIDirectIntegralMip4 || debugView == ToneMapDebugView::HDRIDirectIntegralMip6 ||
        debugView == ToneMapDebugView::ShadingNormalViewHorizon ||
        debugView == ToneMapDebugView::PathTraceDenoiserScalar;
    const bool gBufferDebug = debugView == ToneMapDebugView::TriangleDensity || debugView == ToneMapDebugView::PsrReplacementMask ||
        debugView == ToneMapDebugView::PsrReflectedNormal || debugView == ToneMapDebugView::PsrReflectedAlbedo;
    constants.debugView = (gBufferDebug ? psrGBuffer != nullptr : (debugTexture || debugRenderTarget || lightingDebug)) ?
        static_cast<unsigned int>(debugView) : 0;

    if (gBufferDebug && psrGBuffer)
    {
        constants.psrSurfaceIndex = psrGBuffer->GetSurface().GetSRVIndex();
        constants.psrMaterialIndex = psrGBuffer->GetMaterial().GetSRVIndex();
        constants.psrIdentityIndex = psrGBuffer->GetIdentity().GetSRVIndex();
        constants.psrReplacementRan = psrReplacementRan ? 1u : 0u;
    }
    constants.nrdDenoisingRange = nrdDenoisingRange;
    constants.selectionMaskIndex = selectionMask ? selectionMask->GetSRVIndex() : 0;
    constants.outlineThickness = selectionMask ? outlineThickness : 0;
    constants.outlineColor[0] = outlineColor.x;

    constants.outlineColor[1] = outlineColor.y;
    constants.outlineColor[2] = outlineColor.z;

    constants.toneMapOperator = static_cast<unsigned int>(toneMapOperator);

    commandList->SetGraphicsRoot32BitConstants(0, 16, &constants, 0);

    // The topology is the pass's own state: a command list split ahead of this pass (AIR's async compute) leaves it undefined.
    commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    commandList->DrawInstanced(3, 1, 0, 0);
}

void ToneMapPass::Shutdown()
{
    m_pipeline.Shutdown();
}
