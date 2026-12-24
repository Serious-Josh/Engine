#include "PathTraceReferencePass.h"
#include "Debug/MemoryRegistry.h"
#include "Renderer/Shader/DxilLibraryCache.h"
#include "Debug/TransitionTiming.h"

#include "Core/Log.h"

#include "Renderer/ComputePipeline.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/GraphicsDevice.h"
#include "Renderer/RenderTarget.h"
#include "Renderer/TextureMemoryAllocator.h"

#include "Renderer/Shader/ShaderLibrary.h"

#include "Renderer/RayTracing/RayTracingPipelineDescription.h"
#include "Renderer/RayTracing/RayTracingSceneResources.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

namespace
{
    // FW6 diagnostics (build\ptspeed\DIAG_REPORT.md, "Tails"): ENGINE_PTS_EVENTTIMES=1 (Debug and S0-driver builds) puts a GPU
    // timestamp before and after every named Path Tracing dispatch and at the Path Tracing region's ends (Renderer), and logs per
    // 240 frames: each event's time, the region's time and the idle between consecutive events (PTSEVT lines). Diagnostics only:
    // the timestamps themselves may serialize the dispatches.
    struct PtsEventTimer
    {
        static constexpr unsigned int Slots = 6;
        static constexpr unsigned int MaxQueries = 256;
        ID3D12QueryHeap* heap = nullptr;
        ID3D12Resource* readback = nullptr;
        std::vector<std::wstring> names[Slots];
        unsigned int count[Slots]{};
        bool open[Slots]{};
        unsigned int slot = 0;
        std::uint64_t frames = 0;
        std::uint64_t frequency = 0;
        std::vector<std::pair<std::wstring, double>> totals;
        double region = 0.0;
        double idle = 0.0;
        unsigned int sampled = 0;

        static bool Enabled()
        {
#if !defined(NDEBUG) || defined(ENGINE_HAS_S0_RELEASE_DRIVER)
            static const bool enabled = []
            {
                const char* value = std::getenv("ENGINE_PTS_EVENTTIMES");
                return value != nullptr && std::string(value) == "1";
            }();
            return enabled;
#else
            return false;
#endif
        }

        static PtsEventTimer& Get()
        {
            static PtsEventTimer timer;
            return timer;
        }

        void Mark(ID3D12GraphicsCommandList* commandList, const wchar_t* name)
        {
            if(!heap || !open[slot] || count[slot] >= MaxQueries)
            {
                return;
            }

            commandList->EndQuery(heap, D3D12_QUERY_TYPE_TIMESTAMP, slot * MaxQueries + count[slot]);
            names[slot].push_back(name ? name : L"");
            ++count[slot];
        }

        double& Total(const std::wstring& name)
        {
            for(auto& entry : totals)
            {
                if(entry.first == name)
                {
                    return entry.second;
                }
            }

            totals.emplace_back(name, 0.0);
            return totals.back().second;
        }

        // Reads a slot written Slots - 1 frames ago (diagnostic assumption: the GPU is never that far behind).
        void Consume(unsigned int old)
        {
            if(count[old] < 2u || frequency == 0)
            {
                return;
            }

            std::uint64_t* ticks = nullptr;
            const D3D12_RANGE range{old * MaxQueries * 8u, (old * MaxQueries + count[old]) * 8u};

            if(FAILED(readback->Map(0, &range, reinterpret_cast<void**>(&ticks))))
            {
                return;
            }

            const std::uint64_t* t = ticks + old * MaxQueries;
            const auto ms = [&](std::uint64_t a, std::uint64_t b) { return b > a ? double(b - a) * 1000.0 / double(frequency) : 0.0; };
            const std::vector<std::wstring>& n = names[old];
            region += ms(t[0], t[count[old] - 1u]);
            std::uint64_t previousEnd = t[0];

            // Layout: [region begin] (begin, end)* [region end]; begin entries carry the event name, end entries are L"/".
            for(unsigned int i = 1; i + 1 < count[old]; ++i)
            {
                if(n[i] != L"/" && i + 1 < count[old] && n[i + 1] == L"/")
                {
                    idle += ms(previousEnd, t[i]);
                    Total(n[i]) += ms(t[i], t[i + 1]);
                    previousEnd = t[i + 1];
                    ++i;
                }
            }

            idle += ms(previousEnd, t[count[old] - 1u]);
            const D3D12_RANGE none{0, 0};
            readback->Unmap(0, &none);
            ++sampled;

            if(sampled == 240u)
            {
                double kernels = 0.0;

                for(const auto& entry : totals)
                {
                    kernels += entry.second;
                    char name[160]{};
                    std::snprintf(name, sizeof(name), "%ls", entry.first.c_str());
                    Log::Info(std::string("PTSEVT|") + name + "|" + std::to_string(entry.second / sampled));
                }

                Log::Info("PTSEVT|#region|" + std::to_string(region / sampled) + "|#kernels|" + std::to_string(kernels / sampled) +
                    "|#idle|" + std::to_string(idle / sampled));
                totals.clear();
                region = idle = 0.0;
                sampled = 0;
            }
        }

        void BeginRegion(ID3D12GraphicsCommandList* commandList, std::uint64_t timestampFrequency)
        {
            if(!heap)
            {
                ID3D12Device* device = nullptr;

                if(FAILED(commandList->GetDevice(IID_PPV_ARGS(&device))))
                {
                    return;
                }

                D3D12_QUERY_HEAP_DESC desc{};
                desc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
                desc.Count = Slots * MaxQueries;
                const D3D12_HEAP_PROPERTIES heapProperties{D3D12_HEAP_TYPE_READBACK};
                D3D12_RESOURCE_DESC buffer{};
                buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                buffer.Width = Slots * MaxQueries * 8u;
                buffer.Height = 1;
                buffer.DepthOrArraySize = 1;
                buffer.MipLevels = 1;
                buffer.SampleDesc.Count = 1;
                buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

                if(FAILED(device->CreateQueryHeap(&desc, IID_PPV_ARGS(&heap))) ||
                    FAILED(device->CreateCommittedResource(&heapProperties, D3D12_HEAP_FLAG_NONE, &buffer,
                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))))
                {
                    heap = nullptr;
                }

                device->Release();

                if(!heap)
                {
                    return;
                }
            }

            frequency = timestampFrequency;
            slot = static_cast<unsigned int>(frames % Slots);
            const unsigned int old = static_cast<unsigned int>((frames + 1u) % Slots);

            if(frames + 1u >= Slots)
            {
                Consume(old);
            }

            ++frames;
            names[slot].clear();
            count[slot] = 0;
            open[slot] = true;
            Mark(commandList, L"#begin");
        }

        void EndRegion(ID3D12GraphicsCommandList* commandList)
        {
            if(!heap || !open[slot])
            {
                return;
            }

            Mark(commandList, L"#end");
            open[slot] = false;
            commandList->ResolveQueryData(heap, D3D12_QUERY_TYPE_TIMESTAMP, slot * MaxQueries, count[slot], readback,
                slot * MaxQueries * 8u);
        }
    };

    // Default-path diagnostics (build\ptspeed\DEFAULT_PATH_REPORT.md): ENGINE_PTS_DIAG=4 also repeats K2 (timing only).
    bool PtsDiagRepeatK2()
    {
        static const bool repeat = []
        {
            const char* value = std::getenv("ENGINE_PTS_DIAG");
            return value != nullptr && std::string(value) == "4";
        }();
        return repeat;
    }

    // RayQuery 2L diagnostics (Debug builds and diagnostics-on Release builds with the S0 driver, ENGINE_DIAG_PIX_EVENTS
    // set): names a path-trace dispatch as a PIX event
    // region, so profilers (Nsight GPU Trace regimes) attribute metrics to it. Metadata 0 is the unversioned PIX format
    // (a null-terminated wide string), as MarkDredStage uses. No-ops otherwise.
    void BeginPathTraceEvent([[maybe_unused]] ID3D12GraphicsCommandList* commandList, [[maybe_unused]] const wchar_t* name)
    {
#if !defined(NDEBUG) || defined(ENGINE_HAS_S0_RELEASE_DRIVER)
        static const bool enabled = std::getenv("ENGINE_DIAG_PIX_EVENTS") != nullptr && std::string(std::getenv("ENGINE_DIAG_PIX_EVENTS")) != "0";

        if(enabled && commandList)
        {
            commandList->BeginEvent(0, name, static_cast<UINT>((std::wcslen(name) + 1) * sizeof(wchar_t)));
        }
#endif
        if(PtsEventTimer::Enabled() && commandList)
        {
            PtsEventTimer::Get().Mark(commandList, name);
        }
    }

    void EndPathTraceEvent([[maybe_unused]] ID3D12GraphicsCommandList* commandList)
    {
#if !defined(NDEBUG) || defined(ENGINE_HAS_S0_RELEASE_DRIVER)
        static const bool enabled = std::getenv("ENGINE_DIAG_PIX_EVENTS") != nullptr && std::string(std::getenv("ENGINE_DIAG_PIX_EVENTS")) != "0";

        if(enabled && commandList)
        {
            commandList->EndEvent();
        }
#endif
        if(PtsEventTimer::Enabled() && commandList)
        {
            PtsEventTimer::Get().Mark(commandList, L"/");
        }
    }

    // RayQuery 2M E3: logs, once per distinct combination, which implementation ran the ReSTIR DI direct pass (the
    // production compute shader, or the DXR comparison backend), so the backend is identifiable in every log.
    void LogDirectPassBackend(const std::string& backend, bool extract, std::uint32_t psrChain)
    {
        static std::vector<std::string> logged;
        const std::string line = "ReSTIR DI direct pass: " + backend + (extract ? ", extraction" : "") + ", PSR chain " +
            std::to_string(psrChain);

        if(std::find(logged.begin(), logged.end(), line) != logged.end())
        {
            return;
        }

        logged.push_back(line);
        Log::Info(line + ".");
    }

    // True when the export name occurs in the DXIL container (its function table stores every entry point's
    // name, mangled around it). Absence is conclusive; presence is confirmed by state-object creation.
    bool LibraryNamesExport(const std::vector<char>& bytecode, const std::wstring& exportName)
    {
        // Export names are ASCII identifiers.
        std::string name;

        for(wchar_t character : exportName)
        {
            name.push_back(static_cast<char>(character));
        }

        return !name.empty() &&
            std::search(bytecode.begin(), bytecode.end(), name.begin(), name.end()) != bytecode.end();
    }

    const char* ReferenceLibraryPath(PathTraceLibraryVariant variant)
    {
        switch(variant)
        {
        case PathTraceLibraryVariant::SM69:
            return "PathTraceReferenceSM69.hlsl";
        case PathTraceLibraryVariant::SM69SER:
            return "PathTraceReferenceSERSM69.hlsl";
        case PathTraceLibraryVariant::SM66:
            break;
        }

        return "PathTraceReference.hlsl";
    }

    // NVIDIA SHARC v1.8.3: its variant tree (SharcNv/, compiled with -enable-16bit-types). The training slot holds the
    // update shader (with cache resampling, or without it for the depth-matched diagnostic). R-48: training is a compute
    // shader (cs_6_6, inline RayQuery) in every library variant; it has no SM69/SER twins, so the variant is unused.
    const char* NvidiaRadianceCacheLibraryPath(PathTraceLibraryVariant, PathTraceRadianceCacheLibrary library,
        bool depthMatched)
    {
        if(library != PathTraceRadianceCacheLibrary::Training)
        {
            return nullptr;
        }

        // Default-path check (2026-12-23, timing only): ENGINE_PTS_TRAINBASE=1 trains with the base-tier update shader
        // (OpenPBR layered lobes compiled out): exact for scenes without layered materials, a ceiling elsewhere.
        static const bool trainBase = []
        {
            const char* value = std::getenv("ENGINE_PTS_TRAINBASE");
            return value != nullptr && std::string(value) == "1";
        }();

        if(trainBase && !depthMatched)
        {
            return "SharcNv/PathTraceSharcNvTrainingBaseCompute.hlsl";
        }

        return depthMatched ? "SharcNv/PathTraceSharcNvTrainingDepthMatchedCompute.hlsl" :
            "SharcNv/PathTraceSharcNvTrainingCompute.hlsl";
    }

    const char* RadianceCacheLibraryPath(PathTraceLibraryVariant variant, PathTraceRadianceCacheLibrary library,
        PathTraceRadianceCacheImplementation implementation = PathTraceRadianceCacheImplementation::Nvidia)
    {
        switch(implementation)
        {
        case PathTraceRadianceCacheImplementation::Nvidia:
            return NvidiaRadianceCacheLibraryPath(variant, library, false);
        case PathTraceRadianceCacheImplementation::NvidiaDepthMatched:
            return NvidiaRadianceCacheLibraryPath(variant, library, true);
        case PathTraceRadianceCacheImplementation::Count:
            break;
        }

        return nullptr;
    }


    // The library a primary's DXR pipelines come from: the reference library for every primary (RTXPT.3 ReSTIR DI's
    // indirect pass is in it; its direct pass is a compute shader, DirectPassDescription).
    std::filesystem::path PathTraceLibraryPath(PathTracePrimary, PathTraceLibraryVariant variant)
    {
        return ReferenceLibraryPath(variant);
    }

    // One shared library; each single-pipeline primary constructor is its own ray-generation export (the Camera
    // description is also the base root signature of the hybrid's direct pass and SHARC's training pipeline, which set
    // their own entry points). The hybrid is not one pipeline (BuildReSTIRDISplitPipelineDescription). The library variant (SER S6B)
    // picks the wrappers of both libraries; exports, bindings and root signatures are identical in every variant.
    RayTracingPipelineDescription BuildPathTracePipelineDescription(
        PathTracePrimary primary,
        PathTraceLibraryVariant variant)
    {
        RayTracingPipelineDescription pipelineDescription{};
        pipelineDescription.shaderPath = ReferenceLibraryPath(variant);

        switch(primary)
        {
        case PathTracePrimary::Camera:
            pipelineDescription.rayGenerationShader = L"PathTraceRayGeneration";
            break;
        case PathTracePrimary::PixelCenter:
            pipelineDescription.rayGenerationShader = L"PathTracePixelCenterRayGeneration";
            break;
        case PathTracePrimary::RasterReSTIRDI:
            // Never built as one pipeline: BuildReSTIRDISplitPipelineDescription builds its two.
            break;
        }

        pipelineDescription.missShaders = {L"PathTraceMiss", L"PathTraceVisibilityMiss"};
        // Masked materials: radiance rays use hit group 0, visibility rays hit group 1 (PathTraceReference.hlsl
        // PathTraceVisible), so each any-hit shader receives its own payload type.
        pipelineDescription.hitGroups = {{L"PathTraceHitGroup", L"PathTraceClosestHit", L"PathTraceAnyHit"},
                                         {L"PathTraceVisibilityHitGroup", L"", L"PathTraceVisibilityAnyHit"}};

        pipelineDescription.rootParameters = {{RootParameterType::ShaderResource, 0},
                                              {RootParameterType::DescriptorTable, 0, 0, D3D12_SHADER_VISIBILITY_ALL,
                                               DescriptorRangeType::UnorderedAccess, 1},
                                              {RootParameterType::DescriptorTable, 1, 0, D3D12_SHADER_VISIBILITY_ALL,
                                               DescriptorRangeType::UnorderedAccess, 1},
                                              {RootParameterType::DescriptorTable, 2, 0, D3D12_SHADER_VISIBILITY_ALL,
                                               DescriptorRangeType::UnorderedAccess, 1},
                                              {RootParameterType::ConstantBuffer, 0},
                                              {RootParameterType::ConstantBuffer, 1}};

        // Hit distance, geometric normal, shading normal, UV, material index, OpenPBR's packed coat smooth normal and anisotropy
        // tangent, the vertex color and the ray cone result (memory phase D) (PathTraceReference.hlsl PathTracePayload).
        pipelineDescription.maxPayloadSize = 56;
        pipelineDescription.maxAttributeSize = 8;
        // Raygen traces every segment iteratively; closest hit and miss never trace.
        pipelineDescription.maxRecursionDepth = 1;
        return pipelineDescription;
    }

    // RTXPT.3 ReSTIR DI: one float3 per pixel and sample (PathTraceSplitDirectRadianceAddress).
    constexpr std::uint64_t SplitDirectRadianceStride = 12;

    // The hybrid's direct pass: the path tracer's root signature plus the RTXDI constants (b2); DirectPassDescription supplies
    // its compute shader. (The old estimator's indirect pass, an export of the reference library, was retired on 2026-12-02.)
    RayTracingPipelineDescription BuildReSTIRDISplitPipelineDescription(PathTraceLibraryVariant variant)
    {
        RayTracingPipelineDescription description = BuildPathTracePipelineDescription(PathTracePrimary::Camera, variant);
        description.shaderPath.clear();
        description.rayGenerationShader = ShaderCompiler::ComputeLibraryEntryPoint;
        description.rootParameters.push_back({RootParameterType::ConstantBuffer, 2});
        return description;
    }

    bool ComputeRetraceContractHolds(const RayTracingPipelineDescription& description);

    // SHARC.4D: the Raster Primary pipeline with a learning library and the cache binding (b3) appended.
    RayTracingPipelineDescription BuildRadianceCachePipelineDescription(PathTraceLibraryVariant variant,
        PathTraceRadianceCacheLibrary library,
        PathTraceRadianceCacheImplementation implementation = PathTraceRadianceCacheImplementation::Nvidia)
    {
        RayTracingPipelineDescription description = BuildPathTracePipelineDescription(PathTracePrimary::Camera, variant);
        const char* path = RadianceCacheLibraryPath(variant, library, implementation);
        description.shaderPath = path ? path : "";

        if(library == PathTraceRadianceCacheLibrary::Training)
        {
            description.rayGenerationShader = L"PathTraceSharcNvTrainingRayGeneration";
        }

        description.rootParameters.push_back({RootParameterType::ConstantBuffer, 3});

        // R-48: the compute update shader keeps this root signature (the same bindings) and reproduces the radiance and
        // visibility hit groups inline. If they no longer match its inline rays, it has no shader path, so training fails
        // visibly (the cache is off) instead of depositing different radiance.
        if(ShaderCompiler::IsSharcTrainingCompute(description.shaderPath))
        {
            if(!ComputeRetraceContractHolds(description))
            {
                static bool reported = false;

                if(!reported)
                {
                    reported = true;
                    Log::Error("SHARC training's hit groups no longer match its compute shader's inline rays "
                        "(PathTraceTraceRadianceInline); SHARC training is unavailable.");
                }

                description.shaderPath.clear();
            }

            description.computeShader = true;
            description.rayGenerationShader = ShaderCompiler::SharcTrainingComputeEntryPoint;
            description.missShaders.clear();
            description.hitGroups.clear();
            description.maxPayloadSize = 0;
            description.maxAttributeSize = 0;
        }

        return description;
    }

    RayTracingPipelineDescription BuildReSTIRDISplitExtractionPipelineDescription(PathTraceLibraryVariant variant)
    {
        return BuildReSTIRDISplitPipelineDescription(variant);
    }

    // RayQuery 2M E3: the hybrid's direct pass compute shader, with or without NRD signal extraction. DirectLighting/ is
    // compiled as cs_6_6 (ShaderLibraryProfile::Compute66).
    std::filesystem::path DirectLightingComputePath(bool extraction)
    {
        std::string name = "ReSTIRDIDirect";

        if(extraction)
        {
            name += "Extract";
        }

        return std::filesystem::path("DirectLighting") / (name + ".hlsl");
    }

    // RayQuery 2M E3: the compute direct pass traces its one radiance ray (the two-bounce PSR chain retrace) as these DXR
    // pipelines do only while radiance rays use one hit group running PathTraceClosestHit with the any-hit PathTraceAnyHit
    // (the inline loop runs the same alpha test, MaterialAlphaTest.hlsli) and the radiance miss PathTraceMiss
    // (PathTraceTraceRadianceInline). Hit group 1 serves visibility rays only. A description that breaks this has no
    // compute pass.
    bool ComputeRetraceContractHolds(const RayTracingPipelineDescription& description)
    {
        return description.hitGroups.size() == 2 && description.hitGroups[0].closestHitShader == L"PathTraceClosestHit" &&
            description.hitGroups[0].anyHitShader == L"PathTraceAnyHit" &&
            description.hitGroups[1].closestHitShader.empty() &&
            description.hitGroups[1].anyHitShader == L"PathTraceVisibilityAnyHit" && !description.missShaders.empty() &&
            description.missShaders[0] == L"PathTraceMiss";
    }

    // The entry check of a pipeline's library: its ray generation export (a compute shader has one fixed entry point, which
    // pipeline creation validates).
    bool LibraryHasEntryPoint(const std::vector<char>& bytecode, const RayTracingPipelineDescription& description)
    {
        return description.computeShader || LibraryNamesExport(bytecode, description.rayGenerationShader);
    }

    // Whether the library is itself a RayQuery twin (they live under GI6/).
    bool RayQueryTwinOf(const std::filesystem::path& path)
    {
        const std::filesystem::path first = *path.begin();
        return first == "GI6";
    }

    // The RayQuery twin InitializeVisibilityPipelines pairs with a pipeline's library, if any: GI.6 pairs the reference
    // libraries except training.
    std::optional<std::filesystem::path> RayQueryTwinLibraryPath(const std::filesystem::path& path)
    {
        const std::string name = path.filename().string();

        // A twin has no twin of its own (startup work 4.6: a RayQuery-only slot is built from it).
        if(RayQueryTwinOf(path))
        {
            return std::nullopt;
        }

        // RayQuery 2M E3: the compute direct pass already traces inline RayQuery; it has no twin.
        if(!path.empty() && *path.begin() == "DirectLighting")
        {
            return std::nullopt;
        }

        // NVIDIA SHARC's render libraries (SharcNv/) pair like the reference render libraries; its update libraries do not.
        if((name.starts_with("PathTraceReference") || name.starts_with("PathTraceSharcNv")) &&
            name.find("Training") == std::string::npos)
        {
            return std::filesystem::path("GI6") / path;
        }

        return std::nullopt;
    }

    // M4.2C: the library of a pipeline's separate sampled-NEE permutation, when ENGINE_SAMPLED_NEE=1 requests them: for a
    // library with a RayQuery twin, the M42A wrapper of that twin (a sampled RayQuery twin, used where the twin would be);
    // for an NVIDIA SHARC update library, the M42A wrapper of the update library itself. Exhaustive frames keep the GI.6
    // twins and SharcNv update libraries, so they never carry the sampled estimator's code.
    std::optional<std::filesystem::path> SampledVariantLibraryPath(const std::filesystem::path& path)
    {
        if(path.empty())
        {
            return std::nullopt;
        }

        // NVIDIA SHARC's update libraries always carry the permutation: ReSTIR PT's radiance cache trains with the sampled
        // estimator (Renderer::ApplySampledIndirectNee); the classic path tracer's SHARC selects it only with
        // ENGINE_SAMPLED_NEE=1.
        const std::string name = path.filename().string();
        const bool sharcTree = std::any_of(path.begin(), path.end(),
            [](const std::filesystem::path& component) { return component == "SharcNv"; });

        if(sharcTree && name.starts_with("PathTraceSharcNv") && name.find("Training") != std::string::npos)
        {
            return std::filesystem::path("M42A") / path;
        }

        if(PathTraceReferencePass::SampledIndirectNeeLibrariesRequested() && RayQueryTwinLibraryPath(path))
        {
            return std::filesystem::path("M42A") / path;
        }

        return std::nullopt;
    }

    // M4.3: the ReGIR permutation of a ReSTIR DI direct pass (DirectLighting/<pass>.hlsl -> DirectLighting/ReGIR/<pass>.hlsl)
    // unless ENGINE_REGIR=0 disables ReGIR; nothing else has one.
    std::optional<std::filesystem::path> ReGIRVariantLibraryPath(const std::filesystem::path& path)
    {
        // ReSTIR DI estimator update (2026-12-01): every direct pass now compiles the local-light hook itself (walk, ReGIR
        // slots or uniform candidates, chosen at runtime; RtxdiApplicationBridge.hlsli), so no ReGIR permutation is built.
        if(constexpr bool directPassesCarryTheHook = true; directPassesCarryTheHook)
        {
            return std::nullopt;
        }

        if(!PathTraceReferencePass::ReGIRLibrariesRequested() || path.empty() || *path.begin() != "DirectLighting" ||
            path.parent_path() != "DirectLighting")
        {
            return std::nullopt;
        }

        return std::filesystem::path("DirectLighting") / "ReGIR" / path.filename();
    }

    // ReSTIR DI estimator update (default since 2026-12-01): the direct pass split into dispatches (initial sampling, then
    // shading). ENGINE_RTXDI_SPLIT=0 keeps the fused single dispatch (A/B and fallback testing).
    bool SplitDirectRequested()
    {
        static const bool requested = []
        {
            const char* value = std::getenv("ENGINE_RTXDI_SPLIT");
            return !(value && std::string(value) == "0");
        }();

        return requested;
    }

    // The hybrid direct pass's stages, in dispatch order: initial sampling and visibility (1), then shading (3). Stage 2
    // (reuse) belonged to the old ReSTIR DI estimator and was retired with it on 2026-12-02.
    std::vector<std::uint32_t> SplitDirectStages(const std::filesystem::path&)
    {
        return {1u, 3u};
    }

    // The hybrid firefly clamp runs on extraction frames only, so only the extraction direct passes carry its stage 10.
    bool IsExtractionDirectPass(const std::filesystem::path& path)
    {
        return path.filename().string().find("Extract") != std::string::npos;
    }

    // A direct pass library's stage permutation: DirectLighting/[ReGIR/]<pass>.hlsl -> DirectLighting/[ReGIR/]Stage<n>/<pass>.hlsl
    // (PATH_TRACE_RTXDI_STAGE=<n>, ShaderVariantTable.inl), when the split is requested.
    std::optional<std::filesystem::path> StageVariantLibraryPath(const std::filesystem::path& path, std::uint32_t stage)
    {
        if(!SplitDirectRequested() || path.empty() || *path.begin() != "DirectLighting" ||
            path.parent_path().filename().string().starts_with("Stage"))
        {
            return std::nullopt;
        }

        return path.parent_path() / ("Stage" + std::to_string(stage)) / path.filename();
    }

    // ER.1 Phase 4: everything a DXR pipeline is built from besides the library bytes (its path, exports, root signature
    // and pipeline configuration), so two descriptions share a prepared pipeline only when they would build the same one.
    std::string PipelineDescriptionKey(const RayTracingPipelineDescription& description)
    {
        std::string key = description.shaderPath.generic_string();
        const auto add = [&](const std::wstring& text)
        {
            key += '|';
            key += std::filesystem::path(text).string();
        };

        add(description.rayGenerationShader);

        for(const std::wstring& missShader : description.missShaders)
        {
            add(missShader);
        }

        for(const RayTracingHitGroupDescription& hitGroup : description.hitGroups)
        {
            add(hitGroup.name);
            add(hitGroup.closestHitShader);
            add(hitGroup.anyHitShader);
        }

        for(const RootParameterDescription& parameter : description.rootParameters)
        {
            key += "|r" + std::to_string(static_cast<int>(parameter.type)) + ',' + std::to_string(parameter.shaderRegister) +
                ',' + std::to_string(parameter.constantCount) + ',' + std::to_string(static_cast<int>(parameter.visibility)) +
                ',' + std::to_string(static_cast<int>(parameter.descriptorRangeType)) + ',' +
                std::to_string(parameter.descriptorCount);
        }

        key += "|p" + std::to_string(description.maxPayloadSize) + ',' + std::to_string(description.maxAttributeSize) + ',' +
            std::to_string(description.maxRecursionDepth);

        if(description.rasterMaterialSampler)
        {
            key += "|s2";
        }

        if(description.computeShader)
        {
            key += "|cs";
        }

        return key;
    }
}

