#include "Renderer/Preview/MaterialPreviewRenderer.h"
#include "Renderer/Preview/ThumbnailFrameBudget.h"
#include "assets/ContentDigestCache.h"
#include "Renderer/ColorSpace.h"
#include "Debug/MemoryRegistry.h"

#include "Core/Log.h"
#include "Debug/MaterialThumbnailDiagnostics.h"
#include "Debug/MeshThumbnailDiagnostics.h"
#include "Renderer/Geometry/SphereGenerator.h"
#include "Renderer/ResourceUploader.h"
#include "Renderer/TangentGenerator.h"
#include "Renderer/Vertex.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/Shader/ShaderLibrary.h"
#include "Math/Matrix4.h"
#include "assets/ProjectAssetResolver.h"
#include "assets/MaterialAssetSerializer.h"
#include "Renderer/Material.h"
#include "Scene/MaterialParameterPropagation.h"
#include "Scene/PhotometricUnits.h"
#include "assets/CookedSurface.h"

#include <functional>
#include <exception>
#include <algorithm>
#include <utility>
#include <cstring>
#include <stdexcept>
#include <nlohmann/json.hpp>
#include <cmath>
#include <limits>


namespace
{
    // How long a displayed saved-material thumbnail stays trusted before its fingerprint is checked again (stat-based).
    // Staging a thumbnail texture upload may take; thumbnail textures are at most about 1k texels.
    constexpr size_t ThumbnailUploadStagingBytes = 64ull * 1024 * 1024;
    // Thumbnail textures that render jobs may hold at once while waiting for the rest of theirs: always below the thumbnail
    // texture capacity, so the oldest job can always complete its set.
    constexpr size_t ThumbnailJobTextureAllowance = 28;

    // The previewed material's fields the Legacy preview shading reads (MaterialPreview.hlsl
    // PreviewMaterialConstants): the full OpenPBR GPUMaterial does not fit the 64-DWORD root signature beside the 36
    // geometry DWORDs.
    struct PreviewMaterialConstants
    {
        float baseColor[3];
        unsigned int textureIndex;

        float roughness;
        float metallic;
        float baseWeight;
        float diffuseRoughness;

        float dielectricF0;
        unsigned int roughnessTextureIndex;
        unsigned int metallicTextureIndex;
        unsigned int normalTextureIndex;

        unsigned int armTextureIndex;
        // Subsurface (P-13): the subsurface color texture (UINT_MAX for none). Its DWORD was preferARM, which now rides in
        // surfaceDetailMode's top bit (the constants are at the 64-DWORD root signature limit).
        unsigned int subsurfaceTextureIndex;
        unsigned int aoTextureIndex;
        // The surface detail mode (bits 0-7); bits 29-30: the wall texture (MaterialWallTexture); bit 31: preferARM.
        unsigned int surfaceDetailMode;

        unsigned int heightTextureIndex;
        float heightScale;
        float heightBias;
        // Subsurface (P-13): the reflected subsurface albedo (10-bit unorm per channel, bits 0-29), bit 30 the base color
        // texture tints the subsurface color, bit 31 the material has subsurface (0 without).
        unsigned int subsurfaceReflection;

        unsigned int opacityTextureIndex;
        float opacityCutoff;
        float geometryOpacity;
        unsigned int opacityFlags;

        // Forward transparency F0: emission at the reference exposure's render scale (0 for materials that do not
        // emit) and its texture.
        float emission[3];
        unsigned int emissionTextureIndex;

        // The texture coordinate transform (GPUMaterial::uvTransform).
        float uvTransform[4];
    };

    constexpr unsigned int PreviewMaterialConstantCount = sizeof(PreviewMaterialConstants) / sizeof(unsigned int);
    static_assert(sizeof(PreviewMaterialConstants) == 32 * sizeof(unsigned int));

    PreviewMaterialConstants MakePreviewMaterialConstants(const GPUMaterial& material)
    {
        PreviewMaterialConstants constants{};

        for(size_t component = 0; component < 3; ++component)
        {
            constants.baseColor[component] = material.baseColor[component];
        }

        constants.textureIndex = material.textureIndex;
        constants.roughness = material.roughness;
        constants.metallic = material.metallic;
        constants.baseWeight = material.baseWeight;
        constants.diffuseRoughness = material.diffuseRoughness;
        constants.dielectricF0 = material.dielectricF0;
        constants.roughnessTextureIndex = material.roughnessTextureIndex;
        constants.metallicTextureIndex = material.metallicTextureIndex;
        constants.normalTextureIndex = material.normalTextureIndex;
        constants.armTextureIndex = material.armTextureIndex;
        constants.subsurfaceTextureIndex = material.subsurfaceTextureIndex;
        constants.aoTextureIndex = material.aoTextureIndex;
        constants.surfaceDetailMode = (material.surfaceDetailMode & 0xFFu) |
            (((material.layerFlags & GpuMaterialLayerFlags::WallTextureMask) >> GpuMaterialLayerFlags::WallTextureShift) << 29u) |
            (material.preferARM != 0u ? 0x80000000u : 0u);
        constants.heightTextureIndex = material.heightTextureIndex;
        constants.heightScale = material.heightScale;
        constants.heightBias = material.heightBias;
        constants.opacityTextureIndex = material.opacityTextureIndex;
        constants.opacityCutoff = material.opacityCutoff;
        constants.geometryOpacity = material.geometryOpacity;
        constants.opacityFlags = material.opacityFlags;

        // The studio is lit at the default reference exposure: emission (nits) is stored at its render scale, as the
        // scene's lights are.
        if((material.lobeFlags & GpuMaterialLobeFlags::Emission) != 0u)
        {
            const float renderScale = float(Photometry::RenderScale(Photometry::DefaultReferenceEV100));

            for(size_t component = 0; component < 3; ++component)
            {
                constants.emission[component] = material.emission[component] * renderScale;
            }
        }

        constants.emissionTextureIndex = material.emissionTextureIndex;
        std::copy(std::begin(material.uvTransform), std::end(material.uvTransform), constants.uvTransform);

        // Subsurface (P-13): thumbnails show the front (reflected) diffuse color, MaterialSubsurfaceFrontColor:
        // (1 - w) base color x base texture plus the reflected subsurface albedo x the subsurface color texture (also x
        // the base texture when the material tints by it). baseColor carries (1 - w) base color; the shader adds the rest.
        if((material.lobeFlags & GpuMaterialLobeFlags::Subsurface) != 0u)
        {
            const bool tinted = (material.lobeFlags & GpuMaterialLobeFlags::SubsurfaceTint) != 0u;
            unsigned int packed = 0x80000000u | (tinted ? 0x40000000u : 0u);

            for(size_t component = 0; component < 3; ++component)
            {
                const float reflection = std::clamp(material.subsurfaceReflection[component], 0.0f, 1.0f);
                constants.baseColor[component] = (1.0f - material.subsurfaceWeight) * material.baseColor[component];
                packed |= static_cast<unsigned int>(std::lround(reflection * 1023.0f)) << (10 * component);
            }

            constants.subsurfaceReflection = packed;
        }

        return constants;
    }
}

bool MaterialPreviewRenderer::Initialize(
    ID3D12Device* device,
    ShaderLibrary& shaders,
    ResourceUploader& uploader,
    DescriptorHeap& rtvHeap,
    DescriptorHeap& dsvHeap,
    DescriptorHeap& resourceHeap)
{
    if(!device || m_initialized)
    {
        return false;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::Editor);

    // These resources have not been recorded into any renderer command list.
    // Mesh uploads complete synchronously, or the uploader fails closed before cleanup.
    try
    {
        if(!InitializePipelines(device, shaders))
        {
            Shutdown();
            return false;
        }

        SphereGeometry sphere = SphereGenerator::Generate(1.0f, 32, 64);
        TangentGenerator::GenerateTangents(sphere.vertices, sphere.indices);
        const VertexLayout layout = CreateVertexLayout();

        if(!m_sphere.Initialize(
                device,
                uploader,
                resourceHeap,
                sphere.vertices.data(),
                sphere.vertices.size(),
                layout,
                sphere.indices.data(),
                sphere.indices.size()))
        {
            Shutdown();
            return false;
        }

        // Asset editor tabs: the interactive view's other shapes and its ground.
        if(!InitializeInteractiveShapes(device, uploader, resourceHeap))
        {
            Shutdown();
            return false;
        }

        // Preview attachments use zero background/alpha, unlike the scene G-buffer.
        // Match the optimized creation values to Record's zero clears without
        // changing the production G-buffer defaults.
        RenderTarget* targets[] = {&m_gBuffer.GetMaterial(), &m_gBuffer.GetSurface(),
                                  &m_gBuffer.GetMotion(), &m_gBuffer.GetGeometricNormal()};
        // Match the geometry PSO: encode linear base color on write and decode on SRV reads.
        constexpr DXGI_FORMAT formats[] = {GBuffer::MaterialFormat, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                          DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT};

        for(unsigned int index = 0; index < 4; ++index)
        {
            if(!targets[index]->Initialize(
                    device, kExtent, kExtent, formats[index], rtvHeap, resourceHeap,
                    {0.0f, 0.0f, 0.0f, 0.0f}))
            {
                Shutdown();
                return false;
            }
        }

        if(!m_gBuffer.GetDepth().Initialize(device, kExtent, kExtent, dsvHeap, resourceHeap))
        {
            Shutdown();
            return false;
        }

        if(!m_hdrColor.Initialize(
                device, kExtent, kExtent, DXGI_FORMAT_R16G16B16A16_FLOAT, rtvHeap, resourceHeap))
        {
            Shutdown();
            return false;
        }

        if(!m_inspector.displayColor.Initialize(
                device, kExtent, kExtent, DXGI_FORMAT_R8G8B8A8_UNORM, rtvHeap, resourceHeap))
        {
            Shutdown();
            return false;
        }

        // Material fixes: saved material and mesh thumbnails render here and are copied into SRV-only display textures.
        if(!m_thumbnailTarget.Initialize(
                device, kExtent, kExtent, DXGI_FORMAT_R8G8B8A8_UNORM, rtvHeap, resourceHeap))
        {
            Shutdown();
            return false;
        }

        // Named capture targets allow verification in PIX without adding preview UI.
        m_hdrColor.GetResource()->SetName(L"Material Preview HDR");
        m_inspector.displayColor.GetResource()->SetName(L"Material Preview Display");
        m_thumbnailTarget.GetResource()->SetName(L"Material Thumbnail Render Target");

        // Saved material thumbnails upload disk-cache pixels from, and read renders back into, slices of two persistent
        // buffers; each slice holds one 256x256 RGBA8 image in its copyable footprint.
        D3D12_RESOURCE_DESC image{};
        image.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        image.Width = kExtent;
        image.Height = kExtent;
        image.DepthOrArraySize = 1;
        image.MipLevels = 1;
        image.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        image.SampleDesc.Count = 1;
        device->GetCopyableFootprints(&image, 0, 1, 0, &m_thumbnailFootprint, nullptr, nullptr, &m_thumbnailBufferSize);
        constexpr std::uint64_t placement = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
        m_thumbnailSliceBytes = (m_thumbnailBufferSize + placement - 1) / placement * placement;
        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = m_thumbnailSliceBytes * kThumbnailSlices;
        buffer.Height = 1;
        buffer.DepthOrArraySize = 1;
        buffer.MipLevels = 1;
        buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES heap{};
        heap.CreationNodeMask = 1;
        heap.VisibleNodeMask = 1;
        heap.Type = D3D12_HEAP_TYPE_READBACK;

        if(FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&m_thumbnailReadback))))
        {
            Shutdown();
            return false;
        }

        MemoryRegistry::TrackResource(m_thumbnailReadback);

        heap.Type = D3D12_HEAP_TYPE_UPLOAD;

        if(FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&m_thumbnailUpload))))
        {
            Shutdown();
            return false;
        }

        MemoryRegistry::TrackResource(m_thumbnailUpload);
    }
    catch(const std::exception&)
    {
        Log::Error("Material preview resource initialization threw an exception.");
        Shutdown();
        return false;
    }

    m_initialized = true;
    m_device = device;
    m_uploader = &uploader;
    m_heap = &resourceHeap;
    m_thumbnailRTVHeap = &rtvHeap;
    m_dsvHeap = &dsvHeap;
    return true;
}

void MaterialPreviewRenderer::Shutdown()
{
    // Caller has drained GPU work and conclusively discarded remaining commands.
    m_recording.reset();
    m_quarantined = false;
    // The worker owns CPU data only; it finishes the item it is preparing and drops the rest.
    m_thumbnailWorker.Stop();
    m_meshPreparation.Shutdown();
    ShutdownInteractive();

    if(m_meshWriter.valid())
    {
        try
        {
            m_meshWriter.get(); // Shutdown only; worker owns CPU data and no Renderer borrows.
        }
        catch(...)
        {
            // Optional disk-cache failures do not affect teardown.
        }
    }

    for(auto& job : m_meshJobs)
    {
        job.color.Shutdown();
    }

    m_meshJobs.clear();
    m_meshTickets.clear();
    m_meshConsumers.clear();
    m_meshCompletedFence = 0;
    m_meshTurn = false;

    for(auto& [key, entry] : m_textureCache)
    {
        entry.texture.Shutdown();
    }

    m_textureCache.clear();

    for(auto& [key, load] : m_previewLoads)
    {
        if(load.upload)
        {
            load.upload->ClearAfterGPUDrain();
        }
    }

    m_previewLoads.clear();
    m_previewKeys = {};
    m_previewSignature.reset();
    m_previewLoadsChanged = false;

    for(auto& [key, upload] : m_thumbnailUploads)
    {
        upload->ClearAfterGPUDrain();
    }

    m_thumbnailUploads.clear();

    for(auto& [key, entry] : m_thumbnailTextures)
    {
        entry.texture.Shutdown();
    }

    m_thumbnailTextures.clear();
    m_thumbnailJobs.clear();
    m_thumbnailResults.clear();
    m_thumbnailDispatched.clear();
    m_thumbnailRegistry.reset();
    m_thumbnailRevalidations.clear();
    m_uploadSlices = {};
    m_readbackSlices = {};

    for(auto& image : m_thumbnailImages)
    {
        image.color.Shutdown();
    }

    m_thumbnailImages.clear();
    m_thumbnailIndex.clear();
    m_thumbnailWorkingSet.clear();
    m_thumbnailWorkingSetActive = false;
    m_thumbnailRequests.clear();
    m_thumbnailRTVHeap = nullptr;
    m_dsvHeap = nullptr;
    m_thumbnailProject.clear();
    m_lastThumbnailIdentity.clear();
    m_thumbnailUseSerial = 0;
    m_thumbnailRevision = 0;
    m_completedTextureFence = 0;
    m_textureUseSerial = 0;
    m_inspector.dependencies.textures.fill(nullptr);
    m_inspector.dependencies.request.reset();
    m_inspector.dependencies.ready = false;
    m_device = nullptr;
    m_uploader = nullptr;
    m_heap = nullptr;

    m_inspector.request.reset();
    m_inspector.outputValid = false;
    m_inspector.recorded = false;

    if(m_thumbnailReadback)
    {
        m_thumbnailReadback->Release();
        m_thumbnailReadback = nullptr;
    }

    if(m_thumbnailUpload)
    {
        m_thumbnailUpload->Release();
        m_thumbnailUpload = nullptr;
    }

    m_toneMap.Shutdown();
    m_lightingPipeline.Shutdown();
    m_geometryPipeline.Shutdown();
    m_twoSidedGeometryPipeline.Shutdown();

    m_inspector.displayColor.Shutdown();
    m_thumbnailTarget.Shutdown();
    m_hdrColor.Shutdown();
    m_gBuffer.Shutdown();
    m_sphere.Shutdown();

    m_initialized = false;
}

