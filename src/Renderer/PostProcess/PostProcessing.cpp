#include "Renderer/PostProcess/PostProcessing.h"

#include "Core/Log.h"
#include "Debug/MemoryRegistry.h"
#include "Renderer/MemoryBudget.h"
#include "Renderer/ResourceStateTransaction.h"
#include "Renderer/DepthBuffer.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/GpuTimestampProfiler.h"
#include "Renderer/ImageLoader.h"
#include "Renderer/PostProcess/ApertureDiffraction.h"
#include "Renderer/Shader/ShaderLibrary.h"
#include "Renderer/UploadBuffer.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <random>
#include <vector>

namespace
{
    constexpr float Pi = 3.14159265358979f;
    constexpr DXGI_FORMAT BloomFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
    constexpr D3D12_RESOURCE_STATES ShaderRead =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

    // The lens's point spread as bloom level weights (finest first): a sharp core and a long faint tail. `spread` scales the wide
    // levels (1: these weights). The tone map divides by their sum, so only their ratios matter.
    constexpr float BaseLevelWeights[8] = {0.35f, 0.22f, 0.14f, 0.09f, 0.07f, 0.05f, 0.04f, 0.04f};

    // The star covers +-20 degrees around the sun; its energy share at glare strength 1 (the light diffracted into the spikes outside
    // the Airy core of a clean lens). Tuned by eye (PP5 tunes the looks with Josh).
    constexpr float StarHalfAngle = 20.0f * Pi / 180.0f;
    constexpr float GlareFraction = 2.0e-3f;

    // Sun ghosts along the line from the sun through the image centre: position along it (1 = the sun, negative = the other side),
    // radius (fraction of the image height), tint, and share of the sun's light at ghost strength 1.
    struct GhostShape
    {
        float position;
        float radius;
        float tint[3];
        float share;
    };
    constexpr GhostShape Ghosts[PostProcessing::MaximumGhosts] = {
        {-0.35f, 0.045f, {0.9f, 0.6f, 0.3f}, 2.0e-5f},
        {-0.65f, 0.075f, {0.3f, 0.6f, 1.0f}, 3.0e-5f},
        {-0.95f, 0.030f, {0.5f, 1.0f, 0.6f}, 1.0e-5f},
        {-1.30f, 0.130f, {1.0f, 0.45f, 0.6f}, 4.0e-5f},
        {0.30f, 0.020f, {0.8f, 0.8f, 1.0f}, 0.6e-5f},
        {0.60f, 0.055f, {1.0f, 0.8f, 0.5f}, 1.5e-5f}};

    struct BloomConstants
    {
        std::uint32_t sourceIndex;
        std::uint32_t destinationIndex;
        std::uint32_t baseIndex;
        float baseWeight;
        float sourceTexel[2];
        float destinationTexel[2];
        std::uint32_t destinationSize[2];
        float coarseWeight;
        std::uint32_t exposureStateIndex;
    };
    static_assert(sizeof(BloomConstants) == 12 * 4, "PostBloom.hlsl's BloomConstants");

    struct SunVisibilityConstants
    {
        std::uint32_t depthIndex;
        std::uint32_t outputIndex;
        std::uint32_t skyFrameInfoIndex;
        std::uint32_t padding0;
        float sunUv[2];
        float discRadiusUv[2];
        float cameraPosition[3];
        std::uint32_t padding1;
    };
    static_assert(sizeof(SunVisibilityConstants) == 12 * 4, "PostSunVisibility.hlsl's SunVisibilityConstants");

    bool CreatePipeline(ID3D12Device* device, ShaderLibrary& library, const char* path, const char* entryPoint, ComputePipeline& target)
    {
        ShaderDescription shaderDescription{};
        shaderDescription.path = path;
        shaderDescription.entryPoint = entryPoint;
        shaderDescription.stage = ShaderStage::Compute;
        Shader* shader = library.Load(shaderDescription);

        if(!shader)
        {
            return false;
        }

        ComputePipelineDescription description{};
        description.computeShader = shader;
        description.rootParameters.push_back({RootParameterType::Constants, 0, 12, D3D12_SHADER_VISIBILITY_ALL});
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.ShaderRegister = 0;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        description.staticSamplers.push_back(sampler);
        return target.Initialize(device, description);
    }

