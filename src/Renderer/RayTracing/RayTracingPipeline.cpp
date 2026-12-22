#include "RayTracingPipeline.h"
#include "Debug/TransitionTiming.h"

#include "Renderer/PipelineStateCache.h"
#include "Renderer/Shader/ShaderLibrary.h"
#include "Core/Log.h"

#include <string>
#include <utility>
#include <vector>

namespace
{
    std::string ExportNameForLog(const std::wstring& name)
    {
        std::string result;
        result.reserve(name.size());

        for (wchar_t character : name)
        {
            result += static_cast<unsigned int>(character) <= 0x7F ? static_cast<char>(character) : '?';
        }

        return result;
    }

    bool IsValidDescription(ID3D12Device5* device, const RayTracingPipelineDescription& description)
    {
        // RayQuery 2M E3: a compute pipeline needs only its shader and root signature.
        if (description.computeShader)
        {
            return device && !description.shaderPath.empty() && !description.rootParameters.empty();
        }

        if (!device ||
            description.shaderPath.empty() ||
            description.rayGenerationShader.empty() ||
            description.missShaders.empty())
        {
            return false;
        }

        if (description.hitGroups.empty() ||
            description.rootParameters.empty() ||
            description.maxPayloadSize == 0 ||
            description.maxAttributeSize == 0)
        {
            return false;
        }

        if (description.maxRecursionDepth == 0)
        {
            return false;
        }

        for (const std::wstring& missShader : description.missShaders)
        {

            if (missShader.empty())
            {
                return false;
            }
        }

        for (const RayTracingHitGroupDescription& hitGroup : description.hitGroups)
        {

            // A hit group needs a closest-hit or an any-hit shader (masked materials: visibility hit groups have only the
            // any-hit alpha test).
            if (hitGroup.name.empty() || (hitGroup.closestHitShader.empty() && hitGroup.anyHitShader.empty()))
            {
                return false;
            }
        }

        return true;
    }
}

bool RayTracingPipeline::Initialize(
    ID3D12Device5* device,
    ShaderLibrary& shaderLibrary,
    const RayTracingPipelineDescription& description)
{
    if (!IsValidDescription(device, description))
    {
        return false;
    }

    ShaderLibraryCompileResult compileResult{};

    if (!shaderLibrary.CompileLibrary(description.shaderPath, compileResult))
    {
        return false;
    }

    return Initialize(device, compileResult.bytecode, description);
}

