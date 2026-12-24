#include "Renderer/Renderer.h"
#include "Core/Log.h"
#include "Renderer/Displacement/DisplacementPass.h"
#include "Renderer/Displacement/DisplacementMeshData.h"

#include "Renderer/Mesh.h"
#include "Renderer/RenderSlotView.h"
#include "Scene/Scene.h"

#include <algorithm>
#include <string>
#include <cmath>
#include <cstdlib>
#include <string_view>

namespace
{
    // A coarser level is drawn where its error covers at most this many output pixels.
    constexpr float PixelError = 1.0f;
    // A slot goes to a coarser level only below this share of the threshold, so it does not flicker at a switch distance.
    constexpr float CoarserShare = 0.85f;
    // A level starts to turn into the next one where that one's error covers this many times the threshold.
    constexpr float BlendStart = 1.6f;
    // Foliage triangle size (off by default): the output pixels a foliage triangle covers on average, as a square's side.
    constexpr float TrianglePixels = 1.0f;

    struct Settings
    {
        bool enabled = true;
        float pixelError = PixelError;
        // Diagnostics: every slot at this level or its mesh's last one (-1: chosen by distance).
        int forcedLevel = -1;
        bool colors = false;
        bool triangleDensity = false;
        float heavyFoliageBias = 0.0f;
        int foliageTriangleSize = 0;
        float trianglePixels = TrianglePixels;
    };

    const Settings& GetSettings()
    {
        static const Settings settings = []
        {
            Settings result;

            if(const char* value = std::getenv("ENGINE_MESH_LODS"); value && std::string_view(value) == "0")
            {
                result.enabled = false;
            }

            if(const char* value = std::getenv("ENGINE_MESH_LOD_PIXELS"); value && std::atof(value) > 0.0)
            {
                result.pixelError = static_cast<float>(std::atof(value));
            }

            if(const char* value = std::getenv("ENGINE_MESH_LOD_FORCE"); value && *value)
            {
                result.forcedLevel = std::atoi(value);
            }

            result.colors = std::getenv("ENGINE_MESH_LOD_COLORS") != nullptr;
            result.triangleDensity = std::getenv("ENGINE_TRIANGLE_DENSITY") != nullptr;

            if(const char* value = std::getenv("ENGINE_HEAVY_FOLIAGE_LOD_BIAS"); value && *value)
            {
                result.heavyFoliageBias = static_cast<float>(std::atof(value));
            }

            if(const char* value = std::getenv("ENGINE_FOLIAGE_TRIANGLE_SIZE"); value && *value)
            {
                result.foliageTriangleSize = std::atoi(value);
            }

            if(const char* value = std::getenv("ENGINE_FOLIAGE_TRIANGLE_PIXELS"); value && std::atof(value) > 0.0)
            {
                result.trianglePixels = static_cast<float>(std::atof(value));
            }

            return result;
        }();

        return settings;
    }

    float Length(float x, float y, float z)
    {
        return std::sqrt(x * x + y * y + z * z);
    }

