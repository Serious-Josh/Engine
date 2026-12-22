#include "Renderer/Passes/ReSTIRPTPass.h"

#include "Core/Log.h"
#include "Debug/MemoryRegistry.h"
#include "Debug/TransitionTiming.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/Shader/ShaderLibrary.h"
#include "Renderer/UploadBuffer.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <exception>
#include <iterator>
#include <memory>
#include <mutex>
#include <random>
#include <span>
#include <string_view>
#include <system_error>
#include <thread>

namespace
{
    // RestirPtInitialBody.hlsli flag bits.
    constexpr std::uint32_t FlagExtract = 1u << 0;
    constexpr std::uint32_t FlagRawDiffuseHitDistance = 1u << 1;
    constexpr std::uint32_t FlagRis = 1u << 2;
    constexpr std::uint32_t FlagDirectOnly = 1u << 5;
    constexpr std::uint32_t FlagIndirectOnly = 1u << 6;
    // M5.1 T-1.8 test only: NaN injected into one x1 NEE candidate, or into a sample's result, at a sparse pixel lattice.
    constexpr std::uint32_t FlagInjectCandidateNaN = 1u << 7;
    constexpr std::uint32_t FlagInjectResultNaN = 1u << 8;
    // M5.4 C4: the published reconnection criteria, and the test-only A' rule for NEE leaving x_k.
    constexpr std::uint32_t FlagFootprintCriteria = 1u << 23;
    constexpr std::uint32_t FlagNeeInverseProxy = 1u << 24;
    constexpr std::uint32_t FlagGlassReflectionFloor = 1u << 13;


    std::uint64_t SplitMix(std::uint64_t value)
    {
        value += 0x9E3779B97F4A7C15ull;
        value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ull;
        value = (value ^ (value >> 27)) * 0x94D049BB133111EBull;
        return value ^ (value >> 31);
    }

    // The path tracer's static samplers (RayTracingPipeline::CreateGlobalRootSignature): materials wrap at s0;
    // equirectangular environments wrap longitude and clamp latitude at s1.
    D3D12_STATIC_SAMPLER_DESC PathTraceSampler(UINT shaderRegister, bool clampLatitude)
    {
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        sampler.AddressV = clampLatitude ? D3D12_TEXTURE_ADDRESS_MODE_CLAMP : D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        sampler.MipLODBias = 0.0f;
        sampler.MaxAnisotropy = 1;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
        sampler.MinLOD = 0.0f;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.ShaderRegister = shaderRegister;
        sampler.RegisterSpace = 0;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        return sampler;
    }

    RootParameterDescription Parameter(RootParameterType type, unsigned int shaderRegister)
    {
        RootParameterDescription parameter{};
        parameter.type = type;
        parameter.shaderRegister = shaderRegister;
        parameter.visibility = D3D12_SHADER_VISIBILITY_ALL;
        return parameter;
    }

    RootParameterDescription UnorderedAccessTable(unsigned int shaderRegister)
    {
        RootParameterDescription parameter = Parameter(RootParameterType::DescriptorTable, shaderRegister);
        parameter.descriptorRangeType = DescriptorRangeType::UnorderedAccess;
        parameter.descriptorCount = 1;
        return parameter;
    }

    // The bounce split's entry points (R-41), in every kernel's shader.
    constexpr const char* BounceFirstEntry = "RestirPtBounceFirstCS";
    constexpr const char* BounceSecondEntry = "RestirPtBounceSecondCS";
    // Wavefront W1: x3 shade, the end of the paths K2 defers (the same shaders).
    constexpr const char* BounceThirdEntry = "RestirPtBounceThirdCS";
    // Wavefront W1: x2 trace, the rays K2 defers (the same shaders); K3 above is x3 shade.
    constexpr const char* BounceTraceEntry = "RestirPtBounceTraceCS";

    // One pipeline of the pass and the shader it is created from.
    struct PipelineSource
    {
        const char* path;
        const char* entryPoint;
        // The initial-sampling kernels and the reuse passes share the path tracer's root signature; the light-tile and
        // ReGIR light-map passes take one constant buffer. Every kernel has a SHARC twin (KernelShaderPath).
        bool kernel;
        ComputePipeline ReSTIRPTPreparedPipelines::* pipeline;
        // Cooked-game port: selected by production settings, so a packaged game cooks and creates it
        // (PackagedShaderInventory's ReSTIR PT rows list exactly these). The others are test-only (diagnostics, the
        // visibility bench) or off by default (temporal reuse, the duplication map) and need a development switch.
        bool production;
        // Startup work (4.2): the ReSTIRPTKernelGroup a non-production kernel belongs to (0 for production).
        std::uint32_t group = 0;
    };

