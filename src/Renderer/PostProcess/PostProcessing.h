#pragma once

#include "Math/Matrix4.h"
#include "Math/Vector3.h"
#include "Renderer/ComputePipeline.h"
#include "Renderer/PostProcess/DepthOfField.h"
#include "Renderer/PostProcess/MotionBlur.h"
#include "Renderer/PostProcess/ColorGrading.h"
#include "Renderer/PostProcess/PostProcessFrame.h"
#include "Renderer/RenderTarget.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <future>
#include <memory>
#include <string>
#include <vector>

class DepthBuffer;
class DescriptorHeap;
class GpuTimestampProfiler;
class ShaderLibrary;
class UploadBuffer;

// Post processing (build/postfx/Post_Processing_Design.md): the renderer's post chain at the output extent, after reconstruction
// (design §4):
//   RR/SR -> fog composites -> transparents (after upscaling)
//     -> depth of field -> motion blur            (before the exposure meter)
//     -> auto exposure metering (unchanged)
//     -> bloom + sun visibility                    (RecordScattering)
//     -> tone map (ToneMapPost.hlsl when any tone-map stage is on: bloom mix, halation, lens dirt, sun glare and ghosts, ...)
// With every effect off (the default) nothing here records, allocates or binds anything: the frame is exactly the frame without
// post processing (the tone map uses its original pipeline). Targets are created at the first frame that needs them and kept until
// the next resize (ReleaseTargets, GPU idle) or shutdown; pipelines are created at first use and rebuilt by PipelineRegistry on a
// working color space switch.
class PostProcessing
{
public:
    // ToneMapPost.hlsl's PostToneMapConstants (PostToneMap.hlsli), a root constant buffer at b1 of the tone map's post pipeline.
    static constexpr std::uint32_t MaximumGhosts = 6;
    static constexpr std::uint32_t MaximumBloomLevels = 8;
    static constexpr std::uint32_t FlagBloom = 0x1u;
    static constexpr std::uint32_t FlagHalation = 0x2u;
    static constexpr std::uint32_t FlagLensDirt = 0x4u;
    static constexpr std::uint32_t FlagGlare = 0x8u;
    static constexpr std::uint32_t FlagGhosts = 0x10u;
    static constexpr std::uint32_t FlagGrading = 0x20u;
    static constexpr std::uint32_t FlagChromaticAberration = 0x40u;
    static constexpr std::uint32_t FlagVignette = 0x80u;
    static constexpr std::uint32_t FlagGrain = 0x100u;
    static constexpr std::uint32_t FlagDistortion = 0x200u;

    struct ToneMapConstants
    {
        std::uint32_t flags = 0;
        std::uint32_t bloomIndex = 0;
        std::uint32_t tightIndex = 0;
        std::uint32_t wideIndex = 0;

        float bloomStrength = 0.0f;
        float bloomScale = 1.0f;
        float halationAmount = 0.0f;
        float wideScale = 1.0f;

        float halationTint[3] = {};
        float dirtIntensity = 0.0f;

        std::uint32_t dirtIndex = 0;
        std::uint32_t starIndex = 0;
        std::uint32_t visibilityIndex = 0xFFFFFFFFu;
        std::uint32_t ghostCount = 0;

        float sunPixel[2] = {};
        float outputSize[2] = {};

        float glareRadiance[3] = {};
        float starTexelsPerPixel = 1.0f;

        float ghostShape[MaximumGhosts][4] = {};
        float ghostRadiance[MaximumGhosts][4] = {};

        // PP2: the grading LUT (Texture3D, 0xFFFFFFFF: none), lateral chromatic aberration, vignette, grain, distortion.
        std::uint32_t lutIndex = 0xFFFFFFFFu;
        float chromaticAberration = 0.0f;
        float vignetteAmount = 0.0f;
        float grainAmount = 0.0f;

        float tanHalfFov[2] = {};
        float grainSize = 1.0f;
        std::uint32_t frameIndex = 0;

        float distortion = 0.0f;
        float distortionFit = 1.0f;
        float aspect = 1.0f;
        float padding = 0.0f;
    };
    static_assert(sizeof(ToneMapConstants) == 24 * 4 + 2 * MaximumGhosts * 16 + 12 * 4, "PostToneMap.hlsli's PostToneMapConstants");

