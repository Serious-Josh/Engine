#include "Renderer/Passes/DecalResolvePass.h"

#include "Core/Log.h"
#include "Debug/MemoryRegistry.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/Decals/DecalScene.h"
#include "Renderer/GBuffer.h"
#include "Renderer/Shader/ShaderLibrary.h"
#include "Renderer/UploadBuffer.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace
{
    constexpr D3D12_RESOURCE_STATES ShaderReadState =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr DXGI_FORMAT ScratchFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
    constexpr DXGI_FORMAT OcclusionFormat = DXGI_FORMAT_R8_UNORM;
    constexpr DXGI_FORMAT ExtrasFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    // SurfaceExtras' clear: the specular weight multiplier 1 (no decal), the spare channels 0.
    constexpr std::array<float, 4> ExtrasClear = {1.0f, 0.0f, 0.0f, 0.0f};
    constexpr unsigned int TileSize = 8;
    // The write-back's draw arguments before the resolve counts tiles: six vertices (one quad) per tile instance.
    constexpr std::uint32_t ResetArguments[4] = {6u, 0u, 0u, 0u};

    unsigned int TileCount(unsigned int pixels)
    {
        return (pixels + TileSize - 1) / TileSize;
    }

    bool CreateTableBuffer(ID3D12Device* device, DescriptorHeap& heap, Buffer& buffer, std::size_t stride, std::size_t count,
        const wchar_t* name)
    {
        if(!buffer.InitializeGPUWritable(device, stride * count) ||
            !buffer.CreateStructuredSRV(device, heap, static_cast<std::uint32_t>(stride)))
        {
            buffer.Shutdown();
            return false;
        }

        buffer.GetResource()->SetName(name);
        return true;
    }
}

bool DecalResolvePass::Initialize(ID3D12Device* device, ShaderLibrary& shaderLibrary, DescriptorHeap& resourceHeap,
    DescriptorHeap& rtvHeap)
{
    Shutdown();
    m_device = device;
    m_resourceHeap = &resourceHeap;
    m_rtvHeap = &rtvHeap;
    m_canvases.Initialize(device, resourceHeap);

    const Shader* resolveShader = shaderLibrary.Load({"DecalResolve.hlsl", "CSMain", ShaderStage::Compute});
    const Shader* vertexShader = shaderLibrary.Load({"DecalResolve.hlsl", "VSWriteBack", ShaderStage::Vertex});
    const Shader* pixelShader = shaderLibrary.Load({"DecalResolve.hlsl", "PSWriteBack", ShaderStage::Pixel});

    if(!device || !resolveShader || !vertexShader || !pixelShader)
    {
        Log::Error("Decal resolve: its shaders are unavailable.");
        return false;
    }

    ComputePipelineDescription resolveDescription;
    resolveDescription.computeShader = resolveShader;
    resolveDescription.rootParameters.push_back({RootParameterType::ConstantBuffer, 0, 0, D3D12_SHADER_VISIBILITY_ALL});
    // Phase P2: the ray tracing scene for the height-blend ray (t0), and the receivers' wrap sampler (s1).
    resolveDescription.rootParameters.push_back({RootParameterType::ShaderResource, 0, 0, D3D12_SHADER_VISIBILITY_ALL});
    resolveDescription.staticSamplers.push_back(PsrDenoiseMirrorSampler(0));
    resolveDescription.staticSamplers.push_back(PathTraceMaterialSampler(1));
    resolveDescription.persistentCache = true;

    PipelineDescription writeBackDescription;
    writeBackDescription.vertexShader = vertexShader;
    writeBackDescription.pixelShader = pixelShader;
    // The geometry pass's material, surface, geometric-normal and motion targets (Renderer::BeginGeometryPass's targets 0, 1,
    // 3 and 2).
    writeBackDescription.renderTargets.count = 4;
    writeBackDescription.renderTargets.formats[0] = GBuffer::MaterialFormat;
    writeBackDescription.renderTargets.formats[1] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    writeBackDescription.renderTargets.formats[2] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    writeBackDescription.renderTargets.formats[3] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    // The surface target keeps its material row (w); the geometric-normal target keeps its normal and lift scale (xyz); the
    // motion target keeps its motion (xyz) and takes the material AO (w).
    writeBackDescription.renderTargetWriteMasks[1] = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN |
        D3D12_COLOR_WRITE_ENABLE_BLUE;
    writeBackDescription.renderTargetWriteMasks[2] = D3D12_COLOR_WRITE_ENABLE_ALPHA;
    writeBackDescription.renderTargetWriteMasks[3] = D3D12_COLOR_WRITE_ENABLE_ALPHA;
    writeBackDescription.depthEnabled = false;
    writeBackDescription.cullMode = D3D12_CULL_MODE_NONE;
    writeBackDescription.rootParameters.push_back({RootParameterType::ConstantBuffer, 0, 0, D3D12_SHADER_VISIBILITY_ALL});

    D3D12_INDIRECT_ARGUMENT_DESC drawArgument{};
    drawArgument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
    D3D12_COMMAND_SIGNATURE_DESC signatureDescription{};
    signatureDescription.ByteStride = sizeof(D3D12_DRAW_ARGUMENTS);
    signatureDescription.NumArgumentDescs = 1;
    signatureDescription.pArgumentDescs = &drawArgument;

    if(!m_resolve.Initialize(device, resolveDescription) || !m_writeBack.Initialize(device, writeBackDescription) ||
        FAILED(device->CreateCommandSignature(&signatureDescription, nullptr, IID_PPV_ARGS(&m_drawSignature))))
    {
        Log::Error("Decal resolve: cannot create its pipelines.");
        Shutdown();
        return false;
    }

    return true;
}