void PathTraceReferencePass::SelectRayQueryOnly(const ShaderLibrary& shaderLibrary)
{
    const std::filesystem::path reference = ReferenceLibraryPath(m_libraryVariant);
    m_rayQueryOnly = shaderLibrary.IsPackaged() && shaderLibrary.HasPackagedLibrary(std::filesystem::path("GI6") / reference) &&
        !shaderLibrary.HasPackagedLibrary(reference);
}

void PathTraceReferencePass::SetRayQueryFirst(bool enabled, const ShaderLibrary& shaderLibrary)
{
    if(!shaderLibrary.IsPackaged())
    {
        m_rayQueryOnly = enabled;
    }
}

bool PathTraceReferencePass::AbandonRayQueryFirst()
{
    if(!m_rayQueryOnly)
    {
        return false;
    }

    m_rayQueryOnly = false;
    return true;
}

bool PathTraceReferencePass::IsRayQueryTwinLibrary(const std::filesystem::path& path)
{
    return RayQueryTwinOf(path);
}

void PathTraceReferencePass::ForgetRayQuerySlot(RayTracingPipeline& slot)
{
    if(const auto fallback = m_traceRayPipelines.find(&slot); fallback != m_traceRayPipelines.end())
    {
        if(fallback->second)
        {
            fallback->second->Shutdown();
        }

        m_traceRayPipelines.erase(fallback);
    }

    m_rayQuerySlots.erase(&slot);
}

ShaderLibraryPreparation PathTraceReferencePass::PrepareTraceRayFallbacks(GraphicsDevice& device,
    ShaderLibrary& shaderLibrary, ShaderLibraryCompileWorker* worker, RayTracingPipelineWorker* pipelineWorker)
{
    ShaderLibraryPreparation combined{};
    combined.state = ShaderLibraryPreparationState::Ready;

    if(m_traceRayFallbacksReady || m_traceRayFallbacksFailed || shaderLibrary.IsPackaged() || !worker)
    {
        combined.state = m_traceRayFallbacksFailed || shaderLibrary.IsPackaged() || !worker ?
            ShaderLibraryPreparationState::Failed : ShaderLibraryPreparationState::Ready;
        return combined;
    }

    const auto pending = [&](ShaderLibraryPreparationState state)
    {
        if(combined.state == ShaderLibraryPreparationState::Ready)
        {
            combined.state = state;
        }
    };
    const auto fail = [&](const std::string& why)
    {
        m_traceRayFallbacksFailed = true;
        combined.state = ShaderLibraryPreparationState::Failed;
        combined.diagnostic = why;
        Log::Error("TraceRay visibility fallback unavailable; RayQuery keeps rendering: " + why);
    };
    ID3D12Device5* const rayTracingDevice = device.GetRayTracingDevice();

    for(const auto& [slot, description] : m_rayQuerySlots)
    {
        if(m_traceRayPipelines[slot])
        {
            continue;
        }

        const ShaderLibraryPreparation library = PrepareLibrary(shaderLibrary, *worker, description.shaderPath);

        if(library.state == ShaderLibraryPreparationState::Failed)
        {
            fail("the " + description.shaderPath.generic_string() + " DXR library failed to compile.");
            return combined;
        }

        if(library.state != ShaderLibraryPreparationState::Ready)
        {
            pending(library.state);
            continue;
        }

        CompiledLibrary* compiled = nullptr;

        for(CompiledLibrary& entry : m_libraries)
        {
            if(entry.path == description.shaderPath && !entry.library.bytecode.empty())
            {
                compiled = &entry;
            }
        }

        if(!compiled)
        {
            fail("the " + description.shaderPath.generic_string() + " DXR library is unavailable.");
            return combined;
        }

        const std::string identity = "TraceRay fallback " + PipelineDescriptionKey(description) + "#" +
            std::to_string(compiled->revision);
        auto pipeline = std::make_unique<RayTracingPipeline>();

        if(!pipelineWorker)
        {
            if(!pipeline->Initialize(rayTracingDevice, compiled->library.bytecode, description))
            {
                fail("the " + description.shaderPath.generic_string() + " TraceRay pipeline could not be created.");
                return combined;
            }

            pipeline->SetIdentity(identity);
            m_traceRayPipelines[slot] = std::move(pipeline);
            continue;
        }

        switch(pipelineWorker->GetState(identity))
        {
        case RayTracingPipelineJobState::Queued:
        case RayTracingPipelineJobState::Creating:
            pending(ShaderLibraryPreparationState::PreparingPipelines);
            continue;
        case RayTracingPipelineJobState::Completed:
        {
            std::optional<RayTracingPipelineOutcome> outcome = pipelineWorker->TakeCompleted(identity);

            if(!outcome || !outcome->succeeded || outcome->device != rayTracingDevice || !outcome->pipeline)
            {
                fail("the " + description.shaderPath.generic_string() + " TraceRay pipeline could not be created.");
                return combined;
            }

            outcome->pipeline->SetIdentity(identity);
            m_traceRayPipelines[slot] = std::move(outcome->pipeline);
            continue;
        }
        case RayTracingPipelineJobState::None:
            break;
        }

        if(!compiled->snapshot)
        {
            compiled->snapshot = std::make_shared<const std::vector<char>>(compiled->library.bytecode);
        }

        RayTracingPipelineRequest request{};
        request.key = identity;
        request.device = rayTracingDevice;
        request.library = compiled->snapshot;
        request.description = description;

        if(!pipelineWorker->Submit(std::move(request)))
        {
            fail("the " + description.shaderPath.generic_string() + " TraceRay pipeline could not be queued.");
            return combined;
        }

        pending(ShaderLibraryPreparationState::PreparingPipelines);
    }

    if(combined.state == ShaderLibraryPreparationState::Ready && !m_rayQuerySlots.empty())
    {
        m_traceRayFallbacksReady = true;
        Log::Info("TraceRay visibility fallback ready for " + std::to_string(m_rayQuerySlots.size()) +
            " RayQuery pipelines; TraceRay secondary shadows render from now on.");
    }

    return combined;
}

std::filesystem::path PathTraceReferencePass::SlotLibraryPath(const std::filesystem::path& path) const
{
    // M4.2C sampled permutations (M42A/) are already RayQuery twins (or SHARC update libraries): never mapped to GI6/
    // (GI6/M42A/... does not exist; mapping it made every sampled image permutation unavailable in RayQuery-only runs).
    if(m_rayQueryOnly && !path.empty() && *path.begin() != "M42A")
    {
        if(const std::optional<std::filesystem::path> twin = RayQueryTwinLibraryPath(path))
        {
            return *twin;
        }
    }

    return path;
}

bool PathTraceReferencePass::LibrarySelectionFixed() const
{
    // Libraries and pipelines are keyed by primary, not by variant, so the choice is fixed once anything has
    // been compiled, submitted or created from it.
    const bool anyPipeline = std::find(std::begin(m_pipelineReady), std::end(m_pipelineReady), true) !=
        std::end(m_pipelineReady);

    return m_initialized || anyPipeline || !m_libraries.empty() || !m_failedLibraries.empty();
}

bool PathTraceReferencePass::SelectLibraryVariant(PathTraceLibraryVariant variant)
{
    if(variant == m_libraryVariant)
    {
        return true;
    }

    if(LibrarySelectionFixed())
    {
        return false;
    }

    m_libraryVariant = variant;
    return true;
}

std::string PathTraceReferencePass::TroubleshootingHint() const
{
    if(m_libraryVariant == PathTraceLibraryVariant::SM66)
    {
        return {};
    }

    return std::string(" (library variant ") + PathTraceLibraryVariantName(m_libraryVariant) +
        "; set ENGINE_PATH_TRACE_LIBRARIES=sm66 to use the conventional SM 6.6 libraries)";
}

bool PathTraceReferencePass::Initialize(
    GraphicsDevice& graphicsDevice,
    [[maybe_unused]] ShaderLibrary& shaderLibrary,
    DescriptorHeap& descriptorHeap,
    unsigned int width,
    unsigned int height,
    std::string& failureReason)
{
    ReleaseResources();

    if(!graphicsDevice.SupportsRayTracing() || !graphicsDevice.GetRayTracingDevice())
    {
        failureReason = "DXR ray tracing is not supported by this device.";
        return false;
    }

    if(width == 0 || height == 0)
    {
        failureReason = "The scene extent is empty.";
        return false;
    }

    // Startup work (4.1): the targets only. Every primary's pipeline, the Camera (Reference) one included, is created by
    // EnsurePrimaryPipeline for the mode that records it, so ReSTIR PT Enhanced (which records none of them) never builds
    // one. Compiled libraries survive, including those accepted from the async worker.
    if(!CreateTextures(graphicsDevice.GetDevice(), descriptorHeap, width, height))
    {
        failureReason = "Path tracing accumulation resources or descriptors could not be allocated.";
        ReleaseResources();
        return false;
    }

    m_initialized = true;
    return true;
}

