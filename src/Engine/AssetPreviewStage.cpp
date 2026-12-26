// Asset editor stage 2: the Full view's scene (AssetPreviewStage.h; build/asseteditors/stage2/DESIGN.md section 3).
#include "Engine/AssetPreviewStage.h"

#include "Core/Log.h"
#include "Project/ProjectPaths.h"
#include "Renderer/MaterialTextureInterpretations.h"
#include "Renderer/Matter/MatterReference.h"
#include "Renderer/Preview/MaterialPreviewShapes.h"
#include "Renderer/Renderer.h"
#include "Renderer/TangentGenerator.h"
#include "assets/AssetID.h"
#include "assets/ImportedMesh.h"
#include "assets/MaterialAssetSerializer.h"
#include "assets/ProjectAssetRegistry.h"
#include "assets/ProjectAssetResolver.h"
#include "Scene/Matter/MatterComponents.h"
#include "Scene/Matter/MatterSubstanceRows.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>

namespace
{
    constexpr float PreviewPi = 3.14159265358979323846f;
    // The Fast view's camera (ComputeMaterialPreviewCamera).
    constexpr float PreviewVerticalFov = 0.65f;
    // The ground: the Fast view's 12 x 12 m square, scaled to 20 x 20 m.
    constexpr float GroundScale = 20.0f / 12.0f;
    // The Studio panels sit this far from the asset (radius 1).
    constexpr float StudioDistance = 4.0f;
    // The Studio environment's radiance, relative to the neutral environment of the same exposure: a dim fill.
    constexpr float StudioEnvironmentFraction = 0.15f;
    // Matter MP3b: the Substance preview's emitter height over the floor (m: low enough that the camera frames the fall from inside
    // the Studio panels' ring), and its volume: 8 x 4.5 x 8 m, floor to 4.25 m.
    constexpr float SubstanceEmitterHeight = 1.2f;
    constexpr float SubstanceVolumeWidth = 8.0f;
    constexpr float SubstanceVolumeHeight = 4.5f;
    // Substances a working copy turns into, followed this deep (a cycle ends at a substance already listed).
    constexpr int SubstanceLinkDepth = 4;

    std::string ShapeReference(MaterialPreviewShape shape)
    {
        switch(shape)
        {
        case MaterialPreviewShape::Cube:
            return "cube";
        case MaterialPreviewShape::Plane:
            return "plane";
        case MaterialPreviewShape::Cylinder:
            return "cylinder";
        default:
            return "sphere";
        }
    }

    // One of the Fast view's shapes (MaterialPreviewShapes.h) as catalog geometry, so both views draw the same vertices.
    ImportedMesh ToImportedMesh(MaterialPreviewShapes::ShapeGeometry source)
    {
        TangentGenerator::GenerateTangents(source.vertices, source.indices);
        ImportedMesh geometry;
        geometry.vertices = std::move(source.vertices);
        geometry.indices.assign(source.indices.begin(), source.indices.end());
        geometry.metadata = DefaultMeshMetadata(static_cast<std::uint32_t>(geometry.indices.size()));
        geometry.boundsMin = {1e30f, 1e30f, 1e30f};
        geometry.boundsMax = {-1e30f, -1e30f, -1e30f};

        for(const Vertex& vertex : geometry.vertices)
        {
            const Vector3 position{vertex.position[0], vertex.position[1], vertex.position[2]};
            geometry.boundsMin = {(std::min)(geometry.boundsMin.x, position.x), (std::min)(geometry.boundsMin.y, position.y),
                (std::min)(geometry.boundsMin.z, position.z)};
            geometry.boundsMax = {(std::max)(geometry.boundsMax.x, position.x), (std::max)(geometry.boundsMax.y, position.y),
                (std::max)(geometry.boundsMax.z, position.z)};
        }

        return geometry;
    }

    // Where the Fast view puts the ground under each shape (MaterialPreviewRenderer::RecordInteractiveJob).
    float ShapeGroundHeight(MaterialPreviewShape shape)
    {
        return shape == MaterialPreviewShape::Cube ? -0.75f : shape == MaterialPreviewShape::Cylinder ? -0.9f : -1.0f;
    }

    EditorViewMode ViewModeFor(MaterialPreviewDrawMode mode)
    {
        switch(mode)
        {
        case MaterialPreviewDrawMode::Unlit:
            return EditorViewMode::Unlit;
        case MaterialPreviewDrawMode::Wireframe:
            return EditorViewMode::Wireframe;
        case MaterialPreviewDrawMode::ShadedWireframe:
            return EditorViewMode::ShadedWireframe;
        default:
            return EditorViewMode::Lit;
        }
    }
}