void DecalResolvePass::ReleaseResources()
{
    m_records.Shutdown();
    m_materials.Shutdown();
    m_cells.Shutdown();
    m_dynamicCells.Shutdown();
    m_frame.Shutdown();
    m_uploadedFrame = GPUDecalFrame{};
    m_tileList.Shutdown();
    m_tileArguments.Shutdown();
    m_tileCapacity = 0;
    m_scratchMaterial.reset();
    m_scratchSurface.reset();
    m_scratchOcclusion.reset();
    m_extras.reset();
    m_extrasWritten = false;
    m_usesEmission = false;
    m_usesSpecular = false;
    m_usesHeightBlend = false;
    m_countedVisibleVersion = UINT64_MAX;
    m_retiredTargets.clear();
    m_retiredBuffers.clear();
    m_tablesSubmission = UINT64_MAX;
    m_materialRowsUploaded = 0;
}

void DecalResolvePass::Shutdown()
{
    ReleaseResources();

    if(m_drawSignature)
    {
        m_drawSignature->Release();
        m_drawSignature = nullptr;
    }

    m_writeBack.Shutdown();
    m_resolve.Shutdown();
    m_accumulation.Shutdown();
    m_canvases.Shutdown();
}

bool DecalResolvePass::EnsureAccumulation(ShaderLibrary& shaderLibrary)
{
    if(m_accumulation.IsInitialized())
    {
        return true;
    }

    return m_device && m_resourceHeap && m_accumulation.Initialize(m_device, shaderLibrary, *m_resourceHeap);
}

bool DecalResolvePass::HasWork(const DecalScene& scene) const
{
    return scene.HasDecals() || m_accumulation.HasWork() || m_canvases.HasWork() || m_vertexAmounts;
}

