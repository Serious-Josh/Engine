#include "Pipeline.h"
#include "Debug/TransitionTiming.h"

#include <wrl/client.h>

namespace
{
    template<typename Value, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type>
    struct alignas(void*) Subobject
    {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
        Value value{};
    };

    HRESULT CreateMeshPipelineState(ID3D12Device* device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& source,
        const PipelineDescription& description, ID3D12PipelineState** state)
    {
        Microsoft::WRL::ComPtr<ID3D12Device2> streamDevice;

        if(const HRESULT result = device->QueryInterface(IID_PPV_ARGS(&streamDevice)); FAILED(result))
        {
            return result;
        }

        struct
        {
            Subobject<ID3D12RootSignature*, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE> rootSignature;
            Subobject<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS> amplificationShader;
            Subobject<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS> meshShader;
            Subobject<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS> pixelShader;
            Subobject<D3D12_BLEND_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND> blend;
            Subobject<UINT, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK> sampleMask;
            Subobject<D3D12_RASTERIZER_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER> rasterizer;
            Subobject<D3D12_DEPTH_STENCIL_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL> depthStencil;
            Subobject<D3D12_RT_FORMAT_ARRAY, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS> renderTargets;
            Subobject<DXGI_FORMAT, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT> depthFormat;
            Subobject<DXGI_SAMPLE_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC> sampleDescription;
        } stream;

        stream.rootSignature.value = source.pRootSignature;

        if(description.amplificationShader)
        {
            stream.amplificationShader.value = {description.amplificationShader->GetByteCode(),
                description.amplificationShader->GetBytecodeSize()};
        }

        stream.meshShader.value = {description.meshShader->GetByteCode(), description.meshShader->GetBytecodeSize()};
        stream.pixelShader.value = source.PS;
        stream.blend.value = source.BlendState;
        stream.sampleMask.value = source.SampleMask;
        stream.rasterizer.value = source.RasterizerState;
        stream.depthStencil.value = source.DepthStencilState;
        stream.renderTargets.value.NumRenderTargets = source.NumRenderTargets;

        for(UINT target = 0; target < source.NumRenderTargets; ++target)
        {
            stream.renderTargets.value.RTFormats[target] = source.RTVFormats[target];
        }

        stream.depthFormat.value = source.DSVFormat;
        stream.sampleDescription.value = source.SampleDesc;
        const D3D12_PIPELINE_STATE_STREAM_DESC streamDescription{sizeof(stream), &stream};
        return streamDevice->CreatePipelineState(&streamDescription, IID_PPV_ARGS(state));
    }
}

