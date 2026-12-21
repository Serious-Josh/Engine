#include "Renderer/RayTracing/OpacityMicromapBaker.h"

#include "Core/Log.h"
#include "Debug/MemoryReleaseLog.h"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <format>
#include <memory>
#include <unordered_map>

#if defined(ENGINE_HAS_OMM_SDK)
#include <omm.h>
#endif

using Microsoft::WRL::ComPtr;

#if defined(ENGINE_HAS_OMM_SDK)

namespace
{
    constexpr unsigned int HeapDescriptors = 16384;

    ComPtr<ID3D12Resource> CreateBuffer(ID3D12Device* device, std::uint64_t bytes, D3D12_HEAP_TYPE heap,
        D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags)
    {
        D3D12_HEAP_PROPERTIES properties{};
        properties.Type = heap;
        D3D12_RESOURCE_DESC description{};
        description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        description.Width = (std::max)(bytes, std::uint64_t{256});
        description.Height = 1;
        description.DepthOrArraySize = 1;
        description.MipLevels = 1;
        description.SampleDesc.Count = 1;
        description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        description.Flags = flags;
        ComPtr<ID3D12Resource> resource;

        if(FAILED(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &description, state, nullptr,
            IID_PPV_ARGS(&resource))))
        {
            return nullptr;
        }

        MemoryReleaseLog::Watch(resource.Get(), "Opacity micromaps");
        return resource;
    }

    DXGI_FORMAT ReadableFormat(DXGI_FORMAT format)
    {
        switch(format)
        {
        case DXGI_FORMAT_BC4_TYPELESS:
            return DXGI_FORMAT_BC4_UNORM;
        case DXGI_FORMAT_BC7_TYPELESS:
            return DXGI_FORMAT_BC7_UNORM;
        case DXGI_FORMAT_BC1_TYPELESS:
            return DXGI_FORMAT_BC1_UNORM;
        case DXGI_FORMAT_BC3_TYPELESS:
            return DXGI_FORMAT_BC3_UNORM;
        case DXGI_FORMAT_R8_TYPELESS:
            return DXGI_FORMAT_R8_UNORM;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        default:
            return format;
        }
    }

    D3D12_TEXTURE_ADDRESS_MODE AddressMode(ommTextureAddressMode mode)
    {
        switch(mode)
        {
        case ommTextureAddressMode_Mirror:
            return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
        case ommTextureAddressMode_Clamp:
            return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        case ommTextureAddressMode_Border:
            return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
        case ommTextureAddressMode_MirrorOnce:
            return D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE;
        default:
            return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        }
    }
}

struct OpacityMicromapBaker::State
{
    HMODULE module = nullptr;
    decltype(&ommGetLibraryDesc) getLibraryDesc = nullptr;
    decltype(&ommCreateBaker) createBaker = nullptr;
    decltype(&ommDestroyBaker) destroyBaker = nullptr;
    decltype(&ommGpuCreatePipeline) createPipeline = nullptr;
    decltype(&ommGpuDestroyPipeline) destroyPipeline = nullptr;
    decltype(&ommGpuGetPipelineDesc) getPipelineDesc = nullptr;
    decltype(&ommGpuGetPreDispatchInfo) getPreDispatchInfo = nullptr;
    decltype(&ommGpuDispatch) dispatch = nullptr;
    decltype(&ommGpuGetStaticResourceData) getStaticResourceData = nullptr;

    ommBaker baker = nullptr;
    ommGpuPipeline pipeline = nullptr;
    const ommGpuPipelineInfoDesc* info = nullptr;
    ommLibraryDesc version{};

    ComPtr<ID3D12Device> device;
    std::vector<ComPtr<ID3D12RootSignature>> rootSignatures;
    std::vector<ComPtr<ID3D12PipelineState>> pipelines;
    // Root parameters: 0 global constants (CBV), 1 local constants (root constants, when the SDK has any), then one
    // descriptor table per descriptor range of the pipeline.
    unsigned int firstTableParameter = 1;
    unsigned int localConstantWords = 0;
    ComPtr<ID3D12CommandSignature> dispatchSignature;

    ComPtr<ID3D12DescriptorHeap> heap;
    unsigned int descriptorSize = 0;
    unsigned int nextDescriptor = 0;

    ComPtr<ID3D12Resource> staticVertices;
    ComPtr<ID3D12Resource> staticIndices;

    std::vector<ComPtr<ID3D12Resource>> transient;
    // Replaced transient buffers, released at the next BeginList (the previous list completed by then).
    std::vector<ComPtr<ID3D12Resource>> retired;
    // States of the buffers the baker owns (transient pool and job outputs); everything else is read in place.
    std::unordered_map<ID3D12Resource*, D3D12_RESOURCE_STATES> states;