bool MaterialPreviewRenderer::InitializePipelines(
    ID3D12Device* device,
    ShaderLibrary& shaders)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::Editor);

    Shader* geometryVS = shaders.Load({"MaterialPreview.hlsl", "SphereVS", ShaderStage::Vertex});
    Shader* geometryPS = shaders.Load({"MaterialPreview.hlsl", "SpherePS", ShaderStage::Pixel});
    Shader* lightingVS = shaders.Load({"MaterialPreview.hlsl", "LightingVS", ShaderStage::Vertex});
    Shader* lightingPS = shaders.Load({"MaterialPreview.hlsl", "LightingPS", ShaderStage::Pixel});

    if(!geometryVS || !geometryPS || !lightingVS || !lightingPS)
    {
        return false;
    }

    const VertexLayout layout = CreatePackedVertexLayout();
    PipelineDescription geometry{};
    geometry.vertexShader = geometryVS;
    geometry.pixelShader = geometryPS;
    geometry.vertexLayout = &layout;
    geometry.renderTargets.count = 4;
    geometry.renderTargets.formats[0] = GBuffer::MaterialFormat;
    geometry.renderTargets.formats[1] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    geometry.renderTargets.formats[2] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    geometry.renderTargets.formats[3] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    geometry.depthEnabled = true;
    geometry.depthComparison = D3D12_COMPARISON_FUNC_LESS;
    geometry.depthFormat = DXGI_FORMAT_D32_FLOAT;
    // 32 geometry DWORDs (view-projection, the affine model's top three rows, camera) + 32 preview material DWORDs = 64,
    // the whole root budget.
    geometry.rootParameters.push_back({RootParameterType::Constants, 0, 32, D3D12_SHADER_VISIBILITY_ALL});
    geometry.rootParameters.push_back({RootParameterType::Constants, 2, PreviewMaterialConstantCount,
        D3D12_SHADER_VISIBILITY_PIXEL});

    if(!m_geometryPipeline.Initialize(device, geometry))
    {
        return false;
    }

    geometry.cullMode = D3D12_CULL_MODE_NONE;

    if(!m_twoSidedGeometryPipeline.Initialize(device, geometry))
    {
        return false;
    }

    PipelineDescription lighting{};
    lighting.vertexShader = lightingVS;
    lighting.pixelShader = lightingPS;
    lighting.renderTargets.count = 1;
    lighting.renderTargets.formats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    lighting.rootParameters.push_back({RootParameterType::Constants, 1, 10, D3D12_SHADER_VISIBILITY_PIXEL});
    lighting.rootParameters.push_back({RootParameterType::Constants, 2, PreviewMaterialConstantCount,
        D3D12_SHADER_VISIBILITY_PIXEL});
    // Forward transparency F1: the transmission (weight, color) forward materials composite with (b3).
    lighting.rootParameters.push_back({RootParameterType::Constants, 3, 4, D3D12_SHADER_VISIBILITY_PIXEL});

    if(!m_lightingPipeline.Initialize(device, lighting))
    {
        return false;
    }

    // Forward transparency F0: the emission pass redraws the geometry against its depth (EQUAL, no writes) and adds
    // (alpha 1) into the lit color. No culling: emission is two-sided, and a back face behind the drawn surface fails
    // the depth test.
    Shader* emissionPS = shaders.Load({"MaterialPreview.hlsl", "SphereEmissionPS", ShaderStage::Pixel});

    if(!emissionPS)
    {
        return false;
    }

    PipelineDescription emission = geometry;
    emission.pixelShader = emissionPS;
    emission.renderTargets.count = 1;
    emission.renderTargets.formats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    emission.renderTargets.formats[1] = DXGI_FORMAT_UNKNOWN;
    emission.renderTargets.formats[2] = DXGI_FORMAT_UNKNOWN;
    emission.renderTargets.formats[3] = DXGI_FORMAT_UNKNOWN;
    emission.depthComparison = D3D12_COMPARISON_FUNC_EQUAL;
    emission.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    emission.transmittanceBlend = true;
    emission.cullMode = D3D12_CULL_MODE_NONE;
    return m_emissionPipeline.Initialize(device, emission) && m_toneMap.Initialize(device, shaders) &&
        InitializeInteractivePipelines(device, shaders, emission);
}

bool MaterialPreviewRenderer::Record(const RecordingContext& context)
{
    if(!m_initialized || !context.commandList || m_quarantined || !m_recording ||
        m_recording->generation != context.generation)
    {
        return false;
    }

    // Material fixes: the open preview's textures upload first (within the shared thumbnail budget), so it fills in quickly.
    {
        const ThumbnailFrameBudget::EntryPoint previewTiming;

        if(!RecordPreviewTextureUploads(context))
        {
            return false;
        }
    }

    if(m_inspector.request && m_inspector.dependencies.ready && !m_inspector.outputValid)
    {
        // Asset editor tabs: an interactive view renders at its own size (MaterialPreviewInteractive.cpp).
        if(m_inspector.request->view)
        {
            if(!m_interactive)
            {
                return true;
            }

            if(!RecordInteractiveJob(context, *m_inspector.request, m_inspector.dependencies.textures))
            {
                return false;
            }
        }
        else if(!RecordJob(context, m_inspector.request->material,
                m_inspector.request->yaw, m_inspector.request->pitch,
                m_inspector.dependencies.textures, m_inspector.displayColor))
        {
            return false;
        }

        m_inspector.recorded = true;
        return true;
    }

    // Editor speed P3: saved-thumbnail work shares one main-thread budget per frame (ThumbnailFrameBudget): texture uploads,
    // disk-hit copies and renders of several material jobs, and the mesh job, taking turns at going first.
    const ThumbnailFrameBudget::EntryPoint frameTiming;
    const bool meshFirst = m_meshTurn;
    m_meshTurn = !m_meshTurn;

    if(meshFirst && HasMeshWork() && ThumbnailFrameBudget::MayStart())
    {
        const ThumbnailFrameBudget::Item item;

        if(!RecordMeshJob(context))
        {
            return false;
        }
    }

    if(!RecordThumbnailUploads(context))
    {
        return false;
    }

    for(auto& job : m_thumbnailJobs)
    {
        if(!ThumbnailFrameBudget::MayStart())
        {
            break;
        }

        bool resolved = true;

        for(size_t slot = 0; slot < job.textureKeys.size(); ++slot)
        {
            resolved &= !job.textureKeys[slot] || job.textures[slot] != nullptr;
        }

        if(job.recorded || job.submitted || job.failed || !resolved)
        {
            continue;
        }

        const ThumbnailFrameBudget::Item item;

        if(!RecordThumbnailJob(context, job))
        {
            return false;
        }
    }

    if(!meshFirst && HasMeshWork() && ThumbnailFrameBudget::MayStart())
    {
        const ThumbnailFrameBudget::Item item;

        if(!RecordMeshJob(context))
        {
            return false;
        }
    }

    return true;
}

bool MaterialPreviewRenderer::RecordThumbnailUploads(const RecordingContext& context)
{
    // Uploads whose staging the GPU may still read count against the staging budget, so in-flight staging stays bounded.
    size_t stagingInFlight = 0;

    for(const auto& [key, upload] : m_thumbnailUploads)
    {
        const auto state = upload->GetState();

        if(state == PreparedTextureUpload::State::Recorded || state == PreparedTextureUpload::State::Submitted)
        {
            stagingInFlight += upload->StagingBytes();
        }
    }

    for(auto& [key, upload] : m_thumbnailUploads)
    {
        if(upload->GetState() != PreparedTextureUpload::State::Queued)
        {
            continue;
        }

        if(!ThumbnailFrameBudget::MayStart())
        {
            break;
        }

        const ThumbnailFrameBudget::Item item;
        std::string error;
        const size_t availableStaging = stagingInFlight < ThumbnailUploadStagingBytes ?
            ThumbnailUploadStagingBytes - stagingInFlight : 0;
        const auto result = upload->Record(m_device, *m_heap, context.commandList, context.generation, context.frameSlot,
            availableStaging, error);

        if(result == PreparedTextureUpload::RecordResult::Recorded)
        {
            stagingInFlight += upload->StagingBytes();
        }

        if(result == PreparedTextureUpload::RecordResult::Deferred)
        {
            break;
        }

        if(result == PreparedTextureUpload::RecordResult::Rejected)
        {
            if(upload->GetState() == PreparedTextureUpload::State::Uncertain)
            {
                // Commands may have been emitted: the recording cannot be trusted (the Renderer discards it).
                Log::Error("Material thumbnail texture upload failed while recording: " + error);
                return false;
            }

            for(auto& job : m_thumbnailJobs)
            {
                const bool needsKey = std::any_of(job.textureKeys.begin(), job.textureKeys.end(), [&key](const auto& candidate)
                {
                    return candidate && *candidate == key;
                });

                if(needsKey && !job.recorded && !job.submitted)
                {
                    FailThumbnailJob(job, "Thumbnail texture upload rejected: " + error);
                }
            }
        }
    }

    return true;
}

bool MaterialPreviewRenderer::RecordThumbnailJob(const RecordingContext& context, ThumbnailJob& job)
{
    auto& image = *job.destination;
    auto* commandList = context.commandList;

    if(job.prepared.kind == MaterialThumbnailWorker::Result::Kind::DiskHit)
    {
        const size_t slice = AcquireThumbnailSlice(m_uploadSlices, m_completedTextureFence);

        if(slice == SIZE_MAX)
        {
            return true; // Every slice is in flight; a later frame records this copy.
        }

        void* mapped = nullptr;
        const D3D12_RANGE readRange{0, 0};

        if(FAILED(m_thumbnailUpload->Map(0, &readRange, &mapped)))
        {
            m_uploadSlices[slice].used = false;
            FailThumbnailJob(job, "Cannot map material thumbnail upload buffer.");
            return true;
        }

        const auto footprint = ThumbnailSliceFootprint(slice);

        for(size_t row = 0; row < kExtent; ++row)
        {
            memcpy(static_cast<unsigned char*>(mapped) + footprint.Offset + row * footprint.Footprint.RowPitch,
                job.prepared.pixels.pixels.data() + row * kExtent * 4, kExtent * 4);
        }

        const D3D12_RANGE writtenRange{static_cast<SIZE_T>(footprint.Offset),
            static_cast<SIZE_T>(footprint.Offset + m_thumbnailBufferSize)};
        m_thumbnailUpload->Unmap(0, &writtenRange);
        job.uploadSlice = slice;

        // Protect the destination before the first command that writes it.
        image.recorded = true;
        job.recorded = true;
        image.color.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION source{};
        source.pResource = m_thumbnailUpload;
        source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        source.PlacedFootprint = footprint;
        D3D12_TEXTURE_COPY_LOCATION destination{};
        destination.pResource = image.color.GetResource();
        destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        commandList->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
        image.color.Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        return true;
    }

    // A render draws into the shared thumbnail target and is copied into the destination image (which has no RTV); only renders
    // that can be cached are read back.
    size_t readbackSlice = SIZE_MAX;

    if(job.prepared.cacheEligible)
    {
        readbackSlice = AcquireThumbnailSlice(m_readbackSlices, m_completedTextureFence);

        if(readbackSlice == SIZE_MAX)
        {
            return true; // Wait for a readback slice rather than lose the disk-cache entry.
        }
    }

    image.recorded = true;
    job.recorded = true;
    job.readbackSlice = readbackSlice;

    if(!RecordJob(context, job.prepared.request.material, 0.0f, 0.0f, job.textures, m_thumbnailTarget))
    {
        return false;
    }

    CopyThumbnailTarget(commandList, image.color);

    if(readbackSlice != SIZE_MAX)
    {
        // The target is still in COPY_SOURCE after the display copy.
        D3D12_TEXTURE_COPY_LOCATION source{};
        source.pResource = m_thumbnailTarget.GetResource();
        source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION destination{};
        destination.pResource = m_thumbnailReadback;
        destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        destination.PlacedFootprint = ThumbnailSliceFootprint(readbackSlice);
        commandList->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
        job.capture = true;
    }

    return true;
}

void MaterialPreviewRenderer::CopyThumbnailTarget(ID3D12GraphicsCommandList* commandList, Texture& destination)
{
    m_thumbnailTarget.Transition(commandList, D3D12_RESOURCE_STATE_COPY_SOURCE);
    destination.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = m_thumbnailTarget.GetResource();
    source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION target{};
    target.pResource = destination.GetResource();
    target.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    commandList->CopyTextureRegion(&target, 0, 0, 0, &source, nullptr);
    destination.Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
}

bool MaterialPreviewRenderer::CreateThumbnailDisplay(Texture& texture, const wchar_t* name)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::Editor);

    if(!texture.Initialize(m_device, kExtent, kExtent, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE,
           D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) || !texture.CreateSRV(m_device, *m_heap))
    {
        texture.Shutdown();
        return false;
    }

    texture.GetResource()->SetName(name);
    return true;
}

size_t MaterialPreviewRenderer::AcquireThumbnailSlice(std::array<ThumbnailSlice, kThumbnailSlices>& slices,
    std::uint64_t completedFence)
{
    for(size_t slice = 0; slice < slices.size(); ++slice)
    {
        if(!slices[slice].used && slices[slice].fence <= completedFence)
        {
            slices[slice].used = true;
            return slice;
        }
    }

    return SIZE_MAX;
}

D3D12_PLACED_SUBRESOURCE_FOOTPRINT MaterialPreviewRenderer::ThumbnailSliceFootprint(size_t slice) const
{
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = m_thumbnailFootprint;
    footprint.Offset += slice * m_thumbnailSliceBytes;
    return footprint;
}

bool MaterialPreviewRenderer::RecordJob(
    const RecordingContext& context,
    GPUMaterial material,
    float yaw,
    float pitch,
    const std::array<Texture*, 10>& textures,
    RenderTarget& displayColor)
{
    // Preserve the material sphere's exact camera and rotation-only model.
    PreviewFraming framing;
    framing.eye = {2.6f, 1.7f, -3.2f};
    framing.viewProjection = Matrix4::Perspective(0.65f, 1.0f, 0.1f, 20.0f) *
        Matrix4::LookAt(framing.eye, Vector3{}, Vector3{0.0f, 1.0f, 0.0f});
    const Matrix4 model = Matrix4::RotationY(yaw) * Matrix4::RotationX(pitch);
    PreviewGeometry geometry;
    std::string error;

    if(!DescribeGeometry(m_sphere, model, geometry, error))
    {
        Log::Error("Material preview geometry rejected: " + error);
        return false;
    }

    return RecordGeometryJob(context, material, textures, displayColor, geometry, framing);
}

