#include "Core/Log.h"
#include "ShaderCompiler.h"
#include "Renderer/ColorSpace.h"
#include "Renderer/RayTracing/RayClusters.h"
#include "DxilLibraryCache.h"
#include "ShaderVariants.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace
{
    // Cooked-game port (2026-11-26): while an offline cook compiles on this thread (ShaderCompiler::ProductionArgumentsScope),
    // the ReSTIRPT/ tree's development switches read no environment variable, so a packaged game's DXIL never depends on the
    // environment the Editor ran Build Game in.
    thread_local bool t_productionArguments = false;

    // P-03: the project's path-traced transparency as last requested (ShaderCompiler::RequestPathTracedTransparency), and
    // the value the first path-tracing library compile latched: 0 not latched, 1 off, 2 on. Libraries are compiled once per
    // run, so one value holds for the run and the toggle takes effect on the next start.
    std::atomic<bool> g_pathTracedTransparencyRequested{false};
    std::atomic<int> g_pathTracedTransparencyLatched{0};

    // Working color space of an offline cook (ShaderCompiler::SetCookWorkingColorSpace): -1 none, so cook threads use the
    // run's space; otherwise the space of the project being built (its saved setting).
    std::atomic<int> g_cookWorkingColorSpace{-1};

    // The space a compilation on this thread is for: the cooking project's inside a production scope, else the run's.
    WorkingColorSpace ShaderWorkingColorSpace()
    {
        const int cook = g_cookWorkingColorSpace.load();
        return t_productionArguments && cook >= 0 ? static_cast<WorkingColorSpace>(cook) : ColorSpace::Working();
    }

}

int ShaderCompiler::CompileWorkingColorSpace()
{
    return static_cast<int>(ShaderWorkingColorSpace());
}

namespace
{
    // A development switch's environment value, or null while a production scope is active on this thread.
    const char* DevelopmentSwitch(const char* name)
    {
        if(t_productionArguments)
        {
            return nullptr;
        }

        return std::getenv(name);
    }

    // Memory phase D (decision MS5): every material read at a ray hit takes its texture level from the ray's cone
    // (RayCone.hlsli). ENGINE_RAY_CONE_LOD=0 compiles every shader with RAY_CONE_LOD_OFF, which reads level 0 everywhere, for
    // A/B comparisons. Cooked games always use the cones.
    bool UsesRayConeLodOff()
    {
        const char* value = DevelopmentSwitch("ENGINE_RAY_CONE_LOD");
        return value != nullptr && std::string(value) == "0";
    }

    // Memory expansion phase E: material reads report their footprint for texture mip streaming (MipFeedback.hlsli).
    // ENGINE_MIP_STREAMING=0 compiles every shader with MIP_STREAMING_OFF (no feedback writes) and keeps full mip chains
    // (MipStreaming::Enabled). Cooked games always stream.
    bool UsesMipStreamingOff()
    {
        const char* value = DevelopmentSwitch("ENGINE_MIP_STREAMING");
        return value != nullptr && std::string(value) == "0";
    }

    // Phase D diagnostics: ENGINE_RAY_CONE_HISTOGRAM=1 compiles RAY_CONE_HISTOGRAM, which counts the base color mip every path
    // tracing hit reads (PathTraceCountRayConeLevel); PathTraceReferencePass logs the counts. Off by default (one wave
    // reduction per bin and hit).
    bool UsesRayConeHistogram()
    {
        const char* value = DevelopmentSwitch("ENGINE_RAY_CONE_HISTOGRAM");
        return value != nullptr && std::string(value) == "1";
    }

    // Lossless Path Tracing speed-up (build\ptspeed): each item's shader path is on by default; ENGINE_PTS_<ITEM>=0 compiles
    // every shader with PTS_<ITEM>_OFF, the code before the item, for A/B comparisons. Cooked games always use the items.
    void AppendPtSpeedSwitches(std::vector<const wchar_t*>& arguments)
    {
        struct Switch
        {
            const char* environment;
            const wchar_t* define;
            // The value that compiles the define in ("0" for a switch that turns a default-on path off).
            const char* trigger;
        };

        static constexpr Switch switches[] = {
            {"ENGINE_PTS_RQFLAGS", L"PTS_RQFLAGS_OFF=1", "0"},
            // FW6 diagnostics (timing only, images are wrong; build\ptspeed\DIAG_REPORT.md): ENGINE_PTS_DIAG=1 empties every
            // Path Tracing kernel (launch and boundary floor), 2 answers every shadow ray "visible" without tracing (shadow RT
            // cost), 3 gives every path ray an empty interval (path RT cost; later kernels see misses). 4 is host-only (each
            // direct and GI stage dispatched twice, the second timed as <stage>Repeat: warm-cache cost).
            {"ENGINE_PTS_DIAG", L"PTS_DIAG=1", "1"},
            {"ENGINE_PTS_DIAG", L"PTS_DIAG=2", "2"},
            {"ENGINE_PTS_DIAG", L"PTS_DIAG=3", "3"},
            // 5 makes path and shadow rays opaque (no alpha-test candidates: the alpha-test share of the ray cost).
            {"ENGINE_PTS_DIAG", L"PTS_DIAG=5", "5"},
            // Default-path knock-outs (build\ptspeed\DEFAULT_PATH_REPORT.md, timing only): 10 constant material at hits, 11 no vertex
            // fetch at hits, 12 SHARC lookups constant, 13 no light candidates evaluated, 15 x1 decode only.
            {"ENGINE_PTS_DIAG", L"PTS_DIAG=10", "10"}, {"ENGINE_PTS_DIAG", L"PTS_DIAG=11", "11"},
            {"ENGINE_PTS_DIAG", L"PTS_DIAG=12", "12"}, {"ENGINE_PTS_DIAG", L"PTS_DIAG=13", "13"},
            {"ENGINE_PTS_DIAG", L"PTS_DIAG=15", "15"},
            // Default-path in-run exactness checks (S0 driver PTSCHECK line): ENGINE_PTS_CHECK=<n> compiles check n.
            {"ENGINE_PTS_CHECK", L"PTS_CHECK=1", "1"}, {"ENGINE_PTS_CHECK", L"PTS_CHECK=2", "2"},
            {"ENGINE_PTS_CHECK", L"PTS_CHECK=3", "3"}, {"ENGINE_PTS_CHECK", L"PTS_CHECK=4", "4"},
            // Default path (exact, on): the ReSTIR DI list walk loads its records by scene-table index, alongside the
            // table -> local index map; ENGINE_PTS_DITABLE=0 loads them after it (RTXDI's local records), as before.
            {"ENGINE_PTS_DITABLE", L"PTS_DI_TABLE_RECORD=0", "0"},
            // Phase B (near-identical, off by default): ENGINE_PTS_DIOMM2=1 forces two-state micromaps on the ReSTIR DI
            // library's rays (direct shadows, hybrid GI), as the ReSTIR PT rays already do.
            {"ENGINE_PTS_DIOMM2", L"PTS_DI_OMM2=1", "1"},
            // Phase B: ENGINE_PTS_X2NEE2=1 halves the light candidates at x2 and later vertices.
            {"ENGINE_PTS_X2NEE2", L"PTS_X2NEE2=1", "1"},
            // Phase B: ENGINE_PTS_LEAFX2=1 shades translucent sheets past x1 as opaque (albedo kept).
            {"ENGINE_PTS_LEAFX2", L"PTS_LEAFX2=1", "1"},
        };

        for(const Switch& entry : switches)
        {
            const char* value = DevelopmentSwitch(entry.environment);

            if(value != nullptr && std::string(value) == entry.trigger)
            {
                arguments.push_back(L"-D");
                arguments.push_back(entry.define);
            }
        }

        // Phase B, on by default (Josh, 2026-12-24): cosine-lobe paths end at x2 in the cache (SHARC) where it holds an
        // entry; ENGINE_PTS_X2SHARC=0 traces past x2 as before.
        if(const char* value = DevelopmentSwitch("ENGINE_PTS_X2SHARC"); value == nullptr || std::string(value) != "0")
        {
            arguments.push_back(L"-D");
            arguments.push_back(L"PTS_X2SHARC=1");
        }

        // DIOMM2 uses bit 10 (NVAPI_RAY_FLAG_FORCE_OMM_2_STATE_EX), which DXC would read as DXR 1.2's flag (see M6 below).
        if(const char* value = DevelopmentSwitch("ENGINE_PTS_DIOMM2"); value != nullptr && std::string(value) == "1")
        {
            arguments.push_back(L"-Wno-hlsl-rayquery-flags");
        }
    }