    // The output pixels one unit of the mesh's space covers at the mesh's nearest point to the camera.
    float PixelsPerUnit(const Mesh& mesh, const Matrix4& model, const RenderView& view, float outputHeight)
    {
        const MeshBounds& bounds = mesh.GetBounds();
        const Vector3 centre = (bounds.min + bounds.max) * 0.5f;
        const Vector3 extent = (bounds.max - bounds.min) * 0.5f;
        // Optimization sweep t2-04: each column's length once (the loop below reused them by recomputing), and the largest by
        // two comparisons; the same values and the same first-largest choice as the initializer-list max.
        const float columnLength[3] = {Length(model.m[0][0], model.m[1][0], model.m[2][0]),
            Length(model.m[0][1], model.m[1][1], model.m[2][1]), Length(model.m[0][2], model.m[1][2], model.m[2][2])};
        const float scale = (std::max)((std::max)(columnLength[0], columnLength[1]), columnLength[2]);
        float world[3];

        for(int row = 0; row < 3; ++row)
        {
            world[row] = model.m[row][0] * centre.x + model.m[row][1] * centre.y + model.m[row][2] * centre.z + model.m[row][3];
        }

        const float delta[3] = {view.position.x - world[0], view.position.y - world[1], view.position.z - world[2]};
        const float halfSize[3] = {extent.x, extent.y, extent.z};
        // The distance to the bounds' box, along its axes; a sphere around a tall tree would reach far in front of it.
        float outside[3];

        for(int axis = 0; axis < 3; ++axis)
        {
            const float column[3] = {model.m[0][axis], model.m[1][axis], model.m[2][axis]};
            const float length = columnLength[axis];
            const float along = delta[0] * column[0] + delta[1] * column[1] + delta[2] * column[2];
            outside[axis] = length > 0.0f ? (std::max)(std::abs(along) / length - halfSize[axis] * length, 0.0f) : 0.0f;
        }

        const float pixelsAtUnitDistance = 0.5f * outputHeight * std::abs(view.projection.m[1][1]);
        const float distance = Length(outside[0], outside[1], outside[2]);
        // An orthographic view has no distance to divide by.
        const bool perspective = view.projection.m[3][3] == 0.0f;
        return scale * pixelsAtUnitDistance / (perspective ? (std::max)(distance, view.nearPlane) : 1.0f);
    }
}

namespace
{
    bool IsFoliage(const Mesh& mesh)
    {
        return mesh.GetLevelCount() > 0 && mesh.GetLevel(0).GetLevelMorphDescriptorIndex() != 0xFFFFFFFFu;
    }

    // Meshes the Debug panel's "Conifer needles" applies to: foliage as heavy as Foliage_DenseForest's conifers.
    bool IsHeavyFoliage(const Mesh& mesh)
    {
        constexpr std::size_t MinimumTriangles = 200000;
        return mesh.GetIndexCount() >= 3 * MinimumTriangles && IsFoliage(mesh);
    }

    // The average triangle's size in mesh units as seen, as a square's side. A surface facing any way shows half its area.
    float TriangleSize(const Mesh& mesh)
    {
        const std::size_t triangles = mesh.GetIndexCount() / 3;
        return triangles > 0 ? static_cast<float>(std::sqrt(0.5 * mesh.GetSurfaceArea() / static_cast<double>(triangles))) : 0.0f;
    }

    // How far a coarser level (0: the first) is from its switch point: it is drawn at 1 and below. With trianglePixels above 0
    // it is also drawn once the triangles of the next finer level are smaller than that.
    float LevelShare(const Mesh& mesh, std::size_t level, float pixels, float pixelError, float trianglePixels)
    {
        const float share = mesh.GetLevelError(level) * pixels / pixelError;

        if(!(trianglePixels > 0.0f))
        {
            return share;
        }

        const float size = TriangleSize(level == 0 ? mesh : mesh.GetLevel(level - 1));
        return size > 0.0f ? (std::min)(share, size * pixels / trianglePixels) : share;
    }
}

Mesh* Renderer::GetDrawnMesh(const RenderSlotView& slots, std::size_t renderObjectIndex) const
{
    Mesh* const mesh = slots.GetMesh(renderObjectIndex);

    if(!mesh || renderObjectIndex >= m_scene->slotMeshLevels.size())
    {
        return mesh;
    }

    const SlotMeshLevel& choice = m_scene->slotMeshLevels[renderObjectIndex];

    // Foliage wind: the slot's wind pose in place of its level.
    if(choice.pose && choice.mesh == mesh)
    {
        return choice.pose;
    }

    const bool coarser = choice.mesh == mesh && choice.level > 0 && choice.level <= mesh->GetLevelCount();
    return coarser ? const_cast<Mesh*>(&mesh->GetLevel(choice.level - 1)) : mesh;
}