bool AssetPreviewStage::Update(const AssetPreviewStageRequest& request, const Services& services)
{
    Renderer& renderer = *services.renderer;
    Collect(renderer);
    StructureKey key;
    key.projectRoot = request.projectRoot;
    key.assetReference = request.assetReference;
    key.meshTab = request.meshTab;
    key.shape = request.view.shape;
    key.meshReference = request.view.shape == MaterialPreviewShape::Mesh ? request.view.meshReference : std::string();
    key.ground = request.view.ground;
    key.savedBytes = request.savedBytes;

    // Matter MP3b: a Substance tab always has its floor (the particles land on it) and no asset mesh.
    if(request.substance)
    {
        key.substance = true;
        key.meshTab = false;
        key.shape = MaterialPreviewShape::Sphere;
        key.meshReference.clear();
        key.ground = true;
    }

    for(const auto& [slot, material] : request.slotDefaults)
    {
        key.slotDefaults += slot + "=" + material + ";";
    }

    // A failed build stays failed until the request changes (the tab shows Fast and the reason meanwhile).
    if(m_failedKey && *m_failedKey == key)
    {
        return false;
    }

    m_failedKey.reset();

    if(!m_built || *m_built != key)
    {
        if(!Build(key, request, services))
        {
            m_failedKey = key;
            m_state = AssetPreviewStageStatus::State::Failed;
            Log::Warning("Asset preview (Full): " + m_message);
            return false;
        }
    }

    UpdateCamera(request.view);
    m_frameView = request.view;
    m_frameLighting = request.lighting;
    m_frameTimeOfDayHours = request.timeOfDayHours;
    m_frameVolumetrics = request.volumetrics;
    m_frameHazeDensity = request.hazeDensity;
    m_frameWind = request.wind;
    m_frameWindStrength = request.windStrength;
    m_frameWindDirectionDegrees = request.windDirectionDegrees;
    m_frameSubstance = request.substance;

    switch(renderer.GetSceneSlotState(SceneSlot::AssetPreview))
    {
    case Renderer::SceneSlotState::Ready:
        m_state = AssetPreviewStageStatus::State::Ready;
        m_message.clear();
        PublishDraft(request, renderer);
        return true;
    case Renderer::SceneSlotState::Building:
        m_state = AssetPreviewStageStatus::State::Preparing;
        m_message = "Preparing full view...";
        return false;
    default:
        m_state = AssetPreviewStageStatus::State::Failed;
        m_message = "The preview scene is not in the renderer.";
        m_failedKey = key;
        return false;
    }
}

bool AssetPreviewStage::EnsureCatalog(const StructureKey& key, const Services& services)
{
    if(m_catalog)
    {
        return true;
    }

    Renderer& renderer = *services.renderer;
    auto catalog = std::make_unique<FileSceneAssetCatalog>();

    if(!catalog->Initialize(renderer.GetDevice(), renderer.GetResourceUploader(), renderer.GetResourceDescriptorHeap(),
        services.vertexShader, services.pixelShader))
    {
        m_message = "The preview's asset catalog could not be created.";
        return false;
    }

    catalog->SetProjectAssets(ProjectPaths(key.projectRoot), *services.registry);
    m_catalog = std::move(catalog);
    m_catalogProject = key.projectRoot;
    m_catalogAsset = key.assetReference;
    return true;
}