    ~State()
    {
        if(pipeline && destroyPipeline)
        {
            destroyPipeline(baker, pipeline);
        }

        if(baker && destroyBaker)
        {
            destroyBaker(baker);
        }

        if(module)
        {
            FreeLibrary(module);
        }
    }
};

namespace
{
    void OnSdkMessage(ommMessageSeverity severity, const char* message, void*)
    {
        const std::string text = std::string("OMM SDK: ") + (message ? message : "");

        if(severity >= ommMessageSeverity_Error)
        {
            Log::Error(text);
        }
        else if(severity == ommMessageSeverity_PerfWarning)
        {
            Log::Warning(text);
        }
    }

    template<class Function>
    bool Resolve(HMODULE module, const char* name, Function& function)
    {
        function = reinterpret_cast<Function>(reinterpret_cast<void*>(GetProcAddress(module, name)));
        return function != nullptr;
    }
}

OpacityMicromapBaker::OpacityMicromapBaker() = default;

OpacityMicromapBaker::~OpacityMicromapBaker() = default;

bool OpacityMicromapBaker::Initialize(ID3D12Device* device, std::string& reason)
{
    Shutdown();

    if(!device)
    {
        reason = "no device";
        return false;
    }

    auto state = std::make_unique<State>();
    state->device = device;

    // Only the copy next to the executable (never the DLL search path).
    wchar_t executable[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, executable, MAX_PATH);

    if(length == 0 || length >= MAX_PATH)
    {
        reason = "executable path unavailable";
        return false;
    }

    std::wstring path(executable, length);
    path = path.substr(0, path.find_last_of(L"\\/") + 1) + L"omm-lib.dll";
    state->module = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);

    if(!state->module)
    {
        reason = "omm-lib.dll not found next to the executable";
        return false;
    }

    if(!Resolve(state->module, "ommGetLibraryDesc", state->getLibraryDesc) ||
        !Resolve(state->module, "ommCreateBaker", state->createBaker) ||
        !Resolve(state->module, "ommDestroyBaker", state->destroyBaker) ||
        !Resolve(state->module, "ommGpuCreatePipeline", state->createPipeline) ||
        !Resolve(state->module, "ommGpuDestroyPipeline", state->destroyPipeline) ||
        !Resolve(state->module, "ommGpuGetPipelineDesc", state->getPipelineDesc) ||
        !Resolve(state->module, "ommGpuGetPreDispatchInfo", state->getPreDispatchInfo) ||
        !Resolve(state->module, "ommGpuDispatch", state->dispatch) ||
        !Resolve(state->module, "ommGpuGetStaticResourceData", state->getStaticResourceData))
    {
        reason = "omm-lib.dll lacks the GPU baker entry points";
        return false;
    }

    // The structures this file passes are those of the header it was compiled with.
    state->version = state->getLibraryDesc();

    if(state->version.versionMajor != OMM_VERSION_MAJOR || state->version.versionMinor != OMM_VERSION_MINOR)
    {
        reason = std::format("omm-lib.dll is {}.{}.{}, built against {}.{}", state->version.versionMajor,
            state->version.versionMinor, state->version.versionBuild, OMM_VERSION_MAJOR, OMM_VERSION_MINOR);
        return false;
    }

    ommBakerCreationDesc creation = ommBakerCreationDescDefault();
    creation.type = ommBakerType_GPU;
    creation.messageInterface.messageCallback = OnSdkMessage;

    if(state->createBaker(&creation, &state->baker) != ommResult_SUCCESS)
    {
        reason = "ommCreateBaker failed";
        return false;
    }

    ommGpuPipelineConfigDesc configuration = ommGpuPipelineConfigDescDefault();
    configuration.renderAPI = ommGpuRenderAPI_DX12;

    if(state->createPipeline(state->baker, &configuration, &state->pipeline) != ommResult_SUCCESS ||
        state->getPipelineDesc(state->pipeline, &state->info) != ommResult_SUCCESS || !state->info)
    {
        reason = "ommGpuCreatePipeline failed";
        return false;
    }

    const ommGpuPipelineInfoDesc& info = *state->info;
    state->localConstantWords = info.localConstantBufferDesc.maxDataSize / 4;
    state->firstTableParameter = state->localConstantWords > 0 ? 2 : 1;

    std::vector<D3D12_STATIC_SAMPLER_DESC> samplers;

    for(std::uint32_t index = 0; index < info.staticSamplersNum; ++index)
    {
        const ommGpuStaticSamplerDesc& source = info.staticSamplers[index];
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = source.desc.filter == ommTextureFilterMode_Nearest ? D3D12_FILTER_MIN_MAG_MIP_POINT :
            D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = AddressMode(source.desc.addressingMode);
        sampler.BorderColor = source.desc.borderAlpha > 0.0f ? D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE :
            D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.ShaderRegister = source.registerIndex;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        samplers.push_back(sampler);
    }

    for(std::uint32_t index = 0; index < info.pipelineNum; ++index)
    {
        const ommGpuPipelineDesc& pipeline = info.pipelines[index];

        // Compute-only baking never uses the raster pipelines; they get no D3D12 objects.
        if(pipeline.type != ommGpuPipelineType_Compute)
        {
            state->rootSignatures.emplace_back();
            state->pipelines.emplace_back();
            continue;
        }

        const ommGpuComputePipelineDesc& compute = pipeline.compute;
        std::vector<D3D12_DESCRIPTOR_RANGE> ranges(compute.descriptorRangeNum);
        std::vector<D3D12_ROOT_PARAMETER> parameters;

        D3D12_ROOT_PARAMETER global{};
        global.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        global.Descriptor.ShaderRegister = info.globalConstantBufferDesc.registerIndex;
        global.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        parameters.push_back(global);

        if(state->localConstantWords > 0)
        {
            D3D12_ROOT_PARAMETER local{};
            local.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            local.Constants.ShaderRegister = info.localConstantBufferDesc.registerIndex;
            local.Constants.Num32BitValues = state->localConstantWords;
            local.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            parameters.push_back(local);
        }

        for(std::uint32_t range = 0; range < compute.descriptorRangeNum; ++range)
        {
            const ommGpuDescriptorRangeDesc& source = compute.descriptorRanges[range];
            D3D12_DESCRIPTOR_RANGE& target = ranges[range];
            target.RangeType = source.descriptorType == ommGpuDescriptorType_RawBufferWrite ?
                D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            target.NumDescriptors = source.descriptorNum;
            target.BaseShaderRegister = source.baseRegisterIndex;
            target.OffsetInDescriptorsFromTableStart = 0;

            D3D12_ROOT_PARAMETER table{};
            table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            table.DescriptorTable.NumDescriptorRanges = 1;
            table.DescriptorTable.pDescriptorRanges = &target;
            table.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            parameters.push_back(table);
        }

        D3D12_ROOT_SIGNATURE_DESC description{};
        description.NumParameters = static_cast<UINT>(parameters.size());
        description.pParameters = parameters.data();
        description.NumStaticSamplers = static_cast<UINT>(samplers.size());
        description.pStaticSamplers = samplers.data();

        ComPtr<ID3DBlob> serialized;
        ComPtr<ID3DBlob> errors;
        ComPtr<ID3D12RootSignature> rootSignature;

        if(FAILED(D3D12SerializeRootSignature(&description, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &errors)) ||
            FAILED(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
                IID_PPV_ARGS(&rootSignature))))
        {
            reason = std::format("root signature of OMM pipeline {} ({}) failed", index,
                compute.shaderFileName ? compute.shaderFileName : "?");
            return false;
        }

        D3D12_COMPUTE_PIPELINE_STATE_DESC pipelineDescription{};
        pipelineDescription.pRootSignature = rootSignature.Get();
        pipelineDescription.CS = {compute.computeShader.data, compute.computeShader.size};
        ComPtr<ID3D12PipelineState> pipelineState;

        if(FAILED(device->CreateComputePipelineState(&pipelineDescription, IID_PPV_ARGS(&pipelineState))))
        {
            reason = std::format("OMM pipeline {} ({}) failed", index, compute.shaderFileName ? compute.shaderFileName : "?");
            return false;
        }

        state->rootSignatures.push_back(std::move(rootSignature));
        state->pipelines.push_back(std::move(pipelineState));
    }

    D3D12_INDIRECT_ARGUMENT_DESC argument{};
    argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    D3D12_COMMAND_SIGNATURE_DESC signature{};
    signature.ByteStride = sizeof(D3D12_DISPATCH_ARGUMENTS);
    signature.NumArgumentDescs = 1;
    signature.pArgumentDescs = &argument;

    if(FAILED(device->CreateCommandSignature(&signature, nullptr, IID_PPV_ARGS(&state->dispatchSignature))))
    {
        reason = "dispatch command signature failed";
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC heap{};
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap.NumDescriptors = HeapDescriptors;
    heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;

    if(FAILED(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&state->heap))))
    {
        reason = "descriptor heap failed";
        return false;
    }

    state->descriptorSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    // The static buffers (used only by raster baking) live in upload memory: read-only and tiny.
    for(const auto [type, target] : {std::pair{ommGpuResourceType_STATIC_VERTEX_BUFFER, std::addressof(state->staticVertices)},
        std::pair{ommGpuResourceType_STATIC_INDEX_BUFFER, std::addressof(state->staticIndices)}})
    {
        size_t bytes = 0;

        if(state->getStaticResourceData(type, nullptr, &bytes) != ommResult_SUCCESS)
        {
            reason = "static OMM resources unavailable";
            return false;
        }

        std::vector<std::uint8_t> data(bytes);

        if(bytes > 0 && state->getStaticResourceData(type, data.data(), &bytes) != ommResult_SUCCESS)
        {
            reason = "static OMM resources unavailable";
            return false;
        }

        *target = CreateBuffer(device, bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ,
            D3D12_RESOURCE_FLAG_NONE);
        void* mapped = nullptr;

        if(!*target || FAILED((*target)->Map(0, nullptr, &mapped)))
        {
            reason = "static OMM resources unavailable";
            return false;
        }

        if(bytes > 0)
        {
            std::memcpy(mapped, data.data(), bytes);
        }

        (*target)->Unmap(0, nullptr);
    }

    m_state = std::move(state);
    return true;
}