std::uint32_t Renderer::GetDrawnMeshLevel(const Mesh& mesh, std::size_t renderObjectIndex) const
{
    if(renderObjectIndex >= m_scene->slotMeshLevels.size() || m_scene->slotMeshLevels[renderObjectIndex].mesh != &mesh)
    {
        return 0;
    }

    return m_scene->slotMeshLevels[renderObjectIndex].level;
}

void Renderer::RecordMeshLevelColors(ID3D12GraphicsCommandList* commandList, const RenderSlotView& slots)
{
    if(!m_editorMeshLevelPass.Initialize(m_graphicsDevice.GetDevice(), m_shaderLibrary))
    {
        return;
    }

    std::vector<std::uint32_t> levels(slots.Count());

    for(std::size_t slot = 0; slot < levels.size(); ++slot)
    {
        const Mesh* const mesh = slots.GetMesh(slot);
        levels[slot] = mesh ? GetDrawnMeshLevel(*mesh, slot) : 0u;
    }

    const D3D12_GPU_VIRTUAL_ADDRESS address = levels.empty() ? 0 :
        m_uploadBuffer.Allocate(levels.data(), levels.size() * sizeof(std::uint32_t), 16);

    if(address != 0)
    {
        m_editorMeshLevelPass.Execute(commandList, m_finalSceneColor, m_gBuffer, address, static_cast<std::uint32_t>(levels.size()));
    }
}

