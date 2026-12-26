#include "Renderer/Renderer.h"
#include "SceneDepth.h"
#include "Renderer/Displacement/DisplacementPass.h"
#include "Renderer/Vertex.h"

#include "Core/Log.h"
#include "Debug/MemoryRegistry.h"

#include <string>

// Editor view modes (EditorViewMode.h). Unlit and the wireframes draw the frame's G-buffer draws again (RecordGeometryDraws
// keeps them in m_viewModeDraws, after level selection and the displacement split) at the output extent with the unjittered
// camera, into the display-encoded final image after tone mapping, against a depth buffer of their own:
//   Unlit: Triangle.hlsl's PSUnlit* (the G-buffer's own resolve, base color + emission color), depth tested and written.
//   Wireframe / Shaded Wireframe: a depth prepass of the same triangles (pushed back by a depth bias), then their edges
//   (D3D12_FILL_MODE_WIREFRAME) tested LESS_EQUAL against it, so hidden lines stay hidden. Forward (glass) and path-traced
//   glass draws get edges too, but do not hide what is behind them.
// Displaced patches go through DisplacementPass::RecordViewModeDraws (the patches selected for this frame's G-buffer).

namespace
{
    // Wireframe's plain background (display-encoded), a dark grey like Unity's.
    constexpr float WireframeBackground[4] = {0.19f, 0.19f, 0.2f, 1.0f};

    constexpr const char* UnlitPixelShaders[] = {"PSUnlit", "PSUnlitParallax", "PSUnlitMasked", "PSUnlitParallaxMasked",
        "PSUnlitTwoSided", "PSUnlitParallaxTwoSided", "PSUnlitMaskedTwoSided", "PSUnlitParallaxMaskedTwoSided"};

    // DisplacementPass's mode numbering (RecordViewModeDraws): 0 depth prepass, 1 Unlit, 2 Wireframe, 3 Shaded Wireframe.
    constexpr unsigned int ModeDepth = 0u;
    constexpr unsigned int ModeUnlit = 1u;
    constexpr unsigned int ModeWireframe = 2u;
    constexpr unsigned int ModeShadedWireframe = 3u;
}

bool Renderer::EnsureViewModePipelines(unsigned int mode)
{
    if(m_viewModePipelinesTried[mode])
    {
        return m_viewModePipelines[mode][0].IsInitialized();
    }

    m_viewModePipelinesTried[mode] = true;
    const MemoryCategoryScope memoryScope(MemoryCategory::Editor);
    const Shader* vertexShader = m_shaderLibrary.Load({"Triangle.hlsl", "VSMain", ShaderStage::Vertex});
    const VertexLayout vertexLayout = CreatePackedVertexLayout();
    bool created = vertexShader != nullptr;

    for(unsigned int variant = 0; created && variant < GeometryVariantCount; ++variant)
    {
        const bool twoSided = (variant & GeometryVariantTwoSided) != 0u;
        const char* pixel = mode == ModeDepth ? "PSViewModeDepth" : mode == ModeUnlit ? UnlitPixelShaders[variant] :
            mode == ModeWireframe ? "PSWireframe" : "PSWireframeShaded";
        PipelineDescription description{};
        description.sampler = MaterialSamplerDescription();
        description.vertexShader = vertexShader;
        description.pixelShader = m_shaderLibrary.Load({"Triangle.hlsl", pixel, ShaderStage::Pixel});
        description.vertexLayout = &vertexLayout;
        // As the G-buffer pipelines (InitializeGeometryVariantPipeline): MaterialConstants, CameraConstants, ObjectConstants.
        description.rootParameters.push_back({RootParameterType::Constants, 0, GeometryCulling::MaterialRootConstants,
            D3D12_SHADER_VISIBILITY_ALL});
        description.rootParameters.push_back({RootParameterType::ConstantBuffer, 1, 0, D3D12_SHADER_VISIBILITY_ALL});
        description.rootParameters.push_back({RootParameterType::ConstantBuffer, 2, 0, D3D12_SHADER_VISIBILITY_ALL});
        description.depthEnabled = true;
        description.depthFormat = DXGI_FORMAT_D32_FLOAT;
        description.mirroredWindingVariant = true;
        description.cullMode = twoSided || mode >= ModeWireframe ? D3D12_CULL_MODE_NONE : D3D12_CULL_MODE_BACK;

        if(mode == ModeDepth)
        {
            description.depthBias = -8;
            description.slopeScaledDepthBias = -1.5f;
            description.depthBiasClamp = -0.01f;
        }
        else
        {
            description.renderTargets.count = 1;
            description.renderTargets.formats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    // F-08: the display image is FP16 while HDR output runs.
    description.renderTarget0Variant = DXGI_FORMAT_R16G16B16A16_FLOAT;
        }

        if(mode >= ModeWireframe)
        {
            description.fillMode = D3D12_FILL_MODE_WIREFRAME;
            description.depthComparison = SceneDepth::NearerOrEqual;
            description.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
            description.alphaBlend = mode == ModeShadedWireframe;
        }

        created = description.pixelShader && m_viewModePipelines[mode][variant].Initialize(m_graphicsDevice.GetDevice(),
            description);
    }

    if(!created)
    {
        Log::Warning("Editor view mode " + std::to_string(mode) + " pipelines are unavailable.");

        for(Pipeline& pipeline : m_viewModePipelines[mode])
        {
            pipeline.Shutdown();
        }
    }

    return created;
}