    // M6 (masked materials, decision 7): the ReSTIRPT/ tree (the bounce, GI and SHARC rays; the primary is raster and x1's
    // direct light comes from the ReSTIR DI pass) compiles with PATH_TRACE_OMM_GI_TWO_STATE: every ray it traces forces
    // opacity micromaps to two states (NVAPI ray flag), so unknown micro-triangles skip the alpha test. On by default
    // (measured 0.6-2.2 ms faster on the masked scenes at 3440x1440, final images within run-to-run noise);
    // ENGINE_OMM_GI_TWO_STATE=0 keeps the exact test on those rays.
    bool UsesOmmTwoStateGi(const std::filesystem::path& shaderPath)
    {
        const char* value = DevelopmentSwitch("ENGINE_OMM_GI_TWO_STATE");

        if(value != nullptr && std::string(value) == "0")
        {
            return false;
        }

        for(const std::filesystem::path& component : shaderPath)
        {
            if(component == "ReSTIRPT")
            {
                return true;
            }
        }

        return false;
    }

    // The adaptive light sampler (default since the user decision of 2026-11-23): the ReSTIRPT/ tree compiles with
    // RESTIR_PT_LIST_PROTOTYPE (per-receiver light-grid list proposals in the ReGIR kernel) unless
    // ENGINE_RESTIR_PT_LIST_PROTOTYPE=0.
    bool UsesListPrototype(const std::filesystem::path& shaderPath)
    {
        const char* value = DevelopmentSwitch("ENGINE_RESTIR_PT_LIST_PROTOTYPE");

        if(value != nullptr && std::string(value) == "0")
        {
            return false;
        }

        for(const std::filesystem::path& component : shaderPath)
        {
            if(component == "ReSTIRPT")
            {
                return true;
            }
        }

        return false;
    }

    // RT perf round 5 (A/B switches, defaults off): ENGINE_RTPERF_CHEAP_NEE_RANKING=1 compiles the ReSTIRPT/ tree with
    // RTPERF_CHEAP_NEE_RANKING (table-light NEE candidates ranked with the base BSDF alone), ENGINE_RTPERF_DISTANT_ROULETTE=1
    // with RTPERF_DISTANT_ROULETTE (Russian roulette of the sun and environment NEE streams), both experimental, and
    // ENGINE_RTPERF_SEPARATE_ENVIRONMENT=1 with RTPERF_SEPARATE_ENVIRONMENT (the environment's own NEE stream, as before
    // round 8; A/B only).
    bool UsesRtperfSwitch(const std::filesystem::path& shaderPath, const char* name)
    {
        const char* value = DevelopmentSwitch(name);

        if(value == nullptr || std::string(value) != "1")
        {
            return false;
        }

        for(const std::filesystem::path& component : shaderPath)
        {
            if(component == "ReSTIRPT")
            {
                return true;
            }
        }

        return false;
    }

    // The path tracer (2026-12-02): the RTXDI direct pass with the ReSTIR PT kernel for the bounces (the hybrid, the only
    // Path Tracing mode), and ReSTIR GI on top of it, cooked games included; ENGINE_RESTIR_PT_HYBRID_GI=0 turns GI off in
    // development builds (PathTraceReferencePass::HybridGiRequested reads the same switch).
    bool UsesHybridDirect(const std::filesystem::path& shaderPath)
    {
        for(const std::filesystem::path& component : shaderPath)
        {
            if(component == "ReSTIRPT")
            {
                return true;
            }
        }

        return false;
    }

    const wchar_t* HybridGiDefine()
    {
        const char* value = DevelopmentSwitch("ENGINE_RESTIR_PT_HYBRID_GI");
        return value != nullptr && std::string(value) == "0" ? L"RESTIR_PT_HYBRID_GI=0" : L"RESTIR_PT_HYBRID_GI=1";
    }

    // RT perf round 9 (small-prop culling): ENGINE_RTPERF_SMALL_PROP_DISTANCE=<metres> compiles the ReSTIRPT/ tree with
    // RTPERF_SMALL_PROP_DISTANCE=<metres> (PathTraceRayMask); empty when unset or not a ReSTIRPT/ shader.
    const wchar_t* SmallPropDistanceDefine(const std::filesystem::path& shaderPath)
    {
        static const std::wstring define = []
        {
            const char* value = DevelopmentSwitch("ENGINE_RTPERF_SMALL_PROP_DISTANCE");
            const double metres = value && *value ? std::atof(value) : 0.0;
            return metres > 0.0 ? L"RTPERF_SMALL_PROP_DISTANCE=" + std::to_wstring(metres) : std::wstring();
        }();

        if(define.empty())
        {
            return nullptr;
        }

        for(const std::filesystem::path& component : shaderPath)
        {
            if(component == "ReSTIRPT")
            {
                return define.c_str();
            }
        }

        return nullptr;
    }

    // RT perf round 10 (code-size trims): ENGINE_RESTIR_PT_ENV_SEARCH or ENGINE_RESTIR_PT_DIAG_ENV set compiles the ReSTIRPT/
    // tree with RESTIR_PT_ENV_DIAGNOSTICS (the environment sampler's 8-ary search and timing variants).
    bool UsesEnvironmentDiagnostics(const std::filesystem::path& shaderPath)
    {
        const char* search = DevelopmentSwitch("ENGINE_RESTIR_PT_ENV_SEARCH");
        const char* diagnostic = DevelopmentSwitch("ENGINE_RESTIR_PT_DIAG_ENV");

        if(!(search && *search) && !(diagnostic && *diagnostic))
        {
            return false;
        }

        for(const std::filesystem::path& component : shaderPath)
        {
            if(component == "ReSTIRPT")
            {
                return true;
            }
        }

        return false;
    }

    std::filesystem::path DependencyPath(const wchar_t* path)
    {
        std::error_code error;
        const std::filesystem::path absolute = std::filesystem::absolute(path, error);
        return (error ? std::filesystem::path(path) : absolute).lexically_normal();
    }