bool MaterialPreviewRenderer::RecordGeometryJob(const RecordingContext& context, GPUMaterial material,
    const std::array<Texture*, 10>& textures, RenderTarget& displayColor,
    const PreviewGeometry& geometry, const PreviewFraming& framing, const PassOptions& options)
{
    ID3D12GraphicsCommandList* commandList = context.commandList;
    GBuffer& gBuffer = options.gBuffer ? *options.gBuffer : m_gBuffer;
    RenderTarget& hdrColor = options.hdrColor ? *options.hdrColor : m_hdrColor;
    unsigned int* slots[] = {&material.textureIndex, &material.normalTextureIndex,
        &material.roughnessTextureIndex, &material.metallicTextureIndex, &material.armTextureIndex,
        &material.aoTextureIndex, &material.heightTextureIndex, &material.opacityTextureIndex,
        &material.emissionTextureIndex, &material.subsurfaceTextureIndex};
    static_assert(std::size(slots) == std::tuple_size_v<std::remove_cvref_t<decltype(textures)>>);

    for(size_t index = 0; index < textures.size(); ++index)
    {
        *slots[index] = UINT_MAX;

        if(textures[index])
        {
            // Pin before recording any command referencing this resource. Only a successful
            // queue submission can convert this protection to a retirement fence.
            PinPreviewTexture(textures[index]);

            textures[index]->Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            *slots[index] = textures[index]->GetDescriptorIndex();
        }
    }

    const D3D12_VIEWPORT viewport{0.0f, 0.0f, float(options.width), float(options.height), 0.0f, 1.0f};
    const D3D12_RECT scissor{0, 0, LONG(options.width), LONG(options.height)};
    commandList->RSSetViewports(1, &viewport);
    commandList->RSSetScissorRects(1, &scissor);
    commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    RenderTarget* targets[] = {&gBuffer.GetMaterial(), &gBuffer.GetSurface(),
                              &gBuffer.GetMotion(), &gBuffer.GetGeometricNormal()};
    D3D12_CPU_DESCRIPTOR_HANDLE rtvs[4]{};
    constexpr float clear[4]{};

    for(unsigned int index = 0; index < 4; ++index)
    {
        targets[index]->Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
        rtvs[index] = targets[index]->GetRTV();
        commandList->ClearRenderTargetView(rtvs[index], clear, 0, nullptr);
    }

    gBuffer.GetDepth().Transition(commandList, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    const auto dsv = gBuffer.GetDepth().GetDSV();
    commandList->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
    commandList->OMSetRenderTargets(4, rtvs, FALSE, &dsv);
    const bool twoSided = (material.opacityFlags & GpuMaterialOpacityFlags::TwoSided) != 0u;
    (twoSided ? m_twoSidedGeometryPipeline : m_geometryPipeline).Bind(commandList);
    const Vector3& eye = framing.eye;
    commandList->SetGraphicsRoot32BitConstants(0, 16, &framing.viewProjection, 0);
    commandList->SetGraphicsRoot32BitConstants(0, 12, &geometry.model, 16);
    const float cameraPosition[4] = {eye.x, eye.y, eye.z, 1.0f};
    commandList->SetGraphicsRoot32BitConstants(0, 4, cameraPosition, 28);
    const PreviewMaterialConstants previewMaterial = MakePreviewMaterialConstants(material);
    commandList->SetGraphicsRoot32BitConstants(1, PreviewMaterialConstantCount, &previewMaterial, 0);

    // P5-1: a mesh's other submeshes in the mesh thumbnails' neutral grey (camera w = 3 marks their G-buffer pixels, which the
    // lighting pass shades with a neutral material instead of the previewed one).
    const auto selected = [&](const MeshSubmesh& range)
    {
        return options.selectedSlot < 0 || range.materialSlot == static_cast<std::uint32_t>(options.selectedSlot);
    };
    Material neutralPart;
    std::fill(std::begin(neutralPart.baseColor), std::end(neutralPart.baseColor), 0.5f);
    const PreviewMaterialConstants neutralMaterial = MakePreviewMaterialConstants(neutralPart.GetGPUData());
    const float neutralCamera[4] = {eye.x, eye.y, eye.z, 3.0f};

    if(options.surface)
    {
        commandList->IASetVertexBuffers(0, 1, &geometry.vertices);
        commandList->IASetIndexBuffer(&geometry.indices);
        bool neutralBound = false;

        for(const auto& range : geometry.ranges)
        {
            const bool neutral = !selected(range);

            if(neutral != neutralBound)
            {
                commandList->SetGraphicsRoot32BitConstants(0, 4, neutral ? neutralCamera : cameraPosition, 28);
                commandList->SetGraphicsRoot32BitConstants(1, PreviewMaterialConstantCount, neutral ? &neutralMaterial : &previewMaterial, 0);
                neutralBound = neutral;
            }

            commandList->DrawIndexedInstanced(range.indexCount, 1, range.firstIndex, 0, 0);
        }
    }

    // Asset editor tabs: the ground plane (camera w = 2 marks its G-buffer pixels; a neutral material, one-sided).
    if(options.ground)
    {
        Material neutral;
        const PreviewMaterialConstants groundMaterial = MakePreviewMaterialConstants(neutral.GetGPUData());
        const float groundCamera[4] = {eye.x, eye.y, eye.z, 2.0f};
        m_geometryPipeline.Bind(commandList);
        commandList->SetGraphicsRoot32BitConstants(0, 16, &framing.viewProjection, 0);
        commandList->SetGraphicsRoot32BitConstants(0, 12, &options.ground->model, 16);
        commandList->SetGraphicsRoot32BitConstants(0, 4, groundCamera, 28);
        commandList->SetGraphicsRoot32BitConstants(1, PreviewMaterialConstantCount, &groundMaterial, 0);
        commandList->IASetVertexBuffers(0, 1, &options.ground->vertices);
        commandList->IASetIndexBuffer(&options.ground->indices);

        for(const auto& range : options.ground->ranges)
        {
            commandList->DrawIndexedInstanced(range.indexCount, 1, range.firstIndex, 0, 0);
        }
    }

    for(RenderTarget* target : targets)
    {
        target->Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }

    hdrColor.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const auto hdrRTV = hdrColor.GetRTV();
    commandList->OMSetRenderTargets(1, &hdrRTV, FALSE, nullptr);
    m_lightingPipeline.Bind(commandList);
    struct LightingConstants
    {
        unsigned int materialIndex;
        unsigned int normalIndex;
        unsigned int positionIndex;

        unsigned int brdfIndex;
        unsigned int averageIndex;

        float camera[3];
        unsigned int geometricIndex;
        // Asset editor tabs: the shader's PreviewFlag* (0 for the Inspector and thumbnails).
        unsigned int flags;
    };
    static_assert(sizeof(LightingConstants) == 10 * sizeof(unsigned int));
    const LightingConstants lighting{
        gBuffer.GetMaterial().GetSRVIndex(), gBuffer.GetSurface().GetSRVIndex(),
        gBuffer.GetMotion().GetSRVIndex(), context.brdfLUTIndex, context.averageAlbedoLUTIndex,
        {eye.x, eye.y, eye.z}, gBuffer.GetGeometricNormal().GetSRVIndex(), options.flags};
    commandList->SetGraphicsRoot32BitConstants(0, 10, &lighting, 0);
    commandList->SetGraphicsRoot32BitConstants(1, PreviewMaterialConstantCount, &previewMaterial, 0);
    const float transmission[4] = {material.transmissionWeight, material.transmissionColor[0], material.transmissionColor[1],
        material.transmissionColor[2]};
    commandList->SetGraphicsRoot32BitConstants(2, 4, transmission, 0);
    commandList->DrawInstanced(3, 1, 0, 0);

    if(options.surface && (material.lobeFlags & GpuMaterialLobeFlags::Emission) != 0u)
    {
        const auto previewDepth = gBuffer.GetDepth().GetDSV();
        commandList->OMSetRenderTargets(1, &hdrRTV, FALSE, &previewDepth);
        m_emissionPipeline.Bind(commandList);
        commandList->SetGraphicsRoot32BitConstants(0, 16, &framing.viewProjection, 0);
        commandList->SetGraphicsRoot32BitConstants(0, 12, &geometry.model, 16);
        commandList->SetGraphicsRoot32BitConstants(0, 4, cameraPosition, 28);
        commandList->SetGraphicsRoot32BitConstants(1, PreviewMaterialConstantCount, &previewMaterial, 0);
        commandList->IASetVertexBuffers(0, 1, &geometry.vertices);
        commandList->IASetIndexBuffer(&geometry.indices);

        for(const auto& range : geometry.ranges)
        {
            if(selected(range))
            {
                commandList->DrawIndexedInstanced(range.indexCount, 1, range.firstIndex, 0, 0);
            }
        }
    }

    // Asset editor tabs: Wireframe and Shaded Wireframe draw the triangle edges over the lit image (depth LESS_EQUAL
    // against the surface, so hidden edges stay hidden; Wireframe alone draws no surface, so every edge shows).
    if(options.wireframe)
    {
        const auto previewDepth = gBuffer.GetDepth().GetDSV();
        gBuffer.GetDepth().Transition(commandList, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        commandList->OMSetRenderTargets(1, &hdrRTV, FALSE, &previewDepth);
        m_wireframePipeline.Bind(commandList);
        commandList->SetGraphicsRoot32BitConstants(0, 16, &framing.viewProjection, 0);
        commandList->SetGraphicsRoot32BitConstants(0, 12, &geometry.model, 16);
        commandList->SetGraphicsRoot32BitConstants(0, 4, cameraPosition, 28);
        commandList->SetGraphicsRoot32BitConstants(1, PreviewMaterialConstantCount, &previewMaterial, 0);
        commandList->IASetVertexBuffers(0, 1, &geometry.vertices);
        commandList->IASetIndexBuffer(&geometry.indices);

        for(const auto& range : geometry.ranges)
        {
            commandList->DrawIndexedInstanced(range.indexCount, 1, range.firstIndex, 0, 0);
        }
    }

    displayColor.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
    // The studio is lit at the reference exposure: no camera exposure state. The default exposureStateIndex (0) read
    // descriptor 0 as the exposure state, which scaled every preview and thumbnail to black.
    m_toneMap.Execute(commandList, hdrColor, displayColor.GetRTV(), nullptr, ToneMapDebugView::None, 0.0f, nullptr,
        nullptr, Vector3{1.0f, 0.604f, 0.0f}, 2, 0, ToneMapOperator::Existing, ToneMapPass::NoCameraExposure);
    displayColor.Transition(commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    return true;
}

void MaterialPreviewRenderer::SetRequest(const std::optional<MaterialPreviewRequest>& request)
{
    if(m_recording || m_quarantined)
    {
        return;
    }

    if(!request)
    {
        m_inspector.request.reset();
        m_inspector.outputValid = false;
        m_inspector.recorded = false;
        return;
    }

    if(m_inspector.request && m_inspector.request->projectRoot == request->projectRoot &&
       m_inspector.request->materialIdentity == request->materialIdentity && m_inspector.request->revision == request->revision)
    {
        return;
    }

    m_inspector.request = request;
    m_inspector.outputValid = false;
    m_inspector.recorded = false;
}

bool MaterialPreviewRenderer::ConfirmSubmission(std::uint64_t generation, std::uint64_t submissionFence)
{
    if(!m_initialized && !m_recording)
    {
        return true;
    }

    if(!m_recording || m_recording->generation != generation || m_quarantined ||
        submissionFence == 0 || submissionFence == UINT64_MAX)
    {
        return false;
    }

    for(auto* cache : {&m_textureCache, &m_thumbnailTextures})
    {
        for(auto& [key, entry] : *cache)
        {
            if(entry.awaitingSubmission)
            {
                entry.submissionFence = submissionFence;
                entry.awaitingSubmission = false;
            }
        }
    }

    for(auto& [key, upload] : m_thumbnailUploads)
    {
        upload->ConfirmSubmission(generation, submissionFence);
    }

    for(auto& [key, load] : m_previewLoads)
    {
        if(load.upload)
        {
            load.upload->ConfirmSubmission(generation, submissionFence);
        }
    }

    // Submission order on the Renderer queue establishes output validity for later use.
    // This is not a GPU-completion claim and never authorizes resource destruction.
    if(m_inspector.recorded)
    {
        m_inspector.outputValid = true;
        m_inspector.recorded = false;
    }

    // Asset editor tabs: the interactive attachments and mesh stay alive until this submission completes.
    if(m_interactiveRecorded)
    {
        if(m_interactive)
        {
            m_interactive->fence = submissionFence;
        }

        if(m_interactiveMesh)
        {
            m_interactiveMesh->fence = submissionFence;
        }

        m_interactiveRecorded = false;
    }

    for(auto& job : m_thumbnailJobs)
    {
        if(job.recorded)
        {
            job.recorded = false;
            job.submitted = true;
            job.fence = submissionFence;

            if(job.uploadSlice != SIZE_MAX)
            {
                m_uploadSlices[job.uploadSlice].fence = submissionFence;
            }

            if(job.readbackSlice != SIZE_MAX)
            {
                m_readbackSlices[job.readbackSlice].fence = submissionFence;
            }
        }
    }

    for(auto& image : m_thumbnailImages)
    {
        if(image.recorded)
        {
            image.generationFence = submissionFence;
            image.ready = true;
            image.recorded = false;
        }

        if(image.awaitingDisplaySubmission)
        {
            image.displayFence = submissionFence;
            image.awaitingDisplaySubmission = false;
        }
    }

    for(auto& job : m_meshJobs)
    {
        if(job.recorded)
        {
            job.fence = submissionFence;
            job.copiedBytes += job.recordedBytes;
            job.recordedBytes = 0;

            job.recorded = false;
            job.rendered = job.renderRecorded;
            job.renderRecorded = false;
        }

        if(job.awaitingDisplaySubmission)
        {
            job.displayFence = submissionFence;
            job.awaitingDisplaySubmission = false;
        }
    }

    m_recording.reset();
    return true;
}

const std::shared_ptr<const ProjectAssetRegistry>& MaterialPreviewRenderer::ThumbnailRegistrySnapshot(
    const ProjectAssetRegistry& registry)
{
    // The revision is unique across registries and copies carry it, so an equal revision means equal records.
    if(!m_thumbnailRegistry || m_thumbnailRegistry->GetRevision() != registry.GetRevision())
    {
        m_thumbnailRegistry = std::make_shared<const ProjectAssetRegistry>(registry);
    }

    return m_thumbnailRegistry;
}

bool MaterialPreviewRenderer::IsThumbnailInFlight(const std::filesystem::path& root, const AssetID& id) const
{
    const auto identity = id.ToReference();

    if(std::find(m_thumbnailDispatched.begin(), m_thumbnailDispatched.end(), std::pair{root, identity}) !=
        m_thumbnailDispatched.end())
    {
        return true;
    }

    const bool waiting = std::any_of(m_thumbnailResults.begin(), m_thumbnailResults.end(), [&](const auto& result)
    {
        return !result.fromStore && result.projectRoot == root && result.id == id;
    });

    if(waiting)
    {
        return true;
    }

    return std::any_of(m_thumbnailJobs.begin(), m_thumbnailJobs.end(), [&](const auto& job)
    {
        return job.prepared.projectRoot == root && job.prepared.id == id;
    });
}

void MaterialPreviewRenderer::MarkThumbnailStale(const std::filesystem::path& root, const std::string& identity)
{
    const auto indexed = m_thumbnailIndex.find(identity);

    if(indexed == m_thumbnailIndex.end())
    {
        return;
    }

    for(const size_t slot : indexed->second)
    {
        if(m_thumbnailImages[slot].projectRoot == root)
        {
            m_thumbnailImages[slot].stale = true;
        }
    }
}

void MaterialPreviewRenderer::ApplyThumbnailResults(std::uint64_t completedFence)
{
    if(!m_initialized || completedFence == UINT64_MAX)
    {
        return;
    }

    // Results wait here (bounded) while every destination image is protected; the worker stops preparing meanwhile.
    if(m_thumbnailResults.size() < MaterialThumbnailWorker::kMaximumPending)
    {
        for(auto& result : m_thumbnailWorker.TakeResults(MaterialThumbnailWorker::kMaximumPending - m_thumbnailResults.size()))
        {
            if(!result.fromStore)
            {
                std::erase(m_thumbnailDispatched, std::pair{result.projectRoot, result.Identity()});
            }

            m_thumbnailResults.push_back(std::move(result));
        }
    }

    auto& diagnostics = MaterialThumbnailDiagnostics::Get();
    size_t attempts = m_thumbnailResults.size();

    while(!m_thumbnailResults.empty() && attempts-- > 0 && ThumbnailFrameBudget::MayStart())
    {
        const ThumbnailFrameBudget::Item item;
        auto result = std::move(m_thumbnailResults.front());
        m_thumbnailResults.pop_front();
        const auto identity = result.Identity();

        if(result.fromStore)
        {
            if(result.kind == MaterialThumbnailWorker::Result::Kind::StoreStale)
            {
                // The capture no longer matches its dependencies: the image it came from is out of date.
                for(auto& image : m_thumbnailImages)
                {
                    if(image.projectRoot == result.projectRoot && image.materialIdentity == identity &&
                       image.fingerprint == result.fingerprint)
                    {
                        image.stale = true;
                    }
                }
            }
            else if(result.kind == MaterialThumbnailWorker::Result::Kind::Failed)
            {
                Log::Warning("Material thumbnail disk capture skipped: " + result.error);
            }

            continue;
        }

        // A result for another project or for a tile that left the working set is dropped (no image changes).
        if(result.projectRoot != m_thumbnailProject || !IsThumbnailAdmitted(result.projectRoot, identity))
        {
            continue;
        }

        if(result.kind == MaterialThumbnailWorker::Result::Kind::Failed)
        {
            MarkThumbnailStale(result.projectRoot, identity);
            Log::Warning("Material thumbnail request failed: " + result.error);
            continue;
        }

        if(result.kind == MaterialThumbnailWorker::Result::Kind::Unchanged)
        {
            MaterialThumbnailDiagnostics::Add(diagnostics.validationsUnchanged);

            for(auto& image : m_thumbnailImages)
            {
                if(image.projectRoot == result.projectRoot && image.materialIdentity == identity &&
                   image.fingerprint == result.fingerprint && image.ready && !image.recorded)
                {
                    image.stale = false;
                    image.lastUse = ++m_thumbnailUseSerial;
                    image.nextValidation = std::chrono::steady_clock::now() + m_thumbnailValidationInterval;
                }
            }

            continue;
        }

        bool started = false;

        try
        {
            started = StartThumbnailJob(result, completedFence);
        }
        catch(const std::exception& exception)
        {
            MarkThumbnailStale(result.projectRoot, identity);
            Log::Warning(std::string("Material thumbnail request failed: ") + exception.what());
            continue;
        }

        if(!started)
        {
            // Round-robin: a material whose destination is protected must not starve the others.
            m_thumbnailResults.push_back(std::move(result));
        }
    }
}

bool MaterialPreviewRenderer::StartThumbnailJob(MaterialThumbnailWorker::Result& result, std::uint64_t completedFence)
{
    const auto identity = result.Identity();
    auto& diagnostics = MaterialThumbnailDiagnostics::Get();
    ThumbnailImage* existing = nullptr;
    const auto indexed = m_thumbnailIndex.find(identity);

    if(indexed != m_thumbnailIndex.end())
    {
        for(const size_t slot : indexed->second)
        {
            auto& image = m_thumbnailImages[slot];

            if(image.projectRoot == result.projectRoot && (!existing || image.revision > existing->revision))
            {
                existing = &image;
            }
        }
    }

    if(existing && existing->fingerprint == result.fingerprint && existing->ready && !existing->recorded && !existing->busy)
    {
        MaterialThumbnailDiagnostics::Add(diagnostics.validationsUnchanged);
        existing->stale = false;
        existing->lastUse = ++m_thumbnailUseSerial;
        existing->nextValidation = std::chrono::steady_clock::now() + m_thumbnailValidationInterval;
        return true;
    }

    if(m_thumbnailJobs.size() >= kThumbnailJobCapacity)
    {
        return false;
    }

    // The textures of jobs not yet recorded stay below the thumbnail texture cache's capacity, so an upload that completes
    // can always take a cache entry once older submissions retire (no job waits on another job's textures forever).
    std::vector<TextureKey> keys;

    for(const auto& texture : result.textures)
    {
        if(texture)
        {
            keys.emplace_back(result.projectRoot, texture->assetID, texture->interpretation, texture->path, texture->modified,
                texture->size, "thumbnail512:" + texture->digest);
        }
    }

    if(!keys.empty())
    {
        std::vector<TextureKey> held = keys;

        for(const auto& job : m_thumbnailJobs)
        {
            if(job.submitted)
            {
                continue;
            }

            for(const auto& key : job.textureKeys)
            {
                if(key && std::find(held.begin(), held.end(), *key) == held.end())
                {
                    held.push_back(*key);
                }
            }
        }

        if(held.size() > ThumbnailJobTextureAllowance && held.size() > keys.size())
        {
            return false;
        }
    }

    auto* destination = AcquireThumbnailImage(completedFence, result.projectRoot, identity);

    if(!destination)
    {
        return false;
    }

    if(existing && existing != destination)
    {
        // Never label an old image with a newly validated fingerprint.
        existing->stale = true;
    }

    const bool diskHit = result.kind == MaterialThumbnailWorker::Result::Kind::DiskHit;
    MaterialThumbnailDiagnostics::Add(diagnostics.generations);
    MaterialThumbnailDiagnostics::Add(diskHit ? diagnostics.diskCacheHits : diagnostics.fullRenders);

    destination->projectRoot = result.projectRoot;
    IndexThumbnailImage(*destination, identity);
    destination->fingerprint = result.fingerprint;
    destination->revision = ++m_thumbnailRevision;
    destination->lastUse = ++m_thumbnailUseSerial;
    destination->ready = false;
    destination->stale = false;
    destination->busy = true;
    destination->nextValidation = std::chrono::steady_clock::now() + m_thumbnailValidationInterval;

    auto& job = m_thumbnailJobs.emplace_back();
    job.destination = destination;
    job.revision = destination->revision;

    if(!diskHit)
    {
        for(size_t slot = 0; slot < result.textures.size(); ++slot)
        {
            const auto& texture = result.textures[slot];

            if(!texture)
            {
                continue;
            }

            TextureKey key{result.projectRoot, texture->assetID, texture->interpretation, texture->path, texture->modified,
                texture->size, "thumbnail512:" + texture->digest};

            if(!m_thumbnailTextures.contains(key) && !m_thumbnailUploads.contains(key))
            {
                m_thumbnailUploads.emplace(key, std::make_unique<PreparedTextureUpload>(texture->image, texture->image->firstMip));
            }

            job.textureKeys[slot] = std::move(key);
        }
    }

    job.prepared = std::move(result);
    ResolveThumbnailJobTextures(job);
    return true;
}

bool MaterialPreviewRenderer::ResolveThumbnailJobTextures(ThumbnailJob& job)
{
    bool resolved = true;

    for(size_t slot = 0; slot < job.textureKeys.size(); ++slot)
    {
        const auto& key = job.textureKeys[slot];

        if(!key || job.textures[slot])
        {
            continue;
        }

        const auto cached = m_thumbnailTextures.find(*key);

        if(cached != m_thumbnailTextures.end())
        {
            cached->second.lastUse = ++m_textureUseSerial;
            job.textures[slot] = &cached->second.texture;
            continue;
        }

        resolved = false;
        const auto upload = m_thumbnailUploads.find(*key);

        if(upload == m_thumbnailUploads.end())
        {
            // Taken by another job and evicted since: upload the prepared image again.
            const auto& texture = job.prepared.textures[slot];

            if(!texture || !texture->image)
            {
                FailThumbnailJob(job, "Thumbnail texture is no longer available.");
                return false;
            }

            m_thumbnailUploads.emplace(*key, std::make_unique<PreparedTextureUpload>(texture->image, texture->image->firstMip));
        }
        else if(upload->second->GetState() == PreparedTextureUpload::State::Rejected)
        {
            FailThumbnailJob(job, "Thumbnail texture upload rejected.");
            return false;
        }
    }

    return resolved;
}

void MaterialPreviewRenderer::FailThumbnailJob(ThumbnailJob& job, const std::string& error)
{
    if(!job.failed)
    {
        job.failed = true;
        Log::Warning("Material thumbnail request failed: " + error);
    }
}

bool MaterialPreviewRenderer::ReclaimThumbnailTexture()
{
    auto victim = m_thumbnailTextures.end();

    for(auto entry = m_thumbnailTextures.begin(); entry != m_thumbnailTextures.end(); ++entry)
    {
        const auto* texture = &entry->second.texture;
        const bool referenced = std::any_of(m_thumbnailJobs.begin(), m_thumbnailJobs.end(), [texture](const auto& job)
        {
            return !job.submitted && std::find(job.textures.begin(), job.textures.end(), texture) != job.textures.end();
        });

        if(referenced || entry->second.awaitingSubmission || entry->second.submissionFence > m_completedTextureFence)
        {
            continue;
        }

        if(victim == m_thumbnailTextures.end() || entry->second.lastUse < victim->second.lastUse)
        {
            victim = entry;
        }
    }

    if(victim == m_thumbnailTextures.end())
    {
        return false;
    }

    victim->second.texture.Shutdown();
    m_thumbnailTextures.erase(victim);
    return true;
}

void MaterialPreviewRenderer::PinPreviewTexture(const Texture* texture)
{
    for(auto* cache : {&m_textureCache, &m_thumbnailTextures})
    {
        for(auto& [key, entry] : *cache)
        {
            if(&entry.texture == texture)
            {
                entry.awaitingSubmission = true;
                return;
            }
        }
    }
}

void MaterialPreviewRenderer::PollThumbnailJobs(std::uint64_t completedFence)
{
    if(!m_initialized || completedFence == UINT64_MAX)
    {
        return;
    }

    // Completed uploads move into the thumbnail texture cache (when it has room or an entry can retire).
    for(auto upload = m_thumbnailUploads.begin(); upload != m_thumbnailUploads.end();)
    {
        upload->second->Poll(completedFence);
        const auto state = upload->second->GetState();

        if(state == PreparedTextureUpload::State::Ready &&
           (m_thumbnailTextures.size() < kThumbnailTextureCapacity || ReclaimThumbnailTexture()))
        {
            CachedTexture entry;

            if(upload->second->Take(entry.texture))
            {
                entry.lastUse = ++m_textureUseSerial;
                m_thumbnailTextures.insert_or_assign(upload->first, std::move(entry));
            }

            upload = m_thumbnailUploads.erase(upload);
            continue;
        }

        ++upload;
    }

    for(auto job = m_thumbnailJobs.begin(); job != m_thumbnailJobs.end();)
    {
        if(!job->recorded && !job->submitted && !job->failed)
        {
            ResolveThumbnailJobTextures(*job);
        }

        const bool complete = job->submitted && completedFence >= job->fence;
        const bool abandoned = job->failed && !job->recorded && !job->submitted;

        if(!complete && !abandoned)
        {
            ++job;
            continue;
        }

        if(complete && job->capture)
        {
            if(!ThumbnailFrameBudget::MayStart())
            {
                ++job;
                continue;
            }

            const ThumbnailFrameBudget::Item item;

            // No waits: the render and its copy share this already-completed submission.
            MaterialThumbnailWorker::StoreRequest store;
            store.projectRoot = job->prepared.projectRoot;
            store.registry = job->prepared.registry;
            store.request = job->prepared.request;
            store.fingerprint = job->prepared.fingerprint;
            store.diskSource = job->prepared.diskSource;
            store.pixels.width = kExtent;
            store.pixels.height = kExtent;
            store.pixels.pixels.resize(kExtent * kExtent * 4);
            const auto footprint = ThumbnailSliceFootprint(job->readbackSlice);
            const D3D12_RANGE range{static_cast<SIZE_T>(footprint.Offset),
                static_cast<SIZE_T>(footprint.Offset + m_thumbnailBufferSize)};
            void* mapped = nullptr;

            if(SUCCEEDED(m_thumbnailReadback->Map(0, &range, &mapped)))
            {
                for(size_t row = 0; row < kExtent; ++row)
                {
                    memcpy(store.pixels.pixels.data() + row * kExtent * 4,
                        static_cast<unsigned char*>(mapped) + footprint.Offset + row * footprint.Footprint.RowPitch, kExtent * 4);
                }

                const D3D12_RANGE written{0, 0};
                m_thumbnailReadback->Unmap(0, &written);
                m_thumbnailWorker.SubmitStore(std::move(store));
            }
            else
            {
                Log::Warning("Material thumbnail disk capture skipped: Cannot map completed material thumbnail readback.");
            }
        }

        for(auto [slices, slice] : {std::pair{&m_uploadSlices, job->uploadSlice}, std::pair{&m_readbackSlices, job->readbackSlice}})
        {
            if(slice != SIZE_MAX)
            {
                (*slices)[slice].used = false;
            }
        }

        if(job->destination)
        {
            job->destination->busy = false;

            if(abandoned)
            {
                job->destination->stale = true;
            }
        }

        job = m_thumbnailJobs.erase(job);
    }

    // Rejected uploads were reported to their jobs above; nothing references them any more.
    std::erase_if(m_thumbnailUploads, [](const auto& entry)
    {
        const auto state = entry.second->GetState();
        return state == PreparedTextureUpload::State::Rejected || state == PreparedTextureUpload::State::Cancelled;
    });
}

MaterialPreviewRenderer::ThumbnailImage* MaterialPreviewRenderer::FindThumbnailImage(
    const std::filesystem::path& root,
    const std::string& identity)
{
    ThumbnailImage* result = nullptr;
    const auto indexed = m_thumbnailIndex.find(identity);

    if(indexed == m_thumbnailIndex.end())
    {
        return nullptr;
    }

    for(const size_t slot : indexed->second)
    {
        auto& image = m_thumbnailImages[slot];

        if(!image.stale && image.projectRoot == root && (!result || image.revision > result->revision))
        {
            result = &image;
        }
    }

    return result;
}

void MaterialPreviewRenderer::IndexThumbnailImage(ThumbnailImage& image, const std::string& identity)
{
    if(!image.materialIdentity.empty())
    {
        const auto previous = m_thumbnailIndex.find(image.materialIdentity);

        if(previous != m_thumbnailIndex.end())
        {
            std::erase(previous->second, image.slot);

            if(previous->second.empty())
            {
                m_thumbnailIndex.erase(previous);
            }
        }
    }

    image.materialIdentity = identity;

    if(!identity.empty())
    {
        m_thumbnailIndex[identity].push_back(image.slot);
    }
}

bool MaterialPreviewRenderer::IsThumbnailAdmitted(
    const std::filesystem::path& root, const std::string& identity) const
{
    // The working set holds identities of the current project only (another project's request discards it first).
    return !m_thumbnailWorkingSetActive || (m_thumbnailWorkingSet.contains(identity) && root.native() == m_thumbnailProject.native());
}

bool MaterialPreviewRenderer::CanAcquireThumbnailImage(
    std::uint64_t completedFence, const std::filesystem::path& root, const std::string& identity) const
{
    if(m_thumbnailImages.size() < kThumbnailImageCapacity)
    {
        return true;
    }

    for(const auto& image : m_thumbnailImages)
    {
        const bool sameMaterial = image.projectRoot == root && image.materialIdentity == identity;
        const bool pinned = IsThumbnailPinned(image);

        if((!pinned || sameMaterial) && !image.busy && !image.recorded &&
           !image.awaitingDisplaySubmission && image.generationFence <= completedFence && image.displayFence <= completedFence)
        {
            return true;
        }
    }

    return false;
}

MaterialPreviewRenderer::ThumbnailImage* MaterialPreviewRenderer::AcquireThumbnailImage(
    std::uint64_t completedFence, const std::filesystem::path& root, const std::string& identity)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::Editor);

    ThumbnailImage* victim = nullptr;

    for(auto& image : m_thumbnailImages)
    {
        const bool sameMaterial = image.projectRoot == root && image.materialIdentity == identity;
        const bool pinned = IsThumbnailPinned(image);

        if((pinned && !sameMaterial) || image.busy || image.recorded || image.awaitingDisplaySubmission ||
           image.generationFence > completedFence || image.displayFence > completedFence)
        {
            continue;
        }

        if(!victim || image.lastUse < victim->lastUse)
        {
            victim = &image;
        }
    }

    if(m_thumbnailImages.size() < kThumbnailImageCapacity)
    {
        m_thumbnailImages.emplace_back();
        victim = &m_thumbnailImages.back();
        victim->slot = m_thumbnailImages.size() - 1;
    }

    if(!victim)
    {
        return nullptr;
    }

    auto& diagnostics = MaterialThumbnailDiagnostics::Get();
    MaterialThumbnailDiagnostics::Add(victim->color.GetResource() ? diagnostics.imagesReused : diagnostics.imagesCreated);

    // The allocation is always 256x256 RGBA8. Reuse it only after every reference retires. The new serial
    // invalidates every resident handle that referred to the previous assignment of this entry.
    IndexThumbnailImage(*victim, {});
    auto allocation = std::move(victim->color);
    const auto slot = victim->slot;
    *victim = ThumbnailImage{};
    victim->color = std::move(allocation);
    victim->slot = slot;
    victim->serial = ++m_thumbnailImageSerial;
    victim->lastSeen = std::chrono::steady_clock::now();

    // Material fixes: an SRV-only display texture (renders are copied in from m_thumbnailTarget).
    if(!victim->color.GetResource() && !CreateThumbnailDisplay(victim->color, L"Cached Material Thumbnail Display"))
    {
        throw std::runtime_error("Cannot allocate a material thumbnail display image.");
    }

    return victim;
}

std::filesystem::path MaterialPreviewRenderer::ResolveThumbnailRoot(const ProjectPaths& paths, std::error_code& error)
{
    error.clear();

    // UI lookups call this per visible tile per frame. The canonical root is recomputed when the
    // project root changes; preparation still re-resolves everything it validates.
    if(m_thumbnailRootCanonical.empty() || m_thumbnailRootSource != paths.GetRoot())
    {
        auto canonical = std::filesystem::canonical(paths.GetRoot(), error);

        if(error)
        {
            return {};
        }

        m_thumbnailRootSource = paths.GetRoot();
        m_thumbnailRootCanonical = std::move(canonical);
    }

    return m_thumbnailRootCanonical;
}

bool MaterialPreviewRenderer::RequestSavedThumbnail(
    const ProjectPaths& paths,
    const ProjectAssetRegistry& registry,
    const AssetID& id,
    std::uint64_t completedFence,
    std::string& error)
{
    if(m_recording || m_quarantined)
    {
        error = "Preview resources are awaiting a recording outcome or checked recovery.";
        return false;
    }

    error.clear();

    try
    {
        if(!m_initialized || completedFence == UINT64_MAX)
        {
            throw std::runtime_error("Thumbnail renderer unavailable or device removed.");
        }

        std::error_code rootError;
        const auto root = ResolveThumbnailRoot(paths, rootError);

        if(rootError)
        {
            throw std::runtime_error("Cannot resolve the thumbnail project root: " + rootError.message());
        }

        const auto identity = id.ToReference();
        const auto* record = registry.Find(id);

        if(!record || record->type != AssetType::Material)
        {
            MarkThumbnailStale(root, identity);

            throw std::runtime_error("Thumbnail requires a registered Material AssetID.");
        }

        if(root != m_thumbnailProject)
        {
            DiscardThumbnailRequests();
            m_thumbnailProject = root;
        }

        if(m_thumbnailWorkingSetActive && !IsThumbnailAdmitted(root, identity))
        {
            if(m_thumbnailWorkingSet.size() >= kThumbnailImageCapacity)
            {
                error = "Material thumbnail is outside the visible working set.";
                return false;
            }

            m_thumbnailWorkingSet.insert(identity);
        }

        m_lastThumbnailIdentity = identity;
        auto* image = FindThumbnailImage(root, identity);

        if(image)
        {
            image->lastUse = ++m_thumbnailUseSerial;
            const auto now = std::chrono::steady_clock::now();
            image->lastSeen = now;

            // Full content/dependency validation is throttled, not repeated for every UI call.
            if(now < image->nextValidation)
            {
                return true;
            }
        }

        // Editor speed P2: requests share one immutable registry snapshot per registry revision (no copy per request).
        const auto& snapshot = ThumbnailRegistrySnapshot(registry);

        for(auto* queue : {&m_thumbnailRequests, &m_thumbnailRevalidations})
        {
            for(auto& pending : *queue)
            {
                if(pending.projectRoot == root && pending.id == id)
                {
                    // Keep the latest registry without changing this request's queue position.
                    pending.registry = snapshot;
                    return true;
                }
            }
        }

        if(IsThumbnailInFlight(root, id))
        {
            return true;
        }

        // A displayed image due for validation waits in the low-priority lane; anything else is a generation.
        if(image && image->ready && !image->busy)
        {
            if(m_thumbnailRevalidations.size() < kThumbnailQueueCapacity)
            {
                m_thumbnailRevalidations.push_back({root, snapshot, id, true});
            }

            return true;
        }

        if(m_thumbnailRequests.size() >= kThumbnailQueueCapacity)
        {
            throw std::runtime_error("Material thumbnail request queue is full; retry later.");
        }

        m_thumbnailRequests.push_back({root, snapshot, id, false});
        return true;
    }
    catch(const std::exception& exception)
    {
        error = exception.what();
        return false;
    }
}

void MaterialPreviewRenderer::BeginThumbnailWorkingSet()
{
    if(m_recording || m_quarantined)
    {
        return;
    }

    m_thumbnailWorkingSetActive = true;
    m_thumbnailWorkingSet.clear();
    ++m_thumbnailWorkingSetEpoch;
}

bool MaterialPreviewRenderer::IsThumbnailPinned(const ThumbnailImage& image) const
{
    // Pinned by this enumeration's working set, either as an admitted request or a resident fast-path display.
    return !image.stale && m_thumbnailWorkingSetActive &&
        (image.pinnedEpoch == m_thumbnailWorkingSetEpoch || IsThumbnailAdmitted(image.projectRoot, image.materialIdentity));
}

MaterialPreviewRenderer::ResidentThumbnail MaterialPreviewRenderer::PinResidentThumbnail(
    const DescriptorHeap& heap, size_t slot, std::uint64_t serial, D3D12_GPU_DESCRIPTOR_HANDLE& srv)
{
    if(m_recording || m_quarantined || !m_initialized || !m_thumbnailWorkingSetActive ||
        slot >= m_thumbnailImages.size())
    {
        return ResidentThumbnail::Invalid;
    }

    auto& image = m_thumbnailImages[slot];

    // Same conditions as GetThumbnailImage; the serial proves the entry still holds the displayed assignment.
    if(image.serial != serial || !image.ready || image.stale || image.recorded)
    {
        return ResidentThumbnail::Invalid;
    }

    const auto now = std::chrono::steady_clock::now();

    if(now >= image.nextValidation)
    {
        return ResidentThumbnail::ValidationDue;
    }

    image.pinnedEpoch = m_thumbnailWorkingSetEpoch;
    image.lastUse = ++m_thumbnailUseSerial;
    image.lastSeen = now;
    image.awaitingDisplaySubmission = true;
    srv = heap.GetGPUHandle(image.color.GetDescriptorIndex());
    return ResidentThumbnail::Display;
}

void MaterialPreviewRenderer::DiscardThumbnailRequests()
{
    if(m_recording || m_quarantined)
    {
        return;
    }

    m_thumbnailRequests.clear();
    m_thumbnailRevalidations.clear();
    m_thumbnailWorkingSet.clear();

    // Queued worker requests are dropped; one already running returns a result that ApplyThumbnailResults drops if its
    // material is no longer admitted.
    for(const auto& dropped : m_thumbnailWorker.DropQueued([](const MaterialThumbnailWorker::Request&)
        {
            return false;
        }))
    {
        std::erase(m_thumbnailDispatched, std::pair{dropped.projectRoot, dropped.id.ToReference()});
    }

    std::erase_if(m_thumbnailResults, [](const MaterialThumbnailWorker::Result& result)
    {
        return !result.fromStore;
    });
}

void MaterialPreviewRenderer::InvalidateThumbnailImages()
{
    if(m_recording || m_quarantined)
    {
        return;
    }

    // Editor speed P1 (decision T1): content digests are trusted while size and modification time are unchanged, so
    // marking the images stale is enough: every one revalidates, and an edited file is re-hashed.
    for(auto& image : m_thumbnailImages)
    {
        image.stale = true;
    }
}

void MaterialPreviewRenderer::RevalidateThumbnailImages()
{
    for(auto& image : m_thumbnailImages)
    {
        image.nextValidation = {};
    }
}

void MaterialPreviewRenderer::SetThumbnailValidationInterval(std::chrono::milliseconds interval)
{
    if(interval == m_thumbnailValidationInterval)
    {
        return;
    }

    m_thumbnailValidationInterval = interval;
    const auto latest = std::chrono::steady_clock::now() + interval;

    // A shorter interval applies to images validated under the longer one at once.
    for(auto& image : m_thumbnailImages)
    {
        image.nextValidation = (std::min)(image.nextValidation, latest);
    }
}

void MaterialPreviewRenderer::InvalidateThumbnailSource(const std::filesystem::path& path)
{
    if(m_recording || m_quarantined)
    {
        return;
    }

    std::error_code error;
    const auto canonical = std::filesystem::weakly_canonical(path, error);

    if(error)
    {
        InvalidateThumbnailImages();
        return;
    }

    ContentDigestCache::Invalidate(canonical);

    // Only CPU validity changes. Existing GPU and current UI references stay protected.
    for(auto& image : m_thumbnailImages)
    {
        image.stale = true;
    }
}

void MaterialPreviewRenderer::ProcessThumbnailRequests(std::uint64_t completedFence)
{
    if(!m_initialized || completedFence == UINT64_MAX)
    {
        return;
    }

    const auto admitted = [this](const auto& pending)
    {
        return IsThumbnailAdmitted(pending.projectRoot, pending.id.ToReference());
    };

    std::erase_if(m_thumbnailRequests, std::not_fn(admitted));
    std::erase_if(m_thumbnailRevalidations, std::not_fn(admitted));

    for(const auto& dropped : m_thumbnailWorker.DropQueued(admitted))
    {
        std::erase(m_thumbnailDispatched, std::pair{dropped.projectRoot, dropped.id.ToReference()});
    }

    auto& diagnostics = MaterialThumbnailDiagnostics::Get();
    const auto submit = [&](const ThumbnailRequest& pending, MaterialThumbnailWorker::Lane lane, std::string currentFingerprint)
    {
        MaterialThumbnailDiagnostics::Add(diagnostics.validations);
        m_thumbnailDispatched.emplace_back(pending.projectRoot, pending.id.ToReference());
        m_thumbnailWorker.Submit({pending.projectRoot, pending.id, pending.registry, std::move(currentFingerprint), lane, 0});
    };

    // Generation lane: a few requests at a time, each only when a destination image can be assigned. Admission precedes
    // material parsing, hashing, disk I/O and resource creation, as before.
    size_t attempts = m_thumbnailRequests.size();

    while(!m_thumbnailRequests.empty() && attempts-- > 0 &&
        m_thumbnailWorker.Outstanding(MaterialThumbnailWorker::Lane::Generation) < kThumbnailWorkerRequests)
    {
        auto pending = std::move(m_thumbnailRequests.front());
        m_thumbnailRequests.pop_front();
        const auto identity = pending.id.ToReference();
        const auto* resident = FindThumbnailImage(pending.projectRoot, identity);

        if((!resident || !resident->ready) && !CanAcquireThumbnailImage(completedFence, pending.projectRoot, identity))
        {
            // Round-robin pressure retries prevent a blocked material starving later jobs.
            m_thumbnailRequests.push_back(std::move(pending));
            continue;
        }

        submit(pending, MaterialThumbnailWorker::Lane::Generation, {});
    }

    // Revalidation lane: displayed images, only while no generation work is queued, running or waiting for a destination.
    const bool generationIdle = m_thumbnailRequests.empty() &&
        m_thumbnailWorker.Outstanding(MaterialThumbnailWorker::Lane::Generation) == 0 &&
        std::none_of(m_thumbnailResults.begin(), m_thumbnailResults.end(), [](const auto& result)
        {
            return !result.fromStore;
        });

    while(generationIdle && !m_thumbnailRevalidations.empty() &&
        m_thumbnailWorker.Outstanding(MaterialThumbnailWorker::Lane::Revalidation) < kThumbnailWorkerRequests)
    {
        auto pending = std::move(m_thumbnailRevalidations.front());
        m_thumbnailRevalidations.pop_front();
        const auto* image = FindThumbnailImage(pending.projectRoot, pending.id.ToReference());

        if(!image || !image->ready || image->busy)
        {
            // The displayed image went stale or is being replaced meanwhile: this is a generation now.
            pending.revalidation = false;
            m_thumbnailRequests.push_back(std::move(pending));
            continue;
        }

        submit(pending, MaterialThumbnailWorker::Lane::Revalidation, image->fingerprint);
    }
}

void MaterialPreviewRenderer::PollThumbnailCapture(std::uint64_t completedFence)
{
    if(m_recording || m_quarantined)
    {
        return;
    }

    const ThumbnailFrameBudget::EntryPoint frameTiming;
    RetireInteractive(completedFence);
    PollMeshGPUFences(completedFence);

    // UINT64_MAX indicates device removal, not proof of completion.
    if(completedFence != UINT64_MAX)
    {
        m_completedTextureFence = completedFence;
    }

    PollPreviewTextureLoads(completedFence);
    PollThumbnailJobs(completedFence);
    ApplyThumbnailResults(completedFence);
    ProcessThumbnailRequests(completedFence);
    ReleaseIdleThumbnailImages(completedFence);
}

void MaterialPreviewRenderer::ReleaseIdleThumbnailImages(std::uint64_t completedFence)
{
    const auto now = std::chrono::steady_clock::now();

    if(!m_initialized || completedFence == UINT64_MAX || now - m_lastIdleImageRelease < std::chrono::seconds(1))
    {
        return;
    }

    m_lastIdleImageRelease = now;

    // Material images: the texture of an assignment nobody displayed or requested for kIdleImageRelease (sooner while many
    // are allocated) is released (the entry keeps its slot; a new serial invalidates resident handles). It regenerates,
    // usually from the disk cache.
    const size_t allocated = static_cast<size_t>(std::count_if(m_thumbnailImages.begin(), m_thumbnailImages.end(),
        [](const ThumbnailImage& image) { return image.color.GetResource() != nullptr; }));
    const auto idleLimit = allocated > kIdleImageSoftLimit ?
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(kIdleImageReleaseUnderPressure) :
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(kIdleImageRelease);

    for(auto& image : m_thumbnailImages)
    {
        if(!image.color.GetResource() || IsThumbnailPinned(image) || image.busy || image.recorded ||
           image.awaitingDisplaySubmission || image.generationFence > completedFence || image.displayFence > completedFence ||
           now - image.lastSeen < idleLimit)
        {
            continue;
        }

        IndexThumbnailImage(image, {});
        image.color.Shutdown();
        const auto slot = image.slot;
        image = ThumbnailImage{};
        image.slot = slot;
        image.stale = true;
        image.serial = ++m_thumbnailImageSerial;
    }

    // Mesh images whose every requester discarded them (no preparation entry left) are released once retired, instead of
    // waiting for capacity eviction.
    for(auto job = m_meshJobs.begin(); job != m_meshJobs.end();)
    {
        const bool retired = !job->recorded && !job->awaitingDisplaySubmission && !job->vertices && !job->indices &&
            job->fence <= m_meshCompletedFence && job->displayFence <= m_meshCompletedFence;

        if(!job->stale || !retired || m_meshPreparation.Find(job->ticket) != nullptr)
        {
            ++job;
            continue;
        }

        m_meshPreparation.Discard(job->ticket);
        m_meshConsumers.erase(job->ticket);
        std::erase(m_meshTickets, job->ticket);
        job->color.Shutdown();
        job = m_meshJobs.erase(job);
    }
}

std::optional<MaterialPreviewImage> MaterialPreviewRenderer::GetThumbnailImage(const DescriptorHeap& heap)
{
    if(m_recording || m_quarantined)
    {
        return std::nullopt;
    }

    const auto id = AssetID::ParseReference(m_lastThumbnailIdentity);

    if(!id || m_thumbnailProject.empty())
    {
        return std::nullopt;
    }

    return GetThumbnailImage(heap, ProjectPaths(m_thumbnailProject), *id);
}

std::optional<MaterialPreviewImage> MaterialPreviewRenderer::GetThumbnailImage(
    const DescriptorHeap& heap,
    const ProjectPaths& paths,
    const AssetID& id)
{
    if(m_recording || m_quarantined)
    {
        return std::nullopt;
    }

    if(!m_initialized)
    {
        return std::nullopt;
    }

    std::error_code error;
    const auto root = ResolveThumbnailRoot(paths, error);
    auto* image = error || !IsThumbnailAdmitted(root, id.ToReference()) ? nullptr : FindThumbnailImage(root, id.ToReference());

    if(!image || !image->ready || image->stale || image->recorded)
    {
        return std::nullopt;
    }

    image->lastUse = ++m_thumbnailUseSerial;
    image->lastSeen = std::chrono::steady_clock::now();
    image->awaitingDisplaySubmission = true;
    MaterialPreviewImage result{heap.GetGPUHandle(image->color.GetDescriptorIndex()),
        image->projectRoot, image->materialIdentity, image->revision};
    result.cacheSlot = image->slot;
    result.cacheSerial = image->serial;
    return result;
}

std::optional<MaterialPreviewImage> MaterialPreviewRenderer::GetImage(const DescriptorHeap& heap) const
{
    if(m_recording || m_quarantined)
    {
        return std::nullopt;
    }

    if(!m_initialized || !m_inspector.outputValid || !m_inspector.request)
    {
        return std::nullopt;
    }

    // Asset editor tabs: an interactive view's image covers the top-left part of its (larger) attachment.
    if(const auto& view = m_inspector.request->view)
    {
        if(!m_interactive)
        {
            return std::nullopt;
        }

        MaterialPreviewImage image{heap.GetGPUHandle(m_interactive->displayColor.GetSRVIndex()),
            m_inspector.request->projectRoot, m_inspector.request->materialIdentity, m_inspector.request->revision};
        image.uvMax[0] = float((std::min)(view->width, m_interactive->width)) / float(m_interactive->width);
        image.uvMax[1] = float((std::min)(view->height, m_interactive->height)) / float(m_interactive->height);
        return image;
    }

    return MaterialPreviewImage{heap.GetGPUHandle(m_inspector.displayColor.GetSRVIndex()),
        m_inspector.request->projectRoot, m_inspector.request->materialIdentity, m_inspector.request->revision};
}

void MaterialPreviewRenderer::PrepareTextures(
    const std::optional<MaterialPreviewRequest>& request,
    const ProjectAssetRegistry& registry)
{
    if(m_recording || m_quarantined)
    {
        return;
    }

    SetRequest(request);
    PrepareInteractive(request, registry);

    const auto preparation = PrepareJobTextures(request, registry, m_inspector.dependencies);

    if(preparation == TexturePreparation::Ready)
    {
        m_inspector.outputValid = false;
    }

    m_inspector.dependencies.ready = preparation == TexturePreparation::Ready ||
        preparation == TexturePreparation::Unchanged;
}

bool MaterialPreviewRenderer::ReclaimTexture(const std::array<Texture*, 10>& preparing)
{
    auto victim = m_textureCache.end();

    for(auto entry = m_textureCache.begin(); entry != m_textureCache.end(); ++entry)
    {
        const auto* texture = &entry->second.texture;
        const auto contains = [texture](const auto& textures)
        {
            return std::find(textures.begin(), textures.end(), texture) != textures.end();
        };

        if(entry->second.awaitingSubmission || entry->second.submissionFence > m_completedTextureFence ||
           contains(m_inspector.dependencies.textures) || contains(preparing))
        {
            continue;
        }

        if(victim == m_textureCache.end() || entry->second.lastUse < victim->second.lastUse)
        {
            victim = entry;
        }
    }

    if(victim == m_textureCache.end())
    {
        return false;
    }

    victim->second.texture.Shutdown();
    m_textureCache.erase(victim);
    return true;
}

MaterialPreviewRenderer::TexturePreparation MaterialPreviewRenderer::PrepareJobTextures(
    const std::optional<MaterialPreviewRequest>& request,
    const ProjectAssetRegistry& registry,
    TextureDependencies& dependencies)
{
    if(!m_initialized || !request)
    {
        if(m_previewSignature)
        {
            // No preview: queued decodes stop; uploads already recorded finish into the cache.
            m_previewSignature.reset();
            m_previewKeys = {};
            ResolvePreviewKeys(MaterialPreviewRequest{}, registry);
        }

        dependencies = {};
        return TexturePreparation::Unchanged;
    }

    // Material fixes (2026-12-24): nothing here decodes, uploads or waits. Keys (which stat the files) resolve again only when
    // the request's textures, its refresh revision or the registry changed, or once per kPreviewKeyRecheck for edits on disk.
    const auto now = std::chrono::steady_clock::now();
    PreviewKeySignature signature{request->projectRoot, request->textures, request->dependencyRevision, registry.GetRevision()};
    const bool signatureChanged = !m_previewSignature || *m_previewSignature != signature;

    if(signatureChanged || now - m_previewKeysResolved >= kPreviewKeyRecheck)
    {
        const auto previousKeys = m_previewKeys;
        ResolvePreviewKeys(*request, registry);
        m_previewSignature = std::move(signature);
        m_previewKeysResolved = now;

        if(previousKeys != m_previewKeys)
        {
            m_previewLoadsChanged = true;
        }
    }

    if(!signatureChanged && !m_previewLoadsChanged && dependencies.ready)
    {
        return TexturePreparation::Unchanged;
    }

    m_previewLoadsChanged = false;

    // Bind what is ready; the rest renders with its scalar fallback until its texture arrives (another Ready then).
    TextureDependencies prepared;
    prepared.request = request;
    prepared.complete = true;

    for(size_t index = 0; index < m_previewKeys.size(); ++index)
    {
        if(!m_previewKeys[index])
        {
            continue;
        }

        const auto cached = m_textureCache.find(*m_previewKeys[index]);

        if(cached != m_textureCache.end())
        {
            cached->second.lastUse = ++m_textureUseSerial;
            prepared.textures[index] = &cached->second.texture;
            continue;
        }

        const auto load = m_previewLoads.find(*m_previewKeys[index]);

        if(load == m_previewLoads.end() || !load->second.failed)
        {
            prepared.complete = false;
        }
    }

    const bool changed = !dependencies.ready || dependencies.textures != prepared.textures ||
        !dependencies.request || dependencies.request->projectRoot != request->projectRoot ||
        dependencies.request->textures != request->textures ||
        dependencies.request->dependencyRevision != request->dependencyRevision;
    prepared.ready = true;
    dependencies = std::move(prepared);
    return changed ? TexturePreparation::Ready : TexturePreparation::Unchanged;
}

void MaterialPreviewRenderer::ResolvePreviewKeys(const MaterialPreviewRequest& request, const ProjectAssetRegistry& registry)
{
    m_previewKeys = {};
    const bool report = !m_previewSignature || m_previewSignature->projectRoot != request.projectRoot ||
        m_previewSignature->textures != request.textures || m_previewSignature->dependencyRevision != request.dependencyRevision;
    const ProjectPaths paths(request.projectRoot);
    std::filesystem::path root;

    for(size_t index = 0; index < request.textures.size(); ++index)
    {
        if(!request.textures[index])
        {
            continue;
        }

        try
        {
            const auto id = AssetID::ParseReference(*request.textures[index]);
            const auto* record = id ? registry.Find(*id) : nullptr;

            if(!record || record->type != AssetType::Texture)
            {
                // Existing missing registrations use the established scalar fallback.
                if(id && !record)
                {
                    continue;
                }

                throw std::runtime_error("Reference is invalid or registered with a non-Texture type.");
            }

            const auto resolved = ProjectAssetResolver::Resolve(paths, registry, *id);

            if(resolved.status == AssetAvailability::Missing)
            {
                continue;
            }

            if(resolved.status != AssetAvailability::Available)
            {
                throw std::runtime_error("Texture is inaccessible or has an unsafe path: " + id->ToReference());
            }

            if(root.empty())
            {
                root = std::filesystem::canonical(paths.GetRoot());
            }

            const auto interpretation = CookedSurface::Interpretation(index);
            TextureKey key{root, id->ToString(), interpretation, resolved.resolvedPath,
                std::filesystem::last_write_time(resolved.resolvedPath), std::filesystem::file_size(resolved.resolvedPath),
                "preview" + std::to_string(kPreviewTextureExtent) + ":refresh:" + std::to_string(request.dependencyRevision)};

            if(!m_textureCache.contains(key) && !m_previewLoads.contains(key))
            {
                auto& load = m_previewLoads[key];
                load.ticket = ++m_previewTicket;
                m_thumbnailWorker.SubmitTexture({load.ticket, resolved.resolvedPath, interpretation, kPreviewTextureExtent});
            }

            m_previewKeys[index] = std::move(key);
        }
        catch(const std::exception& error)
        {
            if(report)
            {
                Log::Error(std::string("Material preview texture load failed: ") + error.what());
            }
        }
    }

    // Loads the preview no longer needs: queued decodes are dropped, and entries that hold no GPU work in flight are forgotten
    // (a decode already running returns a result nobody claims). Recorded or submitted uploads finish into the cache.
    std::vector<std::uint64_t> wanted;

    for(const auto& key : m_previewKeys)
    {
        const auto load = key ? m_previewLoads.find(*key) : m_previewLoads.end();

        if(load != m_previewLoads.end())
        {
            wanted.push_back(load->second.ticket);
        }
    }

    m_thumbnailWorker.DropQueuedTextures(wanted);

    std::erase_if(m_previewLoads, [&wanted](const auto& entry)
    {
        const auto& load = entry.second;
        const auto state = load.upload ? load.upload->GetState() : PreparedTextureUpload::State::Queued;
        // Recorded, submitted or uncertain uploads may still be read by the GPU; Ready ones move into the cache at the poll.
        const bool inFlight = state == PreparedTextureUpload::State::Recorded ||
            state == PreparedTextureUpload::State::Submitted || state == PreparedTextureUpload::State::Uncertain ||
            state == PreparedTextureUpload::State::Ready;
        return std::find(wanted.begin(), wanted.end(), load.ticket) == wanted.end() && !inFlight;
    });
}

void MaterialPreviewRenderer::PollPreviewTextureLoads(std::uint64_t completedFence)
{
    if(!m_initialized || completedFence == UINT64_MAX)
    {
        return;
    }

    for(auto& result : m_thumbnailWorker.TakeTextureResults())
    {
        const auto load = std::find_if(m_previewLoads.begin(), m_previewLoads.end(), [&result](const auto& entry)
        {
            return entry.second.ticket == result.ticket && !entry.second.upload && !entry.second.failed;
        });

        if(load == m_previewLoads.end())
        {
            continue; // No longer wanted.
        }

        if(!result.image)
        {
            load->second.failed = true;
            m_previewLoadsChanged = true;
            Log::Error("Material preview texture load failed: " + result.error);
            continue;
        }

        load->second.upload = std::make_unique<PreparedTextureUpload>(result.image, result.image->firstMip);
    }

    for(auto load = m_previewLoads.begin(); load != m_previewLoads.end();)
    {
        auto& upload = load->second.upload;

        if(!upload)
        {
            ++load;
            continue;
        }

        upload->Poll(completedFence);
        const auto state = upload->GetState();

        if(state == PreparedTextureUpload::State::Ready &&
           (m_textureCache.size() < kTextureCapacity || ReclaimTexture({})))
        {
            CachedTexture entry;

            if(upload->Take(entry.texture))
            {
                entry.lastUse = ++m_textureUseSerial;
                m_textureCache.insert_or_assign(load->first, std::move(entry));
            }

            m_previewLoadsChanged = true;
            load = m_previewLoads.erase(load);
            continue;
        }

        if(state == PreparedTextureUpload::State::Rejected || state == PreparedTextureUpload::State::Cancelled)
        {
            upload.reset();
            load->second.failed = true;
            m_previewLoadsChanged = true;
        }

        ++load;
    }
}

bool MaterialPreviewRenderer::RecordPreviewTextureUploads(const RecordingContext& context)
{
    size_t stagingInFlight = 0;

    for(const auto& [key, load] : m_previewLoads)
    {
        const auto state = load.upload ? load.upload->GetState() : PreparedTextureUpload::State::Ready;

        if(state == PreparedTextureUpload::State::Recorded || state == PreparedTextureUpload::State::Submitted)
        {
            stagingInFlight += load.upload->StagingBytes();
        }
    }

    for(auto& [key, load] : m_previewLoads)
    {
        if(!load.upload || load.upload->GetState() != PreparedTextureUpload::State::Queued)
        {
            continue;
        }

        if(!ThumbnailFrameBudget::MayStart())
        {
            break;
        }

        const ThumbnailFrameBudget::Item item;
        std::string error;
        const size_t availableStaging = stagingInFlight < ThumbnailUploadStagingBytes ?
            ThumbnailUploadStagingBytes - stagingInFlight : 0;
        const auto result = load.upload->Record(m_device, *m_heap, context.commandList, context.generation, context.frameSlot,
            availableStaging, error);

        if(result == PreparedTextureUpload::RecordResult::Recorded)
        {
            stagingInFlight += load.upload->StagingBytes();
        }
        else if(result == PreparedTextureUpload::RecordResult::Deferred)
        {
            break;
        }
        else if(load.upload->GetState() == PreparedTextureUpload::State::Uncertain)
        {
            // Commands may have been emitted: the recording cannot be trusted (the Renderer discards it).
            Log::Error("Material preview texture upload failed while recording: " + error);
            return false;
        }
        else
        {
            Log::Error("Material preview texture upload rejected: " + error);
        }
    }

    return true;
}

bool MaterialPreviewRenderer::DescribeGeometry(const Mesh& mesh, const Matrix4& model,
    PreviewGeometry& geometry, std::string& error)
{
    error.clear();
    const auto vertexCount = mesh.GetVertexCount();
    const auto indexCount = mesh.GetIndexCount();
    auto* vertices = mesh.GetVertexBufferResource();
    auto* indices = mesh.GetIndexBufferResource();

    if(!mesh.IsIndexed() || !vertices || !indices || vertexCount == 0 || indexCount == 0 ||
        mesh.GetVertexStride() != sizeof(PackedVertex) || mesh.GetIndexFormat() != DXGI_FORMAT_R32_UINT ||
        vertexCount > UINT_MAX / sizeof(PackedVertex) || indexCount > UINT_MAX / sizeof(uint32_t) ||
        mesh.GetVertexBufferAddress() == 0 || mesh.GetIndexBufferAddress() == 0)
    {
        error = "Preview requires populated indexed geometry using the Engine Vertex layout and 32-bit indices.";
        return false;
    }

    const auto expected = CreatePackedVertexLayout();
    const auto& attributes = mesh.GetVertexLayout().GetAttributes();
    const auto& expectedAttributes = expected.GetAttributes();

    if(attributes.size() != expectedAttributes.size())
    {
        error = "Preview vertex attributes do not match the preview pipeline.";
        return false;
    }

    for(size_t i = 0; i < attributes.size(); ++i)
    {
        const auto& actual = attributes[i];
        const auto& required = expectedAttributes[i];

        if(!actual.semantic || std::strcmp(actual.semantic, required.semantic) != 0 ||
            actual.semanticIndex != required.semanticIndex || actual.offset != required.offset || actual.type != required.type)
        {
            error = "Preview vertex attributes do not match the preview pipeline.";
            return false;
        }
    }

    if(vertices->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        indices->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        vertices->GetDesc().Width < vertexCount * sizeof(PackedVertex) ||
        indices->GetDesc().Width < indexCount * sizeof(uint32_t) ||
        !ValidateMeshMetadata(mesh.GetMetadata(), indexCount, error))
    {
        if(error.empty())
        {
            error = "Preview geometry exceeds its GPU buffer allocation.";
        }

        return false;
    }

    PreviewFraming checkedFraming;
    Matrix4 checkedModel;

    if(!FrameMeshBounds(mesh.GetBounds(), checkedFraming, checkedModel, error))
    {
        return false;
    }

    for(const auto& row : model.m)
    {
        for(float value : row)
        {
            if(!std::isfinite(value))
            {
                error = "Preview model transform must be finite.";
                return false;
            }
        }
    }

    // The shader receives the top three rows only (row_major float3x4 previewModel).
    if(model.m[3][0] != 0.0f || model.m[3][1] != 0.0f || model.m[3][2] != 0.0f || model.m[3][3] != 1.0f)
    {
        error = "Preview model transform must be affine.";
        return false;
    }

    PreviewGeometry candidate;
    candidate.vertices = {mesh.GetVertexBufferAddress(), static_cast<UINT>(vertexCount * sizeof(PackedVertex)),
        sizeof(PackedVertex)};
    candidate.indices = {mesh.GetIndexBufferAddress(), static_cast<UINT>(indexCount * sizeof(uint32_t)), DXGI_FORMAT_R32_UINT};
    candidate.indexCount = static_cast<unsigned int>(indexCount);

    candidate.ranges = mesh.GetMetadata().submeshes;
    candidate.bounds = mesh.GetBounds();
    candidate.model = model;
    geometry = candidate;
    return true;
}

bool MaterialPreviewRenderer::FrameMeshBounds(const MeshBounds& bounds, PreviewFraming& framing,
    Matrix4& model, std::string& error)
{
    error.clear();
    const double minimum[] = {bounds.min.x, bounds.min.y, bounds.min.z};
    const double maximum[] = {bounds.max.x, bounds.max.y, bounds.max.z};
    double center[3]{};
    double halfExtent[3]{};

    if(!bounds.valid)
    {
        error = "Preview mesh bounds are unavailable.";
        return false;
    }

    for(size_t axis = 0; axis < 3; ++axis)
    {
        if(!std::isfinite(minimum[axis]) || !std::isfinite(maximum[axis]) || maximum[axis] < minimum[axis])
        {
            error = "Preview mesh bounds must be finite and ordered.";
            return false;
        }

        center[axis] = minimum[axis] * 0.5 + maximum[axis] * 0.5;
        halfExtent[axis] = (maximum[axis] - minimum[axis]) * 0.5;
    }

    const double radius = std::hypot(halfExtent[0], halfExtent[1], halfExtent[2]);

    if(!std::isfinite(radius) || radius <= 0)
    {
        error = "Preview mesh bounds have zero or invalid enclosing radius.";
        return false;
    }

    const float scale = static_cast<float>(1.0 / radius);

    // The unchanged preview shader transforms normals with the model matrix.
    // Reject scales whose normal lengths would underflow/overflow float math.
    if(!std::isfinite(scale) || scale < std::sqrt((std::numeric_limits<float>::min)()) ||
        scale > std::sqrt((std::numeric_limits<float>::max)() / 4.0f))
    {
        error = "Preview bounds require a normalization scale outside the shader's safe float range.";
        return false;
    }

    Matrix4 normalized = Matrix4::Scale(scale, scale, scale);

    for(size_t axis = 0; axis < 3; ++axis)
    {
        // Combine scaling and centering in double before narrowing to float.
        const double translation = -center[axis] * double(scale);

        if(!std::isfinite(translation) || std::abs(translation) > (std::numeric_limits<float>::max)())
        {
            error = "Preview bounds center cannot be represented by a finite normalized transform.";
            return false;
        }

        normalized.m[axis][3] = static_cast<float>(translation);
    }

    // Positive uniform scaling encloses every bounds corner in a unit sphere,
    // including elongated models. Increase its projected radius by 30% while
    // reserving 10% of the half-FOV as margin; material-sphere framing is separate.
    PreviewFraming candidate;
    // Orbit the mesh thumbnail camera 180 degrees around Y to show model fronts.
    const Vector3 originalEye{-2.6f, 1.7f, 3.2f};
    const double originalDistance = originalEye.Length();
    constexpr double halfFov = 0.65 * 0.5;
    constexpr double zoom = 1.30;
    const double zoomDistance = std::sqrt(1.0 + (originalDistance * originalDistance - 1.0) / (zoom * zoom));
    const double minimumDistance = 1.0 / std::sin(halfFov * 0.90);
    const double distance = (std::max)(zoomDistance, minimumDistance);

    candidate.eye = originalEye * static_cast<float>(distance / originalDistance);
    candidate.viewProjection = Matrix4::Perspective(0.65f, 1.0f, 0.1f, 20.0f) *
        Matrix4::LookAt(candidate.eye, Vector3{}, Vector3{0.0f, 1.0f, 0.0f});
    framing = candidate;
    model = normalized;
    return true;
}

bool MaterialPreviewRenderer::RequestMeshThumbnail(const ProjectPaths& paths,
    const ProjectAssetRegistry& registry, const AssetID& id, std::uint64_t& ticket, std::string& error,
    MeshThumbnailConsumer consumer)
{
    if(!m_initialized || m_recording || m_quarantined)
    {
        ticket = 0;
        error = "Mesh thumbnail preparation requires an initialized preview renderer.";
        return false;
    }

    if(!m_meshPreparation.Request(paths, registry, id, ticket, error))
    {
        return false;
    }

    if(std::find(m_meshTickets.begin(), m_meshTickets.end(), ticket) == m_meshTickets.end())
    {
        m_meshTickets.push_back(ticket);
    }

    m_meshConsumers[ticket] |= static_cast<unsigned int>(consumer);

    return true;
}

void MaterialPreviewRenderer::PollMeshThumbnailPreparation(const ProjectPaths& paths,
    const ProjectAssetRegistry& registry)
{
    if(m_recording || m_quarantined || !m_initialized)
    {
        return;
    }

    m_meshPreparation.Poll(paths, registry);

    if(m_meshWriter.valid() && m_meshWriter.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
    {
        try
        {
            m_meshWriter.get();
        }
        catch(...)
        {
            // Optional cache writes are isolated from preview generation.
        }
    }

    for(auto& job : m_meshJobs)
    {
        const auto* prepared = m_meshPreparation.Find(job.ticket);

        if(!prepared || prepared->state == MeshThumbnailPreparation::State::Cancelled ||
            prepared->state == MeshThumbnailPreparation::State::Failed)
        {
            job.stale = true;
            job.ready = false;
            continue;
        }

        if(!job.rendered || job.fence > m_meshCompletedFence || job.stale)
        {
            continue;
        }

        if(!job.validating && !job.ready)
        {
            const auto id = AssetID::ParseReference(job.identity.assetReference);
            std::uint64_t ticket = 0;
            std::string error;
            job.validating = true;

            if(!id || !m_meshPreparation.Request(paths, registry, *id, ticket, error) || ticket != job.ticket)
            {
                job.stale = true;
                job.error = error.empty() ? "Mesh identity changed before thumbnail publication." : error;
            }

            continue;
        }

        if(job.validating && (prepared->state == MeshThumbnailPreparation::State::Prepared ||
            prepared->state == MeshThumbnailPreparation::State::CacheHit))
        {
            job.ready = prepared->identity.sourceFingerprint == job.identity.sourceFingerprint &&
                prepared->identity.units == job.identity.units;
            job.stale = !job.ready;
            job.validating = false;
        }

        if(job.ready && !job.stale)
        {
            PersistMeshImage(job);
        }
    }

    for(const auto ticket : m_meshTickets)
    {
        PrepareMeshGPUJob(ticket);
    }

    std::erase_if(m_meshTickets, [this](std::uint64_t ticket)
        { return m_meshPreparation.Find(ticket) == nullptr; });
}

const MeshThumbnailPreparation::Job* MaterialPreviewRenderer::GetMeshThumbnailPreparation(std::uint64_t ticket) const noexcept
{
    return m_meshPreparation.Find(ticket);
}

void MaterialPreviewRenderer::CancelMeshThumbnailPreparation(std::uint64_t ticket)
{
    m_meshPreparation.Cancel(ticket);

    for(auto& job : m_meshJobs)
    {
        if(job.ticket == ticket)
        {
            job.stale = true;
            job.ready = false;
        }
    }
}

void MaterialPreviewRenderer::DiscardMeshThumbnailPreparation(std::uint64_t ticket, MeshThumbnailConsumer consumer)
{
    const auto owners = m_meshConsumers.find(ticket);

    if(owners != m_meshConsumers.end())
    {
        owners->second &= ~static_cast<unsigned int>(consumer);

        if(owners->second != 0)
        {
            return;
        }

        m_meshConsumers.erase(owners);
    }

    CancelMeshThumbnailPreparation(ticket);
    m_meshPreparation.Discard(ticket);
    std::erase(m_meshTickets, ticket);
}

bool MaterialPreviewRenderer::BeginRecording(std::uint64_t generation)
{
    if(!m_initialized)
    {
        return true; // Renderer also records initialization work before previews exist.
    }

    if(generation == 0 || m_recording || m_quarantined)
    {
        return false;
    }

    RecordingSnapshot snapshot;
    snapshot.generation = generation;
    snapshot.inspectorValid = m_inspector.outputValid;

    snapshot.depthState = m_gBuffer.GetDepth().GetState();
    RenderTarget* targets[] = {&m_gBuffer.GetMaterial(), &m_gBuffer.GetSurface(), &m_gBuffer.GetMotion(),
        &m_gBuffer.GetGeometricNormal(), &m_hdrColor, &m_inspector.displayColor, &m_thumbnailTarget};

    for(auto* target : targets)
    {
        snapshot.targets.push_back({target, target->GetState()});
    }

    for(auto& image : m_thumbnailImages)
    {
        if(image.color.GetResource())
        {
            snapshot.displays.push_back({&image.color, image.color.GetSubresourceStates()});
        }

        snapshot.images.push_back({&image, image.ready, image.recorded});
    }

    for(auto& job : m_meshJobs)
    {
        if(job.color.GetResource())
        {
            snapshot.displays.push_back({&job.color, job.color.GetSubresourceStates()});
        }
    }

    if(m_interactive)
    {
        GBuffer& gBuffer = m_interactive->gBuffer;
        RenderTarget* interactiveTargets[] = {&gBuffer.GetMaterial(), &gBuffer.GetSurface(), &gBuffer.GetMotion(),
            &gBuffer.GetGeometricNormal(), &m_interactive->hdrColor, &m_interactive->displayColor};

        for(auto* target : interactiveTargets)
        {
            snapshot.targets.push_back({target, target->GetState()});
        }

        snapshot.interactiveDepthState = gBuffer.GetDepth().GetState();
    }

    for(auto* cache : {&m_textureCache, &m_thumbnailTextures})
    {
        for(auto& [key, texture] : *cache)
        {
            snapshot.textures.push_back({&texture, texture.texture.GetSubresourceStates(), texture.awaitingSubmission});
        }
    }

    m_recording = std::move(snapshot);
    m_inspector.recorded = false;
    return true;
}

bool MaterialPreviewRenderer::DiscardRecording(std::uint64_t generation)
{
    if(!m_recording)
    {
        return !m_quarantined;
    }

    if(m_recording->generation != generation || m_quarantined)
    {
        return false;
    }

    for(const auto& target : m_recording->targets)
    {
        target.target->RestoreStateAfterAbort(target.state);
    }

    for(const auto& display : m_recording->displays)
    {
        display.texture->RestoreStatesAfterAbort(display.states);
    }

    m_gBuffer.GetDepth().RestoreStateAfterAbort(m_recording->depthState);

    if(m_interactive)
    {
        m_interactive->gBuffer.GetDepth().RestoreStateAfterAbort(m_recording->interactiveDepthState);
    }

    m_interactiveRecorded = false;

    for(auto& texture : m_recording->textures)
    {
        texture.entry->texture.RestoreStatesAfterAbort(texture.states);
        texture.entry->awaitingSubmission = texture.awaitingSubmission;
    }

    for(const auto& image : m_recording->images)
    {
        image.image->ready = image.ready;
        image.image->recorded = image.recorded;
        image.image->awaitingDisplaySubmission = false;
    }

    m_inspector.outputValid = m_recording->inspectorValid;
    m_inspector.recorded = false;

    // Thumbnail jobs recorded into the discarded list record again later; their slices were never submitted.
    for(auto& job : m_thumbnailJobs)
    {
        if(job.recorded)
        {
            for(auto [slices, slice] : {std::pair{&m_uploadSlices, &job.uploadSlice}, std::pair{&m_readbackSlices, &job.readbackSlice}})
            {
                if(*slice != SIZE_MAX)
                {
                    (*slices)[*slice].used = false;
                    *slice = SIZE_MAX;
                }
            }

            job.recorded = false;
            job.capture = false;
        }
    }

    for(auto& [key, upload] : m_thumbnailUploads)
    {
        upload->Discard(generation);
    }

    for(auto& [key, load] : m_previewLoads)
    {
        if(load.upload)
        {
            load.upload->Discard(generation);
        }
    }

    for(auto& job : m_meshJobs)
    {
        if(job.recorded)
        {
            job.staging.Reset();
            job.recorded = false;
            job.recordedBytes = 0;
            job.renderRecorded = false;
        }

        job.awaitingDisplaySubmission = false;
    }

    m_recording.reset();
    return true;
}

void MaterialPreviewRenderer::MarkSubmissionUncertain(std::uint64_t generation)
{
    if(m_recording && m_recording->generation == generation)
    {
        m_quarantined = true;

        for(auto& [key, upload] : m_thumbnailUploads)
        {
            upload->MarkUncertain(generation);
        }

        for(auto& [key, load] : m_previewLoads)
        {
            if(load.upload)
            {
                load.upload->MarkUncertain(generation);
            }
        }
    }
}

namespace
{
    bool CreatePreviewBuffer(ID3D12Device* device, size_t bytes, D3D12_HEAP_TYPE type,
        Microsoft::WRL::ComPtr<ID3D12Resource>& resource)
    {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = type;
        heap.CreationNodeMask = 1;
        heap.VisibleNodeMask = 1;

        D3D12_RESOURCE_DESC description{};
        description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        description.Width = bytes;
        description.Height = 1;
        description.DepthOrArraySize = 1;

        description.MipLevels = 1;
        description.SampleDesc.Count = 1;
        description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        const auto state = type == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ :
            type == D3D12_HEAP_TYPE_READBACK ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COMMON;

        if(FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
            &description, state, nullptr, IID_PPV_ARGS(resource.ReleaseAndGetAddressOf()))))
        {
            return false;
        }

        MemoryRegistry::TrackResource(resource, MemoryCategory::Editor);

        return true;
    }
}