    // Every pipeline the pass owns (plain ReSTIR PT's temporal, spatial, duplication and light-traced bounce kernels were
    // retired on 2026-12-02 and are no longer built). The unified initial sampling is production; the temporal, diagnostics and visibility
    // bench variants are compiled apart so production never carries their state (M5.2 C0). The spatial passes (M5.3), the
    // temporal reuse pass (M5.4 C1) and the duplication map (M5.4 C7) are entry points of the same shaders (same bindings).
    // Ordered by the driver's measured cost after a shader change, largest first, so the parallel creation ends sooner.
    // OpenPBR: these are the base tier (coat, fuzz, thin film and anisotropy compiled out, ShaderVariantTable.inl).
    constexpr PipelineSource PipelineSources[] = {
        {"ReSTIRPT/RestirPtInitialReGIR.hlsl", BounceSecondEntry, true, &ReSTIRPTPreparedPipelines::bounceSecondReGIR, true},
        {"ReSTIRPT/RestirPtInitial.hlsl", BounceSecondEntry, true, &ReSTIRPTPreparedPipelines::bounceSecond, true},
        {"ReSTIRPT/RestirPtInitialReGIRPlain.hlsl", BounceSecondEntry, true, &ReSTIRPTPreparedPipelines::bouncePlainReGIR, true},
        {"ReSTIRPT/RestirPtInitialPlain.hlsl", BounceSecondEntry, true, &ReSTIRPTPreparedPipelines::bouncePlain, true},
        {"ReSTIRPT/RestirPtInitial.hlsl", BounceFirstEntry, true, &ReSTIRPTPreparedPipelines::bounceFirst, true},
        {"ReSTIRPT/RestirPtInitialReGIR.hlsl", BounceThirdEntry, true, &ReSTIRPTPreparedPipelines::bounceThirdReGIR, true},
        {"ReSTIRPT/RestirPtInitial.hlsl", BounceThirdEntry, true, &ReSTIRPTPreparedPipelines::bounceThird, true},
        {"ReSTIRPT/RestirPtInitialReGIRPlain.hlsl", BounceThirdEntry, true, &ReSTIRPTPreparedPipelines::bounceThirdPlainReGIR,
            true},
        {"ReSTIRPT/RestirPtInitialPlain.hlsl", BounceThirdEntry, true, &ReSTIRPTPreparedPipelines::bounceThirdPlain, true},
        {"ReSTIRPT/RestirPtInitialReGIR.hlsl", BounceTraceEntry, true, &ReSTIRPTPreparedPipelines::bounceTraceReGIR, true},
        {"ReSTIRPT/RestirPtInitial.hlsl", BounceTraceEntry, true, &ReSTIRPTPreparedPipelines::bounceTrace, true},
        {"ReSTIRPT/RestirPtInitialReGIRPlain.hlsl", BounceTraceEntry, true, &ReSTIRPTPreparedPipelines::bounceTracePlainReGIR,
            true},
        {"ReSTIRPT/RestirPtInitialPlain.hlsl", BounceTraceEntry, true, &ReSTIRPTPreparedPipelines::bounceTracePlain, true},
        {"ReSTIRPT/RestirPtLightTiles.hlsl", "main", false, &ReSTIRPTPreparedPipelines::lightTiles, true},
        // M5.6 O0: the ReGIR light map.
        {"ReSTIRPT/RestirPtReGIRLights.hlsl", "main", false, &ReSTIRPTPreparedPipelines::regirLights, true},
        // Emissive mesh lights (2026-12-05): each mesh light's triangle area CDF (MeshLights.h).
        {"ReSTIRPT/RestirPtMeshLightCdf.hlsl", "main", false, &ReSTIRPTPreparedPipelines::meshLightCdf, true},
        // T4-D1: the bounce split's material sort.
        {"ReSTIRPT/RestirPtBounceSort.hlsl", "RestirPtBounceSortScanCS", false, &ReSTIRPTPreparedPipelines::bounceSortScan,
            true},
        {"ReSTIRPT/RestirPtBounceSort.hlsl", "RestirPtBounceSortScatterCS", false,
            &ReSTIRPTPreparedPipelines::bounceSortScatter, true},
    };

    // Material tiers: the production kernels of another tier (the OpenPBR layered lobes, the POM relief shadow, or
    // both compiled in), a set of its own prepared only once a published material needs it
    // (ReSTIRPTPreparedPipelines::tier). The paths are the base tier's; the tier's suffix goes before ".hlsl"
    // (KernelShaderPath). Largest first, as above.
    constexpr PipelineSource TierPipelineSources[] = {
        {"ReSTIRPT/RestirPtInitialReGIR.hlsl", BounceSecondEntry, true, &ReSTIRPTPreparedPipelines::bounceSecondReGIRTier, true},
        {"ReSTIRPT/RestirPtInitial.hlsl", BounceSecondEntry, true, &ReSTIRPTPreparedPipelines::bounceSecondTier, true},
        {"ReSTIRPT/RestirPtInitialReGIRPlain.hlsl", BounceSecondEntry, true, &ReSTIRPTPreparedPipelines::bouncePlainReGIRTier, true},
        {"ReSTIRPT/RestirPtInitialPlain.hlsl", BounceSecondEntry, true, &ReSTIRPTPreparedPipelines::bouncePlainTier, true},
        {"ReSTIRPT/RestirPtInitial.hlsl", BounceFirstEntry, true, &ReSTIRPTPreparedPipelines::bounceFirstTier, true},
        {"ReSTIRPT/RestirPtInitialReGIR.hlsl", BounceThirdEntry, true, &ReSTIRPTPreparedPipelines::bounceThirdReGIRTier, true},
        {"ReSTIRPT/RestirPtInitial.hlsl", BounceThirdEntry, true, &ReSTIRPTPreparedPipelines::bounceThirdTier, true},
        {"ReSTIRPT/RestirPtInitialReGIRPlain.hlsl", BounceThirdEntry, true,
            &ReSTIRPTPreparedPipelines::bounceThirdPlainReGIRTier, true},
        {"ReSTIRPT/RestirPtInitialPlain.hlsl", BounceThirdEntry, true, &ReSTIRPTPreparedPipelines::bounceThirdPlainTier, true},
        {"ReSTIRPT/RestirPtInitialReGIR.hlsl", BounceTraceEntry, true, &ReSTIRPTPreparedPipelines::bounceTraceReGIRTier, true},
        {"ReSTIRPT/RestirPtInitial.hlsl", BounceTraceEntry, true, &ReSTIRPTPreparedPipelines::bounceTraceTier, true},
        {"ReSTIRPT/RestirPtInitialReGIRPlain.hlsl", BounceTraceEntry, true,
            &ReSTIRPTPreparedPipelines::bounceTracePlainReGIRTier, true},
        {"ReSTIRPT/RestirPtInitialPlain.hlsl", BounceTraceEntry, true, &ReSTIRPTPreparedPipelines::bounceTracePlainTier, true},
    };