    // Built-in lens dirt (a lens without a dirt texture): soft smudges and specks of dust, sRGB, 512 x 512.
    std::vector<std::uint8_t> ProceduralDirt(unsigned int size)
    {
        std::vector<float> value(std::size_t(size) * size, 0.04f);
        std::mt19937 random(0x5EEDu);
        std::uniform_real_distribution<float> unit(0.0f, 1.0f);
        const auto splat = [&](float cx, float cy, float radius, float strength)
        {
            const int x0 = (std::max)(0, int((cx - radius) * size));
            const int x1 = (std::min)(int(size) - 1, int((cx + radius) * size));
            const int y0 = (std::max)(0, int((cy - radius) * size));
            const int y1 = (std::min)(int(size) - 1, int((cy + radius) * size));

            for(int y = y0; y <= y1; ++y)
            {
                for(int x = x0; x <= x1; ++x)
                {
                    const float dx = (float(x) + 0.5f) / float(size) - cx;
                    const float dy = (float(y) + 0.5f) / float(size) - cy;
                    const float d = std::sqrt(dx * dx + dy * dy) / radius;

                    if(d < 1.0f)
                    {
                        value[std::size_t(y) * size + x] += strength * (1.0f - d * d) * (1.0f - d * d);
                    }
                }
            }
        };

        // Smudges (large, faint), then dust (small, brighter).
        for(int i = 0; i < 24; ++i)
        {
            splat(unit(random), unit(random), 0.08f + 0.15f * unit(random), 0.08f + 0.12f * unit(random));
        }

        for(int i = 0; i < 160; ++i)
        {
            splat(unit(random), unit(random), 0.004f + 0.012f * unit(random), 0.3f + 0.7f * unit(random));
        }

        std::vector<std::uint8_t> pixels(std::size_t(size) * size * 4);

        for(std::size_t i = 0; i < value.size(); ++i)
        {
            const std::uint8_t level = std::uint8_t((std::clamp)(value[i], 0.0f, 1.0f) * 255.0f + 0.5f);
            pixels[i * 4 + 0] = level;
            pixels[i * 4 + 1] = level;
            pixels[i * 4 + 2] = level;
            pixels[i * 4 + 3] = 255;
        }

        return pixels;
    }
}

void PostProcessing::BloomLevelWeights(std::uint32_t levelCount, float spread, float* weights)
{
    const float clamped = (std::max)(spread, 1.0e-3f);

    for(std::uint32_t level = 0; level < (std::min)(levelCount, MaximumBloomLevels); ++level)
    {
        weights[level] = BaseLevelWeights[level] * std::pow(clamped, float(level) / float(MaximumBloomLevels - 1));
    }
}

void PostProcessing::Initialize(ID3D12Device* device, ShaderLibrary& shaderLibrary, DescriptorHeap& rtvHeap, DescriptorHeap& resourceHeap)
{
    m_device = device;
    m_shaderLibrary = &shaderLibrary;
    m_rtvHeap = &rtvHeap;
    m_resourceHeap = &resourceHeap;
    m_motionBlur.Initialize(device, shaderLibrary, rtvHeap, resourceHeap);
    m_depthOfField.Initialize(device, shaderLibrary, rtvHeap, resourceHeap);
}

RenderTarget& PostProcessing::RecordDepthOfField(ID3D12GraphicsCommandList* commandList, unsigned int frameIndex,
    GpuTimestampProfiler& profiler, UploadBuffer& uploadBuffer, RenderTarget& color, DepthBuffer& depth, DepthOfField::Inputs inputs)
{
    if(!m_stages.depthOfField)
    {
        return color;
    }

    inputs.fNumber = m_frame.aperture;
    inputs.deltaSeconds = m_deltaSeconds;
    inputs.ringCount = m_frame.quality == ProjectPostQuality::High ? 4u : 3u;
    profiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::PostDepthOfField);
    RenderTarget* blurred = m_depthOfField.Record(commandList, uploadBuffer, color, depth, m_frame.lens, inputs);
    profiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::PostDepthOfField);
    return blurred ? *blurred : color;
}

RenderTarget& PostProcessing::RecordMotionBlur(ID3D12GraphicsCommandList* commandList, unsigned int frameIndex,
    GpuTimestampProfiler& profiler, UploadBuffer& uploadBuffer, RenderTarget& color, DepthBuffer& depth, MotionBlur::Inputs inputs)
{
    if(!m_stages.motionBlur)
    {
        return color;
    }

    inputs.shutterAngle = m_frame.lens.shutterAngle;
    inputs.trail = m_frame.lens.motionBlurStyle == MotionBlurStyle::Trail;
    inputs.sampleCount = m_frame.quality == ProjectPostQuality::High ? 24u : 16u;
    inputs.exclusions = m_frame.motionBlurExclusions;
    inputs.frameNumber = m_frameNumber;
    profiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::PostMotionBlur);
    RenderTarget* blurred = m_motionBlur.Record(commandList, uploadBuffer, color, depth, inputs);
    profiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::PostMotionBlur);
    return blurred ? *blurred : color;
}

void PostProcessing::ReleaseTargets()
{
    m_motionBlur.Release();
    m_depthOfField.Release();
    for(RenderTarget& level : m_levels)
    {
        level.Shutdown();
    }

    m_bloom.Shutdown();
    m_bloomLevelCount = 0;
    m_bloomWidth = 0;
    m_bloomHeight = 0;
    m_visibility.Shutdown();
    m_star.Shutdown();
    m_starBlades = 0;
    m_dirt.Shutdown();
    m_dirtSource.clear();
    m_dirtTried = false;
    ReleaseLut();
}