bool RayTracingPipeline::Initialize(
    ID3D12Device5* device,
    const std::vector<char>& library,
    const RayTracingPipelineDescription& description)
{
    if (!IsValidDescription(device, description) || library.empty())
    {
        return false;
    }

    // RayQuery 2M E3: a compute shader, built as a compute pipeline with the same global root signature.
    if (description.computeShader)
    {
        if(!InitializeCompute(device, library, description))
        {
            return false;
        }

        m_rebuild = std::make_shared<const RayTracingPipelineDescription>(description);
        return true;
    }

    const std::wstring& rayGenerationShader = description.rayGenerationShader;

    std::vector<D3D12_EXPORT_DESC> exports;

    auto AddExport = [&exports](const std::wstring& name)
    {
        for (const D3D12_EXPORT_DESC& existingExport : exports)
        {

            if (name == existingExport.Name)
            {
                return;
            }
        }

        D3D12_EXPORT_DESC exportDescription{};
        exportDescription.Name = name.c_str();

        exports.push_back(exportDescription);
    };

    AddExport(description.rayGenerationShader);

    for (const std::wstring& missShader : description.missShaders)
    {
        AddExport(missShader);
    }

    for (const RayTracingHitGroupDescription& hitGroup : description.hitGroups)
    {
        if (!hitGroup.closestHitShader.empty())
        {
            AddExport(hitGroup.closestHitShader);
        }

        if (!hitGroup.anyHitShader.empty())
        {
            AddExport(hitGroup.anyHitShader);
        }
    }

    D3D12_DXIL_LIBRARY_DESC libraryDescription{};

    D3D12_SHADER_BYTECODE libraryBytecode{};

    libraryBytecode.pShaderBytecode = library.data();
    libraryBytecode.BytecodeLength = library.size();

    libraryDescription.DXILLibrary = libraryBytecode;
    libraryDescription.NumExports = static_cast<UINT>(exports.size());
    libraryDescription.pExports = exports.data();

    std::vector<D3D12_HIT_GROUP_DESC> hitGroupDescriptions;
    hitGroupDescriptions.reserve(description.hitGroups.size());

    for (const RayTracingHitGroupDescription& hitGroup : description.hitGroups)
    {
        D3D12_HIT_GROUP_DESC hitGroupDescription{};
        hitGroupDescription.HitGroupExport = hitGroup.name.c_str();
        hitGroupDescription.Type = D3D12_HIT_GROUP_TYPE_TRIANGLES;
        hitGroupDescription.ClosestHitShaderImport = hitGroup.closestHitShader.empty() ? nullptr :
            hitGroup.closestHitShader.c_str();

        if (!hitGroup.anyHitShader.empty())
        {
            hitGroupDescription.AnyHitShaderImport = hitGroup.anyHitShader.c_str();
        }

        hitGroupDescriptions.push_back(hitGroupDescription);
    }

    D3D12_RAYTRACING_SHADER_CONFIG shaderConfig{};

    shaderConfig.MaxPayloadSizeInBytes = description.maxPayloadSize;
    shaderConfig.MaxAttributeSizeInBytes = description.maxAttributeSize;

    D3D12_RAYTRACING_PIPELINE_CONFIG pipelineConfig{};
    pipelineConfig.MaxTraceRecursionDepth = description.maxRecursionDepth;

    if (!CreateGlobalRootSignature(device, description))
    {
        return false;
    }

    D3D12_GLOBAL_ROOT_SIGNATURE globalRootSignatureDescription{};

    globalRootSignatureDescription.pGlobalRootSignature = m_globalRootSignature;

    std::vector<D3D12_STATE_SUBOBJECT> subobjects;
    subobjects.reserve(4 + hitGroupDescriptions.size());

    D3D12_STATE_SUBOBJECT librarySubobject{};

    librarySubobject.Type = D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY;
    librarySubobject.pDesc = &libraryDescription;

    subobjects.push_back(librarySubobject);

    for (D3D12_HIT_GROUP_DESC& hitGroupDescription : hitGroupDescriptions)
    {
        D3D12_STATE_SUBOBJECT hitGroupSubobject{};
        hitGroupSubobject.Type = D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP;
        hitGroupSubobject.pDesc = &hitGroupDescription;

        subobjects.push_back(hitGroupSubobject);
    }

    D3D12_STATE_SUBOBJECT shaderConfigSubobject{};
    shaderConfigSubobject.Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG;
    shaderConfigSubobject.pDesc = &shaderConfig;

    subobjects.push_back(shaderConfigSubobject);

    D3D12_STATE_SUBOBJECT pipelineConfigSubobject{};

    pipelineConfigSubobject.Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG;
    pipelineConfigSubobject.pDesc = &pipelineConfig;

    subobjects.push_back(pipelineConfigSubobject);

    D3D12_STATE_SUBOBJECT rootSignatureSubobject{};
    rootSignatureSubobject.Type = D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE;
    rootSignatureSubobject.pDesc = &globalRootSignatureDescription;

    subobjects.push_back(rootSignatureSubobject);

    D3D12_STATE_OBJECT_DESC stateObjectDescription{};
    stateObjectDescription.Type = D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE;
    stateObjectDescription.NumSubobjects = static_cast<UINT>(subobjects.size());
    stateObjectDescription.pSubobjects = subobjects.data();

    TransitionTiming::Scope er1Scope("CreateStateObject", 0.1, TransitionTiming::TransitionsAndStartup);
    HRESULT result = device->CreateStateObject(&stateObjectDescription, IID_PPV_ARGS(&m_stateObject));

    if (FAILED(result))
    {
        Log::Error("Failed to create DXR pipeline state object. HRESULT: " + std::to_string(result));
        return false;
    }

    const std::wstring debugName = description.shaderPath.wstring() + L":" + description.rayGenerationShader;
    m_stateObject->SetName(debugName.c_str());

    ID3D12StateObjectProperties* stateObjectProperties = nullptr;

    result = m_stateObject->QueryInterface(IID_PPV_ARGS(&stateObjectProperties));

    if (FAILED(result))
    {
        Log::Error("Failed to query ID3D12StateObjectProperties. HRESULT: " + std::to_string(result));
        Shutdown();
        return false;
    }

    const void* rayGenerationIdentifier = stateObjectProperties->GetShaderIdentifier(rayGenerationShader.c_str());

    if (!rayGenerationIdentifier)
    {
        Log::Error("Missing DXR ray-generation shader identifier for export: " + ExportNameForLog(rayGenerationShader));
        stateObjectProperties->Release();
        Shutdown();

        return false;
    }

    const std::vector<ShaderRecord> rayGenerationRecords = {{rayGenerationIdentifier}};

    std::vector<ShaderRecord> missRecords;
    missRecords.reserve(description.missShaders.size());

    for (const std::wstring& missShader : description.missShaders)
    {
        const void* identifier = stateObjectProperties->GetShaderIdentifier(missShader.c_str());

        if (!identifier)
        {
            Log::Error("Missing DXR miss shader identifier for export: " + ExportNameForLog(missShader));

            stateObjectProperties->Release();
            Shutdown();
            return false;
        }

        missRecords.push_back({identifier});
    }

    std::vector<ShaderRecord> hitGroupRecords;

    hitGroupRecords.reserve(description.hitGroups.size());

    for (const RayTracingHitGroupDescription& hitGroup : description.hitGroups)
    {
        const void* identifier = stateObjectProperties->GetShaderIdentifier(hitGroup.name.c_str());

        if (!identifier)
        {
            Log::Error("Missing DXR hit-group shader identifier for export: " + ExportNameForLog(hitGroup.name));

            stateObjectProperties->Release();
            Shutdown();
            return false;
        }

        hitGroupRecords.push_back({identifier});
    }

    if (!m_rayGenerationShaderTable.Initialize(device, rayGenerationRecords) ||
        !m_missShaderTable.Initialize(device, missRecords) ||
        !m_hitGroupShaderTable.Initialize(device, hitGroupRecords))
    {
        stateObjectProperties->Release();
        Shutdown();
        return false;
    }

    stateObjectProperties->Release();
    // p2b: how to build it again (PipelineRegistry::RebuildAll).
    m_rebuild = std::make_shared<const RayTracingPipelineDescription>(description);

    return true;
}