bool PathTraceReferencePass::EnsurePrimaryPipeline(
    GraphicsDevice& graphicsDevice,
    ShaderLibrary& shaderLibrary,
    PathTracePrimary primary,
    std::string& failureReason)
{
    TransitionTiming::Scope er1Scope("EnsurePrimaryPipeline", 0.5);
    const size_t index = static_cast<size_t>(primary);

    if(!m_initialized)
    {
        failureReason = "The path tracer is not initialized.";
        return false;
    }

    // RTXPT.3: ReSTIR DI is the split pipeline pair, not a pipeline of its own.
    if(primary == PathTracePrimary::RasterReSTIRDI)
    {
        return EnsureReSTIRDISplitPipelines(graphicsDevice, shaderLibrary, failureReason);
    }

    if(m_pipelineReady[index])
    {
        return true;
    }

    if(m_pipelineFailed[index])
    {
        failureReason = m_pipelineFailure[index];
        return false;
    }

    // A library cooked before RTXPT.2 R3 lacks this export, and a state object naming a missing export is a
    // D3D12 error. The export's name must therefore appear in the library's DXIL function table first.
    const RayTracingPipelineDescription description =
        BuildPathTracePipelineDescription(primary, m_libraryVariant);
    const std::string libraryName = description.shaderPath.generic_string();
    const ShaderLibraryCompileResult* library = AcquireLibrary(shaderLibrary, description.shaderPath);

    if(!library)
    {
        m_pipelineFailure[index] = "The " + libraryName + " DXR library is unavailable or failed to compile" +
            TroubleshootingHint() + ".";
    }
    else if(!LibraryHasEntryPoint(library->bytecode, description))
    {
        m_pipelineFailure[index] = "The " + libraryName + " DXR library has no entry point for this primary "
            "(a shader bundle from before RTXPT.2 R3).";
    }
    else if(!InitializeVisibilityPipelines(graphicsDevice, shaderLibrary, m_pipelines[index], library->bytecode, description))
    {
        m_pipelineFailure[index] = "The " + libraryName + " DXR pipeline could not be created for this primary" +
            TroubleshootingHint() + ".";
    }
    else
    {
        m_pipelineReady[index] = true;
        return true;
    }

    m_pipelineFailed[index] = true;
    failureReason = m_pipelineFailure[index];
    return false;
}

ShaderLibraryPreparation PathTraceReferencePass::PrepareLibrary(
    ShaderLibrary& shaderLibrary,
    ShaderLibraryCompileWorker& worker,
    PathTracePrimary primary)
{
    return PrepareLibrary(shaderLibrary, worker, PathTraceLibraryPath(primary, m_libraryVariant));
}

ShaderLibraryPreparation PathTraceReferencePass::PreparePackagedLibrary(
    ShaderLibrary& shaderLibrary,
    const std::filesystem::path& path,
    bool optional)
{
    const std::string libraryName = path.generic_string();
    ShaderLibraryPreparation preparation{};

    for(const CompiledLibrary& compiled : m_libraries)
    {
        if(compiled.path == path && !compiled.library.bytecode.empty())
        {
            preparation.state = ShaderLibraryPreparationState::Ready;
            return preparation;
        }
    }

    // Cooked bytes never change, so a failure is final for the session; it is reported once.
    const auto failed = m_packagedLibraryFailures.find(path);

    if(failed != m_packagedLibraryFailures.end())
    {
        preparation.state = ShaderLibraryPreparationState::Failed;
        preparation.diagnostic = failed->second;
        return preparation;
    }

    ShaderLibraryCompileResult library;
    std::string problem;

    if(!shaderLibrary.AcquirePackagedLibrary(path, library, problem))
    {
        preparation.state = ShaderLibraryPreparationState::Failed;
        preparation.diagnostic = "The " + libraryName + " DXR library " + problem + ".";
        m_packagedLibraryFailures.emplace(path, preparation.diagnostic);
        const bool missingTwin = optional && !shaderLibrary.HasPackagedLibrary(path);

        if(missingTwin)
        {
            ReportMissingPackagedTwin(path);
        }
        else
        {
            Log::Error(preparation.diagnostic);
        }

        return preparation;
    }

    m_libraries.push_back(CompiledLibrary{path, std::move(library)});
    m_libraries.back().revision = ++m_libraryRevisionCounter;
    preparation.state = ShaderLibraryPreparationState::Ready;
    return preparation;
}

void PathTraceReferencePass::ReportMissingPackagedTwin(const std::filesystem::path& path)
{
    // One report per twin, however many pipelines pair with it.
    if(m_reportedMissingTwins.insert(path.generic_string()).second)
    {
        Log::Warning(std::string("GI.6") + " RayQuery variant is not in this game's shaders; the "
            "original TraceRay pipeline is used: " + path.generic_string());
    }
}

ShaderLibraryPreparation PathTraceReferencePass::PrepareLibrary(
    ShaderLibrary& shaderLibrary,
    ShaderLibraryCompileWorker& worker,
    const std::filesystem::path& path)
{
    TransitionTiming::Scope er1Scope("PrepareLibrary", 0.5);

    // PS.5B.1: packaged games have no compiler; their cooked DXIL is the library, admitted without the worker.
    if(shaderLibrary.IsPackaged())
    {
        return PreparePackagedLibrary(shaderLibrary, path, !m_rayQueryOnly && RayQueryTwinOf(path));
    }
    const std::string libraryName = path.generic_string();
    ShaderLibraryPreparation preparation{};

    switch(worker.GetState(path))
    {
    case ShaderLibraryCompileState::Queued:
        preparation.state = ShaderLibraryPreparationState::Queued;
        return preparation;
    case ShaderLibraryCompileState::Compiling:
        preparation.state = ShaderLibraryPreparationState::Compiling;
        return preparation;
    case ShaderLibraryCompileState::Completed:
    case ShaderLibraryCompileState::None:
        break;
    }

    std::optional<ShaderLibraryCompileOutcome> completed = worker.TakeCompleted(path);

    if(completed)
    {
        DxilLibraryCache::Report(path, completed->library);
    }

    const auto failed = std::find_if(m_failedLibraries.begin(), m_failedLibraries.end(),
        [&](const FailedLibrary& failedLibrary)
        {
            return failedLibrary.path == path;
        });

    // A result is advisory until accepted here: one compiled from sources that have since changed, whether
    // it succeeded or failed, is discarded and compiled again.
    if(completed && !ShaderLibraryCompileWorker::IsCurrent(*completed))
    {
        Log::Info("Discarded a stale " + libraryName + " compilation; its sources changed.");
        return SubmitLibrary(shaderLibrary, worker, path);
    }

    if(completed && !completed->succeeded)
    {
        Log::Error("The " + libraryName + " DXR library failed to compile" + TroubleshootingHint() + ":\n" +
            completed->diagnostics);

        if(failed != m_failedLibraries.end())
        {
            m_failedLibraries.erase(failed);
        }

        preparation.state = ShaderLibraryPreparationState::Failed;
        preparation.diagnostic = "The " + libraryName + " DXR library failed to compile" + TroubleshootingHint() +
            ":\n" + completed->diagnostics;
        m_failedLibraries.push_back(FailedLibrary{path, std::move(*completed)});
        return preparation;
    }

    if(completed)
    {
        if(failed != m_failedLibraries.end())
        {
            m_failedLibraries.erase(failed);
        }

        CompiledLibrary* entry = nullptr;

        for(CompiledLibrary& compiled : m_libraries)
        {
            if(compiled.path == path)
            {
                entry = &compiled;
                break;
            }
        }

        if(!entry)
        {
            entry = &m_libraries.emplace_back(CompiledLibrary{path, {}});
        }

        entry->library = std::move(completed->library);
        entry->revision = ++m_libraryRevisionCounter;
        entry->snapshot.reset();

        // A new revision may fix what made a pipeline fail. Pipelines already created keep their state
        // objects, as they do under synchronous reuse.
        for(size_t index = 0; index < PrimaryCount; ++index)
        {
            const PathTracePrimary builtPrimary = static_cast<PathTracePrimary>(index);

            if(PathTraceLibraryPath(builtPrimary, m_libraryVariant) == path)
            {
                m_pipelineFailed[index] = false;
                m_pipelineFailure[index].clear();
            }
        }

        // The hybrid direct pipeline comes from the reference library too.
        m_splitPipelinesFailed = false;
        m_splitPipelineFailure.clear();

        // RTXPT D.1B.2: the extraction pipelines come from the same libraries.
        m_extractSplitFailed = false;
        m_extractSplitFailure.clear();

        // SHARC.4D: the learning libraries include the reference library (NVIDIA SHARC's too).
        for(auto& set : m_radianceCacheSets)
        {
            for(RadianceCacheLearningPipeline& learning : set)
            {
                learning.failed = false;
                learning.failure.clear();
            }
        }

        Log::Info("Accepted the asynchronously compiled " + libraryName + " DXR library.");
        preparation.state = ShaderLibraryPreparationState::Ready;
        preparation.acceptedNewRevision = true;
        return preparation;
    }

    // An unchanged failure is reported again without recompiling; a changed one is retried.
    if(failed != m_failedLibraries.end())
    {
        if(ShaderLibraryCompileWorker::IsCurrent(failed->outcome))
        {
            preparation.state = ShaderLibraryPreparationState::Failed;
            preparation.diagnostic = "The " + libraryName + " DXR library failed to compile" + TroubleshootingHint() +
                ":\n" + failed->outcome.diagnostics;
            return preparation;
        }

        m_failedLibraries.erase(failed);
        return SubmitLibrary(shaderLibrary, worker, path);
    }

    for(const CompiledLibrary& compiled : m_libraries)
    {
        if(compiled.path == path && shaderLibrary.IsLibraryCurrent(path, compiled.library))
        {
            preparation.state = ShaderLibraryPreparationState::Ready;
            return preparation;
        }
    }

    return SubmitLibrary(shaderLibrary, worker, path);
}

ShaderLibraryPreparation PathTraceReferencePass::SubmitLibrary(
    ShaderLibrary& shaderLibrary,
    ShaderLibraryCompileWorker& worker,
    const std::filesystem::path& path)
{
    ShaderLibraryPreparation preparation{};
    ShaderLibraryCompileRequest request{};

    if(!shaderLibrary.CreateLibraryCompileRequest(path, request) || !worker.Submit(request))
    {
        preparation.state = ShaderLibraryPreparationState::Failed;
        preparation.diagnostic = "The " + path.generic_string() + " DXR library could not be queued for compilation.";
        return preparation;
    }

    preparation.state = ShaderLibraryPreparationState::Queued;
    return preparation;
}

std::vector<PathTraceLibraryRequirement> PathTraceReferencePass::GetRequiredLibraries(
    const PathTraceLibraryNeeds& needs) const
{
    std::vector<PathTraceLibraryRequirement> libraries;

    // Each pipeline library, followed by the RayQuery twin InitializeVisibilityPipelines pairs with it.
    const auto add = [&](const std::filesystem::path& path)
    {
        const auto listed = [&](const std::filesystem::path& candidate)
        {
            return std::any_of(libraries.begin(), libraries.end(),
                [&](const PathTraceLibraryRequirement& library)
                {
                    return library.path == candidate;
                });
        };

        const std::optional<std::filesystem::path> twinPath = RayQueryTwinLibraryPath(path);

        // Startup work (4.6): RayQuery-only, the twin is the library (required) and the original is not prepared.
        if(m_rayQueryOnly && twinPath)
        {
            if(!listed(*twinPath))
            {
                libraries.push_back(PathTraceLibraryRequirement{*twinPath, false});
            }
        }
        else
        {
            if(!listed(path))
            {
                libraries.push_back(PathTraceLibraryRequirement{path, false});
            }

            if(twinPath && !listed(*twinPath))
            {
                libraries.push_back(PathTraceLibraryRequirement{*twinPath, true});
            }
        }

        // M4.2C: the separate sampled-NEE permutation (optional: without it the exhaustive one runs).
        const std::optional<std::filesystem::path> sampledPath = SampledVariantLibraryPath(path);

        if(sampledPath && !listed(*sampledPath))
        {
            libraries.push_back(PathTraceLibraryRequirement{*sampledPath, true});
        }

        // M4.3: the ReGIR permutation of a direct pass (optional: without it the uniform candidates run).
        const std::optional<std::filesystem::path> regirPath = ReGIRVariantLibraryPath(path);

        if(regirPath && !listed(*regirPath))
        {
            libraries.push_back(PathTraceLibraryRequirement{*regirPath, true});
        }

        // ReSTIR DI estimator update: the split direct pass's stages, of the pass and its ReGIR permutation, and the hybrid's
        // ReSTIR GI stages (7-9) of the non-PSR passes, so cooked games carry them.
        std::vector<std::uint32_t> stages = SplitDirectStages(path);

        if(HybridGiRequested())
        {
            stages.insert(stages.end(), {7u, 8u, 9u});
        }

        // The hybrid firefly clamp: stage 10 of the extraction passes only.
        if(HybridFireflyRequested() && IsExtractionDirectPass(path))
        {
            stages.push_back(10u);
        }

        for(const std::uint32_t stage : stages)
        {
            for(const std::optional<std::filesystem::path>& base : {std::optional<std::filesystem::path>(path), regirPath})
            {
                if(!base)
                {
                    continue;
                }

                if(const std::optional<std::filesystem::path> stagePath = StageVariantLibraryPath(*base, stage);
                    stagePath && !listed(*stagePath))
                {
                    libraries.push_back(PathTraceLibraryRequirement{*stagePath, true});
                }
            }
        }
    };

    // Startup work (4.1): Path Tracing (the hybrid) records its own compute kernels, the RTXDI direct pass and its extraction
    // pass (EnsureReSTIRDISplitPipelines creates both on activation; prepared here, the pipeline worker builds them before
    // activation instead of the render thread, which took 11 s on a driver-cold packaged launch, 2026-12-02) and, with
    // SHARC, the cache's training pipeline (its kernels query the cache themselves).
    if(needs.restirPt)
    {
        add(DirectPassDescription(false).shaderPath);
        add(DirectPassDescription(true).shaderPath);

        if(needs.radianceCache)
        {
            if(const char* training = RadianceCacheLibraryPath(m_libraryVariant, PathTraceRadianceCacheLibrary::Training,
                needs.radianceCacheImplementation))
            {
                add(training);
            }
        }

        return libraries;
    }

    // The Camera, Raster Primary and ReSTIR DI indirect pipelines and the Raster Primary and split indirect extraction exports
    // come from the same library.
    add(ReferenceLibraryPath(m_libraryVariant));

    // EnsureReSTIRDISplitPipelines creates the direct pass and, before the primary visibility selector is enabled,
    // the extraction direct pass (RayQuery 2M E3: their compute shaders in production).
    if(needs.primary == PathTracePrimary::RasterReSTIRDI)
    {
        add(DirectPassDescription(false).shaderPath);
        add(DirectPassDescription(true).shaderPath);
    }

    if(needs.radianceCache)
    {
        if(const char* training = RadianceCacheLibraryPath(m_libraryVariant, PathTraceRadianceCacheLibrary::Training,
            needs.radianceCacheImplementation))
        {
            add(training);
        }
    }

    return libraries;
}

std::vector<PathTraceLibraryRequirement> PathTraceReferencePass::GetPackagedLibraries()
{
    // A pass that has created nothing selects SM66, the only variant packaged games use. Startup work (4.6, decision 3):
    // RayQuery-only, so a game cooks the GI.6 twins without their TraceRay originals.
    const auto pass = std::make_unique<PathTraceReferencePass>();
    pass->m_rayQueryOnly = true;
    std::vector<PathTraceLibraryRequirement> libraries;

    // PS.5C: the ordinary path with every denoiser's extraction (PSR's lighting chains were retired on 2026-12-02).
    // PS.5D: each of those with SHARC (its training library). NVIDIA SHARC (the production cache) is cooked as compiled
    // DXIL; its shader source is never packaged.

    for(const bool sharc : {false, true})
    {
        for(const int signal : {0, 1, 2})
        {
            PathTraceLibraryNeeds needs{};
            needs.primary = PathTracePrimary::RasterReSTIRDI;
            needs.extraction = signal >= 1;
            needs.rawDiffuseHitDistance = signal == 2;
            needs.radianceCache = sharc;
            needs.radianceCacheImplementation = PathTraceRadianceCacheImplementation::Nvidia;

            for(PathTraceLibraryRequirement& library : pass->GetRequiredLibraries(needs))
            {
                if(std::none_of(libraries.begin(), libraries.end(),
                    [&](const PathTraceLibraryRequirement& listed) { return listed.path == library.path; }))
                {
                    libraries.push_back(std::move(library));
                }
            }
        }
    }

    return libraries;
}