void PostProcessing::ReleaseLut()
{
    if(m_lutBake.valid())
    {
        m_lutBake.wait();
        m_lutBake = {};
    }

    if(m_lutSrv != 0xFFFFFFFFu && m_resourceHeap)
    {
        m_resourceHeap->Free(m_lutSrv);
    }

    m_lutSrv = 0xFFFFFFFFu;
    m_lut.Reset();
    m_lutTexels.clear();
    m_lutReady = false;
    m_lutUploadPending = false;
}

bool PostProcessing::EnsureLut(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer)
{
    // An upload recorded in a recording that was then discarded never reached the texture: upload the same texels again.
    if(m_lutReady && m_lutRecording != 0 && ResourceStateTransaction::IsDiscarded(m_lutRecording))
    {
        m_lutReady = false;
        m_lutUploadPending = !m_lutTexels.empty();
    }

    // The .cube, read again only when its file changes (an unreadable one is logged once; the grade runs without it).
    if(m_cubeFile != m_frame.gradeLutFile || !m_cubeLoaded)
    {
        m_cubeFile = m_frame.gradeLutFile;
        m_cubeLoaded = true;
        auto cube = std::make_shared<ColorGrading::CubeLut>();
        std::string error;

        if(!m_cubeFile.empty() && !ColorGrading::LoadCube(m_cubeFile, *cube, error))
        {
            Log::Warning("Post processing: the grade's LUT " + m_cubeFile.string() + " was not applied: " + error + ".");
            *cube = {};
        }

        m_cube = std::move(cube);
    }

    const LutKey wanted{m_frame.look.grade, m_frame.gradeLutFile, ColorSpace::Working()};

    // A finished bake becomes the texture's next contents.
    if(m_lutBake.valid() && m_lutBake.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
    {
        m_lutTexels = m_lutBake.get();
        m_lutKey = m_lutBakeKey;
        m_lutUploadPending = true;
    }

    // Bake what the frame wants when nothing is baking it (a grade changed during a bake is baked when that one lands).
    if(!m_lutBake.valid() && !(wanted == m_lutKey && (m_lutReady || m_lutUploadPending)))
    {
        m_lutBakeKey = wanted;
        const std::shared_ptr<const ColorGrading::CubeLut> cube = m_cube && m_cube->Valid() ? m_cube : nullptr;
        m_lutBake = std::async(std::launch::async, [grade = wanted.grade, cube]()
        {
            return ColorGrading::BakeLut(grade, cube.get());
        });
    }

    // false only when the LUT cannot be created; while the first bake runs the tone map grades nothing (m_lutReady).
    if(!m_lutUploadPending)
    {
        return true;
    }

    constexpr std::uint32_t N = ColorGrading::LutSize;
    constexpr DXGI_FORMAT Format = DXGI_FORMAT_R16G16B16A16_UNORM;

    if(!m_lut)
    {
        D3D12_HEAP_PROPERTIES properties{};
        properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC description{};
        description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        description.Width = N;
        description.Height = N;
        description.DepthOrArraySize = static_cast<UINT16>(N);
        description.MipLevels = 1;
        description.Format = Format;
        description.SampleDesc.Count = 1;
        description.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

        if(FAILED(m_device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &description, ShaderRead, nullptr,
            IID_PPV_ARGS(&m_lut))))
        {
            return false;
        }

        m_lut->SetName(L"Post color grading LUT");
        MemoryRegistry::TrackResource(m_lut, MemoryCategory::CoreRenderer);
        MemoryBudget::CountCommitted(m_lut.Get(), MemoryBudget::Category::RenderTargets);
        m_lutSrv = m_resourceHeap->Allocate();

        if(m_lutSrv == UINT32_MAX)
        {
            m_lutSrv = 0xFFFFFFFFu;
            m_lut.Reset();
            return false;
        }

        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = Format;
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Texture3D.MipLevels = 1;
        m_device->CreateShaderResourceView(m_lut.Get(), &view, m_resourceHeap->GetCPUHandle(m_lutSrv));
    }

    // Rows of N texels x 8 bytes padded to the copy pitch; N rows per slice, N slices.
    const std::size_t rowBytes = std::size_t(N) * 8;
    const std::size_t pitch = (rowBytes + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) / D3D12_TEXTURE_DATA_PITCH_ALIGNMENT *
        D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    std::vector<std::uint8_t> staged(pitch * N * N);

    for(std::size_t row = 0; row < std::size_t(N) * N; ++row)
    {
        std::memcpy(staged.data() + pitch * row, reinterpret_cast<const std::uint8_t*>(m_lutTexels.data()) + rowBytes * row, rowBytes);
    }

    UploadLocation location;

    if(uploadBuffer.Allocate(staged.data(), staged.size(), D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, location) == 0 || !location.resource)
    {
        // The upload heap is full this frame: try again next frame, keeping the previous LUT meanwhile.
        return true;
    }

    // Read by the previous frame's tone map until here; the barriers stay inside this recording.
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = m_lut.Get();
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = ShaderRead;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    commandList->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = location.resource;
    source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    source.PlacedFootprint.Offset = location.offset;
    source.PlacedFootprint.Footprint.Format = Format;
    source.PlacedFootprint.Footprint.Width = N;
    source.PlacedFootprint.Footprint.Height = N;
    source.PlacedFootprint.Footprint.Depth = N;
    source.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(pitch);
    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = m_lut.Get();
    destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    commandList->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    commandList->ResourceBarrier(1, &barrier);
    m_lutRecording = ResourceStateTransaction::RecordingFor(commandList);
    m_lutUploadPending = false;
    m_lutReady = true;
    return true;
}