bool AssetPreviewStage::Build(const StructureKey& key, const AssetPreviewStageRequest& request, const Services& services)
{
    const auto start = std::chrono::steady_clock::now();
    Renderer& renderer = *services.renderer;
    // Another asset or project starts a new catalog: its own copies (D5), nothing of the previous asset kept.
    const bool newCatalog = !m_catalog || m_catalogProject != key.projectRoot || m_catalogAsset != key.assetReference;
    const bool savedRevision = !newCatalog && m_built && m_built->savedBytes != key.savedBytes;
    RetireCurrent(renderer, newCatalog);

    if(!EnsureCatalog(key, services))
    {
        return false;
    }

    FileSceneAssetCatalog& catalog = *m_catalog;
    Material* defaultMaterial = catalog.ResolveMaterial("builtin:default");

    if(!defaultMaterial)
    {
        m_message = "The engine default material is unavailable: " + catalog.GetLastMaterialError();
        return false;
    }

    // The asset's material: a saved revision reads the saved document again (a new version), so the fields the per-frame
    // parameter path cannot change (opacity mode, sidedness, textures...) apply (D7).
    m_assetMaterial = defaultMaterial;

    if(!key.meshTab && !key.substance)
    {
        Material* material = savedRevision ? catalog.ResolveFreshMaterial(key.assetReference) :
            catalog.ResolveMaterial(key.assetReference);

        if(!material && savedRevision)
        {
            // The catalog's version limit: start a fresh catalog for this asset.
            RetireCurrent(renderer, true);

            if(!EnsureCatalog(key, services))
            {
                return false;
            }

            return Build(key, request, services);
        }

        if(!material)
        {
            m_message = "The material could not be loaded: " + catalog.GetLastMaterialError();
            return false;
        }

        m_assetMaterial = material;
    }

    // The asset's mesh: a shape, a dropped mesh (material tabs) or the tab's mesh. MP3b: a Substance tab has none (the floor at 0).
    Mesh* mesh = nullptr;
    Transform transform;
    float groundHeight = key.substance ? 0.0f : ShapeGroundHeight(key.shape);

    if(key.substance)
    {
        // No asset mesh: the floor only.
    }
    else if(key.shape == MaterialPreviewShape::Mesh)
    {
        mesh = key.meshReference.empty() ? nullptr : catalog.ResolveMesh(key.meshReference);

        if(!mesh)
        {
            m_message = "The mesh could not be loaded: " + catalog.GetLastMeshError();
            return false;
        }

        // The Fast view's framing (MaterialPreviewRenderer::FrameMeshBounds): centred, scaled to an enclosing radius of 1.
        const MeshBounds& bounds = mesh->GetBounds();
        const Vector3 center = (bounds.min + bounds.max) * 0.5f;
        const Vector3 half = (bounds.max - bounds.min) * 0.5f;
        const float radius = half.Length();

        if(!bounds.valid || !std::isfinite(radius) || radius <= 0.0f)
        {
            m_message = "The mesh has no usable bounds.";
            return false;
        }

        const float scale = 1.0f / radius;
        transform.scale = {scale, scale, scale};
        transform.position = center * -scale;
        groundHeight = (bounds.min.y - center.y) * scale;
    }
    else if(key.shape == MaterialPreviewShape::Sphere)
    {
        mesh = catalog.ResolveMesh("builtin:sphere");
    }
    else
    {
        std::string error;
        const auto reference = catalog.RegisterGeneratedMesh(ToImportedMesh(
            key.shape == MaterialPreviewShape::Cube ? MaterialPreviewShapes::MakeCube() :
            key.shape == MaterialPreviewShape::Plane ? MaterialPreviewShapes::MakePlane() : MaterialPreviewShapes::MakeCylinder()),
            &error);
        mesh = reference ? catalog.ResolveMesh(*reference) : nullptr;

        if(!mesh)
        {
            m_message = "The " + ShapeReference(key.shape) + " shape could not be created: " + error;
            return false;
        }
    }

    if(!mesh && !key.substance)
    {
        m_message = "The preview shape is unavailable: " + catalog.GetLastMeshError();
        return false;
    }

    RenderSlotBinding asset{.mesh = mesh, .material = m_assetMaterial};

    // Mesh tabs: each slot's default material (AE6), the engine default where a slot has none.
    if(key.meshTab)
    {
        for(const auto& [slot, reference] : request.slotDefaults)
        {
            if(Material* slotMaterial = reference.empty() ? nullptr : catalog.ResolveMaterial(reference))
            {
                asset.slotMaterials[slot] = slotMaterial;
            }
        }
    }

    if(mesh)
    {
        m_scene->AddRenderObject(RenderSlotValue(asset));
        m_scene->SetRenderObjectTransform(0, transform);
    }

    // The ground: neutral 18% grey, rough.
    m_groundMaterial = std::make_unique<Material>(*defaultMaterial);
    std::fill(std::begin(m_groundMaterial->baseColor), std::end(m_groundMaterial->baseColor), 0.18f);
    m_groundMaterial->roughness = 0.85f;
    m_groundMaterial->metallic = 0.0f;

    if(key.ground)
    {
        std::string error;
        const auto reference = catalog.RegisterGeneratedMesh(ToImportedMesh(MaterialPreviewShapes::MakeGround()), &error);
        Mesh* groundMesh = reference ? catalog.ResolveMesh(*reference) : nullptr;

        if(!groundMesh)
        {
            m_message = "The ground could not be created: " + error;
            return false;
        }

        Transform ground;
        ground.position = {0.0f, groundHeight - 0.001f, 0.0f};
        ground.scale = {GroundScale, 1.0f, GroundScale};
        m_scene->AddRenderObject(RenderSlotValue(RenderSlotBinding{.mesh = groundMesh, .material = m_groundMaterial.get()}));
        m_scene->SetRenderObjectTransform(mesh ? 1 : 0, ground);
    }

    BuildStudioLighting();
    std::vector<Material*> materials = catalog.GetMaterials();
    materials.push_back(m_groundMaterial.get());

    if(!renderer.InitializeSceneResources(SceneSlot::AssetPreview, *m_scene, materials))
    {
        m_message = "The renderer could not build the preview scene (see the log).";
        return false;
    }

    m_built = key;
    m_publishedDraft.clear();
    // MP3b: the Substance rows are built again against this catalog (the old one's sprite textures went with it).
    m_substanceRowsFor.reset();
    m_windSeconds = 0.0;
    ++m_windClockIdentity;
    ++m_buildCount;
    m_lastBuildMilliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    Log::Info("Asset preview (Full): scene built for " + key.assetReference + " in " +
        std::to_string(static_cast<int>(m_lastBuildMilliseconds)) + " ms.");
    return true;
}