PipelineRegistry::RebuildResult RayTracingPipeline::Rebuild(ID3D12Device5* device, ShaderLibrary& library, std::string& problem)
{
    using PipelineRegistry::RebuildResult;

    if(!m_rebuild || !IsInitialized())
    {
        return RebuildResult::Idle;
    }

    ShaderLibraryCompileResult compiled{};

    if(!library.CompileLibrary(m_rebuild->shaderPath, compiled))
    {
        problem = "cannot compile " + m_rebuild->shaderPath.generic_string();
        return RebuildResult::Failed;
    }

    RayTracingPipeline rebuilt;

    if(!rebuilt.Initialize(device, compiled.bytecode, *m_rebuild))
    {
        problem = "cannot create the " + m_rebuild->shaderPath.generic_string() + " pipeline";
        return RebuildResult::Failed;
    }

    if(rebuilt.m_globalRootSignature != m_globalRootSignature)
    {
        PipelineRegistry::NoteRootSignatureReplaced(m_rebuild->shaderPath.generic_string());
    }

    // The core objects only: identity and variants stay with this object.
    std::swap(m_stateObject, rebuilt.m_stateObject);
    std::swap(m_computePipeline, rebuilt.m_computePipeline);
    std::swap(m_globalRootSignature, rebuilt.m_globalRootSignature);
    m_rayGenerationShaderTable.Swap(rebuilt.m_rayGenerationShaderTable);
    m_missShaderTable.Swap(rebuilt.m_missShaderTable);
    m_hitGroupShaderTable.Swap(rebuilt.m_hitGroupShaderTable);
    std::swap(m_rebuild, rebuilt.m_rebuild);
    rebuilt.Shutdown();
    return RebuildResult::Rebuilt;
}