void PostProcessing::Shutdown()
{
    ReleaseTargets();
    m_motionBlur.Shutdown();
    m_depthOfField.Shutdown();
    m_downsampleFirst.Shutdown();
    m_downsample.Shutdown();
    m_upsample.Shutdown();
    m_sunVisibility.Shutdown();
    m_pipelinesTried = false;
    m_pipelinesReady = false;
}

void PostProcessing::BeginFrame(const PostProcessFrame& frame, const PostProcessStages& stages, std::uint64_t frameNumber,
    float deltaSeconds)
{
    m_frame = frame;
    m_stages = stages;
    m_frameNumber = frameNumber;
    m_deltaSeconds = deltaSeconds;
    m_bloomRecorded = false;
    m_sunRecorded = false;

    // A failure keeps the scattering stages off for the session (logged once); the rest of the chain still runs.
    if(m_failed)
    {
        m_stages.bloom = m_stages.glare = m_stages.halation = m_stages.ghosts = m_stages.lensDirt = false;
    }

    if(m_lutFailed)
    {
        m_stages.grading = false;
    }
}

void PostProcessing::Fail(const std::string& message)
{
    if(!m_failed)
    {
        Log::Error("Post processing: " + message + " Bloom, glare, halation, ghosts and lens dirt are off for this session.");
    }

    m_failed = true;
    m_stages.bloom = m_stages.glare = m_stages.halation = m_stages.ghosts = m_stages.lensDirt = false;
}

bool PostProcessing::EnsurePipelines()
{
    if(!m_pipelinesTried)
    {
        m_pipelinesTried = true;
        m_pipelinesReady = m_device && m_shaderLibrary &&
            CreatePipeline(m_device, *m_shaderLibrary, "PostBloom.hlsl", "CSDownsampleFirst", m_downsampleFirst) &&
            CreatePipeline(m_device, *m_shaderLibrary, "PostBloom.hlsl", "CSDownsample", m_downsample) &&
            CreatePipeline(m_device, *m_shaderLibrary, "PostBloom.hlsl", "CSUpsample", m_upsample) &&
            CreatePipeline(m_device, *m_shaderLibrary, "PostSunVisibility.hlsl", "CSMain", m_sunVisibility);
    }

    return m_pipelinesReady;
}

bool PostProcessing::EnsureBloom(unsigned int width, unsigned int height)
{
    const unsigned int halfWidth = (std::max)(1u, (width + 1u) / 2u);
    const unsigned int halfHeight = (std::max)(1u, (height + 1u) / 2u);

    if(m_bloomLevelCount > 0 && m_bloomWidth == halfWidth && m_bloomHeight == halfHeight)
    {
        return true;
    }

    for(RenderTarget& level : m_levels)
    {
        level.Shutdown();
    }

    m_bloom.Shutdown();
    m_bloomLevelCount = 0;
    unsigned int levelWidth = halfWidth;
    unsigned int levelHeight = halfHeight;
    constexpr D3D12_RESOURCE_FLAGS Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    // Down to the last level at least 2 pixels on its short side (8 levels at most: 1/256 of the output).
    for(std::uint32_t level = 0; level < MaximumBloomLevels && (level == 0 || (std::min)(levelWidth, levelHeight) >= 2u); ++level)
    {
        if(!m_levels[level].Initialize(m_device, levelWidth, levelHeight, BloomFormat, *m_rtvHeap, *m_resourceHeap,
            {0.0f, 0.0f, 0.0f, 1.0f}, Flags) || !m_levels[level].CreateUAV(m_device))
        {
            return false;
        }

        ++m_bloomLevelCount;
        levelWidth = (std::max)(1u, (levelWidth + 1u) / 2u);
        levelHeight = (std::max)(1u, (levelHeight + 1u) / 2u);
    }

    if(m_bloomLevelCount < 2 || !m_bloom.Initialize(m_device, halfWidth, halfHeight, BloomFormat, *m_rtvHeap, *m_resourceHeap,
        {0.0f, 0.0f, 0.0f, 1.0f}, Flags) || !m_bloom.CreateUAV(m_device))
    {
        return false;
    }

    m_bloomWidth = halfWidth;
    m_bloomHeight = halfHeight;
    return true;
}