bool Renderer::SelectMeshLevels(const Scene& scene, const RenderView& view, const RendererOptions& options)
{
    const Settings& settings = GetSettings();
    const float scenePixelError = settings.pixelError * std::exp2(options.meshLevelBias);
    const float heavyFoliageBias = options.heavyFoliageLevelBias + settings.heavyFoliageBias;
    const int foliageTriangleSize = (std::max)(options.foliageTriangleSize, settings.foliageTriangleSize);
    const int forcedLevel = options.meshLevels ? settings.forcedLevel : 0;
    m_meshLevelColors = options.meshLevelColors || settings.colors;
    m_triangleDensity = options.triangleDensity || settings.triangleDensity;

    // Foliage wind: the next frame's sway holds steps too small to see from this view (perspective views only).
    if(view.projection.m[3][3] == 0.0f && m_outputHeight > 0)
    {
        m_scene->windSway.SetView(WindSway::View{view.position, 0.5f * static_cast<float>(m_outputHeight) *
            std::abs(view.projection.m[1][1]), (std::max)(view.nearPlane, 0.01f)});
    }
    else
    {
        m_scene->windSway.SetView(std::nullopt);
    }

    const auto& materials = m_scene->materialPublication.desired;
    // Close-range displacement in ray tracing (§5.10): displaced submeshes trace a static displaced mesh, through the level
    // swap, also where mesh levels are off. ENGINE_DISPLACEMENT_RT=0 traces their base meshes (parallax mapping at hits).
    static const bool displacementTracingAllowed = []
    {
        const char* all = std::getenv("ENGINE_DISPLACEMENT");
        const char* tracing = std::getenv("ENGINE_DISPLACEMENT_RT");
        return !(all && all[0] == '0') && !(tracing && tracing[0] == '0');
    }();
    m_displacementEnabled = options.displacement;

    if(m_displacementPass.IsInitialized())
    {
        m_displacementPass.SetProjectQuality(options.displacementEdgePixels,
            std::uint64_t(options.displacementRayBudgetMegabytes) << 20);
    }

    const bool displacementTracing = displacementTracingAllowed && options.displacement &&
        std::any_of(materials.begin(), materials.end(),
        [](const GPUMaterial& material) { return GpuMaterialDisplaced(material); });

    // Nothing to select, unless last frame's instances still trace a level (a displaced mesh whose material left
    // displacement, or levels just switched off): the pass below returns those to their base meshes. A level left in
    // place would outlive its BLAS and mesh, which retire once unused, and the TLAS would read freed memory.
    // Wind movement None is no wind at all (as without a request); otherwise the request carries which objects move.
    m_scene->windRequest = options.windOrganic || options.windInorganic ? options.wind : std::nullopt;

    if(m_scene->windRequest)
    {
        m_scene->windRequest->organic = options.windOrganic;
        m_scene->windRequest->inorganic = options.windInorganic;
    }

    m_scene->windPass.SetPromotionLimits(options.windPromotedPlants, std::uint64_t(options.windPromotionThousands) * 1000);

    if(!settings.enabled && !displacementTracing && m_scene->leveledSlots.empty() && !m_scene->windRequest)
    {
        return true;
    }

    const RenderSlotView slots(scene);

    if(m_scene->slotMeshLevelScene != scene.GetIdentity())
    {
        m_scene->slotMeshLevelScene = scene.GetIdentity();
        m_scene->slotMeshLevels.clear();
        // Foliage wind: another scene's meshes may go.
        m_scene->windPass.Clear();
    }

    m_scene->slotMeshLevels.resize(slots.Count());
    m_scene->leveledSlots.clear();

    // Optimization sweep t3-02: a slot's pixels per unit change only with the view, its presented model (wind sway included)
    // and its mesh's bounds. Its cached value is kept while the view is bitwise the same, the frames are consecutive, the scene
    // structure is the same and the slot is in neither change list (the lists ReSTIR PT's transform table trusts, t2-08), so a
    // still camera skips every unmoved slot's transform read and arithmetic.
    MeshLevelView levelView{};
    levelView.position = view.position;
    levelView.projection11 = view.projection.m[1][1];
    levelView.projection33 = view.projection.m[3][3];
    levelView.nearPlane = view.nearPlane;
    levelView.outputHeight = static_cast<float>(m_outputHeight);
    const bool keepPixels = levelView == m_scene->meshLevelView && m_scene->meshLevelPixelsScene == scene.GetIdentity() &&
        scene.StructureKeptSlots(m_scene->meshLevelPixelsStructure) &&
        (m_gpuProfilerFrameSerial == m_scene->meshLevelPixelsSerial + 1 || m_gpuProfilerFrameSerial == m_scene->meshLevelPixelsSerial);
    m_scene->meshLevelView = levelView;
    m_scene->meshLevelPixelsScene = scene.GetIdentity();
    m_scene->meshLevelPixelsStructure = scene.GetStructureRevision();
    m_scene->meshLevelPixelsSerial = m_gpuProfilerFrameSerial;

    if(keepPixels)
    {
        for(const RenderObjectID slot : slots.GetChangedTransforms())
        {
            if(slot < m_scene->slotMeshLevels.size())
            {
                m_scene->slotMeshLevels[slot].pixelsValid = false;
            }
        }

        for(const RenderObjectID slot : slots.GetChangedPresentationTransforms())
        {
            if(slot < m_scene->slotMeshLevels.size())
            {
                m_scene->slotMeshLevels[slot].pixelsValid = false;
            }
        }
    }

    const auto slotPixels = [&](std::size_t slot, const Mesh& mesh)
    {
        SlotMeshLevel& cached = m_scene->slotMeshLevels[slot];

        if(keepPixels && cached.pixelsValid && cached.pixelsStamp == mesh.GetMetadataStamp())
        {
            return cached.pixels;
        }

        cached.pixels = PixelsPerUnit(mesh, m_scene->slotTransforms.Get(slots, slot).model, view, static_cast<float>(m_outputHeight));
        cached.pixelsValid = true;
        cached.pixelsStamp = mesh.GetMetadataStamp();
        return cached.pixels;
    };
    m_scene->rayTracingScene.BeginLevels(m_graphicsDevice.GetRayTracingDevice(), m_commandContext.GetRayTracingCommandList());
    const auto& slotMaterials = m_scene->rayTracingScene.m_membership->slotMaterialIndices;
    const bool displacementBuilds = displacementTracing && EnsureDisplacementPass();
    // Foliage wind: the poses asked for last frame move for this frame, before the BLAS builds below read them.
    RecordWindPoses();

    // Before the loop's BLAS builds, which read what it emits.
    if(displacementBuilds)
    {
        m_displacementPass.RecordRayTracingBuilds(m_commandContext.GetRayTracingCommandList(), m_graphicsDevice.GetDevice(),
            m_resourceUploader, m_uploadBuffer, m_resourceDescriptorHeap, m_gpuProfilerFrameSerial);
    }

    // The displaced submeshes of a slot's mesh, as its materials bind them (none: the slot is not displaced).
    const auto displacedRequest = [&](std::size_t slot, Mesh& mesh)
    {
        DisplacementPass::RayMeshRequest request;

        if(!mesh.HasDisplacementSource() || mesh.IsThreadCell())
        {
            return request;
        }

        const MeshMetadata& metadata = mesh.GetMetadata();

        for(const MeshSubmesh& submesh : metadata.submeshes)
        {
            static const std::string none;
            const std::string& id = submesh.materialSlot < metadata.materialSlots.size() ?
                metadata.materialSlots[submesh.materialSlot].id : none;
            const Material* const material = slots.GetSlotMaterial(slot, id);

            if(!material || !material->heightTexture || material->gpuIndex >= materials.size() ||
                !GpuMaterialDisplaced(materials[material->gpuIndex]) || submesh.indexCount < 3)
            {
                continue;
            }

            const GPUMaterial& gpu = materials[material->gpuIndex];
            DisplacementPass::RaySubmesh displaced;
            displaced.firstTriangle = submesh.firstIndex / 3;
            displaced.triangleCount = submesh.indexCount / 3;
            displaced.slot = submesh.materialSlot;
            displaced.heightTexture = material->heightTexture;
            displaced.heightScale = gpu.heightScale;
            displaced.heightBias = gpu.heightBias;
            std::copy(std::begin(gpu.uvTransform), std::end(gpu.uvTransform), displaced.uvTransform);
            displaced.twoSided = (gpu.opacityFlags & GpuMaterialOpacityFlags::TwoSided) != 0u;
            displaced.geometry = DisplacementPass::GeometrySettings::From(material->displacementGeometry);
            request.submeshes.push_back(displaced);
        }

        request.mesh = request.submeshes.empty() ? nullptr : &mesh;
        // A scaled instance traces its own mesh, selected and displaced in world units on its scale.
        request.scaled = request.mesh && DisplacementMeshData::QuantisedInstanceScale(m_scene->slotTransforms.Get(slots, slot).model,
            request.scale);
        return request;
    };

    for(std::size_t slot = 0; slot < slots.Count(); ++slot)
    {
        const Mesh* const mesh = slots.GetMesh(slot);
        SlotMeshLevel& choice = m_scene->slotMeshLevels[slot];

        if(choice.mesh != mesh)
        {
            choice = {mesh, 0};
        }

        choice.blend = 0.0f;
        choice.pose = nullptr;

        // A displaced slot: rasterized at level 0 (the patch trees supply the detail), traced as its displaced mesh once
        // that and its BLAS are built (its base mesh until then).
        if(displacementBuilds && mesh)
        {
            const DisplacementPass::RayMeshRequest request = displacedRequest(slot, *const_cast<Mesh*>(mesh));

            if(request.mesh)
            {
                const Mesh* const traced = m_displacementPass.RequestRayTracingMesh(request, m_gpuProfilerFrameSerial);

                if(traced && m_scene->rayTracingScene.SetInstanceLevel(slot, traced))
                {
                    m_scene->leveledSlots.push_back(static_cast<std::uint32_t>(slot));
                }
                else
                {
                    m_scene->rayTracingScene.SetInstanceLevel(slot, nullptr);
                }

                choice.level = 0;
                continue;
            }
        }

        // No level for this slot: it traces its base mesh (it may have traced a displaced mesh or a level last frame).
        if(!settings.enabled || !mesh || mesh->GetLevelCount() == 0 || !mesh->GetBounds().valid)
        {
            m_scene->rayTracingScene.SetInstanceLevel(slot, nullptr);
            choice.level = 0;

            // Foliage wind: a mesh without levels may still bend (with its own wind, or as an adopted part of a plant).
            if(m_scene->windRequest && mesh && (mesh->HasWind() || m_scene->windSway.Find(slot)) && mesh->GetBounds().valid)
            {
                ChooseWindPose(slot, *mesh, slotPixels(slot, *mesh));
            }

            continue;
        }

        // Emissive mesh lights sample the full-detail triangles. Close-range displacement (R5) displaces level 0 only: its
        // triangle records, welds and seams describe that level, and the patch tree supplies the detail.
        const bool emissive = slot < slotMaterials.size() && std::any_of(slotMaterials[slot].begin(), slotMaterials[slot].end(),
            [&](unsigned int material)
            {
                return material < materials.size() && (GpuMaterialEmits(materials[material]) ||
                    GpuMaterialDisplaced(materials[material]));
            });
        const float pixelError = heavyFoliageBias != 0.0f && IsHeavyFoliage(*mesh) ?
            scenePixelError * std::exp2(heavyFoliageBias) : scenePixelError;
        const bool sizeLimited = (foliageTriangleSize >= 2 && IsFoliage(*mesh)) || (foliageTriangleSize == 1 && IsHeavyFoliage(*mesh));
        const float trianglePixels = sizeLimited ? settings.trianglePixels : 0.0f;
        std::uint32_t wanted = 0;
        float pixels = 0.0f;

        if(!emissive && forcedLevel >= 0)
        {
            wanted = (std::min)(static_cast<std::uint32_t>(forcedLevel), static_cast<std::uint32_t>(mesh->GetLevelCount()));
        }
        else if(!emissive)
        {
            pixels = slotPixels(slot, *mesh);

            while(wanted < mesh->GetLevelCount())
            {
                const float limit = wanted + 1 > choice.level ? CoarserShare : 1.0f;

                if(!(LevelShare(*mesh, wanted, pixels, pixelError, trianglePixels) <= limit))
                {
                    break;
                }

                ++wanted;
            }
        }

        // A level whose BLAS is not built yet: the next finer one that ray tracing can already follow.
        std::uint32_t level = wanted;

        while(level > 0 && !m_scene->rayTracingScene.SetInstanceLevel(slot, &mesh->GetLevel(level - 1)))
        {
            --level;
        }

        if(level == 0)
        {
            m_scene->rayTracingScene.SetInstanceLevel(slot, nullptr);
        }
        else
        {
            m_scene->leveledSlots.push_back(static_cast<std::uint32_t>(slot));
        }

        choice.level = level;

        // Foliage wind: the drawn level may bend.
        if(m_scene->windRequest && (mesh->HasWind() || m_scene->windSway.Find(slot)))
        {
            if(!(pixels > 0.0f))
            {
                pixels = slotPixels(slot, *mesh);
            }

            ChooseWindPose(slot, level == 0 ? *mesh : mesh->GetLevel(level - 1), pixels);
        }

        // Complete at the threshold, so it does not matter at which point of the hysteresis range the level changes.
        if(level < mesh->GetLevelCount() && !emissive && forcedLevel < 0)
        {
            const float share = LevelShare(*mesh, level, pixels, pixelError, trianglePixels);
            choice.blend = std::clamp((BlendStart - share) / (BlendStart - 1.0f), 0.0f, 1.0f);
        }
    }

    RefitWindPoses();
    return m_scene->rayTracingScene.RecordLevelRecords(m_resourceDescriptorHeap, m_uploadBuffer, m_scene->leveledSlots);
}

