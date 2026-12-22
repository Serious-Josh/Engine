#include "ComputePipeline.h"
#include "Debug/TransitionTiming.h"
#include "Renderer/PipelineStateCache.h"

bool ComputePipeline::Initialize(
    ID3D12Device* device,
    const ComputePipelineDescription& description)
{
    if (!device || !description.computeShader || description.computeShader->GetBytecodeSize() == 0)
    {
        return false;
    }

    std::vector<D3D12_ROOT_PARAMETER> rootParameters;

    rootParameters.reserve(description.rootParameters.size());

    // M5.1: descriptor-table parameters (one range each), as RayTracingPipeline builds them; reserved up front so the
    // parameters' range pointers stay valid. Pipelines without tables build exactly the root signature they did before.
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
        // A root SRV (a buffer or acceleration structure address).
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
            range.RangeType = parameterDescription.descriptorRangeType == DescriptorRangeType::UnorderedAccess ?
                D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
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

    D3D12_ROOT_SIGNATURE_DESC rootSignatureDescription{};

    rootSignatureDescription.NumParameters = static_cast<UINT>(rootParameters.size());
    rootSignatureDescription.pParameters = rootParameters.empty() ? nullptr : rootParameters.data();
    rootSignatureDescription.NumStaticSamplers = static_cast<UINT>(description.staticSamplers.size());
    rootSignatureDescription.pStaticSamplers =
        description.staticSamplers.empty() ? nullptr : description.staticSamplers.data();
    rootSignatureDescription.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;

    ID3DBlob* rootSignatureBlob = nullptr;
    ID3DBlob* rootSignatureError = nullptr;

    HRESULT result = D3D12SerializeRootSignature(&rootSignatureDescription, D3D_ROOT_SIGNATURE_VERSION_1,
                                                 &rootSignatureBlob, &rootSignatureError);

    if (FAILED(result))
    {

        if (rootSignatureError)
        {
            rootSignatureError->Release();
        }

        return false;
    }

    result = device->CreateRootSignature(0, rootSignatureBlob->GetBufferPointer(), rootSignatureBlob->GetBufferSize(),
                                         IID_PPV_ARGS(&m_rootSignature));

    if (rootSignatureError)
    {
        rootSignatureError->Release();
    }

    if (FAILED(result))
    {
        rootSignatureBlob->Release();
        return false;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC pipelineDescription{};

    pipelineDescription.pRootSignature = m_rootSignature;

    pipelineDescription.CS.pShaderBytecode = description.computeShader->GetByteCode();
    pipelineDescription.CS.BytecodeLength = description.computeShader->GetBytecodeSize();

    {
        TransitionTiming::Scope er1Scope("CreateComputePipelineState", 0.1, TransitionTiming::TransitionsAndStartup);
        m_createdFromCache = false;

        // Layered prep (F3): the serialized root signature is part of the persistent cache's key.
        if (description.persistentCache)
        {
            PipelineStateCache::Outcome outcome{};
            result = PipelineStateCache::CreateComputePipelineState(device, pipelineDescription,
                rootSignatureBlob->GetBufferPointer(), rootSignatureBlob->GetBufferSize(), &m_pipelineState, &outcome);
            m_createdFromCache = outcome.hit;
        }
        else
        {
            result = device->CreateComputePipelineState(&pipelineDescription, IID_PPV_ARGS(&m_pipelineState));
        }
    }

    rootSignatureBlob->Release();

    if (FAILED(result))
    {
        Shutdown();
        return false;
    }

    // Debug name from the shader (one string at creation), so GPU-based validation messages name the dispatch's pipeline.
    const std::string pipelineName = "PSO " + description.computeShader->GetName();
    m_pipelineState->SetName(std::wstring(pipelineName.begin(), pipelineName.end()).c_str());

    // p2b: how to build it again (PipelineRegistry::RebuildAll).
    auto rebuild = std::make_shared<RebuildInfo>();
    rebuild->description = description;
    rebuild->computeShader = PipelineRegistry::KeyOf(description.computeShader, ShaderStage::Compute);
    m_rebuild = std::move(rebuild);
    return true;
}

PipelineRegistry::RebuildResult ComputePipeline::Rebuild(ID3D12Device* device, ShaderLibrary& library, std::string& problem)
{
    using PipelineRegistry::RebuildResult;

    if(!m_rebuild || !m_pipelineState)
    {
        return RebuildResult::Idle;
    }

    if(!m_rebuild->computeShader.valid)
    {
        problem = "a compute pipeline's shader has no library key";
        return RebuildResult::Skipped;
    }

    ComputePipelineDescription description = m_rebuild->description;
    description.computeShader = PipelineRegistry::Resolve(library, m_rebuild->computeShader);

    if(!description.computeShader)
    {
        problem = "cannot compile " + m_rebuild->computeShader.path + ":" + m_rebuild->computeShader.entryPoint;
        return RebuildResult::Failed;
    }

    ComputePipeline rebuilt;

    if(!rebuilt.Initialize(device, description))
    {
        problem = "cannot create the compute pipeline for " + m_rebuild->computeShader.path;
        return RebuildResult::Failed;
    }

    if(rebuilt.m_rootSignature != m_rootSignature)
    {
        PipelineRegistry::NoteRootSignatureReplaced(m_rebuild->computeShader.path + ":" + m_rebuild->computeShader.entryPoint);
    }

    std::swap(m_rootSignature, rebuilt.m_rootSignature);
    std::swap(m_pipelineState, rebuilt.m_pipelineState);
    std::swap(m_createdFromCache, rebuilt.m_createdFromCache);
    std::swap(m_rebuild, rebuilt.m_rebuild);
    rebuilt.Shutdown();
    return RebuildResult::Rebuilt;
}

void ComputePipeline::CopyFrom(const ComputePipeline& source)
{
    if(this == &source) return;
    Shutdown();
    m_rootSignature = source.m_rootSignature;
    m_pipelineState = source.m_pipelineState;
    m_rebuild = source.m_rebuild;
    if(m_rootSignature) m_rootSignature->AddRef();
    if(m_pipelineState) m_pipelineState->AddRef();
}

void ComputePipeline::Shutdown()
{
    if (m_pipelineState)
    {
        m_pipelineState->Release();

        m_pipelineState = nullptr;
    }

    if (m_rootSignature)
    {
        m_rootSignature->Release();
        m_rootSignature = nullptr;
    }
}

void ComputePipeline::Bind(ID3D12GraphicsCommandList* commandList) const
{
    commandList->SetPipelineState(m_pipelineState);

    commandList->SetComputeRootSignature(m_rootSignature);
}

ID3D12RootSignature* ComputePipeline::GetRootSignature() const
{
    return m_rootSignature;
}