std::vector<PathTraceReferencePass::PipelineRequirement> PathTraceReferencePass::GetRequiredPipelines(
    const PathTraceLibraryNeeds& needs) const
{
    std::vector<PipelineRequirement> pipelines;

    // Each pipeline, followed by the RayQuery twin InitializeVisibilityPipelines pairs with it.
    const auto add = [&](const RayTracingPipelineDescription& description)
    {
        const std::optional<std::filesystem::path> twinPath = RayQueryTwinLibraryPath(description.shaderPath);

        // Startup work (4.6): RayQuery-only, the slot's pipeline is the twin's (required); no TraceRay pipeline.
        if(m_rayQueryOnly && twinPath)
        {
            RayTracingPipelineDescription twin = description;
            twin.shaderPath = *twinPath;
            pipelines.push_back(PipelineRequirement{std::move(twin), false});
        }
        else
        {
            pipelines.push_back(PipelineRequirement{description, false});

            if(twinPath)
            {
                RayTracingPipelineDescription twin = description;
                twin.shaderPath = *twinPath;
                pipelines.push_back(PipelineRequirement{std::move(twin), true});
            }
        }

        // M4.2C: the separate sampled-NEE permutation, optional like the twin.
        if(const std::optional<std::filesystem::path> sampledPath = SampledVariantLibraryPath(description.shaderPath))
        {
            RayTracingPipelineDescription sampled = description;
            sampled.shaderPath = *sampledPath;
            pipelines.push_back(PipelineRequirement{std::move(sampled), true});
        }

        // M4.3: the ReGIR permutation of a direct pass, optional likewise.
        const std::optional<std::filesystem::path> regirPath = ReGIRVariantLibraryPath(description.shaderPath);

        if(regirPath)
        {
            RayTracingPipelineDescription regir = description;
            regir.shaderPath = *regirPath;
            pipelines.push_back(PipelineRequirement{std::move(regir), true});
        }

        // ReSTIR DI estimator update: the split direct pass's stages and the hybrid's GI stages, optional likewise.
        std::vector<std::uint32_t> stages = SplitDirectStages(description.shaderPath);

        if(HybridGiRequested())
        {
            stages.insert(stages.end(), {7u, 8u, 9u});
        }

        if(HybridFireflyRequested() && IsExtractionDirectPass(description.shaderPath))
        {
            stages.push_back(10u);
        }

        for(const std::uint32_t stage : stages)
        {
            for(const std::filesystem::path& base : {description.shaderPath, regirPath.value_or(std::filesystem::path())})
            {
                if(const std::optional<std::filesystem::path> stagePath = StageVariantLibraryPath(base, stage))
                {
                    RayTracingPipelineDescription staged = description;
                    staged.shaderPath = *stagePath;
                    pipelines.push_back(PipelineRequirement{std::move(staged), true});
                }
            }
        }
    };

    // Startup work (4.1): Path Tracing, as GetRequiredLibraries.
    if(needs.restirPt)
    {
        add(DirectPassDescription(false));
        add(DirectPassDescription(true));

        if(needs.radianceCache && RadianceCacheLibraryPath(m_libraryVariant, PathTraceRadianceCacheLibrary::Training,
            needs.radianceCacheImplementation))
        {
            add(BuildRadianceCachePipelineDescription(m_libraryVariant, PathTraceRadianceCacheLibrary::Training,
                needs.radianceCacheImplementation));
        }

        return pipelines;
    }

    const bool split = needs.primary == PathTracePrimary::RasterReSTIRDI;

    // EnsurePrimaryPipeline: a single-pipeline primary (the Camera one only for the Reference mode, startup work 4.1), or
    // the ReSTIR DI split pair and its extraction direct pass.
    if(split)
    {
        add(DirectPassDescription(false));
        add(DirectPassDescription(true));
    }
    else
    {
        add(BuildPathTracePipelineDescription(needs.primary, m_libraryVariant));
    }

    return pipelines;
}

std::uint64_t PathTraceReferencePass::LibraryRevision(const std::filesystem::path& path) const
{
    for(const CompiledLibrary& compiled : m_libraries)
    {
        if(compiled.path == path)
        {
            return compiled.revision;
        }
    }

    return 0;
}

bool PathTraceReferencePass::IsPipelineLive(const std::string& identity) const
{
    const auto live = [&](const RayTracingPipeline& pipeline)
    {
        return pipeline.IsInitialized() && pipeline.GetIdentity() == identity;
    };

    if(std::any_of(std::begin(m_pipelines), std::end(m_pipelines), live) || live(m_splitDirectPipeline) ||
        live(m_extractSplitDirectPipeline))
    {
        return true;
    }

    for(const auto& set : m_radianceCacheSets)
    {
        for(const RadianceCacheLearningPipeline& learning : set)
        {
            if(live(learning.pipeline))
            {
                return true;
            }
        }
    }

    for(const auto& [original, alternate] : m_rayQueryPipelines)
    {
        if(alternate && live(*alternate))
        {
            return true;
        }
    }

    return false;
}

std::string PathTraceReferencePass::PipelineKey(const RayTracingPipelineDescription& description)
{
    return PipelineDescriptionKey(description);
}

ShaderLibraryPreparationState PathTraceReferencePass::ObserveLibrary(const ShaderLibraryCompileWorker* worker, bool packaged,
    const std::filesystem::path& path, std::string& detail) const
{
    for(const CompiledLibrary& compiled : m_libraries)
    {
        if(compiled.path == path && !compiled.library.bytecode.empty())
        {
            return ShaderLibraryPreparationState::Ready;
        }
    }

    const bool failed = std::any_of(m_failedLibraries.begin(), m_failedLibraries.end(), [&](const FailedLibrary& library)
    {
        return library.path == path;
    });

    if(failed || m_packagedLibraryFailures.contains(path))
    {
        detail = path.filename().string() + " failed";
        return ShaderLibraryPreparationState::Failed;
    }

    if(packaged || !worker)
    {
        detail = path.filename().string() + (packaged ? " not admitted yet" : " compiled on first use (no worker)");
        return ShaderLibraryPreparationState::Queued;
    }

    switch(worker->GetState(path))
    {
    case ShaderLibraryCompileState::Queued:
        detail = path.filename().string() + " queued";
        return ShaderLibraryPreparationState::Queued;
    case ShaderLibraryCompileState::Compiling:
        detail = path.filename().string() + " compiling";
        return ShaderLibraryPreparationState::Compiling;
    case ShaderLibraryCompileState::Completed:
        detail = path.filename().string() + " compiled, not accepted yet";
        return ShaderLibraryPreparationState::Compiling;
    case ShaderLibraryCompileState::None:
        break;
    }

    detail = path.filename().string() + " not requested yet";
    return ShaderLibraryPreparationState::Queued;
}

ShaderLibraryPreparationState PathTraceReferencePass::ObservePipeline(const RayTracingPipelineWorker* worker, ID3D12Device5* device,
    const PipelineRequirement& requirement, std::string& detail) const
{
    const RayTracingPipelineDescription& description = requirement.description;
    const CompiledLibrary* library = nullptr;

    for(const CompiledLibrary& compiled : m_libraries)
    {
        if(compiled.path == description.shaderPath)
        {
            library = &compiled;
            break;
        }
    }

    const std::string name = description.shaderPath.filename().string();

    if(!library || library->library.bytecode.empty())
    {
        detail = name + " library not accepted";
        return requirement.optional ? ShaderLibraryPreparationState::Ready : ShaderLibraryPreparationState::Queued;
    }

    const std::string key = PipelineDescriptionKey(description);

    if(IsPipelineLive(key + "#" + std::to_string(library->revision)))
    {
        return ShaderLibraryPreparationState::Ready;
    }

    const auto prepared = m_preparedPipelines.find(key);

    if(prepared != m_preparedPipelines.end() && prepared->second.revision == library->revision && prepared->second.device == device)
    {
        return ShaderLibraryPreparationState::Ready;
    }

    const auto failed = m_failedPipelines.find(key);

    if(failed != m_failedPipelines.end() && failed->second == library->revision)
    {
        detail = name + " pipeline failed";
        return requirement.optional ? ShaderLibraryPreparationState::Ready : ShaderLibraryPreparationState::Failed;
    }

    if(!worker)
    {
        detail = name + " pipeline created on first use (no worker)";
        return ShaderLibraryPreparationState::PreparingPipelines;
    }

    switch(worker->GetState(key + "#" + std::to_string(library->revision)))
    {
    case RayTracingPipelineJobState::Queued:
    case RayTracingPipelineJobState::Creating:
        detail = name + " pipeline creating";
        return ShaderLibraryPreparationState::PreparingPipelines;
    case RayTracingPipelineJobState::Completed:
        detail = name + " pipeline created, not adopted yet";
        return ShaderLibraryPreparationState::PreparingPipelines;
    case RayTracingPipelineJobState::None:
        break;
    }

    detail = name + " pipeline not requested yet";
    return ShaderLibraryPreparationState::PreparingPipelines;
}

ShaderLibraryPreparation PathTraceReferencePass::PreparePipelines(RayTracingPipelineWorker& worker, ID3D12Device5* device,
    const PathTraceLibraryNeeds& needs, const std::vector<std::filesystem::path>* acceptedLibraries, bool background)
{
    TransitionTiming::Scope er1Scope("PreparePipelines", 0.5);
    ShaderLibraryPreparation combined{};
    combined.state = ShaderLibraryPreparationState::Ready;

    const auto worse = [&](ShaderLibraryPreparationState state, const std::string& diagnostic)
    {
        if(combined.state == ShaderLibraryPreparationState::Failed)
        {
            return;
        }

        if(state == ShaderLibraryPreparationState::Failed || combined.state == ShaderLibraryPreparationState::Ready)
        {
            combined.state = state;
            combined.diagnostic = diagnostic;
        }
    };

    for(const PipelineRequirement& requirement : GetRequiredPipelines(needs))
    {
        const RayTracingPipelineDescription& description = requirement.description;
        const std::string libraryName = description.shaderPath.generic_string();
        CompiledLibrary* library = nullptr;

        if(acceptedLibraries && std::find(acceptedLibraries->begin(), acceptedLibraries->end(), description.shaderPath) ==
            acceptedLibraries->end())
        {
            continue;
        }

        for(CompiledLibrary& compiled : m_libraries)
        {
            if(compiled.path == description.shaderPath)
            {
                library = &compiled;
                break;
            }
        }

        // A twin whose library failed keeps its pipeline on TraceRay, as InitializeVisibilityPipelines does.
        if(!library || library->library.bytecode.empty())
        {
            if(!requirement.optional)
            {
                worse(ShaderLibraryPreparationState::Failed, "The " + libraryName + " DXR library is unavailable.");
            }

            continue;
        }

        const std::string key = PipelineDescriptionKey(description);
        const std::string identity = key + "#" + std::to_string(library->revision);

        if(IsPipelineLive(identity))
        {
            continue;
        }

        const auto prepared = m_preparedPipelines.find(key);

        if(prepared != m_preparedPipelines.end() && prepared->second.revision == library->revision &&
            prepared->second.device == device)
        {
            continue;
        }

        const auto failed = m_failedPipelines.find(key);

        if(failed != m_failedPipelines.end() && failed->second == library->revision)
        {
            if(!requirement.optional)
            {
                worse(ShaderLibraryPreparationState::Failed, "The " + libraryName + " DXR pipeline could not be created.");
            }

            continue;
        }

        switch(worker.GetState(identity))
        {
        case RayTracingPipelineJobState::Queued:
        case RayTracingPipelineJobState::Creating:
            worse(ShaderLibraryPreparationState::PreparingPipelines, "");
            continue;
        case RayTracingPipelineJobState::Completed:
        {
            std::optional<RayTracingPipelineOutcome> outcome = worker.TakeCompleted(identity);

            // The identity carries the revision; the device must be this one too.
            if(outcome && outcome->succeeded && outcome->device == device)
            {
                m_preparedPipelines[key] = PreparedPipeline{library->revision, device, std::move(outcome->pipeline)};
                continue;
            }

            if(outcome && outcome->device != device)
            {
                ++m_pipelineStatistics.discarded;
                break;
            }

            ++m_pipelineStatistics.failures;
            m_failedPipelines[key] = library->revision;
            Log::Error("Background creation of the " + libraryName + " DXR pipeline failed" +
                (requirement.optional ? " (its TraceRay pipeline is kept)." : "."));

            if(!requirement.optional)
            {
                worse(ShaderLibraryPreparationState::Failed, "The " + libraryName + " DXR pipeline could not be created.");
            }

            continue;
        }
        case RayTracingPipelineJobState::None:
            break;
        }

        if(!library->snapshot)
        {
            library->snapshot = std::make_shared<const std::vector<char>>(library->library.bytecode);
        }

        RayTracingPipelineRequest request{};
        request.key = identity;
        request.device = device;
        request.library = library->snapshot;
        request.description = description;
        request.failForTesting = !m_pipelineFailureForTesting.empty() &&
            key.find(m_pipelineFailureForTesting) != std::string::npos;
        request.background = background;

        if(!worker.Submit(std::move(request)))
        {
            worse(ShaderLibraryPreparationState::Failed, "The " + libraryName + " DXR pipeline could not be queued.");
            continue;
        }

        ++m_pipelineStatistics.submitted;
        worse(ShaderLibraryPreparationState::PreparingPipelines, "");
    }

    return combined;
}

bool PathTraceReferencePass::CreatePipeline(GraphicsDevice& device, RayTracingPipeline& slot,
    const std::vector<char>& bytecode, const RayTracingPipelineDescription& requestedDescription)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::PathTracing);
    // Startup work (4.6): RayQuery-only, the slot is built from the twin's library (AcquireLibrary returned its bytes).
    RayTracingPipelineDescription description = requestedDescription;
    description.shaderPath = SlotLibraryPath(description.shaderPath);

    const std::string key = PipelineDescriptionKey(description);
    const std::uint64_t revision = LibraryRevision(description.shaderPath);
    const std::string identity = key + "#" + std::to_string(revision);
    ID3D12Device5* const rayTracingDevice = device.GetRayTracingDevice();

    const auto prepared = m_preparedPipelines.find(key);

    if(prepared != m_preparedPipelines.end())
    {
        PreparedPipeline candidate = std::move(prepared->second);
        m_preparedPipelines.erase(prepared);

        // Adopted only at this library revision on this device; anything else is discarded (it was never used).
        if(candidate.revision == revision && candidate.device == rayTracingDevice && candidate.pipeline)
        {
            slot.Shutdown();
            slot.Swap(*candidate.pipeline);
            slot.SetIdentity(identity);
            ++m_pipelineStatistics.adopted;
            return true;
        }

        ++m_pipelineStatistics.discarded;
    }

    const auto failed = m_failedPipelines.find(key);

    if(failed != m_failedPipelines.end() && failed->second == revision)
    {
        return false;
    }

    ++m_pipelineStatistics.synchronous;

    if(!slot.Initialize(rayTracingDevice, bytecode, description))
    {
        return false;
    }

    slot.SetIdentity(identity);
    return true;
}

const ShaderLibraryCompileResult* PathTraceReferencePass::AcquireLibrary(
    ShaderLibrary& shaderLibrary,
    const std::filesystem::path& requestedPath)
{
    // Startup work (4.6): RayQuery-only, a slot's library is its twin.
    const std::filesystem::path path = SlotLibraryPath(requestedPath);
    CompiledLibrary* entry = nullptr;

    for(CompiledLibrary& compiled : m_libraries)
    {
        if(compiled.path == path)
        {
            entry = &compiled;
            break;
        }
    }

    // Reused only while every source the compilation read is unchanged; otherwise it compiles again, exactly
    // as each pipeline used to.
    if(entry && shaderLibrary.IsLibraryCurrent(path, entry->library))
    {
        return &entry->library;
    }

    // ER.1 Phase 2: a failure the worker reported for the current sources would fail again; it is not recompiled
    // here (PrepareLibrary retries it once the sources change).
    const bool failedCurrent = std::any_of(m_failedLibraries.begin(), m_failedLibraries.end(),
        [&](const FailedLibrary& failedLibrary)
        {
            return failedLibrary.path == path && ShaderLibraryCompileWorker::IsCurrent(failedLibrary.outcome);
        });

    if(failedCurrent)
    {
        return nullptr;
    }

    if(!entry)
    {
        entry = &m_libraries.emplace_back(CompiledLibrary{path, {}});
    }

    TransitionTiming::Scope er1Scope("Main-thread CompileLibrary " + path.generic_string(), 0.1,
        TransitionTiming::TransitionsAndStartup);
    if(!shaderLibrary.CompileLibrary(path, entry->library))
    {
        entry->library = {};
        entry->revision = ++m_libraryRevisionCounter;
        entry->snapshot.reset();
        return nullptr;
    }

    entry->revision = ++m_libraryRevisionCounter;
    entry->snapshot.reset();
    return &entry->library;
}

bool PathTraceReferencePass::CreateTextures(
    ID3D12Device* device,
    DescriptorHeap& descriptorHeap,
    unsigned int width,
    unsigned int height)
{
    if(!device || width == 0 || height == 0)
    {
        return false;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::PathTracing);

    constexpr D3D12_RESOURCE_FLAGS unorderedAccess = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    constexpr D3D12_RESOURCE_STATES initialState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

    if(!m_accumulationTexture.Initialize(device, width, height, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT,
        unorderedAccess, initialState) ||
        !m_accumulationTexture.CreateSRV(device, descriptorHeap) ||
        !m_accumulationTexture.CreateUAV(device, descriptorHeap))
    {
        Log::Error("Failed to create the path tracing accumulation texture.");
        return false;
    }

    m_accumulationTexture.GetResource()->SetName(L"Path Trace Accumulation");

    if(!m_outputTexture.Initialize(device, width, height, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT,
        unorderedAccess, initialState) ||
        !m_outputTexture.CreateSRV(device, descriptorHeap) ||
        !m_outputTexture.CreateUAV(device, descriptorHeap))
    {
        Log::Error("Failed to create the path tracing output texture.");
        return false;
    }

    m_outputTexture.GetResource()->SetName(L"Path Trace Output");

    // Statistics survive resize: they are cumulative and only read as differences.
    if(!m_statisticsTexture.GetResource())
    {
        // Accumulated with InterlockedAdd from creation and never cleared, so committed (zeroed) memory, for the session.
        const TextureMemoryAllocator::CommittedTargetScope committedStatistics;

        if(!m_statisticsTexture.Initialize(device, StatisticsWidth, 1, 1, 1, DXGI_FORMAT_R32_UINT,
            unorderedAccess, initialState) ||
            !m_statisticsTexture.CreateUAV(device, descriptorHeap))
        {
            Log::Error("Failed to create the path tracing statistics texture.");
            return false;
        }

        m_statisticsTexture.GetResource()->SetName(L"Path Trace Statistics");
    }

    m_width = width;
    m_height = height;
    return true;
}

void PathTraceReferencePass::ReleaseTextures()
{
    m_accumulationTexture.Shutdown();
    m_outputTexture.Shutdown();

    // Sized for the old extent; the next split frame, or extraction frame, allocates them again.
    ReleaseSplitDirectRadiance();
    m_diffuseTexture.Shutdown();
    m_specularTexture.Shutdown();
    m_rawDiffuseHitDistanceTexture.Shutdown();
}