bool Pipeline::Initialize(
    ID3D12Device* device,
    const PipelineDescription& description)
{
    if (description.renderTargets.count > 8)
    {
        return false;
    }

    std::vector<D3D12_ROOT_PARAMETER> rootParameters;

    rootParameters.reserve(description.rootParameters.size());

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
        }

        rootParameters.push_back(parameter);
    }

    D3D12_STATIC_SAMPLER_DESC sampler{};

    sampler.Filter = description.sampler.filter;

    sampler.AddressU = description.sampler.addressU;

    sampler.AddressV = description.sampler.addressV;

    sampler.AddressW = description.sampler.addressW;
    sampler.MipLODBias = 0.0f;
    sampler.MaxAnisotropy = description.sampler.filter == D3D12_FILTER_ANISOTROPIC ?
        description.sampler.maxAnisotropy : 1;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;

    sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
    sampler.MinLOD = 0.0f;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderRegister = description.sampler.shaderRegister;

    sampler.RegisterSpace = 0;
    sampler.ShaderVisibility = description.sampler.visibility;

    std::vector<D3D12_STATIC_SAMPLER_DESC> samplers{sampler};
    samplers.insert(samplers.end(), description.additionalSamplers.begin(), description.additionalSamplers.end());
    D3D12_ROOT_SIGNATURE_DESC rootSignatureDescription{};

    rootSignatureDescription.NumParameters = static_cast<UINT>(rootParameters.size());
    rootSignatureDescription.pParameters = rootParameters.empty() ? nullptr : rootParameters.data();
    rootSignatureDescription.NumStaticSamplers = static_cast<UINT>(samplers.size());
    rootSignatureDescription.pStaticSamplers = samplers.data();
    rootSignatureDescription.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
                                     D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;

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

    rootSignatureBlob->Release();

    if (rootSignatureError)
    {
        rootSignatureError->Release();
    }

    if (FAILED(result))
    {
        return false;
    }

    const Shader* const firstShader = description.meshShader ? description.meshShader : description.vertexShader;

    if (!firstShader || !description.pixelShader)
    {
        return false;
    }

    if (firstShader->GetBytecodeSize() == 0 || description.pixelShader->GetBytecodeSize() == 0)
    {
        return false;
    }

    std::vector<D3D12_INPUT_ELEMENT_DESC> inputElements;

    if (description.vertexLayout)
    {

        for (const VertexAttribute& attribute : description.vertexLayout->GetAttributes())
        {
            inputElements.push_back({attribute.semantic, attribute.semanticIndex,
                                     VertexLayout::GetDXGIFormat(attribute.type), 0, attribute.offset,
                                     D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0});
        }
    }

    D3D12_RASTERIZER_DESC rasterizerDescription{};

    rasterizerDescription.FillMode = description.fillMode;

    rasterizerDescription.CullMode = description.cullMode;

    rasterizerDescription.FrontCounterClockwise = FALSE;
    rasterizerDescription.DepthBias = description.depthBias;
    rasterizerDescription.DepthBiasClamp = description.depthBiasClamp;
    rasterizerDescription.SlopeScaledDepthBias = description.slopeScaledDepthBias;

    rasterizerDescription.DepthClipEnable = TRUE;
    rasterizerDescription.MultisampleEnable = FALSE;
    rasterizerDescription.AntialiasedLineEnable = FALSE;
    rasterizerDescription.ForcedSampleCount = 0;

    rasterizerDescription.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;

    D3D12_BLEND_DESC blendDescription{};

    blendDescription.AlphaToCoverageEnable = FALSE;
    blendDescription.IndependentBlendEnable = FALSE;

    for (unsigned int i = 0; i < description.renderTargets.count; ++i)
    {
        blendDescription.RenderTarget[i].BlendEnable = FALSE;

        blendDescription.RenderTarget[i].LogicOpEnable = FALSE;
        blendDescription.RenderTarget[i].SrcBlend = D3D12_BLEND_ONE;
        blendDescription.RenderTarget[i].DestBlend = D3D12_BLEND_ZERO;

        blendDescription.RenderTarget[i].BlendOp = D3D12_BLEND_OP_ADD;
        blendDescription.RenderTarget[i].SrcBlendAlpha = D3D12_BLEND_ONE;
        blendDescription.RenderTarget[i].DestBlendAlpha = D3D12_BLEND_ZERO;
        blendDescription.RenderTarget[i].BlendOpAlpha = D3D12_BLEND_OP_ADD;

        blendDescription.RenderTarget[i].LogicOp = D3D12_LOGIC_OP_NOOP;
        blendDescription.RenderTarget[i].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }

    if(description.alphaBlend)
    {
        for(unsigned int i = 0; i < description.renderTargets.count; ++i)
        {
            blendDescription.RenderTarget[i].BlendEnable = TRUE;
            blendDescription.RenderTarget[i].SrcBlend = D3D12_BLEND_SRC_ALPHA;
            blendDescription.RenderTarget[i].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
            blendDescription.RenderTarget[i].SrcBlendAlpha = D3D12_BLEND_ZERO;
            blendDescription.RenderTarget[i].DestBlendAlpha = D3D12_BLEND_ONE;
        }
    }

    if(description.transmittanceBlend)
    {
        for(unsigned int i = 0; i < description.renderTargets.count; ++i)
        {
            blendDescription.RenderTarget[i].BlendEnable = TRUE;
            blendDescription.RenderTarget[i].SrcBlend = D3D12_BLEND_ONE;
            blendDescription.RenderTarget[i].DestBlend = D3D12_BLEND_SRC_ALPHA;
            blendDescription.RenderTarget[i].SrcBlendAlpha = D3D12_BLEND_ZERO;
            blendDescription.RenderTarget[i].DestBlendAlpha = D3D12_BLEND_ONE;
        }
    }

    // Dual-source blending reads both outputs of render target 0, the only one it allows.
    if(description.dualSourceBlend)
    {
        blendDescription.RenderTarget[0].BlendEnable = TRUE;
        blendDescription.RenderTarget[0].SrcBlend = D3D12_BLEND_ONE;
        blendDescription.RenderTarget[0].DestBlend = D3D12_BLEND_SRC1_COLOR;
        blendDescription.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
        blendDescription.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ZERO;
        blendDescription.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ONE;
        blendDescription.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
    }

    // F2: opacity accumulation on render target 0 (the RR transparency layer's opacity); target 1 blends straight-alpha "over"
    // (the layer's motion: alpha 1 writes, 0 keeps); target 2 accumulates alpha only (the layer colour's coverage, a + a' (1 - a)).
    if(description.opacityBlend && description.renderTargets.count > 0)
    {
        blendDescription.IndependentBlendEnable = description.renderTargets.count > 1 ? TRUE : FALSE;

        for(unsigned int i = 1; i < description.renderTargets.count; ++i)
        {
            blendDescription.RenderTarget[i].BlendEnable = TRUE;
            blendDescription.RenderTarget[i].SrcBlend = D3D12_BLEND_SRC_ALPHA;
            blendDescription.RenderTarget[i].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
            blendDescription.RenderTarget[i].SrcBlendAlpha = D3D12_BLEND_ZERO;
            blendDescription.RenderTarget[i].DestBlendAlpha = D3D12_BLEND_ONE;
        }

        if(description.renderTargets.count > 2)
        {
            blendDescription.RenderTarget[2].SrcBlendAlpha = D3D12_BLEND_ONE;
            blendDescription.RenderTarget[2].DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
            blendDescription.RenderTarget[2].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALPHA;
        }

        blendDescription.RenderTarget[0].BlendEnable = TRUE;
        blendDescription.RenderTarget[0].SrcBlend = D3D12_BLEND_ONE;
        blendDescription.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_COLOR;
        blendDescription.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
        blendDescription.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ZERO;
        blendDescription.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ONE;
        blendDescription.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
    }

    // F3: the nearest value wins (MIN ignores the blend factors, which stay ONE).
    if(description.minBlend)
    {
        blendDescription.IndependentBlendEnable = FALSE;

        for(unsigned int i = 0; i < description.renderTargets.count; ++i)
        {
            blendDescription.RenderTarget[i].BlendEnable = TRUE;
            blendDescription.RenderTarget[i].SrcBlend = D3D12_BLEND_ONE;
            blendDescription.RenderTarget[i].DestBlend = D3D12_BLEND_ONE;
            blendDescription.RenderTarget[i].BlendOp = D3D12_BLEND_OP_MIN;
            blendDescription.RenderTarget[i].SrcBlendAlpha = D3D12_BLEND_ONE;
            blendDescription.RenderTarget[i].DestBlendAlpha = D3D12_BLEND_ONE;
            blendDescription.RenderTarget[i].BlendOpAlpha = D3D12_BLEND_OP_MIN;
            blendDescription.RenderTarget[i].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        }
    }

    for(unsigned int i = 0; i < description.renderTargets.count; ++i)
    {
        if(description.renderTargetWriteMasks[i] != 0)
        {
            blendDescription.IndependentBlendEnable = TRUE;
            blendDescription.RenderTarget[i].RenderTargetWriteMask = description.renderTargetWriteMasks[i];
        }
    }

    // Independent blending reads every target's own state: the others repeat target 0's blend (as without it).
    if(blendDescription.IndependentBlendEnable && !description.opacityBlend)
    {
        for(unsigned int i = 1; i < description.renderTargets.count; ++i)
        {
            const UINT8 writeMask = blendDescription.RenderTarget[i].RenderTargetWriteMask;
            blendDescription.RenderTarget[i] = blendDescription.RenderTarget[0];
            blendDescription.RenderTarget[i].RenderTargetWriteMask = description.renderTargetWriteMasks[i] != 0 ?
                description.renderTargetWriteMasks[i] : writeMask;
        }
    }

    D3D12_DEPTH_STENCIL_DESC depthStencilDescription{};

    depthStencilDescription.DepthEnable = description.depthEnabled;
    depthStencilDescription.DepthWriteMask =

        description.depthEnabled ? description.depthWriteMask : D3D12_DEPTH_WRITE_MASK_ZERO;
    depthStencilDescription.DepthFunc =
        description.depthEnabled ? description.depthComparison : D3D12_COMPARISON_FUNC_ALWAYS;
    depthStencilDescription.StencilEnable = FALSE;
    depthStencilDescription.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
    depthStencilDescription.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pipelineDescription{};

    pipelineDescription.pRootSignature = m_rootSignature;
    pipelineDescription.VS.pShaderBytecode = description.meshShader ? nullptr : firstShader->GetByteCode();
    pipelineDescription.VS.BytecodeLength = description.meshShader ? 0 : firstShader->GetBytecodeSize();
    pipelineDescription.PS.pShaderBytecode = description.pixelShader->GetByteCode();

    pipelineDescription.PS.BytecodeLength = description.pixelShader->GetBytecodeSize();
    pipelineDescription.BlendState = blendDescription;
    pipelineDescription.SampleMask = UINT_MAX;
    pipelineDescription.RasterizerState = rasterizerDescription;

    pipelineDescription.DepthStencilState = depthStencilDescription;
    pipelineDescription.InputLayout.pInputElementDescs = inputElements.data();
    pipelineDescription.InputLayout.NumElements = static_cast<UINT>(inputElements.size());
    pipelineDescription.PrimitiveTopologyType = description.topologyType;

    pipelineDescription.NumRenderTargets = description.renderTargets.count;

    for (unsigned int i = 0; i < description.renderTargets.count; ++i)
    {
        pipelineDescription.RTVFormats[i] = description.renderTargets.formats[i];
    }

    pipelineDescription.DSVFormat = description.depthEnabled ? description.depthFormat : DXGI_FORMAT_UNKNOWN;

    pipelineDescription.SampleDesc.Count = 1;

    const auto create = [&](ID3D12PipelineState** state)
    {
        return description.meshShader ? CreateMeshPipelineState(device, pipelineDescription, description, state) :
            device->CreateGraphicsPipelineState(&pipelineDescription, IID_PPV_ARGS(state));
    };

    {
        // M0c.5 diagnostics (ENGINE_STARTUP_TIMING): graphics pipeline creation on the startup timeline.
        const TransitionTiming::Scope creationTiming("CreateGraphicsPipelineState", 0.1, TransitionTiming::Startup);
        result = create(&m_pipelineState);
    }

    if (FAILED(result))
    {
        return false;
    }

    // Debug name from the shaders (one string at creation): GPU-based validation messages then name the draw's pipeline.
    const std::string pipelineName = "PSO " + firstShader->GetName() +
        " / " + (description.pixelShader ? description.pixelShader->GetName() : std::string());
    m_pipelineState->SetName(std::wstring(pipelineName.begin(), pipelineName.end()).c_str());

    // A negative-determinant model matrix reverses screen-space winding, so its outward faces arrive
    // counterclockwise. The variant differs only in the front-face winding.
    if (description.mirroredWindingVariant)
    {
        pipelineDescription.RasterizerState.FrontCounterClockwise = TRUE;
        result = create(&m_mirroredPipelineState);

        if (FAILED(result))
        {
            return false;
        }

        const std::string mirroredName = pipelineName + " (mirrored)";
        m_mirroredPipelineState->SetName(std::wstring(mirroredName.begin(), mirroredName.end()).c_str());
    }

    // F-08: the same pipeline for another render target 0 format.
    if (description.renderTarget0Variant != DXGI_FORMAT_UNKNOWN && description.renderTargets.count > 0 &&
        description.renderTarget0Variant != description.renderTargets.formats[0])
    {
        pipelineDescription.RTVFormats[0] = description.renderTarget0Variant;
        pipelineDescription.RasterizerState.FrontCounterClockwise = FALSE;
        result = create(&m_variantPipelineState);

        if (FAILED(result))
        {
            return false;
        }

        const std::string variantName = pipelineName + " (display variant)";
        m_variantPipelineState->SetName(std::wstring(variantName.begin(), variantName.end()).c_str());

        if (description.mirroredWindingVariant)
        {
            pipelineDescription.RasterizerState.FrontCounterClockwise = TRUE;
            result = create(&m_mirroredVariantPipelineState);

            if (FAILED(result))
            {
                return false;
            }
        }

        m_variantFormat = description.renderTarget0Variant;
    }

    return true;
}