// The description's global root signature: its root parameters and the static samplers every path-tracing pipeline shares.
bool RayTracingPipeline::CreateGlobalRootSignature(ID3D12Device5* device, const RayTracingPipelineDescription& description,
    std::vector<char>* serialized)
{
    std::vector<D3D12_ROOT_PARAMETER> rootParameters;
    rootParameters.reserve(description.rootParameters.size());

    std::vector<D3D12_DESCRIPTOR_RANGE> descriptorRanges;
    descriptorRanges.reserve(description.rootParameters.size());

    for (const RootParameterDescription& parameterDescription : description.rootParameters)
    {
        D3D12_ROOT_PARAMETER parameter{};

        parameter.ShaderVisibility = parameterDescription.visibility;

        switch (parameterDescription.type)
        {
        case RootParameterType::Constants:
        {
            parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            parameter.Constants.ShaderRegister = parameterDescription.shaderRegister;
            parameter.Constants.RegisterSpace = 0;
            parameter.Constants.Num32BitValues = parameterDescription.constantCount;
            break;
        }
        case RootParameterType::ConstantBuffer:
        {
            parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            parameter.Descriptor.ShaderRegister = parameterDescription.shaderRegister;
            parameter.Descriptor.RegisterSpace = 0;
            break;
        }
        case RootParameterType::ShaderResource:
        {
            parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
            parameter.Descriptor.ShaderRegister = parameterDescription.shaderRegister;
            parameter.Descriptor.RegisterSpace = 0;
            break;
        }
        case RootParameterType::DescriptorTable:
        {
            D3D12_DESCRIPTOR_RANGE range{};

            switch (parameterDescription.descriptorRangeType)
            {
            case DescriptorRangeType::ShaderResource:
            {
                range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
                break;
            }
            case DescriptorRangeType::UnorderedAccess:
            {
                range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
                break;
            }
            }

            range.NumDescriptors = parameterDescription.descriptorCount;
            range.BaseShaderRegister = parameterDescription.shaderRegister;
            range.RegisterSpace = 0;
            range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

            descriptorRanges.push_back(range);

            parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            parameter.DescriptorTable.NumDescriptorRanges = 1;
            parameter.DescriptorTable.pDescriptorRanges = &descriptorRanges.back();
            break;
        }
        }

        rootParameters.push_back(parameter);
    }

    D3D12_STATIC_SAMPLER_DESC staticSampler{};
    staticSampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    staticSampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    staticSampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;

    staticSampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    staticSampler.MipLODBias = 0.0f;
    staticSampler.MaxAnisotropy = 1;
    staticSampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;

    staticSampler.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
    staticSampler.MinLOD = 0.0f;
    staticSampler.MaxLOD = D3D12_FLOAT32_MAX;
    staticSampler.ShaderRegister = 0;

    staticSampler.RegisterSpace = 0;
    staticSampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    // Keep material texture wrapping at s0; equirectangular environments
    // wrap longitude but clamp latitude at s1.
    D3D12_STATIC_SAMPLER_DESC staticSamplers[3] = {staticSampler, staticSampler, staticSampler};
    staticSamplers[1].ShaderRegister = 1;
    staticSamplers[1].AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;

    // PSR.2 Stage 3A, on request: the geometry pass's material sampler (Pipeline's default trilinear clamp) at s2.
    staticSamplers[2].ShaderRegister = 2;
    staticSamplers[2].AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    staticSamplers[2].AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    staticSamplers[2].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    staticSamplers[2].BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;

    D3D12_ROOT_SIGNATURE_DESC rootSignatureDescription{};
    rootSignatureDescription.NumParameters = static_cast<UINT>(rootParameters.size());
    rootSignatureDescription.pParameters = rootParameters.empty() ? nullptr : rootParameters.data();
    rootSignatureDescription.NumStaticSamplers = description.rasterMaterialSampler ? 3 : 2;

    rootSignatureDescription.pStaticSamplers = staticSamplers;
    rootSignatureDescription.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;

    ID3DBlob* serializedRootSignature = nullptr;
    ID3DBlob* rootSignatureErrors = nullptr;

    HRESULT result = D3D12SerializeRootSignature(&rootSignatureDescription, D3D_ROOT_SIGNATURE_VERSION_1,
                                                 &serializedRootSignature, &rootSignatureErrors);

    if (FAILED(result))
    {
        Log::Error("Failed to serialize DXR global root signature. HRESULT: " + std::to_string(result));

        if (rootSignatureErrors)
        {

            if (rootSignatureErrors->GetBufferPointer() && rootSignatureErrors->GetBufferSize() > 0)
            {
                Log::Error(std::string(static_cast<const char*>(rootSignatureErrors->GetBufferPointer()),
                                       rootSignatureErrors->GetBufferSize()));
            }

            rootSignatureErrors->Release();
        }

        return false;
    }

    if (serialized)
    {
        const char* bytes = static_cast<const char*>(serializedRootSignature->GetBufferPointer());
        serialized->assign(bytes, bytes + serializedRootSignature->GetBufferSize());
    }

    result =
        device->CreateRootSignature(0, serializedRootSignature->GetBufferPointer(),
                                    serializedRootSignature->GetBufferSize(), IID_PPV_ARGS(&m_globalRootSignature));

    serializedRootSignature->Release();

    if (FAILED(result))
    {
        Log::Error("Failed to create DXR global root signature. HRESULT: " + std::to_string(result));
        return false;
    }

    return true;
}