    // The sun as the frame sees it (for the glare's star and ghosts).
    struct Sun
    {
        // Toward the sun, its irradiance at the camera (render units, through the atmosphere) and its disc's angular radius.
        Vector3 directionToSun{0.0f, 1.0f, 0.0f};
        Vector3 irradiance{0.0f, 0.0f, 0.0f};
        float angularRadius = 0.0f;
        // The unjittered camera.
        Matrix4 viewProjection = Matrix4::Identity();
        Vector3 cameraPosition{0.0f, 0.0f, 0.0f};
        float verticalFov = 1.0f;
        // The physical sky's frame information (its cloud shadow dims the glare), 0xFFFFFFFF without one.
        std::uint32_t skyFrameInfoIndex = 0xFFFFFFFFu;
        // The camera exposure's state (the bloom's Karis weights), 0xFFFFFFFF: none.
        std::uint32_t exposureStateIndex = 0xFFFFFFFFu;
    };

    void Initialize(ID3D12Device* device, ShaderLibrary& shaderLibrary, DescriptorHeap& rtvHeap, DescriptorHeap& resourceHeap);
    // Releases every target and texture (the GPU must be idle); pipelines stay.
    void ReleaseTargets();
    void Shutdown();

    // The frame's settings and the stages that run (after the renderer's own conditions). Called once per frame before recording.
    void BeginFrame(const PostProcessFrame& frame, const PostProcessStages& stages, std::uint64_t frameNumber, float deltaSeconds);

    const PostProcessFrame& Frame() const noexcept
    {
        return m_frame;
    }

    const PostProcessStages& Stages() const noexcept
    {
        return m_stages;
    }

    // PP4, before motion blur and the exposure meter: the depth of field of `color` (GPU region "Post depth of field"). Returns
    // the image the rest of the frame reads (the blurred one, or `color` when the stage is off or cannot run).
    RenderTarget& RecordDepthOfField(ID3D12GraphicsCommandList* commandList, unsigned int frameIndex, GpuTimestampProfiler& profiler,
        UploadBuffer& uploadBuffer, RenderTarget& color, DepthBuffer& depth, DepthOfField::Inputs inputs);

    // PP3, before the exposure meter (after depth of field): per-object motion blur of `color` (GPU region "Post motion blur").
    // Returns the image the rest of the frame reads (the blurred one, or `color` when the stage is off or cannot run).
    RenderTarget& RecordMotionBlur(ID3D12GraphicsCommandList* commandList, unsigned int frameIndex, GpuTimestampProfiler& profiler,
        UploadBuffer& uploadBuffer, RenderTarget& color, DepthBuffer& depth, MotionBlur::Inputs inputs);

    // After the exposure meter, for a frame with a tone-map stage on: the grading LUT (baked again when the grade, its .cube or the
    // working color space changes), the bloom chain from `sceneColor`, and the sun's visibility from `depth`, as this frame's
    // stages ask. A failure (logged once) turns the failing stages off; the tone map then runs without them.
    void RecordScattering(ID3D12GraphicsCommandList* commandList, unsigned int frameIndex, GpuTimestampProfiler& profiler,
        UploadBuffer& uploadBuffer, RenderTarget& sceneColor, DepthBuffer& depth, const Sun& sun);

    // The tone map's post constants for this frame (uploaded), or 0 when no tone-map stage runs (the original pipeline is used).
    D3D12_GPU_VIRTUAL_ADDRESS UploadToneMapConstants(UploadBuffer& uploadBuffer) const;

    // The bloom's level weights (finest first) for `levelCount` levels and the look's spread: the lens's point spread (a sharp core
    // and a long faint tail), the wider levels scaled by spread^(level / 7). The tone map divides by their sum.
    static void BloomLevelWeights(std::uint32_t levelCount, float spread, float* weights);

    // Diagnostics: the bloom's level count and size at the last frame that recorded it, and how many targets are held.
    std::uint32_t GetBloomLevelCount() const noexcept
    {
        return m_bloomLevelCount;
    }

private:
    bool EnsureBloom(unsigned int width, unsigned int height);
    bool EnsurePipelines();
    bool EnsureVisibility();
    bool EnsureStar(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer);
    bool EnsureDirt(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer);
    void RecordBloom(ID3D12GraphicsCommandList* commandList, RenderTarget& sceneColor, std::uint32_t exposureStateIndex);
    bool PrepareSun(const Sun& sun, unsigned int width, unsigned int height);
    // PP2: the grading LUT for this frame's grade, baked on a worker and uploaded when ready (false: it cannot be created).
    bool EnsureLut(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer);
    void ReleaseLut();
    void RecordSunVisibility(ID3D12GraphicsCommandList* commandList, DepthBuffer& depth, const Sun& sun);
    void Fail(const std::string& message);