void AssetPreviewStage::BuildStudioLighting()
{
    // Three rectangular Area Lights in the Fast view's key, fill and rim directions (MaterialPreview.hlsl), facing the asset.
    // Their flux is set from the neutral environment's illuminance at this exposure, so the rig reads alike in every project:
    // a panel of flux F lights the asset with about F / (pi d^2) lux on its axis.
    const SceneLightingSettings& settings = m_view.GetLightingSettings();
    const float environmentIlluminance = PreviewPi * 0.18f * settings.environmentLuminanceScale;
    struct Panel
    {
        Vector3 toward;
        float width;
        float height;
        float illuminance;
        const char* name;
    };
    const Panel panels[] = {
        {{-3.0f, 4.0f, -4.0f}, 1.6f, 1.6f, 2.0f, "preview-key"},
        {{4.0f, 1.0f, -1.0f}, 2.2f, 1.2f, 0.6f, "preview-fill"},
        {{1.0f, 3.0f, 4.0f}, 1.0f, 1.8f, 1.2f, "preview-rim"}};

    m_studioLighting = {};
    m_studioLighting.lightingSettings = settings;

    for(const Panel& panel : panels)
    {
        const Vector3 toward = panel.toward.Normalized();
        ResolvedSceneLight light;
        light.type = LightType::Area;
        light.position = toward * StudioDistance;
        light.direction = toward * -1.0f;
        Vector3 tangent = Vector3::Cross(Vector3{0.0f, 1.0f, 0.0f}, light.direction);
        light.tangent = tangent.Length() > 1e-4f ? tangent.Normalized() : Vector3{1.0f, 0.0f, 0.0f};
        light.areaShape = AreaLightShape::Rectangle;
        light.areaWidth = panel.width;
        light.areaHeight = panel.height;
        // As a scene Light resolves: no range window (the default range of a resolved light is 0, which emits nothing), no
        // spread and open barn doors.
        light.range = 2.0f * StudioDistance + 20.0f;
        light.rangeAttenuation = false;
        light.barnDoorAngles.fill(LightComponent::MaximumBarnDoorAngle);
        light.barnDoorLengths.fill(0.0f);
        light.intensity = (std::min)(panel.illuminance * environmentIlluminance * PreviewPi * StudioDistance * StudioDistance,
            LightComponent::MaximumIntensity);
        light.objectID = panel.name;
        m_studioLighting.additionalLights.push_back(light);
    }
}

void AssetPreviewStage::UpdateCamera(const MaterialPreviewView& view)
{
    // The Fast view's orbit (ComputeMaterialPreviewCamera), so both views frame the asset alike.
    const Vector3 target{view.target[0], view.target[1], view.target[2]};
    const float cosinePitch = std::cos(view.pitch);
    const Vector3 direction{std::sin(view.yaw) * cosinePitch, std::sin(view.pitch), std::cos(view.yaw) * cosinePitch};
    Camera& camera = m_view.GetCamera();
    camera.SetPosition(target + direction * view.distance);
    camera.SetTarget(target);
    camera.SetVerticalFov(PreviewVerticalFov);
    camera.SetAspectRatio(view.height > 0 ? float(view.width) / float(view.height) : 1.0f);
    camera.SetNearPlane((std::max)(0.01f, view.distance * 0.02f));
    camera.SetFarPlane(view.distance + 40.0f);
}