bool DecalResolvePass::EnsureTables(ID3D12Device* device)
{
    if(m_records.GetResource())
    {
        return true;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::CoreRenderer);
    const bool created =
        CreateTableBuffer(device, *m_resourceHeap, m_records, sizeof(GPUDecalRecord), DecalLimits::TableCapacity, L"Decal records") &&
        CreateTableBuffer(device, *m_resourceHeap, m_materials, sizeof(GPUDecalMaterial), DecalLimits::MaterialCapacity,
            L"Decal materials") &&
        CreateTableBuffer(device, *m_resourceHeap, m_cells, sizeof(GPUDecalCell), DecalLimits::HashSlotCount, L"Decal cells") &&
        CreateTableBuffer(device, *m_resourceHeap, m_dynamicCells, sizeof(GPUDecalCell), DecalLimits::DynamicHashSlotCount,
            L"Decal dynamic cells") &&
        CreateTableBuffer(device, *m_resourceHeap, m_frame, sizeof(GPUDecalFrame), 1, L"Decal frame") &&
        m_tileArguments.InitializeGPUWritable(device, sizeof(ResetArguments)) &&
        m_tileArguments.CreateRawUAV(device, *m_resourceHeap);

    if(!created)
    {
        Log::Error("Decal resolve: cannot create the decal tables.");
        ReleaseResources();
        return false;
    }

    m_tileArguments.GetResource()->SetName(L"Decal write-back arguments");
    m_tablesSubmission = UINT64_MAX;
    m_materialRowsUploaded = 0;
    m_uploadedFrame = GPUDecalFrame{};
    return true;
}

bool DecalResolvePass::EnsureScratch(ID3D12Device* device, unsigned int width, unsigned int height,
    std::uint64_t lastSubmissionFence)
{
    const std::uint32_t tiles = TileCount(width) * TileCount(height);

    if(m_scratchMaterial && m_scratchMaterial->GetWidth() == width && m_scratchMaterial->GetHeight() == height &&
        m_tileCapacity >= tiles)
    {
        return true;
    }

    // Targets and the tile list a submitted frame may still read retire until its fence.
    if(m_scratchMaterial)
    {
        m_retiredTargets.push_back({std::move(m_scratchMaterial), lastSubmissionFence});
        m_retiredTargets.push_back({std::move(m_scratchSurface), lastSubmissionFence});
        m_retiredTargets.push_back({std::move(m_scratchOcclusion), lastSubmissionFence});
    }

    if(m_tileList.GetResource() && m_tileCapacity < tiles)
    {
        m_retiredBuffers.push_back({std::move(m_tileList), lastSubmissionFence});
        m_tileList = Buffer{};
        m_tileCapacity = 0;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::CoreRenderer);
    m_scratchMaterial = std::make_unique<RenderTarget>();
    m_scratchSurface = std::make_unique<RenderTarget>();
    m_scratchOcclusion = std::make_unique<RenderTarget>();
    bool created = true;

    for(RenderTarget* target : {m_scratchMaterial.get(), m_scratchSurface.get()})
    {
        created = created && target->Initialize(device, width, height, ScratchFormat, *m_rtvHeap, *m_resourceHeap,
            {0.0f, 0.0f, 0.0f, 0.0f}, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) && target->CreateUAV(device);
    }

    created = created && m_scratchOcclusion->Initialize(device, width, height, OcclusionFormat, *m_rtvHeap, *m_resourceHeap,
        {1.0f, 0.0f, 0.0f, 0.0f}, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) && m_scratchOcclusion->CreateUAV(device);

    if(created && !m_tileList.GetResource())
    {
        created = m_tileList.InitializeGPUWritable(device, std::size_t{tiles} * sizeof(std::uint32_t)) &&
            m_tileList.CreateStructuredSRV(device, *m_resourceHeap, sizeof(std::uint32_t)) &&
            m_tileList.CreateStructuredUAV(device, *m_resourceHeap, sizeof(std::uint32_t));
        m_tileCapacity = created ? tiles : 0;
    }

    if(!created)
    {
        Log::Error("Decal resolve: cannot create its scratch targets.");
        m_scratchMaterial.reset();
        m_scratchSurface.reset();
        m_scratchOcclusion.reset();
        m_tileList.Shutdown();
        m_tileCapacity = 0;
        return false;
    }

    m_scratchMaterial->GetResource()->SetName(L"Decal scratch material");
    m_scratchSurface->GetResource()->SetName(L"Decal scratch surface");
    m_scratchOcclusion->GetResource()->SetName(L"Decal scratch occlusion");
    m_tileList.GetResource()->SetName(L"Decal write-back tiles");
    return true;
}