    void RecordDependency(std::vector<ShaderSourceDependency>& dependencies, const wchar_t* path, IDxcBlob* source)
    {
        ShaderSourceDependency dependency{};
        dependency.path = DependencyPath(path);

        dependency.exists = source != nullptr;

        if(source)
        {
            const char* begin = static_cast<const char*>(source->GetBufferPointer());
            dependency.contents.assign(begin, begin + source->GetBufferSize());
        }

        for(const ShaderSourceDependency& existing : dependencies)
        {
            if(existing.path == dependency.path && existing.exists == dependency.exists &&
                existing.contents == dependency.contents)
            {
                return;
            }
        }

        // Preserve conflicting observations of a path. No current filesystem state can satisfy both,
        // so freshness checks and persistent publication reject a compilation with mixed inputs.
        dependencies.push_back(std::move(dependency));
    }

    // Synchronous callers log as they always have; a worker collects the text instead, because it must
    // never call into Engine logging.
    void ReportLibraryError(std::string* diagnostics, std::string_view message)
    {
        if(!diagnostics)
        {
            Log::Error(message);
            return;
        }

        if(!diagnostics->empty())
        {
            diagnostics->push_back('\n');
        }

        diagnostics->append(message);
    }

    // Forwards to the default handler and records every lookup, including the misses: a file appearing
    // earlier in the search order would change which source an include resolves to. Lives on the stack
    // for one Compile call, which releases every reference it takes before returning.
    //
    // A shader variant (ShaderVariants) included by a file is served from its generated text. It is recorded as an
    // existing dependency with that text, which no file can match, so such a compilation is never answered from or
    // stored in the persistent cache: the variant table is not part of the including file's cache identity.
    class RecordingIncludeHandler final : public IDxcIncludeHandler
    {
        public:
        RecordingIncludeHandler(IDxcIncludeHandler* inner, std::vector<ShaderSourceDependency>& dependencies,
            IDxcUtils* utils, const wchar_t* shaderRoot) :
            m_inner(inner), m_dependencies(dependencies), m_utils(utils), m_shaderRoot(shaderRoot)
        {
        }

        HRESULT STDMETHODCALLTYPE LoadSource(LPCWSTR filename, IDxcBlob** includeSource) override
        {
            const ShaderVariant* variant = m_shaderRoot && *m_shaderRoot != L'\0' ?
                ShaderVariants::FindUnder(m_shaderRoot, filename) : nullptr;

            if(variant)
            {
                return LoadVariant(*variant, filename, includeSource);
            }

            const HRESULT result = m_inner->LoadSource(filename, includeSource);
            RecordDependency(m_dependencies, filename, SUCCEEDED(result) ? *includeSource : nullptr);
            return result;
        }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** object) override
        {
            if(id == __uuidof(IDxcIncludeHandler) || id == __uuidof(IUnknown))
            {
                *object = static_cast<IDxcIncludeHandler*>(this);
                return S_OK;
            }

            *object = nullptr;
            return E_NOINTERFACE;
        }

        ULONG STDMETHODCALLTYPE AddRef() override
        {
            return 1;
        }

        ULONG STDMETHODCALLTYPE Release() override
        {
            return 1;
        }

        private:
        HRESULT LoadVariant(const ShaderVariant& variant, LPCWSTR filename, IDxcBlob** includeSource)
        {
            const std::optional<std::string> text = ShaderVariants::Source(variant);

            if(!text)
            {
                return E_FAIL;
            }

            IDxcBlobEncoding* blob = nullptr;
            const HRESULT result = m_utils->CreateBlob(text->data(), static_cast<UINT32>(text->size()), DXC_CP_UTF8, &blob);

            if(FAILED(result))
            {
                return result;
            }

            RecordDependency(m_dependencies, filename, blob);
            *includeSource = blob;
            return S_OK;
        }

        IDxcIncludeHandler* m_inner = nullptr;
        std::vector<ShaderSourceDependency>& m_dependencies;
        IDxcUtils* m_utils = nullptr;
        const wchar_t* m_shaderRoot = nullptr;
    };

    // The variant at path under shaderRoot (ShaderVariants), with the text it compiles as; nothing for a file.
    struct VariantSource
    {
        const ShaderVariant* variant = nullptr;
        std::string text;
    };

    // A variant whose base chain is broken reports it here; the compilation then fails as for a missing file.
    std::optional<VariantSource> FindVariantSource(const wchar_t* path, const wchar_t* shaderRoot)
    {
        if(!path || !shaderRoot || *shaderRoot == L'\0')
        {
            return VariantSource{};
        }

        const ShaderVariant* variant = ShaderVariants::FindUnder(shaderRoot, path);

        if(!variant)
        {
            return VariantSource{};
        }

        std::optional<std::string> text = ShaderVariants::Source(*variant);

        if(!text)
        {
            return std::nullopt;
        }

        return VariantSource{variant, std::move(*text)};
    }

    // The main source: a variant's generated text, or the file DXC reads as before.
    HRESULT LoadMainSource(IDxcUtils* utils, const wchar_t* path, const VariantSource& variant, IDxcBlobEncoding** source)
    {
        if(variant.variant)
        {
            return utils->CreateBlob(variant.text.data(), static_cast<UINT32>(variant.text.size()), DXC_CP_UTF8, source);
        }

        return utils->LoadFile(path, nullptr, source);
    }
}

namespace
{
    // dxcompiler.dll is found by name, so whichever copy the loader resolved is checked against the pinned
    // release (cmake/DXC.cmake): major.minor, commit count, commit hash and release string, which together
    // identify one build. Returns an empty string when the loaded compiler is the pinned one.
    std::string DescribeCompilerIdentityMismatch(IDxcCompiler3* compiler)
    {
        const std::string expected = std::string("expected DXC ") + ENGINE_DXC_VERSION + " (commit " +
            std::to_string(ENGINE_DXC_COMMIT_COUNT) + "-" + ENGINE_DXC_COMMIT_HASH + ")";

        IDxcVersionInfo3* versionInfo = nullptr;

        if(FAILED(compiler->QueryInterface(IID_PPV_ARGS(&versionInfo))))
        {
            return "The loaded dxcompiler.dll does not report version information; " + expected + ".";
        }

        IDxcVersionInfo2* commitInfo = nullptr;

        if(FAILED(versionInfo->QueryInterface(IID_PPV_ARGS(&commitInfo))))
        {
            versionInfo->Release();
            return "The loaded dxcompiler.dll does not report commit information; " + expected + ".";
        }

        UINT32 major = 0;
        UINT32 minor = 0;
        UINT32 commitCount = 0;
        char* commitHash = nullptr;
        char* releaseVersion = nullptr;
        const bool queried = SUCCEEDED(commitInfo->GetVersion(&major, &minor)) &&
            SUCCEEDED(commitInfo->GetCommitInfo(&commitCount, &commitHash)) &&
            SUCCEEDED(versionInfo->GetCustomVersionString(&releaseVersion));

        const std::string detectedHash = commitHash ? commitHash : "";
        const std::string detectedRelease = releaseVersion ? releaseVersion : "";
        CoTaskMemFree(commitHash);
        CoTaskMemFree(releaseVersion);
        commitInfo->Release();
        versionInfo->Release();

        if(!queried)
        {
            return "The loaded dxcompiler.dll failed to report its version; " + expected + ".";
        }

        const bool pinned = major == ENGINE_DXC_VERSION_MAJOR && minor == ENGINE_DXC_VERSION_MINOR &&
            commitCount == ENGINE_DXC_COMMIT_COUNT && detectedHash == ENGINE_DXC_COMMIT_HASH &&
            detectedRelease == ENGINE_DXC_VERSION;

        if(pinned)
        {
            return {};
        }

        return "Wrong DirectX Shader Compiler: the loaded dxcompiler.dll reports " +
            (detectedRelease.empty() ? std::to_string(major) + "." + std::to_string(minor) : detectedRelease) +
            " (commit " + std::to_string(commitCount) + "-" + detectedHash + "); " + expected +
            ". Rebuild Engine to redeploy the pinned dxcompiler.dll and dxil.dll beside the executable.";
    }
}

