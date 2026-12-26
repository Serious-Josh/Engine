#include "Renderer/Matter/MatterSystem.h"

#include "Core/Log.h"
#include "Debug/MemoryRegistry.h"
#include "Renderer/ColorSpace.h"
#include "Renderer/DepthBuffer.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/MemoryBudget.h"
#include "Renderer/Passes/ForwardTransparencyPass.h"
#include "Renderer/Passes/MistLightingModel.h"
#include "Renderer/RenderTarget.h"
#include "Renderer/SceneDepth.h"
#include "Renderer/Texture.h"
#include "Renderer/Shader/ShaderLibrary.h"
#include "Renderer/UploadBuffer.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string_view>

namespace
{
constexpr std::uint32_t Threads = MatterGpu::ThreadsPerGroup;

void UnorderedAccessBarrier(ID3D12GraphicsCommandList* list)
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    list->ResourceBarrier(1, &barrier);
}

// The pool's root signature (every compute kernel): b0 the globals, t0 the volumes, t1 the substances, t2 the spawns (MP1
// CSMatterRayCollide: the TLAS), b1 four root constants, t3 the emitter table (MP3); s0 linear clamp.
ComputePipelineDescription ComputeDescription(const Shader* shader)
{
    ComputePipelineDescription description;
    description.computeShader = shader;
    description.rootParameters.push_back({RootParameterType::ConstantBuffer, 0, 0, D3D12_SHADER_VISIBILITY_ALL});
    description.rootParameters.push_back({RootParameterType::ShaderResource, 0, 0, D3D12_SHADER_VISIBILITY_ALL});
    description.rootParameters.push_back({RootParameterType::ShaderResource, 1, 0, D3D12_SHADER_VISIBILITY_ALL});
    description.rootParameters.push_back({RootParameterType::ShaderResource, 2, 0, D3D12_SHADER_VISIBILITY_ALL});
    description.rootParameters.push_back({RootParameterType::Constants, 1, 4, D3D12_SHADER_VISIBILITY_ALL});
    description.rootParameters.push_back({RootParameterType::ShaderResource, 3, 0, D3D12_SHADER_VISIBILITY_ALL});
    description.staticSamplers.push_back(PsrDenoiseMirrorSampler(0));
    description.persistentCache = true;
    return description;
}

// MP2 CSMatterTileLights: the pool's root signature plus the forward pass's constants (b4: its tile lists and Light table).
ComputePipelineDescription TileLightsDescription(const Shader* shader)
{
    ComputePipelineDescription description = ComputeDescription(shader);
    description.rootParameters.push_back({RootParameterType::ConstantBuffer, 4, 0, D3D12_SHADER_VISIBILITY_ALL});
    return description;
}

// Camera-relative row-major 3 x 4 rows of a matrix (the translation made relative to `camera`).
void StoreRows(float (&rows)[3][4], const Matrix4& matrix)
{
    for(int row = 0; row < 3; ++row)
    {
        for(int column = 0; column < 4; ++column)
        {
            rows[row][column] = matrix.m[row][column];
        }
    }
}

std::uint64_t ByteSize(std::uint32_t count, std::uint32_t stride)
{
    return static_cast<std::uint64_t>(count) * stride;
}

// MP5: a frame's slot of the event readback: the ember header, then the impact audio buffer.
constexpr std::uint32_t EventReadbackBytes = MatterGpu::Ember::HeaderBytes + MatterGpu::Audio::ReadbackBytes;
// MP5: audio frames kept for Engine (it takes them every frame; more only pile up while nobody does).
constexpr std::size_t AudioFramesKept = 4;

// MP6: an IEEE half (the particle buffers' packed velocity) as a float.
float HalfToFloat(std::uint16_t bits)
{
    const std::uint32_t sign = std::uint32_t(bits & 0x8000u) << 16;
    const std::uint32_t exponent = (bits >> 10) & 0x1Fu;
    const std::uint32_t mantissa = bits & 0x3FFu;
    float value = 0.0f;

    if(exponent == 0)
    {
        value = std::ldexp(float(mantissa), -24);
    }
    else if(exponent == 31)
    {
        value = mantissa == 0 ? std::numeric_limits<float>::infinity() : std::numeric_limits<float>::quiet_NaN();
    }
    else
    {
        value = std::ldexp(float(mantissa | 0x400u), int(exponent) - 25);
    }

    return sign != 0 ? -value : value;
}

Vector3 Normalized(const Vector3& value)
{
    const float length = std::sqrt(value.x * value.x + value.y * value.y + value.z * value.z);
    return length > 1.0e-8f ? Vector3{value.x / length, value.y / length, value.z / length} : Vector3{0.0f, 1.0f, 0.0f};
}

Vector3 Column(const Matrix4& matrix, int column)
{
    return {matrix.m[0][column], matrix.m[1][column], matrix.m[2][column]};
}

// MP2 test hooks (verification runs only; read once): ENGINE_MATTER_TEST_HERO=1 makes every particle a hero (the ray and sun shadow
// budgets fill), ENGINE_MATTER_TEST_FREEZE=<from>,<to> holds the frame's first volume Frozen over those Matter frames,
// ENGINE_MATTER_TEST_DRAWMODE=1..6 draws a Matter draw mode (count, overdraw, tier; MP6: activity, collision, embers) in a run without
// the Editor's menu.
std::uint32_t TestDrawMode()
{
    static const std::uint32_t mode = []
    {
        const char* value = std::getenv("ENGINE_MATTER_TEST_DRAWMODE");
        return value && *value >= '1' && *value <= '6' ? static_cast<std::uint32_t>(*value - '0') : 0u;
    }();
    return mode;
}

// MP5 test hook (verification runs only; read once): ENGINE_MATTER_TEST_EMBER_GAIN=<factor> multiplies the ember lights' intensity, so
// a run can see the lights reach surfaces in a lit test scene (real embers barely light a sunlit room).
float TestEmberGain()
{
    static const float gain = []
    {
        const char* value = std::getenv("ENGINE_MATTER_TEST_EMBER_GAIN");
        const float parsed = value ? std::strtof(value, nullptr) : 1.0f;
        return std::isfinite(parsed) && parsed > 0.0f ? parsed : 1.0f;
    }();
    return gain;
}

bool TestHeroes()
{
    static const bool heroes = []
    {
        const char* value = std::getenv("ENGINE_MATTER_TEST_HERO");
        return value && std::string_view(value) == "1";
    }();
    return heroes;
}

std::pair<std::uint64_t, std::uint64_t> TestFreeze()
{
    static const std::pair<std::uint64_t, std::uint64_t> frames = []
    {
        const char* value = std::getenv("ENGINE_MATTER_TEST_FREEZE");
        unsigned long long from = 0;
        unsigned long long to = 0;

        if(!value || std::sscanf(value, "%llu,%llu", &from, &to) != 2)
        {
            return std::pair<std::uint64_t, std::uint64_t>{0, 0};
        }

        return std::pair<std::uint64_t, std::uint64_t>{from, to};
    }();
    return frames;
}

// MP3a test hook: ENGINE_MATTER_TEST_NOAEROSOL=1 makes every substance grains only (aerosol size 0, no glint row), so a scene with
// aerosol emitters runs as one without (no source buffer, no AIR mist from Matter).
bool TestNoAerosols()
{
    static const bool none = []
    {
        const char* value = std::getenv("ENGINE_MATTER_TEST_NOAEROSOL");
        return value && std::string_view(value) == "1";
    }();
    return none;
}
}

bool MatterSystem::EnabledByEnvironment()
{
    static const bool enabled = []
    {
        const char* setting = std::getenv("ENGINE_MATTER");
        return setting == nullptr || std::string_view(setting) != "0";
    }();
    return enabled;
}

std::uint32_t MatterSystem::EmberLightsByEnvironment()
{
    static const std::uint32_t lights = []
    {
        const char* setting = std::getenv("ENGINE_MATTER_EMBER_LIGHTS");

        if(setting == nullptr || *setting == '\0')
        {
            return MatterGpu::Ember::DefaultLights;
        }

        char* end = nullptr;
        const long value = std::strtol(setting, &end, 10);
        return end != setting ? static_cast<std::uint32_t>(std::clamp(value, 0L, long(MatterGpu::Ember::MaximumLights))) :
            MatterGpu::Ember::DefaultLights;
    }();
    return lights;
}

float MatterSystem::IndoorFill()
{
    // MP3b/MP3c: ENGINE_MIST_INDOOR_FILL (0-1) when set; else 1 with Matter on and 0 with ENGINE_MATTER=0 (unchanged output).
    // AIR humidity H0: 0 unless ENGINE_MIST_AMBIENT_LEGACY=1; the mist and the sprites take the mean light that arrives instead.
    static const float fill = []
    {
        if(!MistLightingModel::AmbientLegacy())
        {
            return 0.0f;
        }

        const char* value = std::getenv("ENGINE_MIST_INDOOR_FILL");

        if(value != nullptr && *value != '\0')
        {
            return std::clamp(static_cast<float>(std::atof(value)), 0.0f, 1.0f);
        }

        return EnabledByEnvironment() ? 1.0f : 0.0f;
    }();
    return fill;
}

void MatterSystem::SetFrame(MatterFrameInput&& input)
{
    m_input = std::move(input);

    if(m_input.substances.size() > 256)
    {
        m_input.substances.resize(256);
    }

    m_usesAirSources = false;
    // AIR fix A: its own pass (the loop below stops at the first emitter that needs the sources).
    m_heatsAir = std::any_of(m_input.emitters.begin(), m_input.emitters.end(), [](const MatterEmitterInput& emitter)
        {
            return emitter.airHeating > 0.0f || emitter.twoWay;
        });

    if(TestNoAerosols())
    {
        for(MatterSubstanceGpu& substance : m_input.substances)
        {
            substance.aerosolRadius = 0.0f;
            substance.glintRow = MatterGpu::NoRow;
        }
    }

    for(const MatterEmitterInput& emitter : m_input.emitters)
    {
        // Only an emitter whose sizes reach below the substance's aerosol size makes aerosols (and glints).
        if(emitter.substance < m_input.substances.size() && emitter.radiusMinimum < m_input.substances[emitter.substance].aerosolRadius)
        {
            m_usesAirSources = true;
            break;
        }

        // MP3: folds by distance, two-way coupling and air heating go through the source buffer too.
        if(emitter.foldDistance > 0.0f || emitter.twoWay || emitter.airHeating > 0.0f)
        {
            m_usesAirSources = true;
            break;
        }
    }

    // MP6 (design 12.2): a Fold volume that ran last frame and is gone now folds its particles this frame.
    if(FoldRetirementPending())
    {
        m_usesAirSources = true;
    }

    // MP3: a Fold edge or an Unfold volume. MP4: a volume whose mist settles and condenses (it takes the mass out of the mist).
    for(const MatterVolumeInput& volume : m_input.volumes)
    {
        if(volume.edge == static_cast<std::uint32_t>(MatterGpu::EdgeFold) || volume.unfoldRow != UINT32_MAX ||
            volume.mistDepositRow != UINT32_MAX)
        {
            m_usesAirSources = true;
        }
    }
}

bool MatterSystem::FoldRetirementPending() const
{
    for(const VolumeSlot& slot : m_slots)
    {
        if(slot.used && slot.placed && !slot.retired && slot.last.edge == MatterGpu::EdgeFold &&
            slot.tier != MatterReference::Tier::Frozen && slot.seenFrame == m_frame &&
            std::none_of(m_input.volumes.begin(), m_input.volumes.end(), [&](const MatterVolumeInput& volume) { return volume.key == slot.key; }))
        {
            return true;
        }
    }

    return false;
}

bool MatterSystem::EmberLightsWanted() const noexcept
{
    if(m_input.volumes.empty())
    {
        return false;
    }

    return std::any_of(m_input.emitters.begin(), m_input.emitters.end(), [this](const MatterEmitterInput& emitter)
    {
        const bool burns = emitter.substance < m_input.substances.size() && m_input.substances[emitter.substance].burnRate > 0.0f;
        return emitter.temperatureMaximum >= MatterGpu::Ember::GlowKelvin || burns;
    });
}

ID3D12Resource* MatterSystem::EmberRecordsForPublication(std::uint32_t lights, std::uint64_t recordingSerial) const noexcept
{
    int newest = -1;

    for(int set = 0; set < 2; ++set)
    {
        if(m_emberRecordWritten[set] && m_emberRecordLights[set] == lights && m_emberRecordSerial[set] < recordingSerial &&
            (newest < 0 || m_emberRecordSerial[set] > m_emberRecordSerial[newest]))
        {
            newest = set;
        }
    }

    return newest >= 0 && m_initialized ? m_emberRecords[newest].GetResource() : nullptr;
}

bool MatterSystem::WantsDecalQueue() const noexcept
{
    return std::any_of(m_input.marks.begin(), m_input.marks.end(),
        [](const MatterSubstanceMark& mark) { return mark.templateID != UINT32_MAX; });
}