bool DecalResolvePass::EnsureExtras(ID3D12Device* device, unsigned int width, unsigned int height,
    std::uint64_t lastSubmissionFence)
{
    const bool fits = m_extras && m_extras->GetWidth() == width && m_extras->GetHeight() == height;

    if(m_extras && (!m_usesSpecular || !fits))
    {
        m_retiredTargets.push_back({std::move(m_extras), lastSubmissionFence});
    }

    if(!m_usesSpecular || fits)
    {
        return m_usesSpecular;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::CoreRenderer);
    m_extras = std::make_unique<RenderTarget>();

    if(!m_extras->Initialize(device, width, height, ExtrasFormat, *m_rtvHeap, *m_resourceHeap, ExtrasClear,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) || !m_extras->CreateUAV(device))
    {
        Log::Error("Decal resolve: cannot create the SurfaceExtras target; decal specular weights are not drawn.");
        m_extras.reset();
        return false;
    }

    m_extras->GetResource()->SetName(L"Decal SurfaceExtras");
    return true;
}

void DecalResolvePass::CountChannelUse(const DecalScene& scene, std::span<const GPUDecalMaterial> materials)
{
    m_usesEmission = false;
    m_usesSpecular = false;
    m_usesHeightBlend = false;

    // Bounded by the material table (1,024 rows), and only when the visible set or a row changed.
    for(std::uint32_t row = 0; row < materials.size(); ++row)
    {
        if(scene.VisibleCountOfRow(row) == 0)
        {
            continue;
        }

        const std::uint32_t flags = materials[row].flags;
        m_usesEmission = m_usesEmission || (flags & GpuDecalMaterialFlags::Emission) != 0;
        m_usesSpecular = m_usesSpecular || (flags & GpuDecalMaterialFlags::Specular) != 0;
        m_usesHeightBlend = m_usesHeightBlend || (flags & GpuDecalMaterialFlags::HeightBlend) != 0;
    }

    m_countedVisibleVersion = scene.VisibleVersion();
}

void DecalResolvePass::AssumeDecayed(std::uint64_t lastSubmissionFence)
{
    // Buffers decay to COMMON at the end of every ExecuteCommandLists: after a submission since the last use, start from there.
    if(lastSubmissionFence == m_tablesSubmission)
    {
        return;
    }

    for(Buffer* buffer : {&m_records, &m_materials, &m_cells, &m_dynamicCells, &m_tileList, &m_tileArguments})
    {
        if(buffer->GetResource())
        {
            buffer->AssumeDecayedToCommon();
        }
    }

    m_tablesSubmission = lastSubmissionFence;
}

void DecalResolvePass::CollectRetired(std::uint64_t completedFence)
{
    std::erase_if(m_retiredTargets, [completedFence](const RetiredTarget& retired)
    {
        return retired.fence <= completedFence;
    });
    std::erase_if(m_retiredBuffers, [completedFence](const RetiredBuffer& retired)
    {
        return retired.fence <= completedFence;
    });
}

bool DecalResolvePass::CopyRuns(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer, Buffer& destination,
    const void* source, std::size_t stride, std::span<const std::uint32_t> indices)
{
    const auto* bytes = static_cast<const std::byte*>(source);

    for(std::size_t index = 0; index < indices.size();)
    {
        std::size_t end = index + 1;

        while(end < indices.size() && indices[end] == indices[end - 1] + 1)
        {
            ++end;
        }

        const std::size_t first = indices[index];
        const std::size_t count = indices[end - 1] + 1 - first;
        UploadLocation location;

        if(uploadBuffer.Allocate(bytes + first * stride, count * stride, 16, location) == 0)
        {
            return false;
        }

        commandList->CopyBufferRegion(destination.GetResource(), first * stride, location.resource, location.offset,
            count * stride);
        index = end;
    }

    return true;
}