bool ShaderCompiler::Initialize()
{
    return Initialize(nullptr);
}

bool ShaderCompiler::Initialize(std::string& diagnostics)
{
    return Initialize(&diagnostics);
}

bool ShaderCompiler::Initialize(std::string* diagnostics)
{
    HRESULT result = DxcCreateInstance(CLSID_DxcUtils, IID_PPV_ARGS(&m_utils));

    if (FAILED(result))
    {
        ReportLibraryError(diagnostics, "Cannot create the DXC utilities (DxcCreateInstance). HRESULT: " +
            std::to_string(result));
        return false;
    }

    result = DxcCreateInstance(CLSID_DxcCompiler, IID_PPV_ARGS(&m_compiler));

    if (FAILED(result))
    {
        m_utils->Release();
        m_utils = nullptr;

        ReportLibraryError(diagnostics, "Cannot create the DXC compiler (DxcCreateInstance). HRESULT: " +
            std::to_string(result));
        return false;
    }

    // Never compile with an unpinned compiler: there is no fallback, so a mismatch leaves no compiler.
    const std::string mismatch = DescribeCompilerIdentityMismatch(m_compiler);

    if(!mismatch.empty())
    {
        Shutdown();
        ReportLibraryError(diagnostics, mismatch);
        return false;
    }

    return true;
}

void ShaderCompiler::Shutdown()
{
    if (m_compiler)
    {
        m_compiler->Release();
        m_compiler = nullptr;
    }

    if (m_utils)
    {
        m_utils->Release();

        m_utils = nullptr;
    }
}