bool MatterSystem::Initialize(ID3D12Device* device, DescriptorHeap& heap, ShaderLibrary& shaders)
{
    if(m_initialized || m_failed)
    {
        return m_initialized;
    }

    m_failed = true;
    const Shader* reset = shaders.Load({"MatterUpdate.hlsl", "CSMatterReset", ShaderStage::Compute});
    const Shader* arguments = shaders.Load({"MatterUpdate.hlsl", "CSMatterArgs", ShaderStage::Compute});
    const Shader* update = shaders.Load({"MatterUpdate.hlsl", "CSMatterUpdate", ShaderStage::Compute});
    const Shader* emit = shaders.Load({"MatterUpdate.hlsl", "CSMatterEmit", ShaderStage::Compute});
    const Shader* post = shaders.Load({"MatterUpdate.hlsl", "CSMatterPost", ShaderStage::Compute});
    const Shader* counters = shaders.Load({"MatterUpdate.hlsl", "CSMatterCounters", ShaderStage::Compute});
    const Shader* splash = shaders.Load({"MatterUpdate.hlsl", "CSMatterSplash", ShaderStage::Compute});
    const Shader* rays = shaders.Load({"MatterCollide.hlsl", "CSMatterRayCollide", ShaderStage::Compute});
    // MP4: the surface buffer's clear and the deposit merge.
    const Shader* surfaceClear = shaders.Load({"MatterUpdate.hlsl", "CSMatterSurfaceClear", ShaderStage::Compute});
    const Shader* surfaceMerge = shaders.Load({"MatterUpdate.hlsl", "CSMatterSurfaceMerge", ShaderStage::Compute});
    // AIR humidity H3: AIR's surface skin's deposits.
    const Shader* skinDeposit = shaders.Load({"MatterUpdate.hlsl", "CSMatterSkinDeposit", ShaderStage::Compute});
    // MP5: the ember lights and the impact audio buffer's clear.
    const Shader* emberClear = shaders.Load({"MatterEmbers.hlsl", "CSMatterEmberClear", ShaderStage::Compute});
    const Shader* emberBin = shaders.Load({"MatterEmbers.hlsl", "CSMatterEmberBin", ShaderStage::Compute});
    const Shader* emberSelect = shaders.Load({"MatterEmbers.hlsl", "CSMatterEmberSelect", ShaderStage::Compute});
    const Shader* audioClear = shaders.Load({"MatterUpdate.hlsl", "CSMatterAudioClear", ShaderStage::Compute});
    // MP6 (design §11): the weather volume's shelter grid.
    const Shader* shelter = shaders.Load({"MatterCollide.hlsl", "CSMatterWeatherShelter", ShaderStage::Compute});
    const Shader* clearBins = shaders.Load({"MatterLight.hlsl", "CSMatterClearBins", ShaderStage::Compute});
    const Shader* light = shaders.Load({"MatterLight.hlsl", "CSMatterLight", ShaderStage::Compute});
    const Shader* prefix = shaders.Load({"MatterLight.hlsl", "CSMatterPrefix", ShaderStage::Compute});
    const Shader* scatter = shaders.Load({"MatterLight.hlsl", "CSMatterScatter", ShaderStage::Compute});
    const Shader* vertex = shaders.Load({"MatterDraw.hlsl", "VSMatter", ShaderStage::Vertex});
    const Shader* pixel = shaders.Load({"MatterDraw.hlsl", "PSMatter", ShaderStage::Pixel});
    // MP2: the tile Lights, the motion vectors and the soft target's composite.
    const Shader* tileLights = shaders.Load({"MatterTileLights.hlsl", "CSMatterTileLights", ShaderStage::Compute});
    const Shader* motionPixel = shaders.Load({"MatterDraw.hlsl", "PSMatterMotion", ShaderStage::Pixel});
    const Shader* compositeVertex = shaders.Load({"MatterDraw.hlsl", "VSMatterComposite", ShaderStage::Vertex});
    const Shader* compositePixel = shaders.Load({"MatterDraw.hlsl", "PSMatterComposite", ShaderStage::Pixel});

    m_drawVertex = vertex;
    m_drawPixel = pixel;
    m_motionPixel = motionPixel;
    m_compositeVertex = compositeVertex;
    m_compositePixel = compositePixel;

    if(!reset || !arguments || !update || !emit || !post || !counters || !splash || !rays || !clearBins || !light || !prefix || !scatter ||
        !vertex || !pixel || !tileLights || !motionPixel || !compositeVertex || !compositePixel || !surfaceClear || !surfaceMerge ||
        !emberClear || !emberBin || !emberSelect || !audioClear || !shelter)
    {
        Log::Error("Matter: the Matter shaders did not compile; particles are off.");
        return false;
    }

    if(!m_resetPipeline.Initialize(device, ComputeDescription(reset)) || !m_argumentsPipeline.Initialize(device, ComputeDescription(arguments)) ||
        !m_updatePipeline.Initialize(device, ComputeDescription(update)) || !m_emitPipeline.Initialize(device, ComputeDescription(emit)) ||
        !m_postPipeline.Initialize(device, ComputeDescription(post)) || !m_clearBinsPipeline.Initialize(device, ComputeDescription(clearBins)) ||
        !m_lightPipeline.Initialize(device, ComputeDescription(light)) || !m_prefixPipeline.Initialize(device, ComputeDescription(prefix)) ||
        !m_scatterPipeline.Initialize(device, ComputeDescription(scatter)) ||
        !m_countersPipeline.Initialize(device, ComputeDescription(counters)) || !m_splashPipeline.Initialize(device, ComputeDescription(splash)) ||
        !m_rayPipeline.Initialize(device, ComputeDescription(rays)) ||
        !m_surfaceClearPipeline.Initialize(device, ComputeDescription(surfaceClear)) ||
        !m_surfaceMergePipeline.Initialize(device, ComputeDescription(surfaceMerge)) ||
        !m_skinDepositPipeline.Initialize(device, ComputeDescription(skinDeposit)) ||
        !m_emberClearPipeline.Initialize(device, ComputeDescription(emberClear)) ||
        !m_emberBinPipeline.Initialize(device, ComputeDescription(emberBin)) ||
        !m_emberSelectPipeline.Initialize(device, ComputeDescription(emberSelect)) ||
        !m_audioClearPipeline.Initialize(device, ComputeDescription(audioClear)) ||
        !m_shelterPipeline.Initialize(device, ComputeDescription(shelter)) ||
        !m_tileLightsPipeline.Initialize(device, TileLightsDescription(tileLights)))
    {
        Log::Error("Matter: the Matter pipelines could not be created; particles are off.");
        Shutdown();
        m_failed = true;
        return false;
    }

    D3D12_INDIRECT_ARGUMENT_DESC dispatchArgument{};
    dispatchArgument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    D3D12_COMMAND_SIGNATURE_DESC dispatchSignature{};
    dispatchSignature.ByteStride = sizeof(D3D12_DISPATCH_ARGUMENTS);
    dispatchSignature.NumArgumentDescs = 1;
    dispatchSignature.pArgumentDescs = &dispatchArgument;
    D3D12_INDIRECT_ARGUMENT_DESC drawArgument{};
    drawArgument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
    D3D12_COMMAND_SIGNATURE_DESC drawSignature{};
    drawSignature.ByteStride = sizeof(D3D12_DRAW_ARGUMENTS);
    drawSignature.NumArgumentDescs = 1;
    drawSignature.pArgumentDescs = &drawArgument;

    if(FAILED(device->CreateCommandSignature(&dispatchSignature, nullptr, IID_PPV_ARGS(&m_dispatchSignature))) ||
        FAILED(device->CreateCommandSignature(&drawSignature, nullptr, IID_PPV_ARGS(&m_drawSignature))))
    {
        Log::Error("Matter: the indirect command signatures could not be created; particles are off.");
        Shutdown();
        m_failed = true;
        return false;
    }

    // The pool, allocated once (§5): 56 B a particle (MP1: radius and mass in D), its radiance, its free stack, two live lists, the sorted
    // list and the keys; the hero rays' and splashes' requests.
    const MemoryCategoryScope memoryScope(MemoryCategory::AirVolumetrics);
    const std::uint32_t Pool = m_poolCapacity;
    struct Allocation
    {
        Buffer* buffer;
        std::uint64_t bytes;
    };
    const Allocation allocations[] = {{&m_particleA, ByteSize(Pool, 16)}, {&m_particleB, ByteSize(Pool, 16)},
        {&m_particleC, ByteSize(Pool, 16)}, {&m_particleD, ByteSize(Pool, 8)}, {&m_radiance, ByteSize(Pool, 8)},
        {&m_rayRequests, ByteSize(MatterGpu::RayBudget, MatterGpu::RayRequestBytes)},
        {&m_splashRequests, ByteSize(MatterGpu::SplashRequests, MatterGpu::SplashRequestBytes)}, {&m_freeStack, ByteSize(Pool, 4)},
        {&m_liveA, ByteSize(Pool, 4)}, {&m_liveB, ByteSize(Pool, 4)}, {&m_sorted, ByteSize(Pool, 4)}, {&m_keys, ByteSize(Pool, 4)},
        {&m_volumeState, ByteSize(MatterGpu::MaximumVolumes + 1, MatterGpu::VolumeStateWords * 4)},
        {&m_histogram, ByteSize(MatterGpu::MaximumVolumes, MatterGpu::HistogramBins * 4)},
        {&m_emitterCounts, ByteSize(MatterGpu::MaximumEmitters, MatterGpu::EmitterWords * 4)}, {&m_arguments, MatterGpu::ArgumentsBytes},
        {&m_sortBins, ByteSize(MatterGpu::MaximumSortedVolumes * MatterGpu::SortBins, 4)},
        {&m_offsets, ByteSize(MatterGpu::OffsetsWords, 4)}, {&m_blackbody, ByteSize(MatterGpu::BlackbodyEntries, 16)},
        {&m_sources, MatterGpu::SourceBufferBytes}, {&m_surfaces, MatterGpu::Surface::BufferBytes},
        {&m_embers, MatterGpu::Ember::BufferBytes}, {&m_emberRecords[0], MatterGpu::Ember::RecordSetBytes},
        {&m_emberRecords[1], MatterGpu::Ember::RecordSetBytes}, {&m_audio, MatterGpu::Audio::BufferBytes},
        {&m_shelter[0], ByteSize(MatterReference::ShelterColumns * MatterReference::ShelterColumns, 4)},
        {&m_shelter[1], ByteSize(MatterReference::ShelterColumns * MatterReference::ShelterColumns, 4)}};
    m_gpuBytes = 0;

    for(const Allocation& allocation : allocations)
    {
        if(!allocation.buffer->InitializeGPUWritable(device, static_cast<std::size_t>(allocation.bytes)) ||
            !allocation.buffer->CreateRawUAV(device, heap))
        {
            Log::Error("Matter: the particle pool could not be allocated; particles are off.");
            Shutdown();
            m_failed = true;
            return false;
        }

        m_gpuBytes += allocation.bytes;
    }

    D3D12_HEAP_PROPERTIES readbackHeap{};
    readbackHeap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC readback{};
    readback.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    readback.Width = MatterGpu::ReadbackBytes * m_readbacks.size();
    readback.Height = 1;
    readback.DepthOrArraySize = 1;
    readback.MipLevels = 1;
    readback.SampleDesc.Count = 1;
    readback.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* mapped = nullptr;

    if(FAILED(device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &readback, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
        IID_PPV_ARGS(&m_statisticsReadback))) || FAILED(m_statisticsReadback->Map(0, nullptr, &mapped)))
    {
        Log::Error("Matter: the statistics readback could not be created; particles are off.");
        Shutdown();
        m_failed = true;
        return false;
    }

    MemoryRegistry::TrackResource(m_statisticsReadback.Get());
    m_statisticsMapped = static_cast<const std::uint8_t*>(mapped);

    // MP4: the surface records' readback.
    readback.Width = std::uint64_t(MatterGpu::Surface::ReadbackBytes) * m_readbacks.size();
    void* surfaceMapped = nullptr;

    if(FAILED(device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &readback, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
        IID_PPV_ARGS(&m_surfaceReadback))) || FAILED(m_surfaceReadback->Map(0, nullptr, &surfaceMapped)))
    {
        Log::Error("Matter: the surface readback could not be created; particles are off.");
        Shutdown();
        m_failed = true;
        return false;
    }

    MemoryRegistry::TrackResource(m_surfaceReadback.Get());
    m_surfaceMapped = static_cast<const std::uint8_t*>(surfaceMapped);
    m_surfacesCleared = false;

    // MP5: each frame's ember header and impact audio buffer.
    readback.Width = std::uint64_t(EventReadbackBytes) * m_readbacks.size();
    void* eventMapped = nullptr;

    if(FAILED(device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &readback, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
        IID_PPV_ARGS(&m_eventReadback))) || FAILED(m_eventReadback->Map(0, nullptr, &eventMapped)))
    {
        Log::Error("Matter: the ember and audio readback could not be created; particles are off.");
        Shutdown();
        m_failed = true;
        return false;
    }

    MemoryRegistry::TrackResource(m_eventReadback.Get());
    m_eventMapped = static_cast<const std::uint8_t*>(eventMapped);
    m_audioCleared = false;
    m_emberRecordWritten = {false, false};
    m_blackbodySpace = -1;
    m_freeEmitterSlots.clear();

    for(std::uint32_t slot = MatterGpu::MaximumEmitters; slot > 0; --slot)
    {
        m_freeEmitterSlots.push_back(slot - 1);
    }

    m_failed = false;
    m_initialized = true;
    Log::Info("Matter: particle pool allocated (" + std::to_string(m_poolCapacity) + " particles, " +
        std::to_string(m_gpuBytes / (1024 * 1024)) + " MiB).");
    return true;
}

const Pipeline* MatterSystem::DrawPipelineFor(ID3D12Device* device, PipelineKind kind, DXGI_FORMAT format)
{
    for(const std::unique_ptr<DrawPipeline>& entry : m_drawPipelines)
    {
        if(entry->kind == kind && entry->format == format)
        {
            return entry->failed ? nullptr : &entry->pipeline;
        }
    }

    // The forward pass's color targets (one before upscaling, one after), its motion target, the soft target's two formats.
    auto entry = std::make_unique<DrawPipeline>();
    entry->kind = kind;
    entry->format = format;
    const bool composite = kind == PipelineKind::Composite;
    const bool soft = kind == PipelineKind::SoftLight || kind == PipelineKind::SoftTransmittance;
    PipelineDescription draw{};
    draw.vertexShader = composite ? m_compositeVertex : m_drawVertex;
    draw.pixelShader = composite ? m_compositePixel : kind == PipelineKind::Motion ? m_motionPixel : m_drawPixel;
    draw.additionalSamplers.push_back(PsrDenoiseMirrorSampler(1));
    draw.renderTargets.count = 1;
    draw.renderTargets.formats[0] = format;
    draw.rootParameters.push_back({RootParameterType::ConstantBuffer, 0, 0, D3D12_SHADER_VISIBILITY_ALL});
    draw.rootParameters.push_back({RootParameterType::ShaderResource, 0, 0, D3D12_SHADER_VISIBILITY_ALL});
    draw.rootParameters.push_back({RootParameterType::ShaderResource, 1, 0, D3D12_SHADER_VISIBILITY_ALL});
    // mp3c: eight constants (MatterDraw.hlsl matterDraw, matterGlass).
    draw.rootParameters.push_back({RootParameterType::Constants, 1, 8, D3D12_SHADER_VISIBILITY_ALL});
    draw.rootParameters.push_back({RootParameterType::ConstantBuffer, 4, 0, D3D12_SHADER_VISIBILITY_PIXEL});
    // MP3: t2 the emitter table (the distance fade).
    draw.rootParameters.push_back({RootParameterType::ShaderResource, 2, 0, D3D12_SHADER_VISIBILITY_ALL});
    // The soft target and the composite test nothing (the sprites fade against the scene's depth themselves); the forward pass's
    // targets keep its depth bound.
    draw.depthEnabled = !soft;
    draw.depthFormat = DXGI_FORMAT_D32_FLOAT;
    draw.depthComparison = composite ? D3D12_COMPARISON_FUNC_ALWAYS : SceneDepth::NearerOrEqual;
    draw.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    // Motion: alpha selects (straight-alpha "over"); the rest dual-source (destination x SV_Target1 + SV_Target0).
    draw.alphaBlend = kind == PipelineKind::Motion;
    draw.dualSourceBlend = kind != PipelineKind::Motion;
    draw.cullMode = D3D12_CULL_MODE_NONE;

    if(!entry->pipeline.Initialize(device, draw))
    {
        Log::Error("Matter: a sprite pipeline could not be created; those particles are not drawn.");
        entry->failed = true;
    }

    m_drawPipelines.push_back(std::move(entry));
    return m_drawPipelines.back()->failed ? nullptr : &m_drawPipelines.back()->pipeline;
}

void MatterSystem::SetPoolCapacity(std::uint32_t capacity)
{
    capacity = std::clamp(capacity, MatterGpu::MinimumPoolCapacity, MatterGpu::MaximumPoolCapacity);

    if(capacity == m_poolCapacity)
    {
        return;
    }

    if(m_initialized)
    {
        Shutdown();
    }

    m_poolCapacity = capacity;
    m_ranges = MatterReference::RangeAllocator(m_poolCapacity);
    m_statistics.capacity = m_poolCapacity;
    Log::Info("Matter: particle pool set to " + std::to_string(m_poolCapacity) + " particles.");
}

// MP6 feedback 3: keeps a departing emitter's spawn clock (m_parkedClocks), dropping the longest parked one when full.
void MatterSystem::ParkEmitterClock(std::uint64_t key, const EmitterState& state)
{
    if(!state.clock.started)
    {
        return;
    }

    if(m_parkedClocks.size() >= MaximumParkedClocks && !m_parkedClocks.contains(key))
    {
        const auto oldest = std::min_element(m_parkedClocks.begin(), m_parkedClocks.end(),
            [](const auto& a, const auto& b) { return a.second.parkedFrame < b.second.parkedFrame; });
        m_parkedClocks.erase(oldest);
    }

    m_parkedClocks[key] = ParkedClock{state.clock, state.clusterCarry, m_frame};
}

std::uint32_t MatterSystem::SkinWaterRow() const noexcept
{
    // MATTER_FEATURE_PHASE_CHANGE (Matter.hlsli): bit 0 of the row's features.
    for(std::size_t row = 0; row < m_input.substances.size(); ++row)
    {
        const MatterSubstanceGpu& substance = m_input.substances[row];

        if(substance.liquid != 0 && (substance.features & 1u) != 0 && substance.latentHeatVaporization > 0.0f &&
            substance.foldDensityPerKg > 0.0f && substance.depositChannel != 0 && substance.depositPerKg > 0.0f)
        {
            return static_cast<std::uint32_t>(row);
        }
    }

    return MatterGpu::NoRow;
}

AirSkinWetness MatterSystem::SkinWetness() const noexcept
{
    AirSkinWetness wetness{m_accumulationPool, m_accumulationPool != UINT32_MAX ? m_accumulationHash : UINT32_MAX, m_accumulationProbe,
        m_accumulationMask, 0.0f};
    const std::uint32_t row = SkinWaterRow();

    if(row != MatterGpu::NoRow)
    {
        // MatterDeposit: bytes = 255 depositPerKg kg / voxel area (the 6.25 cm accumulation voxel).
        constexpr float VoxelArea = 0.0625f * 0.0625f;
        wetness.gramsPerByte = VoxelArea / (255.0f * m_input.substances[row].depositPerKg) * 1000.0f;
    }

    return wetness;
}

void MatterSystem::Shutdown()
{
    for(Buffer* buffer : {&m_particleA, &m_particleB, &m_particleC, &m_particleD, &m_rayRequests, &m_splashRequests, &m_radiance, &m_freeStack, &m_liveA, &m_liveB, &m_sorted, &m_keys,
        &m_volumeState, &m_histogram, &m_emitterCounts, &m_arguments, &m_sortBins, &m_offsets, &m_blackbody, &m_sources, &m_surfaces,
        &m_embers, &m_emberRecords[0], &m_emberRecords[1], &m_audio, &m_shelter[0], &m_shelter[1]})
    {
        buffer->Shutdown();
    }

    m_weatherRead = WeatherGrid{};
    m_weatherWrite = WeatherGrid{};
    m_weatherPrimedKey = 0;
    m_saveCapture = SaveCapture{};

    if(m_eventReadback)
    {
        m_eventReadback->Unmap(0, nullptr);
    }

    m_eventReadback.Reset();
    m_eventMapped = nullptr;
    m_audioCleared = false;
    m_audioFrames.clear();
    m_emberRecordWritten = {false, false};
    m_emberClearPipeline.Shutdown();
    m_emberBinPipeline.Shutdown();
    m_emberSelectPipeline.Shutdown();
    m_audioClearPipeline.Shutdown();

    m_blackbodySpace = -1;

    if(m_statisticsReadback)
    {
        m_statisticsReadback->Unmap(0, nullptr);
    }

    m_statisticsReadback.Reset();
    m_statisticsMapped = nullptr;

    if(m_surfaceReadback)
    {
        m_surfaceReadback->Unmap(0, nullptr);
    }

    m_surfaceReadback.Reset();
    m_surfaceMapped = nullptr;
    m_surfacesCleared = false;
    m_surfaceRecords.clear();
    m_surfaceClearPipeline.Shutdown();
    m_surfaceMergePipeline.Shutdown();
    m_skinDepositPipeline.Shutdown();
    ReleaseSizeDependent();
    m_resetPipeline.Shutdown();
    m_argumentsPipeline.Shutdown();
    m_updatePipeline.Shutdown();
    m_emitPipeline.Shutdown();
    m_postPipeline.Shutdown();
    m_clearBinsPipeline.Shutdown();
    m_lightPipeline.Shutdown();
    m_prefixPipeline.Shutdown();
    m_scatterPipeline.Shutdown();
    m_countersPipeline.Shutdown();
    m_splashPipeline.Shutdown();
    m_rayPipeline.Shutdown();
    m_tileLightsPipeline.Shutdown();

    for(const std::unique_ptr<DrawPipeline>& pipeline : m_drawPipelines)
    {
        pipeline->pipeline.Shutdown();
    }

    m_drawPipelines.clear();

    m_dispatchSignature.Reset();
    m_drawSignature.Reset();
    m_ranges = MatterReference::RangeAllocator(m_poolCapacity);
    m_slots = {};
    m_slotByKey.clear();
    m_emitters.clear();
    m_parkedClocks.clear();
    m_freeEmitterSlots.clear();
    m_emitterSlotsUsed = 0;
    m_emitterParams.clear();
    m_emitterParamsAddress = 0;
    m_readbacks = {};
    m_lastCullValid = false;
    m_initialized = false;
    m_failed = false;
    m_gpuBytes = 0;
}

void MatterSystem::ReleaseSizeDependent()
{
    for(Snapshot& snapshot : m_snapshots)
    {
        if(snapshot.srv != UINT32_MAX && m_snapshotHeap)
        {
            m_snapshotHeap->Free(snapshot.srv);
        }

        if(snapshot.materialSrv != UINT32_MAX && m_snapshotHeap)
        {
            m_snapshotHeap->Free(snapshot.materialSrv);
        }

        snapshot = Snapshot{};
    }

    m_snapshotWidth = 0;
    m_snapshotHeight = 0;

    // MP2: the soft target.
    for(std::uint32_t* srv : {&m_softLightSrv, &m_softTransmittanceSrv})
    {
        if(*srv != UINT32_MAX && m_snapshotHeap)
        {
            m_snapshotHeap->Free(*srv);
        }

        *srv = UINT32_MAX;
    }

    m_softLight.Reset();
    m_softTransmittance.Reset();
    m_softRtvHeap.Reset();
    m_softWidth = 0;
    m_softHeight = 0;
    m_softFailed = false;
}