bool DecalResolvePass::Upload(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer, DecalScene& scene,
    std::span<const GPUDecalMaterial> materials, std::span<const std::uint32_t> dirtyMaterialRows,
    std::uint64_t lastSubmissionFence, std::uint64_t completedFence)
{
    CollectRetired(completedFence);

    if(!commandList || !IsInitialized() || !EnsureTables(m_device))
    {
        return false;
    }

    AssumeDecayed(lastSubmissionFence);
    // Paint canvases: their copies, and their decals listed or removed, before the scene's changed records are taken.
    m_canvases.Record(commandList, uploadBuffer, scene, lastSubmissionFence, completedFence);
    std::vector<std::uint32_t> records;
    std::vector<std::uint32_t> cells;
    scene.TakeDirtyRecords(records);
    scene.Cells().TakeDirtySlots(cells);
    std::vector<std::uint32_t> dynamicCells;
    scene.DynamicCells().TakeDirtySlots(dynamicCells);
    const std::size_t materialRows = (std::min<std::size_t>)(materials.size(), DecalLimits::MaterialCapacity);

    // Rows past the previous upload are new: copied whether or not the caller listed them.
    std::vector<std::uint32_t> rows;

    for(const std::uint32_t row : dirtyMaterialRows)
    {
        if(row < materialRows)
        {
            rows.push_back(row);
        }
    }

    for(std::uint32_t row = m_materialRowsUploaded; row < materialRows; ++row)
    {
        rows.push_back(row);
    }

    std::sort(rows.begin(), rows.end());
    rows.erase(std::unique(rows.begin(), rows.end()), rows.end());

    if(!rows.empty() || scene.VisibleVersion() != m_countedVisibleVersion)
    {
        CountChannelUse(scene, materials.first(materialRows));
    }

    // Phase P4: the accumulation volume's copies and apply jobs, before the frame element names its tables.
    if(m_accumulation.IsInitialized())
    {
        m_accumulation.Record(commandList, uploadBuffer, lastSubmissionFence, completedFence);
    }

    bool copied = UploadFrame(commandList, uploadBuffer, scene);

    if(!records.empty())
    {
        m_records.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
        copied = CopyRuns(commandList, uploadBuffer, m_records, scene.Records().data(), sizeof(GPUDecalRecord), records);
    }

    if(copied && !cells.empty())
    {
        m_cells.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
        copied = CopyRuns(commandList, uploadBuffer, m_cells, scene.Cells().Slots().data(), sizeof(GPUDecalCell), cells);
    }

    if(copied && !dynamicCells.empty())
    {
        m_dynamicCells.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
        copied = CopyRuns(commandList, uploadBuffer, m_dynamicCells, scene.DynamicCells().Slots().data(), sizeof(GPUDecalCell),
            dynamicCells);
    }

    if(copied && !rows.empty())
    {
        m_materials.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
        copied = CopyRuns(commandList, uploadBuffer, m_materials, materials.data(), sizeof(GPUDecalMaterial), rows);
    }

    m_materialRowsUploaded = static_cast<std::uint32_t>(materialRows);

    // Every table readable by every stage: the ray-traced tiers and forward glass read them after the resolve.
    m_records.Transition(commandList, ShaderReadState);
    m_materials.Transition(commandList, ShaderReadState);
    m_cells.Transition(commandList, ShaderReadState);
    m_dynamicCells.Transition(commandList, ShaderReadState);
    m_frame.Transition(commandList, ShaderReadState);

    if(!copied)
    {
        Log::Error("Decal resolve: the frame's upload space ran out; the decal tables are re-sent whole next frame.");
        // Nothing partial stays: every record, slot and row is sent again.
        m_materialRowsUploaded = 0;
        m_uploadedFrame = GPUDecalFrame{};
        return false;
    }

    return true;
}