void AssetPreviewStage::BuildSubstanceRows(const SubstanceData& draft, const std::filesystem::path& projectRoot,
    const ProjectAssetRegistry& registry)
{
    m_substanceRows.rows.clear();
    m_substanceRows.pendingSprites.clear();
    m_substanceRows.spriteTextures.clear();
    std::map<std::string, std::uint32_t, std::less<>> rowByReference;
    const ProjectPaths paths(projectRoot);

    // As FileSceneRuntime::ResolveSubstance: the row, its glint row (aerosols), its sprite, then the rows it turns into.
    std::function<std::uint32_t(const SubstanceData&, const std::string&, int)> add =
        [&](const SubstanceData& data, const std::string& reference, int depth) -> std::uint32_t
    {
        if(m_substanceRows.rows.size() >= 256)
        {
            return MatterGpu::NoRow;
        }

        const std::uint32_t row = static_cast<std::uint32_t>(m_substanceRows.rows.size());
        m_substanceRows.rows.push_back(MatterSubstanceRow(data));

        if(!reference.empty())
        {
            rowByReference.emplace(reference, row);
        }

        if(data.aerosolRadius > 0.0f && data.foldDensityPerKg > 0.0f && m_substanceRows.rows.size() < 256)
        {
            const std::uint32_t glintRow = static_cast<std::uint32_t>(m_substanceRows.rows.size());
            m_substanceRows.rows[row].glintRow = glintRow;
            m_substanceRows.rows.push_back(MatterReference::GlintSubstance(m_substanceRows.rows[row]));

            if(!data.appearance.spriteTexture.empty())
            {
                m_substanceRows.pendingSprites.emplace_back(glintRow, data.appearance.spriteTexture);
            }
        }

        if(!data.appearance.spriteTexture.empty())
        {
            m_substanceRows.pendingSprites.emplace_back(row, data.appearance.spriteTexture);
        }

        const auto linked = [&](const std::string& target) -> std::uint32_t
        {
            if(target.empty())
            {
                return MatterGpu::NoRow;
            }

            if(const auto found = rowByReference.find(target); found != rowByReference.end())
            {
                return found->second;
            }

            const auto id = AssetID::ParseReference(target);
            const auto* record = id ? registry.Find(*id) : nullptr;
            SubstanceData linkedData;
            std::string error;

            if(depth >= SubstanceLinkDepth || !record || record->type != AssetType::Substance)
            {
                return MatterGpu::NoRow;
            }

            const AssetResolution resolved = ProjectAssetResolver::Resolve(paths, registry, *id);

            if(resolved.status != AssetAvailability::Available || !Substances::LoadFromFile(resolved.resolvedPath, linkedData, &error))
            {
                return MatterGpu::NoRow;
            }

            return add(linkedData, target, depth + 1);
        };
        const std::uint32_t frozenRow = linked(data.frozenSubstance);
        const std::uint32_t meltedRow = linked(data.meltedSubstance);
        const std::uint32_t productRow = linked(data.productSubstance);
        m_substanceRows.rows[row].frozenRow = frozenRow;
        m_substanceRows.rows[row].meltedRow = meltedRow;
        m_substanceRows.rows[row].productRow = productRow;
        return row;
    };

    // The tab's own asset is the working copy (a substance that turns into itself takes the edits too).
    add(draft, m_built ? m_built->assetReference : std::string(), 0);
}

void AssetPreviewStage::CaptureMatter(MatterFrameInput& frame, double deltaSeconds, const ProjectAssetRegistry& registry)
{
    frame = MatterFrameInput{};

    if(!m_frameSubstance || !m_built || !m_built->substance || !m_catalog)
    {
        return;
    }

    const SubstancePreviewRequest& preview = *m_frameSubstance;

    if(!m_substanceRowsFor || !(*m_substanceRowsFor == preview.substance))
    {
        BuildSubstanceRows(preview.substance, m_built->projectRoot, registry);
        m_substanceRowsFor = preview.substance;
    }

    // The sprite atlases (as FileSceneRuntime::CaptureMatter): a row draws its procedural shape until its texture is resident.
    if(!m_substanceRows.pendingSprites.empty())
    {
        const ProjectPaths paths(m_built->projectRoot);

        std::erase_if(m_substanceRows.pendingSprites, [&](const std::pair<std::uint32_t, std::string>& pending)
        {
            Texture* texture = nullptr;
            std::string error;
            const auto state = m_catalog->RequestDecalTexture(pending.second, MaterialTextureInterpretations::Decal[0], paths, registry,
                texture, error);

            if(state == FileSceneAssetCatalog::DecalTextureState::Pending)
            {
                return false;
            }

            if(state == FileSceneAssetCatalog::DecalTextureState::Failed || !texture)
            {
                return true;
            }

            m_substanceRows.leases.try_emplace(texture, texture->Retain());
            m_substanceRows.rows[pending.first].spriteTexture = texture->GetDescriptorIndex();

            if(std::find(m_substanceRows.spriteTextures.begin(), m_substanceRows.spriteTextures.end(), texture) ==
                m_substanceRows.spriteTextures.end())
            {
                m_substanceRows.spriteTextures.push_back(texture);
            }

            return true;
        });
    }

    if(m_substanceRows.rows.empty())
    {
        return;
    }

    // Keys new with every scene build and restart: a restart starts from an empty range.
    const std::string serial = m_built->assetReference + "#" + std::to_string(m_buildCount) + "." + std::to_string(preview.restartSerial);
    MatterVolumeInput volume;
    volume.key = MatterObjectKey("asset-preview-matter-volume:" + serial);
    volume.world = Matrix4::Translation(0.0f, 0.5f * SubstanceVolumeHeight - 0.25f, 0.0f) *
        Matrix4::Scale(SubstanceVolumeWidth, SubstanceVolumeHeight, SubstanceVolumeWidth);
    volume.edge = static_cast<std::uint32_t>(MatterEdge::Kill);
    volume.capacity = 32768;
    frame.volumes.push_back(volume);

    MatterEmitterInput emitter;
    emitter.key = MatterObjectKey("asset-preview-matter-emitter:" + serial);
    emitter.volumeKey = volume.key;
    emitter.pose = Matrix4::Translation(0.0f, SubstanceEmitterHeight, 0.0f);
    emitter.substance = 0;
    emitter.shape = static_cast<std::uint32_t>(MatterEmitterShape::Point);
    emitter.rate = std::clamp(preview.rate, 0.0f, MatterEmitterComponent::MaximumRate);
    emitter.capacity = volume.capacity;
    emitter.direction = {0.0f, -1.0f, 0.0f};
    emitter.speedMinimum = std::clamp((std::min)(preview.speedMinimum, preview.speedMaximum), 0.0f, MatterEmitterComponent::MaximumSpeed);
    emitter.speedMaximum = std::clamp(preview.speedMaximum, emitter.speedMinimum, MatterEmitterComponent::MaximumSpeed);
    emitter.spreadDegrees = std::clamp(preview.spreadDegrees, 0.0f, 180.0f);
    emitter.temperatureMinimum = emitter.temperatureMaximum = std::clamp(preview.spawnTemperature,
        MatterEmitterComponent::MinimumTemperature, MatterEmitterComponent::MaximumTemperature);
    emitter.radiusMinimum = std::clamp((std::min)(preview.radiusMinimum, preview.radiusMaximum), MatterEmitterComponent::MinimumRadius,
        MatterEmitterComponent::MaximumRadius);
    emitter.radiusMaximum = std::clamp(preview.radiusMaximum, emitter.radiusMinimum, MatterEmitterComponent::MaximumRadius);
    frame.emitters.push_back(emitter);

    frame.substances = m_substanceRows.rows;
    frame.spriteTextures = m_substanceRows.spriteTextures;
    frame.deltaSeconds = preview.paused ? 0.0f : static_cast<float>(std::clamp(deltaSeconds, 0.0, 0.1));
    frame.ambientWind = m_frameWindVelocity;
    frame.ambientTemperature = std::clamp(preview.airTemperature, MatterEmitterComponent::MinimumTemperature,
        MatterEmitterComponent::MaximumTemperature);
    frame.gustStrength = m_frameWind ? 1.0f : 0.0f;
    frame.humidity = 0.6f;
}