bool PostProcessing::UploadTexture(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer, RenderTarget& target,
    unsigned int width, unsigned int height, DXGI_FORMAT format, unsigned int bytesPerPixel, const void* pixels)
{
    if(target.GetWidth() != width || target.GetHeight() != height || target.GetFormat() != format)
    {
        target.Shutdown();

        if(!target.Initialize(m_device, width, height, format, *m_rtvHeap, *m_resourceHeap))
        {
            return false;
        }
    }

    // Rows padded to the copy pitch alignment.
    const std::size_t rowBytes = std::size_t(width) * bytesPerPixel;
    const std::size_t pitch = (rowBytes + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) / D3D12_TEXTURE_DATA_PITCH_ALIGNMENT *
        D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    std::vector<std::uint8_t> staged(pitch * height);

    for(unsigned int row = 0; row < height; ++row)
    {
        std::memcpy(staged.data() + pitch * row, static_cast<const std::uint8_t*>(pixels) + rowBytes * row, rowBytes);
    }

    UploadLocation location;

    if(uploadBuffer.Allocate(staged.data(), staged.size(), D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, location) == 0 || !location.resource)
    {
        return false;
    }

    target.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = location.resource;
    source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    source.PlacedFootprint.Offset = location.offset;
    source.PlacedFootprint.Footprint.Format = format;
    source.PlacedFootprint.Footprint.Width = width;
    source.PlacedFootprint.Footprint.Height = height;
    source.PlacedFootprint.Footprint.Depth = 1;
    source.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(pitch);
    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = target.GetResource();
    destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    destination.SubresourceIndex = 0;
    commandList->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    target.Transition(commandList, ShaderRead);
    return true;
}

bool PostProcessing::EnsureVisibility()
{
    if(m_visibility.GetResource())
    {
        return true;
    }

    return m_visibility.Initialize(m_device, 1, 1, DXGI_FORMAT_R32_FLOAT, *m_rtvHeap, *m_resourceHeap, {0.0f, 0.0f, 0.0f, 0.0f},
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) && m_visibility.CreateUAV(m_device);
}

bool PostProcessing::EnsureStar(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer)
{
    const CameraLens& lens = m_frame.lens;

    if(m_star.GetResource() && m_starBlades == lens.bladeCount && m_starRotation == lens.bladeRotation)
    {
        return true;
    }

    const std::vector<float> star = ApertureDiffraction::BuildStar(lens.bladeCount, lens.bladeRotation);

    if(!UploadTexture(commandList, uploadBuffer, m_star, ApertureDiffraction::Size, ApertureDiffraction::Size,
        DXGI_FORMAT_R32G32B32A32_FLOAT, 16, star.data()))
    {
        return false;
    }

    m_starBlades = lens.bladeCount;
    m_starRotation = lens.bladeRotation;
    return true;
}

bool PostProcessing::EnsureDirt(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer)
{
    if(m_dirtTried && m_dirtSource == m_frame.lensDirtFile)
    {
        return m_dirt.GetResource() != nullptr;
    }

    m_dirtTried = true;
    m_dirtSource = m_frame.lensDirtFile;
    ImageData image;

    // The lens's texture (sRGB, any size), else the built-in dirt.
    if(!m_dirtSource.empty() && ImageLoader::Load(m_dirtSource, image) && image.width > 0 && image.height > 0 &&
        image.pixels.size() >= std::size_t(image.width) * image.height * 4)
    {
        return UploadTexture(commandList, uploadBuffer, m_dirt, image.width, image.height, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 4,
            image.pixels.data());
    }

    if(!m_dirtSource.empty())
    {
        Log::Warning("Post processing: lens dirt texture " + m_dirtSource.string() + " could not be read; using the built-in dirt.");
    }

    constexpr unsigned int Size = 512;
    const std::vector<std::uint8_t> pixels = ProceduralDirt(Size);
    return UploadTexture(commandList, uploadBuffer, m_dirt, Size, Size, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 4, pixels.data());
}

