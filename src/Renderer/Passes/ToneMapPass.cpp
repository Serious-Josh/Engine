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
    // F-08: the FP16 display image of HDR output.
    pipelineDescription.renderTarget0Variant = DXGI_FORMAT_R16G16B16A16_FLOAT;

    pipelineDescription.rootParameters.push_back({RootParameterType::Constants, 0, 19, D3D12_SHADER_VISIBILITY_PIXEL});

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
    GBuffer* psrGBuffer)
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

    m_pipeline.Bind(commandList, false,
        m_displayOutput.hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM);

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

        unsigned int hdrOutput;
        float hdrPeak;
        float hdrInputScale;
        float hdrOutputScale;
    };
    static_assert(sizeof(ToneMapConstants) == 19 * sizeof(unsigned int), "ToneMap.hlsl's ToneMapConstants: 19 root constants");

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
    const bool lightingDebug = debugView == ToneMapDebugView::ShadingNormalViewHorizon ||
        debugView == ToneMapDebugView::PathTraceDenoiserScalar;
    const bool gBufferDebug = debugView == ToneMapDebugView::TriangleDensity;
    constants.debugView = (gBufferDebug ? psrGBuffer != nullptr : (debugTexture || debugRenderTarget || lightingDebug)) ?
        static_cast<unsigned int>(debugView) : 0;

    if (gBufferDebug && psrGBuffer)
    {
        constants.psrSurfaceIndex = psrGBuffer->GetSurface().GetSRVIndex();
        constants.psrMaterialIndex = psrGBuffer->GetMaterial().GetSRVIndex();
        constants.psrIdentityIndex = psrGBuffer->GetIdentity().GetSRVIndex();
    }
    constants.nrdDenoisingRange = nrdDenoisingRange;
    constants.selectionMaskIndex = selectionMask ? selectionMask->GetSRVIndex() : 0;
    constants.outlineThickness = selectionMask ? outlineThickness : 0;
    constants.outlineColor[0] = outlineColor.x;

    constants.outlineColor[1] = outlineColor.y;
    constants.outlineColor[2] = outlineColor.z;

    constants.toneMapOperator = static_cast<unsigned int>(toneMapOperator);

    // F-08 (H2/H3): GT7's HDR mode, the display's peak and paper white; frame-buffer 1.0 is 100 cd/m^2 as in GT7's sample.
    if (m_displayOutput.hdr)
    {
        constants.hdrOutput = 1;
        constants.hdrPeak = m_displayOutput.peakNits / 100.0f;
        constants.hdrInputScale = m_displayOutput.paperWhiteNits / 100.0f;
        constants.hdrOutputScale = 100.0f / m_displayOutput.uiWhiteNits;
    }

    commandList->SetGraphicsRoot32BitConstants(0, 19, &constants, 0);

    // The topology is the pass's own state: a command list split ahead of this pass (AIR's async compute) leaves it undefined.
    commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    commandList->DrawInstanced(3, 1, 0, 0);
}

void ToneMapPass::Shutdown()
{
    m_pipeline.Shutdown();
}
