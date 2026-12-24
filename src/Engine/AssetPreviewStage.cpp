// Asset editor stage 2: the Full view's scene (AssetPreviewStage.h; build/asseteditors/stage2/DESIGN.md section 3).
#include "Engine/AssetPreviewStage.h"

#include "Core/Log.h"
#include "Project/ProjectPaths.h"
#include "Renderer/Preview/MaterialPreviewShapes.h"
#include "Renderer/Renderer.h"
#include "Renderer/TangentGenerator.h"
#include "assets/AssetID.h"
#include "assets/ImportedMesh.h"
#include "assets/MaterialAssetSerializer.h"
#include "assets/ProjectAssetRegistry.h"

#include <algorithm>
#include <cmath>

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

    if(!key.meshTab)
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

    // The asset's mesh: a shape, a dropped mesh (material tabs) or the tab's mesh.
    Mesh* mesh = nullptr;
    Transform transform;
    float groundHeight = ShapeGroundHeight(key.shape);

    if(key.shape == MaterialPreviewShape::Mesh)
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

    if(!mesh)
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

    m_scene->AddRenderObject(RenderSlotValue(asset));
    m_scene->SetRenderObjectTransform(0, transform);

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
        m_scene->SetRenderObjectTransform(1, ground);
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
    const Vector3 windVelocity = m_frameWind ? Vector3{std::cos(direction), 0.0f, std::sin(direction)} *
        (std::clamp(m_frameWindStrength, 0.0f, 2.0f) * ReferenceWindSpeed) : Vector3{0.0f, 0.0f, 0.0f};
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

    if(!m_frameVolumetrics)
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
            options.airMist->mistVisible = false;
        }

        return;
    }

    FogRenderInputs fog;
    fog.haze.enabled = true;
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
        retired.scene.reset();

        if(retired.catalog)
        {
            retired.catalog->Shutdown();
        }
    }

    m_retired.clear();
}