SceneLightingSnapshot AssetPreviewStage::BuildProjectSkyLighting(float timeOfDayHours)
{
    // A daylight calibration (as the project's outdoor scenes use) and a sun on the equinox at the weather's default latitude
    // (WeatherSettings: 47 degrees), east +X, up +Y, north -Z. The physical sky attenuates and tints it on the way down.
    constexpr float Latitude = 47.0f * PreviewPi / 180.0f;
    constexpr float SunIlluminance = 120000.0f;
    constexpr float SunAngularRadius = 0.004712389f;
    SceneLightingSnapshot lighting;
    lighting.lightingSettings.referenceEV100 = 15.0f;
    lighting.lightingSettings.environmentLuminanceScale = Photometry::NeutralEnvironmentLuminanceScaleFloat(15.0f);
    const float hourAngle = (std::clamp(timeOfDayHours, 0.0f, 24.0f) - 12.0f) * (PreviewPi / 12.0f);
    const Vector3 toSun{-std::sin(hourAngle), std::cos(Latitude) * std::cos(hourAngle), std::sin(Latitude) * std::cos(hourAngle)};
    ResolvedSceneLight sun;
    sun.type = LightType::Directional;
    sun.direction = toSun.Normalized() * -1.0f;
    sun.intensity = SunIlluminance;
    sun.angularRadius = SunAngularRadius;
    sun.affectsAtmosphere = true;
    sun.range = 1000.0f;
    sun.rangeAttenuation = false;
    sun.objectID = "preview-sun";
    lighting.sunDirectional = sun;
    return lighting;
}