bool PathTraceReferencePass::Resize(
    ID3D12Device* device,
    DescriptorHeap& descriptorHeap,
    unsigned int width,
    unsigned int height)
{
    if(!m_initialized)
    {
        return true;
    }

    ReleaseTextures();

    if(!CreateTextures(device, descriptorHeap, width, height))
    {
        Shutdown();
        return false;
    }

    return true;
}

bool PathTraceReferencePass::Execute(
    PathTracePrimary primary,
    ID3D12GraphicsCommandList4* commandList,
    DescriptorHeap& descriptorHeap,
    const RayTracingSceneResources& rayTracingScene,
    D3D12_GPU_VIRTUAL_ADDRESS constantsAddress,
    D3D12_GPU_VIRTUAL_ADDRESS sceneLightConstantsAddress,
    unsigned int width,
    unsigned int height)
{
    m_rawDiffuseHitDistanceWritten = false;
    m_splitDirectDiffuseWritten = false;
#if PATH_TRACE_SHARC_SPATIAL_DIAGNOSTIC != 0
    m_sharcDiagnosticWritten = false;
#endif

    // Path Tracing (the hybrid) records through ExecuteReSTIRDISplit and ExecuteReSTIRPT; its own pipeline slot is never
    // created.
    if(!m_initialized || !commandList || width != m_width || height != m_height ||
        primary == PathTracePrimary::RasterReSTIRDI || !m_pipelineReady[static_cast<size_t>(primary)])
    {
        return false;
    }

    m_accumulationTexture.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_outputTexture.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_statisticsTexture.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    RayTracingPipeline& pipeline = VisibilityPipeline(m_pipelines[static_cast<size_t>(primary)]);
    pipeline.Bind(commandList);
    commandList->SetComputeRootShaderResourceView(0, rayTracingScene.GetTopLevel().GetGPUAddress());
    commandList->SetComputeRootDescriptorTable(1, descriptorHeap.GetGPUHandle(m_accumulationTexture.GetUAVIndex()));
    commandList->SetComputeRootDescriptorTable(2, descriptorHeap.GetGPUHandle(m_outputTexture.GetUAVIndex()));
    commandList->SetComputeRootDescriptorTable(3, descriptorHeap.GetGPUHandle(m_statisticsTexture.GetUAVIndex()));
    commandList->SetComputeRootConstantBufferView(4, constantsAddress);
    commandList->SetComputeRootConstantBufferView(5, sceneLightConstantsAddress);
    pipeline.Dispatch(commandList, width, height);
    RecordOutputBarriers(commandList, false);
    return true;
}

void PathTraceReferencePass::ExecuteRadianceCacheTraining(
    ID3D12GraphicsCommandList4* commandList,
    DescriptorHeap& descriptorHeap,
    const RayTracingSceneResources& rayTracingScene,
    D3D12_GPU_VIRTUAL_ADDRESS constantsAddress,
    D3D12_GPU_VIRTUAL_ADDRESS sceneLightConstantsAddress,
    D3D12_GPU_VIRTUAL_ADDRESS trainingConstants,
    std::uint32_t threads)
{
    RadianceCacheLearningPipeline& training =
        m_radianceCache[static_cast<size_t>(PathTraceRadianceCacheLibrary::Training)];

    if(!m_initialized || !commandList || !training.ready || trainingConstants == 0 || threads == 0)
    {
        return;
    }

    // The Raster Primary root signature: the image tables are bound but the training shader writes none of them.
    RayTracingPipeline* trainingSelection = &training.pipeline;

    // M4.2C: on a sampled-training frame, the update library's sampled permutation where one was built.
    if(m_sampledTraining && trainingSelection == &training.pipeline && training.pipeline.GetSampledVariant())
    {
        trainingSelection = training.pipeline.GetSampledVariant();
        m_sampledTrainingRecorded = true;
    }

    RayTracingPipeline& trainingPipeline = *trainingSelection;
    if(!trainingPipeline.IsInitialized()) return;
    trainingPipeline.Bind(commandList);
    commandList->SetComputeRootShaderResourceView(0, rayTracingScene.GetTopLevel().GetGPUAddress());
    commandList->SetComputeRootDescriptorTable(1, descriptorHeap.GetGPUHandle(m_accumulationTexture.GetUAVIndex()));
    commandList->SetComputeRootDescriptorTable(2, descriptorHeap.GetGPUHandle(m_outputTexture.GetUAVIndex()));
    commandList->SetComputeRootDescriptorTable(3, descriptorHeap.GetGPUHandle(m_statisticsTexture.GetUAVIndex()));
    commandList->SetComputeRootConstantBufferView(4, constantsAddress);
    commandList->SetComputeRootConstantBufferView(5, sceneLightConstantsAddress);
    commandList->SetComputeRootConstantBufferView(6, trainingConstants);

    // R-48: the compute update shader runs one thread per training tile in 1D groups (PathTraceSharcNvTrainingCS).
    BeginPathTraceEvent(commandList, L"Engine/PT/SharcTraining");
    commandList->Dispatch((threads + SharcTrainingComputeGroupSize - 1u) / SharcTrainingComputeGroupSize, 1u, 1u);
    EndPathTraceEvent(commandList);

    // Default-path diagnostics (build\ptspeed\DEFAULT_PATH_REPORT.md), ENGINE_PTS_DIAG=4: training dispatched twice, the second
    // (SharcTrainingRepeat) on warm caches. Timing only: the cache trains twice.
    static const bool repeat = []
    {
        const char* value = std::getenv("ENGINE_PTS_DIAG");
        return value != nullptr && std::string(value) == "4";
    }();

    if(repeat)
    {
        D3D12_RESOURCE_BARRIER uav{};
        uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uav.UAV.pResource = nullptr;
        commandList->ResourceBarrier(1, &uav);
        BeginPathTraceEvent(commandList, L"Engine/PT/SharcTrainingRepeat");
        commandList->Dispatch((threads + SharcTrainingComputeGroupSize - 1u) / SharcTrainingComputeGroupSize, 1u, 1u);
        EndPathTraceEvent(commandList);
    }
}

bool PathTraceReferencePass::EnsureRadianceCacheLearning(
    GraphicsDevice& graphicsDevice,
    ShaderLibrary& shaderLibrary,
    std::string& failureReason,
    PathTraceRadianceCacheLibrary library)
{
    TransitionTiming::Scope er1Scope("EnsureRadianceCacheLearning", 0.5);
    if(!m_initialized)
    {
        failureReason = "The path tracer is not initialized.";
        return false;
    }

    RadianceCacheLearningPipeline& learning = m_radianceCache[static_cast<size_t>(library)];

    if(learning.ready)
    {
        return true;
    }

    if(learning.failed)
    {
        failureReason = learning.failure;
        return false;
    }

    if(!RadianceCacheLibraryPath(m_libraryVariant, library, m_radianceCacheImplementation))
    {
        failureReason = "NVIDIA SHARC has no library in this slot.";
        return false;
    }

    RayTracingPipelineDescription description = BuildRadianceCachePipelineDescription(m_libraryVariant, library,
        m_radianceCacheImplementation);

    const std::string libraryName = description.shaderPath.generic_string();
    const ShaderLibraryCompileResult* compiled = AcquireLibrary(shaderLibrary, description.shaderPath);

    if(!compiled)
    {
        learning.failure = "The " + libraryName + " DXR library is unavailable or failed to compile" +
            TroubleshootingHint() + ".";
    }
    else if(!LibraryHasEntryPoint(compiled->bytecode, description))
    {
        learning.failure = "The " + libraryName + " DXR library has no Raster Primary entry point.";
    }
    else if(!InitializeVisibilityPipelines(graphicsDevice, shaderLibrary, learning.pipeline, compiled->bytecode, description))
    {
        learning.failure = "The " + libraryName + " learning DXR pipeline could not be created" +
            TroubleshootingHint() + ".";
    }

    if(!learning.failure.empty())
    {
        learning.pipeline.Shutdown();
        learning.failed = true;
        failureReason = learning.failure;
        return false;
    }

    learning.ready = true;
    return true;
}

void PathTraceReferencePass::ExecuteReSTIRPT(
    ID3D12GraphicsCommandList* commandList,
    GpuTimestampProfiler& profiler,
    unsigned int frameIndex,
    DescriptorHeap& descriptorHeap,
    const RayTracingSceneResources& rayTracingScene,
    D3D12_GPU_VIRTUAL_ADDRESS constantsAddress,
    D3D12_GPU_VIRTUAL_ADDRESS sceneLightConstantsAddress,
    unsigned int width,
    unsigned int height,
    const BounceSplit& bounceSplit,
    D3D12_GPU_VIRTUAL_ADDRESS restirPtTransformsAddress,
    D3D12_GPU_VIRTUAL_ADDRESS restirPtGeometryChangesAddress,
    bool extract,
    bool rawDiffuseHitDistance)
{
    m_rawDiffuseHitDistanceWritten = false;
    m_splitDirectDiffuseWritten = false;
#if PATH_TRACE_SHARC_SPATIAL_DIAGNOSTIC != 0
    m_sharcDiagnosticWritten = false;
#endif

    const bool extractionReady = !extract || (m_diffuseTexture.GetResource() && m_specularTexture.GetResource());

    if(!m_initialized || !commandList || width != m_width || height != m_height || !extractionReady ||
        bounceSplit.constants.empty() || restirPtTransformsAddress == 0 || restirPtGeometryChangesAddress == 0)
    {
        return;
    }

    const bool raw = extract && rawDiffuseHitDistance && m_rawDiffuseHitDistanceTexture.GetResource();
    m_accumulationTexture.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_outputTexture.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_statisticsTexture.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    if(extract)
    {
        m_diffuseTexture.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        m_specularTexture.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }

    if(raw)
    {
        m_rawDiffuseHitDistanceTexture.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }

    // Every ReSTIR PT kernel shares one root layout; a pipeline change re-binds it.
    const auto bind = [&](const ComputePipeline& kernel, D3D12_GPU_VIRTUAL_ADDRESS kernelConstants)
    {
        kernel.Bind(commandList);
        commandList->SetComputeRootShaderResourceView(0, rayTracingScene.GetTopLevel().GetGPUAddress());
        commandList->SetComputeRootDescriptorTable(1, descriptorHeap.GetGPUHandle(m_accumulationTexture.GetUAVIndex()));
        commandList->SetComputeRootDescriptorTable(2, descriptorHeap.GetGPUHandle(m_outputTexture.GetUAVIndex()));
        commandList->SetComputeRootDescriptorTable(3, descriptorHeap.GetGPUHandle(m_statisticsTexture.GetUAVIndex()));
        commandList->SetComputeRootConstantBufferView(4, constantsAddress);
        commandList->SetComputeRootConstantBufferView(5, sceneLightConstantsAddress);
        commandList->SetComputeRootConstantBufferView(6, kernelConstants);
        // M5.1-4: the per-instance transforms (t1); the caller always provides at least one record.
        commandList->SetComputeRootShaderResourceView(7, restirPtTransformsAddress);
        // ECS phase 9 (9b-2): the geometry-change bits (t3); the transforms when there are none (never read then).
        commandList->SetComputeRootShaderResourceView(8, restirPtGeometryChangesAddress);
    };
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList2> immediateList;

    if(FAILED(commandList->QueryInterface(IID_PPV_ARGS(&immediateList))))
    {
        return;
    }

    // K1: one thread per pixel in 8 x 8 groups (RESTIR_PT_GROUP_SIZE).
    const UINT groupsX = (width + 7u) / 8u;
    const UINT groupsY = (height + 7u) / 8u;

    profiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::RestirPtInitial);

    // The bounce split: K1 traces x1's ray and lists the pixels whose ray hit, which K2 continues.
    m_hybridGiSamples.buffer.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    D3D12_RESOURCE_BARRIER written{};
    written.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    written.UAV.pResource = nullptr;

    // T4-D1: the sort's kernels take one constant buffer (RestirPtBounceSortConstants).
    const bool sorted = bounceSplit.sort != 0u && bounceSplit.sortScan && bounceSplit.sortScatter &&
        bounceSplit.sortConstants != 0;
    const auto bindSort = [&](const ComputePipeline& kernel)
    {
        kernel.Bind(commandList);
        commandList->SetComputeRootConstantBufferView(0, bounceSplit.sortConstants);
    };

    if(sorted && bounceSplit.clearSortCounts)
    {
        // A new list's key counts: the scan clears them (the offsets it writes are never read).
        bounceSplit.list->Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        bindSort(*bounceSplit.sortScan);
        commandList->Dispatch(2, 1, 1);
        commandList->ResourceBarrier(1, &written);
    }

    for(std::size_t sample = 0; sample < bounceSplit.constants.size(); ++sample)
    {
        // The list's counts, and each K2's group counts (K1 raises the second; 128 groups a row, RESTIR_PT_BOUNCE_GROUP_ROW), and
        // with the sort the scatter's (the larger sorted class's).
        bounceSplit.list->Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
        bounceSplit.arguments->Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
        const D3D12_GPU_VIRTUAL_ADDRESS argumentsAddress = bounceSplit.arguments->GetGPUAddress();
        const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER resets[] = {{bounceSplit.list->GetGPUAddress(), 0u},
            {bounceSplit.list->GetGPUAddress() + 4u, 0u}, {argumentsAddress, 128u}, {argumentsAddress + 4u, 0u},
            {argumentsAddress + 8u, 1u}, {argumentsAddress + 16u, 128u}, {argumentsAddress + 20u, 0u},
            {argumentsAddress + 24u, 1u}, {argumentsAddress + 32u, 128u}, {argumentsAddress + 36u, 0u},
            {argumentsAddress + 40u, 1u}};
        immediateList->WriteBufferImmediate(static_cast<UINT>(std::size(resets) - (sorted ? 0u : 3u)), resets, nullptr);
        bounceSplit.list->Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        bounceSplit.arguments->Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        bind(*bounceSplit.first, bounceSplit.constants[sample]);
        BeginPathTraceEvent(commandList, L"Engine/PT/ReSTIRPT/BounceFirst");
        commandList->Dispatch(groupsX, groupsY, 1);
        EndPathTraceEvent(commandList);
        commandList->ResourceBarrier(1, &written);
        bounceSplit.arguments->Transition(commandList, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);

        if(sorted)
        {
            // T4-D1: the sorted classes' key counts become offsets, then their entries move to the sorted list.
            BeginPathTraceEvent(commandList, L"Engine/PT/ReSTIRPT/BounceSort");
            bindSort(*bounceSplit.sortScan);
            commandList->Dispatch(2, 1, 1);
            commandList->ResourceBarrier(1, &written);
            bindSort(*bounceSplit.sortScatter);
            commandList->ExecuteIndirect(bounceSplit.signature, 1, bounceSplit.arguments->GetResource(), 32u, nullptr, 0);
            commandList->ResourceBarrier(1, &written);
            EndPathTraceEvent(commandList);
        }

        const auto dispatchClasses = [&](const ComputePipeline* const (&kernels)[2], D3D12_GPU_VIRTUAL_ADDRESS kernelConstants,
            const wchar_t* plainEvent, const wchar_t* fullEvent)
        {
            // The classes touch different pixels, so no barrier between them.
            for(std::size_t materialClass = 0; materialClass < 2; ++materialClass)
            {
                bind(*kernels[materialClass], kernelConstants);
                BeginPathTraceEvent(commandList, materialClass == 0 ? plainEvent : fullEvent);
                commandList->ExecuteIndirect(bounceSplit.signature, 1, bounceSplit.arguments->GetResource(),
                    16u * materialClass, nullptr, 0);
                EndPathTraceEvent(commandList);
            }
        };

        dispatchClasses(bounceSplit.second, bounceSplit.constants[sample], L"Engine/PT/ReSTIRPT/BounceSecondPlain",
            L"Engine/PT/ReSTIRPT/BounceSecondFull");

        // Default-path diagnostics, ENGINE_PTS_DIAG=4 (timing only): K2 again over the same lists, on warm caches.
        if(PtsDiagRepeatK2())
        {
            commandList->ResourceBarrier(1, &written);
            dispatchClasses(bounceSplit.second, bounceSplit.constants[sample], L"Engine/PT/ReSTIRPT/BounceSecondPlainRepeat",
                L"Engine/PT/ReSTIRPT/BounceSecondFullRepeat");
        }

        if(sample + 1 < bounceSplit.constants.size())
        {
            commandList->ResourceBarrier(1, &written);
        }
    }

    profiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::RestirPtInitial);

    // The reservoirs and pair records are raw buffers reached through the descriptor heap, so a global UAV barrier orders
    // each step after the initial pass.
    D3D12_RESOURCE_BARRIER ordering{};
    ordering.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    ordering.UAV.pResource = nullptr;

    m_rawDiffuseHitDistanceWritten = raw;
    RecordOutputBarriers(commandList, extract);
}

void PathTraceReferencePass::RecordOutputBarriers(ID3D12GraphicsCommandList* commandList, bool extract)
{
    // The next frame reads this frame's running mean; order the UAV accesses explicitly. The extraction outputs
    // are rewritten every extraction frame, so their writes are ordered too.
    D3D12_RESOURCE_BARRIER barriers[4]{};
    UINT barrierCount = 0;

    const auto addBarrier = [&](ID3D12Resource* resource)
    {
        barriers[barrierCount].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barriers[barrierCount].UAV.pResource = resource;
        ++barrierCount;
    };

    addBarrier(m_accumulationTexture.GetResource());
    addBarrier(m_statisticsTexture.GetResource());

    if(extract)
    {
        addBarrier(m_diffuseTexture.GetResource());
        addBarrier(m_specularTexture.GetResource());
    }

    commandList->ResourceBarrier(barrierCount, barriers);

    static const bool histogram = [] {
        const char* value = std::getenv("ENGINE_RAY_CONE_HISTOGRAM");
        return value != nullptr && std::string(value) == "1";
    }();

    if(histogram)
    {
        RecordRayConeHistogram(commandList);
    }
}