void PostProcessing::RecordBloom(ID3D12GraphicsCommandList* commandList, RenderTarget& sceneColor, std::uint32_t exposureStateIndex)
{
    const auto dispatch = [&](const ComputePipeline& pipeline, const BloomConstants& constants)
    {
        pipeline.Bind(commandList);
        commandList->SetComputeRoot32BitConstants(0, 12, &constants, 0);
        commandList->Dispatch((constants.destinationSize[0] + 7u) / 8u, (constants.destinationSize[1] + 7u) / 8u, 1u);
    };
    const auto texel = [](const RenderTarget& target, float* out)
    {
        out[0] = 1.0f / float(target.GetWidth());
        out[1] = 1.0f / float(target.GetHeight());
    };

    // Down: the scene into level 0 (Karis), then each level into the next.
    sceneColor.Transition(commandList, ShaderRead);

    for(std::uint32_t level = 0; level < m_bloomLevelCount; ++level)
    {
        RenderTarget& source = level == 0 ? sceneColor : m_levels[level - 1];
        RenderTarget& destination = m_levels[level];
        source.Transition(commandList, ShaderRead);
        destination.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        BloomConstants constants{};
        constants.sourceIndex = source.GetSRVIndex();
        constants.destinationIndex = destination.GetUAVIndex();
        constants.exposureStateIndex = exposureStateIndex;
        texel(source, constants.sourceTexel);
        texel(destination, constants.destinationTexel);
        constants.destinationSize[0] = destination.GetWidth();
        constants.destinationSize[1] = destination.GetHeight();
        dispatch(level == 0 ? m_downsampleFirst : m_downsample, constants);
    }

    float weights[MaximumBloomLevels] = {};
    BloomLevelWeights(m_bloomLevelCount, m_frame.look.bloomSpread, weights);
    float sum = 0.0f;

    for(std::uint32_t level = 0; level < m_bloomLevelCount; ++level)
    {
        sum += weights[level];
    }

    m_bloomScale = sum > 0.0f ? 1.0f / sum : 1.0f;
    m_wideLevel = (std::min)(3u, m_bloomLevelCount - 1u);
    float wideSum = 0.0f;

    for(std::uint32_t level = m_wideLevel; level < m_bloomLevelCount; ++level)
    {
        wideSum += weights[level];
    }

    m_wideScale = wideSum > 0.0f ? 1.0f / wideSum : 1.0f;

    // Up: each level (coarsest but one first) becomes its own image times its weight plus the tent-filtered coarser accumulation;
    // level 0's result goes to the bloom target, so level 0 stays the tight image.
    for(std::int32_t level = std::int32_t(m_bloomLevelCount) - 2; level >= 0; --level)
    {
        RenderTarget& coarse = m_levels[std::size_t(level) + 1];
        RenderTarget& base = m_levels[std::size_t(level)];
        RenderTarget& destination = level == 0 ? m_bloom : base;
        coarse.Transition(commandList, ShaderRead);
        base.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        destination.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        BloomConstants constants{};
        constants.sourceIndex = coarse.GetSRVIndex();
        constants.destinationIndex = destination.GetUAVIndex();
        constants.baseIndex = base.GetUAVIndex();
        constants.baseWeight = weights[level];
        constants.coarseWeight = std::uint32_t(level) + 1u == m_bloomLevelCount - 1u ? weights[level + 1] : 1.0f;
        texel(coarse, constants.sourceTexel);
        texel(destination, constants.destinationTexel);
        constants.destinationSize[0] = destination.GetWidth();
        constants.destinationSize[1] = destination.GetHeight();
        dispatch(m_upsample, constants);
    }

    m_bloom.Transition(commandList, ShaderRead);
    m_levels[0].Transition(commandList, ShaderRead);
    m_levels[m_wideLevel].Transition(commandList, ShaderRead);
    m_bloomRecorded = true;
}

bool PostProcessing::PrepareSun(const Sun& sun, unsigned int width, unsigned int height)
{
    m_ghostCount = 0;
    const float irradiance = (std::max)({sun.irradiance.x, sun.irradiance.y, sun.irradiance.z});

    if(!(irradiance > 0.0f) || !std::isfinite(irradiance))
    {
        return false;
    }

    // The sun's direction projected (column vectors: clip = viewProjection * (camera + direction, 1); w > 0 in front).
    const Vector3 point = sun.cameraPosition + sun.directionToSun.Normalized() * 1000.0f;
    const Matrix4& m = sun.viewProjection;
    float clip[4];

    for(int row = 0; row < 4; ++row)
    {
        clip[row] = m.m[row][0] * point.x + m.m[row][1] * point.y + m.m[row][2] * point.z + m.m[row][3];
    }

    if(!(clip[3] > 0.0f))
    {
        return false;
    }

    const float ndcX = clip[0] / clip[3];
    const float ndcY = clip[1] / clip[3];

    // Beyond a quarter of the image outside the frame, the lens no longer catches the sun.
    if(std::abs(ndcX) > 1.5f || std::abs(ndcY) > 1.5f)
    {
        return false;
    }

    m_sunPixel[0] = (ndcX * 0.5f + 0.5f) * float(width);
    m_sunPixel[1] = (0.5f - ndcY * 0.5f) * float(height);

    // Radians per output pixel at the image centre, and the texel's and ghost's solid angles.
    const float pixelAngle = 2.0f * std::tan(sun.verticalFov * 0.5f) / float(height);
    const float texelAngle = 2.0f * StarHalfAngle / float(ApertureDiffraction::Size);
    m_starTexelsPerPixel = pixelAngle / texelAngle;
    m_glareRadiance = sun.irradiance * (GlareFraction * m_frame.look.glareStrength / (texelAngle * texelAngle));

    if(m_stages.ghosts)
    {
        const float centre[2] = {float(width) * 0.5f, float(height) * 0.5f};

        for(std::uint32_t ghost = 0; ghost < MaximumGhosts; ++ghost)
        {
            const GhostShape& shape = Ghosts[ghost];
            const float radiusPixels = shape.radius * float(height);
            const float radiusAngle = radiusPixels * pixelAngle;
            const float solidAngle = Pi * radiusAngle * radiusAngle;
            const float scale = shape.share * m_frame.look.ghostStrength / solidAngle;
            m_ghostShape[ghost][0] = centre[0] + (m_sunPixel[0] - centre[0]) * shape.position;
            m_ghostShape[ghost][1] = centre[1] + (m_sunPixel[1] - centre[1]) * shape.position;
            m_ghostShape[ghost][2] = radiusPixels;
            m_ghostShape[ghost][3] = 0.0f;
            m_ghostRadiance[ghost][0] = sun.irradiance.x * shape.tint[0] * scale;
            m_ghostRadiance[ghost][1] = sun.irradiance.y * shape.tint[1] * scale;
            m_ghostRadiance[ghost][2] = sun.irradiance.z * shape.tint[2] * scale;
            m_ghostRadiance[ghost][3] = 0.0f;
        }

        m_ghostCount = MaximumGhosts;
    }

    return true;
}

