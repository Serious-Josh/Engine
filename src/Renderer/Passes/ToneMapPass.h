#pragma once

#include "Math/Vector3.h"

#include "Renderer/Pipeline.h"

#include <d3d12.h>

class GBuffer;
class ShaderLibrary;
class RenderTarget;
class Texture;

// Renderer diagnostic views; values match ToneMap.hlsl.
enum class ToneMapDebugView : unsigned int
{
    None,
    SpecularTrackingDistance,
    NrdViewZ,
    NrdNormal,
    NrdRoughness,
    NrdMotion,
    NrdSpecularRadiance,
    NrdHitDistance,
    NrdResolvedReflection,
    GBufferMotion,
    SelectionMask,
    GIRaw,
    GIHitDistance,
    GIDenoised,
    AORaw = 14,
    AOTemporal = 15,
    AOFiltered = 16,
    GBufferWorldNormal = 17,
    GBufferAlbedo = 18,
    // 19-31: the deferred composite's HDRI studies and the signed GI reconstruction, deleted with Ray Tracing mode L7.
    ShadingNormalViewHorizon = 32,
    // RTXPT D.3B.0: path-trace denoiser scalar views, display-encoded in scene color (selected by the renderer).
    PathTraceDenoiserScalar = 33,
    // Visible triangles per pixel, from the G-buffer's identities (selected by the renderer; ToneMapPass's psrGBuffer).
    TriangleDensity = 37
};

// Final display tone mapper; values match ToneMap.hlsl. Existing is Engine's AgX; GT7 is Polyphony Digital's GT7 operator.
enum class ToneMapOperator : unsigned int
{
    Existing,
    GT7
};

// F-08 HDR display output: what the tone mapper writes. SDR (the default) is the image as before, into R8G8B8A8_UNORM. HDR runs
// GT7 in its HDR mode and writes extended sRGB relative to UI white into the FP16 display image.
struct ToneMapDisplayOutput
{
    bool hdr = false;
    float peakNits = 1000.0f;
    float paperWhiteNits = 203.0f;
    float uiWhiteNits = 203.0f;
    // CS11: soft gamut compression into the display's gamut (HdrOutputMath::ResolveDisplayGamut), Rec.2020 -> display RGB.
    bool gamutCompression = false;
    float targetFromRec2020[3][3] = {{1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 1.0f}};
};

class ToneMapPass
{
    public:
    // exposureStateIndex for an image without a camera (the Editor's material and mesh previews): no exposure state is
    // read and the image stays at the reference exposure. Descriptor 0 is not an exposure state.
    static constexpr unsigned int NoCameraExposure = 0xFFFFFFFFu;

    bool Initialize(
      ID3D12Device* device,
      ShaderLibrary& shaderLibrary);
    void Execute(ID3D12GraphicsCommandList* commandList, RenderTarget& sceneColor,
                 D3D12_CPU_DESCRIPTOR_HANDLE outputRTV, Texture* debugTexture = nullptr,
                 ToneMapDebugView debugView = ToneMapDebugView::None, float nrdDenoisingRange = 0.0f,
                 RenderTarget* debugRenderTarget = nullptr, RenderTarget* selectionMask = nullptr,
                 const Vector3& outlineColor = Vector3{1.0f, 0.604f, 0.0f}, unsigned int outlineThickness = 2,
                 unsigned int debugDepthIndex = 0, ToneMapOperator toneMapOperator = ToneMapOperator::Existing,
                 unsigned int exposureStateIndex = 0, GBuffer* psrGBuffer = nullptr,
                 D3D12_GPU_VIRTUAL_ADDRESS postConstants = 0);
    void Shutdown();

    // F-08: applies to every later Execute (the Editor's material previews never set it: they stay SDR).
    void SetDisplayOutput(const ToneMapDisplayOutput& output) { m_displayOutput = output; }
    const ToneMapDisplayOutput& GetDisplayOutput() const noexcept { return m_displayOutput; }

    private:
    // Post processing (build/postfx): ToneMapPost.hlsl's pipeline, created at the first frame with post constants (root CBV b1).
    bool EnsurePostPipeline();

    Pipeline m_pipeline;
    Pipeline m_postPipeline;
    ID3D12Device* m_device = nullptr;
    ShaderLibrary* m_shaderLibrary = nullptr;
    bool m_postPipelineTried = false;
    ToneMapDisplayOutput m_displayOutput;
};