    // At most this many threads create the pipelines (a quarter of the hardware threads, startup work 4.8: up to 8 for a cold
    // set; never more than the set has kernels), below normal priority, so the Editor keeps the rest of the CPU.
    constexpr unsigned int MaximumPipelineThreads = 8;

    // Startup work (4.2): whether a set creates this source: its production kernels when the set holds them, a kernel group
    // when the set adds it (never in a packaged game, which cooks no group).
    bool SourceSelected(const PipelineSource& source, const ReSTIRPTPreparedPipelines& prepared, bool packaged)
    {
        // K2 (and its K3) has base lobes only.
        const bool bounceThird = source.entryPoint == BounceThirdEntry || source.entryPoint == BounceTraceEntry;

        if((source.entryPoint == BounceSecondEntry || bounceThird) &&
            (static_cast<std::uint32_t>(prepared.tier) & static_cast<std::uint32_t>(ReSTIRPTMaterialTier::Layered)) != 0u)
        {
            return false;
        }

        // Wavefront W1: x2 trace / x3 shade only in SHARC sets (paths end at x3), unless ENGINE_PTS_WAVEFRONT=0.
        if(bounceThird && (!prepared.sharc || !ReSTIRPTPass::BounceTailRequested()))
        {
            return false;
        }

        return source.production ? prepared.production : !packaged && (prepared.groups & source.group) != 0u;
    }

    // The shader a source compiles from (ShaderVariantTable.inl): a kernel of another material tier is
    // "<name><tier suffix>.hlsl", and its SHARC twin "<name><tier suffix>Sharc.hlsl" when the set renders the SHARC
    // radiance cache at x3; otherwise the source's own path.
    std::string KernelShaderPath(const PipelineSource& source, ReSTIRPTMaterialTier tier, bool sharc)
    {
        std::string path = source.path;

        if(source.kernel)
        {
            const std::string suffix = std::string(ReSTIRPTMaterialTierSuffix(tier)) + (sharc ? "Sharc" : "");
            path.insert(path.size() - std::string_view(".hlsl").size(), suffix);
        }

        return path;
    }

    // Creates one pipeline. A kernel has the path tracer's root signature (t0 TLAS, u0-u2 accumulation, output and
    // statistics, b0 path tracing constants, b1 scene light constants) plus RestirPtConstants at b2, root parameter 7 (t1,
    // M5.1-4: the per-instance transforms, a root SRV), and its two static samplers. libraryMutex, when set, serializes the
    // load on a library several threads share (the packaged one); the driver's compile below runs unlocked. Returns the
    // failure, empty on success.
    std::string CreatePipeline(ID3D12Device* device, ShaderLibrary& shaderLibrary, std::mutex* libraryMutex,
        const PipelineSource& source, ReSTIRPTMaterialTier tier, bool sharc, ComputePipeline& pipeline)
    {
        const std::string shaderPath = KernelShaderPath(source, tier, sharc);
        ShaderDescription shaderDescription{};
        shaderDescription.path = shaderPath.c_str();
        shaderDescription.entryPoint = source.entryPoint;
        shaderDescription.stage = ShaderStage::Compute;
        Shader* shader = nullptr;
        const unsigned int hitsBefore = shaderLibrary.GetShaderCacheHitCount();
        const bool packagedLoad = libraryMutex != nullptr;
        const auto loadStart = std::chrono::steady_clock::now();

        if(libraryMutex)
        {
            const std::lock_guard<std::mutex> lock(*libraryMutex);
            shader = shaderLibrary.Load(shaderDescription);
        }
        else
        {
            shader = shaderLibrary.Load(shaderDescription);
        }

        if(!shader)
        {
            return shaderPath + " (" + source.entryPoint + ") did not compile.";
        }

        // Layered prep diagnostics (ENGINE_STARTUP_TIMING): the DXIL load (a persistent-cache hit or DXC) and the driver's
        // pipeline creation of each kernel, on one line per kernel. One cached flag test when unset.
        const bool timed = TransitionTiming::StartupEnabled();
        const bool loadHit = timed && shaderLibrary.GetShaderCacheHitCount() != hitsBefore;
        const auto loaded = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};

        ComputePipelineDescription description{};
        description.computeShader = shader;
        // Layered prep (F3): every ReSTIR PT kernel (base, kernel groups and tiers) through the persistent pipeline cache,
        // so a driver-cold executable (another build configuration, a copy, a cook) does not compile them again.
        description.persistentCache = true;

        if(source.kernel)
        {
            description.rootParameters = {Parameter(RootParameterType::ShaderResource, 0), UnorderedAccessTable(0),
                UnorderedAccessTable(1), UnorderedAccessTable(2), Parameter(RootParameterType::ConstantBuffer, 0),
                Parameter(RootParameterType::ConstantBuffer, 1), Parameter(RootParameterType::ConstantBuffer, 2),
                Parameter(RootParameterType::ShaderResource, 1), Parameter(RootParameterType::ShaderResource, 3)};
            description.staticSamplers = {PathTraceSampler(0, false), PathTraceSampler(1, true)};
        }
        else
        {
            description.rootParameters = {Parameter(RootParameterType::ConstantBuffer, 0)};
        }

        const bool created = pipeline.Initialize(device, description);