void AssetPreviewStage::ConfigureVolumetricsAndWind(RendererOptions& options, Renderer& renderer, AssetPreviewLighting preset)
{
    // Wind (S2-6): the toolbar's wind from its compass direction, the default gusts, the stage's own clock.
    constexpr float ReferenceWindSpeed = 5.0f;
    const float direction = m_frameWindDirectionDegrees * (PreviewPi / 180.0f);
    Vector3 windVelocity = m_frameWind ? Vector3{std::cos(direction), 0.0f, std::sin(direction)} *
        (std::clamp(m_frameWindStrength, 0.0f, 2.0f) * ReferenceWindSpeed) : Vector3{0.0f, 0.0f, 0.0f};

    // Matter MP3c: a Substance tab's crosswind blows across the view (+X), in AIR and outside it, so drag shows as drift.
    if(m_frameSubstance && m_built && m_built->substance)
    {
        windVelocity.x += std::clamp(m_frameSubstance->crosswind, 0.0f, 10.0f);
    }

    m_frameWindVelocity = windVelocity;
    options.wind.reset();

    if(m_frameWind)
    {
        const double delta = std::clamp(double(options.frameDeltaSeconds), 0.0, 0.1);
        m_windSeconds += delta;
        WindFrameRequest wind;
        wind.ambientVelocity = windVelocity;
        wind.seconds = m_windSeconds;
        wind.deltaSeconds = static_cast<float>(delta);
        wind.seed = 0x57494E44u;
        wind.clockIdentity = m_windClockIdentity;
        options.wind = wind;
    }

    // Volumetrics (S2-5, D10): the preview's own AIR domain, 64 x 32 x 64 cells of 0.25 m (16 x 8 x 16 m around the asset, which is
    // normalized to a radius of 1 m), centred a quarter of its height above the asset so it stays put as the camera orbits.
    // Open (no voxel bake): the haze is not stopped by the ground.
    const std::optional<AirMistRenderRequest> levelFog = std::move(options.airMist);
    options.air.reset();
    options.airMist.reset();
    // Matter MP3b: a Substance tab always runs the domain and shows its mist (fine particles fold into it); the haze only with Haze.
    const bool substance = m_frameSubstance.has_value() && m_built && m_built->substance;

    if(!m_frameVolumetrics && !substance)
    {
        return;
    }

    if(renderer.PrepareSceneSlotAir(SceneSlot::AssetPreview))
    {
        AirFrameRequest air;
        air.enabled = true;
        air.maximumStepsPerFrame = 1;
        air.deltaSeconds = options.frameDeltaSeconds;
        air.settings.dimensions = {64, 32, 64};
        air.settings.cellExponent = -2;
        air.settings.ambientVelocity = windVelocity;
        air.cameraPosition = {0.0f, 2.0f, 0.0f};
        options.air = std::move(air);
    }

    if(preset == AssetPreviewLighting::LevelEnvironment)
    {
        // The level's haze and mist appearance (its mist field stays in the level).
        options.airMist = levelFog;

        if(options.airMist)
        {
            options.airMist->mistVisible = substance;
        }

        return;
    }

    FogRenderInputs fog;
    fog.mistVisible = substance;
    fog.haze.enabled = m_frameVolumetrics;
    fog.haze.attenuationDistance = std::clamp(1.0f / (std::max)(m_frameHazeDensity, 1.0e-5f),
        EnvironmentalHazeSettings::MinimumAttenuationDistance, EnvironmentalHazeSettings::MaximumAttenuationDistance);
    // From the camera on: the asset is 4 m away, inside the default 5 m fade-in.
    fog.haze.nearTransition = EnvironmentalHazeSettings::MinimumNearTransition;
    options.airMist = BuildFogRenderRequest(fog);
}

bool AssetPreviewStage::ConfigureFrame(RendererOptions& options, Renderer& renderer)
{
    AssetPreviewLighting preset = m_frameLighting;
    const SceneLightingSnapshot* levelLighting = options.GetLighting();
    m_notice.clear();

    if(preset == AssetPreviewLighting::LevelEnvironment && !levelLighting)
    {
        preset = AssetPreviewLighting::ProjectSky;
        m_notice = "No level is open: Level environment shows Project sky.";
    }

    SceneLightingSnapshot lighting;
    std::optional<PhysicalSkySettings> physicalSky;
    std::shared_ptr<const Weather::RenderFrame> weather;
    float overheadCloudCover = -1.0f;
    bool hdriSky = false;
    std::optional<CameraExposure> levelExposure;

    switch(preset)
    {
    case AssetPreviewLighting::ProjectSky:
        lighting = BuildProjectSkyLighting(m_frameTimeOfDayHours);
        physicalSky = PhysicalSkySettings{};
        break;
    case AssetPreviewLighting::LevelEnvironment:
        // The level's sky inputs as they are this frame: its calibration, sun (shadow owner) and other Directionals (a moon),
        // physical sky or HDRI sky, weather and camera exposure. Its local lights and geometry stay in the level.
        lighting.lightingSettings = levelLighting->lightingSettings;
        lighting.sunDirectional = levelLighting->sunDirectional;

        for(const ResolvedSceneLight& light : levelLighting->additionalLights)
        {
            if(light.type == LightType::Directional)
            {
                lighting.additionalLights.push_back(light);
            }
        }

        physicalSky = options.physicalSky;
        weather = options.weather;
        overheadCloudCover = options.overheadCloudCover;
        hdriSky = options.hdriSky;
        levelExposure = options.levelExposure;
        break;
    default:
        lighting = m_studioLighting;
        break;
    }

    // Studio: the dim neutral environment instead of the level's sky or HDRI; the sky presets use the renderer's own.
    const bool studio = preset == AssetPreviewLighting::Studio;
    const float environmentScale = EnvironmentRadianceMultiplier(m_studioLighting.lightingSettings) * StudioEnvironmentFraction;

    if(!renderer.UseStudioEnvironment(SceneSlot::AssetPreview, studio, environmentScale))
    {
        m_message = "The Studio environment could not be created.";
        return false;
    }

    options.lighting = std::move(lighting);
    options.sharedLighting.reset();
    options.physicalSky = std::move(physicalSky);
    options.physicalSkyUpdateRequest = false;
    options.weather = std::move(weather);
    options.overheadCloudCover = overheadCloudCover;
    options.hdriSky = hdriSky;
    ConfigureVolumetricsAndWind(options, renderer, preset);
    options.airVisualization.reset();
    options.airTemperature.reset();
    options.airDivergence.reset();
    options.airCells.reset();
    options.editorGrid.reset();
    options.editorColliderOverlay = nullptr;
    options.editorVoxelOverlay = nullptr;
    options.selectedObject = (std::numeric_limits<std::size_t>::max)();
    options.selectedObjects.clear();
    options.view.reset();
    options.levelExposure = std::move(levelExposure);
    options.loadingScreen.reset();
    options.viewMode = ViewModeFor(m_frameView.drawMode);
    options.triangleDensity = false;
    options.meshLevelColors = false;
    return true;
}