    // Every post resource is a RenderTarget (R.1 transactional states): an upload copies into one created at the data's size.
    bool UploadTexture(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer, RenderTarget& target, unsigned int width,
        unsigned int height, DXGI_FORMAT format, unsigned int bytesPerPixel, const void* pixels);

    ID3D12Device* m_device = nullptr;
    ShaderLibrary* m_shaderLibrary = nullptr;
    DescriptorHeap* m_rtvHeap = nullptr;
    DescriptorHeap* m_resourceHeap = nullptr;

    PostProcessFrame m_frame;
    MotionBlur m_motionBlur;
    DepthOfField m_depthOfField;
    PostProcessStages m_stages;
    std::uint64_t m_frameNumber = 0;
    float m_deltaSeconds = 0.0f;

    ComputePipeline m_downsampleFirst;
    ComputePipeline m_downsample;
    ComputePipeline m_upsample;
    ComputePipeline m_sunVisibility;
    bool m_pipelinesTried = false;
    bool m_pipelinesReady = false;
    bool m_failed = false;

    // The bloom chain at half the output extent and down (levels[0] is the tight image halation reads), and the accumulated bloom.
    std::array<RenderTarget, MaximumBloomLevels> m_levels;
    RenderTarget m_bloom;
    std::uint32_t m_bloomLevelCount = 0;
    unsigned int m_bloomWidth = 0;
    unsigned int m_bloomHeight = 0;
    float m_bloomScale = 1.0f;
    float m_wideScale = 1.0f;
    std::uint32_t m_wideLevel = 0;
    bool m_bloomRecorded = false;

    // The sun: visibility (1 x 1 R32_FLOAT), the diffraction star (rebuilt when the blades change) and its frame values.
    RenderTarget m_visibility;
    RenderTarget m_star;
    std::uint32_t m_starBlades = 0;
    float m_starRotation = 0.0f;
    // Lens dirt: the lens's texture file, or the built-in procedural dirt (an empty path).
    RenderTarget m_dirt;
    std::filesystem::path m_dirtSource;
    bool m_dirtTried = false;
    bool m_sunRecorded = false;
    float m_sunPixel[2] = {};
    float m_starTexelsPerPixel = 1.0f;
    Vector3 m_glareRadiance{0.0f, 0.0f, 0.0f};
    std::uint32_t m_ghostCount = 0;
    float m_ghostShape[MaximumGhosts][4] = {};
    float m_ghostRadiance[MaximumGhosts][4] = {};
    unsigned int m_outputWidth = 0;
    unsigned int m_outputHeight = 0;
    float m_verticalFov = 1.0f;

    // PP2: the grading LUT (65^3 RGBA16 UNORM, shaper-encoded). A bake (tens of ms) runs on a worker thread; until it lands the tone
    // map keeps the previous LUT (or grades nothing for the first frames), so dragging a grade slider never stalls a frame.
    struct LutKey
    {
        PostGrade grade;
        std::filesystem::path cubeFile;
        WorkingColorSpace space = WorkingColorSpace::Rec709;
        bool operator==(const LutKey&) const = default;
    };
    Microsoft::WRL::ComPtr<ID3D12Resource> m_lut;
    std::uint32_t m_lutSrv = 0xFFFFFFFFu;
    // What the texture holds (valid while m_lutReady) and its texels, kept to upload again if the uploading recording is discarded.
    LutKey m_lutKey;
    std::vector<std::uint16_t> m_lutTexels;
    std::uint64_t m_lutRecording = 0;
    bool m_lutReady = false;
    bool m_lutFailed = false;
    // The bake in flight and what it bakes.
    std::future<std::vector<std::uint16_t>> m_lutBake;
    LutKey m_lutBakeKey;
    bool m_lutUploadPending = false;
    std::filesystem::path m_cubeFile;
    bool m_cubeLoaded = false;
    std::shared_ptr<const ColorGrading::CubeLut> m_cube;
};