        if(timed)
        {
            const auto end = std::chrono::steady_clock::now();
            Log::Info("[STARTUP] t" + std::to_string(GetCurrentThreadId()) + " ReSTIR PT kernel " + shaderPath + ":" +
                source.entryPoint + " (" + ReSTIRPTMaterialTierSuffix(tier) + (tier == ReSTIRPTMaterialTier::Base ?
                "base" : "") + ") load " + std::to_string(std::chrono::duration<double, std::milli>(loaded - loadStart)
                .count()) + " ms (" + (packagedLoad ? "packaged" : loadHit ? "cache hit" : "DXC") + ") create " +
                std::to_string(std::chrono::duration<double, std::milli>(end - loaded).count()) + " ms (" +
                (pipeline.WasCreatedFromCache() ? "PSO cache hit" : "driver") + ") [" +
                std::to_string(TransitionTiming::SecondsSinceProcessStart(loadStart)) + " s .. " +
                std::to_string(TransitionTiming::SecondsSinceProcessStart(end)) + " s]");
        }

        if(!created)
        {
            return "the pipeline of " + shaderPath + " (" + source.entryPoint + ") could not be created.";
        }

        return {};
    }

}

const char* ReSTIRPTMaterialTierSuffix(ReSTIRPTMaterialTier tier)
{
    switch(tier)
    {
    case ReSTIRPTMaterialTier::Layered:
        return "Layered";
    case ReSTIRPTMaterialTier::Relief:
        return "Relief";
    case ReSTIRPTMaterialTier::LayeredRelief:
        return "LayeredRelief";
    case ReSTIRPTMaterialTier::Base:
    default:
        return "";
    }
}

const char* ReSTIRPTMaterialTierDescription(ReSTIRPTMaterialTier tier)
{
    switch(tier)
    {
    case ReSTIRPTMaterialTier::Layered:
        return "layered (OpenPBR coat, fuzz, thin film, anisotropy)";
    case ReSTIRPTMaterialTier::Relief:
        return "relief (parallax occlusion mapping self-shadowing)";
    case ReSTIRPTMaterialTier::LayeredRelief:
        return "layered relief (OpenPBR coat, fuzz, thin film, anisotropy and parallax occlusion mapping "
            "self-shadowing)";
    case ReSTIRPTMaterialTier::Base:
    default:
        return "base";
    }
}

void ReSTIRPTPreparedPipelines::Shutdown()
{
    for(const PipelineSource& source : PipelineSources)
    {
        (this->*source.pipeline).Shutdown();
    }

    for(const PipelineSource& source : TierPipelineSources)
    {
        (this->*source.pipeline).Shutdown();
    }

}

bool ReSTIRPTPass::PreparePipelines(ID3D12Device* device, const ReSTIRPTShaderSource& source,
    ReSTIRPTPreparedPipelines& prepared)
{
    const bool packaged = source.packagedShaders != nullptr;

    if(!device || (!packaged && source.shaderRoot.empty()))
    {
        prepared.failure = "no device or no shader sources.";
        return false;
    }

    // Packaged: one library over the cooked bootstrap, shared by the threads (a load is a lookup there, serialized by
    // libraryMutex), so the bootstrap is copied once rather than once per thread.
    std::unique_ptr<ShaderLibrary> packagedLibrary;
    bool packagedLibraryReady = false;
    std::mutex libraryMutex;

    if(packaged)
    {
        // Startup work (4.2): a packaged game cooks no kernel group.
        prepared.groups = 0;
        packagedLibrary = std::make_unique<ShaderLibrary>();
        packagedLibraryReady = packagedLibrary->InitializePackaged(*source.packagedShaders);
    }

    // Each thread takes the next pipeline of the table until none is left, with its own ShaderLibrary (a library is used
    // by one thread at a time) or the shared packaged one, below normal priority so the compiles never take CPU from the
    // render thread. Each slot of the table is written by exactly one thread. Another tier's set holds that tier only
    // (no pairing textures). A packaged set leaves the non-production slots empty (PipelineSource::production).
    const bool tierSet = prepared.tier != ReSTIRPTMaterialTier::Base;
    const std::span<const PipelineSource> sources = tierSet ?
        std::span<const PipelineSource>(TierPipelineSources) : std::span<const PipelineSource>(PipelineSources);
    const std::size_t PipelineCount = sources.size();
    std::vector<std::string> failures(PipelineCount);
    std::atomic<std::size_t> nextPipeline{0};
    std::atomic<bool> threadFailed{false};
    const auto createPipelines = [&]()
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        ShaderLibrary privateLibrary;

        try
        {
            ShaderLibrary& shaderLibrary = packaged ? *packagedLibrary : privateLibrary;
            const bool libraryReady = packaged ? packagedLibraryReady : privateLibrary.Initialize(source.shaderRoot);

            for(std::size_t index = nextPipeline++; index < PipelineCount; index = nextPipeline++)
            {
                const PipelineSource& pipelineSource = sources[index];

                if(!SourceSelected(pipelineSource, prepared, packaged))
                {
                    continue;
                }

                if(!libraryReady)
                {
                    failures[index] = std::string("the shader library could not be initialized for ") +
                        pipelineSource.path + ".";
                    continue;
                }

                failures[index] = CreatePipeline(device, shaderLibrary, packaged ? &libraryMutex : nullptr, pipelineSource,
                    prepared.tier, prepared.sharc, prepared.*pipelineSource.pipeline);
            }
        }
        catch(const std::exception&)
        {
            threadFailed = true;
        }

        privateLibrary.Shutdown();
    };

    const std::size_t selectedCount = static_cast<std::size_t>(std::count_if(sources.begin(), sources.end(),
        [&](const PipelineSource& candidate) { return SourceSelected(candidate, prepared, packaged); }));
    const unsigned int threadCount = (std::min)(std::clamp(std::thread::hardware_concurrency() / 4u, 1u,
        MaximumPipelineThreads), static_cast<unsigned int>((std::max)(selectedCount, std::size_t{1})));
    std::vector<std::thread> threads;
    threads.reserve(threadCount);

    try
    {
        for(unsigned int thread = 0; thread < threadCount; ++thread)
        {
            threads.emplace_back(createPipelines);
        }
    }
    catch(const std::system_error&)
    {
        // Fewer threads: the started ones take every pipeline.
    }

    for(std::thread& thread : threads)
    {
        thread.join();
    }

    // The pipelines hold their own copies of the bytecode, so the shared library goes once every thread is done.
    if(packagedLibrary)
    {
        packagedLibrary->Shutdown();
    }

    if(threads.empty())
    {
        prepared.failure = "no thread could be started to create the pipelines.";
        return false;
    }

    if(threadFailed)
    {
        prepared.failure = "a pipeline thread failed with an exception.";
        return false;
    }

    for(const std::string& failure : failures)
    {
        if(!failure.empty())
        {
            prepared.failure = failure;
            return false;
        }
    }

    prepared.failure.clear();
    return true;
}