bool DecalResolvePass::UploadFrame(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer, const DecalScene& scene)
{
    GPUDecalFrame frame;
    frame.recordBufferIndex = m_records.GetDescriptorIndex();
    frame.materialBufferIndex = m_materials.GetDescriptorIndex();
    frame.cellBufferIndex = m_cells.GetDescriptorIndex();
    frame.hashMask = DecalLimits::HashSlotCount - 1u;
    frame.maximumProbe = (std::max)(scene.Cells().GetStatistics().maximumProbe, 1u);
    frame.decalCount = static_cast<std::uint32_t>(scene.Count());
    frame.receiverGroups = scene.ReceiverGroups();
    frame.dynamicCellBufferIndex = m_dynamicCells.GetDescriptorIndex();
    frame.dynamicHashMask = scene.DynamicCells().SlotCount() - 1u;
    frame.dynamicMaximumProbe = scene.DynamicCount() != 0 ? (std::max)(scene.DynamicCells().GetStatistics().maximumProbe, 1u) :
        0u;

    if(m_accumulation.HasBricks())
    {
        frame.accumulationPoolIndex = m_accumulation.PoolIndex();
        frame.accumulationHashIndex = m_accumulation.HashIndex();
        frame.accumulationMaximumProbe = (std::max)(m_accumulation.MaximumProbe(), 1u);
        frame.accumulationHashMask = AccumulationVolume::HashSlotCount - 1u;
    }

    frame.vertexAmounts = m_vertexAmounts ? 1u : 0u;
    // p5-emissive-lights: a path's last hit (where no surface is built) still adds emissive decals' glow when some emit.
    frame.emittingDecals = m_usesEmission ? 1u : 0u;

    if(std::memcmp(&frame, &m_uploadedFrame, sizeof(frame)) == 0)
    {
        return true;
    }

    UploadLocation source;

    if(uploadBuffer.Allocate(&frame, sizeof(frame), 16, source) == 0)
    {
        return false;
    }

    m_frame.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
    commandList->CopyBufferRegion(m_frame.GetResource(), 0, source.resource, source.offset, sizeof(frame));
    m_uploadedFrame = frame;
    return true;
}

