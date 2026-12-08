#include "Renderer/Renderer.h"

#include "Renderer/Mesh.h"
#include "Renderer/RenderSlotView.h"
#include "Scene/Scene.h"

#include <algorithm>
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
        const float scale = (std::max)({Length(model.m[0][0], model.m[1][0], model.m[2][0]),
            Length(model.m[0][1], model.m[1][1], model.m[2][1]), Length(model.m[0][2], model.m[1][2], model.m[2][2])});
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
            const float length = Length(column[0], column[1], column[2]);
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

    if(!mesh || renderObjectIndex >= m_slotMeshLevels.size())
    {
        return mesh;
    }

    const SlotMeshLevel& choice = m_slotMeshLevels[renderObjectIndex];
    const bool coarser = choice.mesh == mesh && choice.level > 0 && choice.level <= mesh->GetLevelCount();
    return coarser ? const_cast<Mesh*>(&mesh->GetLevel(choice.level - 1)) : mesh;
}

std::uint32_t Renderer::GetDrawnMeshLevel(const Mesh& mesh, std::size_t renderObjectIndex) const
{
    if(renderObjectIndex >= m_slotMeshLevels.size() || m_slotMeshLevels[renderObjectIndex].mesh != &mesh)
    {
        return 0;
    }

    return m_slotMeshLevels[renderObjectIndex].level;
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

    if(!settings.enabled)
    {
        return true;
    }

    const RenderSlotView slots(scene);

    if(m_slotMeshLevelScene != scene.GetIdentity())
    {
        m_slotMeshLevelScene = scene.GetIdentity();
        m_slotMeshLevels.clear();
    }

    m_slotMeshLevels.resize(slots.Count());
    m_leveledSlots.clear();
    m_rayTracingScene.BeginLevels(m_graphicsDevice.GetRayTracingDevice(), m_commandContext.GetRayTracingCommandList());
    const auto& slotMaterials = m_rayTracingScene.m_membership->slotMaterialIndices;
    const auto& materials = m_materialPublication.desired;

    for(std::size_t slot = 0; slot < slots.Count(); ++slot)
    {
        const Mesh* const mesh = slots.GetMesh(slot);
        SlotMeshLevel& choice = m_slotMeshLevels[slot];

        if(choice.mesh != mesh)
        {
            choice = {mesh, 0};
        }

        choice.blend = 0.0f;

        if(!mesh || mesh->GetLevelCount() == 0 || !mesh->GetBounds().valid)
        {
            continue;
        }

        // Emissive mesh lights sample the full-detail triangles.
        const bool emissive = slot < slotMaterials.size() && std::any_of(slotMaterials[slot].begin(), slotMaterials[slot].end(),
            [&](unsigned int material) { return material < materials.size() && GpuMaterialEmits(materials[material]); });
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
            pixels = PixelsPerUnit(*mesh, m_slotTransforms.Get(slots, slot).model, view,
                static_cast<float>(m_outputHeight));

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

        while(level > 0 && !m_rayTracingScene.SetInstanceLevel(slot, &mesh->GetLevel(level - 1)))
        {
            --level;
        }

        if(level == 0)
        {
            m_rayTracingScene.SetInstanceLevel(slot, nullptr);
        }
        else
        {
            m_leveledSlots.push_back(static_cast<std::uint32_t>(slot));
        }

        choice.level = level;

        // Complete at the threshold, so it does not matter at which point of the hysteresis range the level changes.
        if(level < mesh->GetLevelCount() && !emissive && forcedLevel < 0)
        {
            const float share = LevelShare(*mesh, level, pixels, pixelError, trianglePixels);
            choice.blend = std::clamp((BlendStart - share) / (BlendStart - 1.0f), 0.0f, 1.0f);
        }
    }

    return m_rayTracingScene.RecordLevelRecords(m_resourceDescriptorHeap, m_uploadBuffer, m_leveledSlots);
}