void MaterialPreviewRenderer::PrepareMeshGPUJob(std::uint64_t ticket)
{
    if(std::any_of(m_meshJobs.begin(), m_meshJobs.end(), [ticket](const auto& job)
        { return job.ticket == ticket; }))
    {
        return;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::Editor);

    // Completed images own no geometry. At most one job retains source/destination buffers.
    if(std::any_of(m_meshJobs.begin(), m_meshJobs.end(), [](const auto& job)
        { return job.vertices || job.indices; }))
    {
        return;
    }

    const auto* prepared = m_meshPreparation.Find(ticket);

    if(!prepared || (prepared->state != MeshThumbnailPreparation::State::Prepared &&
        prepared->state != MeshThumbnailPreparation::State::CacheHit))
    {
        return;
    }

    if(m_meshJobs.size() >= kMeshImageCapacity)
    {
        // Only fence-retired images that no unsubmitted frame displays may be evicted. Among those,
        // stale images go first, then the least recently displayed, so visible thumbnails stay resident
        // while the visible set fits the residency budget. An image that was never displayed is still
        // owed to its requester and is evictable only once stale (its requester discarded it).
        auto victim = m_meshJobs.end();

        for(auto job = m_meshJobs.begin(); job != m_meshJobs.end(); ++job)
        {
            const bool retired = !job->recorded && !job->awaitingDisplaySubmission &&
                job->fence <= m_meshCompletedFence && job->displayFence <= m_meshCompletedFence;

            if(!retired || (!job->stale && !job->displayed))
            {
                continue;
            }

            const auto evictionAge = [](const MeshGPUJob& candidate)
            {
                return candidate.stale ? 0 : candidate.lastDisplayUse;
            };

            if(victim == m_meshJobs.end() || evictionAge(*job) < evictionAge(*victim))
            {
                victim = job;
            }
        }

        if(victim == m_meshJobs.end())
        {
            return;
        }

        MeshThumbnailDiagnostics::Add(MeshThumbnailDiagnostics::Get().gpuJobsEvicted);
        m_meshPreparation.Discard(victim->ticket);
        m_meshConsumers.erase(victim->ticket);
        // Remove expired ticket entries after the preparation enumeration completes.
        victim->color.Shutdown();
        m_meshJobs.erase(victim);
    }

    MeshThumbnailDiagnostics::Add(MeshThumbnailDiagnostics::Get().gpuJobsCreated);
    m_meshJobs.emplace_back();
    auto& job = m_meshJobs.back();
    job.ticket = ticket;
    job.identity = prepared->identity;
    job.diskSource = prepared->diskSource;
    job.diskHit = prepared->state == MeshThumbnailPreparation::State::CacheHit;

    if(job.diskHit)
    {
        if(!CreateThumbnailDisplay(job.color, L"Mesh Thumbnail Display") ||
            !m_meshPreparation.TakeCachedPixels(ticket, job.cachedPixels))
        {
            job.error = "Could not prepare cached mesh thumbnail image.";
            job.stale = true;
            return;
        }

        const auto description = job.color.GetResource()->GetDesc();
        m_device->GetCopyableFootprints(&description, 0, 1, 0, &job.footprint, nullptr, nullptr, &job.imageBytes);
        return;
    }

    const auto& geometry = prepared->geometry;
    const size_t vertexBytes = geometry.vertices.size() * sizeof(PackedVertex);
    const size_t indexBytes = geometry.indices.size() * sizeof(std::uint32_t);
    const MeshBounds bounds{geometry.boundsMin, geometry.boundsMax, true};

    if(vertexBytes == 0 || indexBytes == 0 || vertexBytes > MeshThumbnailPreparation::kMaximumJobBytes ||
        indexBytes > MeshThumbnailPreparation::kMaximumJobBytes - vertexBytes ||
        geometry.metadata.submeshes.size() > 4096 ||
        !ValidateMeshMetadata(geometry.metadata, geometry.indices.size(), job.error) ||
        !FrameMeshBounds(bounds, job.framing, job.model, job.error))
    {
        job.error = "Mesh thumbnail geometry exceeds preview limits or has invalid ranges/bounds. " + job.error;
        job.stale = true;
        return;
    }

    if(!CreatePreviewBuffer(m_device, vertexBytes, D3D12_HEAP_TYPE_DEFAULT, job.vertices) ||
        !CreatePreviewBuffer(m_device, indexBytes, D3D12_HEAP_TYPE_DEFAULT, job.indices) ||
        !CreateThumbnailDisplay(job.color, L"Mesh Thumbnail Display"))
    {
        job.error = "Could not allocate preview-owned mesh geometry or thumbnail target.";
        job.vertices.Reset();
        job.indices.Reset();
        job.color.Shutdown();
        job.stale = true;
        return;
    }

    if(!m_meshPreparation.TakeGeometry(ticket, job.geometry))
    {
        job.error = "Prepared mesh geometry became unavailable before upload.";
        job.stale = true;
    }
    else
    {
        job.packedVertices = PackVertices(job.geometry.vertices);
    }

    const auto description = job.color.GetResource()->GetDesc();
    m_device->GetCopyableFootprints(&description, 0, 1, 0, &job.footprint, nullptr, nullptr, &job.imageBytes);
    // Readback is optional. Allocation failure never prevents rendering/display.
    CreatePreviewBuffer(m_device, static_cast<size_t>(job.imageBytes), D3D12_HEAP_TYPE_READBACK, job.readback);
}