bool MatterSystem::EnsureSoftTargets(ID3D12Device* device, DescriptorHeap& heap, std::uint32_t width, std::uint32_t height)
{
    const std::uint32_t softWidth = (width + 1) / 2;
    const std::uint32_t softHeight = (height + 1) / 2;

    if(m_softLight)
    {
        return m_softWidth == softWidth && m_softHeight == softHeight;
    }

    if(m_softFailed || softWidth == 0 || softHeight == 0)
    {
        return false;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::AirVolumetrics);
    D3D12_DESCRIPTOR_HEAP_DESC rtvHeap{};
    rtvHeap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtvHeap.NumDescriptors = 2;

    if(FAILED(device->CreateDescriptorHeap(&rtvHeap, IID_PPV_ARGS(&m_softRtvHeap))))
    {
        m_softFailed = true;
        return false;
    }

    const UINT rtvStride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_HEAP_PROPERTIES heapProperties{};
    heapProperties.Type = D3D12_HEAP_TYPE_DEFAULT;
    m_snapshotHeap = &heap;
    const DXGI_FORMAT formats[2] = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16_FLOAT};
    Microsoft::WRL::ComPtr<ID3D12Resource>* targets[2] = {&m_softLight, &m_softTransmittance};
    std::uint32_t* srvs[2] = {&m_softLightSrv, &m_softTransmittanceSrv};

    for(int target = 0; target < 2; ++target)
    {
        D3D12_RESOURCE_DESC description{};
        description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        description.Width = softWidth;
        description.Height = softHeight;
        description.DepthOrArraySize = 1;
        description.MipLevels = 1;
        description.Format = formats[target];
        description.SampleDesc.Count = 1;
        description.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        description.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_CLEAR_VALUE clear{};
        clear.Format = formats[target];
        const float clearValue = target == 0 ? 0.0f : 1.0f;
        clear.Color[0] = clear.Color[1] = clear.Color[2] = clearValue;
        clear.Color[3] = target == 0 ? 0.0f : 1.0f;

        if(FAILED(device->CreateCommittedResource(&heapProperties, D3D12_HEAP_FLAG_NONE, &description, D3D12_RESOURCE_STATE_RENDER_TARGET,
            &clear, IID_PPV_ARGS(&*targets[target]))))
        {
            Log::Error("Matter: the half-resolution soft target could not be created; soft volumes are drawn at full resolution.");
            ReleaseSizeDependent();
            m_softFailed = true;
            return false;
        }

        MemoryRegistry::TrackResource(targets[target]->Get());
        MemoryBudget::CountCommitted(targets[target]->Get(), MemoryBudget::Category::RenderTargets);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_softRtvHeap->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += static_cast<SIZE_T>(rtvStride) * target;
        device->CreateRenderTargetView(targets[target]->Get(), nullptr, rtv);
        *srvs[target] = heap.Allocate();
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = formats[target];
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(targets[target]->Get(), &view, heap.GetCPUHandle(*srvs[target]));
    }

    m_softState = D3D12_RESOURCE_STATE_RENDER_TARGET;
    m_softWidth = softWidth;
    m_softHeight = softHeight;
    return true;
}

bool MatterSystem::EnsureSnapshots(ID3D12Device* device, DescriptorHeap& heap, std::uint32_t width, std::uint32_t height)
{
    if(m_snapshots[0].texture && m_snapshotWidth == width && m_snapshotHeight == height)
    {
        return true;
    }

    // Created at the render extent; a different extent comes after a resize released them (the GPU idle).
    if(m_snapshots[0].texture)
    {
        return false;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::AirVolumetrics);
    D3D12_HEAP_PROPERTIES heapProperties{};
    heapProperties.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    description.Width = width;
    description.Height = height;
    description.DepthOrArraySize = 1;
    description.MipLevels = 1;
    description.Format = DXGI_FORMAT_R32_TYPELESS;
    description.SampleDesc.Count = 1;
    description.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    description.Flags = D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    m_snapshotHeap = &heap;

    for(Snapshot& snapshot : m_snapshots)
    {
        if(FAILED(device->CreateCommittedResource(&heapProperties, D3D12_HEAP_FLAG_NONE, &description, D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(&snapshot.texture))))
        {
            Log::Error("Matter: the depth snapshot could not be created; particles do not collide with the scene.");
            ReleaseSizeDependent();
            return false;
        }

        MemoryRegistry::TrackResource(snapshot.texture.Get());
        MemoryBudget::CountCommitted(snapshot.texture.Get(), MemoryBudget::Category::RenderTargets);
        snapshot.srv = heap.Allocate();
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = DXGI_FORMAT_R32_FLOAT;
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(snapshot.texture.Get(), &view, heap.GetCPUHandle(snapshot.srv));
        snapshot.frame = 0;

        // MP1: the material snapshot (the G-buffer material's copy: alpha the roughness, for the receiver class).
        D3D12_RESOURCE_DESC materialDescription = description;
        materialDescription.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;

        if(FAILED(device->CreateCommittedResource(&heapProperties, D3D12_HEAP_FLAG_NONE, &materialDescription, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(&snapshot.material))))
        {
            Log::Error("Matter: the material snapshot could not be created; particles do not collide with the scene.");
            ReleaseSizeDependent();
            return false;
        }

        MemoryRegistry::TrackResource(snapshot.material.Get());
        MemoryBudget::CountCommitted(snapshot.material.Get(), MemoryBudget::Category::RenderTargets);
        snapshot.materialSrv = heap.Allocate();
        D3D12_SHADER_RESOURCE_VIEW_DESC materialView = view;
        materialView.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        device->CreateShaderResourceView(snapshot.material.Get(), &materialView, heap.GetCPUHandle(snapshot.materialSrv));
        snapshot.materialValid = false;
    }

    m_snapshotWidth = width;
    m_snapshotHeight = height;
    return true;
}

void MatterSystem::TransitionArguments(ID3D12GraphicsCommandList* list, D3D12_RESOURCE_STATES state)
{
    m_arguments.Transition(list, state);
}

MatterGlobalsGpu MatterSystem::BaseGlobals() const
{
    MatterGlobalsGpu globals;
    globals.particleA = m_particleA.GetUAVDescriptorIndex();
    globals.particleB = m_particleB.GetUAVDescriptorIndex();
    globals.particleC = m_particleC.GetUAVDescriptorIndex();
    globals.particleD = m_particleD.GetUAVDescriptorIndex();
    globals.rayRequests = m_rayRequests.GetUAVDescriptorIndex();
    globals.splashRequests = m_splashRequests.GetUAVDescriptorIndex();
    globals.humidity = std::clamp(m_input.humidity, 0.0f, 1.0f);
    globals.time = m_time;
    globals.shatterSubstances = m_shatter ? 1u : 0u;
    globals.radiance = m_radiance.GetUAVDescriptorIndex();
    globals.freeStack = m_freeStack.GetUAVDescriptorIndex();
    globals.liveA = m_liveA.GetUAVDescriptorIndex();
    globals.liveB = m_liveB.GetUAVDescriptorIndex();
    globals.sorted = m_sorted.GetUAVDescriptorIndex();
    globals.keys = m_keys.GetUAVDescriptorIndex();
    globals.volumeState = m_volumeState.GetUAVDescriptorIndex();
    globals.histogram = m_histogram.GetUAVDescriptorIndex();
    globals.emitterCounts = m_emitterCounts.GetUAVDescriptorIndex();
    globals.arguments = m_arguments.GetUAVDescriptorIndex();
    globals.sortBins = m_sortBins.GetUAVDescriptorIndex();
    globals.offsets = m_offsets.GetUAVDescriptorIndex();
    globals.volumeCount = static_cast<std::uint32_t>(m_activeSlots.size());
    globals.parity = m_simulatedParity;
    globals.emitterSlots = m_emitterSlotsUsed;
    globals.ambientTemperature = m_input.ambientTemperature;
    globals.cameraPosition[0] = m_camera.x;
    globals.cameraPosition[1] = m_camera.y;
    globals.cameraPosition[2] = m_camera.z;
    globals.blackbody = m_blackbodySpace >= 0 ? m_blackbody.GetUAVDescriptorIndex() : UINT32_MAX;
    globals.minimumPixels = MatterReference::MinimumRadiusPixels;
    globals.frameSeconds = (std::max)(m_input.deltaSeconds, 0.0f);
    globals.testFlags = TestHeroes() ? 1u : 0u;
    // MP5: impacts go into the audio cells on every Matter recording of a frame whose audio is live (the hero rays' too).
    globals.audio = m_input.audioLive ? m_audio.GetUAVDescriptorIndex() : UINT32_MAX;
    return globals;
}

void MatterSystem::ApplyWeatherGlobals(MatterGlobalsGpu& globals, const WeatherGrid& grid) const
{
    globals.weatherHalf[0] = 0.5f * MatterReference::WeatherVolumeSize[0];
    globals.weatherHalf[1] = 0.5f * MatterReference::WeatherVolumeSize[1];
    globals.weatherHalf[2] = 0.5f * MatterReference::WeatherVolumeSize[2];
    globals.weatherCell = MatterReference::ShelterCell;

    if(!grid.valid)
    {
        globals.weatherShelter = UINT32_MAX;
        globals.weatherColumns = 0;
        return;
    }

    globals.weatherShelter = m_shelter[grid.buffer].GetUAVDescriptorIndex();
    globals.weatherColumns = MatterReference::ShelterColumns;
    globals.weatherOrigin[0] = grid.origin[0];
    globals.weatherOrigin[1] = grid.origin[1];
    globals.weatherFall[0] = grid.fall[0];
    globals.weatherFall[1] = grid.fall[1];
    globals.weatherFall[2] = grid.fall[2];
    globals.weatherTop = grid.top;
}

void MatterSystem::UploadBlackbody(ID3D12GraphicsCommandList* list, UploadBuffer& upload)
{
    // MP2: built for the working space the shaders were compiled for; again after a working-space switch (the table's colors are
    // that space's RGB). Off the frame's critical path: a 8 KiB copy, once.
    const bool rec2020 = ColorSpace::WorkingIsRec2020();
    const int space = rec2020 ? 1 : 0;

    if(m_blackbodySpace == space)
    {
        return;
    }

    const std::vector<float> table = MatterReference::BlackbodyTable(rec2020);
    UploadLocation location;

    if(upload.Allocate(table.data(), table.size() * sizeof(float), 16, location) == 0 || !location.resource)
    {
        return;
    }

    // The table is a raw UAV everywhere else (promoted from COMMON); the copy names its states explicitly and returns it to COMMON.
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = m_blackbody.GetResource();
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    list->ResourceBarrier(1, &barrier);
    list->CopyBufferRegion(m_blackbody.GetResource(), 0, location.resource, location.offset, table.size() * sizeof(float));
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    list->ResourceBarrier(1, &barrier);
    m_blackbodySpace = space;
}

void MatterSystem::CollectStatistics(unsigned int frameIndex)
{
    if(frameIndex >= m_readbacks.size() || !m_readbacks[frameIndex].pending || !m_statisticsMapped)
    {
        return;
    }

    ReadbackSlot& readback = m_readbacks[frameIndex];
    readback.pending = false;
    const std::uint8_t* base = m_statisticsMapped + std::size_t(frameIndex) * MatterGpu::ReadbackBytes;

    // MP4: the surface header's counters, and the frame's records (a live frame's).
    if(readback.surfaces && m_surfaceMapped)
    {
        const std::uint8_t* surfaces = m_surfaceMapped + std::size_t(frameIndex) * MatterGpu::Surface::ReadbackBytes;
        std::uint32_t header[MatterGpu::Surface::HeaderBytes / 4] = {};
        std::memcpy(header, surfaces, sizeof(header));
        namespace Words = MatterGpu::Surface;
        MatterSurfaceCounters& counters = m_statistics.surfaces;
        counters.records = (std::min)(header[Words::Records], Words::RecordCapacity);
        counters.recordsDropped = header[Words::RecordsDropped];
        counters.deposits = header[Words::Deposits];
        counters.depositsDropped = header[Words::DepositsDropped];
        counters.marks = header[Words::Marks];
        counters.marksSkipped = header[Words::MarksSkipped];
        counters.lifted = header[Words::Lifted];
        counters.condensed = header[Words::Condensed];
        counters.settled = header[Words::Settled];
        counters.dried = header[Words::Dried];
        counters.beads = (std::min)(header[Words::Beads], 256u);
        counters.canvasDabs = header[Words::CanvasDabs];
        MatterSurfaceCounters& totals = m_statistics.surfaceTotals;
        totals.records += counters.records;
        totals.recordsDropped += counters.recordsDropped;
        totals.deposits += counters.deposits;
        totals.depositsDropped += counters.depositsDropped;
        totals.marks += counters.marks;
        totals.marksSkipped += counters.marksSkipped;
        totals.lifted += counters.lifted;
        totals.condensed += counters.condensed;
        totals.settled += counters.settled;
        totals.beads += counters.beads;
        totals.canvasDabs += counters.canvasDabs;
        totals.dried += counters.dried;

        if(readback.surfaceRecords && counters.records > 0)
        {
            const std::size_t first = m_surfaceRecords.size();
            m_surfaceRecords.resize(first + counters.records);
            std::memcpy(m_surfaceRecords.data() + first, surfaces + Words::HeaderBytes, std::size_t(counters.records) * Words::RecordStride);
        }
    }

    // MP5: the ember header (clusters, dropped particles, lights selected) and the impact audio frame.
    if(m_eventMapped && (readback.embers || readback.audio))
    {
        const std::uint8_t* events = m_eventMapped + std::size_t(frameIndex) * EventReadbackBytes;

        if(readback.embers)
        {
            std::uint32_t header[MatterGpu::Ember::HeaderBytes / 4] = {};
            std::memcpy(header, events, sizeof(header));
            m_statistics.emberClusters = header[MatterGpu::Ember::Clusters];
            m_statistics.emberDropped = header[MatterGpu::Ember::Dropped];
            m_statistics.emberSelected = header[MatterGpu::Ember::Selected];
        }
        else
        {
            m_statistics.emberClusters = 0;
            m_statistics.emberDropped = 0;
            m_statistics.emberSelected = 0;
        }

        if(readback.audio)
        {
            namespace Audio = MatterGpu::Audio;
            const std::uint8_t* audio = events + MatterGpu::Ember::HeaderBytes;
            std::uint32_t header[Audio::HeaderBytes / 4] = {};
            std::memcpy(header, audio, sizeof(header));
            MatterAudioFrame frame;
            frame.seconds = readback.seconds;
            std::copy(std::begin(readback.cameraCell), std::end(readback.cameraCell), frame.cameraCell);
            frame.impacts = header[Audio::Impacts];
            frame.outOfRange = header[Audio::OutOfRange];
            frame.entriesDropped = header[Audio::EntriesDropped];
            frame.heroesDropped = header[Audio::HeroesDropped];

            for(std::uint32_t entry = 0; entry < Audio::Entries; ++entry)
            {
                MatterAudioEntryGpu value;
                std::memcpy(&value, audio + Audio::EntryOffset + std::size_t(entry) * Audio::EntryStride, sizeof(value));

                if(value.key != 0 && value.hits != 0)
                {
                    frame.entries.push_back(value);
                }
            }

            const std::uint32_t heroes = (std::min)(header[Audio::HeroCount], Audio::Heroes);
            frame.heroes.resize(heroes);

            if(heroes > 0)
            {
                std::memcpy(frame.heroes.data(), audio + Audio::HeroOffset, std::size_t(heroes) * Audio::HeroStride);
            }

            m_statistics.audioImpacts = frame.impacts;
            m_statistics.audioEntries = static_cast<std::uint32_t>(frame.entries.size());
            m_statistics.audioHeroes = heroes;
            m_statistics.audioDropped = frame.entriesDropped + frame.heroesDropped;

            if(m_audioFrames.size() >= AudioFramesKept)
            {
                m_audioFrames.erase(m_audioFrames.begin());
            }

            m_audioFrames.push_back(std::move(frame));
        }
    }

    m_statistics.volumes.clear();
    m_statistics.live = 0;
    m_statistics.rays = 0;
    m_statistics.sunShadows = 0;
    m_statistics.aerosols = 0;
    m_statistics.glints = 0;
    m_statistics.folded = 0;
    m_statistics.unfolded = 0;
    m_statistics.coupled = 0;
    {
        std::uint32_t source[4] = {};
        std::memcpy(source, base + MatterGpu::StatisticsBytes, sizeof(source));
        m_statistics.sourceCells = source[0];
        m_statistics.sourceDropped = source[1];
        m_statistics.sourceLostCells = source[2];
        std::memcpy(&m_statistics.sourceLostQuantity, &source[3], sizeof(float));
    }

    for(std::size_t entry = 0; entry < readback.slots.size(); ++entry)
    {
        const auto [slot, key] = readback.slots[entry];
        std::uint32_t words[MatterGpu::StatisticsWords] = {};
        std::memcpy(words, base + std::size_t(slot) * MatterGpu::StatisticsWords * 4, sizeof(words));
        MatterVolumeStatistics volume;
        volume.key = key;
        volume.live = words[MatterGpu::Statistics::Live];
        volume.capacity = m_slots[slot].used && m_slots[slot].key == key ? m_slots[slot].capacity : 0;
        volume.spawned = words[MatterGpu::Statistics::Spawned];
        volume.killed = words[MatterGpu::Statistics::Killed];
        volume.evicted = words[MatterGpu::Statistics::Evicted];
        volume.dropped = words[MatterGpu::Statistics::Dropped];
        volume.collided = words[MatterGpu::Statistics::Collided];
        volume.resting = words[MatterGpu::Statistics::Resting];
        volume.evaporatedNanograms = words[MatterGpu::Statistics::Evaporated];
        volume.phaseChanges = words[MatterGpu::Statistics::PhaseChanges];
        volume.burned = words[MatterGpu::Statistics::Burned];
        volume.splashes = words[MatterGpu::Statistics::Splashes];
        volume.rays = words[MatterGpu::Statistics::Rays];
        volume.sunShadows = words[MatterGpu::Statistics::SunShadows];
        volume.aerosols = words[MatterGpu::Statistics::Aerosols];
        volume.glints = words[MatterGpu::Statistics::Glints];
        volume.folded = words[MatterGpu::Statistics::Folded];
        volume.unfolded = words[MatterGpu::Statistics::Unfolded];
        volume.coupled = words[MatterGpu::Statistics::Coupled];
        volume.tier = entry < readback.tiers.size() ? readback.tiers[entry] : 0u;
        m_statistics.live += volume.live;
        m_statistics.rays += volume.rays;
        m_statistics.sunShadows += volume.sunShadows;
        m_statistics.aerosols += volume.aerosols;
        m_statistics.glints += volume.glints;
        m_statistics.folded += volume.folded;
        m_statistics.unfolded += volume.unfolded;
        m_statistics.coupled += volume.coupled;

        if(m_slots[slot].used && m_slots[slot].key == key)
        {
            m_slots[slot].lastLive = volume.live;
        }

        m_statistics.volumes.push_back(volume);
    }

    // Frozen volumes keep their particles: their last count, tier Frozen.
    for(const VolumeSlot& slot : m_slots)
    {
        if(slot.used && slot.tier == MatterReference::Tier::Frozen)
        {
            MatterVolumeStatistics volume;
            volume.key = slot.key;
            volume.live = slot.lastLive;
            volume.capacity = slot.capacity;
            volume.tier = static_cast<std::uint32_t>(MatterReference::Tier::Frozen);
            m_statistics.live += volume.live;
            m_statistics.volumes.push_back(volume);
        }
    }
}