void AssetPreviewStage::PublishDraft(const AssetPreviewStageRequest& request, Renderer& renderer)
{
    if(!request.draft || request.meshTab || !m_catalog || !m_assetMaterial)
    {
        return;
    }

    std::string serialized;

    try
    {
        serialized = MaterialAssetSerializer::Serialize(*request.draft).dump();
    }
    catch(const std::exception& error)
    {
        m_message = std::string("The working copy is invalid: ") + error.what();
        return;
    }

    if(serialized == m_publishedDraft)
    {
        return;
    }

    const auto id = AssetID::ParseReference(request.assetReference);
    std::string error;
    const auto versions = id ? m_catalog->GetMaterialVersions(m_catalog->GetProjectRoot(), *id, &error) : std::nullopt;
    bool published = false;

    // The working copy's parameters for the next frame, in the preview slot's table only (the level gets its own through the
    // Engine's working material notifications).
    if(versions && renderer.SelectSceneSlot(SceneSlot::AssetPreview))
    {
        published = m_catalog->PublishWorkingMaterialParameters(*versions, request.draft, renderer, error);
        renderer.SelectSceneSlot(SceneSlot::Level);
    }

    if(published)
    {
        m_publishedDraft = std::move(serialized);
    }
    else if(m_message != error)
    {
        m_message = error;
        Log::Warning("Asset preview (Full): working copy not published: " + error);
    }
}

void AssetPreviewStage::Fail(const std::string& message, Renderer& renderer)
{
    m_message = message;
    m_failedKey = m_built;
    m_state = AssetPreviewStageStatus::State::Failed;
    Release(renderer);
    m_state = AssetPreviewStageStatus::State::Failed;
}

void AssetPreviewStage::RetireCurrent(Renderer& renderer, bool catalogToo)
{
    if(!renderer.ReleaseSceneResources(SceneSlot::AssetPreview))
    {
        Log::Warning("Asset preview (Full): the preview slot could not be released now.");
    }

    Retired retired;
    retired.scene = std::move(m_scene);
    retired.groundMaterial = std::move(m_groundMaterial);

    if(catalogToo)
    {
        retired.catalog = std::move(m_catalog);
        m_catalogProject.clear();
        m_catalogAsset.clear();
        // MP3b: the Substance preview's sprite leases are on the catalog's textures.
        retired.spriteLeases = std::move(m_substanceRows.leases);
        m_substanceRows = SubstanceRows{};
        m_substanceRowsFor.reset();
    }

    m_retired.push_back(std::move(retired));
    m_scene = std::make_unique<Scene>();
    m_assetMaterial = nullptr;
    m_built.reset();
    m_publishedDraft.clear();
}

void AssetPreviewStage::Release(Renderer& renderer)
{
    if(!m_catalog && !m_built)
    {
        return;
    }

    RetireCurrent(renderer, true);
    m_state = AssetPreviewStageStatus::State::Idle;
    Log::Info("Asset preview (Full): released (in the background).");
}

void AssetPreviewStage::Collect(Renderer& renderer)
{
    // Retired scenes, materials and catalogs go once the renderer holds no released slot that may reference them.
    if(m_retired.empty() || renderer.GetRetiredSceneSlotCount() != 0)
    {
        return;
    }

    for(Retired& retired : m_retired)
    {
        // MP3b: the sprite leases before the catalog that owns their textures.
        retired.spriteLeases.clear();
        retired.scene.reset();

        if(retired.catalog)
        {
            retired.catalog->Shutdown();
        }
    }

    m_retired.clear();
}

void AssetPreviewStage::Shutdown(Renderer& renderer)
{
    Release(renderer);

    if(!m_retired.empty())
    {
        if(!renderer.WaitForGPU())
        {
            Log::Warning("Asset preview (Full): GPU drain failed at shutdown.");
        }

        renderer.CollectRetiredSceneSlots();
    }

    if(renderer.GetRetiredSceneSlotCount() != 0)
    {
        Log::Warning("Asset preview (Full): a released preview slot is still pending at shutdown; the renderer frees it.");
    }

    for(Retired& retired : m_retired)
    {
        // MP3b: the sprite leases before the catalog that owns their textures.
        retired.spriteLeases.clear();
        retired.scene.reset();

        if(retired.catalog)
        {
            retired.catalog->Shutdown();
        }
    }

    m_retired.clear();
}