bool MaterialPreviewRenderer::HasMeshWork() const
{
    if(std::any_of(m_meshJobs.begin(), m_meshJobs.end(), [](const auto& job) { return bool(job.staging); }))
    {
        return false;
    }

    return std::any_of(m_meshJobs.begin(), m_meshJobs.end(), [this](const auto& job)
    {
        const auto* prepared = m_meshPreparation.Find(job.ticket);
        return !job.stale && !job.rendered && !job.recorded && !job.staging &&
            (job.vertices || job.diskHit) && job.fence <= m_meshCompletedFence && prepared &&
            prepared->state != MeshThumbnailPreparation::State::Cancelled &&
            prepared->state != MeshThumbnailPreparation::State::Failed;
    });
}

bool MaterialPreviewRenderer::RecordMeshJob(const RecordingContext& context)
{
    for(auto& job : m_meshJobs)
    {
        if(job.stale || job.rendered || job.recorded || job.staging || (!job.vertices && !job.diskHit) ||
            job.fence > m_meshCompletedFence)
        {
            continue;
        }

        if(job.diskHit)
        {
            return RecordCachedMeshImage(context, job);
        }

        const auto* prepared = m_meshPreparation.Find(job.ticket);

        if(!prepared || prepared->state == MeshThumbnailPreparation::State::Cancelled ||
            prepared->state == MeshThumbnailPreparation::State::Failed)
        {
            continue;
        }

        const size_t vertexBytes = job.packedVertices.size() * sizeof(PackedVertex);
        const size_t indexBytes = job.geometry.indices.size() * sizeof(std::uint32_t);
        const size_t end = (std::min)(vertexBytes + indexBytes, job.copiedBytes + kMeshUploadBytes);
        const size_t bytes = end - job.copiedBytes;

        if(bytes == 0 || !CreatePreviewBuffer(m_device, bytes, D3D12_HEAP_TYPE_UPLOAD, job.staging))
        {
            job.error = "Could not allocate bounded mesh thumbnail upload staging.";
            job.stale = true;
            return true;
        }

        void* mapped = nullptr;
        const D3D12_RANGE noRead{0, 0};

        if(FAILED(job.staging->Map(0, &noRead, &mapped)))
        {
            job.staging.Reset();
            job.error = "Could not map mesh thumbnail staging buffer.";
            job.stale = true;
            return true;
        }

        const size_t vertexEnd = (std::min)(end, vertexBytes);
        const size_t vertexStart = (std::min)(job.copiedBytes, vertexBytes);
        const size_t vertexCopy = vertexEnd - vertexStart;
        const size_t indexStart = job.copiedBytes > vertexBytes ? job.copiedBytes - vertexBytes : 0;
        const size_t indexCopy = bytes - vertexCopy;

        if(vertexCopy)
        {
            std::memcpy(mapped, reinterpret_cast<const std::byte*>(job.packedVertices.data()) + vertexStart,
                vertexCopy);
        }

        if(indexCopy)
        {
            std::memcpy(static_cast<std::byte*>(mapped) + vertexCopy,
                reinterpret_cast<const std::byte*>(job.geometry.indices.data()) + indexStart, indexCopy);
        }

        job.staging->Unmap(0, nullptr);
        // Protect all referenced allocations before emitting any GPU commands.
        job.recorded = true;
        job.recordedBytes = bytes;

        // Default-heap buffers start/decay to COMMON at ExecuteCommandLists boundaries.
        // Each slice waits only by polling its fence; copy commands implicitly promote to COPY_DEST.
        if(vertexCopy)
        {
            context.commandList->CopyBufferRegion(job.vertices.Get(), vertexStart, job.staging.Get(), 0, vertexCopy);
        }

        if(indexCopy)
        {
            context.commandList->CopyBufferRegion(job.indices.Get(), indexStart, job.staging.Get(), vertexCopy, indexCopy);
        }

        if(end != vertexBytes + indexBytes)
        {
            return true;
        }

        D3D12_RESOURCE_BARRIER barriers[2]{};
        barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barriers[0].Transition = {job.vertices.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            vertexCopy ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER};
        barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barriers[1].Transition = {job.indices.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            indexCopy ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_STATE_INDEX_BUFFER};
        context.commandList->ResourceBarrier(2, barriers);

        PreviewGeometry geometry;
        geometry.vertices = {job.vertices->GetGPUVirtualAddress(), static_cast<UINT>(vertexBytes), sizeof(PackedVertex)};
        geometry.indices = {job.indices->GetGPUVirtualAddress(), static_cast<UINT>(indexBytes), DXGI_FORMAT_R32_UINT};
        geometry.ranges = job.geometry.metadata.submeshes;
        geometry.bounds = {job.geometry.boundsMin, job.geometry.boundsMax, true};

        geometry.model = job.model;
        geometry.indexCount = static_cast<unsigned int>(job.geometry.indices.size());
        Material neutral;
        std::fill(std::begin(neutral.baseColor), std::end(neutral.baseColor), 0.5f);

        job.renderRecorded = RecordGeometryJob(context, neutral.GetGPUData(), {}, m_thumbnailTarget, geometry, job.framing);

        if(job.renderRecorded)
        {
            CopyThumbnailTarget(context.commandList, job.color);
            RecordMeshReadback(context, job);
        }

        return job.renderRecorded;
    }

    return true;
}