bool ShaderCompiler::Compile(
    const ShaderCompileDescription& description,
    ShaderCompileResult& output)
{
    output = {};

    if (!m_utils || !m_compiler)
    {
        return false;
    }

    if (!description.path || !description.entryPoint)
    {
        return false;
    }

    const wchar_t* profile = GetShaderProfile(description.stage);

    if (!profile)
    {
        return false;
    }

    std::filesystem::path shaderPath = description.path;

    std::wstring shaderDirectory = shaderPath.parent_path().wstring();

    std::vector<const wchar_t*> arguments = {description.path, L"-E", description.entryPoint, L"-T", profile, L"-HV",
                                             L"2021",          L"-I", shaderDirectory.c_str()};

    // NVIDIA SHARC's compute shaders (its resolve) store fp16 data like its libraries.
    if(UsesNative16BitTypes(description.path))
    {
        arguments.push_back(L"-enable-16bit-types");
    }

    // M5.1 T-2.1: configuration B's ReSTIRPT/ tree with strict IEEE only on request (UsesStrictFloatingPoint; A1).
    if(UsesStrictFloatingPoint(description.path))
    {
        arguments.push_back(L"-Gis");
    }

    // M5.6 B3a: the ReSTIRPT/ tree's pre-B3a BSDF evaluation on request (UsesUnfusedBsdf).
    if(UsesUnfusedBsdf(description.path))
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"RESTIR_PT_UNFUSED_BSDF=1");
    }

    // Audit T1-c: the ReSTIRPT/ tree's diagnostic counters only on request (UsesDiagnosticCounters).
    if(UsesDiagnosticCounters(description.path))
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"RESTIR_PT_COUNTERS=1");
    }

    if(DisablesSmallLightPath(description.path))
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"RESTIR_PT_NO_SMALL_LIGHTS=1");
    }

    // P-03: path-traced transmission in the path tracer's own libraries while the project asks for it (UsesPathTracedTransparency).
    if(UsesPathTracedTransparency(description.path))
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"PATH_TRACE_TRANSMISSION=1");
    }

    if(UsesOmmTwoStateGi(description.path))
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"PATH_TRACE_OMM_GI_TWO_STATE=1");
        // DXC reads bit 10 as DXR 1.2's RAY_FLAG_FORCE_OMM_2_STATE and asks for the SM 6.9 RayQuery opt-in; here it is
        // NVAPI's NVAPI_RAY_FLAG_FORCE_OMM_2_STATE_EX (the same bit), honoured through NVAPI's OMM support at SM 6.6.
        arguments.push_back(L"-Wno-hlsl-rayquery-flags");
    }

    if(UsesListPrototype(description.path))
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"RESTIR_PT_LIST_PROTOTYPE=1");
    }

    // Table-light NEE optimization (2026-12-02, Josh's visual check): the hybrid's kernels rank candidates cheaply by default
    // (ENGINE_RTPERF_CHEAP_NEE_RANKING=0 off); plain ReSTIR PT keeps it opt-in (=1).
    if(UsesRtperfSwitch(description.path, "ENGINE_RTPERF_CHEAP_NEE_RANKING") || (UsesHybridDirect(description.path) &&
        !(DevelopmentSwitch("ENGINE_RTPERF_CHEAP_NEE_RANKING") != nullptr &&
        std::string(DevelopmentSwitch("ENGINE_RTPERF_CHEAP_NEE_RANKING")) == "0")))
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"RTPERF_CHEAP_NEE_RANKING=1");
    }

    if(UsesRtperfSwitch(description.path, "ENGINE_RTPERF_DISTANT_ROULETTE"))
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"RTPERF_DISTANT_ROULETTE=1");
    }

    if(UsesRtperfSwitch(description.path, "ENGINE_RTPERF_SEPARATE_ENVIRONMENT"))
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"RTPERF_SEPARATE_ENVIRONMENT=1");
    }

    if(UsesRtperfSwitch(description.path, "ENGINE_RTPERF_KEEP_REGIR_SLOTS"))
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"RTPERF_KEEP_REGIR_SLOTS=1");
    }

    // ReSTIR GI for the hybrid (default on since 2026-12-02; ENGINE_RESTIR_PT_HYBRID_GI=0 off): the ReSTIR PT kernels write
    // GI samples.
    if(UsesHybridDirect(description.path))
    {
        arguments.push_back(L"-D");
        arguments.push_back(HybridGiDefine());
    }

    // The hybrid (default on since 2026-12-02; ENGINE_RESTIR_PT_HYBRID=0 off): the ReSTIR PT kernels without x1's direct
    // light, which the RTXDI direct pass supplies (always on).
    if(UsesHybridDirect(description.path))
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"RESTIR_PT_HYBRID_DIRECT=1");
    }

    if(UsesEnvironmentDiagnostics(description.path))
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"RESTIR_PT_ENV_DIAGNOSTICS=1");
    }

    if(RayClusters::Requested())
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"RAY_CLUSTERS=1");
    }

    // Working color space (ColorSpace.hlsli): every shader compiles for the run's space; Rec.709 keeps the default arguments.
    if(ShaderWorkingColorSpace() == WorkingColorSpace::Rec2020)
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"WORKING_COLOR_SPACE=1");

        // CS9 A/B only: ENGINE_SDR_GAMUT_COMPRESSION=0 turns the Rec.2020 SDR soft gamut compression off (plain clip).
        if(const char* compression = std::getenv("ENGINE_SDR_GAMUT_COMPRESSION"); compression && *compression == '0')
        {
            arguments.push_back(L"-D");
            arguments.push_back(L"SDR_GAMUT_COMPRESSION=0");
        }
    }

    AppendPtSpeedSwitches(arguments);

    if(UsesRayConeLodOff())
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"RAY_CONE_LOD_OFF=1");
    }

    if(UsesRayConeHistogram())
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"RAY_CONE_HISTOGRAM=1");
    }

    if(UsesMipStreamingOff())
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"MIP_STREAMING_OFF=1");
    }

    if(const wchar_t* smallProps = SmallPropDistanceDefine(description.path))
    {
        arguments.push_back(L"-D");
        arguments.push_back(smallProps);
    }

    // Shader variants (ShaderVariants) compile from their generated text instead of a file.
    const std::optional<VariantSource> variant = FindVariantSource(description.path, description.shaderRoot);

    if(!variant)
    {
        Log::Error("Shader variant has an invalid base chain: " + std::filesystem::path(description.path).string());
        return false;
    }

    // M0c.5 Stage 5.4: the persistent cache, for the same target and arguments. A miss compiles exactly as before.
    const auto cacheStart = std::chrono::steady_clock::now();
    const std::string target = std::filesystem::path(profile).string() + ":" + std::filesystem::path(description.entryPoint).string();
    const DxilLibraryCache cache(description.usePersistentCache, description.path, description.shaderRoot, target, arguments,
        variant->text);
    std::vector<ShaderSourceDependency> dependencies;
    output.cacheHit = cache.Load(m_utils, output.bytecode, dependencies);
    output.cacheReadMilliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - cacheStart).count();

    if (output.cacheHit)
    {
        return true;
    }

    output.bytecode.clear();
    dependencies.clear();

    IDxcBlobEncoding* source = nullptr;

    HRESULT result = LoadMainSource(m_utils, description.path, *variant, &source);

    if (FAILED(result))
    {
        Log::Error("Cannot read required shader source: " + std::filesystem::path(description.path).string() +
            " (HRESULT " + std::to_string(result) + "). Keep the bundled assets/Shaders directory beside Engine.exe.");
        return false;
    }

    DxcBuffer sourceBuffer{};
    sourceBuffer.Ptr = source->GetBufferPointer();

    sourceBuffer.Size = source->GetBufferSize();
    sourceBuffer.Encoding = DXC_CP_UTF8;

    IDxcIncludeHandler* includeHandler = nullptr;

    result = m_utils->CreateDefaultIncludeHandler(&includeHandler);

    if (FAILED(result))
    {
        source->Release();
        return false;
    }

    IDxcResult* compileResult = nullptr;

    // Every file read and include lookup, for the cache entry (as CompileLibrary records them). A variant's text is in
    // the cache identity instead: it has no file to check.
    if(!variant->variant)
    {
        RecordDependency(dependencies, description.path, source);
    }

    RecordingIncludeHandler recordingIncludeHandler(includeHandler, dependencies, m_utils, description.shaderRoot);

    const auto compileStart = std::chrono::steady_clock::now();
    output.dxcInvoked = true;
    result =
        m_compiler->Compile(&sourceBuffer, arguments.data(), static_cast<UINT32>(arguments.size()),
                            &recordingIncludeHandler, IID_PPV_ARGS(&compileResult));
    output.dxcMilliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - compileStart).count();

    includeHandler->Release();

    if (FAILED(result))
    {
        source->Release();
        return false;
    }

    HRESULT compileStatus = S_OK;
    result = compileResult->GetStatus(&compileStatus);

    if (FAILED(result))
    {
        Log::Error("Failed to retrieve DXC shader compilation status (GetStatus). HRESULT: " + std::to_string(result));
        compileResult->Release();
        source->Release();
        return false;
    }

    IDxcBlobUtf8* errors = nullptr;

    result = compileResult->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&errors), nullptr);

    if (SUCCEEDED(result) && errors && errors->GetStringLength() > 0)
    {
        Log::Error(errors->GetStringPointer());
    }

    if (errors)
    {
        errors->Release();
    }

    if (FAILED(compileStatus))
    {
        compileResult->Release();

        source->Release();
        return false;
    }

    IDxcBlob* object = nullptr;

    result = compileResult->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&object), nullptr);

    if (FAILED(result))
    {
        compileResult->Release();
        source->Release();
        return false;
    }

    const char* bytecodeBegin = static_cast<const char*>(object->GetBufferPointer());
    const char* bytecodeEnd = bytecodeBegin + object->GetBufferSize();

    output.bytecode.assign(bytecodeBegin, bytecodeEnd);

    object->Release();

    compileResult->Release();
    source->Release();

    // Diagnostics (SHARC-in-ReSTIR PT investigation, off by default): ENGINE_DXIL_DUMP_DIR=<directory> writes each compiled
    // ReSTIRPT/ shader's DXIL there as <path>-<entry>.dxil, for offline disassembly (dxc -dumpbin).
    if(const char* dumpDirectory = std::getenv("ENGINE_DXIL_DUMP_DIR"); dumpDirectory && *dumpDirectory &&
        std::wstring_view(description.path).find(L"ReSTIRPT") != std::wstring_view::npos)
    {
        std::wstring name = std::wstring(description.path) + L"-" + description.entryPoint + L".dxil";

        for(wchar_t& character : name)
        {
            if(character == L'/' || character == L'\\' || character == L':')
            {
                character = L'_';
            }
        }

        std::error_code error;
        std::filesystem::create_directories(dumpDirectory, error);
        std::ofstream dump(std::filesystem::path(dumpDirectory) / name, std::ios::binary);
        dump.write(reinterpret_cast<const char*>(output.bytecode.data()), static_cast<std::streamsize>(output.bytecode.size()));
    }

    // Only a successful compilation is stored, so a failing source is never answered from the cache.
    output.cacheWritten = cache.Store(output.bytecode, dependencies);

    return true;
}

bool ShaderCompiler::CompileLibrary(
    const ShaderLibraryCompileDescription& description,
    ShaderLibraryCompileResult& output)
{
    return CompileLibrary(description, output, nullptr);
}

bool ShaderCompiler::CompileLibrary(
    const ShaderLibraryCompileDescription& description,
    ShaderLibraryCompileResult& output,
    std::string& diagnostics)
{
    diagnostics.clear();
    return CompileLibrary(description, output, &diagnostics);
}