void PostProcessing::RecordSunVisibility(ID3D12GraphicsCommandList* commandList, DepthBuffer& depth, const Sun& sun)
{
    depth.Transition(commandList, ShaderRead);
    m_visibility.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    SunVisibilityConstants constants{};
    constants.depthIndex = depth.GetSRVIndex();
    constants.outputIndex = m_visibility.GetUAVIndex();
    constants.skyFrameInfoIndex = sun.skyFrameInfoIndex;
    constants.sunUv[0] = m_sunPixel[0] / float(m_outputWidth);
    constants.sunUv[1] = m_sunPixel[1] / float(m_outputHeight);
    const float pixelAngle = 2.0f * std::tan(sun.verticalFov * 0.5f) / float(m_outputHeight);
    // At least a pixel and a half, so a sun smaller than a pixel still tests its neighbourhood.
    const float radiusPixels = (std::max)(sun.angularRadius / pixelAngle, 1.5f);
    constants.discRadiusUv[0] = radiusPixels / float(m_outputWidth);
    constants.discRadiusUv[1] = radiusPixels / float(m_outputHeight);
    constants.cameraPosition[0] = sun.cameraPosition.x;
    constants.cameraPosition[1] = sun.cameraPosition.y;
    constants.cameraPosition[2] = sun.cameraPosition.z;
    m_sunVisibility.Bind(commandList);
    commandList->SetComputeRoot32BitConstants(0, 12, &constants, 0);
    commandList->Dispatch(1, 1, 1);
    m_visibility.Transition(commandList, ShaderRead);
    m_sunRecorded = true;
}

void PostProcessing::RecordScattering(ID3D12GraphicsCommandList* commandList, unsigned int frameIndex, GpuTimestampProfiler& profiler,
    UploadBuffer& uploadBuffer, RenderTarget& sceneColor, DepthBuffer& depth, const Sun& sun)
{
    if(!m_stages.ToneMapExtras())
    {
        return;
    }

    m_outputWidth = sceneColor.GetWidth();
    m_outputHeight = sceneColor.GetHeight();
    m_verticalFov = sun.verticalFov;

    if(m_stages.grading)
    {
        profiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::PostColorGradingLut);

        if(!EnsureLut(commandList, uploadBuffer))
        {
            if(!m_lutFailed)
            {
                Log::Error("Post processing: the color grading LUT could not be created; grading is off for this session.");
            }

            m_lutFailed = true;
            m_stages.grading = false;
        }

        profiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::PostColorGradingLut);
    }

    if(!m_stages.Scattering() && !m_stages.lensDirt)
    {
        return;
    }

    if(!EnsurePipelines())
    {
        Fail("its pipelines could not be created.");
        return;
    }

    profiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::PostBloom);
    // Halation and lens dirt read the bloom chain's levels, so they run it even with the bloom itself off.
    const bool chain = m_stages.bloom || m_stages.halation || m_stages.lensDirt;

    if(chain)
    {
        if(!EnsureBloom(m_outputWidth, m_outputHeight))
        {
            profiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::PostBloom);
            Fail("its bloom targets could not be created.");
            return;
        }

        RecordBloom(commandList, sceneColor, sun.exposureStateIndex);
    }

    if(m_stages.lensDirt && !EnsureDirt(commandList, uploadBuffer))
    {
        m_stages.lensDirt = false;
    }

    if(m_stages.glare || m_stages.ghosts)
    {
        if(!EnsureVisibility() || (m_stages.glare && !EnsureStar(commandList, uploadBuffer)))
        {
            profiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::PostBloom);
            Fail("its sun glare resources could not be created.");
            return;
        }

        if(PrepareSun(sun, m_outputWidth, m_outputHeight))
        {
            RecordSunVisibility(commandList, depth, sun);
        }
    }

    profiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::PostBloom);
}