bool ReSTIRPTPass::Fail(const std::string& failure)
{
    m_failed = true;
    m_failure = failure;
    Log::Error("ReSTIR PT (configuration B) unavailable: " + failure);
    Shutdown();
    m_failed = true;
    m_failure = failure;
    return false;
}

std::uint32_t ReSTIRPTPass::KernelGroupsFor(const ReSTIRPTSettings& settings)
{
    (void)settings;
    return 0u;
}

std::uint32_t ReSTIRPTPass::GetAdoptedKernelGroups() const
{
    return m_kernelGroups;
}

std::uint32_t ReSTIRPTPass::RestrictToAdoptedKernels(ReSTIRPTSettings& settings) const
{
    const std::uint32_t missing = KernelGroupsFor(settings) & ~GetAdoptedKernelGroups();

    return missing;
}

bool ReSTIRPTPass::AdoptKernelGroups(const ReSTIRPTPreparedPipelines& prepared)
{
    if(!m_initialized || prepared.production || !prepared.failure.empty())
    {
        return false;
    }

    // A material tier has no kernel group since plain ReSTIR PT's temporal reuse was retired (2026-12-02).
    if(prepared.tier != ReSTIRPTMaterialTier::Base)
    {
        return false;
    }

    m_kernelGroups |= prepared.groups & ReSTIRPTKernelGroupAll;
    return true;
}

void ReSTIRPTPass::AdoptPipelines(const ReSTIRPTPreparedPipelines& prepared)
{
    m_bounceFirstPipeline.CopyFrom(prepared.bounceFirst);
    m_bounceSecondPipeline.CopyFrom(prepared.bounceSecond);
    m_bounceSecondReGIRPipeline.CopyFrom(prepared.bounceSecondReGIR);
    m_bouncePlainPipeline.CopyFrom(prepared.bouncePlain);
    m_bouncePlainReGIRPipeline.CopyFrom(prepared.bouncePlainReGIR);
    m_bounceThirdReady = prepared.sharc && BounceTailRequested();

    if(m_bounceThirdReady)
    {
        m_bounceThirdPipeline.CopyFrom(prepared.bounceThird);
        m_bounceThirdReGIRPipeline.CopyFrom(prepared.bounceThirdReGIR);
        m_bounceThirdPlainPipeline.CopyFrom(prepared.bounceThirdPlain);
        m_bounceThirdPlainReGIRPipeline.CopyFrom(prepared.bounceThirdPlainReGIR);
        m_bounceTracePipeline.CopyFrom(prepared.bounceTrace);
        m_bounceTraceReGIRPipeline.CopyFrom(prepared.bounceTraceReGIR);
        m_bounceTracePlainPipeline.CopyFrom(prepared.bounceTracePlain);
        m_bounceTracePlainReGIRPipeline.CopyFrom(prepared.bounceTracePlainReGIR);
    }

    m_lightTilePipeline.CopyFrom(prepared.lightTiles);
    m_regirLightsPipeline.CopyFrom(prepared.regirLights);
    m_meshLightCdfPipeline.CopyFrom(prepared.meshLightCdf);
    m_bounceSortScanPipeline.CopyFrom(prepared.bounceSortScan);
    m_bounceSortScatterPipeline.CopyFrom(prepared.bounceSortScatter);
    // Startup work (4.2): a packaged set holds no group.
    m_kernelGroups = prepared.groups & ReSTIRPTKernelGroupAll;
}

bool ReSTIRPTPass::AdoptTierPipelines(const ReSTIRPTPreparedPipelines& prepared)
{
    const std::size_t index = static_cast<std::size_t>(prepared.tier);

    if(!m_initialized || prepared.tier == ReSTIRPTMaterialTier::Base || index >= m_tierPipelines.size() ||
       m_tierPipelines[index].ready || !prepared.failure.empty())
    {
        return false;
    }

    TierPipelines& tier = m_tierPipelines[index];
    tier.tier = prepared.tier;
    tier.bounceFirst.CopyFrom(prepared.bounceFirstTier);

    if((index & static_cast<std::size_t>(ReSTIRPTMaterialTier::Layered)) == 0)
    {
        tier.bounceSecond.CopyFrom(prepared.bounceSecondTier);
        tier.bounceSecondReGIR.CopyFrom(prepared.bounceSecondReGIRTier);
        tier.bouncePlain.CopyFrom(prepared.bouncePlainTier);
        tier.bouncePlainReGIR.CopyFrom(prepared.bouncePlainReGIRTier);

        if(prepared.sharc && BounceTailRequested())
        {
            tier.bounceThird.CopyFrom(prepared.bounceThirdTier);
            tier.bounceThirdReGIR.CopyFrom(prepared.bounceThirdReGIRTier);
            tier.bounceThirdPlain.CopyFrom(prepared.bounceThirdPlainTier);
            tier.bounceThirdPlainReGIR.CopyFrom(prepared.bounceThirdPlainReGIRTier);
            tier.bounceTrace.CopyFrom(prepared.bounceTraceTier);
            tier.bounceTraceReGIR.CopyFrom(prepared.bounceTraceReGIRTier);
            tier.bounceTracePlain.CopyFrom(prepared.bounceTracePlainTier);
            tier.bounceTracePlainReGIR.CopyFrom(prepared.bounceTracePlainReGIRTier);
        }
    }

    tier.ready = true;
    return true;
}