void PathTraceReferencePass::RecordRayConeHistogram(ID3D12GraphicsCommandList* commandList)
{
    constexpr std::uint64_t RayConeHistogramPeriod = 240;
    constexpr UINT RowPitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    const std::uint64_t phase = m_rayConeHistogramFrame++ % RayConeHistogramPeriod;

    if(!m_rayConeHistogramReadback)
    {
        Microsoft::WRL::ComPtr<ID3D12Device> device;

        if(FAILED(commandList->GetDevice(IID_PPV_ARGS(&device))))
        {
            return;
        }

        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = RowPitch;
        buffer.Height = 1;
        buffer.DepthOrArraySize = 1;
        buffer.MipLevels = 1;
        buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        if(FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            IID_PPV_ARGS(&m_rayConeHistogramReadback))))
        {
            return;
        }

        m_rayConeHistogramReadback->SetName(L"Ray Cone Histogram Readback");
    }

    if(phase == 0)
    {
        m_statisticsTexture.Transition(commandList, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION destination{};
        destination.pResource = m_rayConeHistogramReadback.Get();
        destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        destination.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R32_UINT;
        destination.PlacedFootprint.Footprint.Width = StatisticsWidth;
        destination.PlacedFootprint.Footprint.Height = 1;
        destination.PlacedFootprint.Footprint.Depth = 1;
        destination.PlacedFootprint.Footprint.RowPitch = RowPitch;
        D3D12_TEXTURE_COPY_LOCATION source{};
        source.pResource = m_statisticsTexture.GetResource();
        source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        commandList->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
        m_statisticsTexture.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        m_rayConeHistogramCopied = true;
        return;
    }

    if(phase != RayConeHistogramPeriod / 2 || !m_rayConeHistogramCopied)
    {
        return;
    }

    const D3D12_RANGE read{0, StatisticsWidth * sizeof(std::uint32_t)};
    void* mapped = nullptr;

    if(FAILED(m_rayConeHistogramReadback->Map(0, &read, &mapped)))
    {
        return;
    }

    const auto* texels = static_cast<const std::uint32_t*>(mapped);
    std::vector<std::uint64_t> counts(RayConeHistogramBins);

    for(unsigned int bin = 0; bin < RayConeHistogramBins; ++bin)
    {
        const unsigned int low = RayConeHistogramFirstTexel + bin * 2;
        counts[bin] = static_cast<std::uint64_t>(texels[low]) | (static_cast<std::uint64_t>(texels[low + 1]) << 32);
    }

    const D3D12_RANGE none{0, 0};
    m_rayConeHistogramReadback->Unmap(0, &none);

    if(m_rayConeHistogramLast.size() != counts.size())
    {
        m_rayConeHistogramLast.assign(counts.size(), 0);
    }

    std::uint64_t total = 0;
    std::vector<std::uint64_t> growth(counts.size());

    for(size_t bin = 0; bin < counts.size(); ++bin)
    {
        growth[bin] = counts[bin] - m_rayConeHistogramLast[bin];
        total += growth[bin];
    }

    m_rayConeHistogramLast = counts;

    if(total == 0)
    {
        return;
    }

    std::string line = "Ray cone histogram (base color level at hits, % of " + std::to_string(total) + "):";

    for(size_t bin = 0; bin < growth.size(); ++bin)
    {
        if(growth[bin] == 0)
        {
            continue;
        }

        // Bins: levels 0-15, then no cone, then textures with a single level.
        char label[16];
        if(bin < 16)
        {
            std::snprintf(label, sizeof(label), "L%zu", bin);
        }
        else
        {
            std::snprintf(label, sizeof(label), "%s", bin == 16 ? "none" : "single");
        }

        char entry[48];
        std::snprintf(entry, sizeof(entry), " %s=%.2f", label,
            100.0 * static_cast<double>(growth[bin]) / static_cast<double>(total));
        line += entry;
    }

    Log::Info(line);
}

bool PathTraceReferencePass::EnsureReSTIRDISplitPipelines(
    GraphicsDevice& graphicsDevice,
    ShaderLibrary& shaderLibrary,
    std::string& failureReason)
{
    TransitionTiming::Scope er1Scope("EnsureReSTIRDISplitPipelines", 0.5);
    if(!m_initialized)
    {
        failureReason = "The path tracer is not initialized.";
        return false;
    }

    if(m_splitPipelinesReady)
    {
        return true;
    }

    if(m_splitPipelinesFailed)
    {
        failureReason = m_splitPipelineFailure;
        return false;
    }

    // The hybrid's direct pass (the old estimator's indirect pass was retired on 2026-12-02).
    {
        // RayQuery 2M E3: the direct pass's own description (its compute shader in production).
        const RayTracingPipelineDescription description = DirectPassDescription(false);
        const std::string libraryName = description.shaderPath.generic_string();
        const ShaderLibraryCompileResult* library = AcquireLibrary(shaderLibrary, description.shaderPath);

        if(!library)
        {
            m_splitPipelineFailure = "The " + libraryName + " DXR library is unavailable or failed to compile" +
                TroubleshootingHint() + ".";
        }
        else if(!LibraryHasEntryPoint(library->bytecode, description))
        {
            m_splitPipelineFailure = "The " + libraryName + " DXR library has no ReSTIR DI direct entry point.";
        }
        else if(!InitializeVisibilityPipelines(graphicsDevice, shaderLibrary, m_splitDirectPipeline, library->bytecode,
            description))
        {
            m_splitPipelineFailure = "The " + libraryName + " split ReSTIR DI DXR pipeline could not be created" +
                TroubleshootingHint() + ".";
        }

        if(!m_splitPipelineFailure.empty())
        {
            m_splitDirectPipeline.Shutdown();
            m_splitPipelinesFailed = true;
            failureReason = m_splitPipelineFailure;
            return false;
        }
    }

    // Prepare both direct entry points before enabling the primary visibility selector. This prevents an
    // NRD/extraction change from constructing or replacing a direct state object after RayQuery is active.
    // A preparation failure disables only DI.1 selection; the original non-extraction pass remains usable.
    PreparePrimaryDiExtractionPipeline(graphicsDevice, shaderLibrary);
    m_splitPipelinesReady = true;
    return true;
}

bool PathTraceReferencePass::EnsureSignalExtraction(
    GraphicsDevice& graphicsDevice,
    ShaderLibrary& shaderLibrary,
    DescriptorHeap& descriptorHeap,
    PathTracePrimary primary,
    std::string& failureReason,
    bool rawDiffuseHitDistance)
{
    if(!m_initialized)
    {
        failureReason = "The path tracer is not initialized.";
        return false;
    }

    // The hybrid's direct pass only (its ReSTIR PT kernels write the rest of the outputs, the raw distance included).
    (void)rawDiffuseHitDistance;

    if(primary != PathTracePrimary::RasterReSTIRDI)
    {
        failureReason = "Signal extraction supports Path Tracing (the hybrid) only.";
        return false;
    }

    if(!EnsureExtractionPipelines(graphicsDevice, shaderLibrary, failureReason))
    {
        return false;
    }

    if(!CreateExtractionTextures(graphicsDevice.GetDevice(), descriptorHeap))
    {
        failureReason = "The signal extraction outputs or their descriptors could not be allocated.";
        return false;
    }

    return true;
}

bool PathTraceReferencePass::EnsureExtractionPipelines(
    GraphicsDevice& graphicsDevice,
    ShaderLibrary& shaderLibrary,
    std::string& failureReason)
{
    bool& ready = m_extractSplitReady;
    bool& failed = m_extractSplitFailed;
    std::string& failure = m_extractSplitFailure;

    if(!ready && failed)
    {
        failureReason = failure;
        return false;
    }

    if(!ready)
    {
        std::vector<std::pair<RayTracingPipeline*, RayTracingPipelineDescription>> pipelines;

        if(!m_primaryDiExtractionPipelineReady)
        {
            pipelines.emplace_back(&m_extractSplitDirectPipeline, DirectPassDescription(true));
        }

        for(auto& [pipeline, description] : pipelines)
        {
            const std::string libraryName = description.shaderPath.generic_string();
            const ShaderLibraryCompileResult* library = AcquireLibrary(shaderLibrary, description.shaderPath);

            if(!library)
            {
                failure = "The " + libraryName + " DXR library is unavailable or failed to compile" +
                    TroubleshootingHint() + ".";
            }
            else if(!LibraryHasEntryPoint(library->bytecode, description))
            {
                failure = "The " + libraryName + " DXR library has no signal extraction entry point.";
            }
            else if(!InitializeVisibilityPipelines(graphicsDevice, shaderLibrary, *pipeline, library->bytecode, description))
            {
                failure = "The " + libraryName + " signal extraction DXR pipeline could not be created" +
                    TroubleshootingHint() + ".";
            }

            if(!failure.empty())
            {
                for(auto& created : pipelines)
                {
                    created.first->Shutdown();
                }

                failed = true;
                failureReason = failure;
                return false;
            }
        }

        m_primaryDiExtractionPipelineReady = true;
        ready = true;
    }

    return true;
}

bool PathTraceReferencePass::EnsureSignalExtractionTargets(ID3D12Device* device, DescriptorHeap& descriptorHeap)
{
    return m_initialized && CreateExtractionTextures(device, descriptorHeap);
}

bool PathTraceReferencePass::CreateExtractionTextures(ID3D12Device* device, DescriptorHeap& descriptorHeap)
{
    if(m_diffuseTexture.GetResource() && m_specularTexture.GetResource())
    {
        return true;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::PathTracing);

    constexpr D3D12_RESOURCE_FLAGS unorderedAccess = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    constexpr D3D12_RESOURCE_STATES initialState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    Texture* outputs[2] = {&m_diffuseTexture, &m_specularTexture};
    const wchar_t* names[2] = {L"Path Trace Diffuse", L"Path Trace Specular"};

    for(int index = 0; index < 2; ++index)
    {
        Texture& output = *outputs[index];

        if(!output.Initialize(device, m_width, m_height, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, unorderedAccess,
            initialState) || !output.CreateSRV(device, descriptorHeap) || !output.CreateUAV(device, descriptorHeap))
        {
            Log::Error("Failed to create the path tracing signal extraction outputs.");
            m_diffuseTexture.Shutdown();
            m_specularTexture.Shutdown();
            return false;
        }

        output.GetResource()->SetName(names[index]);
    }

    return true;
}

Texture* PathTraceReferencePass::EnsureRawDiffuseHitDistanceTexture(ID3D12Device* device, DescriptorHeap& descriptorHeap)
{
    if(m_rawDiffuseHitDistanceTexture.GetResource())
    {
        return &m_rawDiffuseHitDistanceTexture;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::PathTracing);

    if(m_width == 0 || m_height == 0 || !m_rawDiffuseHitDistanceTexture.Initialize(device, m_width, m_height, 1, 1,
        DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) ||
        !m_rawDiffuseHitDistanceTexture.CreateSRV(device, descriptorHeap) ||
        !m_rawDiffuseHitDistanceTexture.CreateUAV(device, descriptorHeap))
    {
        Log::Error("Failed to create the raw diffuse hit distance texture.");
        m_rawDiffuseHitDistanceTexture.Shutdown();
        return nullptr;
    }

    m_rawDiffuseHitDistanceTexture.GetResource()->SetName(L"Path Trace Raw Diffuse Hit Distance");
    return &m_rawDiffuseHitDistanceTexture;
}

bool PathTraceReferencePass::HasRawDiffuseHitDistanceResources() const
{
    return m_rawDiffuseHitDistanceTexture.GetResource() != nullptr;
}

void PathTraceReferencePass::ReleaseRawDiffuseHitDistanceResources()
{
    m_rawDiffuseHitDistanceTexture.Shutdown();
    m_rawDiffuseHitDistanceWritten = false;
}

unsigned int PathTraceReferencePass::EnsureSplitDirectRadiance(
    ID3D12Device* device,
    DescriptorHeap& descriptorHeap,
    std::uint32_t samplesPerFrame,
    std::uint64_t lastSubmissionFence,
    std::uint64_t completedFence)
{
    return EnsureSplitSampleBuffer(m_splitDirectRadiance, L"Path Trace Split Direct Radiance", device, descriptorHeap,
        samplesPerFrame, lastSubmissionFence, completedFence);
}

unsigned int PathTraceReferencePass::EnsureSplitDirectDiffuse(
    ID3D12Device* device,
    DescriptorHeap& descriptorHeap,
    std::uint32_t samplesPerFrame,
    std::uint64_t lastSubmissionFence,
    std::uint64_t completedFence)
{
    return EnsureSplitSampleBuffer(m_splitDirectDiffuse, L"Path Trace Split Direct Diffuse", device, descriptorHeap,
        samplesPerFrame, lastSubmissionFence, completedFence);
}

unsigned int PathTraceReferencePass::EnsureHybridGiSamples(
    ID3D12Device* device,
    DescriptorHeap& descriptorHeap,
    std::uint64_t lastSubmissionFence,
    std::uint64_t completedFence)
{
    // Four planes: x2's position, normal and radiance, then the sample's density and validity.
    return EnsureSplitSampleBuffer(m_hybridGiSamples, L"Path Trace Hybrid GI Samples", device, descriptorHeap, 4u,
        lastSubmissionFence, completedFence);
}

// FW6 diagnostics (timing only): ENGINE_PTS_DIAG=4 dispatches each direct and GI stage twice back to back; the second,
// <stage>Repeat in the GPU trace, runs on warm caches. Images are wrong.
static bool PtsDiagRepeat()
{
    static const bool repeat = []
    {
        const char* value = std::getenv("ENGINE_PTS_DIAG");
        return value != nullptr && std::string(value) == "4";
    }();
    return repeat;
}

bool PathTraceReferencePass::ExecuteHybridGiShade(
    ID3D12GraphicsCommandList4* commandList,
    DescriptorHeap& descriptorHeap,
    const RayTracingSceneResources& rayTracingScene,
    D3D12_GPU_VIRTUAL_ADDRESS constantsAddress,
    D3D12_GPU_VIRTUAL_ADDRESS sceneLightConstantsAddress,
    unsigned int width,
    unsigned int height,
    D3D12_GPU_VIRTUAL_ADDRESS rtxdiConstantsAddress,
    bool extract,
    bool giReuse,
    GpuTimestampProfiler& profiler,
    unsigned int frameIndex)
{
    RayTracingPipeline* const shade = m_hybridDirectPipeline ? m_hybridDirectPipeline->GetStageVariant(7u) : nullptr;

    if(giReuse && (!m_hybridDirectPipeline || !m_hybridDirectPipeline->GetStageVariant(8u) ||
        !m_hybridDirectPipeline->GetStageVariant(9u)))
    {
        return false;
    }

    if(!m_initialized || !commandList || !shade || width != m_width || height != m_height ||
        !m_hybridGiSamples.buffer.GetResource() || rtxdiConstantsAddress == 0 ||
        (extract && (!m_diffuseTexture.GetResource() || !m_specularTexture.GetResource())))
    {
        return false;
    }

    // The kernel's accumulation, output, signals and GI samples are complete before the pass reads them.
    D3D12_RESOURCE_BARRIER all{};
    all.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    commandList->ResourceBarrier(1, &all);
    m_accumulationTexture.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_outputTexture.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_statisticsTexture.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_hybridGiSamples.buffer.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    if(extract)
    {
        m_diffuseTexture.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        m_specularTexture.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }

    const auto dispatchStage = [&](RayTracingPipeline& stage, const wchar_t* event)
    {
        stage.Bind(commandList);
        commandList->SetComputeRootShaderResourceView(0, rayTracingScene.GetTopLevel().GetGPUAddress());
        commandList->SetComputeRootDescriptorTable(1, descriptorHeap.GetGPUHandle(m_accumulationTexture.GetUAVIndex()));
        commandList->SetComputeRootDescriptorTable(2, descriptorHeap.GetGPUHandle(m_outputTexture.GetUAVIndex()));
        commandList->SetComputeRootDescriptorTable(3, descriptorHeap.GetGPUHandle(m_statisticsTexture.GetUAVIndex()));
        commandList->SetComputeRootConstantBufferView(4, constantsAddress);
        commandList->SetComputeRootConstantBufferView(5, sceneLightConstantsAddress);
        commandList->SetComputeRootConstantBufferView(6, rtxdiConstantsAddress);
        BeginPathTraceEvent(commandList, event);
        stage.Dispatch(commandList, width, height);
        EndPathTraceEvent(commandList);
        commandList->ResourceBarrier(1, &all);

        if(PtsDiagRepeat())
        {
            const std::wstring repeat = std::wstring(event) + L"Repeat";
            BeginPathTraceEvent(commandList, repeat.c_str());
            stage.Dispatch(commandList, width, height);
            EndPathTraceEvent(commandList);
            commandList->ResourceBarrier(1, &all);
        }
    };

    // All GI passes in one profiler region (HybridGi).
    profiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::HybridGi);

    // Step 2: GI temporal then spatial reuse (when the renderer bound the GI reservoirs; the pipelines exist together).
    if(giReuse)
    {
        dispatchStage(*m_hybridDirectPipeline->GetStageVariant(8u), L"Engine/PT/ReSTIRDI/HybridGiTemporal");
        dispatchStage(*m_hybridDirectPipeline->GetStageVariant(9u), L"Engine/PT/ReSTIRDI/HybridGiSpatial");
    }

    dispatchStage(*shade, L"Engine/PT/ReSTIRDI/HybridGiShade");
    profiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::HybridGi);
    RecordOutputBarriers(commandList, extract);
    return true;
}