D3D12_GPU_VIRTUAL_ADDRESS PostProcessing::UploadToneMapConstants(UploadBuffer& uploadBuffer) const
{
    ToneMapConstants constants{};
    std::uint32_t flags = 0;

    if(m_bloomRecorded)
    {
        constants.bloomIndex = m_bloom.GetSRVIndex();
        constants.tightIndex = m_levels[0].GetSRVIndex();
        constants.wideIndex = m_levels[m_wideLevel].GetSRVIndex();
        constants.bloomScale = m_bloomScale;
        constants.wideScale = m_wideScale;

        if(m_stages.bloom)
        {
            flags |= FlagBloom;
            constants.bloomStrength = m_frame.look.bloomStrength;
        }

        if(m_stages.halation)
        {
            flags |= FlagHalation;
            constants.halationAmount = m_frame.look.halationAmount;

            for(int c = 0; c < 3; ++c)
            {
                constants.halationTint[c] = m_frame.look.halationTint[std::size_t(c)];
            }
        }

        if(m_stages.lensDirt && m_dirt.GetResource())
        {
            flags |= FlagLensDirt;
            constants.dirtIndex = m_dirt.GetSRVIndex();
            // The dirt scatters a small share of the wide bloom's light (intensity 1: 5% where the dirt is white).
            constants.dirtIntensity = 0.05f * m_frame.lens.lensDirtIntensity;
        }
    }

    if(m_sunRecorded)
    {
        constants.visibilityIndex = m_visibility.GetSRVIndex();
        constants.sunPixel[0] = m_sunPixel[0];
        constants.sunPixel[1] = m_sunPixel[1];

        if(m_stages.glare && m_star.GetResource())
        {
            flags |= FlagGlare;
            constants.starIndex = m_star.GetSRVIndex();
            constants.starTexelsPerPixel = m_starTexelsPerPixel;
            constants.glareRadiance[0] = m_glareRadiance.x;
            constants.glareRadiance[1] = m_glareRadiance.y;
            constants.glareRadiance[2] = m_glareRadiance.z;
        }

        if(m_stages.ghosts && m_ghostCount > 0)
        {
            flags |= FlagGhosts;
            constants.ghostCount = m_ghostCount;
            std::memcpy(constants.ghostShape, m_ghostShape, sizeof(m_ghostShape));
            std::memcpy(constants.ghostRadiance, m_ghostRadiance, sizeof(m_ghostRadiance));
        }
    }

    // PP2: the tone map's lens, sensor and grade.
    const CameraLens& lens = m_frame.lens;

    if(m_stages.grading && m_lutReady)
    {
        flags |= FlagGrading;
        constants.lutIndex = m_lutSrv;
    }

    if(m_stages.chromaticAberration)
    {
        flags |= FlagChromaticAberration;
        constants.chromaticAberration = lens.chromaticAberrationAmount;
    }

    if(m_stages.vignette)
    {
        flags |= FlagVignette;
        constants.vignetteAmount = lens.vignetteAmount;
    }

    if(m_stages.grain)
    {
        flags |= FlagGrain;
        // ISO link: grain grows with the square root of the gain (ISO 100: as set, ISO 1600: four times).
        constants.grainAmount = lens.grainAmount * (lens.grainIsoLink ? std::sqrt((std::max)(m_frame.iso, 1.0f) / 100.0f) : 1.0f);
        constants.grainSize = (std::max)(lens.grainSize, 0.25f);
        constants.frameIndex = static_cast<std::uint32_t>(m_frameNumber);
    }

    const float aspect = m_outputHeight > 0 ? float(m_outputWidth) / float(m_outputHeight) : 1.0f;
    constants.aspect = aspect;
    constants.tanHalfFov[1] = std::tan(m_verticalFov * 0.5f);
    constants.tanHalfFov[0] = constants.tanHalfFov[1] * aspect;

    if(m_stages.distortion)
    {
        flags |= FlagDistortion;
        // Barrel (positive) or pincushion: r' = r (1 + k r^2) with r = 1 at the corners; barrel is scaled by 1 / (1 + k) so the
        // corners stay inside the rendered frame (k = 0.05 loses ~5% of the view at the corners).
        constants.distortion = lens.distortionAmount;
        constants.distortionFit = 1.0f / (std::max)(1.0f + lens.distortionAmount, 1.0f);
    }

    if(flags == 0)
    {
        return 0;
    }

    constants.flags = flags;
    constants.outputSize[0] = float(m_outputWidth);
    constants.outputSize[1] = float(m_outputHeight);
    return uploadBuffer.Allocate(&constants, sizeof(constants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
}