bool ReSTIRPTPass::EnsureBounceSplit(ID3D12Device* device, DescriptorHeap& descriptorHeap)
{
    if(!m_initialized || m_width == 0 || m_height == 0)
    {
        return false;
    }

    if(!m_bounceList.GetResource())
    {
        const MemoryCategoryScope memoryScope(MemoryCategory::PathTracing);
        // The counts, then per pixel the list, the sort keys and the sorted list, 256 key counts and offsets per class, and
        // the classes' skipped-sort flags (RestirPtBounceSortLayout.hlsli).
        const std::uint64_t bytes = (3u * std::uint64_t{m_width} * m_height + 2u + 4u * 256u + 2u) *
            sizeof(std::uint32_t);

        if(!m_bounceList.InitializeGPUWritable(device, static_cast<std::size_t>(bytes)) ||
            !m_bounceList.CreateRawUAV(device, descriptorHeap))
        {
            m_bounceList.Shutdown();
            return false;
        }

        m_bounceSortClearPending = true;
    }

    // Wavefront: the deferred paths' records, RESTIR_PT_TAIL_WORDS words a render pixel (structure of arrays), the two classes'
    // x2 trace / x3 shade arguments, and the queue (a word a render pixel). A raw view holds at most 2^27 words; beyond that K2
    // keeps tracing its own rays.
    const std::uint64_t tailWords = (BounceTailWords + 1u) * m_width * m_height + BounceTailHeaderWords;

    if(m_bounceThirdReady && !m_bounceTail.GetResource() && tailWords <= (std::uint64_t{1} << 27))
    {
        const MemoryCategoryScope memoryScope(MemoryCategory::PathTracing);

        if(!m_bounceTail.InitializeGPUWritable(device, static_cast<std::size_t>(tailWords * sizeof(std::uint32_t))) ||
            !m_bounceTail.CreateRawUAV(device, descriptorHeap) ||
            !m_bounceTailArguments.InitializeGPUWritable(device, BounceTailHeaderWords * sizeof(std::uint32_t)))
        {
            m_bounceTail.Shutdown();
            m_bounceTailArguments.Shutdown();
        }
        else
        {
            Log::Info("ReSTIR PT: wavefront records " + std::to_string(tailWords * sizeof(std::uint32_t) >> 20) +
                " MiB (" + std::to_string(m_width) + " x " + std::to_string(m_height) + ").");
        }
    }


    if(!m_bounceArguments.GetResource())
    {
        const MemoryCategoryScope memoryScope(MemoryCategory::PathTracing);

        if(!m_bounceArguments.InitializeGPUWritable(device, 12u * sizeof(std::uint32_t)) ||
            !m_bounceArguments.CreateRawUAV(device, descriptorHeap))
        {
            m_bounceArguments.Shutdown();
            return false;
        }
    }

    if(!m_bounceSignature)
    {
        D3D12_INDIRECT_ARGUMENT_DESC argument{};
        argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        D3D12_COMMAND_SIGNATURE_DESC signature{};
        signature.ByteStride = sizeof(D3D12_DISPATCH_ARGUMENTS);
        signature.NumArgumentDescs = 1;
        signature.pArgumentDescs = &argument;

        if(FAILED(device->CreateCommandSignature(&signature, nullptr, IID_PPV_ARGS(&m_bounceSignature))))
        {
            return false;
        }
    }

    return true;
}

bool ReSTIRPTPass::Initialize(ID3D12Device* device, const ReSTIRPTShaderSource& source, bool sharc,
    DescriptorHeap& descriptorHeap, ResourceUploader& uploader, const ReSTIRPTSettings& settings)
{
    if(m_initialized)
    {
        return true;
    }

    if(m_failed)
    {
        return false;
    }

    if(!device || settings.tileCount == 0 || settings.tileSize == 0)
    {
        return Fail("invalid device or light-tile settings.");
    }

    // Without pipelines prepared on a worker (direct Render callers, no pipeline worker): the same parallel preparation,
    // waited for here. A failed set fails the pass below.
    ReSTIRPTPreparedPipelines prepared;
    prepared.sharc = sharc;
    PreparePipelines(device, source, prepared);
    const bool initialized = Initialize(device, descriptorHeap, uploader, settings, prepared);
    prepared.Shutdown();
    return initialized;
}