void OpacityMicromapBaker::Shutdown()
{
    m_state.reset();
}

bool OpacityMicromapBaker::IsAvailable() const
{
    return m_state != nullptr;
}

std::string OpacityMicromapBaker::GetVersion() const
{
    return m_state ? std::format("{}.{}.{}", m_state->version.versionMajor, m_state->version.versionMinor,
        m_state->version.versionBuild) : std::string();
}

void OpacityMicromapBaker::BeginList(ID3D12GraphicsCommandList* commandList)
{
    if(!m_state || !commandList)
    {
        return;
    }

    for(const auto& resource : m_state->retired)
    {
        m_state->states.erase(resource.Get());
    }

    m_state->retired.clear();
    m_state->nextDescriptor = 0;
    ID3D12DescriptorHeap* heaps[] = {m_state->heap.Get()};
    commandList->SetDescriptorHeaps(1, heaps);
}

std::unique_ptr<OpacityMicromapBaker::Job> OpacityMicromapBaker::Record(ID3D12GraphicsCommandList* commandList,
    const Input& input, std::string& error)
{
    if(!m_state || !commandList || !input.vertexBuffer || !input.indexBuffer || !input.alphaTexture ||
        input.indexCount == 0 || input.indexCount % 3 != 0 || input.vertexStride == 0)
    {
        error = "invalid bake input";
        return nullptr;
    }

    State& state = *m_state;
    ID3D12Device* device = state.device.Get();
    const D3D12_RESOURCE_DESC texture = input.alphaTexture->GetDesc();

    if(texture.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)
    {
        error = "the opacity texture is not 2D";
        return nullptr;
    }

    ommGpuDispatchConfigDesc config = ommGpuDispatchConfigDescDefault();
    config.bakeFlags = ommGpuBakeFlags_PerformSetupAndBake | ommGpuBakeFlags_ComputeOnly |
        ommGpuBakeFlags_EnablePostDispatchInfoStats | ommGpuBakeFlags_Force32BitIndices;
    config.runtimeSamplerDesc.addressingMode = ommTextureAddressMode_Wrap;
    config.runtimeSamplerDesc.filter = ommTextureFilterMode_Linear;
    config.runtimeSamplerDesc.borderAlpha = 0.0f;
    config.alphaMode = ommAlphaMode_Test;
    config.alphaTextureWidth = static_cast<std::uint32_t>(texture.Width);
    config.alphaTextureHeight = texture.Height;
    config.alphaTextureChannel = 0;
    config.texCoordFormat = ommTexCoordFormat_UV32_FLOAT;
    config.texCoordOffsetInBytes = input.texCoordOffset;
    config.texCoordStrideInBytes = input.vertexStride;
    config.indexFormat = ommIndexFormat_UINT_32;
    config.indexCount = input.indexCount;
    config.indexOffset = input.indexOffset;
    config.alphaCutoff = input.alphaCutoff;
    config.dynamicSubdivisionScale = input.dynamicSubdivisionScale;
    config.globalFormat = ommFormat_OC1_4_State;
    config.maxSubdivisionLevel = static_cast<std::uint8_t>(input.maxSubdivisionLevel);
    config.maxOutOmmArraySize = input.maxArrayBytes;
    config.maxScratchMemorySize = ommGpuScratchMemoryBudget_MB_64;

    ommGpuPreDispatchInfo pre = ommGpuPreDispatchInfoDefault();

    if(state.getPreDispatchInfo(state.pipeline, &config, &pre) != ommResult_SUCCESS)
    {
        error = "ommGpuGetPreDispatchInfo failed";
        return nullptr;
    }

    if(pre.outOmmIndexBufferFormat != ommIndexFormat_UINT_32)
    {
        error = "the SDK did not honour 32-bit OMM indices";
        return nullptr;
    }

    auto job = std::make_unique<Job>();
    job->triangleCount = input.indexCount / 3;

    // The transient pool, grown when a bake needs more (a replaced buffer is retired until the list completed).
    for(std::uint32_t index = 0; index < pre.numTransientPoolBuffers; ++index)
    {
        if(state.transient.size() <= index)
        {
            state.transient.emplace_back();
        }

        auto& buffer = state.transient[index];
        const std::uint64_t bytes = pre.transientPoolBufferSizeInBytes[index];

        if(!buffer || buffer->GetDesc().Width < bytes)
        {
            if(buffer)
            {
                state.retired.push_back(buffer);
            }

            buffer = CreateBuffer(device, bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);

            if(!buffer)
            {
                error = "OMM transient buffer allocation failed";
                return nullptr;
            }

            buffer->SetName(L"OMM baker transient pool");
            state.states[buffer.Get()] = D3D12_RESOURCE_STATE_COMMON;
        }
    }

    // Outputs (a zero size means the bake does not use that output).
    std::unordered_map<int, ID3D12Resource*> outputs;
    const std::pair<ommGpuResourceType, std::uint32_t> outputSizes[] = {
        {ommGpuResourceType_OUT_OMM_ARRAY_DATA, pre.outOmmArraySizeInBytes},
        {ommGpuResourceType_OUT_OMM_DESC_ARRAY, pre.outOmmDescSizeInBytes},
        {ommGpuResourceType_OUT_OMM_DESC_ARRAY_HISTOGRAM, pre.outOmmArrayHistogramSizeInBytes},
        {ommGpuResourceType_OUT_OMM_INDEX_BUFFER, pre.outOmmIndexBufferSizeInBytes},
        {ommGpuResourceType_OUT_OMM_INDEX_HISTOGRAM, pre.outOmmIndexHistogramSizeInBytes},
        {ommGpuResourceType_OUT_POST_DISPATCH_INFO, pre.outOmmPostDispatchInfoSizeInBytes}};

    for(const auto& [type, bytes] : outputSizes)
    {
        if(bytes == 0)
        {
            continue;
        }

        auto buffer = CreateBuffer(device, bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);

        if(!buffer)
        {
            error = "OMM output allocation failed";
            return nullptr;
        }

        buffer->SetName(L"OMM baker output");
        state.states[buffer.Get()] = D3D12_RESOURCE_STATE_COMMON;
        outputs[type] = buffer.Get();
        job->resources.push_back(std::move(buffer));
    }

    const ommGpuDispatchChain* chain = nullptr;

    if(state.dispatch(state.pipeline, &config, &chain) != ommResult_SUCCESS || !chain)
    {
        error = "ommGpuDispatch failed";
        return nullptr;
    }

    // Global constants for the whole chain.
    D3D12_GPU_VIRTUAL_ADDRESS globalConstants = 0;

    if(chain->globalCBufferDataSize > 0)
    {
        auto buffer = CreateBuffer(device, (chain->globalCBufferDataSize + 255u) & ~255u, D3D12_HEAP_TYPE_UPLOAD,
            D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE);
        void* mapped = nullptr;

        if(!buffer || FAILED(buffer->Map(0, nullptr, &mapped)))
        {
            error = "OMM constant buffer allocation failed";
            return nullptr;
        }

        std::memcpy(mapped, chain->globalCBufferData, chain->globalCBufferDataSize);
        buffer->Unmap(0, nullptr);
        globalConstants = buffer->GetGPUVirtualAddress();
        job->resources.push_back(std::move(buffer));
    }
    else
    {
        // The root signature declares the constant buffer: give it valid (unread) memory.
        auto buffer = CreateBuffer(device, 256, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ,
            D3D12_RESOURCE_FLAG_NONE);

        if(!buffer)
        {
            error = "OMM constant buffer allocation failed";
            return nullptr;
        }

        globalConstants = buffer->GetGPUVirtualAddress();
        job->resources.push_back(std::move(buffer));
    }

    // Owned: the transient pool and the outputs (tracked); external: the inputs and the static buffers (read in place).
    auto bufferFor = [&](const ommGpuResource& resource, bool& owned) -> ID3D12Resource*
    {
        owned = false;

        switch(resource.type)
        {
        case ommGpuResourceType_IN_TEXCOORD_BUFFER:
            return input.vertexBuffer;
        case ommGpuResourceType_IN_INDEX_BUFFER:
            return input.indexBuffer;
        case ommGpuResourceType_STATIC_VERTEX_BUFFER:
            return state.staticVertices.Get();
        case ommGpuResourceType_STATIC_INDEX_BUFFER:
            return state.staticIndices.Get();
        case ommGpuResourceType_TRANSIENT_POOL_BUFFER:
            owned = true;
            return resource.indexInPool < state.transient.size() ? state.transient[resource.indexInPool].Get() : nullptr;
        default:
        {
            owned = true;
            const auto found = outputs.find(resource.type);
            return found != outputs.end() ? found->second : nullptr;
        }
        }
    };

    std::vector<D3D12_RESOURCE_BARRIER> barriers;
    std::unordered_map<ID3D12Resource*, D3D12_RESOURCE_STATES> needed;

    auto need = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES wanted) -> bool
    {
        auto [entry, inserted] = needed.try_emplace(resource, wanted);

        if(inserted)
        {
            return true;
        }

        const bool writes = (entry->second | wanted) & D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

        if(writes && entry->second != wanted)
        {
            return false; // read and written in one dispatch
        }

        entry->second |= wanted;
        return true;
    };

    auto commitStates = [&]()
    {
        barriers.clear();

        for(const auto& [resource, wanted] : needed)
        {
            D3D12_RESOURCE_STATES& current = state.states[resource];

            if(current != wanted)
            {
                D3D12_RESOURCE_BARRIER barrier{};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Transition.pResource = resource;
                barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                barrier.Transition.StateBefore = current;
                barrier.Transition.StateAfter = wanted;
                barriers.push_back(barrier);
                current = wanted;
            }
        }

        if(!barriers.empty())
        {
            commandList->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
        }
    };

    for(std::uint32_t dispatchIndex = 0; dispatchIndex < chain->numDispatches; ++dispatchIndex)
    {
        const ommGpuDispatchDesc& dispatch = chain->dispatches[dispatchIndex];

        if(dispatch.type == ommGpuDispatchType_BeginLabel || dispatch.type == ommGpuDispatchType_EndLabel)
        {
            continue;
        }

        if(dispatch.type != ommGpuDispatchType_Compute && dispatch.type != ommGpuDispatchType_ComputeIndirect)
        {
            error = "the SDK asked for a raster dispatch in compute-only mode";
            return nullptr;
        }

        const bool indirect = dispatch.type == ommGpuDispatchType_ComputeIndirect;
        const ommGpuResource* resources = indirect ? dispatch.computeIndirect.resources : dispatch.compute.resources;
        const std::uint32_t resourceCount = indirect ? dispatch.computeIndirect.resourceNum : dispatch.compute.resourceNum;
        const std::uint16_t pipelineIndex = indirect ? dispatch.computeIndirect.pipelineIndex : dispatch.compute.pipelineIndex;

        if(pipelineIndex >= state.pipelines.size() || !state.pipelines[pipelineIndex])
        {
            error = "the SDK named an unknown pipeline";
            return nullptr;
        }

        const ommGpuComputePipelineDesc& pipeline = state.info->pipelines[pipelineIndex].compute;
        std::uint32_t descriptorCount = 0;

        for(std::uint32_t range = 0; range < pipeline.descriptorRangeNum; ++range)
        {
            descriptorCount += pipeline.descriptorRanges[range].descriptorNum;
        }

        if(descriptorCount != resourceCount || state.nextDescriptor + descriptorCount > HeapDescriptors)
        {
            error = descriptorCount != resourceCount ? "OMM dispatch resources do not match its pipeline" :
                "OMM descriptor heap full for this list";
            return nullptr;
        }

        needed.clear();
        const D3D12_CPU_DESCRIPTOR_HANDLE cpuStart = state.heap->GetCPUDescriptorHandleForHeapStart();
        const D3D12_GPU_DESCRIPTOR_HANDLE gpuStart = state.heap->GetGPUDescriptorHandleForHeapStart();
        std::vector<D3D12_GPU_DESCRIPTOR_HANDLE> tables;
        std::uint32_t resourceIndex = 0;

        for(std::uint32_t range = 0; range < pipeline.descriptorRangeNum; ++range)
        {
            const ommGpuDescriptorRangeDesc& descriptorRange = pipeline.descriptorRanges[range];
            tables.push_back({gpuStart.ptr + static_cast<UINT64>(state.nextDescriptor) * state.descriptorSize});

            for(std::uint32_t offset = 0; offset < descriptorRange.descriptorNum; ++offset, ++resourceIndex)
            {
                const ommGpuResource& resource = resources[resourceIndex];
                D3D12_CPU_DESCRIPTOR_HANDLE handle{cpuStart.ptr + static_cast<SIZE_T>(state.nextDescriptor++) *
                    state.descriptorSize};

                if(descriptorRange.descriptorType == ommGpuDescriptorType_TextureRead)
                {
                    if(resource.type != ommGpuResourceType_IN_ALPHA_TEXTURE)
                    {
                        error = "the SDK asked for an unknown texture";
                        return nullptr;
                    }

                    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
                    view.Format = ReadableFormat(texture.Format);
                    view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                    view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    view.Texture2D.MostDetailedMip = resource.mipOffset;
                    view.Texture2D.MipLevels = resource.mipNum > 0 ? resource.mipNum : static_cast<UINT>(-1);
                    device->CreateShaderResourceView(input.alphaTexture, &view, handle);
                    continue;
                }

                bool owned = false;
                ID3D12Resource* buffer = bufferFor(resource, owned);

                if(!buffer)
                {
                    error = "the SDK asked for a buffer the bake does not have";
                    return nullptr;
                }

                const UINT elements = static_cast<UINT>(buffer->GetDesc().Width / 4);

                if(descriptorRange.descriptorType == ommGpuDescriptorType_RawBufferWrite)
                {
                    if(!owned || !need(buffer, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
                    {
                        error = "invalid OMM buffer write";
                        return nullptr;
                    }

                    D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
                    view.Format = DXGI_FORMAT_R32_TYPELESS;
                    view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                    view.Buffer.NumElements = elements;
                    view.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                    device->CreateUnorderedAccessView(buffer, nullptr, &view, handle);
                    continue;
                }

                if(owned && !need(buffer, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))
                {
                    error = "an OMM buffer is read and written by one dispatch";
                    return nullptr;
                }

                D3D12_SHADER_RESOURCE_VIEW_DESC view{};
                view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                view.Buffer.NumElements = elements;

                if(descriptorRange.descriptorType == ommGpuDescriptorType_RawBufferRead)
                {
                    view.Format = DXGI_FORMAT_R32_TYPELESS;
                    view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                }
                else
                {
                    view.Format = DXGI_FORMAT_R32_UINT;
                }

                device->CreateShaderResourceView(buffer, &view, handle);
            }
        }

        ID3D12Resource* argumentBuffer = nullptr;
        std::uint64_t argumentOffset = 0;

        if(indirect)
        {
            bool owned = false;
            argumentBuffer = bufferFor(dispatch.computeIndirect.indirectArg, owned);
            argumentOffset = dispatch.computeIndirect.indirectArgByteOffset;

            if(!argumentBuffer || !owned || !need(argumentBuffer, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT))
            {
                error = "invalid OMM indirect argument buffer";
                return nullptr;
            }
        }

        commitStates();
        commandList->SetComputeRootSignature(state.rootSignatures[pipelineIndex].Get());
        commandList->SetPipelineState(state.pipelines[pipelineIndex].Get());
        commandList->SetComputeRootConstantBufferView(0, globalConstants);

        if(state.localConstantWords > 0)
        {
            std::vector<std::uint32_t> words(state.localConstantWords, 0);
            const std::uint8_t* data = indirect ? dispatch.computeIndirect.localConstantBufferData :
                dispatch.compute.localConstantBufferData;
            const std::uint32_t bytes = indirect ? dispatch.computeIndirect.localConstantBufferDataSize :
                dispatch.compute.localConstantBufferDataSize;

            if(data && bytes > 0)
            {
                std::memcpy(words.data(), data, (std::min)(bytes, state.localConstantWords * 4u));
            }

            commandList->SetComputeRoot32BitConstants(1, state.localConstantWords, words.data(), 0);
        }

        for(std::size_t table = 0; table < tables.size(); ++table)
        {
            commandList->SetComputeRootDescriptorTable(state.firstTableParameter + static_cast<UINT>(table), tables[table]);
        }

        if(indirect)
        {
            commandList->ExecuteIndirect(state.dispatchSignature.Get(), 1, argumentBuffer, argumentOffset, nullptr, 0);
        }
        else
        {
            commandList->Dispatch(dispatch.compute.gridWidth, dispatch.compute.gridHeight, 1);
        }

        D3D12_RESOURCE_BARRIER uav{};
        uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uav.UAV.pResource = nullptr;
        commandList->ResourceBarrier(1, &uav);
    }

    // Readback: post-dispatch info, descs, indices, array data (the array and desc copies are the predicted sizes; Read
    // trims them to the actual ones).
    auto sizeOf = [&](ommGpuResourceType type) -> std::uint64_t
    {
        const auto found = outputs.find(type);
        return found != outputs.end() ? found->second->GetDesc().Width : 0;
    };

    job->postBytes = pre.outOmmPostDispatchInfoSizeInBytes;
    job->descBytes = pre.outOmmDescSizeInBytes;
    job->indexBytes = pre.outOmmIndexBufferSizeInBytes;
    job->arrayBytes = pre.outOmmArraySizeInBytes;

    if(job->postBytes < sizeof(ommGpuPostDispatchInfo) || job->indexBytes < job->triangleCount * sizeof(std::int32_t) ||
        sizeOf(ommGpuResourceType_OUT_POST_DISPATCH_INFO) == 0 || sizeOf(ommGpuResourceType_OUT_OMM_INDEX_BUFFER) == 0)
    {
        error = "the SDK's outputs are smaller than the bake";
        return nullptr;
    }

    job->postOffset = 0;
    job->descOffset = job->postOffset + job->postBytes;
    job->indexOffset = job->descOffset + job->descBytes;
    job->arrayOffset = job->indexOffset + job->indexBytes;
    job->readback = CreateBuffer(device, job->arrayOffset + job->arrayBytes, D3D12_HEAP_TYPE_READBACK,
        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);

    if(!job->readback)
    {
        error = "OMM readback allocation failed";
        return nullptr;
    }

    needed.clear();
    const std::pair<ommGpuResourceType, std::pair<std::uint64_t, std::uint64_t>> copies[] = {
        {ommGpuResourceType_OUT_POST_DISPATCH_INFO, {job->postOffset, job->postBytes}},
        {ommGpuResourceType_OUT_OMM_DESC_ARRAY, {job->descOffset, job->descBytes}},
        {ommGpuResourceType_OUT_OMM_INDEX_BUFFER, {job->indexOffset, job->indexBytes}},
        {ommGpuResourceType_OUT_OMM_ARRAY_DATA, {job->arrayOffset, job->arrayBytes}}};

    for(const auto& [type, range] : copies)
    {
        if(range.second > 0)
        {
            need(outputs.at(type), D3D12_RESOURCE_STATE_COPY_SOURCE);
        }
    }

    commitStates();

    for(const auto& [type, range] : copies)
    {
        if(range.second > 0)
        {
            commandList->CopyBufferRegion(job->readback.Get(), range.first, outputs.at(type), 0, range.second);
        }
    }

    // The outputs leave the tracked set with the job.
    for(const auto& [type, buffer] : outputs)
    {
        state.states.erase(buffer);
    }

    return job;
}

bool OpacityMicromapBaker::Read(Job& job, Result& result, std::string& error)
{
    result = {};
    void* mapped = nullptr;
    const D3D12_RANGE range{0, static_cast<SIZE_T>(job.arrayOffset + job.arrayBytes)};

    if(!job.readback || FAILED(job.readback->Map(0, &range, &mapped)))
    {
        error = "OMM readback unavailable";
        return false;
    }

    const auto* bytes = static_cast<const std::uint8_t*>(mapped);
    ommGpuPostDispatchInfo post{};
    std::memcpy(&post, bytes + job.postOffset, sizeof(post));
    const bool valid = post.outOmmArraySizeInBytes <= job.arrayBytes && post.outOmmDescSizeInBytes <= job.descBytes &&
        post.outOmmDescSizeInBytes % sizeof(MicromapDesc) == 0;

    if(valid)
    {
        result.arrayData.assign(bytes + job.arrayOffset, bytes + job.arrayOffset + post.outOmmArraySizeInBytes);
        result.descs.resize(post.outOmmDescSizeInBytes / sizeof(MicromapDesc));

        if(!result.descs.empty())
        {
            std::memcpy(result.descs.data(), bytes + job.descOffset, post.outOmmDescSizeInBytes);
        }

        result.indices.resize(job.triangleCount);
        std::memcpy(result.indices.data(), bytes + job.indexOffset, job.triangleCount * sizeof(std::int32_t));
        result.opaqueMicroTriangles = post.outStatsTotalOpaqueCount;
        result.transparentMicroTriangles = post.outStatsTotalTransparentCount;
        result.unknownMicroTriangles = post.outStatsTotalUnknownCount;
    }

    const D3D12_RANGE written{0, 0};
    job.readback->Unmap(0, &written);

    if(!valid)
    {
        error = "the SDK's post-dispatch sizes exceed its outputs";
        return false;
    }

    // Every index must name a desc or be a special index.
    for(const std::int32_t index : result.indices)
    {
        if(index >= static_cast<std::int32_t>(result.descs.size()) || index < -4)
        {
            error = "the SDK produced an OMM index out of range";
            return false;
        }
    }

    for(const MicromapDesc& desc : result.descs)
    {
        if(desc.byteOffset > result.arrayData.size())
        {
            error = "the SDK produced an OMM desc beyond its data";
            return false;
        }
    }

    return true;
}

#else

struct OpacityMicromapBaker::State
{
};

OpacityMicromapBaker::OpacityMicromapBaker() = default;

OpacityMicromapBaker::~OpacityMicromapBaker() = default;

bool OpacityMicromapBaker::Initialize(ID3D12Device*, std::string& reason)
{
    reason = "the NVIDIA OMM SDK is not compiled in";
    return false;
}

void OpacityMicromapBaker::Shutdown()
{
}

bool OpacityMicromapBaker::IsAvailable() const
{
    return false;
}

std::string OpacityMicromapBaker::GetVersion() const
{
    return {};
}

void OpacityMicromapBaker::BeginList(ID3D12GraphicsCommandList*)
{
}

std::unique_ptr<OpacityMicromapBaker::Job> OpacityMicromapBaker::Record(ID3D12GraphicsCommandList*, const Input&,
    std::string& error)
{
    error = "the NVIDIA OMM SDK is not compiled in";
    return nullptr;
}

bool OpacityMicromapBaker::Read(Job&, Result&, std::string& error)
{
    error = "the NVIDIA OMM SDK is not compiled in";
    return false;
}

#endif