void MaterialPreviewRenderer::PollMeshGPUFences(std::uint64_t completedFence)
{
    if(completedFence == UINT64_MAX || m_recording || m_quarantined)
    {
        return;
    }

    m_meshCompletedFence = (std::max)(m_meshCompletedFence, completedFence);

    for(auto& job : m_meshJobs)
    {
        if(job.recorded || job.fence > m_meshCompletedFence)
        {
            continue;
        }

        job.staging.Reset();

        if(job.rendered || job.stale)
        {
            job.vertices.Reset();
            job.indices.Reset();
            job.geometry = {};
            job.packedVertices = {};
            job.cachedPixels = {};
        }

        if(job.stale)
        {
            job.readback.Reset();
        }
    }
}

size_t MaterialPreviewRenderer::ReleaseIdleMeshThumbnailImages()
{
    if(m_recording || m_quarantined)
    {
        return 0;
    }

    size_t released = 0;

    for(auto job = m_meshJobs.begin(); job != m_meshJobs.end();)
    {
        const bool idle = !job->recorded && !job->awaitingDisplaySubmission &&
            job->fence <= m_meshCompletedFence && job->displayFence <= m_meshCompletedFence &&
            !job->vertices && !job->indices;

        if(!idle)
        {
            ++job;
            continue;
        }

        // Same ticket cleanup as capacity eviction in the mesh job admission path.
        m_meshPreparation.Discard(job->ticket);
        m_meshConsumers.erase(job->ticket);
        job->color.Shutdown();
        job = m_meshJobs.erase(job);
        ++released;
    }

    return released;
}