bool ReSTIRPTPass::Initialize(ID3D12Device* device, DescriptorHeap& descriptorHeap, ResourceUploader& uploader,
    const ReSTIRPTSettings& settings, ReSTIRPTPreparedPipelines& prepared)
{
    if(m_initialized)
    {
        return true;
    }

    if(m_failed)
    {
        return false;
    }

    if(!device || settings.tileCount == 0 || settings.tileSize == 0)
    {
        return Fail("invalid device or light-tile settings.");
    }

    if(!prepared.failure.empty())
    {
        return Fail(prepared.failure);
    }

    // The pipelines gain this pass's references; the set keeps its own until its owner releases it.
    AdoptPipelines(prepared);
    (void)uploader;

    const MemoryCategoryScope memoryScope(MemoryCategory::PathTracing);
    const std::uint64_t tileBytes = std::uint64_t{settings.tileCount} * settings.tileSize * LightTileEntryBytes;

    if(!m_lightTiles.InitializeGPUWritable(device, static_cast<std::size_t>(tileBytes)) ||
        !m_lightTiles.CreateRawUAV(device, descriptorHeap) || !m_lightTiles.CreateRawSRV(device, descriptorHeap))
    {
        return Fail("the light tiles could not be allocated.");
    }

    // 8 bytes per local light (table index, p_1), then 4 bytes per table light (p_1).
    if(!m_regirLights.InitializeGPUWritable(device, std::size_t{ReGIRLightCapacity} * 12u) ||
        !m_regirLights.CreateRawUAV(device, descriptorHeap) || !m_regirLights.CreateRawSRV(device, descriptorHeap))
    {
        return Fail("the ReGIR light map could not be allocated.");
    }

    if(!m_counters.InitializeGPUWritable(device, CounterCount * sizeof(std::uint32_t)) ||
        !m_counters.CreateRawUAV(device, descriptorHeap))
    {
        return Fail("the counters could not be allocated.");
    }

    m_tileCount = settings.tileCount;
    m_tileSize = settings.tileSize;
    m_initialized = true;
    Log::Info("ReSTIR PT (configuration B): pipelines created; light tiles " + std::to_string(m_tileCount) + " x " +
        std::to_string(m_tileSize) + " (" + std::to_string(tileBytes) + " bytes).");
    return true;
}

bool ReSTIRPTPass::EnsureReservoirs(ID3D12Device* device, DescriptorHeap& descriptorHeap, unsigned int width,
    unsigned int height)
{
    if(!m_initialized || width == 0 || height == 0)
    {
        return false;
    }

    if(m_width == width && m_height == height)
    {
        return true;
    }

    // Plain ReSTIR PT's path reservoirs were retired on 2026-12-02 (the hybrid sums every path and never stores one), so
    // nothing is allocated here any more (2 x 64 B per pixel: about 280 MB at a 2293 x 960 render); the extent still sizes
    // the per-pixel lists. The kernel sees an invalid reservoir index.
    (void)device;
    (void)descriptorHeap;
    ReleaseTextures();
    m_width = width;
    m_height = height;
    return true;
}

bool ReSTIRPTPass::BounceTailRequested()
{
    static const bool requested = [] {
        const char* value = std::getenv("ENGINE_PTS_WAVEFRONT");
        return value == nullptr || std::string(value) != "0";
    }();
    return requested;
}

void ReSTIRPTPass::ReleaseTextures()
{
    m_bounceList.Shutdown();
    m_bounceTail.Shutdown();
    m_bounceTailArguments.Shutdown();
    m_width = 0;
    m_height = 0;
}


void ReSTIRPTPass::Shutdown()
{
    ReleaseTextures();
    m_counters.Shutdown();
    m_lightTiles.Shutdown();
    m_lightTilePipeline.Shutdown();
    m_meshLightCdfPipeline.Shutdown();
    m_regirLights.Shutdown();
    m_regirLightsPipeline.Shutdown();
    m_bounceFirstPipeline.Shutdown();
    m_bounceSecondPipeline.Shutdown();
    m_bounceSecondReGIRPipeline.Shutdown();
    m_bouncePlainPipeline.Shutdown();
    m_bouncePlainReGIRPipeline.Shutdown();
    m_bounceThirdPipeline.Shutdown();
    m_bounceThirdReGIRPipeline.Shutdown();
    m_bounceThirdPlainPipeline.Shutdown();
    m_bounceThirdPlainReGIRPipeline.Shutdown();
    m_bounceTracePipeline.Shutdown();
    m_bounceTraceReGIRPipeline.Shutdown();
    m_bounceTracePlainPipeline.Shutdown();
    m_bounceTracePlainReGIRPipeline.Shutdown();
    m_bounceThirdReady = false;
    m_bounceSortScanPipeline.Shutdown();
    m_bounceSortScatterPipeline.Shutdown();
    m_bounceArguments.Shutdown();
    m_bounceSignature.Reset();
    for(TierPipelines& tier : m_tierPipelines)
    {
        tier.bounceFirst.Shutdown();
        tier.bounceSecond.Shutdown();
        tier.bounceSecondReGIR.Shutdown();
        tier.bouncePlain.Shutdown();
        tier.bouncePlainReGIR.Shutdown();
        tier.bounceThird.Shutdown();
        tier.bounceThirdReGIR.Shutdown();
        tier.bounceThirdPlain.Shutdown();
        tier.bounceThirdPlainReGIR.Shutdown();
        tier.bounceTrace.Shutdown();
        tier.bounceTraceReGIR.Shutdown();
        tier.bounceTracePlain.Shutdown();
        tier.bounceTracePlainReGIR.Shutdown();
        tier.ready = false;
    }

    m_kernelGroups = 0;
    m_materialTier = ReSTIRPTMaterialTier::Base;
    m_tileCount = 0;
    m_tileSize = 0;
    m_initialized = false;
}