bool PathTraceReferencePass::ExecuteHybridFireflyClamp(
    ID3D12GraphicsCommandList4* commandList,
    DescriptorHeap& descriptorHeap,
    const RayTracingSceneResources& rayTracingScene,
    D3D12_GPU_VIRTUAL_ADDRESS constantsAddress,
    D3D12_GPU_VIRTUAL_ADDRESS sceneLightConstantsAddress,
    unsigned int width,
    unsigned int height,
    D3D12_GPU_VIRTUAL_ADDRESS rtxdiConstantsAddress)
{
    RayTracingPipeline* const clamp = m_hybridDirectPipeline ? m_hybridDirectPipeline->GetStageVariant(10u) : nullptr;

    // m_splitDirectDiffuseWritten is cleared by ExecuteReSTIRPT before the clamp runs, so the direct pass's radiance flag
    // stands in; stage 10 exists only on the extraction pipelines, and the caller runs the clamp on extraction frames only.
    if(!m_initialized || !commandList || !clamp || width != m_width || height != m_height || rtxdiConstantsAddress == 0 ||
        !m_splitDirectRadianceWritten || !m_diffuseTexture.GetResource() || !m_specularTexture.GetResource() ||
        !m_splitDirectRadiance.buffer.GetResource() || !m_splitDirectDiffuse.buffer.GetResource())
    {
        return false;
    }

    // The kernel's and the GI shading pass's accumulation, output and signals are complete before the clamp reads them.
    D3D12_RESOURCE_BARRIER all{};
    all.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    commandList->ResourceBarrier(1, &all);
    m_accumulationTexture.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_outputTexture.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_statisticsTexture.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_diffuseTexture.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_specularTexture.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_splitDirectRadiance.buffer.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_splitDirectDiffuse.buffer.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    clamp->Bind(commandList);
    commandList->SetComputeRootShaderResourceView(0, rayTracingScene.GetTopLevel().GetGPUAddress());
    commandList->SetComputeRootDescriptorTable(1, descriptorHeap.GetGPUHandle(m_accumulationTexture.GetUAVIndex()));
    commandList->SetComputeRootDescriptorTable(2, descriptorHeap.GetGPUHandle(m_outputTexture.GetUAVIndex()));
    commandList->SetComputeRootDescriptorTable(3, descriptorHeap.GetGPUHandle(m_statisticsTexture.GetUAVIndex()));
    commandList->SetComputeRootConstantBufferView(4, constantsAddress);
    commandList->SetComputeRootConstantBufferView(5, sceneLightConstantsAddress);
    commandList->SetComputeRootConstantBufferView(6, rtxdiConstantsAddress);
    BeginPathTraceEvent(commandList, L"Engine/PT/ReSTIRDI/HybridFireflyClamp");
    clamp->Dispatch(commandList, width, height);
    EndPathTraceEvent(commandList);
    commandList->ResourceBarrier(1, &all);
    RecordOutputBarriers(commandList, true);
    return true;
}

unsigned int PathTraceReferencePass::EnsureSplitSampleBuffer(
    SplitSampleBuffer& target,
    const wchar_t* name,
    ID3D12Device* device,
    DescriptorHeap& descriptorHeap,
    std::uint32_t samplesPerFrame,
    std::uint64_t lastSubmissionFence,
    std::uint64_t completedFence)
{
    if(!m_initialized || samplesPerFrame == 0)
    {
        return UINT_MAX;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::PathTracing);

    // Retired buffers whose last possible reader has completed.
    std::erase_if(target.retired,
        [&](RetiredBuffer& retired)
        {
            if(retired.submissionFence > completedFence)
            {
                return false;
            }

            retired.buffer.Shutdown();
            return true;
        });

    if(target.buffer.GetResource() && target.samples == samplesPerFrame)
    {
        return target.buffer.GetUAVDescriptorIndex();
    }

    // A failed size is not retried every frame; a new size, or a resize, tries again.
    if(target.failedSamples == samplesPerFrame)
    {
        return UINT_MAX;
    }

    // Submitted frames may still read the current buffer through its descriptor, so neither is released yet.
    if(target.buffer.GetResource())
    {
        target.retired.push_back(RetiredBuffer{std::move(target.buffer), lastSubmissionFence});
        target.samples = 0;
    }

    const std::uint64_t bytes = static_cast<std::uint64_t>(m_width) * m_height * samplesPerFrame *
        SplitDirectRadianceStride;

    if(bytes > UINT_MAX)
    {
        target.failedSamples = samplesPerFrame;
        Log::Error("Split ReSTIR DI per-sample radiance for " + std::to_string(samplesPerFrame) +
            " samples per frame at " + std::to_string(m_width) + "x" + std::to_string(m_height) +
            " exceeds 32-bit shader addressing.");
        return UINT_MAX;
    }

    if(!target.buffer.InitializeGPUWritable(device, static_cast<size_t>(bytes)) ||
        !target.buffer.CreateRawUAV(device, descriptorHeap))
    {
        target.buffer.Shutdown();
        target.failedSamples = samplesPerFrame;
        Log::Error("Failed to create a split ReSTIR DI per-sample radiance buffer (" + std::to_string(bytes) +
            " bytes).");
        return UINT_MAX;
    }

    target.buffer.GetResource()->SetName(name);
    target.samples = samplesPerFrame;
    target.failedSamples = 0;
    return target.buffer.GetUAVDescriptorIndex();
}

void PathTraceReferencePass::ReleaseSplitSampleBuffer(SplitSampleBuffer& target)
{
    for(RetiredBuffer& retired : target.retired)
    {
        retired.buffer.Shutdown();
    }

    target.retired.clear();
    target.buffer.Shutdown();
    target.samples = 0;
    target.failedSamples = 0;
}

void PathTraceReferencePass::ReleaseSplitDirectRadiance()
{
    ReleaseSplitSampleBuffer(m_splitDirectRadiance);
    ReleaseSplitSampleBuffer(m_splitDirectDiffuse);
    ReleaseSplitSampleBuffer(m_hybridGiSamples);
}

void PathTraceReferencePass::ExecuteReSTIRDISplit(
    ID3D12GraphicsCommandList4* commandList,
    GpuTimestampProfiler& profiler,
    unsigned int frameIndex,
    DescriptorHeap& descriptorHeap,
    const RayTracingSceneResources& rayTracingScene,
    D3D12_GPU_VIRTUAL_ADDRESS constantsAddress,
    D3D12_GPU_VIRTUAL_ADDRESS sceneLightConstantsAddress,
    unsigned int width,
    unsigned int height,
    D3D12_GPU_VIRTUAL_ADDRESS rtxdiConstantsAddress,
    bool extract)
{
    m_rawDiffuseHitDistanceWritten = false;
    m_splitDirectDiffuseWritten = false;
    m_splitDirectRadianceWritten = false;
    m_hybridDirectPipeline = nullptr;
    const bool ready = extract ?
        m_extractSplitReady && m_splitDirectDiffuse.buffer.GetResource() && m_diffuseTexture.GetResource() :
        m_splitPipelinesReady;

#if PATH_TRACE_SHARC_SPATIAL_DIAGNOSTIC != 0
    m_sharcDiagnosticWritten = false;
#endif

    if(!m_initialized || !commandList || width != m_width || height != m_height || !ready ||
        !m_splitDirectRadiance.buffer.GetResource() || rtxdiConstantsAddress == 0)
    {
        return;
    }

    RayTracingPipeline& productionDirectPipeline = extract ? m_extractSplitDirectPipeline : m_splitDirectPipeline;
    // M4.3: the direct pass's ReGIR permutation on a frame that presampled ReGIR slots (SelectReGIR).
    RayTracingPipeline* const regirDirectPipeline = m_regir ? productionDirectPipeline.GetReGIRVariant() : nullptr;
    m_regirRecorded = regirDirectPipeline != nullptr;
    RayTracingPipeline& directPipeline = regirDirectPipeline ? *regirDirectPipeline : productionDirectPipeline;
    // ReSTIR GI for the hybrid: the pipeline whose stage 7 shades the GI samples after the ReSTIR PT kernel.
    m_hybridDirectPipeline = &directPipeline;

    m_accumulationTexture.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_outputTexture.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_statisticsTexture.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_splitDirectRadiance.buffer.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    if(extract)
    {
        m_splitDirectDiffuse.buffer.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        m_diffuseTexture.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        m_specularTexture.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }

    // Each stage binds its own pipeline, which may change the root signature and discard earlier root arguments.
    const auto bindRootParameters = [&]()
    {
        commandList->SetComputeRootShaderResourceView(0, rayTracingScene.GetTopLevel().GetGPUAddress());
        commandList->SetComputeRootDescriptorTable(1, descriptorHeap.GetGPUHandle(m_accumulationTexture.GetUAVIndex()));
        commandList->SetComputeRootDescriptorTable(2, descriptorHeap.GetGPUHandle(m_outputTexture.GetUAVIndex()));
        commandList->SetComputeRootDescriptorTable(3, descriptorHeap.GetGPUHandle(m_statisticsTexture.GetUAVIndex()));
        commandList->SetComputeRootConstantBufferView(4, constantsAddress);
        commandList->SetComputeRootConstantBufferView(5, sceneLightConstantsAddress);
        commandList->SetComputeRootConstantBufferView(6, rtxdiConstantsAddress);
    };

    // The hybrid's direct pass: RTXDI initial sampling and visibility, then shading; writes the direct radiance. There is
    // no reuse (the old estimator's reuse stages 2, 4 and 5 are not dispatched), so stage 3 shades stage 1's initial
    // reservoir.
    profiler.BeginRegion(commandList, frameIndex, GpuTimestampProfiler::Region::PathTraceSplitDirect);
    const std::vector<std::uint32_t> stageOrder = SplitDirectStages(std::filesystem::path());

    std::vector<RayTracingPipeline*> stages;

    for(const std::uint32_t stage : stageOrder)
    {
        stages.push_back(directPipeline.GetStageVariant(stage));
    }

    if(std::all_of(stages.begin(), stages.end(), [](const RayTracingPipeline* stage) { return stage != nullptr; }))
    {
        for(std::uint32_t stage = 0u; stage < stages.size(); ++stage)
        {
            if(stage != 0u)
            {
                D3D12_RESOURCE_BARRIER barrier{};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                barrier.UAV.pResource = nullptr;
                commandList->ResourceBarrier(1, &barrier);
            }

            stages[stage]->Bind(commandList);
            bindRootParameters();
            BeginPathTraceEvent(commandList, stageOrder[stage] == 1u ? L"Engine/PT/ReSTIRDI/DirectInitial" :
                L"Engine/PT/ReSTIRDI/DirectShading");
            stages[stage]->Dispatch(commandList, width, height);
            EndPathTraceEvent(commandList);

            if(PtsDiagRepeat())
            {
                D3D12_RESOURCE_BARRIER barrier{};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                commandList->ResourceBarrier(1, &barrier);
                BeginPathTraceEvent(commandList, stageOrder[stage] == 1u ? L"Engine/PT/ReSTIRDI/DirectInitialRepeat" :
                    L"Engine/PT/ReSTIRDI/DirectShadingRepeat");
                stages[stage]->Dispatch(commandList, width, height);
                EndPathTraceEvent(commandList);
            }
        }

        LogDirectPassBackend("compute shader, hybrid: initial sampling and shading (no reuse)", extract, 0u);
    }
    else
    {
        directPipeline.Bind(commandList);
        bindRootParameters();
        BeginPathTraceEvent(commandList, L"Engine/PT/ReSTIRDI/DirectLighting");
        // RayQuery 2M E3: the direct pipelines are compute shaders (DirectPassDescription), dispatched in thread groups.
        directPipeline.Dispatch(commandList, width, height);
        LogDirectPassBackend("compute shader, inline RayQuery visibility", extract, 0u);
        EndPathTraceEvent(commandList);
    }
    profiler.EndRegion(commandList, frameIndex, GpuTimestampProfiler::Region::PathTraceSplitDirect);
    m_splitDirectDiffuseWritten = extract;

    // The ReSTIR PT kernels read every direct radiance slot the direct pass wrote, and with extraction every direct
    // diffuse slot.
    D3D12_RESOURCE_BARRIER directBarriers[2]{};
    directBarriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    directBarriers[0].UAV.pResource = m_splitDirectRadiance.buffer.GetResource();
    directBarriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    directBarriers[1].UAV.pResource = m_splitDirectDiffuse.buffer.GetResource();
    commandList->ResourceBarrier(extract ? 2 : 1, directBarriers);
    m_splitDirectRadianceWritten = true;
}

void PathTraceReferencePass::CopyToSceneColor(ID3D12GraphicsCommandList* commandList, RenderTarget& sceneColor)
{
    if(!m_initialized || !commandList)
    {
        return;
    }

    m_outputTexture.Transition(commandList, D3D12_RESOURCE_STATE_COPY_SOURCE);
    sceneColor.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
    commandList->CopyResource(sceneColor.GetResource(), m_outputTexture.GetResource());

    // Tone mapping transitions scene color to a shader resource itself; leave it as a render target
    // so the state matches what the legacy deferred pass leaves behind.
    sceneColor.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
    m_outputTexture.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
}

std::uint64_t PathTraceReferencePass::GetResourceBytes() const
{
    if(!m_initialized)
    {
        return 0;
    }

    const std::uint64_t pixels = static_cast<std::uint64_t>(m_width) * m_height;
    std::uint64_t bytes = pixels * (16 + 8) + StatisticsWidth * 4;

    if(m_splitDirectRadiance.buffer.GetResource())
    {
        bytes += pixels * m_splitDirectRadiance.samples * SplitDirectRadianceStride;
    }

    if(m_hybridGiSamples.buffer.GetResource())
    {
        bytes += pixels * m_hybridGiSamples.samples * SplitDirectRadianceStride;
    }

    // RTXPT D.1B.2 extraction: the per-sample direct diffuse radiance and two RGBA16F outputs.
    if(m_splitDirectDiffuse.buffer.GetResource())
    {
        bytes += pixels * m_splitDirectDiffuse.samples * SplitDirectRadianceStride;
    }

    if(m_diffuseTexture.GetResource())
    {
        bytes += pixels * (8 + 8);
    }

    if(m_rawDiffuseHitDistanceTexture.GetResource())
    {
        bytes += pixels * 4;
    }

    return bytes;
}

std::pair<std::size_t, std::size_t> PathTraceReferencePass::RecompileLibraries(ShaderLibrary& shaderLibrary)
{
    std::size_t libraries = 0;
    std::size_t failures = 0;
    m_failedLibraries.clear();

    for(CompiledLibrary& entry : m_libraries)
    {
        if(entry.library.bytecode.empty())
        {
            continue;
        }

        ++libraries;

        if(!shaderLibrary.CompileLibrary(entry.path, entry.library))
        {
            entry.library = {};
            ++failures;
        }

        entry.revision = ++m_libraryRevisionCounter;
        entry.snapshot.reset();
    }

    return {libraries, failures};
}

void PathTraceReferencePass::Shutdown()
{
    ReleaseResources();
    m_libraries.clear();
    m_failedLibraries.clear();
    m_packagedLibraryFailures.clear();
    m_reportedMissingTwins.clear();
    // ER.1 Phase 4: never used by the GPU; the Renderer joined the pipeline worker before this.
    m_preparedPipelines.clear();
    m_failedPipelines.clear();
}

void PathTraceReferencePass::ReleaseResources()
{
    // Same idle-device contract as the original pipeline teardown below.
    for(auto* pipelines : {&m_rayQueryPipelines})
    {
        for(auto& [original, alternate] : *pipelines)
        {
            if(alternate)
            {
                alternate->Shutdown();
            }
        }

        pipelines->clear();
    }

    m_secondaryShadowRayQuery = false;
    m_primaryDiExtractionPipelineReady = false;

    for(auto& [slot, fallback] : m_traceRayPipelines)
    {
        if(fallback)
        {
            fallback->Shutdown();
        }
    }

    m_traceRayPipelines.clear();
    m_rayQuerySlots.clear();
    m_traceRayFallbacksReady = false;

    m_accumulationTexture.Shutdown();
    m_outputTexture.Shutdown();
    m_statisticsTexture.Shutdown();
    m_rayConeHistogramReadback.Reset();
    m_rayConeHistogramCopied = false;
    for(size_t index = 0; index < PrimaryCount; ++index)
    {
        m_pipelines[index].Shutdown();
        m_pipelineReady[index] = false;
        m_pipelineFailed[index] = false;
        m_pipelineFailure[index].clear();
    }

    m_splitDirectPipeline.Shutdown();
    m_splitPipelinesReady = false;
    m_splitPipelinesFailed = false;
    m_splitPipelineFailure.clear();
    ReleaseSplitDirectRadiance();

    m_extractSplitDirectPipeline.Shutdown();
    m_extractSplitReady = false;
    m_extractSplitFailed = false;
    m_extractSplitFailure.clear();
    m_rawDiffuseHitDistanceWritten = false;
    m_diffuseTexture.Shutdown();
    m_specularTexture.Shutdown();
    m_rawDiffuseHitDistanceTexture.Shutdown();

    for(auto& set : m_radianceCacheSets)
    {
        for(RadianceCacheLearningPipeline& learning : set)
        {
            learning.pipeline.Shutdown();
            learning.ready = false;
            learning.failed = false;
            learning.failure.clear();
        }
    }

    m_width = 0;
    m_height = 0;
    m_initialized = false;
}

std::uint32_t PathTraceSequenceSeed(std::uint64_t sequenceFrame)
{
    std::uint32_t value = static_cast<std::uint32_t>(sequenceFrame ^ (sequenceFrame >> 32));
    value ^= value >> 16;
    value *= 0x85EBCA6Bu;
    value ^= value >> 13;
    value *= 0xC2B2AE35u;
    value ^= value >> 16;
    return value;
}

const char* PathTraceLibraryVariantName(PathTraceLibraryVariant variant)
{
    switch(variant)
    {
    case PathTraceLibraryVariant::SM69:
        return "SM 6.9";
    case PathTraceLibraryVariant::SM69SER:
        return "SM 6.9 + SER";
    case PathTraceLibraryVariant::SM66:
        break;
    }

    return "SM 6.6";
}

namespace
{
    std::string LowerCase(std::string_view text)
    {
        std::string lower(text);

        for(char& character : lower)
        {
            if(character >= 'A' && character <= 'Z')
            {
                character = static_cast<char>(character - 'A' + 'a');
            }
        }

        return lower;
    }

    // The first SM 6.9 capability the device lacks, or null when it has them all.
    const char* MissingShaderModel69Capability(const PathTraceLibraryCapabilities& capabilities)
    {
        if(!capabilities.rayTracing)
        {
            return "DXR unavailable";
        }

        if(!capabilities.shaderModel69)
        {
            return "Shader Model 6.9 unsupported";
        }

        return nullptr;
    }

    // The first SER capability the device lacks, or null when it has them all.
    const char* MissingSERCapability(const PathTraceLibraryCapabilities& capabilities)
    {
        if(const char* missing = MissingShaderModel69Capability(capabilities))
        {
            return missing;
        }

        if(!capabilities.rayTracingTier12)
        {
            return "DXR tier 1.2 unsupported";
        }

        if(!capabilities.serActuallyReorders)
        {
            return "shader execution reordering does not actually reorder on this device";
        }

        return nullptr;
    }
}