std::optional<MaterialPreviewRenderer::MeshThumbnailImage> MaterialPreviewRenderer::GetMeshThumbnailImage(
    const DescriptorHeap& heap, std::uint64_t ticket)
{
    if(m_recording || m_quarantined)
    {
        return std::nullopt;
    }

    for(auto& job : m_meshJobs)
    {
        if(job.ticket != ticket)
        {
            continue;
        }

        const auto* prepared = m_meshPreparation.Find(ticket);

        if(job.ready && !job.stale && prepared &&
            prepared->state != MeshThumbnailPreparation::State::Cancelled &&
            prepared->state != MeshThumbnailPreparation::State::Failed)
        {
            job.awaitingDisplaySubmission = true;
            job.displayed = true;
            job.lastDisplayUse = ++m_meshDisplayClock;
            return MeshThumbnailImage{heap.GetGPUHandle(job.color.GetDescriptorIndex()), job.identity};
        }
    }

    return std::nullopt;
}

std::string MaterialPreviewRenderer::GetMeshThumbnailError(std::uint64_t ticket) const
{
    for(const auto& job : m_meshJobs)
    {
        if(job.ticket == ticket && !job.error.empty())
        {
            return job.error;
        }
    }

    const auto* prepared = m_meshPreparation.Find(ticket);
    return prepared ? prepared->error : "Mesh thumbnail request is no longer retained.";
}