bool DecalResolvePass::Execute(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer, GBuffer& gBuffer,
    const DecalScene& scene, const FrameCamera& camera, const FrameOutputs& outputs, std::uint32_t materialTableIndex,
    std::uint64_t lastSubmissionFence, std::uint64_t completedFence)
{
    RenderTarget& material = gBuffer.GetMaterial();
    RenderTarget& surface = gBuffer.GetSurface();
    RenderTarget& geometricNormal = gBuffer.GetGeometricNormal();
    RenderTarget& motion = gBuffer.GetMotion();
    const unsigned int width = material.GetWidth();
    const unsigned int height = material.GetHeight();
    m_extrasWritten = false;
    CollectRetired(completedFence);

    if(!commandList || !IsInitialized() || !(scene.HasDecals() || m_accumulation.HasBricks() || m_vertexAmounts) || !m_records.GetResource() ||
        width == 0 || height == 0 ||
        !EnsureScratch(m_device, width, height, lastSubmissionFence))
    {
        return false;
    }

    AssumeDecayed(lastSubmissionFence);

    // Phase P2: SurfaceExtras starts each frame at its clear value; the resolve writes only the pixels decals dull.
    const bool extras = EnsureExtras(m_device, width, height, lastSubmissionFence);

    if(extras)
    {
        m_extras->Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
        commandList->ClearRenderTargetView(m_extras->GetRTV(), ExtrasClear.data(), 0, nullptr);
        m_extras->Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }

    // Stage 1: no tiles yet.
    UploadLocation argumentsSource;

    if(uploadBuffer.Allocate(ResetArguments, sizeof(ResetArguments), 16, argumentsSource) == 0)
    {
        return false;
    }

    m_tileArguments.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
    commandList->CopyBufferRegion(m_tileArguments.GetResource(), 0, argumentsSource.resource, argumentsSource.offset,
        sizeof(ResetArguments));

    // Stage 2: the constants.
    DecalResolveConstants constants{};
    std::memcpy(constants.inverseCameraRelativeViewProjection, &camera.inverseCameraRelativeViewProjection.m[0][0],
        sizeof(constants.inverseCameraRelativeViewProjection));
    constants.cameraPosition[0] = camera.position.x;
    constants.cameraPosition[1] = camera.position.y;
    constants.cameraPosition[2] = camera.position.z;
    constants.recordBufferIndex = m_records.GetDescriptorIndex();
    constants.materialBufferIndex = m_materials.GetDescriptorIndex();
    constants.cellBufferIndex = m_cells.GetDescriptorIndex();
    constants.hashMask = DecalLimits::HashSlotCount - 1u;
    constants.maximumProbe = (std::max)(scene.Cells().GetStatistics().maximumProbe, 1u);
    constants.dynamicCellBufferIndex = m_dynamicCells.GetDescriptorIndex();
    constants.dynamicHashMask = scene.DynamicCells().SlotCount() - 1u;
    constants.dynamicMaximumProbe = scene.DynamicCount() != 0 ?
        (std::max)(scene.DynamicCells().GetStatistics().maximumProbe, 1u) : 0u;
    constants.resolution[0] = width;
    constants.resolution[1] = height;
    constants.depthIndex = gBuffer.GetDepth().GetSRVIndex();
    constants.gBufferMaterialIndex = material.GetSRVIndex();
    constants.gBufferSurfaceIndex = surface.GetSRVIndex();
    constants.gBufferGeometricNormalIndex = geometricNormal.GetSRVIndex();
    constants.materialTableIndex = materialTableIndex;
    constants.outputMaterialIndex = m_scratchMaterial->GetUAVIndex();
    constants.outputSurfaceIndex = m_scratchSurface->GetUAVIndex();
    constants.tileListIndex = m_tileList.GetUAVDescriptorIndex();
    constants.tileArgumentsIndex = m_tileArguments.GetUAVDescriptorIndex();
    constants.textureMipBias = camera.textureMipBias;
    constants.scratchMaterialIndex = m_scratchMaterial->GetSRVIndex();
    constants.scratchSurfaceIndex = m_scratchSurface->GetSRVIndex();
    constants.gBufferMotionIndex = motion.GetSRVIndex();
    constants.outputOcclusionIndex = m_scratchOcclusion->GetUAVIndex();
    constants.scratchOcclusionIndex = m_scratchOcclusion->GetSRVIndex();
    constants.extrasOutputIndex = extras ? m_extras->GetUAVIndex() : 0xFFFFFFFFu;
    constants.emissionOutputIndex = outputs.emissionIndex;
    constants.emissionRenderScale = outputs.emissionRenderScale;
    constants.instanceDataIndex = outputs.instanceDataIndex;
    constants.heightBlendEnabled = m_usesHeightBlend && outputs.topLevel != 0 && outputs.instanceDataIndex != 0xFFFFFFFFu ?
        1u : 0u;
    constants.debugFlags = outputs.drawMode;
    constants.vertexColorIndex = m_vertexAmounts ? outputs.vertexColorIndex : 0xFFFFFFFFu;

    if(m_accumulation.HasBricks())
    {
        constants.accumulationPoolIndex = m_accumulation.PoolIndex();
        constants.accumulationHashIndex = m_accumulation.HashIndex();
        constants.accumulationMaximumProbe = (std::max)(m_accumulation.MaximumProbe(), 1u);
        constants.accumulationHashMask = AccumulationVolume::HashSlotCount - 1u;
    }
    const D3D12_GPU_VIRTUAL_ADDRESS resolveConstants = uploadBuffer.Allocate(&constants, sizeof(constants),
        D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    // The write-back's vertex shader reads the tile list through its shader-resource view.
    constants.tileListIndex = m_tileList.GetDescriptorIndex();
    const D3D12_GPU_VIRTUAL_ADDRESS writeBackConstants = uploadBuffer.Allocate(&constants, sizeof(constants),
        D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    if(resolveConstants == 0 || writeBackConstants == 0)
    {
        return false;
    }

    // Stage 3: classify and resolve into the scratch targets.
    const D3D12_RESOURCE_STATES previousStates[4] = {material.GetState(), surface.GetState(), geometricNormal.GetState(),
        motion.GetState()};
    const D3D12_RESOURCE_STATES previousDepthState = gBuffer.GetDepth().GetState();
    material.Transition(commandList, ShaderReadState);
    surface.Transition(commandList, ShaderReadState);
    geometricNormal.Transition(commandList, ShaderReadState);
    motion.Transition(commandList, ShaderReadState);
    gBuffer.GetDepth().Transition(commandList, ShaderReadState);
    m_records.Transition(commandList, ShaderReadState);
    m_materials.Transition(commandList, ShaderReadState);
    m_cells.Transition(commandList, ShaderReadState);
    m_dynamicCells.Transition(commandList, ShaderReadState);
    m_tileList.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_tileArguments.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_scratchMaterial->Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_scratchSurface->Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_scratchOcclusion->Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    m_resolve.Bind(commandList);
    commandList->SetComputeRootConstantBufferView(0, resolveConstants);
    // Read only when heightBlendEnabled (a null view is never touched).
    commandList->SetComputeRootShaderResourceView(1, outputs.topLevel);
    commandList->Dispatch(TileCount(width), TileCount(height), 1);

    if(extras)
    {
        m_extras->Transition(commandList, ShaderReadState);
        m_extrasWritten = true;
    }

    // Stage 4: the changed tiles back into the G-buffer.
    m_tileList.Transition(commandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    m_tileArguments.Transition(commandList, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    m_scratchMaterial->Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    m_scratchSurface->Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    m_scratchOcclusion->Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    material.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
    surface.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
    geometricNormal.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
    motion.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);

    const D3D12_CPU_DESCRIPTOR_HANDLE targets[] = {material.GetRTV(), surface.GetRTV(), geometricNormal.GetRTV(),
        motion.GetRTV()};
    const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
    const D3D12_RECT scissor{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
    commandList->OMSetRenderTargets(4, targets, FALSE, nullptr);
    commandList->RSSetViewports(1, &viewport);
    commandList->RSSetScissorRects(1, &scissor);
    m_writeBack.Bind(commandList);
    commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    commandList->SetGraphicsRootConstantBufferView(0, writeBackConstants);
    commandList->ExecuteIndirect(m_drawSignature, 1, m_tileArguments.GetResource(), 0, nullptr, 0);
    commandList->OMSetRenderTargets(0, nullptr, FALSE, nullptr);

    material.Transition(commandList, previousStates[0]);
    surface.Transition(commandList, previousStates[1]);
    geometricNormal.Transition(commandList, previousStates[2]);
    motion.Transition(commandList, previousStates[3]);
    gBuffer.GetDepth().Transition(commandList, previousDepthState);
    return true;
}

std::uint64_t DecalResolvePass::ResidentBytes() const
{
    std::uint64_t bytes = 0;

    if(m_records.GetResource())
    {
        bytes += std::uint64_t{sizeof(GPUDecalRecord)} * DecalLimits::TableCapacity +
            std::uint64_t{sizeof(GPUDecalMaterial)} * DecalLimits::MaterialCapacity +
            std::uint64_t{sizeof(GPUDecalCell)} * DecalLimits::HashSlotCount + sizeof(GPUDecalFrame);
    }

    if(m_accumulation.IsInitialized())
    {
        bytes += Accumulation::PoolBytes + std::uint64_t{AccumulationVolume::HashSlotCount} * 16u;
    }

    if(m_scratchMaterial)
    {
        bytes += std::uint64_t{m_scratchMaterial->GetWidth()} * m_scratchMaterial->GetHeight() * (8u * 2u + 1u) +
            std::uint64_t{m_tileCapacity} * sizeof(std::uint32_t);
    }

    if(m_extras)
    {
        bytes += std::uint64_t{m_extras->GetWidth()} * m_extras->GetHeight() * 4u;
    }

    return bytes;
}