PathTraceLibrarySelection SelectPathTraceLibraryVariant(
    std::string_view libraryOverride,
    const PathTraceLibraryCapabilities& capabilities)
{
    std::string requested = LowerCase(libraryOverride);
    PathTraceLibrarySelection selection{};

    if(capabilities.packagedRuntime)
    {
        selection.reason = "packaged runtime (only the SM 6.6 libraries are cooked)";
        selection.warning = !requested.empty() && requested != "auto" && requested != "sm66";

        if(selection.warning)
        {
            selection.reason += "; ENGINE_PATH_TRACE_LIBRARIES=" + std::string(libraryOverride) + " ignored";
        }

        return selection;
    }

    std::string prefix;

    if(!requested.empty() && requested != "auto" && requested != "sm66" && requested != "sm69" && requested != "ser")
    {
        prefix = "invalid ENGINE_PATH_TRACE_LIBRARIES value '" + std::string(libraryOverride) + "', using auto; ";
        selection.warning = true;
        requested = "auto";
    }

    if(requested == "sm66")
    {
        selection.reason = prefix + "ENGINE_PATH_TRACE_LIBRARIES=sm66";
        return selection;
    }

    if(requested == "sm69")
    {
        if(const char* missing = MissingShaderModel69Capability(capabilities))
        {
            selection.reason = prefix + "ENGINE_PATH_TRACE_LIBRARIES=sm69 unavailable (" + missing +
                "); falling back to SM 6.6";
            selection.warning = true;
            return selection;
        }

        selection.variant = PathTraceLibraryVariant::SM69;
        selection.reason = prefix + "ENGINE_PATH_TRACE_LIBRARIES=sm69 (diagnostic, no SER)";
        return selection;
    }

    const char* missingSER = MissingSERCapability(capabilities);

    if(requested == "ser")
    {
        if(missingSER)
        {
            selection.reason = prefix + "ENGINE_PATH_TRACE_LIBRARIES=ser unavailable (" + missingSER +
                "); falling back to SM 6.6";
            selection.warning = true;
            return selection;
        }

        selection.variant = PathTraceLibraryVariant::SM69SER;
        selection.reason = prefix + "ENGINE_PATH_TRACE_LIBRARIES=ser";
        return selection;
    }

    if(missingSER)
    {
        selection.reason = prefix + "automatic: SER unavailable (" + missingSER + ")";
        return selection;
    }

    selection.variant = PathTraceLibraryVariant::SM69SER;
    selection.reason = prefix + "automatic: Shader Model 6.9, DXR tier 1.2 and reordering supported";
    return selection;
}

bool PathTraceReferencePass::InitializeVisibilityPipelines(
    GraphicsDevice& device, ShaderLibrary& shaders, RayTracingPipeline& original,
    const std::vector<char>& bytecode, const RayTracingPipelineDescription& description)
{
    TransitionTiming::Scope er1Scope("InitializeVisibilityPipelines", 0.5);
    // Startup work (4.6): a slot rebuilt here starts without the TraceRay fallback of its previous contents.
    ForgetRayQuerySlot(original);

    if(!CreatePipeline(device, original, bytecode, description))
    {
        return false;
    }

    // GI.6: the RayQuery twin of an indirect, Reference or raster library (the compute direct pass has none).
    const std::optional<std::filesystem::path> twinPath = RayQueryTwinLibraryPath(description.shaderPath);

    // Startup work (4.6): RayQuery-only, the slot itself holds the twin's pipeline; there is no TraceRay one to pair.
    if(twinPath && m_rayQueryOnly)
    {
        AttachSampledVariant(device, shaders, original, description);

        // The Editor can still turn RayQuery off: the TraceRay pipeline this slot would have had is prepared then.
        if(!shaders.IsPackaged())
        {
            m_rayQuerySlots[&original] = description;
            m_traceRayFallbacksReady = false;
        }

        return true;
    }

    if(!twinPath)
    {
        // M4.2C: an NVIDIA SHARC update library's sampled permutation is a TraceRay pipeline of its own.
        AttachSampledVariant(device, shaders, original, description);
        // M4.3: a ReSTIR DI direct pass's ReGIR permutation.
        AttachReGIRVariant(device, shaders, original, description);
        AttachStageVariants(device, shaders, original, description);
        return true;
    }

    auto& alternate = m_rayQueryPipelines[&original];

    if(alternate)
    {
        alternate->Shutdown();
    }

    RayTracingPipelineDescription queryDescription = description;
    queryDescription.shaderPath = *twinPath;

    // PS.5B: a game cooked before its twins existed keeps the TraceRay pipeline it already built. That is the expected
    // fallback, so it is reported once per twin; a cooked twin that fails is a genuine error.
    if(shaders.IsPackaged() && !shaders.HasPackagedLibrary(queryDescription.shaderPath))
    {
        alternate.reset();
        ReportMissingPackagedTwin(queryDescription.shaderPath);
        return true;
    }

    // A cooked twin that PreparePackagedLibrary already rejected (and reported) is not admitted again.
    if(m_packagedLibraryFailures.contains(queryDescription.shaderPath))
    {
        alternate.reset();
        return true;
    }

    alternate = std::make_unique<RayTracingPipeline>();
    const ShaderLibraryCompileResult* library = AcquireLibrary(shaders, queryDescription.shaderPath);

    if(!library || !CreatePipeline(device, *alternate, library->bytecode, queryDescription))
    {
        alternate->Shutdown();
        alternate.reset();
        const std::string message = std::string("GI.6") +
            " RayQuery unavailable; original TraceRay retained: " + queryDescription.shaderPath.string();

        if(shaders.IsPackaged())
        {
            Log::Error(message);
        }
        else
        {
            Log::Warning(message);
        }
    }
    else
    {
        // M4.2C: the sampled permutation of a RayQuery twin is itself a RayQuery twin; it is used where the twin is.
        AttachSampledVariant(device, shaders, *alternate, description);
    }

    return true;
}

void PathTraceReferencePass::AttachSampledVariant(GraphicsDevice& device, ShaderLibrary& shaders, RayTracingPipeline& owner,
    const RayTracingPipelineDescription& description)
{
    const std::optional<std::filesystem::path> sampledPath = SampledVariantLibraryPath(description.shaderPath);

    if(!sampledPath)
    {
        owner.SetSampledVariant(nullptr);
        return;
    }

    RayTracingPipelineDescription sampledDescription = description;
    sampledDescription.shaderPath = *sampledPath;
    auto variant = std::make_unique<RayTracingPipeline>();
    const ShaderLibraryCompileResult* library = AcquireLibrary(shaders, sampledDescription.shaderPath);

    // Without it, sampled frames run the exhaustive permutation (the estimators agree in expectation), and say so once.
    if(!library || !CreatePipeline(device, *variant, library->bytecode, sampledDescription))
    {
        variant->Shutdown();
        Log::Warning("M4.2C sampled-NEE permutation unavailable; the exhaustive one runs instead: " +
            sampledDescription.shaderPath.generic_string());
        owner.SetSampledVariant(nullptr);
        return;
    }

    ++m_pipelineStatistics.sampledVariants;
    owner.SetSampledVariant(std::move(variant));
}

void PathTraceReferencePass::AttachReGIRVariant(GraphicsDevice& device, ShaderLibrary& shaders, RayTracingPipeline& owner,
    const RayTracingPipelineDescription& description)
{
    const std::optional<std::filesystem::path> regirPath = ReGIRVariantLibraryPath(description.shaderPath);

    if(!regirPath)
    {
        owner.SetReGIRVariant(nullptr);
        return;
    }

    RayTracingPipelineDescription regirDescription = description;
    regirDescription.shaderPath = *regirPath;
    auto variant = std::make_unique<RayTracingPipeline>();
    const ShaderLibraryCompileResult* library = AcquireLibrary(shaders, regirDescription.shaderPath);

    // Without it, the uniform candidates run (and it is said once).
    if(!library || !CreatePipeline(device, *variant, library->bytecode, regirDescription))
    {
        variant->Shutdown();
        Log::Warning("M4.3 ReGIR direct-pass permutation unavailable; uniform candidates run instead: " +
            regirDescription.shaderPath.generic_string());
        owner.SetReGIRVariant(nullptr);
        return;
    }

    AttachStageVariants(device, shaders, *variant, regirDescription);
    owner.SetReGIRVariant(std::move(variant));
}

void PathTraceReferencePass::AttachStageVariants(GraphicsDevice& device, ShaderLibrary& shaders, RayTracingPipeline& owner,
    const RayTracingPipelineDescription& description)
{
    std::unique_ptr<RayTracingPipeline> stages[6];

    for(const std::uint32_t stage : SplitDirectStages(description.shaderPath))
    {
        const std::optional<std::filesystem::path> stagePath = StageVariantLibraryPath(description.shaderPath, stage);

        if(!stagePath)
        {
            return;
        }

        RayTracingPipelineDescription stageDescription = description;
        stageDescription.shaderPath = *stagePath;
        auto variant = std::make_unique<RayTracingPipeline>();
        const ShaderLibraryCompileResult* library = AcquireLibrary(shaders, stageDescription.shaderPath);

        // All three or none: without them the fused pass runs.
        if(!library || !CreatePipeline(device, *variant, library->bytecode, stageDescription))
        {
            variant->Shutdown();
            Log::Warning("Split direct pass stage unavailable; the fused pass runs instead: " +
                stageDescription.shaderPath.generic_string());
            return;
        }

        stages[stage - 1u] = std::move(variant);
    }

    for(const std::uint32_t stage : SplitDirectStages(description.shaderPath))
    {
        owner.SetStageVariant(stage, std::move(stages[stage - 1u]));
    }

    // ReSTIR GI for the hybrid (step 1): the non-PSR direct passes' GI shading stage (the hybrid uses only those).
    for(std::uint32_t giStage = 7u; giStage <= 9u && HybridGiRequested();
        ++giStage)
    {
        if(const std::optional<std::filesystem::path> stagePath = StageVariantLibraryPath(description.shaderPath, giStage))
        {
            RayTracingPipelineDescription stageDescription = description;
            stageDescription.shaderPath = *stagePath;
            auto variant = std::make_unique<RayTracingPipeline>();
            const ShaderLibraryCompileResult* library = AcquireLibrary(shaders, stageDescription.shaderPath);

            if(library && CreatePipeline(device, *variant, library->bytecode, stageDescription))
            {
                owner.SetStageVariant(giStage, std::move(variant));
            }
            else
            {
                variant->Shutdown();
                Log::Warning("Hybrid GI shading stage unavailable: " + stageDescription.shaderPath.generic_string());
            }
        }
    }

    // The hybrid firefly clamp (stage 10) of the extraction passes.
    if(HybridFireflyRequested() && IsExtractionDirectPass(description.shaderPath))
    {
        if(const std::optional<std::filesystem::path> stagePath = StageVariantLibraryPath(description.shaderPath, 10u))
        {
            RayTracingPipelineDescription stageDescription = description;
            stageDescription.shaderPath = *stagePath;
            auto variant = std::make_unique<RayTracingPipeline>();
            const ShaderLibraryCompileResult* library = AcquireLibrary(shaders, stageDescription.shaderPath);

            if(library && CreatePipeline(device, *variant, library->bytecode, stageDescription))
            {
                owner.SetStageVariant(10u, std::move(variant));
            }
            else
            {
                variant->Shutdown();
                Log::Warning("Hybrid firefly clamp stage unavailable: " + stageDescription.shaderPath.generic_string());
            }
        }
    }
}

bool PathTraceReferencePass::HybridGiRequested()
{
    static const bool requested = []
    {
        // Default on since 2026-12-02 (ShaderCompiler.cpp HybridGiDefine); ENGINE_RESTIR_PT_HYBRID_GI=0 turns it off.
        const char* value = std::getenv("ENGINE_RESTIR_PT_HYBRID_GI");
        return !(value && std::string(value) == "0");
    }();

    return requested;
}

bool PathTraceReferencePass::HybridFireflyRequested()
{
    static const bool requested = []
    {
        // Off by default (Josh, 2026-12-03: it removed about 3.6% NeonCity / 3.9% bedroom light under RR);
        // ENGINE_RESTIR_PT_HYBRID_FIREFLY=1 turns it on.
        const char* value = std::getenv("ENGINE_RESTIR_PT_HYBRID_FIREFLY");
        return value && std::string(value) == "1";
    }();

    return requested;
}

bool PathTraceReferencePass::ReGIRLibrariesRequested()
{
    static const bool requested = []
    {
        const char* value = std::getenv("ENGINE_REGIR");
        return !(value && std::string(value) == "0");
    }();

    return requested;
}

bool PathTraceReferencePass::SampledIndirectNeeLibrariesRequested()
{
    static const bool requested = []
    {
        // ReSTIR DI estimator update (2026-11-30): on by default, so bounce NEE no longer scales with the light count;
        // ENGINE_SAMPLED_NEE=0 restores the exhaustive libraries only.
        const char* value = std::getenv("ENGINE_SAMPLED_NEE");
        return !(value && std::string(value) == "0");
    }();

    return requested;
}

bool PathTraceReferencePass::IsSecondaryShadowRayQueryReady() const
{
    // Startup work (4.6): RayQuery-only, every twinned slot already traces RayQuery.
    if(m_rayQueryOnly)
    {
        return m_initialized;
    }

    return m_initialized && !m_rayQueryPipelines.empty() &&
        std::all_of(m_rayQueryPipelines.begin(), m_rayQueryPipelines.end(),
            [](const auto& entry)
            {
                return entry.second != nullptr;
            });
}

void PathTraceReferencePass::SelectSecondaryShadowRayQuery(bool enabled)
{
    m_secondaryShadowRayQuery = enabled && IsSecondaryShadowRayQueryReady();
}

RayTracingPipeline& PathTraceReferencePass::VisibilityPipeline(RayTracingPipeline& original)
{
    // Startup work (4.6): RayQuery off in the Editor, a RayQuery slot records its TraceRay fallback once the whole set exists.
    if(!m_secondaryShadowRayQuery && m_traceRayFallbacksReady)
    {
        if(const auto fallback = m_traceRayPipelines.find(&original);
            fallback != m_traceRayPipelines.end() && fallback->second && original.IsInitialized())
        {
            return *fallback->second;
        }
    }

    // M4.2C: on a sampled frame, the twin's sampled permutation where one was built.
    const auto select = [&](RayTracingPipeline& twin) -> RayTracingPipeline&
    {
        if(m_sampledImage)
        {
            if(RayTracingPipeline* sampled = twin.GetSampledVariant())
            {
                m_sampledImageRecorded = true;
                return *sampled;
            }
        }

        return twin;
    };

    const auto found = m_rayQueryPipelines.find(&original);

    if(m_secondaryShadowRayQuery && found != m_rayQueryPipelines.end() && found->second)
    {
        return select(*found->second);
    }

    // RayQuery-only slots (startup work 4.6) hold the twin's pipeline themselves, and InitializeVisibilityPipelines
    // attaches the sampled permutation to the slot: select it here too (before this, sampled frames ran the exhaustive
    // permutation whenever the Editor built its slots RayQuery-only).
    if(m_secondaryShadowRayQuery && m_rayQueryOnly)
    {
        return select(original);
    }

    return original;
}

bool PathTraceReferencePass::PreparePrimaryDiExtractionPipeline(GraphicsDevice& device, ShaderLibrary& shaders)
{
    TransitionTiming::Scope er1Scope("PreparePrimaryDiExtractionPipeline", 0.5);
    if(m_primaryDiExtractionPipelineReady)
    {
        return true;
    }

    const RayTracingPipelineDescription description = DirectPassDescription(true);
    const ShaderLibraryCompileResult* library = AcquireLibrary(shaders, description.shaderPath);

    if(!library || !LibraryHasEntryPoint(library->bytecode, description) ||
        !InitializeVisibilityPipelines(device, shaders, m_extractSplitDirectPipeline, library->bytecode, description))
    {
        Log::Warning("DI.1 direct extraction preparation unavailable; primary visibility selector disabled.");
        return false;
    }

    m_primaryDiExtractionPipelineReady = true;
    return true;
}

RayTracingPipelineDescription PathTraceReferencePass::DirectPassDescription(bool extraction) const
{
    RayTracingPipelineDescription description = extraction ?
        BuildReSTIRDISplitExtractionPipelineDescription(m_libraryVariant) :
        BuildReSTIRDISplitPipelineDescription(m_libraryVariant);

    // The compute shader reproduces this description's radiance hit and miss (PathTraceTraceRadianceInline); if they no
    // longer match, it has no shader path, so its preparation fails visibly instead of lighting incorrectly.
    const bool contract = ComputeRetraceContractHolds(description);

    if(!contract)
    {
        static bool reported = false;

        if(!reported)
        {
            reported = true;
            Log::Error("The ReSTIR DI direct pass's hit groups no longer match its compute shader's inline radiance ray "
                "(PathTraceTraceRadianceInline); the compute direct pass is unavailable.");
        }
    }

    description.shaderPath = contract ? DirectLightingComputePath(extraction) : std::filesystem::path();
    description.computeShader = true;
    description.rayGenerationShader = ShaderCompiler::ComputeLibraryEntryPoint;
    description.missShaders.clear();
    description.hitGroups.clear();
    description.maxPayloadSize = 0;
    description.maxAttributeSize = 0;
    return description;
}

void PathTraceReferencePass::BeginEventTimes(ID3D12GraphicsCommandList* commandList, std::uint64_t timestampFrequency)
{
    if(PtsEventTimer::Enabled() && commandList)
    {
        PtsEventTimer::Get().BeginRegion(commandList, timestampFrequency);
    }
}

void PathTraceReferencePass::EndEventTimes(ID3D12GraphicsCommandList* commandList)
{
    if(PtsEventTimer::Enabled() && commandList)
    {
        PtsEventTimer::Get().EndRegion(commandList);
    }
}

void PathTraceReferencePass::BeginTimedEvent(ID3D12GraphicsCommandList* commandList, const wchar_t* name)
{
    BeginPathTraceEvent(commandList, name);
}

void PathTraceReferencePass::EndTimedEvent(ID3D12GraphicsCommandList* commandList)
{
    EndPathTraceEvent(commandList);
}
