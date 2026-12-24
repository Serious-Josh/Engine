// Asset editor tabs AE2/AE8: the preview's interactive view (an asset tab's viewport). It renders the request's
// material on a chosen shape or mesh, at the viewport's size, from an orbit camera, with a draw mode, a lighting preset
// and a ground plane. The Inspector and the thumbnails keep the fixed 256x256 studio sphere (MaterialPreviewRenderer.cpp).
#include "Renderer/Preview/MaterialPreviewRenderer.h"
#include "Renderer/Preview/MaterialPreviewShapes.h"

#include "Core/Log.h"
#include "Debug/MemoryRegistry.h"
#include "Project/ProjectPaths.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/ResourceUploader.h"
#include "Renderer/Shader/ShaderLibrary.h"
#include "Renderer/TangentGenerator.h"
#include "assets/ModelImporter.h"
#include "assets/ProjectAssetResolver.h"

#include <algorithm>
#include <cmath>

namespace
{
    // Attachments are allocated in steps, so dragging a splitter does not reallocate every frame.
    constexpr unsigned int AttachmentStep = 128;
    constexpr unsigned int MaximumExtent = 4096;
    // Unused attachments and meshes are released this long after the last view that used them.
    constexpr std::chrono::seconds UnusedRelease{5};
    // A mesh the interactive view loads: the same bound as a scene import of one mesh.
    constexpr size_t MaximumMeshBytes = 1024ull * 1024ull * 1024ull;
    // Overlay samples: at most this many normals and UV triangles of the selected level.
    constexpr size_t MaximumNormalSamples = 10000;
    constexpr size_t MaximumUVTriangles = 15000;

    constexpr unsigned int PreviewFlagUnlit = 1u;
    constexpr unsigned int PreviewFlagSky = 2u;

    unsigned int RoundUp(unsigned int value)
    {
        return (std::min)(MaximumExtent, (value + AttachmentStep - 1) / AttachmentStep * AttachmentStep);
    }

    using namespace MaterialPreviewShapes;

    bool UploadShape(ShapeGeometry shape, Mesh& mesh, ID3D12Device* device, ResourceUploader& uploader,
        DescriptorHeap& heap)
    {
        TangentGenerator::GenerateTangents(shape.vertices, shape.indices);
        return mesh.Initialize(device, uploader, heap, shape.vertices.data(), shape.vertices.size(), CreateVertexLayout(),
            shape.indices.data(), shape.indices.size());
    }
}

bool MaterialPreviewRenderer::InitializeInteractiveShapes(ID3D12Device* device, ResourceUploader& uploader,
    DescriptorHeap& resourceHeap)
{
    // A few kilobytes of geometry, always resident (the attachments are the part released while unused).
    return UploadShape(MakeCube(), m_cube, device, uploader, resourceHeap) &&
        UploadShape(MakePlane(), m_plane, device, uploader, resourceHeap) &&
        UploadShape(MakeCylinder(), m_cylinder, device, uploader, resourceHeap) &&
        UploadShape(MakeGround(), m_ground, device, uploader, resourceHeap);
}

bool MaterialPreviewRenderer::InitializeInteractivePipelines(ID3D12Device* device, ShaderLibrary& shaders,
    const PipelineDescription& emission)
{
    Shader* wireframePS = shaders.Load({"MaterialPreview.hlsl", "WireframePS", ShaderStage::Pixel});

    if(!wireframePS)
    {
        return false;
    }

    // The emission pass's state (HDR target, additive, no depth writes, no culling) with wireframe fill, testing
    // LESS_EQUAL against the surface's depth and pulled slightly forward so edges on the surface pass.
    PipelineDescription wireframe = emission;
    wireframe.pixelShader = wireframePS;
    wireframe.fillMode = D3D12_FILL_MODE_WIREFRAME;
    wireframe.depthComparison = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    wireframe.depthBias = -64;
    wireframe.slopeScaledDepthBias = -1.0f;
    return m_wireframePipeline.Initialize(device, wireframe);
}