void Pipeline::Shutdown()
{
    for (ID3D12PipelineState** state : {&m_variantPipelineState, &m_mirroredVariantPipelineState})
    {
        if (*state)
        {
            (*state)->Release();
            *state = nullptr;
        }
    }

    m_variantFormat = DXGI_FORMAT_UNKNOWN;

    if (m_mirroredPipelineState)
    {
        m_mirroredPipelineState->Release();

        m_mirroredPipelineState = nullptr;
    }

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

ID3D12PipelineState* Pipeline::Select(bool mirroredWinding, DXGI_FORMAT renderTarget0Format) const
{
    if (m_variantPipelineState && renderTarget0Format == m_variantFormat)
    {
        return mirroredWinding && m_mirroredVariantPipelineState ? m_mirroredVariantPipelineState : m_variantPipelineState;
    }

    return mirroredWinding && m_mirroredPipelineState ? m_mirroredPipelineState : m_pipelineState;
}

void Pipeline::Bind(ID3D12GraphicsCommandList* commandList, bool mirroredWinding, DXGI_FORMAT renderTarget0Format) const
{
    commandList->SetPipelineState(Select(mirroredWinding, renderTarget0Format));

    commandList->SetGraphicsRootSignature(m_rootSignature);
}

void Pipeline::BindTracked(ID3D12GraphicsCommandList* commandList, bool mirroredWinding, BindCache& cache) const
{
    ID3D12PipelineState* const pipelineState = mirroredWinding && m_mirroredPipelineState ? m_mirroredPipelineState : m_pipelineState;

    if(cache.commandList != commandList)
    {
        cache = BindCache{commandList, nullptr, nullptr};
    }

    if(cache.pipelineState != pipelineState)
    {
        commandList->SetPipelineState(pipelineState);
        cache.pipelineState = pipelineState;
    }

    if(cache.rootSignature != m_rootSignature)
    {
        commandList->SetGraphicsRootSignature(m_rootSignature);
        cache.rootSignature = m_rootSignature;
    }
}

ID3D12RootSignature* Pipeline::GetRootSignature() const
{
    return m_rootSignature;
}

void Pipeline::Swap(Pipeline& other) noexcept
{
    std::swap(m_rootSignature, other.m_rootSignature);
    std::swap(m_pipelineState, other.m_pipelineState);
    std::swap(m_mirroredPipelineState, other.m_mirroredPipelineState);
    std::swap(m_variantFormat, other.m_variantFormat);
    std::swap(m_variantPipelineState, other.m_variantPipelineState);
    std::swap(m_mirroredVariantPipelineState, other.m_mirroredVariantPipelineState);
}