unsigned int Renderer::ViewModeGeometryVariant(const Pipeline* pipeline) const
{
    for(unsigned int variant = 0; variant < GeometryVariantCount; ++variant)
    {
        if(pipeline == &m_geometryVariantPipelines[variant] || pipeline == &m_geometryMeshPipelines[variant] ||
            pipeline == &m_geometryWindPipelines[variant])
        {
            return variant;
        }
    }

    // A material's own pipeline is variant 0.
    return 0u;
}

void Renderer::RecordViewMode(ID3D12GraphicsCommandList* commandList, EditorViewMode viewMode,
    const CameraConstants& cameraConstants)
{
    const unsigned int lineMode = viewMode == EditorViewMode::Wireframe ? ModeWireframe : ModeShadedWireframe;
    const bool unlit = viewMode == EditorViewMode::Unlit;

    if(unlit ? !EnsureViewModePipelines(ModeUnlit) : !EnsureViewModePipelines(ModeDepth) || !EnsureViewModePipelines(lineMode))
    {
        return;
    }

    if(!m_viewModeDepth.GetResource())
    {
        const MemoryCategoryScope memoryScope(MemoryCategory::Editor);

        if(!m_viewModeDepth.Initialize(m_graphicsDevice.GetDevice(), m_outputWidth, m_outputHeight, m_dsvDescriptorHeap,
            m_resourceDescriptorHeap))
        {
            m_viewModeDepth.Shutdown();
            Log::Warning("Editor view mode depth buffer could not be created.");
            return;
        }
    }

    // The output extent's camera, without jitter (as the forward pass after upscaling draws).
    CameraConstants camera = cameraConstants;
    camera.viewProjection = camera.unjitteredViewProjection;
    camera.textureMipBias = 0.0f;
    camera.psrEligibility = 0u;
    camera.primarySurfaceLiftScale = 0u;
    const D3D12_GPU_VIRTUAL_ADDRESS cameraAddress = m_uploadBuffer.Allocate(&camera, sizeof(CameraConstants),
        D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    if(cameraAddress == 0)
    {
        return;
    }

    ID3D12DescriptorHeap* heaps[] = {m_resourceDescriptorHeap.GetHeap()};
    commandList->SetDescriptorHeaps(1, heaps);
    const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(m_outputWidth), static_cast<float>(m_outputHeight), 0.0f, 1.0f};
    const D3D12_RECT scissor{0, 0, static_cast<LONG>(m_outputWidth), static_cast<LONG>(m_outputHeight)};
    commandList->RSSetViewports(1, &viewport);
    commandList->RSSetScissorRects(1, &scissor);
    commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    m_finalSceneColor.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
    m_viewModeDepth.Transition(commandList, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    const D3D12_CPU_DESCRIPTOR_HANDLE color = m_finalSceneColor.GetRTV();
    const D3D12_CPU_DESCRIPTOR_HANDLE depth = m_viewModeDepth.GetDSV();
    commandList->ClearDepthStencilView(depth, D3D12_CLEAR_FLAG_DEPTH, SceneDepth::Far, 0, 0, nullptr);

    if(viewMode == EditorViewMode::Wireframe)
    {
        commandList->ClearRenderTargetView(color, WireframeBackground, 0, nullptr);
    }

    const auto draw = [&](const PreparedDraw& prepared, unsigned int mode)
    {
        m_viewModePipelines[mode][ViewModeGeometryVariant(prepared.pipeline)].Bind(commandList, prepared.mirrored, m_finalSceneColor.GetFormat());
        commandList->SetGraphicsRoot32BitConstants(0, GeometryCulling::MaterialRootConstants, prepared.rootConstants, 0);
        commandList->SetGraphicsRootConstantBufferView(1, cameraAddress);
        commandList->SetGraphicsRootConstantBufferView(2, prepared.objectConstants);
        BindDrawGeometry(commandList, prepared.geometry);

        if(prepared.geometry.indexed)
        {
            commandList->DrawIndexedInstanced(prepared.rangeCount, 1, prepared.firstIndex, 0, 0);
        }
        else
        {
            commandList->DrawInstanced(prepared.rangeCount, 1, prepared.firstIndex, 0);
        }
    };

    const auto drawDisplaced = [&](unsigned int mode)
    {
        if(m_displacementPass.IsInitialized())
        {
            m_displacementPass.RecordViewModeDraws(commandList, m_graphicsDevice.GetDevice(), m_gpuProfilerFrameSerial, mode,
                cameraAddress, m_finalSceneColor.GetFormat(), DXGI_FORMAT_D32_FLOAT);
        }
    };

    if(unlit)
    {
        commandList->OMSetRenderTargets(1, &color, FALSE, &depth);

        for(const PreparedDraw& prepared : m_viewModeDraws)
        {
            draw(prepared, ModeUnlit);
        }

        drawDisplaced(ModeUnlit);
        return;
    }

    // Hidden lines: the opaque triangles' depth first, with no color target.
    commandList->OMSetRenderTargets(0, nullptr, FALSE, &depth);

    for(const PreparedDraw& prepared : m_viewModeDraws)
    {
        draw(prepared, ModeDepth);
    }

    drawDisplaced(ModeDepth);
    commandList->OMSetRenderTargets(1, &color, FALSE, &depth);

    for(const PreparedDraw& prepared : m_viewModeDraws)
    {
        draw(prepared, lineMode);
    }

    drawDisplaced(lineMode);

    for(const PreparedDraw& prepared : m_pathTracedGlassDraws)
    {
        draw(prepared, lineMode);
    }

    for(const ForwardDraw& forward : m_forwardDraws)
    {
        // Matter MP0: particle volumes have no mesh.
        if(forward.matterVolume >= 0)
        {
            continue;
        }

        draw(forward.prepared, lineMode);
    }
}