void Renderer::UpdateWind(Scene& scene, const RendererOptions& options)
{
    // Stage 2: the sway of the slot holding `scene`.
    const ActiveSlotScope slotScope(*this, FindSceneSlot(scene.GetIdentity()));
    m_scene->windSway.Update(scene, options.wind);
}

void Renderer::RecordWindPoses()
{
    m_scene->windRefit = false;
    m_scene->windMoved = nullptr;

    if(!m_scene->windRequest)
    {
        m_scene->windPass.Clear();
        return;
    }

    if(!m_scene->windPass.Initialize(m_graphicsDevice.GetDevice(), m_shaderLibrary))
    {
        return;
    }

    m_scene->windMoved = &m_scene->windPass.Record(m_commandContext.GetRayTracingCommandList(), m_resourceDescriptorHeap, m_uploadBuffer,
        *m_scene->windRequest, m_scene->windSway);

    // Once a session: the wind moves something (packaged games show it in their log).
    static bool reported = false;

    if(!reported && !m_scene->windMoved->empty())
    {
        reported = true;
        Log::Info("Foliage wind: " + std::to_string(m_scene->windMoved->size()) + " poses moving (" +
            std::to_string(m_scene->windPass.GetThreadPoseCount()) + " Thread Set cells), " + std::to_string(m_scene->windSway.GetGroupCount()) +
            " swaying groups.");
    }
}