bool MaterialPreviewRenderer::RecordCachedMeshImage(const RecordingContext& context, MeshGPUJob& job)
{
    if(job.cachedPixels.width != kExtent || job.cachedPixels.height != kExtent ||
        job.cachedPixels.pixels.size() != kExtent * kExtent * 4 || job.imageBytes > kMeshUploadBytes ||
        !CreatePreviewBuffer(m_device, static_cast<size_t>(job.imageBytes), D3D12_HEAP_TYPE_UPLOAD, job.staging))
    {
        job.error = "Cached mesh thumbnail pixels or upload allocation are invalid.";
        job.stale = true;
        return true;
    }

    void* mapped = nullptr;
    const D3D12_RANGE noRead{0, 0};

    if(FAILED(job.staging->Map(0, &noRead, &mapped)))
    {
        job.staging.Reset();
        job.error = "Could not map cached mesh thumbnail upload.";
        job.stale = true;
        return true;
    }

    for(size_t row = 0; row < kExtent; ++row)
    {
        std::memcpy(static_cast<unsigned char*>(mapped) + job.footprint.Offset + row * job.footprint.Footprint.RowPitch,
            job.cachedPixels.pixels.data() + row * kExtent * 4, kExtent * 4);
    }

    job.staging->Unmap(0, nullptr);
    job.recorded = true;
    job.renderRecorded = true;
    job.color.Transition(context.commandList, D3D12_RESOURCE_STATE_COPY_DEST);

    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = job.staging.Get();
    source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    source.PlacedFootprint = job.footprint;

    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = job.color.GetResource();
    destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;

    context.commandList->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    job.color.Transition(context.commandList, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    return true;
}

void MaterialPreviewRenderer::RecordMeshReadback(const RecordingContext& context, MeshGPUJob& job)
{
    if(!job.readback)
    {
        return;
    }

    // The render is still in the shared thumbnail target (COPY_SOURCE after its display copy).
    m_thumbnailTarget.Transition(context.commandList, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = m_thumbnailTarget.GetResource();
    source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;

    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = job.readback.Get();
    destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    destination.PlacedFootprint = job.footprint;

    context.commandList->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
}

void MaterialPreviewRenderer::PersistMeshImage(MeshGPUJob& job)
{
    if(job.diskHit || job.persistenceAttempted || !job.readback || m_meshWriter.valid() ||
        !job.ready || job.stale || !job.rendered || job.fence > m_meshCompletedFence)
    {
        return;
    }

    void* mapped = nullptr;
    const D3D12_RANGE readRange{0, static_cast<SIZE_T>(job.imageBytes)};

    if(FAILED(job.readback->Map(0, &readRange, &mapped)))
    {
        job.persistenceAttempted = true;
        job.readback.Reset();
        return;
    }

    MaterialThumbnailDiskCache::Image pixels{kExtent, kExtent, {}};

    try
    {
        pixels.pixels.resize(kExtent * kExtent * 4);

        for(size_t row = 0; row < kExtent; ++row)
        {
            std::memcpy(pixels.pixels.data() + row * kExtent * 4,
                static_cast<const unsigned char*>(mapped) + job.footprint.Offset + row * job.footprint.Footprint.RowPitch,
                kExtent * 4);
        }
    }
    catch(...)
    {
        const D3D12_RANGE noWrite{0, 0};
        job.readback->Unmap(0, &noWrite);
        job.readback.Reset();
        job.persistenceAttempted = true;
        return;
    }

    const D3D12_RANGE noWrite{0, 0};
    job.readback->Unmap(0, &noWrite);
    job.readback.Reset();
    job.persistenceAttempted = true;

    try
    {
        // Registry/project/source identity was checked by the current main-thread poll.
        // Worker pins the source and rehashes before publishing; no Renderer/project borrows.
        m_meshWriter = std::async(std::launch::async,
            [source = job.diskSource, digest = job.identity.sourceFingerprint, pixels = std::move(pixels)]()
        {
            HANDLE input = CreateFileW(source.path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);

            if(input == INVALID_HANDLE_VALUE)
            {
                return;
            }

            const std::shared_ptr<void> sourceLock(input, [](void* handle) { CloseHandle(handle); });

            try
            {
                MaterialThumbnailValidation validation;

                if(validation.Digest(source.path) == digest)
                {
                    MaterialThumbnailDiskCache::Store(source, pixels);
                }
            }
            catch(...)
            {
                // Optional disk I/O/hash failures do not invalidate a completed GPU image.
            }
        });
    }
    catch(...)
    {
        // A failed worker launch is a nonfatal cache miss on the next application run.
    }
}