bool MatterSystem::RecordSimulation(ID3D12Device* device, ID3D12GraphicsCommandList* list, DescriptorHeap& heap, ShaderLibrary& shaders,
    UploadBuffer& upload, unsigned int frameIndex, const Vector3& camera, const AirFieldBinding& air, bool computeQueue)
{
    m_simulated = false;
    m_prepared = false;
    m_tileLit = false;
    m_activeSlots.clear();
    m_volumeRows.clear();
    m_volumeBlend.clear();
    m_statistics.dispatchesLastFrame = 0;
    m_statistics.activeVolumes = 0;
    m_statistics.activeEmitters = 0;
    std::fill(std::begin(m_statistics.tierCounts), std::end(m_statistics.tierCounts), 0u);

    if((m_input.volumes.empty() && !FoldRetirementPending() && m_restoreQueue.empty() && !m_saveCapture.recorded &&
        m_saveRequest.empty()) || !list || !Initialize(device, heap, shaders))
    {
        return false;
    }

    ++m_frame;
    m_camera = camera;
    m_time = std::fmod(m_time + (std::max)(m_input.deltaSeconds, 0.0f), 4096.0f);
    CollectStatistics(frameIndex);
    // MP6 (design 12.2): a finished save capture is decoded; a requested one copies the live particles as last frame left them (first
    // on this list, before any kernel writes them).
    ReadSaveCapture(frameIndex);

    if(!m_saveRequest.empty() && !m_saveCapture.recorded)
    {
        RecordSaveCapture(device, list, frameIndex);
    }

    // MP6 (design §11): the weather volume follows the camera (MatterReference::WeatherVolumeSize, centred on it). MP6 (design 12.2):
    // a Fold volume no longer given (its level unloaded, or it was turned off) runs once more as it was, folding every particle into
    // AIR's mist; its range goes the frame after. Other volumes' particles simply go with their range.
    std::vector<MatterVolumeInput> frameVolumes = m_input.volumes;
    std::unordered_map<std::uint64_t, bool> retiring;
    m_weatherKey = 0;

    for(MatterVolumeInput& volume : frameVolumes)
    {
        if(volume.weather)
        {
            volume.world = Matrix4::Translation(camera) * Matrix4::Scale(Vector3{MatterReference::WeatherVolumeSize[0],
                MatterReference::WeatherVolumeSize[1], MatterReference::WeatherVolumeSize[2]});
            m_weatherKey = m_weatherKey == 0 ? volume.key : m_weatherKey;
        }
    }

    for(VolumeSlot& slot : m_slots)
    {
        if(!slot.used || !slot.placed || slot.retired || slot.last.edge != MatterGpu::EdgeFold ||
            slot.tier == MatterReference::Tier::Frozen || slot.seenFrame + 1 != m_frame)
        {
            continue;
        }

        if(std::none_of(m_input.volumes.begin(), m_input.volumes.end(), [&](const MatterVolumeInput& volume) { return volume.key == slot.key; }))
        {
            slot.retired = true;
            retiring.emplace(slot.key, true);
            frameVolumes.push_back(slot.last);
            ++m_statistics.unloadFolds;
        }
    }

    // Whether a substance of the frame can shatter (a droplet with a product): only then the splash kernel runs.
    m_shatter = std::any_of(m_input.substances.begin(), m_input.substances.end(),
        [](const MatterSubstanceGpu& substance) { return substance.liquid != 0 && substance.productRow != MatterGpu::NoRow; });

    // The volumes' slots and pool ranges: kept per key; a changed capacity takes a new range (its particles go).
    std::vector<std::uint32_t> resets;
    std::unordered_map<std::uint64_t, bool> frozenVolumes;

    for(const MatterVolumeInput& volume : frameVolumes)
    {
        if(m_activeSlots.size() >= MatterGpu::MaximumVolumes)
        {
            break;
        }

        auto found = m_slotByKey.find(volume.key);
        std::uint32_t slotIndex = UINT32_MAX;

        if(found != m_slotByKey.end())
        {
            slotIndex = found->second;
        }
        else if(!volume.frozen)
        {
            for(std::uint32_t candidate = 0; candidate < MatterGpu::MaximumVolumes; ++candidate)
            {
                if(!m_slots[candidate].used)
                {
                    slotIndex = candidate;
                    m_slots[candidate] = VolumeSlot{};
                    m_slots[candidate].used = true;
                    m_slots[candidate].key = volume.key;
                    m_slotByKey.emplace(volume.key, candidate);
                    break;
                }
            }
        }

        if(slotIndex == UINT32_MAX)
        {
            continue;
        }

        VolumeSlot& slot = m_slots[slotIndex];

        if(slot.seenFrame == m_frame)
        {
            // The same key twice (a duplicated id): the first one wins.
            continue;
        }

        slot.seenFrame = m_frame;
        const bool retire = retiring.contains(volume.key);

        if(!retire)
        {
            slot.last = volume;
            slot.retired = false;
        }

        // Frozen (§6.5): the level is loaded but inactive; its range and particles wait, nothing is dispatched or drawn.
        const auto [freezeFrom, freezeTo] = TestFreeze();

        if(volume.frozen || (&volume == &frameVolumes.front() && m_frame >= freezeFrom && m_frame < freezeTo))
        {
            slot.tier = MatterReference::Tier::Frozen;
            frozenVolumes.emplace(volume.key, true);
            ++m_statistics.tierCounts[static_cast<std::uint32_t>(MatterReference::Tier::Frozen)];
            continue;
        }

        // MP6 feedback 2: caps are authored up to the largest pool; the project's pool clamps them.
        const std::uint32_t capacity = std::clamp(volume.capacity, 64u, m_poolCapacity);

        if(slot.placed && slot.capacity != capacity)
        {
            m_ranges.Free(slot.base, slot.capacity);
            slot.placed = false;
        }

        if(!slot.placed)
        {
            if(const std::optional<std::uint32_t> base = m_ranges.Allocate(capacity))
            {
                slot.base = *base;
                slot.capacity = capacity;
                slot.placed = true;
                slot.resetPending = true;
            }
        }

        if(!slot.placed)
        {
            continue;
        }

        if(slot.resetPending)
        {
            resets.push_back(slotIndex);
            slot.resetPending = false;
            slot.parity = 0;
            slot.cameraValid = false;
            slot.pendingSeconds = 0.0f;
        }

        MatterVolumeGpu row;
        // Camera-relative: the box's world matrix with its translation made relative to this camera.
        Matrix4 world = volume.world;
        world.m[0][3] -= camera.x;
        world.m[1][3] -= camera.y;
        world.m[2][3] -= camera.z;
        StoreRows(row.localToWorld, world);
        StoreRows(row.worldToLocal, world.Inverse());
        row.slot = slotIndex;
        row.base = slot.base;
        row.capacity = slot.capacity;
        row.flags = (volume.edge & MatterGpu::VolumeFlags::EdgeMask) | (volume.airCoupling ? MatterGpu::VolumeFlags::AirCoupling : 0u) |
            (volume.halfResolution ? MatterGpu::VolumeFlags::Soft : 0u) | (retire ? MatterGpu::VolumeFlags::Retire : 0u);
        // MP2: the Matter draw mode's count heat.
        row.fill = slot.capacity > 0 ? static_cast<float>(slot.lastLive) / static_cast<float>(slot.capacity) : 0.0f;
        row.ambientWind[0] = m_input.ambientWind.x;
        row.ambientWind[1] = m_input.ambientWind.y;
        row.ambientWind[2] = m_input.ambientWind.z;
        row.importanceScale = std::exp2(std::clamp(volume.importanceBias, -8.0f, 8.0f));

        // The tier (§6.5): from last frame's view (on screen, projected size, camera inside), pinned tiers as authored.
        bool onScreen = true;
        bool cameraInside = false;
        float pixels = (std::numeric_limits<float>::max)();
        {
            const Matrix4 inverse = world.Inverse();
            cameraInside = std::abs(inverse.m[0][3]) <= 0.5f && std::abs(inverse.m[1][3]) <= 0.5f && std::abs(inverse.m[2][3]) <= 0.5f;

            if(m_lastCullValid)
            {
                int outside[6] = {0, 0, 0, 0, 0, 0};

                for(int corner = 0; corner < 8; ++corner)
                {
                    const float local[3] = {(corner & 1) ? 0.5f : -0.5f, (corner & 2) ? 0.5f : -0.5f, (corner & 4) ? 0.5f : -0.5f};
                    float point[3];

                    for(int axis = 0; axis < 3; ++axis)
                    {
                        const float* r = row.localToWorld[axis];
                        point[axis] = r[0] * local[0] + r[1] * local[1] + r[2] * local[2] + r[3] + (axis == 0 ? camera.x : axis == 1 ? camera.y : camera.z);
                    }

                    float clip[4];

                    for(int component = 0; component < 4; ++component)
                    {
                        const float* r = m_lastCull.m[component];
                        clip[component] = r[0] * point[0] + r[1] * point[1] + r[2] * point[2] + r[3];
                    }

                    outside[0] += clip[0] < -clip[3];
                    outside[1] += clip[0] > clip[3];
                    outside[2] += clip[1] < -clip[3];
                    outside[3] += clip[1] > clip[3];
                    outside[4] += clip[3] < 0.0f;
                    outside[5] += clip[2] > clip[3];
                }

                onScreen = std::none_of(std::begin(outside), std::end(outside), [](int count) { return count == 8; });
                // The box's bounding sphere (half its diagonal) over its centre's distance.
                float diagonal = 0.0f;

                for(int axis = 0; axis < 3; ++axis)
                {
                    const Vector3 column = Column(world, axis);
                    diagonal += column.x * column.x + column.y * column.y + column.z * column.z;
                }

                const float distance = std::sqrt(world.m[0][3] * world.m[0][3] + world.m[1][3] * world.m[1][3] + world.m[2][3] * world.m[2][3]);
                pixels = 0.5f * std::sqrt(diagonal) / (std::max)(distance, 1.0e-3f) * m_lastPixelScale;
            }
        }

        slot.tier = MatterReference::ChooseTier(volume.tier, false, onScreen, cameraInside, pixels, row.importanceScale);
        ++m_statistics.tierCounts[static_cast<std::uint32_t>(slot.tier)];
        // Seconds summed over the frames a tier skips (at most a quarter second: a hitch or a pause is not caught up).
        slot.pendingSeconds = (std::min)(slot.pendingSeconds + (std::max)(m_input.deltaSeconds, 0.0f), 0.25f);
        const bool steps = MatterReference::StepsThisFrame(slot.tier, m_frame, slotIndex) || (!resets.empty() && resets.back() == slotIndex) ||
            retire;

        if(steps)
        {
            row.flags |= MatterGpu::VolumeFlags::Step;
            row.deltaSeconds = slot.pendingSeconds;
            slot.pendingSeconds = 0.0f;
        }

        row.flags |= static_cast<std::uint32_t>(slot.tier) << MatterGpu::VolumeFlags::TierShift;
        row.tier = static_cast<std::uint32_t>(slot.tier);
        row.parity = slot.parity;
        row.time = m_time;
        row.gustStrength = m_input.gustStrength;

        // The camera's move since the volume last ran (its particles are relative to that camera).
        if(slot.cameraValid)
        {
            row.cameraDelta[0] = slot.camera.x - camera.x;
            row.cameraDelta[1] = slot.camera.y - camera.y;
            row.cameraDelta[2] = slot.camera.z - camera.z;
        }

        slot.camera = camera;
        slot.cameraValid = true;
        m_activeSlots.push_back(slotIndex);
        m_volumeRows.push_back(row);
        m_volumeBlend.push_back(0);
    }

    // Volumes no longer in the frame (unloaded, deleted): their ranges and slots go (nothing else moves).
    for(std::uint32_t index = 0; index < MatterGpu::MaximumVolumes; ++index)
    {
        VolumeSlot& slot = m_slots[index];

        if(slot.used && slot.seenFrame != m_frame)
        {
            if(slot.placed)
            {
                m_ranges.Free(slot.base, slot.capacity);
            }

            m_slotByKey.erase(slot.key);
            slot = VolumeSlot{};
        }
    }

    // The emitters' spawns this frame.
    std::unordered_map<std::uint64_t, std::uint32_t> activeByKey;

    for(std::uint32_t index = 0; index < m_activeSlots.size(); ++index)
    {
        activeByKey.emplace(m_slots[m_activeSlots[index]].key, index);
    }

    std::vector<MatterSpawnGpu> spawns;
    std::uint32_t spawnThreads = 0;
    // MP3: the emitter table, rebuilt (slots not seen this frame stay zero).
    m_emitterParams.assign((std::max)(m_emitterSlotsUsed, 1u), MatterEmitterParamsGpu{});
    const auto paramsOf = [this](std::uint32_t slot) -> MatterEmitterParamsGpu&
    {
        if(slot >= m_emitterParams.size())
        {
            m_emitterParams.resize(slot + 1);
        }

        return m_emitterParams[slot];
    };

    // MP3a: glint motes need AIR's mist; GlintMaximum live in all, shared by the aerosol emitters.
    const bool glints = m_mist.valid != 0 && air.valid != 0;
    std::uint32_t aerosolEmitters = 0;
    // MP4: Lift emitters' candidates this frame.
    std::uint32_t liftThreads = 0;

    for(const MatterEmitterInput& emitter : m_input.emitters)
    {
        if(emitter.substance < m_input.substances.size() && emitter.radiusMinimum < m_input.substances[emitter.substance].aerosolRadius)
        {
            ++aerosolEmitters;
        }
    }

    for(const MatterEmitterInput& emitter : m_input.emitters)
    {
        const auto volume = activeByKey.find(emitter.volumeKey);
        const bool frozen = frozenVolumes.contains(emitter.volumeKey);

        if((volume == activeByKey.end() && !frozen) || emitter.substance >= m_input.substances.size())
        {
            continue;
        }

        auto [state, inserted] = m_emitters.try_emplace(emitter.key);

        if(inserted)
        {
            if(m_freeEmitterSlots.empty())
            {
                m_emitters.erase(state);
                continue;
            }

            state->second.slot = m_freeEmitterSlots.back();
            m_freeEmitterSlots.pop_back();

            // MP6 feedback 3: back from a level that streamed out: its clock resumes.
            if(const auto parked = m_parkedClocks.find(emitter.key); parked != m_parkedClocks.end())
            {
                state->second.clock = parked->second.clock;
                state->second.clusterCarry = parked->second.clusterCarry;
                m_parkedClocks.erase(parked);
            }
        }

        state->second.seenFrame = m_frame;
        m_emitterSlotsUsed = (std::max)(m_emitterSlotsUsed, state->second.slot + 1);

        // A frozen volume's emitters keep their clock and slot and emit nothing.
        if(frozen)
        {
            continue;
        }

        // MP3: the emitter's row (camera-relative position, heating, distances, two-way).
        {
            MatterEmitterParamsGpu& params = paramsOf(state->second.slot);
            params.origin[0] = emitter.pose.m[0][3] - camera.x;
            params.origin[1] = emitter.pose.m[1][3] - camera.y;
            params.origin[2] = emitter.pose.m[2][3] - camera.z;
            params.airHeating = emitter.airHeating;
            params.foldDistance = emitter.foldDistance;
            params.fadeDistance = emitter.fadeDistance;
            params.parcelFoldSpeed = emitter.parcelFoldSpeed;
            params.flags = (emitter.twoWay ? MatterEmitterParamFlags::TwoWay : 0u) |
                (emitter.evictOldestAtCap ? MatterEmitterParamFlags::EvictOldest : 0u);
            params.heatExtent = emitter.shape == 1 ? (std::max)({emitter.halfExtents.x, emitter.halfExtents.y, emitter.halfExtents.z}) :
                emitter.shape == 2 ? emitter.radius : 0.0f;
        }

        ++m_statistics.activeEmitters;

        if(m_input.substances[emitter.substance].blend == 0)
        {
            m_volumeBlend[volume->second] = 1;
        }

        // A volume that does not simulate this frame spawns nothing; the clock gets the summed seconds when it next runs.
        const MatterVolumeGpu& row = m_volumeRows[volume->second];

        if((row.flags & MatterGpu::VolumeFlags::Step) == 0)
        {
            continue;
        }

        // MP3a: an aerosol emitter's glint motes, every simulated frame (the cloud outlives its spawns): GlintCandidates points near
        // the camera, as a companion emitter of the glint row with its own slot and its share of GlintMaximum.
        const MatterSubstanceGpu& emitted = m_input.substances[emitter.substance];

        if(glints && !emitter.liftFromSurfaces && emitter.radiusMinimum < emitted.aerosolRadius &&
            emitted.glintRow < m_input.substances.size() && spawnThreads < MatterGpu::MaximumSpawnsPerFrame)
        {
            auto [glintState, glintInserted] = m_emitters.try_emplace(emitter.key ^ 0x9E3779B97F4A7C15ull);
            bool slotted = true;

            if(glintInserted)
            {
                if(m_freeEmitterSlots.empty())
                {
                    m_emitters.erase(glintState);
                    slotted = false;
                }
                else
                {
                    glintState->second.slot = m_freeEmitterSlots.back();
                    m_freeEmitterSlots.pop_back();
                }
            }

            if(slotted)
            {
                glintState->second.seenFrame = m_frame;
                m_emitterSlotsUsed = (std::max)(m_emitterSlotsUsed, glintState->second.slot + 1);
                MatterSpawnGpu glint;
                // Candidates within GlintSourceRange of the emitter (its cloud is densest there), kept within GlintRange of the camera.
                glint.origin[0] = emitter.pose.m[0][3] - camera.x;
                glint.origin[1] = emitter.pose.m[1][3] - camera.y;
                glint.origin[2] = emitter.pose.m[2][3] - camera.z;
                glint.radius = MatterReference::GlintSourceRange;
                glint.direction[1] = 1.0f;
                glint.radiusMinimum = (std::max)(emitted.aerosolRadius, 1.0e-6f);
                glint.radiusMaximum = glint.radiusMinimum;
                glint.temperatureMinimum = m_input.ambientTemperature;
                glint.temperatureMaximum = m_input.ambientTemperature;
                glint.firstThread = spawnThreads;
                glint.count = (std::min)(MatterReference::GlintCandidates, MatterGpu::MaximumSpawnsPerFrame - spawnThreads);
                glint.substance = emitted.glintRow;
                glint.volume = volume->second;
                glint.emitterSlot = glintState->second.slot;
                glint.capacity = (std::max)(MatterReference::GlintMaximum / (std::max)(aerosolEmitters, 1u), 64u);
                glint.seed = static_cast<std::uint32_t>(emitter.key ^ (emitter.key >> 32)) ^ 0x68E31DA4u ^
                    static_cast<std::uint32_t>(m_frame * 0x9E3779B9u);
                spawns.push_back(glint);
                spawnThreads += glint.count;
            }
        }

        // MP4 (design §9 Lift): a Lift emitter tries LiftCandidates surface points in its shape each simulated frame (LiftMaximumPerFrame
        // in all) instead of emitting at its rate, in a game session only (it lifts from the session's accumulation).
        const bool lift = emitter.liftFromSurfaces;

        if(lift && (!m_input.surfacesLive || air.valid == 0 || liftThreads >= MatterReference::LiftMaximumPerFrame))
        {
            continue;
        }

        std::uint32_t count = lift ? (std::min)(MatterReference::LiftCandidates, MatterReference::LiftMaximumPerFrame - liftThreads) :
            MatterReference::AdvanceSpawnClock(state->second.clock, row.deltaSeconds, emitter.rate, emitter.burstCount,
                emitter.burstInterval, emitter.rateCap);

        // Clusters (§6.6): far from the camera, one spawned particle stands for N real ones (the remainder carries to later frames).
        const float dx = emitter.pose.m[0][3] - camera.x;
        const float dy = emitter.pose.m[1][3] - camera.y;
        const float dz = emitter.pose.m[2][3] - camera.z;
        const std::uint32_t multiplicity = lift ? 1u : MatterReference::ClusterMultiplicity(std::sqrt(dx * dx + dy * dy + dz * dz));

        if(multiplicity > 1)
        {
            const std::uint32_t real = count + state->second.clusterCarry;
            count = real / multiplicity;
            state->second.clusterCarry = real % multiplicity;
        }
        else
        {
            state->second.clusterCarry = 0;
        }

        count = (std::min)(count, MatterGpu::MaximumSpawnsPerFrame - spawnThreads);

        if(count == 0)
        {
            continue;
        }

        MatterSpawnGpu spawn;
        const Vector3 axes[3] = {Normalized(Column(emitter.pose, 0)), Normalized(Column(emitter.pose, 1)), Normalized(Column(emitter.pose, 2))};
        spawn.origin[0] = dx;
        spawn.origin[1] = dy;
        spawn.origin[2] = dz;
        const float halves[3] = {emitter.halfExtents.x, emitter.halfExtents.y, emitter.halfExtents.z};
        float* const axisRows[3] = {spawn.axisX, spawn.axisY, spawn.axisZ};

        for(int axis = 0; axis < 3; ++axis)
        {
            axisRows[axis][0] = axes[axis].x;
            axisRows[axis][1] = axes[axis].y;
            axisRows[axis][2] = axes[axis].z;
            axisRows[axis][3] = halves[axis];
        }

        const Vector3 local = Normalized(emitter.direction);
        const Vector3 direction = Normalized({axes[0].x * local.x + axes[1].x * local.y + axes[2].x * local.z,
            axes[0].y * local.x + axes[1].y * local.y + axes[2].y * local.z, axes[0].z * local.x + axes[1].z * local.y + axes[2].z * local.z});
        spawn.direction[0] = direction.x;
        spawn.direction[1] = direction.y;
        spawn.direction[2] = direction.z;
        spawn.direction[3] = std::cos(std::clamp(emitter.spreadDegrees, 0.0f, 180.0f) * 0.0174532925f);
        spawn.speedMinimum = emitter.speedMinimum;
        spawn.speedMaximum = (std::max)(emitter.speedMaximum, emitter.speedMinimum);
        spawn.radius = emitter.radius;
        spawn.shape = emitter.shape;
        spawn.temperatureMinimum = emitter.temperatureMinimum;
        spawn.temperatureMaximum = (std::max)(emitter.temperatureMaximum, emitter.temperatureMinimum);
        spawn.radiusMinimum = (std::max)(emitter.radiusMinimum, 1.0e-6f);
        spawn.radiusMaximum = (std::max)(emitter.radiusMaximum, spawn.radiusMinimum);
        spawn.firstThread = spawnThreads;
        spawn.count = count;
        spawn.substance = emitter.substance;
        spawn.volume = volume->second;
        spawn.emitterSlot = state->second.slot;
        spawn.capacity = emitter.capacity;
        spawn.seed = static_cast<std::uint32_t>(emitter.key ^ (emitter.key >> 32)) ^ static_cast<std::uint32_t>(m_frame * 0x9E3779B9u);
        spawn.multiplicity = multiplicity;
        // MP3 (steam): a two-way emitter's aerosols stay particles (parcels) until they slow down. MP4: a Lift emitter's candidates.
        spawn.spawnFlags = (lift ? MatterSpawnFlags::Lift : emitter.twoWay ? MatterSpawnFlags::Parcels : 0u) |
            (emitter.evictOldestAtCap ? MatterSpawnFlags::EvictOldest : 0u);

        // MP3c (MD22): the mist this frame's aerosols should carry (rate x dt) over what they carry physically (their expected mass).
        if(!lift && emitter.aerosolMassRate > 0.0f && emitter.substance < m_input.substances.size())
        {
            const MatterSubstanceGpu& emitted = m_input.substances[emitter.substance];
            const double physical = static_cast<double>(count) * multiplicity * MatterReference::ExpectedAerosolMass(spawn.radiusMinimum,
                spawn.radiusMaximum, emitted.aerosolRadius, emitted.density);

            if(physical > 0.0)
            {
                spawn.aerosolMassScale = static_cast<float>((std::min)(static_cast<double>(emitter.aerosolMassRate) * row.deltaSeconds /
                    physical, 1.0e12));
            }
        }

        // MP6 feedback: an emitter entry's mist density word is its cloud density limit (0: none; MatterUpdate.hlsl's aerosol fold).
        spawn.unfoldThreshold = lift ? 0.0f : emitter.aerosolDensityLimit;

        // MP4: few Lift candidates find a surface fast enough: they ask the eviction for a sixteenth of their count.
        m_volumeRows[volume->second].demand += lift ? (count + 15) / 16 : count;
        spawns.push_back(spawn);
        spawnThreads += count;
        liftThreads += lift ? count : 0u;
    }

    // MP3 (design 8.2): each Unfold volume running at Full tier near the camera tries UnfoldCandidates points (UnfoldMaximumPerFrame in
    // all), as a companion emitter of its unfold substance with its own slot. They need AIR's mist (and the source buffer to take the
    // mass from it).
    std::uint32_t unfoldThreads = 0;

    for(const MatterVolumeInput& input : m_input.volumes)
    {
        const auto volume = activeByKey.find(input.key);

        // MP6: the weather volume holds only its rain or snow (the scene's own volumes bead and unfold the mist).
        if(input.weather || input.unfoldRow >= m_input.substances.size() || volume == activeByKey.end() || !glints || !m_usesAirSources ||
            m_input.substances[input.unfoldRow].foldDensityPerKg <= 0.0f || spawnThreads >= MatterGpu::MaximumSpawnsPerFrame ||
            unfoldThreads >= MatterReference::UnfoldMaximumPerFrame)
        {
            continue;
        }

        const MatterVolumeGpu& row = m_volumeRows[volume->second];

        if((row.flags & MatterGpu::VolumeFlags::Step) == 0 || row.tier != static_cast<std::uint32_t>(MatterReference::Tier::Full))
        {
            continue;
        }

        // The box's centre within UnfoldRange of the camera plus its half diagonal.
        const auto lengthSquared = [](const Vector3& value) { return value.x * value.x + value.y * value.y + value.z * value.z; };
        const Vector3 centre = Column(input.world, 3);
        const float halfDiagonal = 0.5f * std::sqrt(lengthSquared(Column(input.world, 0)) + lengthSquared(Column(input.world, 1)) +
            lengthSquared(Column(input.world, 2)));
        const Vector3 toCamera{centre.x - camera.x, centre.y - camera.y, centre.z - camera.z};

        if(std::sqrt(lengthSquared(toCamera)) > MatterReference::UnfoldRange + halfDiagonal)
        {
            continue;
        }

        auto [unfoldState, inserted] = m_emitters.try_emplace(input.key ^ 0xC2B2AE3D27D4EB4Full);

        if(inserted)
        {
            if(m_freeEmitterSlots.empty())
            {
                m_emitters.erase(unfoldState);
                continue;
            }

            unfoldState->second.slot = m_freeEmitterSlots.back();
            m_freeEmitterSlots.pop_back();
        }

        unfoldState->second.seenFrame = m_frame;
        m_emitterSlotsUsed = (std::max)(m_emitterSlotsUsed, unfoldState->second.slot + 1);
        paramsOf(unfoldState->second.slot);
        const MatterSubstanceGpu& unfolded = m_input.substances[input.unfoldRow];
        MatterSpawnGpu spawn;
        spawn.radius = MatterReference::UnfoldRange;
        spawn.direction[1] = 1.0f;
        // Just above the substance's aerosol size (so they do not fold straight back), up to UnfoldRadiusRatio times it.
        spawn.radiusMinimum = (std::max)(unfolded.aerosolRadius * 1.05f, 20.0e-6f);
        spawn.radiusMaximum = (std::max)(unfolded.aerosolRadius * MatterReference::UnfoldRadiusRatio, spawn.radiusMinimum);
        spawn.temperatureMinimum = m_input.ambientTemperature;
        spawn.temperatureMaximum = m_input.ambientTemperature;
        spawn.firstThread = spawnThreads;
        spawn.count = (std::min)({MatterReference::UnfoldCandidates, MatterGpu::MaximumSpawnsPerFrame - spawnThreads,
            MatterReference::UnfoldMaximumPerFrame - unfoldThreads});
        spawn.substance = input.unfoldRow;
        spawn.volume = volume->second;
        spawn.emitterSlot = unfoldState->second.slot;
        spawn.capacity = MatterReference::UnfoldCapacity;
        spawn.seed = static_cast<std::uint32_t>(input.key ^ (input.key >> 32)) ^ 0x27D4EB2Fu ^ static_cast<std::uint32_t>(m_frame * 0x9E3779B9u);
        spawn.unfoldThreshold = input.unfoldThreshold;
        spawn.spawnFlags = MatterSpawnFlags::Unfold;
        m_volumeRows[volume->second].demand += spawn.count;
        spawns.push_back(spawn);
        spawnThreads += spawn.count;
        unfoldThreads += spawn.count;
    }

    // MP4 (MD17, MD21): each volume whose mist settles and condenses tries MistDepositCandidates cells of its box each simulated frame
    // (MistDepositMaximumPerFrame in all), as a companion emitter of its deposit substance (the beaded drops), in a game session only.
    std::uint32_t mistThreads = 0;

    for(const MatterVolumeInput& input : m_input.volumes)
    {
        const auto volume = activeByKey.find(input.key);

        if(!m_input.surfacesLive || input.mistDepositRow >= m_input.substances.size() || volume == activeByKey.end() || !glints ||
            !m_usesAirSources || m_input.substances[input.mistDepositRow].foldDensityPerKg <= 0.0f ||
            spawnThreads >= MatterGpu::MaximumSpawnsPerFrame || mistThreads >= MatterReference::MistDepositMaximumPerFrame)
        {
            continue;
        }

        const MatterVolumeGpu& row = m_volumeRows[volume->second];

        if((row.flags & MatterGpu::VolumeFlags::Step) == 0)
        {
            continue;
        }

        auto [mistState, inserted] = m_emitters.try_emplace(input.key ^ 0x165667B19E3779F9ull);

        if(inserted)
        {
            if(m_freeEmitterSlots.empty())
            {
                m_emitters.erase(mistState);
                continue;
            }

            mistState->second.slot = m_freeEmitterSlots.back();
            m_freeEmitterSlots.pop_back();
        }

        mistState->second.seenFrame = m_frame;
        m_emitterSlotsUsed = (std::max)(m_emitterSlotsUsed, mistState->second.slot + 1);
        paramsOf(mistState->second.slot);
        MatterSpawnGpu spawn;
        spawn.direction[1] = 1.0f;
        spawn.radiusMinimum = MatterReference::BeadRadius;
        spawn.radiusMaximum = MatterReference::BeadRadius;
        spawn.temperatureMinimum = m_input.ambientTemperature;
        spawn.temperatureMaximum = m_input.ambientTemperature;
        spawn.firstThread = spawnThreads;
        spawn.count = (std::min)({MatterReference::MistDepositCandidates, MatterGpu::MaximumSpawnsPerFrame - spawnThreads,
            MatterReference::MistDepositMaximumPerFrame - mistThreads});
        spawn.substance = input.mistDepositRow;
        spawn.volume = volume->second;
        spawn.emitterSlot = mistState->second.slot;
        spawn.capacity = MatterReference::MistDepositCapacity;
        spawn.seed = static_cast<std::uint32_t>(input.key ^ (input.key >> 32)) ^ 0x61C88647u ^ static_cast<std::uint32_t>(m_frame * 0x9E3779B9u);
        spawn.spawnFlags = MatterSpawnFlags::MistDeposit;
        // Each candidate stands for the box's AIR cells over the candidates (a cell is tried that seldom), so a cell's mist leaves at
        // the rate the shader states whatever the count.
        const Vector3 axisX = Column(input.world, 0);
        const Vector3 axisY = Column(input.world, 1);
        const Vector3 axisZ = Column(input.world, 2);
        const float boxVolume = std::fabs(axisX.x * (axisY.y * axisZ.z - axisY.z * axisZ.y) - axisX.y * (axisY.x * axisZ.z - axisY.z * axisZ.x) +
            axisX.z * (axisY.x * axisZ.y - axisY.y * axisZ.x));
        const float cellVolume = air.cellSize * air.cellSize * air.cellSize;
        spawn.candidateWeight = std::clamp(cellVolume > 0.0f ? boxVolume / (cellVolume * float(spawn.count)) : 1.0f, 0.01f, 4096.0f);
        m_volumeRows[volume->second].demand += 16;
        spawns.push_back(spawn);
        spawnThreads += spawn.count;
        mistThreads += spawn.count;
    }

    // A companion emitter slot for a volume (its key mixed with `salt`), kept while it is used each frame; UINT32_MAX when none is free.
    const auto companionSlot = [&](std::uint64_t key) -> std::uint32_t
    {
        auto [entry, inserted] = m_emitters.try_emplace(key);

        if(inserted)
        {
            if(m_freeEmitterSlots.empty())
            {
                m_emitters.erase(entry);
                return UINT32_MAX;
            }

            entry->second.slot = m_freeEmitterSlots.back();
            m_freeEmitterSlots.pop_back();
        }

        entry->second.seenFrame = m_frame;
        m_emitterSlotsUsed = (std::max)(m_emitterSlotsUsed, entry->second.slot + 1);
        paramsOf(entry->second.slot);
        return entry->second.slot;
    };

    // MP6 (design §11): the weather volume's rain or snow, at the rate of the frame's precipitation (MatterReference::PlanWeather: the
    // real flux over its roof, a particle budget growing with the rate, clusters beyond the near range). A new weather volume is filled
    // whole on its first frame (a Prime entry), so the rain does not start at its roof.
    m_statistics.weatherKind = 0;
    m_statistics.weatherMmPerHour = 0.0f;
    m_statistics.weatherTarget = 0;
    m_statistics.weatherLive = 0;
    m_statistics.weatherRealPerDrop = 0.0f;
    const auto weatherVolume = m_weatherKey != 0 ? activeByKey.find(m_weatherKey) : activeByKey.end();
    const std::uint32_t weatherRow = m_input.weatherKind == static_cast<std::uint32_t>(MatterReference::Precipitation::Snow) ?
        m_input.weatherSnowRow : m_input.weatherRainRow;

    if(weatherVolume != activeByKey.end() && m_input.weatherKind != 0 && weatherRow < m_input.substances.size() &&
        spawnThreads < MatterGpu::MaximumSpawnsPerFrame && (m_volumeRows[weatherVolume->second].flags & MatterGpu::VolumeFlags::Step) != 0)
    {
        const auto kind = static_cast<MatterReference::Precipitation>(m_input.weatherKind);
        const VolumeSlot& slot = m_slots[m_volumeRows[weatherVolume->second].slot];
        const MatterReference::PrecipitationSpawn fall = MatterReference::DescribePrecipitation(kind, m_input.weatherMmPerHour,
            m_input.weatherTemperature, m_input.substances[weatherRow].density);
        const float fallHeight = 0.5f * MatterReference::WeatherVolumeSize[1] + 2.0f;
        MatterReference::WeatherPlan plan = MatterReference::PlanWeather(fall, slot.capacity, fallHeight);
        const bool prime = m_weatherPrimedKey != m_weatherKey;

        // Open loop: the plan's rate holds the target on average (a feedback on the live count would lag a drop's whole fall and
        // oscillate). Sheltered columns and roofs only lower the count; the cap bounds it.
        if(prime)
        {
            m_weatherPrimedKey = m_weatherKey;
            m_weatherCarry = 0.0;
        }

        const float weight = MatterReference::MeanWeatherSpawnWeight(0.5f * MatterReference::WeatherVolumeSize[0],
            0.5f * MatterReference::WeatherVolumeSize[2]);
        std::uint32_t count = 0;
        double realPerThread = plan.realPerThread;

        if(prime)
        {
            // The volume's steady count spread through it: the real drops in its air over the threads.
            count = static_cast<std::uint32_t>((std::min)(double(plan.target) / (std::max)(double(weight), 0.05),
                double(MatterGpu::MaximumSpawnsPerFrame - spawnThreads)));
            const double volumeAir = double(MatterReference::WeatherVolumeSize[0]) * MatterReference::WeatherVolumeSize[1] *
                MatterReference::WeatherVolumeSize[2];
            realPerThread = count > 0 ? fall.concentration * volumeAir * weight / double(count) : 1.0;
        }
        else
        {
            m_weatherCarry += plan.threadsPerSecond * double(m_volumeRows[weatherVolume->second].deltaSeconds);
            count = static_cast<std::uint32_t>((std::min)(std::floor(m_weatherCarry), double(MatterGpu::MaximumSpawnsPerFrame - spawnThreads)));
            m_weatherCarry = (std::min)(m_weatherCarry - double(count), 1.0e4);
        }

        m_weatherFall = Normalized(Vector3{m_input.ambientWind.x, -(std::max)(fall.meanSpeed, 0.1f), m_input.ambientWind.z});
        const std::uint32_t weatherSlot = companionSlot(m_weatherKey ^ 0x5EA7B0A7D1CEull);

        if(count > 0 && weatherSlot != UINT32_MAX)
        {
            MatterSpawnGpu spawn;
            spawn.direction[1] = -1.0f;
            spawn.shape = m_input.weatherKind;
            spawn.radius = MatterReference::WeatherNearRange;
            spawn.radiusMinimum = fall.diameterMinimum;
            spawn.radiusMaximum = fall.diameterMaximum;
            spawn.unfoldThreshold = fall.slope;
            spawn.speedMinimum = fall.wetness;
            spawn.speedMaximum = fall.speedMaximum;
            spawn.candidateWeight = static_cast<float>(realPerThread);
            spawn.temperatureMinimum = m_input.weatherTemperature;
            spawn.temperatureMaximum = m_input.weatherTemperature;
            spawn.firstThread = spawnThreads;
            spawn.count = count;
            spawn.substance = weatherRow;
            spawn.volume = weatherVolume->second;
            spawn.emitterSlot = weatherSlot;
            spawn.capacity = slot.capacity;
            spawn.seed = static_cast<std::uint32_t>(m_weatherKey ^ (m_weatherKey >> 32)) ^ 0x3C6EF372u ^
                static_cast<std::uint32_t>(m_frame * 0x9E3779B9u);
            spawn.spawnFlags = MatterSpawnFlags::Weather | (prime ? MatterSpawnFlags::Prime : 0u);
            m_volumeRows[weatherVolume->second].demand += count;
            spawns.push_back(spawn);
            spawnThreads += count;
        }

        m_statistics.weatherKind = m_input.weatherKind;
        m_statistics.weatherMmPerHour = m_input.weatherMmPerHour;
        m_statistics.weatherTarget = plan.target;
        m_statistics.weatherLive = slot.lastLive;
        m_statistics.weatherRealPerDrop = static_cast<float>(plan.realPerThread);
    }
    else if(m_weatherKey == 0)
    {
        m_weatherPrimedKey = 0;
    }

    // MP6 (design 12.2, Save State): saved particles go back into their volume once it runs, RestorePerFrame a frame, each its own
    // entry (one thread), on a companion emitter slot of the volume (its cap: the volume's).
    constexpr std::uint32_t RestorePerFrame = 2048;
    std::uint32_t restoredThisFrame = 0;

    for(auto saved = m_restoreQueue.begin(); saved != m_restoreQueue.end() && restoredThisFrame < RestorePerFrame;)
    {
        const auto volume = activeByKey.find(saved->key);

        if(volume == activeByKey.end() || (m_volumeRows[volume->second].flags & MatterGpu::VolumeFlags::Step) == 0)
        {
            ++saved;
            continue;
        }

        const VolumeSlot& slot = m_slots[m_volumeRows[volume->second].slot];
        const std::uint32_t restoreSlot = companionSlot(saved->key ^ 0x7E57085EDull);

        if(restoreSlot == UINT32_MAX)
        {
            break;
        }

        while(!saved->particles.empty() && restoredThisFrame < RestorePerFrame && spawnThreads < MatterGpu::MaximumSpawnsPerFrame)
        {
            const MatterSavedParticle& particle = saved->particles.back();

            if(particle.substance < m_input.substances.size())
            {
                MatterSpawnGpu spawn;
                spawn.origin[0] = particle.position[0] - camera.x;
                spawn.origin[1] = particle.position[1] - camera.y;
                spawn.origin[2] = particle.position[2] - camera.z;
                spawn.direction[0] = particle.velocity[0];
                spawn.direction[1] = particle.velocity[1];
                spawn.direction[2] = particle.velocity[2];
                spawn.radiusMinimum = particle.radius;
                spawn.radiusMaximum = particle.aux;
                spawn.temperatureMinimum = particle.temperature;
                spawn.unfoldThreshold = particle.mass;
                spawn.candidateWeight = particle.age;
                spawn.multiplicity = particle.multiplicity;
                spawn.shape = particle.flags;
                std::uint32_t slideBits = particle.slideNormal;
                std::memcpy(&spawn.speedMaximum, &slideBits, sizeof(slideBits));
                spawn.seed = particle.seed;
                spawn.substance = particle.substance;
                spawn.firstThread = spawnThreads;
                spawn.count = 1;
                spawn.volume = volume->second;
                spawn.emitterSlot = restoreSlot;
                spawn.capacity = slot.capacity;
                spawn.spawnFlags = MatterSpawnFlags::Restore;
                spawns.push_back(spawn);
                ++spawnThreads;
                ++restoredThisFrame;
                ++m_statistics.restored;
            }

            saved->particles.pop_back();
        }

        m_volumeRows[volume->second].demand += restoredThisFrame;
        saved = saved->particles.empty() ? m_restoreQueue.erase(saved) : saved + 1;
    }

    m_emitterParams.resize((std::max)(m_emitterSlotsUsed, 1u));

    // Emitters gone from the frame free their slot (reused last: the slot's particles may still be alive).
    for(auto entry = m_emitters.begin(); entry != m_emitters.end();)
    {
        if(entry->second.seenFrame != m_frame)
        {
            m_freeEmitterSlots.insert(m_freeEmitterSlots.begin(), entry->second.slot);
            ParkEmitterClock(entry->first, entry->second);
            entry = m_emitters.erase(entry);
        }
        else
        {
            ++entry;
        }
    }

    if(m_activeSlots.empty())
    {
        return false;
    }

    // The frame's rows and constants. MP5: the ember lights' intensities need the blackbody table (otherwise uploaded by the frame's
    // light pass, after this).
    if(m_emberLights > 0)
    {
        UploadBlackbody(list, upload);
    }

    m_simulatedParity = m_parity;
    MatterGlobalsGpu globals = BaseGlobals();
    // MP6: the shelter grid the last prepare wrote (the weather drops' cover and spawn test).
    ApplyWeatherGlobals(globals, m_weatherKey != 0 ? m_weatherRead : WeatherGrid{});
    m_statistics.spawnThreads = spawnThreads;
    m_statistics.emitterSlots = m_emitterSlotsUsed;
    globals.spawnThreads = spawnThreads;
    globals.spawnEntries = static_cast<std::uint32_t>(spawns.size());
    globals.frameSeed = static_cast<std::uint32_t>(m_frame);
    globals.deltaSeconds = (std::max)(m_input.deltaSeconds, 0.0f);
    globals.air = air;
    m_statistics.airSources = m_usesAirSources && m_sourcesApplied && air.valid != 0;
    globals.airSources = m_statistics.airSources ? m_sources.GetUAVDescriptorIndex() : UINT32_MAX;
    globals.mistPiece0 = m_mist.valid != 0 && air.valid != 0 ? m_mist.piece0Index : UINT32_MAX;
    globals.mistPiece1 = m_mist.valid != 0 && air.valid != 0 ? m_mist.piece1Index : UINT32_MAX;
    globals.indoorFill = IndoorFill();
    globals.lightCacheReference = MistLightingModel::AmbientLegacy() ? 0u : 1u;
    // AIR humidity H2: water's folds, unfolds, condensation and evaporation use AIR's humidity while it has some (and its sources apply).
    const bool humidity = m_mist.valid != 0 && air.valid != 0 && m_mist.humidity0Index != UINT32_MAX && globals.airSources != UINT32_MAX;
    globals.humidity0 = humidity ? m_mist.humidity0Index : UINT32_MAX;
    globals.humidity1 = humidity ? m_mist.humidity1Index : UINT32_MAX;
    globals.ambientVapor = m_mist.ambientVaporDensity;
    // AIR humidity H3: AIR's surface skin lists the water it condenses for CSMatterSkinDeposit (a game session with a water substance).
    m_skinWaterRow = humidity && m_mist.skinDeposits != 0 && m_mist.skinListIndex != UINT32_MAX ? SkinWaterRow() : MatterGpu::NoRow;
    globals.skinCondense = m_skinWaterRow != MatterGpu::NoRow ? 1u : 0u;
    // MP4: the surfaces (deposits, marks, lifts, mist deposits).
    globals.surfaces = m_surfaces.GetUAVDescriptorIndex();
    globals.decalQueue = WantsDecalQueue() ? m_decalQueue : UINT32_MAX;
    globals.accumulationPool = m_accumulationPool;
    globals.accumulationHash = m_accumulationPool != UINT32_MAX ? m_accumulationHash : UINT32_MAX;
    globals.accumulationProbe = m_accumulationProbe;
    globals.accumulationMask = m_accumulationMask;
    globals.surfaceFlags = m_input.surfacesLive ? MatterSurfaceFlags::Live : 0u;
    // MP5: the ember lights (MatterEmbers.hlsl reads the glow's render scale as the light pass does).
    const bool embers = m_emberLights > 0;
    globals.embers = embers ? m_embers.GetUAVDescriptorIndex() : UINT32_MAX;
    globals.emberLights = embers ? m_emberLights : 0u;
    globals.emissionScale = m_emberEmissionScale * TestEmberGain();
    m_statistics.emberLights = m_emberLights;
    m_statistics.audioLive = m_input.audioLive;
    globals.temperatureBoxFirst = static_cast<std::uint32_t>(m_emitterParams.size());
    globals.temperatureBoxCount = static_cast<std::uint32_t>((std::min)(m_input.temperatureBoxes.size(),
        std::size_t(MatterReference::TemperatureBoxes)));

    for(std::uint32_t box = 0; box < globals.temperatureBoxCount; ++box)
    {
        const MatterTemperatureBox& input = m_input.temperatureBoxes[box];
        const float minimum[3] = {input.minimum.x - camera.x, input.minimum.y - camera.y, input.minimum.z - camera.z};
        const float maximum[3] = {input.maximum.x - camera.x, input.maximum.y - camera.y, input.maximum.z - camera.z};
        m_emitterParams.push_back(MatterTemperatureBoxRow(minimum, maximum, input.kelvin));
    }

    m_statistics.surfacesLive = m_input.surfacesLive;
    m_previousCamera = camera;
    m_previousCameraValid = true;

    // The previous frame's depth snapshot (written on the frame list last frame), mapped from this camera's relative positions.
    const Snapshot& snapshot = m_snapshots[m_parity ^ 1u];

    if(snapshot.texture && snapshot.frame + 1 == m_frame)
    {
        const Vector3 offset{camera.x - snapshot.camera.x, camera.y - snapshot.camera.y, camera.z - snapshot.camera.z};
        const Matrix4 viewProjection = snapshot.drawViewProjection * Matrix4::Translation(offset);
        globals.snapshotViewProjection = viewProjection;
        globals.snapshotInverseViewProjection = viewProjection.Inverse();
        globals.snapshotCamera[0] = -offset.x;
        globals.snapshotCamera[1] = -offset.y;
        globals.snapshotCamera[2] = -offset.z;
        globals.snapshotSize[0] = m_snapshotWidth;
        globals.snapshotSize[1] = m_snapshotHeight;
        globals.depthSnapshot = snapshot.srv;
        globals.materialSnapshot = snapshot.materialValid ? snapshot.materialSrv : UINT32_MAX;
        globals.snapshotValid = 1;
    }

    std::vector<MatterSubstanceGpu> substances = m_input.substances;

    // MP4: each row's impact mark template (Engine registered it) and size.
    for(std::size_t row = 0; row < substances.size() && row < m_input.marks.size(); ++row)
    {
        substances[row].markTemplate = m_input.marks[row].templateID;
        substances[row].markSize = m_input.marks[row].size;
    }

    if(substances.empty())
    {
        substances.emplace_back();
    }

    const D3D12_GPU_VIRTUAL_ADDRESS globalsAddress = upload.Allocate(&globals, sizeof(globals), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
    const D3D12_GPU_VIRTUAL_ADDRESS volumes = upload.Allocate(m_volumeRows.data(), m_volumeRows.size() * sizeof(MatterVolumeGpu), 16);
    m_substanceAddress = upload.Allocate(substances.data(), substances.size() * sizeof(MatterSubstanceGpu), 16);
    const D3D12_GPU_VIRTUAL_ADDRESS spawnAddress = spawns.empty() ? volumes :
        upload.Allocate(spawns.data(), spawns.size() * sizeof(MatterSpawnGpu), 16);
    m_emitterParamsAddress = upload.Allocate(m_emitterParams.data(), m_emitterParams.size() * sizeof(MatterEmitterParamsGpu), 16);

    if(globalsAddress == 0 || volumes == 0 || m_substanceAddress == 0 || spawnAddress == 0 || m_emitterParamsAddress == 0)
    {
        return false;
    }

    // Nothing else records on `list` between the transitions below, and the work ends with the arguments in COMMON.
    m_arguments.AssumeDecayedToCommon();
    TransitionArguments(list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    // The root signatures index the shader-visible heap directly (the pool's raw UAVs): it is bound before any of them.
    ID3D12DescriptorHeap* heaps[] = {heap.GetHeap()};
    list->SetDescriptorHeaps(1, heaps);
    const auto bind = [&](const ComputePipeline& pipeline)
    {
        pipeline.Bind(list);
        list->SetComputeRootConstantBufferView(0, globalsAddress);
        list->SetComputeRootShaderResourceView(1, volumes);
        list->SetComputeRootShaderResourceView(2, m_substanceAddress);
        list->SetComputeRootShaderResourceView(3, spawnAddress);
        list->SetComputeRootShaderResourceView(5, m_emitterParamsAddress);
    };
    std::uint32_t dispatches = 0;
    constexpr std::uint32_t SurfaceClearGroups = (MatterGpu::Surface::ClearWords + Threads - 1) / Threads;
    m_surfaces.AssumeDecayedToCommon();
    m_surfaces.Transition(list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    // MP4: the surface buffer starts cleared (afterwards each frame clears it after its copy, so the hero rays' deposits, recorded on
    // the frame list after this, are merged and read back with the next frame's).
    if(!m_surfacesCleared)
    {
        bind(m_surfaceClearPipeline);
        list->Dispatch(SurfaceClearGroups, 1, 1);
        UnorderedAccessBarrier(list);
        m_surfacesCleared = true;
        ++dispatches;
    }

    // MP5: the impact audio buffer likewise (afterwards cleared after each frame's copy). It holds stale sums while audio was off.
    constexpr std::uint32_t AudioClearGroups = (MatterGpu::Audio::ClearWords + Threads - 1) / Threads;
    m_audio.AssumeDecayedToCommon();
    m_audio.Transition(list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    if(m_input.audioLive && !m_audioCleared)
    {
        bind(m_audioClearPipeline);
        list->Dispatch(AudioClearGroups, 1, 1);
        UnorderedAccessBarrier(list);
        m_audioCleared = true;
        ++dispatches;
    }

    if(!m_input.audioLive)
    {
        m_audioCleared = false;
    }

    for(std::uint32_t slotIndex : resets)
    {
        const std::uint32_t constants[4] = {slotIndex, m_slots[slotIndex].base, m_slots[slotIndex].capacity, 0};
        bind(m_resetPipeline);
        list->SetComputeRoot32BitConstants(4, 4, constants, 0);
        list->Dispatch((m_slots[slotIndex].capacity + 255) / 256, 1, 1);
        ++dispatches;
    }

    if(!resets.empty())
    {
        UnorderedAccessBarrier(list);
    }

    bind(m_argumentsPipeline);
    list->Dispatch(1, 1, 1);
    UnorderedAccessBarrier(list);
    TransitionArguments(list, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    bind(m_updatePipeline);
    list->ExecuteIndirect(m_dispatchSignature.Get(), 1, m_arguments.GetResource(), MatterGpu::UpdateArgumentsOffset, nullptr, 0);
    UnorderedAccessBarrier(list);
    dispatches += 2;

    // The hero rays' and splashes' dispatches (MP1).
    TransitionArguments(list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    bind(m_countersPipeline);
    list->Dispatch(1, 1, 1);
    UnorderedAccessBarrier(list);
    ++dispatches;

    if(spawnThreads > 0)
    {
        bind(m_emitPipeline);
        list->Dispatch((spawnThreads + Threads - 1) / Threads, 1, 1);
        UnorderedAccessBarrier(list);
        ++dispatches;
    }

    if(m_shatter)
    {
        TransitionArguments(list, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
        bind(m_splashPipeline);
        list->ExecuteIndirect(m_dispatchSignature.Get(), 1, m_arguments.GetResource(), MatterGpu::SplashArgumentsOffset, nullptr, 0);
        UnorderedAccessBarrier(list);
        TransitionArguments(list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ++dispatches;
    }

    // AIR humidity H3: the water AIR's surface skin condensed (listed by AIR's steps on this list, earlier), then its list emptied.
    if(m_skinWaterRow != MatterGpu::NoRow)
    {
        const std::uint32_t take[4] = {m_mist.skinListIndex, m_skinWaterRow, 0u, 0u};
        bind(m_skinDepositPipeline);
        list->SetComputeRoot32BitConstants(4, 4, take, 0);
        list->Dispatch((SkinListCapacity + Threads - 1) / Threads, 1, 1);
        UnorderedAccessBarrier(list);
        const std::uint32_t empty[4] = {m_mist.skinListIndex, m_skinWaterRow, 1u, 0u};
        list->SetComputeRoot32BitConstants(4, 4, empty, 0);
        list->Dispatch(1, 1, 1);
        UnorderedAccessBarrier(list);
        dispatches += 2;
    }

    // MP4: the frame's deposits become splat records.
    bind(m_surfaceMergePipeline);
    list->Dispatch(MatterGpu::Surface::DepositSlots / Threads, 1, 1);
    UnorderedAccessBarrier(list);
    ++dispatches;

    bind(m_postPipeline);
    list->Dispatch(1, 1, 1);
    ++dispatches;

    // MP5 (MD9): the ember lights from the particles live after the emit, into the record set no earlier frame may still read (the
    // other one holds the newest set an earlier recording wrote, which this frame's light table publication copies).
    int emberSet = -1;

    if(embers)
    {
        const ID3D12Resource* published = EmberRecordsForPublication(m_emberLights, m_emberSerial);
        emberSet = published == m_emberRecords[0].GetResource() ? 1 : 0;
        constexpr std::uint32_t EmberClearGroups = (MatterGpu::Ember::ClearWords + Threads - 1) / Threads;
        m_embers.AssumeDecayedToCommon();
        m_embers.Transition(list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        UnorderedAccessBarrier(list);
        bind(m_emberClearPipeline);
        list->Dispatch(EmberClearGroups, 1, 1);
        UnorderedAccessBarrier(list);
        TransitionArguments(list, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
        bind(m_emberBinPipeline);
        list->ExecuteIndirect(m_dispatchSignature.Get(), 1, m_arguments.GetResource(), MatterGpu::NextArgumentsOffset, nullptr, 0);
        UnorderedAccessBarrier(list);
        bind(m_emberSelectPipeline);
        const std::uint32_t constants[4] = {m_emberRecords[emberSet].GetUAVDescriptorIndex(), 0, 0, 0};
        list->SetComputeRoot32BitConstants(4, 4, constants, 0);
        list->Dispatch(1, 1, 1);
        UnorderedAccessBarrier(list);
        m_emberRecordSerial[emberSet] = m_emberSerial;
        m_emberRecordLights[emberSet] = m_emberLights;
        m_emberRecordWritten[emberSet] = true;
        dispatches += 4;
    }

    TransitionArguments(list, D3D12_RESOURCE_STATE_COPY_SOURCE);

    if(frameIndex < m_readbacks.size())
    {
        list->CopyBufferRegion(m_statisticsReadback.Get(), std::uint64_t(frameIndex) * MatterGpu::ReadbackBytes, m_arguments.GetResource(),
            MatterGpu::StatisticsOffset, MatterGpu::StatisticsBytes);
        list->CopyBufferRegion(m_statisticsReadback.Get(), std::uint64_t(frameIndex) * MatterGpu::ReadbackBytes + MatterGpu::StatisticsBytes,
            m_arguments.GetResource(), MatterGpu::SourceStatisticsOffset, MatterGpu::SourceStatisticsBytes);
        ReadbackSlot& readback = m_readbacks[frameIndex];
        readback.pending = true;
        readback.slots.clear();
        readback.tiers.clear();

        for(std::uint32_t slotIndex : m_activeSlots)
        {
            readback.slots.emplace_back(slotIndex, m_slots[slotIndex].key);
            readback.tiers.push_back(static_cast<std::uint32_t>(m_slots[slotIndex].tier));
        }

        // MP4: the surface header, and on a live frame the record ring; then the buffer is cleared for the next frame.
        m_surfaces.Transition(list, D3D12_RESOURCE_STATE_COPY_SOURCE);
        const std::uint64_t surfaceSlot = std::uint64_t(frameIndex) * MatterGpu::Surface::ReadbackBytes;
        list->CopyBufferRegion(m_surfaceReadback.Get(), surfaceSlot, m_surfaces.GetResource(), 0, MatterGpu::Surface::HeaderBytes);
        readback.surfaces = true;
        readback.surfaceRecords = m_input.surfacesLive;

        if(m_input.surfacesLive)
        {
            list->CopyBufferRegion(m_surfaceReadback.Get(), surfaceSlot + MatterGpu::Surface::HeaderBytes, m_surfaces.GetResource(),
                MatterGpu::Surface::RecordOffset, std::uint64_t(MatterGpu::Surface::RecordCapacity) * MatterGpu::Surface::RecordStride);
        }

        m_surfaces.Transition(list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        // MP5: the ember header and the impact audio buffer (this frame's impacts, with the hero rays' of the frame before).
        const std::uint64_t eventSlot = std::uint64_t(frameIndex) * EventReadbackBytes;
        readback.embers = embers;
        readback.audio = m_input.audioLive && m_audioCleared;
        readback.seconds = (std::max)(m_input.deltaSeconds, 0.0f);
        readback.cameraCell[0] = static_cast<std::int32_t>(std::floor(camera.x / MatterGpu::Audio::CellSize));
        readback.cameraCell[1] = static_cast<std::int32_t>(std::floor(camera.y / MatterGpu::Audio::CellSize));
        readback.cameraCell[2] = static_cast<std::int32_t>(std::floor(camera.z / MatterGpu::Audio::CellSize));

        if(embers)
        {
            m_embers.Transition(list, D3D12_RESOURCE_STATE_COPY_SOURCE);
            list->CopyBufferRegion(m_eventReadback.Get(), eventSlot, m_embers.GetResource(), 0, MatterGpu::Ember::HeaderBytes);
        }

        if(readback.audio)
        {
            m_audio.Transition(list, D3D12_RESOURCE_STATE_COPY_SOURCE);
            list->CopyBufferRegion(m_eventReadback.Get(), eventSlot + MatterGpu::Ember::HeaderBytes, m_audio.GetResource(), 0,
                MatterGpu::Audio::ReadbackBytes);
            m_audio.Transition(list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
    }

    bind(m_surfaceClearPipeline);
    list->Dispatch(SurfaceClearGroups, 1, 1);
    ++dispatches;

    if(m_input.audioLive)
    {
        bind(m_audioClearPipeline);
        list->Dispatch(AudioClearGroups, 1, 1);
        ++dispatches;
    }

    if(embers)
    {
        m_embers.Transition(list, D3D12_RESOURCE_STATE_COMMON);
    }

    m_audio.Transition(list, D3D12_RESOURCE_STATE_COMMON);
    m_surfaces.Transition(list, D3D12_RESOURCE_STATE_COMMON);
    TransitionArguments(list, D3D12_RESOURCE_STATE_COMMON);
    // Either queue: buffers decay to COMMON when this list's submission completes, and the frame list's work below starts there.
    (void)computeQueue;
    m_volumeAddress = volumes;
    m_parity ^= 1u;

    // Every dispatched volume's particles now sit in its other list.
    for(std::uint32_t slotIndex : m_activeSlots)
    {
        m_slots[slotIndex].parity ^= 1u;
    }

    m_simulated = true;
    m_statistics.frames += 1;
    m_statistics.dispatchesLastFrame = dispatches;
    m_statistics.activeVolumes = static_cast<std::uint32_t>(m_activeSlots.size());
    m_statistics.reserved = m_ranges.Reserved();
    m_statistics.capacity = m_poolCapacity;
    m_statistics.gpuBytes = m_gpuBytes;
    return true;
}

void MatterSystem::CollectDraws(const Matrix4& cullViewProjection, std::vector<VolumeDraw>& draws)
{
    draws.clear();
    // MP1: the next frame's tiers judge visibility against this view.
    m_lastCull = cullViewProjection;
    m_lastCullValid = true;

    if(!m_simulated)
    {
        return;
    }

    // MP2: the volumes an emitter of a lens substance feeds (MP6 feedback 2: or of a background-contrast substance; both read the
    // glass color copy).
    std::vector<std::uint64_t> lensVolumes;

    for(const MatterEmitterInput& emitter : m_input.emitters)
    {
        if(emitter.substance < m_input.substances.size() && (m_input.substances[emitter.substance].lens != 0 ||
            m_input.substances[emitter.substance].backgroundContrast > 0.0f))
        {
            lensVolumes.push_back(emitter.volumeKey);
        }
    }

    for(std::uint32_t index = 0; index < m_volumeRows.size(); ++index)
    {
        // The box's corners (world), its bounds, and whether any part of it is in the view (clip-space test of the corners: a box
        // all outside one plane is culled).
        const MatterVolumeGpu& row = m_volumeRows[index];
        float boundsMin[3] = {(std::numeric_limits<float>::max)(), (std::numeric_limits<float>::max)(), (std::numeric_limits<float>::max)()};
        float boundsMax[3] = {-(std::numeric_limits<float>::max)(), -(std::numeric_limits<float>::max)(), -(std::numeric_limits<float>::max)()};
        int outside[6] = {0, 0, 0, 0, 0, 0};

        for(int corner = 0; corner < 8; ++corner)
        {
            const float local[3] = {(corner & 1) ? 0.5f : -0.5f, (corner & 2) ? 0.5f : -0.5f, (corner & 4) ? 0.5f : -0.5f};
            float world[3];

            for(int axis = 0; axis < 3; ++axis)
            {
                const float* r = row.localToWorld[axis];
                const float camera = axis == 0 ? m_camera.x : axis == 1 ? m_camera.y : m_camera.z;
                world[axis] = r[0] * local[0] + r[1] * local[1] + r[2] * local[2] + r[3] + camera;
                boundsMin[axis] = (std::min)(boundsMin[axis], world[axis]);
                boundsMax[axis] = (std::max)(boundsMax[axis], world[axis]);
            }

            float clip[4];

            for(int component = 0; component < 4; ++component)
            {
                const float* r = cullViewProjection.m[component];
                clip[component] = r[0] * world[0] + r[1] * world[1] + r[2] * world[2] + r[3];
            }

            outside[0] += clip[0] < -clip[3];
            outside[1] += clip[0] > clip[3];
            outside[2] += clip[1] < -clip[3];
            outside[3] += clip[1] > clip[3];
            // Reversed depth: in front of the near plane is z > w; behind the camera w < 0.
            outside[4] += clip[3] < 0.0f;
            outside[5] += clip[2] > clip[3];
        }

        if(std::any_of(std::begin(outside), std::end(outside), [](int count) { return count == 8; }))
        {
            continue;
        }

        VolumeDraw draw;
        draw.activeIndex = index;
        draw.lens = index < m_activeSlots.size() &&
            std::find(lensVolumes.begin(), lensVolumes.end(), m_slots[m_activeSlots[index]].key) != lensVolumes.end();

        for(int axis = 0; axis < 3; ++axis)
        {
            draw.boundsMin[axis] = boundsMin[axis];
            draw.boundsMax[axis] = boundsMax[axis];
        }

        // The sort centre: the box's point nearest the camera (camera-relative local clamp, back to world).
        const float relative[3] = {0.0f, 0.0f, 0.0f};
        float local[3];

        for(int axis = 0; axis < 3; ++axis)
        {
            const float* r = row.worldToLocal[axis];
            local[axis] = std::clamp(r[0] * relative[0] + r[1] * relative[1] + r[2] * relative[2] + r[3], -0.5f, 0.5f);
        }

        for(int axis = 0; axis < 3; ++axis)
        {
            const float* r = row.localToWorld[axis];
            const float camera = axis == 0 ? m_camera.x : axis == 1 ? m_camera.y : m_camera.z;
            draw.centre[axis] = r[0] * local[0] + r[1] * local[1] + r[2] * local[2] + r[3] + camera;
        }

        draws.push_back(draw);
    }

    // The nearest blend volumes get the sort slots.
    std::vector<std::pair<float, std::uint32_t>> blend;

    for(const VolumeDraw& draw : draws)
    {
        if(m_volumeBlend[draw.activeIndex])
        {
            const float dx = draw.centre[0] - m_camera.x;
            const float dy = draw.centre[1] - m_camera.y;
            const float dz = draw.centre[2] - m_camera.z;
            blend.emplace_back(dx * dx + dy * dy + dz * dz, draw.activeIndex);
        }
    }

    std::sort(blend.begin(), blend.end());

    for(MatterVolumeGpu& row : m_volumeRows)
    {
        row.sortSlot = UINT32_MAX;
        row.flags &= ~MatterGpu::VolumeFlags::Sorted;
    }

    for(std::uint32_t rank = 0; rank < blend.size() && rank < MatterGpu::MaximumSortedVolumes; ++rank)
    {
        MatterVolumeGpu& row = m_volumeRows[blend[rank].second];
        row.sortSlot = rank;
        row.flags |= MatterGpu::VolumeFlags::Sorted;

        // The key's distance range: the box's nearest and farthest distances from the camera (log2).
        float nearest = std::sqrt(blend[rank].first);
        float farthest = 0.0f;

        for(int corner = 0; corner < 8; ++corner)
        {
            const float local[3] = {(corner & 1) ? 0.5f : -0.5f, (corner & 2) ? 0.5f : -0.5f, (corner & 4) ? 0.5f : -0.5f};
            float lengthSquared = 0.0f;

            for(int axis = 0; axis < 3; ++axis)
            {
                const float* r = row.localToWorld[axis];
                const float value = r[0] * local[0] + r[1] * local[1] + r[2] * local[2] + r[3];
                lengthSquared += value * value;
            }

            farthest = (std::max)(farthest, std::sqrt(lengthSquared));
        }

        nearest = (std::max)(nearest, 0.05f);
        farthest = (std::max)(farthest, nearest * 1.001f);
        row.keyNear = std::log2(nearest);
        row.keyScale = 65535.0f / (std::log2(farthest) - row.keyNear);
    }

}

bool MatterSystem::RecordPrepare(ID3D12Device* device, ID3D12GraphicsCommandList* list, DescriptorHeap& heap, UploadBuffer& upload,
    DepthBuffer& depth, const PrepareView& view)
{
    if(m_prepared)
    {
        return true;
    }

    if(!m_simulated || !list)
    {
        return false;
    }

    m_prepared = true;
    m_device = device;
    m_drawFormat = view.colorFormat;
    m_drawModeScale = view.drawModeScale > 0.0f && std::isfinite(view.drawModeScale) ? view.drawModeScale : 1.0f;
    m_heap = &heap;
    m_renderSize[0] = view.renderSize[0];
    m_renderSize[1] = view.renderSize[1];
    UploadBlackbody(list, upload);

    // MP2: the sprite atlases the draws sample.
    for(Texture* texture : m_input.spriteTextures)
    {
        if(texture)
        {
            texture->Transition(list, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
    }

    // The depth snapshot for the next frame's collisions (this frame's parity slot; the simulation read the other one).
    if(EnsureSnapshots(device, heap, depth.GetWidth(), depth.GetHeight()))
    {
        Snapshot& snapshot = m_snapshots[m_simulatedParity];
        depth.Transition(list, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyResource(snapshot.texture.Get(), depth.GetResource());
        snapshot.materialValid = false;

        if(view.material && view.material->GetResource() && view.material->GetWidth() == depth.GetWidth() &&
            view.material->GetHeight() == depth.GetHeight())
        {
            view.material->Transition(list, D3D12_RESOURCE_STATE_COPY_SOURCE);
            list->CopyResource(snapshot.material.Get(), view.material->GetResource());
            snapshot.materialValid = true;
        }

        snapshot.drawViewProjection = view.drawViewProjection;
        snapshot.camera = view.camera;
        snapshot.frame = m_frame;
    }

    MatterGlobalsGpu globals = BaseGlobals();
    globals.parity = m_simulatedParity;
    globals.environmentIrradiance = view.environmentIrradiance;
    globals.hazeVisibility = view.hazeVisibility;
    globals.sunDirectionToLight[0] = view.sunDirectionToLight.x;
    globals.sunDirectionToLight[1] = view.sunDirectionToLight.y;
    globals.sunDirectionToLight[2] = view.sunDirectionToLight.z;
    globals.sunRadiance[0] = view.sunRadiance.x;
    globals.sunRadiance[1] = view.sunRadiance.y;
    globals.sunRadiance[2] = view.sunRadiance.z;
    globals.pixelScale = view.pixelScale;
    m_lastPixelScale = view.pixelScale;
    globals.renderSize[0] = view.renderSize[0];
    globals.renderSize[1] = view.renderSize[1];
    globals.cameraRight[0] = view.right.x;
    globals.cameraRight[1] = view.right.y;
    globals.cameraRight[2] = view.right.z;
    globals.cameraUp[0] = view.up.x;
    globals.cameraUp[1] = view.up.y;
    globals.cameraUp[2] = view.up.z;
    globals.viewProjection = view.viewProjection;
    globals.drawViewProjection = view.drawViewProjection;
    // MP2: the blackbody table (BaseGlobals: after the upload above), the glow's units, the streaks' exposure, the draw mode, the
    // motion vectors' previous view (relative to this camera) and the camera's move since the last prepared frame.
    globals.blackbody = m_blackbodySpace >= 0 ? m_blackbody.GetUAVDescriptorIndex() : UINT32_MAX;
    globals.emissionScale = view.emissionScale;
    globals.streakSeconds = std::clamp(view.shutterAngle, 0.0f, 360.0f) / 360.0f * globals.frameSeconds;
    globals.drawMode = view.drawMode != 0u ? view.drawMode : TestDrawMode();
    globals.previousViewProjection = view.previousViewProjection * Matrix4::Translation(view.camera);
    globals.previousValid = view.hasPrevious ? 1u : 0u;

    if(m_lastPrepareFrame + 1 == m_frame && globals.frameSeconds > 0.0f)
    {
        globals.previousCameraOffset[0] = view.camera.x - m_lastPrepareCamera.x;
        globals.previousCameraOffset[1] = view.camera.y - m_lastPrepareCamera.y;
        globals.previousCameraOffset[2] = view.camera.z - m_lastPrepareCamera.z;
    }

    m_lastPrepareCamera = view.camera;
    m_lastPrepareFrame = m_frame;
    globals.sunShadows = view.sunShadows && view.topLevel != 0 ? 1u : 0u;
    // MP6 (design §11): this frame's shelter grid around the camera (snapped to its columns), traced below with the TLAS for the next
    // frame's weather drops; without a TLAS the grid is not written and the drops go uncovered (collisions still stop them).
    m_weatherWrite = WeatherGrid{};

    if(m_weatherKey != 0 && view.topLevel != 0)
    {
        constexpr float cell = MatterReference::ShelterCell;
        const float halfSpan = 0.5f * float(MatterReference::ShelterColumns) * cell;
        m_weatherWrite.valid = true;
        m_weatherWrite.buffer = m_shelterNext;
        m_weatherWrite.origin[0] = std::floor(view.camera.x / cell) * cell - halfSpan;
        m_weatherWrite.origin[1] = std::floor(view.camera.z / cell) * cell - halfSpan;
        m_weatherWrite.fall[0] = m_weatherFall.x;
        m_weatherWrite.fall[1] = m_weatherFall.y;
        m_weatherWrite.fall[2] = m_weatherFall.z;
        m_weatherWrite.top = view.camera.y + 0.5f * MatterReference::WeatherVolumeSize[1];
    }

    ApplyWeatherGlobals(globals, m_weatherWrite);
    std::uint32_t sortedCount = 0;

    for(const MatterVolumeGpu& row : m_volumeRows)
    {
        sortedCount += row.sortSlot != UINT32_MAX ? 1u : 0u;
    }

    globals.sortedCount = sortedCount;
    m_preparedGlobals = globals;
    m_drawGlobals = upload.Allocate(&globals, sizeof(globals), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
    m_volumeAddress = upload.Allocate(m_volumeRows.data(), m_volumeRows.size() * sizeof(MatterVolumeGpu), 16);

    if(m_emitterParams.empty())
    {
        m_emitterParams.resize(1);
    }

    m_emitterParamsAddress = upload.Allocate(m_emitterParams.data(), m_emitterParams.size() * sizeof(MatterEmitterParamsGpu), 16);

    if(m_drawGlobals == 0 || m_volumeAddress == 0 || m_emitterParamsAddress == 0)
    {
        m_simulated = false;
        return false;
    }

    ID3D12DescriptorHeap* heaps[] = {heap.GetHeap()};
    list->SetDescriptorHeaps(1, heaps);
    m_arguments.AssumeDecayedToCommon();
    TransitionArguments(list, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    const auto bind = [&](const ComputePipeline& pipeline)
    {
        pipeline.Bind(list);
        list->SetComputeRootConstantBufferView(0, m_drawGlobals);
        list->SetComputeRootShaderResourceView(1, m_volumeAddress);
        list->SetComputeRootShaderResourceView(2, m_substanceAddress);
        list->SetComputeRootShaderResourceView(3, m_volumeAddress);
        list->SetComputeRootShaderResourceView(5, m_emitterParamsAddress);
    };

    // MP1: the hero particles' rays against the TLAS (complete on this list), before the light pass reads their positions.
    if(view.topLevel != 0)
    {
        m_rayPipeline.Bind(list);
        list->SetComputeRootConstantBufferView(0, m_drawGlobals);
        list->SetComputeRootShaderResourceView(1, m_volumeAddress);
        list->SetComputeRootShaderResourceView(2, m_substanceAddress);
        list->SetComputeRootShaderResourceView(3, view.topLevel);
        list->SetComputeRootShaderResourceView(5, m_emitterParamsAddress);
        list->ExecuteIndirect(m_dispatchSignature.Get(), 1, m_arguments.GetResource(), MatterGpu::RayArgumentsOffset, nullptr, 0);
        UnorderedAccessBarrier(list);
        m_statistics.dispatchesLastFrame += 1;
    }

    // MP6 (design §11): the weather shelter grid (the TLAS at t2), read by the next frame's simulation.
    if(m_weatherWrite.valid)
    {
        m_shelterPipeline.Bind(list);
        list->SetComputeRootConstantBufferView(0, m_drawGlobals);
        list->SetComputeRootShaderResourceView(1, m_volumeAddress);
        list->SetComputeRootShaderResourceView(2, m_substanceAddress);
        list->SetComputeRootShaderResourceView(3, view.topLevel);
        list->SetComputeRootShaderResourceView(5, m_emitterParamsAddress);
        const std::uint32_t constants[4] = {m_shelter[m_weatherWrite.buffer].GetUAVDescriptorIndex(), 0, 0, 0};
        list->SetComputeRoot32BitConstants(4, 4, constants, 0);
        list->Dispatch((MatterReference::ShelterColumns * MatterReference::ShelterColumns + 63) / 64, 1, 1);
        UnorderedAccessBarrier(list);
        m_statistics.dispatchesLastFrame += 1;
        m_weatherRead = m_weatherWrite;
        m_shelterNext ^= 1u;
    }
    else if(m_weatherKey == 0)
    {
        m_weatherRead = WeatherGrid{};
    }

    if(sortedCount > 0)
    {
        bind(m_clearBinsPipeline);
        list->Dispatch(MatterGpu::SortBins / 256, sortedCount, 1);
        UnorderedAccessBarrier(list);
    }

    bind(m_lightPipeline);

    // MP2: the hero particles' sun shadow rays read the TLAS at t2.
    if(globals.sunShadows != 0u)
    {
        list->SetComputeRootShaderResourceView(3, view.topLevel);
    }

    list->ExecuteIndirect(m_dispatchSignature.Get(), 1, m_arguments.GetResource(), MatterGpu::NextArgumentsOffset, nullptr, 0);
    UnorderedAccessBarrier(list);
    m_statistics.dispatchesLastFrame += 1;

    if(sortedCount > 0)
    {
        bind(m_prefixPipeline);
        list->Dispatch(1, sortedCount, 1);
        UnorderedAccessBarrier(list);
        bind(m_scatterPipeline);
        list->ExecuteIndirect(m_dispatchSignature.Get(), 1, m_arguments.GetResource(), MatterGpu::NextArgumentsOffset, nullptr, 0);
        UnorderedAccessBarrier(list);
        m_statistics.dispatchesLastFrame += 4;
    }

    return true;
}

bool MatterSystem::SetOutputView(ID3D12GraphicsCommandList* list, UploadBuffer& upload, const OutputView& view)
{
    if(!m_prepared || m_drawGlobals == 0 || !list)
    {
        return false;
    }

    MatterGlobalsGpu globals = m_preparedGlobals;
    globals.drawViewProjection = view.drawViewProjection;
    globals.pixelScale = view.pixelScale;
    globals.renderSize[0] = view.renderSize[0];
    globals.renderSize[1] = view.renderSize[1];
    const D3D12_GPU_VIRTUAL_ADDRESS address = upload.Allocate(&globals, sizeof(globals), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    if(address == 0)
    {
        return false;
    }

    m_drawGlobals = address;
    // The soft volumes' half-resolution targets follow the extent drawn at.
    m_renderSize[0] = view.renderSize[0];
    m_renderSize[1] = view.renderSize[1];
    // The draws read the arguments again (FinishDraws left them common after the first recording).
    TransitionArguments(list, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    return true;
}

void MatterSystem::RecordTileLights(ID3D12GraphicsCommandList* list, D3D12_GPU_VIRTUAL_ADDRESS forwardConstants)
{
    if(!m_prepared || m_tileLit || m_drawGlobals == 0 || forwardConstants == 0)
    {
        return;
    }

    m_tileLit = true;
    m_tileLightsPipeline.Bind(list);
    list->SetComputeRootConstantBufferView(0, m_drawGlobals);
    list->SetComputeRootShaderResourceView(1, m_volumeAddress);
    list->SetComputeRootShaderResourceView(2, m_substanceAddress);
    list->SetComputeRootShaderResourceView(3, m_volumeAddress);
    list->SetComputeRootShaderResourceView(5, m_emitterParamsAddress);
    list->SetComputeRootConstantBufferView(6, forwardConstants);
    list->ExecuteIndirect(m_dispatchSignature.Get(), 1, m_arguments.GetResource(), MatterGpu::NextArgumentsOffset, nullptr, 0);
    UnorderedAccessBarrier(list);
    m_statistics.dispatchesLastFrame += 1;
}

bool MatterSystem::RecordDraw(ID3D12GraphicsCommandList* list, std::uint32_t activeIndex, D3D12_GPU_VIRTUAL_ADDRESS forwardConstants,
    DrawKind kind, const GlassSplit& glass)
{
    if(!m_prepared || activeIndex >= m_volumeRows.size() || m_drawGlobals == 0)
    {
        return false;
    }

    const MatterVolumeGpu& row = m_volumeRows[activeIndex];
    // MP2: a soft volume draws into the half-resolution target (when it exists at this extent; else at full resolution). Soft volumes
    // write no motion vectors (smoke, dust: they hide little).
    const bool soft = (row.flags & MatterGpu::VolumeFlags::Soft) != 0 && m_heap &&
        EnsureSoftTargets(m_device, *m_heap, m_renderSize[0], m_renderSize[1]);

    if(kind == DrawKind::Motion && soft)
    {
        return false;
    }

    const auto draw = [&](const Pipeline* pipeline, std::uint32_t pass)
    {
        std::uint32_t scale = 0u;
        std::memcpy(&scale, &m_drawModeScale, sizeof(scale));
        const bool split = glass.side != GlassSide::All && glass.frontDepth != UINT32_MAX;
        const std::uint32_t constants[8] = {activeIndex, row.sortSlot != UINT32_MAX ? 1u : 0u, pass, scale,
            split ? static_cast<std::uint32_t>(glass.side) : 0u, split ? glass.frontDepth : 0u, glass.size[0], glass.size[1]};
        pipeline->Bind(list);
        list->SetGraphicsRootConstantBufferView(0, m_drawGlobals);
        list->SetGraphicsRootShaderResourceView(1, m_volumeAddress);
        list->SetGraphicsRootShaderResourceView(2, m_substanceAddress);
        list->SetGraphicsRoot32BitConstants(3, 8, constants, 0);
        list->SetGraphicsRootConstantBufferView(4, forwardConstants);
        list->SetGraphicsRootShaderResourceView(5, m_emitterParamsAddress);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->ExecuteIndirect(m_drawSignature.Get(), 1, m_arguments.GetResource(),
            MatterGpu::DrawArgumentsOffset + row.slot * MatterGpu::DrawArgumentsStride, nullptr, 0);
        m_statistics.dispatchesLastFrame += 1;
    };

    if(!soft)
    {
        const Pipeline* pipeline = DrawPipelineFor(m_device, kind == DrawKind::Motion ? PipelineKind::Motion : PipelineKind::Shade,
            kind == DrawKind::Motion ? ForwardTransparencyPass::MotionFormat : m_drawFormat);

        if(pipeline)
        {
            draw(pipeline, 0u);
        }

        return false;
    }

    const Pipeline* lightPipeline = DrawPipelineFor(m_device, PipelineKind::SoftLight, DXGI_FORMAT_R16G16B16A16_FLOAT);
    const Pipeline* transmittancePipeline = DrawPipelineFor(m_device, PipelineKind::SoftTransmittance, DXGI_FORMAT_R16_FLOAT);

    if(!lightPipeline || !transmittancePipeline)
    {
        return false;
    }

    // The soft target: cleared (no light, all transmitted), the light pass, then the transmittance pass, at half the extent.
    if(m_softState != D3D12_RESOURCE_STATE_RENDER_TARGET)
    {
        D3D12_RESOURCE_BARRIER barriers[2] = {};

        for(int target = 0; target < 2; ++target)
        {
            barriers[target].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[target].Transition.pResource = target == 0 ? m_softLight.Get() : m_softTransmittance.Get();
            barriers[target].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barriers[target].Transition.StateBefore = m_softState;
            barriers[target].Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        }

        list->ResourceBarrier(2, barriers);
        m_softState = D3D12_RESOURCE_STATE_RENDER_TARGET;
    }

    const UINT rtvStride = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_CPU_DESCRIPTOR_HANDLE lightRtv = m_softRtvHeap->GetCPUDescriptorHandleForHeapStart();
    D3D12_CPU_DESCRIPTOR_HANDLE transmittanceRtv = lightRtv;
    transmittanceRtv.ptr += rtvStride;
    constexpr float noLight[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    constexpr float transmitted[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    list->ClearRenderTargetView(lightRtv, noLight, 0, nullptr);
    list->ClearRenderTargetView(transmittanceRtv, transmitted, 0, nullptr);
    const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(m_softWidth), static_cast<float>(m_softHeight), 0.0f, 1.0f};
    const D3D12_RECT scissor{0, 0, static_cast<LONG>(m_softWidth), static_cast<LONG>(m_softHeight)};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    constexpr std::uint32_t SoftPass = 1u;
    constexpr std::uint32_t TransmittancePass = 2u;
    list->OMSetRenderTargets(1, &lightRtv, FALSE, nullptr);
    draw(lightPipeline, SoftPass);
    list->OMSetRenderTargets(1, &transmittanceRtv, FALSE, nullptr);
    draw(transmittancePipeline, SoftPass | TransmittancePass);
    D3D12_RESOURCE_BARRIER barriers[2] = {};

    for(int target = 0; target < 2; ++target)
    {
        barriers[target].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barriers[target].Transition.pResource = target == 0 ? m_softLight.Get() : m_softTransmittance.Get();
        barriers[target].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barriers[target].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barriers[target].Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    }

    list->ResourceBarrier(2, barriers);
    m_softState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    m_compositeVolume = activeIndex;
    return true;
}

void MatterSystem::RecordComposite(ID3D12GraphicsCommandList* list, D3D12_GPU_VIRTUAL_ADDRESS forwardConstants)
{
    if(m_compositeVolume == UINT32_MAX || m_softState != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
    {
        return;
    }

    const Pipeline* pipeline = DrawPipelineFor(m_device, PipelineKind::Composite, m_drawFormat);
    const std::uint32_t constants[4] = {m_compositeVolume, 0u, m_softLightSrv, m_softTransmittanceSrv};
    m_compositeVolume = UINT32_MAX;

    if(!pipeline)
    {
        return;
    }

    pipeline->Bind(list);
    list->SetGraphicsRootConstantBufferView(0, m_drawGlobals);
    list->SetGraphicsRootShaderResourceView(1, m_volumeAddress);
    list->SetGraphicsRootShaderResourceView(2, m_substanceAddress);
    list->SetGraphicsRoot32BitConstants(3, 4, constants, 0);
    list->SetGraphicsRootConstantBufferView(4, forwardConstants);
    list->SetGraphicsRootShaderResourceView(5, m_emitterParamsAddress);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->DrawInstanced(3, 1, 0, 0);
    m_statistics.dispatchesLastFrame += 1;
}

void MatterSystem::FinishDraws(ID3D12GraphicsCommandList* list)
{
    if(m_prepared && list)
    {
        TransitionArguments(list, D3D12_RESOURCE_STATE_COMMON);
    }
}

void MatterSystem::RequestSaveCapture(std::vector<std::uint64_t> keys)
{
    m_saveRequest = std::move(keys);
    m_saveResult.clear();
    m_saveReady = false;

    // Asked for nothing: an empty capture, ready now.
    if(m_saveRequest.empty())
    {
        m_saveReady = true;
    }
}

bool MatterSystem::TakeSaveCapture(std::vector<MatterSavedVolume>& volumes)
{
    if(!m_saveReady)
    {
        return false;
    }

    volumes = std::move(m_saveResult);
    m_saveResult.clear();
    m_saveReady = false;
    return true;
}

void MatterSystem::QueueRestore(std::vector<MatterSavedVolume> volumes)
{
    m_restoreQueue = std::move(volumes);
}

void MatterSystem::RecordSaveCapture(ID3D12Device* device, ID3D12GraphicsCommandList* list, unsigned int frameIndex)
{
    // Per volume, in the readback: its current live count (16 bytes), then its range of the current live list (4 bytes a slot) and of
    // the particle buffers A, B, C (16 bytes) and D (8 bytes), as last frame's simulation left them (relative to that frame's camera).
    SaveCapture capture;
    std::uint64_t bytes = 0;
    struct Source
    {
        std::uint32_t slot = 0;
        std::uint64_t offset = 0;
    };
    std::vector<Source> sources;

    for(std::uint64_t key : m_saveRequest)
    {
        const auto found = m_slotByKey.find(key);

        if(found == m_slotByKey.end() || !m_slots[found->second].placed || !m_slots[found->second].cameraValid)
        {
            continue;
        }

        const VolumeSlot& slot = m_slots[found->second];
        capture.volumes.push_back({key, slot.capacity, bytes, slot.camera});
        sources.push_back({found->second, bytes});
        bytes += 16 + std::uint64_t(slot.capacity) * 60;
    }

    m_saveRequest.clear();

    if(capture.volumes.empty())
    {
        m_saveResult.clear();
        m_saveReady = true;
        return;
    }

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    description.Width = bytes;
    description.Height = 1;
    description.DepthOrArraySize = 1;
    description.MipLevels = 1;
    description.SampleDesc.Count = 1;
    description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    if(FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &description, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
        IID_PPV_ARGS(&capture.readback))))
    {
        Log::Warning("Matter: the saved game's particles could not be read back (no readback memory); the volumes start over.");
        m_saveResult.clear();
        m_saveReady = true;
        return;
    }

    capture.readback->SetName(L"Matter save capture");
    Buffer* const buffers[] = {&m_particleA, &m_particleB, &m_particleC, &m_particleD, &m_liveA, &m_liveB, &m_volumeState};

    for(Buffer* buffer : buffers)
    {
        buffer->AssumeDecayedToCommon();
        buffer->Transition(list, D3D12_RESOURCE_STATE_COPY_SOURCE);
    }

    ID3D12Resource* target = capture.readback.Get();

    for(const Source& source : sources)
    {
        const VolumeSlot& slot = m_slots[source.slot];
        const std::uint64_t base = slot.base;
        const std::uint64_t capacity = slot.capacity;
        std::uint64_t offset = source.offset;
        list->CopyBufferRegion(target, offset, m_volumeState.GetResource(),
            (std::uint64_t(source.slot) * MatterGpu::VolumeStateWords + slot.parity) * 4, 4);
        offset += 16;
        list->CopyBufferRegion(target, offset, (slot.parity == 0 ? m_liveA : m_liveB).GetResource(), base * 4, capacity * 4);
        offset += capacity * 4;
        list->CopyBufferRegion(target, offset, m_particleA.GetResource(), base * 16, capacity * 16);
        offset += capacity * 16;
        list->CopyBufferRegion(target, offset, m_particleB.GetResource(), base * 16, capacity * 16);
        offset += capacity * 16;
        list->CopyBufferRegion(target, offset, m_particleC.GetResource(), base * 16, capacity * 16);
        offset += capacity * 16;
        list->CopyBufferRegion(target, offset, m_particleD.GetResource(), base * 8, capacity * 8);
    }

    for(Buffer* buffer : buffers)
    {
        buffer->Transition(list, D3D12_RESOURCE_STATE_COMMON);
    }

    capture.recorded = true;
    capture.frame = m_frame;
    capture.frameIndex = frameIndex;
    m_saveCapture = std::move(capture);
}

void MatterSystem::ReadSaveCapture(unsigned int frameIndex)
{
    // The frame slot comes round again only once the GPU finished the frame that recorded the capture.
    if(!m_saveCapture.recorded || m_saveCapture.frame >= m_frame || m_saveCapture.frameIndex != frameIndex)
    {
        return;
    }

    std::vector<MatterSavedVolume> result;
    std::uint64_t bytes = 0;

    for(const SaveCapture::Volume& volume : m_saveCapture.volumes)
    {
        bytes = (std::max)(bytes, volume.offset + 16 + std::uint64_t(volume.capacity) * 60);
    }

    void* mapped = nullptr;
    const D3D12_RANGE range{0, static_cast<SIZE_T>(bytes)};

    if(SUCCEEDED(m_saveCapture.readback->Map(0, &range, &mapped)))
    {
        const auto* data = static_cast<const std::uint8_t*>(mapped);
        const auto half = [](std::uint32_t bits) { return HalfToFloat(static_cast<std::uint16_t>(bits & 0xFFFFu)); };

        for(const SaveCapture::Volume& volume : m_saveCapture.volumes)
        {
            MatterSavedVolume saved;
            saved.key = volume.key;
            const std::uint8_t* base = data + volume.offset;
            std::uint32_t count = 0;
            std::memcpy(&count, base, 4);
            count = (std::min)(count, volume.capacity);
            const std::uint8_t* listBytes = base + 16;
            const std::uint8_t* a = listBytes + std::uint64_t(volume.capacity) * 4;
            const std::uint8_t* b = a + std::uint64_t(volume.capacity) * 16;
            const std::uint8_t* c = b + std::uint64_t(volume.capacity) * 16;
            const std::uint8_t* d = c + std::uint64_t(volume.capacity) * 16;
            const auto found = m_slotByKey.find(volume.key);
            const std::uint32_t poolBase = found != m_slotByKey.end() ? m_slots[found->second].base : 0;
            saved.particles.reserve(count);

            for(std::uint32_t i = 0; i < count; ++i)
            {
                std::uint32_t index = 0;
                std::memcpy(&index, listBytes + std::uint64_t(i) * 4, 4);

                if(index < poolBase || index - poolBase >= volume.capacity)
                {
                    continue;
                }

                const std::uint64_t local = index - poolBase;
                float valueA[4];
                std::uint32_t valueB[4];
                std::uint32_t valueC[4];
                float valueD[2];
                std::memcpy(valueA, a + local * 16, 16);
                std::memcpy(valueB, b + local * 16, 16);
                std::memcpy(valueC, c + local * 16, 16);
                std::memcpy(valueD, d + local * 8, 8);
                std::uint32_t packed = 0;
                std::memcpy(&packed, &valueA[3], 4);
                MatterSavedParticle particle;
                particle.position[0] = valueA[0] + volume.camera.x;
                particle.position[1] = valueA[1] + volume.camera.y;
                particle.position[2] = valueA[2] + volume.camera.z;
                particle.substance = packed & 0xFFu;
                particle.velocity[0] = half(valueB[0]);
                particle.velocity[1] = half(valueB[0] >> 16);
                particle.velocity[2] = half(valueB[1]);
                std::memcpy(&particle.aux, &valueB[2], 4);
                particle.slideNormal = valueB[3] & 0xFFFFu;
                particle.multiplicity = (std::max)(valueB[3] >> 16, 1u);
                particle.flags = valueC[0] >> 16;
                particle.seed = valueC[1] & 0xFFFFu;
                std::memcpy(&particle.age, &valueC[2], 4);
                std::memcpy(&particle.temperature, &valueC[3], 4);
                particle.radius = valueD[0];
                particle.mass = valueD[1];

                if(std::isfinite(particle.position[0]) && std::isfinite(particle.position[1]) && std::isfinite(particle.position[2]) &&
                    particle.radius > 0.0f)
                {
                    saved.particles.push_back(particle);
                }
            }

            result.push_back(std::move(saved));
        }

        const D3D12_RANGE written{0, 0};
        m_saveCapture.readback->Unmap(0, &written);
    }
    else
    {
        Log::Warning("Matter: the saved game's particle readback could not be mapped; the volumes start over.");
    }

    m_saveCapture = SaveCapture{};
    m_saveResult = std::move(result);
    m_saveReady = true;
}