// The slot draws and traces `drawn` (its chosen level, or the full-detail mesh): a wind pose of it instead, where one is
// ready and the wind would move it by half a pixel or more.
void Renderer::ChooseWindPose(std::size_t slot, const Mesh& drawn, float pixelsPerUnit)
{
    const WindSway::SlotWind* const wind = m_scene->windSway.Find(slot);

    // A part without wind of its own bends with its plant's (WindSway adopted it).
    const bool adopted = !drawn.HasWind() && wind && wind->foliage.profile == MeshWindProfile::Foliage;

    if(!m_scene->windPass.IsInitialized() || !wind || (drawn.GetWindStreamDescriptorIndex() == UINT_MAX && !adopted))
    {
        return;
    }

    const float movement = adopted ? WindPass::Movement(drawn, wind->foliage, WindPass::AdoptedReach(wind->foliage, wind->height),
        wind->strength, wind->height) : WindPass::Movement(drawn, wind->strength, wind->height);

    if(movement * pixelsPerUnit < 0.5f)
    {
        return;
    }

    WindPass::Request request;
    request.source = &drawn;
    request.slot = slot;
    request.strength = wind->strength;
    request.base = wind->base;
    request.height = wind->height;
    request.seed = wind->seed;
    request.adopted = adopted ? &wind->foliage : nullptr;
    request.direction = wind->direction;
    request.motion = wind->motion;

    // Promotion: the plants moving the most pixels get their own poses (WindPass::Offer, picked next frame).
    if(adopted || drawn.GetWindParameters().profile == MeshWindProfile::Foliage)
    {
        m_scene->windPass.Offer(wind->group, wind->seed, movement * pixelsPerUnit, drawn.GetIndexCount() / 3);
    }
    Mesh* const pose = m_scene->windPass.Acquire(request, m_graphicsDevice.GetDevice(), m_resourceDescriptorHeap);

    if(!pose || !m_scene->rayTracingScene.SetInstanceLevel(slot, pose))
    {
        return;
    }

    SlotMeshLevel& choice = m_scene->slotMeshLevels[slot];
    choice.pose = pose;

    // Level 0 slots were not listed yet; slots come in ascending order.
    if(choice.level == 0)
    {
        m_scene->leveledSlots.push_back(static_cast<std::uint32_t>(slot));
    }
}

void Renderer::RefitWindPoses()
{
    bool refit = false;

    // Every refit back to back (they overlap on the GPU), then one barrier.
    if(m_scene->windMoved)
    {
        for(Mesh* pose : *m_scene->windMoved)
        {
            refit = m_scene->rayTracingScene.RefitLevel(*pose) || refit;
        }
    }

    // Mega Geometry: the poses with clusters (built this frame or moved) are built again from them, all at once.
    const bool clusters = m_scene->rayTracingScene.FlushClusterPoses();

    if(refit)
    {
        m_scene->rayTracingScene.FinishRefits();
    }

    m_scene->windRefit = m_scene->windRefit || refit || clusters;
    m_scene->windMoved = nullptr;
}