void MaterialPreviewRenderer::PrepareInteractive(const std::optional<MaterialPreviewRequest>& request,
    const ProjectAssetRegistry& registry)
{
    const auto now = std::chrono::steady_clock::now();
    const MaterialPreviewView* view = request && request->view ? &*request->view : nullptr;

    if(view && view->width > 0 && view->height > 0)
    {
        m_interactiveLastUse = now;
        const unsigned int width = RoundUp(view->width);
        const unsigned int height = RoundUp(view->height);
        // Grow at once; shrink only when the allocation is over twice the area needed.
        const bool fits = m_interactive && m_interactive->width >= width && m_interactive->height >= height &&
            std::uint64_t(m_interactive->width) * m_interactive->height <= 2ull * width * height + 1;

        if(!fits)
        {
            if(m_interactive)
            {
                m_retired.push_back({std::move(m_interactive), nullptr, 0});
                m_retired.back().fence = m_retired.back().attachments->fence;
            }

            const MemoryCategoryScope memoryScope(MemoryCategory::Editor);
            auto attachments = std::make_unique<Attachments>();
            attachments->width = width;
            attachments->height = height;
            RenderTarget* targets[] = {&attachments->gBuffer.GetMaterial(), &attachments->gBuffer.GetSurface(),
                &attachments->gBuffer.GetMotion(), &attachments->gBuffer.GetGeometricNormal()};
            constexpr DXGI_FORMAT formats[] = {GBuffer::MaterialFormat, DXGI_FORMAT_R16G16B16A16_FLOAT,
                DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT};
            bool created = true;

            for(unsigned int index = 0; index < 4 && created; ++index)
            {
                created = targets[index]->Initialize(m_device, width, height, formats[index], *m_thumbnailRTVHeap, *m_heap,
                    {0.0f, 0.0f, 0.0f, 0.0f});
            }

            created = created && attachments->gBuffer.GetDepth().Initialize(m_device, width, height, *m_dsvHeap, *m_heap) &&
                attachments->hdrColor.Initialize(m_device, width, height, DXGI_FORMAT_R16G16B16A16_FLOAT,
                    *m_thumbnailRTVHeap, *m_heap) &&
                attachments->displayColor.Initialize(m_device, width, height, DXGI_FORMAT_R8G8B8A8_UNORM,
                    *m_thumbnailRTVHeap, *m_heap);

            if(created)
            {
                attachments->displayColor.GetResource()->SetName(L"Asset Viewport Display");
                m_interactive = std::move(attachments);
            }
            else
            {
                // Never recorded: safe to release now.
                attachments->gBuffer.Shutdown();
                attachments->hdrColor.Shutdown();
                attachments->displayColor.Shutdown();
                Log::Error("Could not allocate the asset viewport's " + std::to_string(width) + "x" +
                    std::to_string(height) + " preview targets.");
            }

            m_inspector.outputValid = false;
        }
    }
    else if(m_interactive && now - m_interactiveLastUse > UnusedRelease)
    {
        m_retired.push_back({std::move(m_interactive), nullptr, 0});
        m_retired.back().fence = m_retired.back().attachments->fence;
    }

    // The view's mesh: loaded on a worker, uploaded here once it arrives, released once no view has used it for a while.
    const bool wantsMesh = view && view->shape == MaterialPreviewShape::Mesh && !view->meshReference.empty();
    const auto wantedID = wantsMesh ? AssetID::ParseReference(view->meshReference) : std::nullopt;
    const AssetRecord* wantedRecord = wantedID ? registry.Find(*wantedID) : nullptr;
    // A changed import (units, levels, wind) in the registry loads the mesh again.
    const bool reimported = m_interactiveMesh && wantedRecord && wantedRecord->meshImportUnits != m_interactiveMesh->units;

    if(wantsMesh && (!m_interactiveMesh || m_interactiveMesh->reference != view->meshReference ||
        m_interactiveMesh->project != request->projectRoot || reimported))
    {
        if(m_interactiveMesh)
        {
            const std::uint64_t fence = m_interactiveMesh->fence;
            m_retired.push_back({nullptr, std::move(m_interactiveMesh), fence});
        }

        auto mesh = std::make_unique<InteractiveMesh>();
        mesh->project = request->projectRoot;
        mesh->reference = view->meshReference;
        mesh->info.reference = view->meshReference;
        const auto id = AssetID::ParseReference(view->meshReference);
        const AssetRecord* record = id ? registry.Find(*id) : nullptr;
        const ProjectPaths paths(request->projectRoot);
        const auto resolved = id ? ProjectAssetResolver::Resolve(paths, registry, *id) : AssetResolution{};

        if(!record || record->type != AssetType::Mesh || resolved.status != AssetAvailability::Available)
        {
            mesh->info.error = "The mesh is not an available registered mesh asset.";
        }
        else
        {
            mesh->info.loading = true;
            mesh->units = record->meshImportUnits;
            const std::filesystem::path source = resolved.resolvedPath;
            const MeshImportUnits units = record->meshImportUnits;
            mesh->loading = std::async(std::launch::async, [source, units]
            {
                return std::make_shared<ImportedMesh>(ModelImporter::LoadFlattened(source, MeshUVOrientation::FlipV,
                    MaximumMeshBytes, units));
            });
        }

        m_interactiveMesh = std::move(mesh);
        m_inspector.outputValid = false;
    }

    if(wantsMesh)
    {
        m_interactiveMesh->info.reference = view->meshReference;
    }
    else if(m_interactiveMesh && now - m_interactiveLastUse > UnusedRelease)
    {
        const std::uint64_t fence = m_interactiveMesh->fence;
        m_retired.push_back({nullptr, std::move(m_interactiveMesh), fence});
    }

    if(m_interactiveMesh && m_interactiveMesh->loading.valid() &&
        m_interactiveMesh->loading.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
    {
        InteractiveMesh& mesh = *m_interactiveMesh;
        mesh.info.loading = false;

        try
        {
            mesh.geometry = mesh.loading.get();
            const ImportedMesh& geometry = *mesh.geometry;
            const MemoryCategoryScope memoryScope(MemoryCategory::Editor);
            const auto upload = [&](const std::vector<Vertex>& vertices, const std::vector<std::uint32_t>& indices,
                const std::vector<MeshSubmesh>& submeshes)
            {
                auto level = std::make_unique<Mesh>();
                MeshMetadata metadata = geometry.metadata;
                metadata.submeshes = submeshes;
                std::string error;

                if(!level->Initialize(m_device, *m_uploader, *m_heap, vertices.data(), vertices.size(), CreateVertexLayout(),
                    indices.data(), indices.size()) || !level->SetMetadata(std::move(metadata), error))
                {
                    throw std::runtime_error("Could not upload the mesh preview geometry. " + error);
                }

                mesh.levels.push_back(std::move(level));
                mesh.info.levels.push_back({vertices.size(), indices.size() / 3, 0.0f});
            };

            upload(geometry.vertices, geometry.indices, geometry.metadata.submeshes);

            for(const ImportedMeshLevel& level : geometry.coarserLevels)
            {
                upload(level.vertices, level.indices, level.submeshes);
                mesh.info.levels.back().error = level.error;
            }

            mesh.info.boundsMin = geometry.boundsMin;
            mesh.info.boundsMax = geometry.boundsMax;
            mesh.info.wind = !geometry.windStream.empty();
            mesh.info.materialSlots = geometry.metadata.materialSlots.size();

            for(const auto& slot : geometry.metadata.materialSlots)
            {
                mesh.info.slots.emplace_back(slot.id, slot.name);
            }
            PreviewFraming framing;
            std::string error;

            if(!FrameMeshBounds(MeshBounds{geometry.boundsMin, geometry.boundsMax, true}, framing, mesh.info.model, error))
            {
                throw std::runtime_error(error);
            }
        }
        catch(const std::exception& error)
        {
            mesh.levels.clear();
            mesh.info.levels.clear();
            mesh.geometry.reset();
            mesh.info.error = error.what();
        }

        m_inspector.outputValid = false;
    }
}

void MaterialPreviewRenderer::RetireInteractive(std::uint64_t completedFence)
{
    std::erase_if(m_retired, [completedFence](RetiredResources& retired)
    {
        if(retired.fence > completedFence)
        {
            return false;
        }

        if(retired.attachments)
        {
            retired.attachments->gBuffer.Shutdown();
            retired.attachments->hdrColor.Shutdown();
            retired.attachments->displayColor.Shutdown();
        }

        if(retired.mesh)
        {
            // A worker still importing finishes into a future nobody reads; wait for it here (rare: a tab closed
            // within the import).
            if(retired.mesh->loading.valid())
            {
                if(retired.mesh->loading.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                {
                    return false;
                }

                try
                {
                    retired.mesh->loading.get();
                }
                catch(...)
                {
                }
            }

            for(auto& level : retired.mesh->levels)
            {
                level->Shutdown();
            }
        }

        return true;
    });
}

bool MaterialPreviewRenderer::RecordInteractiveJob(const RecordingContext& context, const MaterialPreviewRequest& request,
    const std::array<Texture*, 10>& textures)
{
    if(!m_interactive || !request.view)
    {
        return false;
    }

    const MaterialPreviewView& view = *request.view;
    const Mesh* shape = &m_sphere;
    Matrix4 model = Matrix4::Identity();
    float groundHeight = -1.0f;
    bool surface = true;

    switch(view.shape)
    {
    case MaterialPreviewShape::Cube:
        shape = &m_cube;
        groundHeight = -0.75f;
        break;
    case MaterialPreviewShape::Plane:
        shape = &m_plane;
        break;
    case MaterialPreviewShape::Cylinder:
        shape = &m_cylinder;
        groundHeight = -0.9f;
        break;
    case MaterialPreviewShape::Mesh:
        if(m_interactiveMesh && !m_interactiveMesh->levels.empty())
        {
            const auto& levels = m_interactiveMesh->levels;
            shape = levels[(std::min)(size_t(view.meshLevel), levels.size() - 1)].get();
            model = m_interactiveMesh->info.model;
            const Vector3& lowest = m_interactiveMesh->info.boundsMin;
            groundHeight = model.m[1][0] * lowest.x + model.m[1][1] * lowest.y + model.m[1][2] * lowest.z + model.m[1][3];
        }
        else
        {
            // Still loading (or failed): the ground and background only.
            surface = false;
        }

        break;
    default:
        break;
    }

    PreviewGeometry geometry;
    std::string error;

    if(!DescribeGeometry(*shape, model, geometry, error))
    {
        Log::Error("Asset viewport geometry rejected: " + error);
        return false;
    }

    PreviewGeometry ground;

    if(view.ground && !DescribeGeometry(m_ground, Matrix4::Translation(0.0f, groundHeight - 0.001f, 0.0f), ground, error))
    {
        Log::Error("Asset viewport ground rejected: " + error);
        return false;
    }

    const MaterialPreviewCamera camera = ComputeMaterialPreviewCamera(view);
    PreviewFraming framing;
    framing.eye = camera.eye;
    framing.viewProjection = camera.viewProjection;

    PassOptions options;
    options.gBuffer = &m_interactive->gBuffer;
    options.hdrColor = &m_interactive->hdrColor;
    options.width = (std::min)(view.width, m_interactive->width);
    options.height = (std::min)(view.height, m_interactive->height);
    options.flags = (view.drawMode == MaterialPreviewDrawMode::Unlit ? PreviewFlagUnlit : 0u) |
        (view.lighting == MaterialPreviewLighting::Sky ? PreviewFlagSky : 0u);
    options.surface = surface && view.drawMode != MaterialPreviewDrawMode::Wireframe;
    options.wireframe = surface && (view.drawMode == MaterialPreviewDrawMode::Wireframe ||
        view.drawMode == MaterialPreviewDrawMode::ShadedWireframe);
    options.ground = view.ground ? &ground : nullptr;
    options.selectedSlot = view.shape == MaterialPreviewShape::Mesh ? view.meshSlot : -1;

    if(!RecordGeometryJob(context, request.material, textures, m_interactive->displayColor, geometry, framing, options))
    {
        return false;
    }

    m_interactiveRecorded = true;
    return true;
}

const MaterialPreviewRenderer::InteractiveMeshInfo* MaterialPreviewRenderer::GetInteractiveMeshInfo(unsigned int level)
{
    if(!m_interactiveMesh)
    {
        return nullptr;
    }

    InteractiveMeshInfo& info = m_interactiveMesh->info;

    if(!m_interactiveMesh->geometry || info.levels.empty())
    {
        return &info;
    }

    level = (std::min)(level, unsigned(info.levels.size() - 1));

    if(info.sampledLevel == level)
    {
        return &info;
    }

    const ImportedMesh& geometry = *m_interactiveMesh->geometry;
    const std::vector<Vertex>& vertices = level == 0 ? geometry.vertices : geometry.coarserLevels[level - 1].vertices;
    const std::vector<std::uint32_t>& indices = level == 0 ? geometry.indices : geometry.coarserLevels[level - 1].indices;
    const Matrix4& model = info.model;
    const auto transform = [&model](const float* p)
    {
        return Vector3{model.m[0][0] * p[0] + model.m[0][1] * p[1] + model.m[0][2] * p[2] + model.m[0][3],
            model.m[1][0] * p[0] + model.m[1][1] * p[1] + model.m[1][2] * p[2] + model.m[1][3],
            model.m[2][0] * p[0] + model.m[2][1] * p[1] + model.m[2][2] * p[2] + model.m[2][3]};
    };

    info.sampledLevel = level;
    info.normalLines.clear();
    info.uvTriangles.clear();
    const size_t normalStride = (std::max)(size_t(1), vertices.size() / MaximumNormalSamples);

    for(size_t index = 0; index < vertices.size(); index += normalStride)
    {
        const Vertex& vertex = vertices[index];
        const Vector3 start = transform(vertex.position);
        const Vector3 normal = Vector3{vertex.normal[0], vertex.normal[1], vertex.normal[2]}.Normalized();
        info.normalLines.push_back(start);
        // Normals are drawn 0.06 long in the normalized space (the mesh fits a unit sphere).
        info.normalLines.push_back(start + normal * 0.06f);
    }

    const size_t triangles = indices.size() / 3;
    const size_t triangleStride = (std::max)(size_t(1), triangles / MaximumUVTriangles);

    for(size_t triangle = 0; triangle < triangles; triangle += triangleStride)
    {
        for(size_t corner = 0; corner < 3; ++corner)
        {
            const std::uint32_t index = indices[triangle * 3 + corner];

            if(index >= vertices.size())
            {
                break;
            }

            info.uvTriangles.push_back(vertices[index].uv[0]);
            info.uvTriangles.push_back(vertices[index].uv[1]);
        }
    }

    // A malformed triangle (out-of-range index) leaves a partial entry: drop it.
    info.uvTriangles.resize(info.uvTriangles.size() / 6 * 6);
    return &info;
}

MaterialPreviewRenderer::InteractiveStatistics MaterialPreviewRenderer::GetInteractiveStatistics() const
{
    InteractiveStatistics statistics;

    if(m_interactive)
    {
        statistics.attachmentWidth = m_interactive->width;
        statistics.attachmentHeight = m_interactive->height;
    }

    if(!m_device || !m_inspector.request || !m_inspector.request->view)
    {
        return statistics;
    }

    for(Texture* texture : m_inspector.dependencies.textures)
    {
        if(texture && texture->GetResource())
        {
            const D3D12_RESOURCE_DESC description = texture->GetResource()->GetDesc();
            ++statistics.textures;
            statistics.textureBytes += m_device->GetResourceAllocationInfo(0, 1, &description).SizeInBytes;
        }
    }

    return statistics;
}

void MaterialPreviewRenderer::ShutdownInteractive()
{
    // The caller has drained the GPU: every retired and live resource can go.
    RetireInteractive(UINT64_MAX);

    for(auto& retired : m_retired)
    {
        // Workers that are still importing: wait for them (Shutdown only).
        if(retired.mesh && retired.mesh->loading.valid())
        {
            try
            {
                retired.mesh->loading.get();
            }
            catch(...)
            {
            }
        }
    }

    RetireInteractive(UINT64_MAX);
    m_retired.clear();

    if(m_interactive)
    {
        m_interactive->gBuffer.Shutdown();
        m_interactive->hdrColor.Shutdown();
        m_interactive->displayColor.Shutdown();
        m_interactive.reset();
    }

    if(m_interactiveMesh)
    {
        if(m_interactiveMesh->loading.valid())
        {
            try
            {
                m_interactiveMesh->loading.get();
            }
            catch(...)
            {
            }
        }

        for(auto& level : m_interactiveMesh->levels)
        {
            level->Shutdown();
        }

        m_interactiveMesh.reset();
    }

    m_interactiveRecorded = false;
    m_wireframePipeline.Shutdown();
    m_cube.Shutdown();
    m_plane.Shutdown();
    m_cylinder.Shutdown();
    m_ground.Shutdown();
}