bool ShaderCompiler::CompileLibrary(
    const ShaderLibraryCompileDescription& description,
    ShaderLibraryCompileResult& output,
    std::string* diagnostics)
{
    output.bytecode.clear();
    output.dependencies.clear();
    output.profile = description.profile;
    output.cacheStatus = ShaderLibraryCompileResult::CacheStatus::Disabled;
    output.cacheWritten = false;
    output.dxcInvoked = false;
    output.cacheReadMilliseconds = 0.0;
    output.dxcMilliseconds = 0.0;
    output.cacheWriteMilliseconds = 0.0;
    output.workingColorSpace = CompileWorkingColorSpace();

    if (!m_utils || !m_compiler)
    {
        return false;
    }

    if (!description.path)
    {
        return false;
    }

    const auto cacheStart = std::chrono::steady_clock::now();
    std::filesystem::path shaderPath = description.path;
    std::wstring shaderDirectory = shaderPath.parent_path().wstring();
    const std::wstring profile = std::filesystem::path(GetLibraryTarget(description.profile)).wstring();
    std::vector<const wchar_t*> arguments = {description.path, L"-T", profile.c_str(), L"-HV", L"2021", L"-I",
        shaderDirectory.c_str()};

    // RayQuery 2M E3: a compute "library" is one entry point.
    if(description.profile == ShaderLibraryProfile::Compute66)
    {
        arguments.push_back(L"-E");
        arguments.push_back(GetComputeLibraryEntryPoint(description.path));
    }

    // NVIDIA SHARC stores fp16 data (SharcTypes.h): only its own variant tree compiles with native 16-bit types.
    if(UsesNative16BitTypes(description.path))
    {
        arguments.push_back(L"-enable-16bit-types");
    }

    // M5.1 T-2.1: configuration B's ReSTIRPT/ tree with strict IEEE only on request (UsesStrictFloatingPoint; A1).
    if(UsesStrictFloatingPoint(description.path))
    {
        arguments.push_back(L"-Gis");
    }

    // M5.6 B3a: the ReSTIRPT/ tree's pre-B3a BSDF evaluation on request (UsesUnfusedBsdf).
    if(UsesUnfusedBsdf(description.path))
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"RESTIR_PT_UNFUSED_BSDF=1");
    }

    // Audit T1-c: the ReSTIRPT/ tree's diagnostic counters only on request (UsesDiagnosticCounters).
    if(UsesDiagnosticCounters(description.path))
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"RESTIR_PT_COUNTERS=1");
    }

    if(DisablesSmallLightPath(description.path))
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"RESTIR_PT_NO_SMALL_LIGHTS=1");
    }

    // P-03: path-traced transmission in the path tracer's own libraries while the project asks for it (UsesPathTracedTransparency).
    if(UsesPathTracedTransparency(description.path))
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"PATH_TRACE_TRANSMISSION=1");
    }

    if(UsesOmmTwoStateGi(description.path))
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"PATH_TRACE_OMM_GI_TWO_STATE=1");
        // DXC reads bit 10 as DXR 1.2's RAY_FLAG_FORCE_OMM_2_STATE and asks for the SM 6.9 RayQuery opt-in; here it is
        // NVAPI's NVAPI_RAY_FLAG_FORCE_OMM_2_STATE_EX (the same bit), honoured through NVAPI's OMM support at SM 6.6.
        arguments.push_back(L"-Wno-hlsl-rayquery-flags");
    }

    if(UsesListPrototype(description.path))
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"RESTIR_PT_LIST_PROTOTYPE=1");
    }

    // Table-light NEE optimization (2026-12-02, Josh's visual check): the hybrid's kernels rank candidates cheaply by default
    // (ENGINE_RTPERF_CHEAP_NEE_RANKING=0 off); plain ReSTIR PT keeps it opt-in (=1).
    if(UsesRtperfSwitch(description.path, "ENGINE_RTPERF_CHEAP_NEE_RANKING") || (UsesHybridDirect(description.path) &&
        !(DevelopmentSwitch("ENGINE_RTPERF_CHEAP_NEE_RANKING") != nullptr &&
        std::string(DevelopmentSwitch("ENGINE_RTPERF_CHEAP_NEE_RANKING")) == "0")))
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"RTPERF_CHEAP_NEE_RANKING=1");
    }

    if(UsesRtperfSwitch(description.path, "ENGINE_RTPERF_DISTANT_ROULETTE"))
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"RTPERF_DISTANT_ROULETTE=1");
    }

    if(UsesRtperfSwitch(description.path, "ENGINE_RTPERF_SEPARATE_ENVIRONMENT"))
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"RTPERF_SEPARATE_ENVIRONMENT=1");
    }

    if(UsesRtperfSwitch(description.path, "ENGINE_RTPERF_KEEP_REGIR_SLOTS"))
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"RTPERF_KEEP_REGIR_SLOTS=1");
    }

    // ReSTIR GI for the hybrid (default on since 2026-12-02; ENGINE_RESTIR_PT_HYBRID_GI=0 off): the ReSTIR PT kernels write
    // GI samples.
    if(UsesHybridDirect(description.path))
    {
        arguments.push_back(L"-D");
        arguments.push_back(HybridGiDefine());
    }

    // The hybrid (default on since 2026-12-02; ENGINE_RESTIR_PT_HYBRID=0 off): the ReSTIR PT kernels without x1's direct
    // light, which the RTXDI direct pass supplies (always on).
    if(UsesHybridDirect(description.path))
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"RESTIR_PT_HYBRID_DIRECT=1");
    }

    if(UsesEnvironmentDiagnostics(description.path))
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"RESTIR_PT_ENV_DIAGNOSTICS=1");
    }

    if(RayClusters::Requested())
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"RAY_CLUSTERS=1");
    }

    // Working color space (ColorSpace.hlsli): every shader compiles for the run's space; Rec.709 keeps the default arguments.
    if(ShaderWorkingColorSpace() == WorkingColorSpace::Rec2020)
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"WORKING_COLOR_SPACE=1");

        // CS9 A/B only: ENGINE_SDR_GAMUT_COMPRESSION=0 turns the Rec.2020 SDR soft gamut compression off (plain clip).
        if(const char* compression = std::getenv("ENGINE_SDR_GAMUT_COMPRESSION"); compression && *compression == '0')
        {
            arguments.push_back(L"-D");
            arguments.push_back(L"SDR_GAMUT_COMPRESSION=0");
        }
    }

    AppendPtSpeedSwitches(arguments);

    if(UsesRayConeLodOff())
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"RAY_CONE_LOD_OFF=1");
    }

    if(UsesRayConeHistogram())
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"RAY_CONE_HISTOGRAM=1");
    }

    if(UsesMipStreamingOff())
    {
        arguments.push_back(L"-D");
        arguments.push_back(L"MIP_STREAMING_OFF=1");
    }

    if(const wchar_t* smallProps = SmallPropDistanceDefine(description.path))
    {
        arguments.push_back(L"-D");
        arguments.push_back(smallProps);
    }

    std::error_code sameDirectoryError;

    // Root-level libraries keep exactly their original arguments.
    if(description.includeDirectory &&
        !std::filesystem::equivalent(shaderDirectory, description.includeDirectory, sameDirectoryError))
    {
        arguments.push_back(L"-I");
        arguments.push_back(description.includeDirectory);
    }

    // Shader variants (ShaderVariants) compile from their generated text instead of a file.
    const std::optional<VariantSource> variant = FindVariantSource(description.path, description.includeDirectory);

    if(!variant)
    {
        ReportLibraryError(diagnostics, "Shader variant has an invalid base chain: " +
            std::filesystem::path(description.path).string());
        return false;
    }

    DxilLibraryCache cache(description, arguments, variant->text);
    const bool cacheHit = cache.Load(m_utils, output);
    output.cacheReadMilliseconds = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - cacheStart).count();
    output.cacheStatus = cache.Enabled() ? ShaderLibraryCompileResult::CacheStatus::Miss :
        ShaderLibraryCompileResult::CacheStatus::Disabled;

    if(cacheHit)
    {
        output.cacheStatus = ShaderLibraryCompileResult::CacheStatus::Hit;
        return true;
    }

    IDxcBlobEncoding* source = nullptr;

    HRESULT result = LoadMainSource(m_utils, description.path, *variant, &source);

    if (FAILED(result))
    {
        ReportLibraryError(diagnostics, "Cannot read required shader source: " +
            std::filesystem::path(description.path).string() + " (HRESULT " + std::to_string(result) +
            "). Keep the bundled assets/Shaders directory beside Engine.exe.");
        return false;
    }

    DxcBuffer sourceBuffer{};
    sourceBuffer.Ptr = source->GetBufferPointer();

    sourceBuffer.Size = source->GetBufferSize();
    sourceBuffer.Encoding = DXC_CP_UTF8;

    IDxcIncludeHandler* includeHandler = nullptr;

    result = m_utils->CreateDefaultIncludeHandler(&includeHandler);

    if (FAILED(result))
    {
        source->Release();
        return false;
    }

    IDxcResult* compileResult = nullptr;

    // A variant's text is in the cache identity instead of the dependencies: it has no file to check.
    if(!variant->variant)
    {
        RecordDependency(output.dependencies, description.path, source);
    }

    RecordingIncludeHandler recordingIncludeHandler(includeHandler, output.dependencies, m_utils,
        description.includeDirectory);

    const auto compileStart = std::chrono::steady_clock::now();
    output.dxcInvoked = true;
    result =
        m_compiler->Compile(&sourceBuffer, arguments.data(), static_cast<UINT32>(arguments.size()),
                            &recordingIncludeHandler, IID_PPV_ARGS(&compileResult));
    output.dxcMilliseconds = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - compileStart).count();

    includeHandler->Release();

    if (FAILED(result))
    {
        source->Release();
        return false;
    }

    HRESULT compileStatus = S_OK;
    result = compileResult->GetStatus(&compileStatus);

    if (FAILED(result))
    {
        ReportLibraryError(diagnostics,
            "Failed to retrieve DXC shader-library compilation status (GetStatus). HRESULT: " + std::to_string(result));
        compileResult->Release();

        source->Release();
        return false;
    }

    IDxcBlobUtf8* errors = nullptr;

    result = compileResult->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&errors), nullptr);

    if (SUCCEEDED(result) && errors && errors->GetStringLength() > 0)
    {
        ReportLibraryError(diagnostics, errors->GetStringPointer());
    }

    if (errors)
    {
        errors->Release();
    }

    if (FAILED(compileStatus))
    {
        compileResult->Release();
        source->Release();
        return false;
    }

    IDxcBlob* object = nullptr;

    result = compileResult->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&object), nullptr);

    if (FAILED(result))
    {
        compileResult->Release();
        source->Release();
        return false;
    }

    const char* bytecodeBegin = static_cast<const char*>(object->GetBufferPointer());

    const char* bytecodeEnd = bytecodeBegin + object->GetBufferSize();

    output.bytecode.assign(bytecodeBegin, bytecodeEnd);

    object->Release();
    compileResult->Release();

    source->Release();

    const auto writeStart = std::chrono::steady_clock::now();
    output.cacheWritten = cache.Store(output);
    output.cacheWriteMilliseconds = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - writeStart).count();

    return true;
}