bool ReSTIRPTPass::RecordLightTiles(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer,
    std::uint32_t lightSamplingIndex, std::uint32_t tableLightCount, std::uint32_t frameSeed)
{
    if(!m_initialized || !commandList)
    {
        return false;
    }

    m_regirThisFrame = false;
    ReSTIRPTLightTileConstants constants{};
    constants.lightSamplingIndex = lightSamplingIndex;
    constants.outputIndex = m_lightTiles.GetUAVDescriptorIndex();
    // (Plain ReSTIR PT's dual motion, duplication, stagnancy, firefly replacement, replay compaction and spatial reuse
    // were retired on 2026-12-02: their constants stay at their unused defaults.)
    constants.tileCount = m_tileCount;
    constants.tileSize = m_tileSize;
    constants.frameSeed = frameSeed;
    constants.tableLightCount = tableLightCount;
    const D3D12_GPU_VIRTUAL_ADDRESS address = uploadBuffer.Allocate(&constants, sizeof(constants),
        D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    if(address == 0)
    {
        return false;
    }

    // Every entry is rewritten each frame (an invalid draw stores light 0xFFFFFFFF), so no entry outlives its frame.
    m_lightTiles.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_lightTilePipeline.Bind(commandList);
    commandList->SetComputeRootConstantBufferView(0, address);
    const std::uint32_t entries = m_tileCount * m_tileSize;
    commandList->Dispatch((entries + 255u) / 256u, 1, 1);
    m_lightTiles.Transition(commandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    return true;
}

std::uint32_t ReSTIRPTPass::RecordReGIRLights(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer,
    std::uint32_t lightSamplingIndex, std::uint32_t tableLightCount)
{
    if(!m_initialized || !commandList || !m_regirLights.GetResource() || tableLightCount == 0 ||
        tableLightCount > ReGIRLightCapacity || lightSamplingIndex == 0xFFFFFFFFu)
    {
        return 0xFFFFFFFFu;
    }

    // Phase 0 (one thread per table light) writes (table index, 0) at the light's RTXDI local index; phase 1 (one thread
    // per global alias entry) then writes the entry light's realized probability. Every local light is rewritten.
    m_regirLights.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_regirLightsPipeline.Bind(commandList);

    for(std::uint32_t phase = 0; phase < 2; ++phase)
    {
        ReSTIRPTLightTileConstants constants{};
        constants.lightSamplingIndex = lightSamplingIndex;
        constants.outputIndex = m_regirLights.GetUAVDescriptorIndex();
        constants.tableLightCount = tableLightCount;
        constants.padding[0] = phase;
        const D3D12_GPU_VIRTUAL_ADDRESS address = uploadBuffer.Allocate(&constants, sizeof(constants),
            D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

        if(address == 0)
        {
            return 0xFFFFFFFFu;
        }

        commandList->SetComputeRootConstantBufferView(0, address);
        // Phase 1 covers the global table's entries, at most one per table light.
        commandList->Dispatch((tableLightCount + 255u) / 256u, 1, 1);

        if(phase == 0)
        {
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            barrier.UAV.pResource = m_regirLights.GetResource();
            commandList->ResourceBarrier(1, &barrier);
        }
    }

    m_regirLights.Transition(commandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    m_regirThisFrame = true;
    return m_regirLights.GetDescriptorIndex();
}

ReSTIRPTConstants ReSTIRPTPass::MakeConstants(const ReSTIRPTSettings& settings, bool extract, bool rawDiffuseHitDistance,
    std::uint32_t lightSamplingIndex, std::uint32_t tableLightCount, std::uint32_t frameIndex,
    std::uint32_t productionRouletteDepth) const
{
    // The retired estimator's words (reservoirs, history, reuse; RestirPtConstants keeps its layout) stay at their
    // defaults: no reservoir, no history.
    ReSTIRPTConstants constants{};
    constants.lightTileIndex = m_lightTiles.GetResource() ? m_lightTiles.GetDescriptorIndex() : 0xFFFFFFFFu;
    constants.lightSamplingIndex = lightSamplingIndex;
    constants.flags = (extract ? FlagExtract : 0u) | (extract && rawDiffuseHitDistance ? FlagRawDiffuseHitDistance : 0u) |
        (settings.ris ? FlagRis : 0u) | (settings.directOnly ? FlagDirectOnly : 0u) |
        (settings.indirectOnly ? FlagIndirectOnly : 0u) |
        (settings.inject == ReSTIRPTSettings::Inject::CandidateNaN ? FlagInjectCandidateNaN : 0u) |
        (settings.inject == ReSTIRPTSettings::Inject::ResultNaN ? FlagInjectResultNaN : 0u) |
        (settings.footprintCriteria ? FlagFootprintCriteria : 0u) |
        (settings.footprintCriteria && settings.neeInverseProxy ? FlagNeeInverseProxy : 0u) |
        (settings.glassReflectionFloor ? FlagGlassReflectionFloor : 0u);

    constants.tileCount = m_tileCount;
    constants.tileSize = m_tileSize;
    constants.primaryCandidates = settings.primaryCandidates;

    if(settings.rouletteFromVertex == ReSTIRPTSettings::NeverRoulette)
    {
        constants.rouletteFromVertex = 0;
    }
    else
    {
        // The production path tracer applies roulette after vertex v's continuation when v + 1 >= russianRouletteDepth,
        // v counted from 0 at the primary hit: paper vertex j = v + 1 >= russianRouletteDepth.
        constants.rouletteFromVertex = settings.rouletteFromVertex != 0 ? settings.rouletteFromVertex :
            (std::max)(productionRouletteDepth, 1u);
    }

    constants.frameIndex = frameIndex;
    constants.counterIndex = settings.counters && m_counters.GetResource() ? m_counters.GetUAVDescriptorIndex() : 0xFFFFFFFFu;
    constants.tableLightCount = tableLightCount;
    return constants;
}

void ReSTIRPTPass::PrepareInitialPass(ID3D12GraphicsCommandList* commandList)
{
    if(m_bounceList.GetResource())
    {
        m_bounceList.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }

    if(m_counters.GetResource())
    {
        m_counters.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
}

std::uint64_t ReSTIRPTPass::GetResourceBytes() const
{
    std::uint64_t bytes = 0;

    if(m_lightTiles.GetResource())
    {
        bytes += std::uint64_t{m_tileCount} * m_tileSize * LightTileEntryBytes;
    }

    if(m_regirLights.GetResource())
    {
        bytes += std::uint64_t{ReGIRLightCapacity} * 12u;
    }

    if(m_counters.GetResource())
    {
        bytes += CounterCount * sizeof(std::uint32_t);
    }

    return bytes;
}