bool RayTracingPipeline::InitializeCompute(ID3D12Device5* device, const std::vector<char>& shader,
    const RayTracingPipelineDescription& description)
{
    std::vector<char> rootSignature;

    if (!CreateGlobalRootSignature(device, description, &rootSignature))
    {
        return false;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC pipelineDescription{};
    pipelineDescription.pRootSignature = m_globalRootSignature;
    pipelineDescription.CS = {shader.data(), shader.size()};

    // Open speed (2026-12-18): through the persistent PSO cache (PipelineStateCache: DXIL, root signature, adapter, driver), as
    // the cloud kernels, so a rebuilt executable with unchanged shaders skips the driver's compile of the compute libraries
    // (ReSTIR DI direct lighting ~12.6 s each cold). The cache is free-threaded; these are created on the pipeline workers.
    TransitionTiming::Scope er1Scope("CreateComputePipelineState", 0.1, TransitionTiming::TransitionsAndStartup);
    const HRESULT result = PipelineStateCache::CreateComputePipelineState(device, pipelineDescription, rootSignature.data(),
        rootSignature.size(), &m_computePipeline);

    if (FAILED(result))
    {
        // The pipeline is left empty: the owner records the failure and never binds it.
        Log::Error("Failed to create the " + description.shaderPath.generic_string() + " compute pipeline. HRESULT: " +
            std::to_string(result));
        m_computePipeline = nullptr;
        Shutdown();
        return false;
    }

    m_computePipeline->SetName(description.shaderPath.wstring().c_str());
    return true;
}

void RayTracingPipeline::Shutdown()
{
    if(m_sampledVariant)
    {
        m_sampledVariant->Shutdown();
        m_sampledVariant.reset();
    }

    if(m_regirVariant)
    {
        m_regirVariant->Shutdown();
        m_regirVariant.reset();
    }

    m_identity.clear();
    m_hitGroupShaderTable.Shutdown();
    m_missShaderTable.Shutdown();
    m_rayGenerationShaderTable.Shutdown();

    if (m_stateObject)
    {
        m_stateObject->Release();
        m_stateObject = nullptr;
    }

    if (m_computePipeline)
    {
        m_computePipeline->Release();
        m_computePipeline = nullptr;
    }

    if (m_globalRootSignature)
    {
        m_globalRootSignature->Release();

        m_globalRootSignature = nullptr;
    }
}

std::uint64_t RayTracingPipeline::GetShaderStackSize(const wchar_t* exportName) const
{
    if (!m_stateObject)
    {
        return 0;
    }

    ID3D12StateObjectProperties* stateObjectProperties = nullptr;

    if (FAILED(m_stateObject->QueryInterface(IID_PPV_ARGS(&stateObjectProperties))))
    {
        return 0;
    }

    const std::uint64_t stackSize = stateObjectProperties->GetShaderStackSize(exportName);
    stateObjectProperties->Release();
    return stackSize;
}

void RayTracingPipeline::Bind(ID3D12GraphicsCommandList4* commandList) const
{
    if (!commandList)
    {
        return;
    }

    if (m_computePipeline)
    {
        commandList->SetPipelineState(m_computePipeline);
    }
    else
    {
        commandList->SetPipelineState1(m_stateObject);
    }

    commandList->SetComputeRootSignature(m_globalRootSignature);
}

void RayTracingPipeline::Dispatch(

    ID3D12GraphicsCommandList4* commandList,
    unsigned int width,
    unsigned int height,
    unsigned int depth) const
{
    if (!commandList || width == 0 || height == 0 || depth == 0)
    {
        return;
    }

    if (m_computePipeline)
    {
        constexpr unsigned int groupSize = RayTracingPipelineDescription::computeThreadGroupSize;
        commandList->Dispatch((width + groupSize - 1) / groupSize, (height + groupSize - 1) / groupSize, depth);
        return;
    }

    D3D12_DISPATCH_RAYS_DESC description{};

    description.RayGenerationShaderRecord.StartAddress = m_rayGenerationShaderTable.GetGPUAddress();
    description.RayGenerationShaderRecord.SizeInBytes = m_rayGenerationShaderTable.GetRecordSize();
    description.MissShaderTable.StartAddress = m_missShaderTable.GetGPUAddress();

    description.MissShaderTable.SizeInBytes = m_missShaderTable.GetSizeInBytes();

    description.MissShaderTable.StrideInBytes = m_missShaderTable.GetRecordSize();

    description.HitGroupTable.StartAddress = m_hitGroupShaderTable.GetGPUAddress();
    description.HitGroupTable.SizeInBytes = m_hitGroupShaderTable.GetSizeInBytes();
    description.HitGroupTable.StrideInBytes = m_hitGroupShaderTable.GetRecordSize();

    description.Width = width;
    description.Height = height;
    description.Depth = depth;

    commandList->DispatchRays(&description);
}

void RayTracingPipeline::Swap(RayTracingPipeline& other) noexcept
{
    std::swap(m_stateObject, other.m_stateObject);
    std::swap(m_computePipeline, other.m_computePipeline);
    std::swap(m_globalRootSignature, other.m_globalRootSignature);
    m_rayGenerationShaderTable.Swap(other.m_rayGenerationShaderTable);
    m_missShaderTable.Swap(other.m_missShaderTable);
    m_hitGroupShaderTable.Swap(other.m_hitGroupShaderTable);
    std::swap(m_identity, other.m_identity);
    std::swap(m_rebuild, other.m_rebuild);
    std::swap(m_sampledVariant, other.m_sampledVariant);
    std::swap(m_regirVariant, other.m_regirVariant);
}