const char* ShaderCompiler::GetLibraryTarget(ShaderLibraryProfile profile)
{
    switch(profile)
    {
    case ShaderLibraryProfile::Library69:
        return "lib_6_9";
    case ShaderLibraryProfile::Compute66:
        return "cs_6_6";
    case ShaderLibraryProfile::Library66:
        break;
    }

    return "lib_6_6";
}

ShaderLibraryProfile ShaderCompiler::GetLibraryProfile(const std::filesystem::path& libraryPath)
{
    const std::filesystem::path fileName = libraryPath.filename();

    // RayQuery 2M E3: the ReSTIR DI direct pass's compute shaders.
    if(!libraryPath.empty() && *libraryPath.begin() == "DirectLighting")
    {
        return ShaderLibraryProfile::Compute66;
    }

    // R-48: NVIDIA SHARC's compute update shaders.
    if(IsSharcTrainingCompute(libraryPath))
    {
        return ShaderLibraryProfile::Compute66;
    }

    if(fileName == "PathTraceReferenceSM69.hlsl" || fileName == "PathTraceReferenceSERSM69.hlsl" ||
        fileName == "PathTraceReferenceRawDiffuseHitDistanceSM69.hlsl" ||
        fileName == "PathTraceReferenceRawDiffuseHitDistanceSERSM69.hlsl")
    {
        return ShaderLibraryProfile::Library69;
    }

    return ShaderLibraryProfile::Library66;
}

bool ShaderCompiler::IsSharcTrainingCompute(const std::filesystem::path& libraryPath)
{
    const std::wstring stem = libraryPath.stem().wstring();
    return UsesNative16BitTypes(libraryPath) && stem.starts_with(L"PathTraceSharcNvTraining") && stem.ends_with(L"Compute");
}

const wchar_t* ShaderCompiler::GetComputeLibraryEntryPoint(const std::filesystem::path& libraryPath)
{
    return IsSharcTrainingCompute(libraryPath) ? SharcTrainingComputeEntryPoint : ComputeLibraryEntryPoint;
}

ShaderCompiler::ProductionArgumentsScope::ProductionArgumentsScope() :
    m_previous(t_productionArguments)
{
    t_productionArguments = true;
}

ShaderCompiler::ProductionArgumentsScope::~ProductionArgumentsScope()
{
    t_productionArguments = m_previous;
}

bool ShaderCompiler::UsesNative16BitTypes(const std::filesystem::path& shaderPath)
{
    bool restirPtTree = false;

    for(const std::filesystem::path& component : shaderPath)
    {
        if(component == "SharcNv")
        {
            return true;
        }

        if(component == "ReSTIRPT")
        {
            restirPtTree = true;
        }
    }

    // Forward transparency F3 and the haze light cache: their SHARC twins read the cache's packed fp16 data.
    if(shaderPath.filename() == "ForwardTransparencySharc.hlsl" || shaderPath.filename() == "HazeVisibilitySharc.hlsl")
    {
        return true;
    }

    // Cooked-game port: ReSTIR PT's SHARC twins (ShaderVariantTable.inl, "ReSTIRPT/...Sharc.hlsl") read and write NVIDIA
    // SHARC's packed fp16 data like its own shaders.
    return restirPtTree && shaderPath.stem().wstring().ends_with(L"Sharc");
}

void ShaderCompiler::SetCookWorkingColorSpace(std::optional<WorkingColorSpace> space)
{
    g_cookWorkingColorSpace.store(space ? static_cast<int>(*space) : -1);
}

void ShaderCompiler::RequestPathTracedTransparency(bool enabled)
{
    g_pathTracedTransparencyRequested.store(enabled);
}

bool ShaderCompiler::PathTracedTransparencyEffective()
{
    const int latched = g_pathTracedTransparencyLatched.load();
    return latched != 0 ? latched == 2 : g_pathTracedTransparencyRequested.load();
}

bool ShaderCompiler::UsesPathTracedTransparency(const std::filesystem::path& shaderPath)
{
    // The Reference libraries (PathTraceReference*, their GI6/ and M42A/ twins), and the hybrid's bounce kernels (ReSTIRPT/)
    // and direct pass (DirectLighting/), and NVIDIA SHARC's training (SharcNv/), whose paths then meet glass as the Reference's
    // do. The kernel's bounces past x1 are tinted by the glass they pass (Josh's pick, about +0.3-0.4 ms with SHARC).
    const std::wstring name = shaderPath.filename().wstring();
    bool hybrid = false;

    for(const std::filesystem::path& component : shaderPath)
    {
        // P-03 phase 3: SHARC's training (SharcNv/) runs the Reference's path loop, which meets glass as the Reference does.
        hybrid = hybrid || component == "ReSTIRPT" || component == "DirectLighting" || component == "SharcNv";
    }

    // RR's input preparation (RrInputPreparation*) describes path-traced glass pixels to RR.
    if(!name.starts_with(L"PathTraceReference") && !name.starts_with(L"RrInputPreparation") && !hybrid)
    {
        return false;
    }

    int latched = g_pathTracedTransparencyLatched.load();

    if(latched == 0)
    {
        const int requested = g_pathTracedTransparencyRequested.load() ? 2 : 1;
        if(g_pathTracedTransparencyLatched.compare_exchange_strong(latched, requested))
        {
            Log::Info(std::string("P03|path-traced transparency latched ") + (requested == 2 ? "on" : "off") + " at " +
                shaderPath.generic_string());
        }

        latched = g_pathTracedTransparencyLatched.load();
    }

    return latched == 2;
}

bool ShaderCompiler::UsesStrictFloatingPoint(const std::filesystem::path& shaderPath)
{
    // Optimization A1 (user-approved 2026-11-23): the ReSTIRPT/ tree compiles without -Gis by default (Demo -4.6 ms,
    // Tri-Test -7.9 ms; gates pass, no visible difference). ENGINE_RESTIR_PT_STRICT_FP=1 restores strict IEEE for
    // diagnostics and comparisons (the M5.1 exact-identity tests need it). The persistent cache keys on the arguments, so
    // the two variants never mix.
    const char* const strict = DevelopmentSwitch("ENGINE_RESTIR_PT_STRICT_FP");

    if(strict == nullptr || std::string(strict) != "1")
    {
        return false;
    }

    for(const std::filesystem::path& component : shaderPath)
    {
        if(component == "ReSTIRPT")
        {
            return true;
        }
    }

    return false;
}

bool ShaderCompiler::UsesDiagnosticCounters(const std::filesystem::path& shaderPath)
{
    // Audit T1-c: the ReSTIRPT/ tree compiles its diagnostic counters only on request (ENGINE_RESTIR_PT_COUNTERS=1, the
    // runtime switch that also turns them on, or ENGINE_RESTIR_PT_DIAGNOSTIC_COUNTERS=1 for harness runs that read them).
    // The persistent cache keys on the arguments.
    const auto requested = [](const char* name)
    {
        const char* value = DevelopmentSwitch(name);
        return value != nullptr && std::string(value) == "1";
    };

    if(!requested("ENGINE_RESTIR_PT_COUNTERS") && !requested("ENGINE_RESTIR_PT_DIAGNOSTIC_COUNTERS"))
    {
        return false;
    }

    for(const std::filesystem::path& component : shaderPath)
    {
        if(component == "ReSTIRPT")
        {
            return true;
        }
    }

    return false;
}

bool ShaderCompiler::DisablesSmallLightPath(const std::filesystem::path& shaderPath)
{
    // Audit T1-b: the small-light NEE path (RestirPtInitialBody.hlsli) is on unless ENGINE_RESTIR_PT_SMALL_LIGHTS=0.
    const char* value = DevelopmentSwitch("ENGINE_RESTIR_PT_SMALL_LIGHTS");

    if(value == nullptr || std::string(value) != "0")
    {
        return false;
    }

    for(const std::filesystem::path& component : shaderPath)
    {
        if(component == "ReSTIRPT")
        {
            return true;
        }
    }

    return false;
}

bool ShaderCompiler::UsesUnfusedBsdf(const std::filesystem::path& shaderPath)
{
    // M5.6 B3a: the ReSTIRPT/ tree compiles with RESTIR_PT_UNFUSED_BSDF (the pre-B3a evaluation: production unchanged)
    // unless ENGINE_RESTIR_PT_FUSED_BSDF=1 selects the fused evaluation (B3a measured no gain beyond process variance;
    // awaiting review). The persistent cache keys on the arguments.
    const char* const fused = DevelopmentSwitch("ENGINE_RESTIR_PT_FUSED_BSDF");

    if(fused != nullptr && std::string(fused) == "1")
    {
        return false;
    }

    for(const std::filesystem::path& component : shaderPath)
    {
        if(component == "ReSTIRPT")
        {
            return true;
        }
    }

    return false;
}

bool ShaderCompiler::DependenciesUnchanged(const std::vector<ShaderSourceDependency>& dependencies)
{
    // Every library and pipeline adoption checks its whole include tree here (a Lighting Mode switch adopts dozens), so
    // each file is read in one block: a character-by-character stream iterator made the switching frame's checks cost
    // several milliseconds per library. The comparison is still the full contents.
    std::string contents;

    for(const ShaderSourceDependency& dependency : dependencies)
    {
        std::ifstream file(dependency.path, std::ios::binary | std::ios::ate);

        if(file.is_open() != dependency.exists)
        {
            return false;
        }

        if(!dependency.exists)
        {
            continue;
        }

        const std::streamoff size = file.tellg();

        if(size < 0 || static_cast<std::uint64_t>(size) != dependency.contents.size())
        {
            return false;
        }

        contents.resize(static_cast<std::size_t>(size));
        file.seekg(0);

        if(!file.read(contents.data(), static_cast<std::streamsize>(size)) || contents != dependency.contents)
        {
            return false;
        }
    }

    return true;
}

const wchar_t* ShaderCompiler::GetShaderProfile(ShaderStage stage) const
{
    switch (stage)
    {
    case ShaderStage::Vertex:
        return L"vs_6_6";
    case ShaderStage::Pixel:
        return L"ps_6_6";
    case ShaderStage::Compute:
        return L"cs_6_6";
    case ShaderStage::Amplification:
        return L"as_6_6";
    case ShaderStage::Mesh:
        return L"ms_6_6";
    }

    return nullptr;
}
