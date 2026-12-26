#include "Scene/SceneDocumentAdapter.h"
#include "assets/CookedScene.h"

#include "DemoContent/FileBackedDemoScene.h"

#include "Scene/Camera.h"
#include "Scene/DirectionalLight.h"

#include "Core/Log.h"

#include "Project/ProjectPaths.h"
#include "assets/ProjectAssetResolver.h"
#include "assets/ProjectAssetRegistry.h"
#include "Scene/SceneDocumentCache.h"
#include "Scene/SceneSerializer.h"
#include "assets/ProjectSceneMembership.h"
#include "assets/ArchiveCookedMeshProvider.h"
#include "Scene/Accumulation/AccumulationFiles.h"
#include <cstring>
#include <fstream>
#include <iterator>
#include "Renderer/Mesh.h"
#include "Renderer/Renderer.h"

#include <memory>
#include <string>
#include <utility>
#include <algorithm>

namespace
{
    std::string ProjectPathText(const std::filesystem::path& path)
    {
        const auto text = path.u8string();
        return {text.begin(), text.end()};
    }
}

FileBackedDemoScene::FileBackedDemoScene(
    std::filesystem::path scenePath)
    : m_scenePath(std::move(scenePath))
{
}

// ECS phase 9 (9g-5): a packaged World's archive carries its composite; the scene keeps its own copy (level load state).
FileBackedDemoScene::FileBackedDemoScene(std::shared_ptr<const CookedScene::ArchiveScene> source)
    : m_archiveScene(std::move(source)),
      m_compositeWorld(m_archiveScene && m_archiveScene->composite ? std::make_shared<CompositeWorld>(*m_archiveScene->composite) : nullptr)
{
}

FileBackedDemoScene::FileBackedDemoScene(SceneDocument unsavedDocument)
    : m_unsavedDocument(std::move(unsavedDocument))
{
}

FileBackedDemoScene::FileBackedDemoScene(std::shared_ptr<CompositeWorld> composite)
    : m_unsavedDocument(composite->LoadedDocument()), m_compositeWorld(std::move(composite))
{
}

void FileBackedDemoScene::SetProjectAssets(
    const std::filesystem::path& root,
    const ProjectAssetRegistry& registry)
{
    m_projectRoot = root;
    m_registry = &registry;

    if(!m_scenePath.empty() && m_scenePath.is_relative())
    {
        m_scenePath = m_projectRoot / m_scenePath;
    }
}

void FileBackedDemoScene::CapturePostVolumes(std::vector<PostProcessSettings::VolumeInstance>& volumes) const
{
    volumes.clear();

    if(m_runtime && m_runtime->GetFileScene().HasDocument())
    {
        m_runtime->CapturePostVolumes(volumes);
    }
}

const std::vector<std::uint32_t>& FileBackedDemoScene::CaptureMotionBlurExclusions() const
{
    static const std::vector<std::uint32_t> none;
    return m_runtime && m_runtime->GetFileScene().HasDocument() ? m_runtime->CaptureMotionBlurExclusions() : none;
}

std::optional<PostLook> FileBackedDemoScene::GetEffectivePostLook() const
{
    if(!m_runtime || !m_runtime->GetFileScene().HasDocument())
    {
        return std::nullopt;
    }

    const auto settings = m_runtime->GetSceneSettings();

    if(settings && settings->postLook)
    {
        return settings->postLook;
    }

    if(m_effectiveEnvironment.source == EffectiveSceneEnvironment::Source::AssignedWorld && m_environmentWorld)
    {
        return m_environmentWorld->postLook;
    }

    return std::nullopt;
}

bool FileBackedDemoScene::SetObjectPostVolume(const SceneObjectMetadata& selection, const std::optional<PostVolumeComponent>& expected,
    const std::optional<PostVolumeComponent>& replacement, std::string* errorMessage)
{
    if(!m_initialized || m_objectMutationCandidate)
    {
        if(errorMessage)
        {
            *errorMessage = "The scene is not ready for Post Volume edits.";
        }

        return false;
    }

    return m_runtime->SetObjectPostVolume(selection, expected, replacement, errorMessage);
}

bool FileBackedDemoScene::SetScenePostLook(const std::optional<PostLook>& expected, const std::optional<PostLook>& replacement,
    std::string* errorMessage)
{
    if(!m_initialized || m_objectMutationCandidate)
    {
        if(errorMessage)
        {
            *errorMessage = "The scene is not ready for post-processing edits.";
        }

        return false;
    }

    return m_runtime->SetScenePostLook(expected, replacement, errorMessage);
}

void FileBackedDemoScene::CaptureSceneMatter(MatterFrameInput& frame)
{
    const bool archive = IsArchiveActivation();

    if((!archive && !m_registry) || !m_runtime->GetFileScene().HasDocument())
    {
        frame.volumes.clear();
        frame.emitters.clear();
        frame.substances.clear();
        return;
    }

    // A packaged game has no registry; its substances are read from the archive (FileSceneRuntime::ResolveSubstance).
    static const ProjectAssetRegistry noRegistry;
    m_runtime->CaptureMatter(frame, m_assets, m_projectRoot, archive ? noRegistry : *m_registry);
}

bool FileBackedDemoScene::CaptureSceneDecals(DecalFrameInput& frame, std::string& error)
{
    const bool archive = IsArchiveActivation();

    if((!archive && !m_registry) || !m_runtime->GetFileScene().HasDocument())
    {
        // Every decal removed (a scene without decals hands over an empty set once, then nothing changes).
        frame = DecalFrameInput{};
        frame.kind = DecalFrameInput::Kind::Full;
        error.clear();
        return true;
    }

    // Decal phase P3: a packaged game has no registry; its decal materials are read from the archive (ResolveDecalMaterial).
    static const ProjectAssetRegistry noRegistry;
    return m_runtime->CaptureSceneDecals(frame, m_assets, m_projectRoot, archive ? noRegistry : *m_registry, error);
}

std::filesystem::path FileBackedDemoScene::AccumulationPathOf(std::uint32_t owner, const std::string& levelID) const
{
    // The scene's own row: its file; a World's level: the level's registered scene.
    if(owner == 0u || levelID.empty())
    {
        return m_scenePath.empty() ? std::filesystem::path{} : Accumulation::SidecarPath(m_scenePath);
    }

    const std::optional<AssetID> id = AssetID::Parse(levelID);
    const AssetRecord* record = id && m_registry ? m_registry->Find(*id) : nullptr;
    return record ? Accumulation::SidecarPath(m_projectRoot / record->relativePath) : std::filesystem::path{};
}

bool FileBackedDemoScene::LoadAccumulation(std::uint32_t owner, const std::string& levelID, Accumulation::BrickSet& bricks,
    Accumulation::CanvasLevel& canvases) const
{
    bricks.clear();
    canvases = {};
    std::vector<std::byte> bytes;
    std::string source;

    if(m_archiveScene)
    {
        // A packaged game: the archive entry derived from the level's id (row 0: the scene's own).
        const std::optional<AssetID> level = owner == 0u || levelID.empty() ? std::optional<AssetID>(m_archiveScene->sceneAsset) :
            AssetID::Parse(levelID);
        const std::optional<AssetID> entry = level ? Accumulation::PackagedID(*level) : std::nullopt;

        if(!entry || !m_archiveScene->provider || !m_archiveScene->provider->ArchiveEntry(*entry))
        {
            return true;
        }

        try
        {
            bytes = m_archiveScene->provider->ReadEntry(*entry, EngineAssetPak::Type::Resource,
                Accumulation::PackagedPayloadVersion, Accumulation::PackagedLimit);
        }
        catch(const std::exception& exception)
        {
            Log::Error(std::string("Accumulation: a level's packaged bricks cannot be read: ") + exception.what());
            return false;
        }

        source = "the archive";
    }
    else
    {
        const std::filesystem::path path = AccumulationPathOf(owner, levelID);
        std::error_code error;

        if(path.empty() || !std::filesystem::is_regular_file(path, error))
        {
            return true;
        }

        std::ifstream file(path, std::ios::binary);
        const std::vector<char> characters((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());

        if(!file.good() && !file.eof())
        {
            Log::Error("Accumulation: cannot read " + path.string() + ".");
            return false;
        }

        bytes.resize(characters.size());
        std::memcpy(bytes.data(), characters.data(), characters.size());
        source = path.string();
    }

    std::string error;
    std::span<const std::byte> canvasSection;

    if(!Accumulation::Store::Decode(bytes, bricks, &error, &canvasSection))
    {
        Log::Error("Accumulation: " + source + " holds " + error + "; the level starts without accumulation.");
        return false;
    }

    // Paint canvases: a damaged canvas section loses the canvases only (the bricks stay).
    if(!canvasSection.empty() && !Accumulation::CanvasStore::Decode(canvasSection, canvases, &error))
    {
        Log::Error("Accumulation: " + source + " holds " + error + "; the level starts without its paint canvases.");
        canvases = {};
    }

    return true;
}

void FileBackedDemoScene::CaptureSceneAccumulation(Accumulation::FrameInput& frame)
{
    if(!m_runtime->GetFileScene().HasDocument())
    {
        frame = Accumulation::FrameInput{};
        return;
    }

    const auto loader = [this](std::uint32_t owner, const std::string& levelID, Accumulation::BrickSet& bricks,
        Accumulation::CanvasLevel& canvases)
    {
        return LoadAccumulation(owner, levelID, bricks, canvases);
    };

    m_runtime->CaptureAccumulation(frame, loader, {});
}

void FileBackedDemoScene::PaintAccumulation(std::span<const Accumulation::Splat> splats)
{
    if(splats.empty() || m_archiveScene)
    {
        return;
    }

    m_runtime->SplatAccumulation(splats);
    m_accumulationUnsaved = true;
}

bool FileBackedDemoScene::CopyAccumulation(std::span<const std::uint64_t> keys, Accumulation::BrickSet& bricks) const
{
    if(m_archiveScene || !m_runtime->IsAccumulationLoaded(0u))
    {
        return false;
    }

    bricks = m_runtime->GetAccumulation().CopyBricks(keys);
    return true;
}

bool FileBackedDemoScene::RestoreAccumulation(std::span<const std::uint64_t> keys, const Accumulation::BrickSet& bricks)
{
    if(m_archiveScene || !m_runtime->IsAccumulationLoaded(0u))
    {
        return false;
    }

    m_runtime->GetAccumulation().ReplaceBricks(0u, keys, bricks);
    m_accumulationUnsaved = true;
    return true;
}

bool FileBackedDemoScene::PaintCanvases(std::span<const Accumulation::CanvasDab> dabs, Accumulation::CanvasSnapshot* snapshot)
{
    if(m_archiveScene || !m_runtime->IsAccumulationLoaded(0u))
    {
        return false;
    }

    if(!dabs.empty())
    {
        m_runtime->PaintCanvases(dabs, snapshot);
        m_accumulationUnsaved = true;
    }

    return true;
}

bool FileBackedDemoScene::CopyCanvasTiles(std::span<const std::uint64_t> keys, Accumulation::CanvasTileSet& tiles) const
{
    if(m_archiveScene || !m_runtime->IsAccumulationLoaded(0u))
    {
        return false;
    }

    tiles = m_runtime->GetCanvases().CopyTiles(keys);
    return true;
}

bool FileBackedDemoScene::RestoreCanvasTiles(std::span<const std::uint64_t> keys, const Accumulation::CanvasTileSet& tiles)
{
    if(m_archiveScene || !m_runtime->IsAccumulationLoaded(0u))
    {
        return false;
    }

    m_runtime->GetCanvases().ReplaceTiles(0u, keys, tiles);
    m_accumulationUnsaved = true;
    return true;
}

bool FileBackedDemoScene::SaveAccumulation(const std::filesystem::path& scenePath, std::string* errorMessage)
{
    // Only the scene's own bricks are its to write; the file exists once something was painted.
    if(!m_accumulationUnsaved || scenePath.empty() || !m_runtime->IsAccumulationLoaded(0u))
    {
        return true;
    }

    // Paint canvases: the scene's tiles follow its bricks in the same file (version 2 only when there are any).
    const std::vector<std::byte> canvasSection = Accumulation::CanvasStore::Encode(m_runtime->GetCanvases().CopyOwner(0u));
    const std::vector<std::byte> bytes = Accumulation::Store::Encode(m_runtime->GetAccumulation().CopyOwner(0u), canvasSection);
    const std::filesystem::path path = Accumulation::SidecarPath(scenePath);
    const std::filesystem::path temporary = path.string() + ".tmp";
    std::error_code error;

    {
        std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
        file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));

        if(!file.good())
        {
            if(errorMessage)
            {
                *errorMessage = "Cannot write the scene's accumulation file " + temporary.string() + ".";
            }

            return false;
        }
    }

    std::filesystem::rename(temporary, path, error);

    if(error)
    {
        if(errorMessage)
        {
            *errorMessage = "Cannot replace the scene's accumulation file " + path.string() + ": " + error.message();
        }

        return false;
    }

    m_accumulationUnsaved = false;
    return true;
}

bool FileBackedDemoScene::Initialize(
    ID3D12Device* device,
    ResourceUploader& uploader,
    DescriptorHeap& descriptorHeap,
    const Shader* vertexShader,
    const Shader* pixelShader)
{
    return InitializeMetadataOnly(device, uploader, descriptorHeap, vertexShader, pixelShader);
}

#ifdef _DEBUG
bool FileBackedDemoScene::InitializeSynchronousDiagnostic(ID3D12Device* device, ResourceUploader& uploader,
    DescriptorHeap& descriptorHeap, const Shader* vertexShader, const Shader* pixelShader)
{
    return InitializeWithPolicy(device, uploader, descriptorHeap, vertexShader, pixelShader, false);
}
#endif

bool FileBackedDemoScene::InitializeMetadataOnly(ID3D12Device* device, ResourceUploader& uploader,
    DescriptorHeap& descriptorHeap, const Shader* vertexShader, const Shader* pixelShader)
{
    return InitializeWithPolicy(device, uploader, descriptorHeap, vertexShader, pixelShader, true);
}

bool FileBackedDemoScene::InitializeWithPolicy(ID3D12Device* device, ResourceUploader& uploader,
    DescriptorHeap& descriptorHeap, const Shader* vertexShader, const Shader* pixelShader, bool metadataOnly)
{
    if (m_initialized || m_stagingStep != StagingStep::Idle)
    {
        return false;
    }

    BeginStagedInitialization(device, uploader, descriptorHeap, vertexShader, pixelShader);
    m_stagingInputs.metadataOnly = metadataOnly;
    m_stagingInputs.warmCaches = false;
    bool done = false;

    while (!done)
    {
        if (!AdvanceStagedInitialization(done))
        {
            return false;
        }
    }

    return true;
}

void FileBackedDemoScene::BeginStagedInitialization(ID3D12Device* device, ResourceUploader& uploader,
    DescriptorHeap& descriptorHeap, const Shader* vertexShader, const Shader* pixelShader)
{
    m_stagingInputs = {device, &uploader, &descriptorHeap, vertexShader, pixelShader, true, true};
    m_stagingStep = m_initialized ? StagingStep::Idle : StagingStep::Open;
}

bool FileBackedDemoScene::AdvanceStagedInitialization(bool& done)
{
    done = false;
    const bool metadataOnly = m_stagingInputs.metadataOnly;
    std::string error;

    // Any failure leaves the candidate for its stager to shut down; the step is reset so it cannot resume.
    const auto fail = [&](std::string reason)
    {
        Log::Error("Could not prepare the scene: " + reason);
        m_stagingError = std::move(reason);
        m_stagingStep = StagingStep::Idle;
        Shutdown();
        return false;
    };

    switch (m_stagingStep)
    {
    case StagingStep::Open:
    {
        // T-15: a worker's open, finished (or still running: the next frame looks again).
        if(m_stagedOpen)
        {
            if(!m_stagedOpenJob.Finished())
            {
                return true;
            }

            if(!FinishStagedOpen(error))
            {
                Log::Error("Failed to open file-backed scene: " + error);
                m_stagingError = error;
                m_stagingStep = StagingStep::Idle;
                return false;
            }

            m_stagingStep = StagingStep::Assets;
            return true;
        }

        // Initialization is performed while this scene is inactive. Engine remains responsible for GPU synchronization
        // when replacing a previously active scene.
        Shutdown();

        Log::Info(std::string("Preparing file scene activation: mode=") +
            (metadataOnly ? "metadata-first" : "synchronous-full Debug diagnostic") + ", path=" + ProjectPathText(m_scenePath));

        // Validate the document before allocating GPU resources.
        bool opened = false;

        // The registry's level owners and the World-wide roles of a composite World (an Editor World, or a packaged one).
        const auto registerCompositeLevels = [this]
        {
            // The registry's level owners, the World first, then its Local Levels.
            // 8b: with their double placement translations (row 0, the World, has none).
            std::vector<std::string> levelIDs{m_compositeWorld->worldID};
            std::vector<PlacementTranslation> placements{PlacementTranslation{}};

            for(const CompositeWorld::Level& level : m_compositeWorld->levels)
            {
                levelIDs.push_back(level.id);
                placements.push_back(level.placement.position);
            }

            m_runtime->SetEcsShadowLevels(std::move(levelIDs), placements);

            for(std::size_t level = 0; level < m_compositeWorld->loaded.size(); ++level)
            {
                if(!m_compositeWorld->loaded[level])
                {
                    m_runtime->MarkLevelUnloaded(level + 1);
                }
            }

            // ECS phase 9 (9d-4): the World-wide roles decided by this all-at-once build, for levels composed on their own.
            SceneLevels::WorldPolicies policies;

            if(m_compositeWorld->sun)
            {
                policies.sun = SceneLevels::WorldRole{m_compositeWorld->sun->levelID, m_compositeWorld->sun->originalID};
            }

            if(m_compositeWorld->mainCamera)
            {
                policies.mainCamera = SceneLevels::WorldRole{m_compositeWorld->mainCamera->levelID,
                    m_compositeWorld->mainCamera->originalID};
            }

            m_runtime->SetWorldPolicies(std::move(policies));
        };

        if (m_archiveScene)
        {
            opened = m_runtime->LoadArchive(m_archiveScene, &error);

            // ECS phase 9 (9g-5): a packaged World registers its levels as the Editor's World does; it is never edited.
            if(opened && m_compositeWorld)
            {
                registerCompositeLevels();
            }
        }
        else if (m_unsavedDocument)
        {
            opened = m_runtime->LoadUnsavedDocument(*m_unsavedDocument, &error);

            // W5: a composite World is edited in place; the runtime checks every edited candidate against the ownership rules
            // and gives new entities the editing context's level.
            if(opened && m_compositeWorld)
            {
                m_editingLevel = m_compositeWorld->worldID;
                m_runtime->SetCompositeHooks(
                    [this](const SceneDocument& candidate, std::string& error)
                    {
                        return ValidateCompositeEdit(*m_compositeWorld, candidate, error);
                    },
                    [this](SceneObjectDocument& object)
                    {
                        AssignCompositeEntity(object);
                    },
                    [this](const SceneObjectDocument& candidate, std::string& error)
                    {
                        return ValidateCompositeEntityEdit(*m_compositeWorld, candidate, error);
                    });
                registerCompositeLevels();
            }
        }
        else if(m_stagingInputs.warmCaches && []
            {
                static const bool enabled = []
                {
                    const char* value = std::getenv("ENGINE_SCENE_OPEN_WORKER");
                    return !value || *value != '0';
                }();
                return enabled;
            }())
        {
            // T-15: the runtime is this scene's own and nothing else reads it while it stages; this thread waits for the
            // worker (FinishStagedOpen) before it touches the runtime again.
            auto staged = std::make_shared<StagedOpen>();
            m_stagedOpenJob = JobPool::Pool::Shared().Submit(JobPool::Priority::Load, 0,
                [runtime = m_runtime.get(), path = m_scenePath, staged](const JobPool::Context&)
                {
                    staged->opened = runtime->Open(path, &staged->error);
                });
            m_stagedOpen = std::move(staged);
            return true;
        }
        else
        {
            opened = m_runtime->Open(m_scenePath, &error);
        }

        if (!opened)
        {
            Log::Error("Failed to open file-backed scene: " + error);
            m_stagingError = error;
            m_stagingStep = StagingStep::Idle;
            return false;
        }

        m_stagingStep = StagingStep::Assets;
        return true;
    }

    case StagingStep::Assets:
        if (!m_assets.Initialize(m_stagingInputs.device, *m_stagingInputs.uploader, *m_stagingInputs.descriptorHeap,
                m_stagingInputs.vertexShader, m_stagingInputs.pixelShader))
        {
            return fail("Its GPU resources could not be created.");
        }

        if (m_archiveScene)
        {
            m_assets.SetArchiveScene(m_archiveScene);
        }
        else if (m_registry)
        {
            m_assets.SetProjectAssets(ProjectPaths(m_projectRoot), *m_registry);
        }

        m_assets.SetTextureStreamingEnabled(m_textureStreamingEnabled || metadataOnly);
        m_assets.SetMeshCPUCache(m_meshCPUCache);
        m_stagingStep = StagingStep::Prepare;
        return true;

    case StagingStep::Prepare:
        if (!(metadataOnly ? m_runtime->PrepareMetadata(m_assets, &error) : m_runtime->Prepare(m_assets, &error)))
        {
            for(const std::string& detail : {m_assets.GetLastMeshError(), m_assets.GetLastMaterialError()})
            {
                error += detail.empty() || error.contains(detail) ? "" : " " + detail;
            }

            return fail(error);
        }

        m_stagingStep = StagingStep::Commit;
        return true;

    case StagingStep::Commit:
        // The commit re-verifies the registry and disk against the preparation, so frames between the steps are safe.
        if (!(metadataOnly ? m_runtime->CommitMetadata(m_assets, &error) : m_runtime->Commit(&error)))
        {
            return fail(error);
        }

        m_stagingStep = StagingStep::Idle;
        m_initialized = true;
        m_metadataOnlyActivation = metadataOnly;

        // T-15: a staged scene warms its first-use caches in the next frames, before it is handed over.
        if(m_stagingInputs.warmCaches && FileSceneRuntime::WarmAfterCommitEnabled())
        {
            m_stagingStep = StagingStep::Warm;
            m_warmStep = 0;
        }

        // W3: resolve the preview environment before the Engine requests the scene environment, so the first request is the
        // effective sky (no request for a sky that is immediately replaced).
        ReadEnvironmentWorld();
        RefreshEnvironmentPreview(false);
        m_publishedEnvironmentReference = GetEnvironmentRequestReference();
        done = m_stagingStep == StagingStep::Idle;
        return true;

    case StagingStep::Warm:
        // Each step fills a cache the first frames of the active scene read (the same values, computed earlier); one that is
        // stale by then is rebuilt as before. A step that fails changes nothing: its reader reports it as before.
        if(!m_runtime->WarmAfterCommit(m_warmStep++))
        {
            m_stagingStep = StagingStep::Idle;
            done = true;
        }

        return true;

    case StagingStep::Idle:
    default:
        return false;
    }
}

FileBackedDemoScene::~FileBackedDemoScene()
{
    std::string error;
    (void)FinishStagedOpen(error);
}

bool FileBackedDemoScene::FinishStagedOpen(std::string& error)
{
    if(!m_stagedOpen)
    {
        return false;
    }

    m_stagedOpenJob.Wait();
    const bool ran = m_stagedOpenJob.GetState() == JobPool::State::Succeeded;
    const auto result = std::move(m_stagedOpen);
    error = ran ? result->error : m_stagedOpenJob.Error();
    m_stagedOpen.reset();
    m_stagedOpenJob = {};
    m_runtime->AdoptWorkerOpen();
    return ran && result->opened;
}

void FileBackedDemoScene::Shutdown()
{
    std::string stagedOpenError;
    (void)FinishStagedOpen(stagedOpenError);

    // This must only run after Engine has safely released any
    // renderer resources referencing this scene.
    m_initialized = false;
    m_metadataOnlyActivation = false;

    m_runtime->DiscardPreparedScene();
    m_runtime->GetScene().ClearRenderObjects();
    m_objectMutationCandidate.reset();

    // The catalog owns the objects referenced by RenderSlotValue.
    m_assets.Shutdown();
}

void FileBackedDemoScene::Update(float deltaTime)
{
    (void)deltaTime;
}

void FileBackedDemoScene::AdvanceTextureStreaming(FileSceneAssetCatalog::TextureStreamingPass pass, double expensiveBudget,
    bool forceExpensive, ProjectTexturePreparationService& preparation, Renderer& renderer,
    const std::function<bool(const AssetID&, const MaterialAssetData&)>& mayPublish)
{
    if(!m_initialized || m_objectMutationCandidate || m_runtime->HasMaterialAssignment())
    {
        return;
    }

    m_assets.AdvanceTextureStreaming(preparation, renderer, GetRuntimeIdentity(), GetScene(), mayPublish, pass, expensiveBudget,
        forceExpensive);
}

Scene& FileBackedDemoScene::GetScene()
{
    return m_runtime->GetScene();
}

const Scene& FileBackedDemoScene::GetScene() const
{
    return m_runtime->GetScene();
}

SceneViewSettings& FileBackedDemoScene::GetViewSettings()
{
    return m_runtime->GetViewSettings();
}

const SceneViewSettings& FileBackedDemoScene::GetViewSettings() const
{
    return m_runtime->GetViewSettings();
}

std::vector<Material*> FileBackedDemoScene::GetMaterials()
{
    return m_assets.GetMaterials();
}

void FileBackedDemoScene::ResetCamera()
{
    if (!m_runtime->GetFileScene().HasDocument())
    {
        return;
    }

    const auto settings = m_runtime->GetSceneSettings();
    const SceneCameraDocument& source = settings->camera;

    Camera& camera = m_runtime->GetViewSettings().GetCamera();

    camera.SetPosition(source.position);
    camera.SetTarget(source.target);
    camera.SetVerticalFov(source.verticalFov);
    camera.SetAspectRatio(source.aspectRatio);
    camera.SetNearPlane(source.nearPlane);
    camera.SetFarPlane(source.farPlane);
}

void FileBackedDemoScene::SetAspectRatio(float aspectRatio)
{
    m_runtime->GetViewSettings().GetCamera().SetAspectRatio(aspectRatio);
}

const std::string& FileBackedDemoScene::GetDisplayName() const noexcept
{
    return m_runtime->GetSceneSettings()->name;
}

bool FileBackedDemoScene::MoveObjectInOrder(const SceneObjectOrderIdentity& identity, const std::string& objectID,
    const std::string& expectedPredecessor, const std::string& newPredecessor, std::string* errorMessage)
{
    if(!m_initialized || m_objectMutationCandidate)
    {
        if(errorMessage)
        {
            *errorMessage = "Reordering requires an initialized scene without a pending structural candidate.";
        }

        return false;
    }

    return m_runtime->MoveObjectInOrder(identity, objectID, expectedPredecessor, newPredecessor, errorMessage);
}

bool FileBackedDemoScene::ReorderObjects(const SceneObjectOrderIdentity& identity,
    const std::vector<std::string>& expectedOrder, const std::vector<std::string>& replacementOrder,
    std::string* errorMessage)
{
    if(!m_initialized || m_objectMutationCandidate)
    {
        if(errorMessage)
        {
            *errorMessage = "Reordering requires an initialized scene without a pending structural candidate.";
        }

        return false;
    }

    return m_runtime->ReorderObjects(identity, expectedOrder, replacementOrder, errorMessage);
}

bool FileBackedDemoScene::SetObjectPhysics(const SceneObjectMetadata& selection,
    const std::optional<Physics::PhysicsComponent>& expected,
    const std::optional<Physics::PhysicsComponent>& replacement, std::string* errorMessage)
{
    if(!m_initialized || m_objectMutationCandidate)
    {
        if(errorMessage) *errorMessage = "Physics editing requires an initialized scene without pending structure changes.";
        return false;
    }
    return m_runtime->SetObjectPhysics(selection, expected, replacement, errorMessage);
}

bool FileBackedDemoScene::SetObjectTriggerCollider(const SceneObjectMetadata& selection,
    const std::optional<Physics::TriggerColliderComponent>& expected,
    const std::optional<Physics::TriggerColliderComponent>& replacement, std::string* errorMessage)
{
    if(!m_initialized || m_objectMutationCandidate)
    {
        if(errorMessage)
        {
            *errorMessage = "Trigger Collider editing requires an initialized scene without pending structure changes.";
        }

        return false;
    }

    return m_runtime->SetObjectTriggerCollider(selection, expected, replacement, errorMessage);
}

bool FileBackedDemoScene::RenameObject(const SceneObjectMetadata& selection, std::string_view expectedName,
    std::string name, std::string* errorMessage, SceneObjectNamePolicy policy)
{
    if(!m_initialized || m_objectMutationCandidate)
    {
        if(errorMessage)
        {
            *errorMessage = "Renaming requires an initialized scene without a pending structural candidate.";
        }

        return false;
    }

    return m_runtime->RenameObject(selection, expectedName, std::move(name), errorMessage, policy);
}

bool FileBackedDemoScene::BuildHierarchySnapshot(
    SceneHierarchySnapshot& snapshot, std::string* errorMessage) const
{
    if(!m_initialized)
    {
        if(errorMessage)
        {
            *errorMessage = "Scene hierarchy is unavailable before scene initialization.";
        }

        return false;
    }

    return m_runtime->BuildHierarchySnapshot(snapshot, errorMessage);
}

std::shared_ptr<const SceneHierarchySnapshot> FileBackedDemoScene::GetHierarchySnapshot(std::string* errorMessage) const
{
    if(!m_initialized)
    {
        if(errorMessage)
        {
            *errorMessage = "Scene hierarchy is unavailable before scene initialization.";
        }

        return nullptr;
    }

    return m_runtime->GetHierarchySnapshot(errorMessage);
}

std::optional<SceneObjectMetadata> FileBackedDemoScene::GetObjectMetadata(
    RenderObjectID runtimeIndex,
    std::string* errorMessage) const
{
    if(!m_initialized)
    {
        if(errorMessage)
        {
            *errorMessage = "File-backed scene metadata is unavailable before successful initialization or after shutdown.";
        }

        return std::nullopt;
    }

    return m_runtime->GetObjectMetadata(runtimeIndex, errorMessage);
}

bool FileBackedDemoScene::Save(std::string* errorMessage)
{
    if (!m_initialized)
    {
        if (errorMessage)
        {
            *errorMessage = "Cannot save an uninitialized file-backed scene.";
        }

        return false;
    }

    if(m_compositeWorld)
    {
        if(errorMessage)
        {
            *errorMessage = "A World preview cannot be saved: the World and its Local Levels are saved from their own documents.";
        }

        return false;
    }

    if (IsUnsaved())
    {
        if (errorMessage)
        {
            *errorMessage = "This scene has never been saved; a file path is required.";
        }

        return false;
    }

    // Decal phase P4: the painted accumulation goes beside the scene.
    return m_runtime->Save(errorMessage) && SaveAccumulation(m_scenePath, errorMessage);
}

bool FileBackedDemoScene::SaveAs(const std::filesystem::path& path, std::string* errorMessage, bool replaceExisting)
{
    if (!m_initialized || m_archiveScene || m_compositeWorld)
    {
        if (errorMessage)
        {
            *errorMessage = m_compositeWorld ? "A World preview cannot be saved as a scene: it is composed from the World and its "
                "Local Levels, which keep their own documents." : "Save As requires an initialized, editable file-backed scene.";
        }

        return false;
    }

    if(path.empty() || !path.is_absolute() || !ProjectAssetRegistry::PathsEqual(path.extension(), ".scene"))
    {
        if (errorMessage)
        {
            *errorMessage = "Save As requires an absolute .scene file path.";
        }

        return false;
    }

    // Allocate the wrapper's adopted path before persistence, as FileScene does internally.
    std::filesystem::path savedPath = path;

    if(!m_runtime->SaveAs(savedPath, errorMessage, replaceExisting))
    {
        return false;
    }

    // The runtime adopted the path only after the transactional write succeeded.
    m_scenePath = std::move(savedPath);
    m_unsavedDocument.reset();

    // Decal phase P4: the accumulation goes beside the new file (all of it, painted since or not).
    if(m_runtime->IsAccumulationLoaded(0u) && (m_runtime->GetAccumulation().OwnerBrickCount(0u) != 0 ||
        m_runtime->GetCanvases().OwnerTileCount(0u) != 0))
    {
        m_accumulationUnsaved = true;
    }

    return SaveAccumulation(m_scenePath, errorMessage);
}

std::optional<SceneObjectMetadata> FileBackedDemoScene::GetObjectMetadata(
    std::string_view objectID, std::string* errorMessage) const
{
    if(!m_initialized)
    {
        if(errorMessage)
        {
            *errorMessage = "Persistent object lookup requires an initialized file-backed scene.";
        }

        return std::nullopt;
    }

    return m_runtime->GetObjectMetadata(objectID, errorMessage);
}

std::optional<MaterialAssignmentToken> FileBackedDemoScene::PrepareMaterialAssignment(
    const SceneObjectMetadata& selection, std::string materialReference, std::string* errorMessage)
{
    if(!m_initialized)
    {
        if(errorMessage)
        {
            *errorMessage = "Material assignment requires an initialized file-backed scene.";
        }

        return std::nullopt;
    }

    return m_runtime->PrepareMaterialAssignment(selection, std::move(materialReference), errorMessage);
}

std::optional<MaterialAssignmentToken> FileBackedDemoScene::PrepareMaterialSlotAssignment(
    const SceneObjectMetadata& selection, std::string slotID, const std::optional<AssetID>& materialID,
    std::string* errorMessage)
{
    const auto fail = [&](const std::string& message) -> std::optional<MaterialAssignmentToken>
    {
        if(errorMessage)
        {
            *errorMessage = message;
        }

        return std::nullopt;
    };

    if(!m_initialized || m_runtime->HasMaterialAssignment() || m_runtime->HasPreparedScene())
    {
        return fail("Material slot assignment requires an initialized scene with no pending preparation/assignment.");
    }

    const auto metadata = GetObjectMetadata(selection.objectID, errorMessage);

    if(!metadata || metadata->runtimeIndex != selection.runtimeIndex || metadata->sceneID != selection.sceneID ||
        metadata->runtimeIdentity != selection.runtimeIdentity || metadata->structureRevision != selection.structureRevision ||
        metadata->meshReference != selection.meshReference || metadata->materialReference != selection.materialReference ||
        metadata->materialSlotBindings != selection.materialSlotBindings || metadata->bindingRevision != selection.bindingRevision)
    {
        return fail("Material slot assignment requires the current persistent object, mesh, and binding snapshot.");
    }

    const auto& object = m_runtime->GetScene().GetSlots()[metadata->runtimeIndex];

    const auto* slotMetadata = object.GetMesh() ? &object.GetMesh()->GetMetadata() :
        m_assets.FindRetainedSlotMetadata(metadata->meshReference);

    if (!slotMetadata)
    {
        return fail("Material slots await verified mesh metadata; authored overrides are retained.");
    }

    const auto& slots = slotMetadata->materialSlots;

    if(std::none_of(slots.begin(), slots.end(), [&](const auto& slot) { return slot.id == slotID; }))
    {
        return fail("Material slot does not exist on the object's current mesh: " + slotID);
    }

    Material* effective = object.GetMaterial();

    if(materialID)
    {
        const auto* record = m_registry ? m_registry->Find(*materialID) : nullptr;

        if(!record || record->type != AssetType::Material ||
            ProjectAssetResolver::Resolve(ProjectPaths(m_projectRoot), *m_registry, *materialID).status != AssetAvailability::Available)
        {
            return fail("Slot override requires an available registered material AssetID.");
        }

        const auto existing = metadata->materialSlotBindings.find(slotID);

        if(existing != metadata->materialSlotBindings.end() && existing->second == materialID->ToReference())
        {
            // An unchanged binding reuses its resolved, retained material version.
            effective = object.GetSlotMaterial(slotID);
        }
        else
        {
            effective = object.GetMesh() ? ResolveAssignmentMaterial(materialID->ToReference(), errorMessage) :
                ResolvePendingAssignmentMaterial(materialID->ToReference(), errorMessage);

            if(!effective)
            {
                return std::nullopt;
            }
        }
    }

    if(!effective || !m_assets.OwnsMaterial(*effective))
    {
        return fail("The effective slot material is unavailable or not retained by this scene's catalog.");
    }

    return m_runtime->PrepareMaterialSlotAssignment(selection, std::move(slotID), materialID, *effective, errorMessage, &m_assets);
}

Material* FileBackedDemoScene::GetPreparedMaterialAssignmentMaterial(const MaterialAssignmentToken& token) const noexcept
{
    return m_initialized ? m_runtime->GetPreparedMaterialAssignmentMaterial(token) : nullptr;
}

Material* FileBackedDemoScene::ResolveAssignmentMaterial(std::string_view reference, std::string* errorMessage)
{
    if(errorMessage)
    {
        errorMessage->clear();
    }

    Material* material = m_initialized ? m_assets.ResolveFreshMaterial(reference) : nullptr;

    if(!material && errorMessage)
    {
        *errorMessage = m_initialized ? m_assets.GetLastMaterialError() : "File-backed scene is not initialized.";
    }

    return material;
}

bool FileBackedDemoScene::CommitMaterialAssignment(
    const MaterialAssignmentToken& token, Material& sceneOwnedMaterial, std::string* errorMessage)
{
    if(!m_initialized || !m_assets.OwnsMaterial(sceneOwnedMaterial))
    {
        if(errorMessage)
        {
            *errorMessage = "Assigned material must be retained by this initialized scene's asset catalog.";
        }

        return false;
    }

    return m_runtime->CommitMaterialAssignment(token, sceneOwnedMaterial, errorMessage);
}

bool FileBackedDemoScene::RollbackMaterialAssignment(const MaterialAssignmentToken& token, std::string* errorMessage)
{
    if(!m_initialized)
    {
        if(errorMessage)
        {
            *errorMessage = "Material assignment requires an initialized file-backed scene.";
        }

        return false;
    }

    return m_runtime->RollbackMaterialAssignment(token, errorMessage);
}

bool FileBackedDemoScene::FinishMaterialAssignment(const MaterialAssignmentToken& token, std::string* errorMessage)
{
    if(!m_initialized)
    {
        if(errorMessage)
        {
            *errorMessage = "Material assignment requires an initialized file-backed scene.";
        }

        return false;
    }

    return m_runtime->FinishMaterialAssignment(token, errorMessage);
}

bool FileBackedDemoScene::CancelMaterialAssignment(const MaterialAssignmentToken& token, std::string* errorMessage)
{
    if(!m_initialized)
    {
        if(errorMessage)
        {
            *errorMessage = "Material assignment requires an initialized file-backed scene.";
        }

        return false;
    }

    return m_runtime->CancelMaterialAssignment(token, errorMessage);
}

bool FileBackedDemoScene::CheckUnsavedChanges(
    bool& dirty,
    std::string* errorMessage) const
{
    // W5: a composite World is unsaved when any of its source documents differs from its baseline.
    if(m_compositeWorld)
    {
        std::vector<bool> documents;

        if(!GetCompositeDirtyDocuments(documents, errorMessage))
        {
            return false;
        }

        dirty = std::ranges::find(documents, true) != documents.end();
        return true;
    }

    return m_runtime->CheckUnsavedChanges(dirty, errorMessage);
}

bool FileBackedDemoScene::ProjectComposite(CompositeWorldProjection& projection, std::string* errorMessage) const
{
    SceneDocument captured;
    std::string error;

    if(!m_compositeWorld || !m_runtime->CaptureDocumentForSave(captured, &error) ||
        !ProjectCompositeDocuments(*m_compositeWorld, captured, projection, error))
    {
        if(errorMessage)
        {
            *errorMessage = error.empty() ? std::string("No composite World is open.") : error;
        }

        return false;
    }

    return true;
}

std::shared_ptr<const SceneDocument> FileBackedDemoScene::CaptureWorldDocument(std::string& error) const
{
    CompositeWorldProjection projection;
    return ProjectComposite(projection, &error) ? std::make_shared<const SceneDocument>(std::move(projection.world)) : nullptr;
}

bool FileBackedDemoScene::LoadCompositeLevel(Renderer& renderer, std::size_t levelIndex, const CompositeWorldSource* source,
    std::vector<RenderObjectID>& pendingMeshSlots, std::string& error)
{
    if(!m_compositeWorld || levelIndex >= m_compositeWorld->levels.size() || levelIndex >= m_compositeWorld->loaded.size())
    {
        error = "No such Local Level in an open World.";
        return false;
    }

    if(m_compositeWorld->loaded[levelIndex])
    {
        error = "Local Level '" + m_compositeWorld->levels[levelIndex].name + "' is already loaded.";
        return false;
    }

    // ECS phase 9 (9d-4): the member on its own (O(member)), under the World-wide roles decided when the World opened.
    const CompositeWorldSource& member = source ? *source : m_compositeWorld->localSources[levelIndex];
    const ScenePlacement& placement = m_compositeWorld->levels[levelIndex].placement;
    std::vector<SceneObjectDocument> slice;

    if(!ComposeMemberSlice(m_compositeWorld->worldID, placement, member, CompositePolicies(), slice, error))
    {
        return false;
    }

    return CommitLevelSlice(renderer, levelIndex, member, slice, pendingMeshSlots, error);
}

CompositeWorldPolicies FileBackedDemoScene::CompositePolicies() const
{
    CompositeWorldPolicies policies;
    const SceneLevels::WorldPolicies& roles = m_runtime->GetLevelTable().GetWorldPolicies();

    if(roles.sun)
    {
        policies.sun = CompositeWorld::LightReference{roles.sun->levelID, roles.sun->objectID};
    }

    if(roles.mainCamera)
    {
        policies.mainCamera = CompositeWorld::LightReference{roles.mainCamera->levelID, roles.mainCamera->objectID};
    }

    return policies;
}

bool FileBackedDemoScene::CommitStagedLevel(Renderer& renderer, const StagedLevel& staged, std::vector<RenderObjectID>& pendingMeshSlots,
    std::string& error)
{
    if(!staged.succeeded)
    {
        error = staged.error;
        return false;
    }

    if(!m_compositeWorld || staged.levelIndex >= m_compositeWorld->levels.size() ||
        m_compositeWorld->levels[staged.levelIndex].id != staged.levelID || m_compositeWorld->loaded[staged.levelIndex])
    {
        error = "The staged level no longer matches an unloaded Local Level of the open World.";
        return false;
    }

    return CommitLevelSlice(renderer, staged.levelIndex, staged.source, staged.slice, pendingMeshSlots, error);
}

bool FileBackedDemoScene::BeginStagedLevelCommit(StagedLevel& staged, std::string& error)
{
    if(!staged.succeeded)
    {
        error = staged.error;
        return false;
    }

    if(!m_compositeWorld || !m_runtime || staged.levelIndex >= m_compositeWorld->levels.size() ||
        m_compositeWorld->levels[staged.levelIndex].id != staged.levelID || m_compositeWorld->loaded[staged.levelIndex] ||
        m_committingLevel)
    {
        error = "The staged level no longer matches an unloaded Local Level of the open World.";
        return false;
    }

    CheckLevelSlice(staged.levelIndex, staged.source, staged.slice);
    const PlacementTranslation placement = m_compositeWorld->levels[staged.levelIndex].placement.position;

    if(!m_runtime->BeginLevelCommit(staged.levelIndex + 1, placement, std::move(staged.slice), error,
        staged.componentsValidated))
    {
        return false;
    }

    m_committingLevel.emplace(staged.levelIndex, std::move(staged.source));
    return true;
}

FileSceneRuntime::LevelCommitStep FileBackedDemoScene::AdvanceStagedLevelCommit(Renderer& renderer, std::uint64_t budgetNs,
    std::vector<RenderObjectID>& pendingMeshSlots, std::string& error,
    const std::function<bool(std::span<const std::string>)>& beforeDelete)
{
    if(!m_committingLevel || !m_runtime || !m_compositeWorld)
    {
        error = "No staged level is committing.";
        return FileSceneRuntime::LevelCommitStep::Failed;
    }

    const auto step = m_runtime->AdvanceLevelCommit(renderer, m_assets, budgetNs, pendingMeshSlots, error, false, beforeDelete);

    if(step == FileSceneRuntime::LevelCommitStep::Done)
    {
        const std::size_t index = m_committingLevel->first;
        m_compositeWorld->SetLevelSource(index, std::move(m_committingLevel->second));
        m_compositeWorld->loaded[index] = true;
        // It is exactly its file, so it counts as unchanged from here. A placement moved while it was unloaded is an edit of the
        // World.
        m_runtime->ClearChangedLevel(index + 1);

        if(m_compositeWorld->levels[index].placement != m_compositeWorld->worldSource.document.members[index].placement)
        {
            m_runtime->GetEcsShadow()->MarkLevelChanged(0);
        }
    }

    if(step != FileSceneRuntime::LevelCommitStep::Progress)
    {
        m_committingLevel.reset();
    }

    return step;
}

bool FileBackedDemoScene::CancelStagedLevelCommit(Renderer& renderer, std::string& error,
    const std::function<bool(std::span<const std::string>)>& beforeDelete)
{
    error.clear();

    if(!m_committingLevel || !m_runtime)
    {
        return true;
    }

    m_committingLevel.reset();
    return m_runtime->CancelLevelCommit(renderer, error, beforeDelete);
}

void FileBackedDemoScene::CheckLevelSlice(std::size_t levelIndex, const CompositeWorldSource& source,
    std::span<const SceneObjectDocument> slice) const
{
#ifndef NDEBUG
    // The slice composed on its own equals the level's slice in an all-at-once build of the same sources (a difference means a
    // World-wide role moved since the World opened, or the composition drifted).
    // An all-at-once build needs every level's content.
    const bool wholeWorld = std::ranges::none_of(m_compositeWorld->localSources,
        [](const CompositeWorldSource& level) { return level.released.has_value(); });

    if(SceneEcsShadow::CheckEnabled() && wholeWorld)
    {
        std::vector<SceneObjectDocument> whole;
        std::string wholeError;
        SceneDocument composed;
        SceneDocument reference;
        composed.objects.assign(slice.begin(), slice.end());

        if(!ComposeLevelSlice(*m_compositeWorld, levelIndex, &source, whole, wholeError) ||
            (reference.objects = std::move(whole), !SceneDocumentsEqual(composed, reference)))
        {
            SceneEcsShadow::ReportFailure("CommitLevelSlice", "a level composed on its own differs from the all-at-once build" +
                (wholeError.empty() ? std::string() : ": " + wholeError));
        }
    }
#else
    (void)levelIndex;
    (void)source;
    (void)slice;
#endif
}

bool FileBackedDemoScene::CommitLevelSlice(Renderer& renderer, std::size_t levelIndex, const CompositeWorldSource& source,
    std::span<const SceneObjectDocument> slice, std::vector<RenderObjectID>& pendingMeshSlots, std::string& error)
{
    CheckLevelSlice(levelIndex, source, slice);
    const PlacementTranslation placement = m_compositeWorld->levels[levelIndex].placement.position;

    if(!m_runtime->CommitLevel(renderer, m_assets, levelIndex + 1, placement, slice, pendingMeshSlots, error))
    {
        return false;
    }

    m_compositeWorld->SetLevelSource(levelIndex, source);
    m_compositeWorld->loaded[levelIndex] = true;
    return true;

}

bool FileBackedDemoScene::SetLevelStreamingSettings(std::size_t levelIndex, const LevelStreamingSettings& settings, std::string& error)
{
    if(!m_compositeWorld || levelIndex >= m_compositeWorld->levels.size())
    {
        error = "No such Local Level in an open World.";
        return false;
    }

    if(const char* problem = ValidateLevelStreamingSettings(settings))
    {
        error = problem;
        return false;
    }

    m_compositeWorld->levels[levelIndex].streaming = settings;
    return true;
}

bool FileBackedDemoScene::SetWorldStreamingSettings(const WorldStreamingSettings& settings, std::string& error)
{
    const char* problem = m_compositeWorld ? ValidateWorldStreamingSettings(settings) : "No World is open.";

    if(problem)
    {
        error = problem;
        return false;
    }

    m_compositeWorld->streaming = settings;
    return true;
}

void FileBackedDemoScene::KeepLevelPlacement(std::size_t levelIndex)
{
    if(const std::optional<ScenePlacement> placement = m_runtime->GetLevelPlacement(levelIndex + 1))
    {
        m_compositeWorld->levels[levelIndex].placement = *placement;
    }
}

void FileBackedDemoScene::RefreshAutomaticBounds(std::size_t levelIndex)
{
    if(!m_compositeWorld || !m_runtime || levelIndex >= m_compositeWorld->levels.size() || !m_compositeWorld->loaded[levelIndex] ||
        m_compositeWorld->levels[levelIndex].streaming.authoredBounds)
    {
        return;
    }

    if(const std::optional<LevelBounds> bounds = m_runtime->ComputeLevelBounds(levelIndex + 1))
    {
        m_compositeWorld->levels[levelIndex].streaming.bounds = {*bounds};
    }
}

bool FileBackedDemoScene::BeginCompositeLevelUnload(std::size_t levelIndex, std::string& error, bool discardEdits)
{
    if(!CanUnloadCompositeLevel(levelIndex, error, discardEdits) || !m_runtime->BeginLevelUnload(levelIndex + 1, error))
    {
        return false;
    }

    KeepLevelPlacement(levelIndex);
    m_unloadingLevel = levelIndex;
    return true;
}

FileSceneRuntime::LevelCommitStep FileBackedDemoScene::AdvanceCompositeLevelUnload(Renderer& renderer, std::uint64_t budgetNs,
    std::string& error, const std::function<bool(std::span<const std::string>)>& beforeDelete)
{
    if(!m_unloadingLevel || !m_runtime || !m_compositeWorld)
    {
        error = "No Local Level is unloading.";
        return FileSceneRuntime::LevelCommitStep::Failed;
    }

    const auto step = m_runtime->AdvanceLevelUnload(renderer, budgetNs, error, beforeDelete);

    if(step == FileSceneRuntime::LevelCommitStep::Done)
    {
        m_compositeWorld->loaded[*m_unloadingLevel] = false;
        // Its next load reads its file.
        m_compositeWorld->localSources[*m_unloadingLevel].Release();
    }

    if(step != FileSceneRuntime::LevelCommitStep::Progress)
    {
        m_unloadingLevel.reset();
    }

    return step;
}

bool FileBackedDemoScene::CanUnloadCompositeLevel(std::size_t levelIndex, std::string& error, bool discardEdits) const
{
    if(!m_compositeWorld || !m_runtime || levelIndex >= m_compositeWorld->levels.size() || levelIndex >= m_compositeWorld->loaded.size() ||
        !m_compositeWorld->loaded[levelIndex])
    {
        error = "No such loaded Local Level in an open World.";
        return false;
    }

    if(discardEdits)
    {
        return true;
    }

    // The dirty pin: a level with unsaved edits stays loaded until it is saved (its edits are never dropped unasked).
    if(HasUnsavedLevelEdits(levelIndex) || m_runtime->LevelHasLiveTransformEdits(levelIndex + 1))
    {
        error = "Local Level '" + m_compositeWorld->levels[levelIndex].name + "' has unsaved edits; save it before unloading it.";
        return false;
    }

    return true;
}

bool FileBackedDemoScene::HasUnsavedLevelEdits(std::size_t levelIndex) const
{
    const SceneEcsShadow* shadow = m_runtime ? m_runtime->GetEcsShadow() : nullptr;
    const std::size_t row = levelIndex + 1;

    if(!shadow || !m_compositeWorld || levelIndex >= m_compositeWorld->loaded.size() || !m_compositeWorld->loaded[levelIndex])
    {
        return false;
    }

    if(row < shadow->ChangedLevels().size() && !shadow->ChangedLevels()[row])
    {
        return false;
    }

    const std::uint64_t revision = shadow->LevelRevision(row);

    if(const auto compared = m_comparedLevels.find(levelIndex); compared != m_comparedLevels.end() &&
        compared->second.revision == revision)
    {
        return compared->second.unsaved;
    }

    std::vector<bool> dirty;
    // A level that cannot be compared stays loaded.
    const bool unsaved = !GetCompositeDirtyDocuments(dirty, nullptr) || row >= dirty.size() || dirty[row];
    m_comparedLevels[levelIndex] = {revision, unsaved};
    return unsaved;
}

bool FileBackedDemoScene::UnloadCompositeLevel(Renderer& renderer, std::size_t levelIndex, std::string& error)
{
    if(!m_compositeWorld || levelIndex >= m_compositeWorld->levels.size() || levelIndex >= m_compositeWorld->loaded.size() ||
        !m_compositeWorld->loaded[levelIndex])
    {
        error = "No such loaded Local Level in an open World.";
        return false;
    }

    // The dirty pin: a level with unsaved edits stays loaded until it is saved (its edits are never dropped).
    std::vector<bool> dirty;

    if(!GetCompositeDirtyDocuments(dirty, &error))
    {
        return false;
    }

    if(levelIndex + 1 < dirty.size() && dirty[levelIndex + 1])
    {
        error = "Local Level '" + m_compositeWorld->levels[levelIndex].name + "' has unsaved edits; save it before unloading it.";
        return false;
    }

    KeepLevelPlacement(levelIndex);

    if(!m_runtime->UnloadLevel(renderer, levelIndex + 1, error))
    {
        return false;
    }

    m_compositeWorld->loaded[levelIndex] = false;
    return true;
}

bool FileBackedDemoScene::GetCompositeDirtyDocuments(std::vector<bool>& dirty, std::string* errorMessage) const
{
    // ECS phase 4: levels the registry saw no change in since they last compared equal are clean without a projection.
    const std::vector<bool> changed = m_compositeWorld ? m_runtime->GetChangedLevels() : std::vector<bool>{};

    // Streaming settings live in the World's document only, not in the registry.
    bool settingsChanged = m_compositeWorld && m_compositeWorld->streaming != m_compositeWorld->worldSource.document.levelStreaming;

    for(std::size_t index = 0; m_compositeWorld && index < m_compositeWorld->levels.size(); ++index)
    {
        LevelStreamingSettings saved = m_compositeWorld->worldSource.document.members[index].streaming;
        const LevelStreamingSettings& current = m_compositeWorld->levels[index].streaming;

        if(!saved.authoredBounds && !current.authoredBounds)
        {
            saved.bounds = current.bounds;
        }

        settingsChanged = settingsChanged || saved != current || (!m_compositeWorld->loaded[index] &&
            m_compositeWorld->levels[index].placement != m_compositeWorld->worldSource.document.members[index].placement);
    }

    if(m_compositeWorld && !settingsChanged && changed.size() == 1 + m_compositeWorld->levels.size() &&
        std::ranges::find(changed, true) == changed.end())
    {
        dirty.assign(changed.size(), false);
        return true;
    }

    CompositeWorldProjection projection;

    if(!ProjectComposite(projection, errorMessage))
    {
        return false;
    }

    dirty = DirtyCompositeDocuments(*m_compositeWorld, projection);

    for(std::size_t level = 0; level < dirty.size(); ++level)
    {
        if(!dirty[level])
        {
            m_runtime->ClearChangedLevel(level);
        }
    }

    return true;
}

bool FileBackedDemoScene::SaveCompositeDocuments(const ProjectPaths& paths, ProjectAssetRegistry& registry,
    std::optional<std::size_t> onlyDocument, std::size_t& saved, std::string* errorMessage)
{
    saved = 0;

    // ECS phase 9 (9e-7): a level committing in batches is partly in the registry; nothing saves until it has loaded.
    if(m_runtime && m_runtime->IsLevelStreaming())
    {
        if(errorMessage)
        {
            *errorMessage = "A Local Level is loading or unloading; save when it has finished.";
        }

        return false;
    }

    for(std::size_t index = 0; index < m_compositeWorld->levels.size(); ++index)
    {
        RefreshAutomaticBounds(index);
    }

    CompositeWorldProjection projection;

    if(!ProjectComposite(projection, errorMessage))
    {
        return false;
    }

    // Document 0 is the World; document i + 1 is levels[i]. Only dirty documents are written, each against its baseline bytes.
    auto dirty = DirtyCompositeDocuments(*m_compositeWorld, projection);

    // The World file records the automatic bounds of the levels saved with it. A World with edits of its own takes them when it is
    // saved itself.
    bool saveWorldBounds = false;

    for(std::size_t index = 0; !dirty[0] && index < m_compositeWorld->levels.size(); ++index)
    {
        const bool written = dirty[index + 1] && (!onlyDocument || *onlyDocument == index + 1);

        if(written && projection.world.members[index].streaming.bounds !=
            m_compositeWorld->worldSource.document.members[index].streaming.bounds)
        {
            dirty[0] = true;
            saveWorldBounds = true;
            break;
        }
    }
    std::vector<ProjectSceneMembership::DocumentSave> saves;
    std::vector<std::size_t> indices;

    for(std::size_t index = 0; index < dirty.size(); ++index)
    {
        if(!dirty[index] || (onlyDocument && *onlyDocument != index && !(index == 0 && saveWorldBounds)))
        {
            continue;
        }

        const auto& baseline = index == 0 ? m_compositeWorld->worldSource : m_compositeWorld->localSources[index - 1];
        const auto& document = index == 0 ? projection.world : projection.locals[index - 1];
        saves.push_back({baseline.relativePath, document, baseline.bytes});
        indices.push_back(index);
    }

    if(saves.empty())
    {
        return true;
    }

    ProjectSceneMembership::Result result;
    std::string error;

    if(!ProjectSceneMembership::SaveSceneDocuments(paths, registry, saves, result, error))
    {
        if(errorMessage)
        {
            *errorMessage = error;
        }

        return false;
    }

    // Committed: the written documents become the new baselines (exactly the bytes the transaction wrote).
    for(std::size_t entry = 0; entry < saves.size(); ++entry)
    {
        auto& baseline = indices[entry] == 0 ? m_compositeWorld->worldSource : m_compositeWorld->localSources[indices[entry] - 1];
        baseline.document = saves[entry].document;
        SerializeSceneDocument(baseline.document, baseline.bytes);
    }

    m_comparedLevels.clear();

    for(std::size_t index = 0; index < m_compositeWorld->levels.size(); ++index)
    {
        m_compositeWorld->levels[index].placement = m_compositeWorld->worldSource.document.members[index].placement;
    }

    saved = saves.size();
    return true;
}

bool FileBackedDemoScene::SetEditingLevel(const std::string& levelID)
{
    if(!m_compositeWorld)
    {
        return false;
    }

    const bool known = levelID == m_compositeWorld->worldID || std::ranges::any_of(m_compositeWorld->levels,
        [&levelID](const CompositeWorld::Level& level)
        {
            return level.id == levelID;
        });

    if(known)
    {
        m_editingLevel = levelID;
    }

    return known;
}

// New entities: the level of their parent when they have one (duplicates stay beside their source), otherwise the editing context;
// a Local Level's new root entity is parented to its level root. Identities that already carry a level (restored deletions) are kept.
void FileBackedDemoScene::AssignCompositeEntity(SceneObjectDocument& object) const
{
    if(!m_compositeWorld || object.id.empty() || object.id.find('/') != std::string::npos)
    {
        return;
    }

    std::string level = m_editingLevel;

    if(!object.parentID.empty())
    {
        const auto separator = object.parentID.find('/');
        level = separator == std::string::npos ? object.parentID : object.parentID.substr(0, separator);
    }

    object.id = CompositeWorld::RuntimeID(level, object.id);

    if(object.parentID.empty() && level != m_compositeWorld->worldID)
    {
        object.parentID = level;
        object.parentIsLevelNode = true;
    }
}

std::optional<RuntimeMaterialVersions> FileBackedDemoScene::GetMaterialVersions(
    const std::filesystem::path& canonicalProject, const AssetID& id, std::string* errorMessage) const
{
    if(!m_initialized)
    {
        if(errorMessage)
        {
            *errorMessage = "Scene material identity requires an initialized file-backed scene.";
        }

        return std::nullopt;
    }

    auto result = m_assets.GetMaterialVersions(canonicalProject, id, errorMessage);

    if(result)
    {
        result->runtimeIdentity = m_runtime->GetRuntimeIdentity();
        result->structureRevision = m_runtime->GetScene().GetStructureRevision();
    }

    return result;
}

bool FileBackedDemoScene::PublishSavedMaterialParameters(const RuntimeMaterialVersions& expected,
    const MaterialAssetData& data, std::vector<GPUMaterial> table,
    const std::function<bool(const std::vector<GPUMaterial>&)>& publisher, std::string* errorMessage)
{
    const auto current = GetMaterialVersions(expected.projectIdentity, expected.assetID);

    if(!current || !expected.Matches(*current) || m_runtime->HasMaterialAssignment())
    {
        if(errorMessage)
        {
            *errorMessage = "Saved material update rejected: scene identity, mapping, or assignment state changed.";
        }

        return false;
    }

    return m_assets.PublishSavedMaterialParameters(expected, data, std::move(table), publisher, errorMessage);
}

SavedMaterialRevisionResult FileBackedDemoScene::AdvanceSavedMaterialRevision(const RuntimeMaterialVersions& expected,
    const MaterialAssetData& data, const std::string& sourceIdentity, Renderer& renderer,
    const std::function<bool()>& sourceStillCurrent, std::string& error)
{
    const auto current = GetMaterialVersions(expected.projectIdentity, expected.assetID);

    if(!current || !expected.Matches(*current) || m_runtime->HasMaterialAssignment())
    {
        CancelSavedMaterialRevision();
        error = "Saved revision rejected: scene or material assignment identity changed.";
        return SavedMaterialRevisionResult::Rejected;
    }

    return m_assets.AdvanceSavedMaterialRevision(expected, data, sourceIdentity, renderer, sourceStillCurrent, error);
}

void FileBackedDemoScene::CancelSavedMaterialRevision()
{
    m_assets.CancelSavedMaterialRevision();
}

bool FileBackedDemoScene::PublishWorkingMaterialParameters(const RuntimeMaterialVersions& expected,
    const std::optional<MaterialAssetData>& parameters, Renderer& renderer, std::string& error)
{
    if(!m_initialized || expected.runtimeIdentity != m_runtime->GetRuntimeIdentity() ||
       expected.structureRevision != m_runtime->GetScene().GetStructureRevision() || m_runtime->HasMaterialAssignment())
    {
        error = "Working material update rejected: scene or assignment identity changed.";
        return false;
    }

    return m_assets.PublishWorkingMaterialParameters(expected, parameters, renderer, error);
}

std::unique_ptr<FileSceneRuntime> FileBackedDemoScene::PrepareObjectRestoration(
    const SceneObjectDocument& object, size_t insertionIndex, std::string* errorMessage)
{
    return m_runtime->PrepareObjectRestoration(m_assets, object, insertionIndex, errorMessage);
}

bool FileBackedDemoScene::IsAssignmentMaterialAdmitted(std::string_view reference, const Renderer& renderer)
{
    return m_assets.FindPublishedMaterial(reference, renderer) != nullptr;
}

Material* FileBackedDemoScene::ResolvePendingAssignmentMaterial(std::string_view reference, std::string* errorMessage)
{
    Material* material = m_assets.FindRetainedMaterial(reference);

    if (!material || !m_assets.ValidateRetainedResidencyMaterial(reference, material, errorMessage))
    {
        if (errorMessage && errorMessage->empty())
        {
            *errorMessage = "Unsupported pending assignment: material is not retained; deferred material-table growth is required.";
        }

        return nullptr;
    }

    return material;
}

bool FileBackedDemoScene::SetObjectCharacterController(const SceneObjectMetadata& selection,
    const std::optional<Physics::CharacterControllerComponent>& expected,
    const std::optional<Physics::CharacterControllerComponent>& replacement, std::string* errorMessage)
{
    if(!m_initialized || m_objectMutationCandidate)
    {
        if(errorMessage)
        {
            *errorMessage = "Character Controller editing requires an initialized scene without pending structure changes.";
        }

        return false;
    }

    return m_runtime->SetObjectCharacterController(selection, expected, replacement, errorMessage);
}

bool FileBackedDemoScene::SetObjectCameras(std::span<const SceneCameraChange> changes, std::string* errorMessage)
{
    if(!m_initialized || m_objectMutationCandidate)
    {
        if(errorMessage)
        {
            *errorMessage = "Camera editing requires an initialized scene without pending structure changes.";
        }

        return false;
    }

    return m_runtime->SetObjectCameras(changes, errorMessage);
}

bool FileBackedDemoScene::EditObjectComponents(std::span<const FileSceneRuntime::ComponentEditRequest> edits,
    std::string* errorMessage)
{
    if(!edits.empty() && (!m_initialized || m_objectMutationCandidate))
    {
        if(errorMessage)
        {
            *errorMessage = FileSceneRuntime::RulesFor(edits.front().replacement).sceneMessage;
        }

        return false;
    }

    return m_runtime->EditObjectComponents(edits, errorMessage);
}

bool FileBackedDemoScene::SetObjectLight(const SceneObjectMetadata& selection,
    const std::optional<LightComponent>& expected, const std::optional<LightComponent>& replacement,
    std::string* errorMessage)
{
    if(!m_initialized || m_objectMutationCandidate)
    {
        if(errorMessage)
        {
            *errorMessage = "Light editing requires an initialized scene without pending structure changes.";
        }

        return false;
    }

    return m_runtime->SetObjectLight(selection, expected, replacement, errorMessage);
}

bool FileBackedDemoScene::SetObjectAirMotor(const SceneObjectMetadata& selection,
    const std::optional<AirMotorComponent>& expected, const std::optional<AirMotorComponent>& replacement,
    std::string* errorMessage)
{
    if(!m_initialized || m_objectMutationCandidate)
    {
        if(errorMessage)
        {
            *errorMessage = "Air Motor editing requires an initialized scene without pending structure changes.";
        }

        return false;
    }

    return m_runtime->SetObjectAirMotor(selection, expected, replacement, errorMessage);
}

bool FileBackedDemoScene::SetObjectMistEmitter(const SceneObjectMetadata& selection,
    const std::optional<MistEmitterComponent>& expected, const std::optional<MistEmitterComponent>& replacement,
    std::string* errorMessage)
{
    if(!m_initialized || m_objectMutationCandidate)
    {
        if(errorMessage)
        {
            *errorMessage = "Mist Emitter editing requires an initialized scene without pending structure changes.";
        }

        return false;
    }

    return m_runtime->SetObjectMistEmitter(selection, expected, replacement, errorMessage);
}

bool FileBackedDemoScene::SetObjectDecal(const SceneObjectMetadata& selection, const std::optional<DecalComponent>& expected,
    const std::optional<DecalComponent>& replacement, std::string* errorMessage)
{
    if(!m_initialized || m_objectMutationCandidate)
    {
        if(errorMessage)
        {
            *errorMessage = "Decal editing requires an initialized scene without pending structure changes.";
        }

        return false;
    }

    return m_runtime->SetObjectDecal(selection, expected, replacement, errorMessage);
}

bool FileBackedDemoScene::SetObjectMatter(const SceneObjectMetadata& selection, const SceneEcs::ComponentValue& expected,
    const SceneEcs::ComponentValue& replacement, std::string* errorMessage)
{
    if(!m_initialized || m_objectMutationCandidate)
    {
        if(errorMessage)
        {
            *errorMessage = "Matter editing requires an initialized scene without pending structure changes.";
        }

        return false;
    }

    return m_runtime->SetObjectMatter(selection, expected, replacement, errorMessage);
}

bool FileBackedDemoScene::SetObjectStreaming(const SceneObjectMetadata& selection, const SceneEcs::ComponentValue& expected,
    const SceneEcs::ComponentValue& replacement, std::string* errorMessage)
{
    if(!m_initialized || m_objectMutationCandidate)
    {
        if(errorMessage)
        {
            *errorMessage = "Streaming editing requires an initialized scene without pending structure changes.";
        }

        return false;
    }

    return m_runtime->SetObjectStreaming(selection, expected, replacement, errorMessage);
}

bool FileBackedDemoScene::SetObjectThreadSet(const SceneObjectMetadata& selection,
    const std::optional<ThreadSetComponent>& expected, const std::optional<ThreadSetComponent>& replacement,
    std::string* errorMessage)
{
    if(!m_initialized || m_objectMutationCandidate)
    {
        if(errorMessage)
        {
            *errorMessage = "Thread Set editing requires an initialized scene without pending structure changes.";
        }

        return false;
    }

    return m_runtime->SetObjectThreadSet(selection, expected, replacement, errorMessage);
}

bool FileBackedDemoScene::SetObjectScript(const SceneObjectMetadata& selection,
    const std::optional<ScriptComponent>& expected, const std::optional<ScriptComponent>& replacement,
    std::string* errorMessage)
{
    if(!m_initialized || m_objectMutationCandidate)
    {
        if(errorMessage)
        {
            *errorMessage = "Script editing requires an initialized scene without pending structure changes.";
        }

        return false;
    }

    return m_runtime->SetObjectScript(selection, expected, replacement, errorMessage);
}

bool FileBackedDemoScene::SetObjectAudio(const SceneObjectMetadata& selection, const AudioComponentState& expected,
    const AudioComponentState& replacement, std::string* errorMessage)
{
    if(!m_initialized || m_objectMutationCandidate)
    {
        if(errorMessage)
        {
            *errorMessage = "Audio editing requires an initialized scene without pending structure changes.";
        }

        return false;
    }

    return m_runtime->SetObjectAudio(selection, expected, replacement, errorMessage);
}

bool FileBackedDemoScene::SetObjectsVoxelSettings(const std::vector<FileSceneRuntime::VoxelSettingsChange>& changes, std::string* errorMessage)
{
    if(!m_initialized || m_objectMutationCandidate)
    {
        if(errorMessage)
        {
            *errorMessage = "The scene is not ready for voxel edits.";
        }

        return false;
    }

    return m_runtime->SetObjectsVoxelSettings(changes, errorMessage);
}

bool FileBackedDemoScene::SetSceneVoxelBake(const std::optional<VoxelBakeSettings>& expected, const std::optional<VoxelBakeSettings>& replacement,
    std::string* errorMessage)
{
    if(!m_initialized || m_objectMutationCandidate)
    {
        if(errorMessage)
        {
            *errorMessage = "The scene is not ready for voxel edits.";
        }

        return false;
    }

    return m_runtime->SetSceneVoxelBake(expected, replacement, errorMessage);
}

bool FileBackedDemoScene::SetSceneEnvironmentalHaze(const std::optional<EnvironmentalHazeSettings>& expected,
    const std::optional<EnvironmentalHazeSettings>& replacement, std::string* errorMessage)
{
    if(!m_initialized || m_objectMutationCandidate)
    {
        if(errorMessage)
        {
            *errorMessage = "The scene is not ready for environmental haze edits.";
        }

        return false;
    }

    return m_runtime->SetSceneEnvironmentalHaze(expected, replacement, errorMessage);
}

bool FileBackedDemoScene::SetSceneSky(const SceneSky& expected, const SceneSky& replacement, std::string* errorMessage)
{
    if(!m_initialized || m_objectMutationCandidate)
    {
        if(errorMessage)
        {
            *errorMessage = "The scene is not ready for sky edits.";
        }

        return false;
    }

    if(!m_runtime->SetSceneSky(expected, replacement, errorMessage))
    {
        return false;
    }

    // The effective sky (and its environment request) follows at once, as an override switch does.
    RefreshEnvironmentPreview(false);
    return true;
}

bool FileBackedDemoScene::SetSceneAirEnvironment(const std::optional<AirEnvironmentSettings>& expected,
    const std::optional<AirEnvironmentSettings>& replacement, std::string* errorMessage)
{
    if(!m_initialized || m_objectMutationCandidate)
    {
        if(errorMessage)
        {
            *errorMessage = "The scene is not ready for air environment edits.";
        }

        return false;
    }

    return m_runtime->SetSceneAirEnvironment(expected, replacement, errorMessage);
}

bool FileBackedDemoScene::SetSceneAirSimulation(const std::optional<AirSimulationSettings>& expected,
    const std::optional<AirSimulationSettings>& replacement, std::string* errorMessage)
{
    if(!m_initialized || m_objectMutationCandidate)
    {
        if(errorMessage)
        {
            *errorMessage = "The scene is not ready for AIR simulation edits.";
        }

        return false;
    }

    return m_runtime->SetSceneAirSimulation(expected, replacement, errorMessage);
}

bool FileBackedDemoScene::SetSceneWeather(const std::optional<WeatherSettings>& expected,
    const std::optional<WeatherSettings>& replacement, std::string* errorMessage)
{
    if(!m_initialized || m_objectMutationCandidate)
    {
        if(errorMessage)
        {
            *errorMessage = "The scene is not ready for weather edits.";
        }

        return false;
    }

    if(!m_runtime->SetSceneWeather(expected, replacement, errorMessage))
    {
        return false;
    }

    RefreshEnvironmentPreview(false);
    return true;
}

bool FileBackedDemoScene::SetSceneMistRendering(const std::optional<MistRenderSettings>& expected,
    const std::optional<MistRenderSettings>& replacement, std::string* errorMessage)
{
    if(!m_initialized || m_objectMutationCandidate)
    {
        if(errorMessage)
        {
            *errorMessage = "The scene is not ready for mist rendering edits.";
        }

        return false;
    }

    return m_runtime->SetSceneMistRendering(expected, replacement, errorMessage);
}

bool FileBackedDemoScene::SetObjectAcoustics(const SceneObjectMetadata& selection, const std::optional<AcousticSettings>& expected,
    const std::optional<AcousticSettings>& replacement, std::string* errorMessage)
{
    if(!m_initialized || m_objectMutationCandidate)
    {
        if(errorMessage)
        {
            *errorMessage = "The scene is not ready for acoustic edits.";
        }

        return false;
    }

    return m_runtime->SetObjectAcoustics(selection, expected, replacement, errorMessage);
}

bool FileBackedDemoScene::SetObjectProbeVolume(const SceneObjectMetadata& selection, const std::optional<ProbeVolumeComponent>& expected,
    const std::optional<ProbeVolumeComponent>& replacement, std::string* errorMessage)
{
    if(!m_initialized || m_objectMutationCandidate)
    {
        if(errorMessage)
        {
            *errorMessage = "The scene is not ready for Probe Volume edits.";
        }

        return false;
    }

    return m_runtime->SetObjectProbeVolume(selection, expected, replacement, errorMessage);
}

bool FileBackedDemoScene::ValidateObjectTransform(RenderObjectID index, const Transform& transform, std::string& error) const
{
    const auto identity = m_runtime->GetObjectMetadata(index, &error);

    if(!identity)
    {
        return false;
    }

    // ECS phase 5: the object's Character Controller from the registry (no document scan); the document remains the fallback
    // while a structural change has not reached the registry yet.
    if(m_runtime->GetRegistryLocalTransform(identity->objectID))
    {
        const auto* controller = m_runtime->GetRegistryCharacterController(identity->objectID);
        return !controller || Physics::ValidateCharacterControllerTransform(*controller, transform, &error);
    }

    // ECS phase 8 (8k-3c): the live document (registry extraction).
    const auto liveDocument = m_runtime->GetLiveDocument();

    for(const auto& object : liveDocument->objects)
    {
        if(object.id == identity->objectID)
        {
            return !object.characterController ||
                Physics::ValidateCharacterControllerTransform(*object.characterController, transform, &error);
        }
    }

    error = "Transform target is absent from the authored scene.";
    return false;
}

void FileBackedDemoScene::ReadEnvironmentWorld()
{
    m_environmentWorld.reset();
    m_environmentWorldProblem.clear();
    m_worldHasDirectionalLights = false;

    if(m_archiveScene || !m_runtime->GetFileScene().HasDocument())
    {
        return;
    }

    const auto settings = m_runtime->GetSceneSettings();
    const SceneDocument& document = *settings;

    if(document.kind != SceneKind::Local || document.owningWorld.empty())
    {
        return;
    }

    // The World is read as a document only: its entities are never loaded into this preview.
    const auto id = AssetID::Parse(document.owningWorld);
    const auto* record = id && m_registry ? m_registry->Find(*id) : nullptr;

    if(!record || record->type != AssetType::Scene)
    {
        m_environmentWorldProblem = "The owning World " + document.owningWorld + " is not a registered scene.";
        return;
    }

    std::ifstream file(m_projectRoot / record->relativePath, std::ios::binary);
    const std::string bytes = file ? std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>()) : std::string{};

    if(!file.is_open() || file.bad())
    {
        m_environmentWorldProblem = "The owning World " + record->relativePath.generic_string() + " cannot be read.";
        return;
    }

    SceneDocumentCache::Parsed world;
    std::string error;

    if(!SceneDocumentCache::Parse(m_projectRoot / record->relativePath, bytes, world, &error, "Owning World environment"))
    {
        m_environmentWorldProblem = "The owning World " + record->relativePath.generic_string() + " is not a valid scene: " + error;
        return;
    }

    const auto& objects = world.document->objects;
    m_worldHasDirectionalLights = std::any_of(objects.begin(), objects.end(), [](const SceneObjectDocument& object)
    {
        return object.light && object.light->type == LightType::Directional;
    });
    m_environmentWorld = SceneDocumentCache::Copy(*world.document);
}

bool FileBackedDemoScene::RefreshEnvironmentPreview(bool rereadWorld)
{
    if(!m_runtime->GetFileScene().HasDocument())
    {
        return false;
    }

    if(rereadWorld)
    {
        ReadEnvironmentWorld();
    }

    // 8g-2: the settings header (the registry's LevelSettings), read every Editor frame.
    const auto settings = m_runtime->GetSceneSettings();
    const SceneDocument& document = *settings;
    auto& scene = m_runtime->GetViewSettings();

    // Resolution input: the environment fields only (never the objects), with the live sky and exposure of overridden groups
    // (they are edited in the runtime Scene until saved). This runs every Editor frame, so the member input is reassigned,
    // reusing its string capacity, rather than rebuilt.
    SceneDocument& input = m_environmentInput;
    input.kind = document.kind;
    input.id = document.id;
    input.name = document.name;
    input.owningWorld = document.owningWorld;
    input.environmentOverrides = document.environmentOverrides;
    // Physical sky S0: the sky type and physical sky are edited in the document (the Sky window), so the document's are live.
    input.skyType = document.skyType;
    input.physicalSky = document.physicalSky;
    input.environmentReference = document.environmentOverrides.sky ? scene.GetEnvironmentReference() : document.environmentReference;
    input.lightingSettings = document.lightingSettings;

    if(document.environmentOverrides.sky)
    {
        input.lightingSettings.environmentLuminanceScale = scene.GetLightingSettings().environmentLuminanceScale;
        input.lightingSettings.environmentRotationDegrees = scene.GetLightingSettings().environmentRotationDegrees;
    }

    if(document.environmentOverrides.exposure)
    {
        input.lightingSettings.referenceEV100 = scene.GetLightingSettings().referenceEV100;
    }

    input.environmentalHaze = document.environmentalHaze;
    input.mistRendering = document.mistRendering;
    input.airEnvironment = document.airEnvironment;
    input.airSimulation = document.airSimulation;
    input.weather = document.weather;
    m_effectiveEnvironment = ResolveSceneEnvironment(input, m_environmentWorld ? &*m_environmentWorld : nullptr, m_environmentWorldProblem);

    // Show the effective sky and exposure; overridden groups already show their own live values.
    if(scene.GetEnvironmentReference() != m_effectiveEnvironment.environmentReference)
    {
        scene.SetEnvironmentReference(m_effectiveEnvironment.environmentReference);
    }

    if(!(scene.GetLightingSettings() == m_effectiveEnvironment.lightingSettings))
    {
        scene.SetLightingSettings(m_effectiveEnvironment.lightingSettings);
    }

    return GetEnvironmentRequestReference() != m_publishedEnvironmentReference;
}

SkyType FileBackedDemoScene::GetEffectiveSkyType() const noexcept
{
    if(IsArchiveActivation() && !m_levelSky)
    {
        const auto document = GetSceneSettings();
        return document ? SceneDocumentSkyType(*document) : SkyType::Neutral;
    }

    return EffectiveSkyType(m_levelSky ? *m_levelSky : m_effectiveEnvironment);
}

void FileBackedDemoScene::ShowLevelSky(const EffectiveSceneEnvironment* level)
{
    if(!level)
    {
        m_levelSky.reset();
    }
    else if(!m_levelSky || *m_levelSky != *level)
    {
        m_levelSky = *level;
    }
}

const SceneLightingSettings& FileBackedDemoScene::GetShownLightingSettings() const
{
    return m_levelSky ? m_levelSky->lightingSettings : m_runtime->GetViewSettings().GetLightingSettings();
}

std::optional<PhysicalSkySettings> FileBackedDemoScene::GetEffectivePhysicalSky() const
{
    if(GetEffectiveSkyType() != SkyType::Physical)
    {
        return std::nullopt;
    }

    if(IsArchiveActivation() && !m_levelSky)
    {
        const auto document = GetSceneSettings();
        return document && document->physicalSky ? *document->physicalSky : PhysicalSkySettings{};
    }

    return (m_levelSky ? *m_levelSky : m_effectiveEnvironment).physicalSky.value_or(PhysicalSkySettings{});
}

std::optional<WeatherSettings> FileBackedDemoScene::GetEffectiveWeather() const
{
    if(GetEffectiveSkyType() != SkyType::Physical)
    {
        return std::nullopt;
    }

    if(IsArchiveActivation() && !m_levelSky)
    {
        const auto document = GetSceneSettings();
        return document ? document->weather : std::nullopt;
    }

    return m_levelSky ? std::nullopt : m_effectiveEnvironment.weather;
}

std::string FileBackedDemoScene::GetEnvironmentRequestReference() const
{
    if(GetEffectiveSkyType() != SkyType::Hdri)
    {
        return {};
    }

    return m_levelSky ? m_levelSky->environmentReference : m_runtime->GetViewSettings().GetEnvironmentReference();
}

bool FileBackedDemoScene::GetOverride(const SceneEnvironmentOverrides& overrides, EnvironmentGroup group)
{
    switch(group)
    {
    case EnvironmentGroup::Sky:
        return overrides.sky;
    case EnvironmentGroup::Exposure:
        return overrides.exposure;
    case EnvironmentGroup::Haze:
        return overrides.haze;
    case EnvironmentGroup::Mist:
        return overrides.mist;
    case EnvironmentGroup::AirEnvironment:
        return overrides.airEnvironment;
    case EnvironmentGroup::Wind:
        return overrides.wind;
    }

    return false;
}

bool FileBackedDemoScene::SetEnvironmentOverride(EnvironmentGroup group, bool enabled, std::string* errorMessage)
{
    if(!m_initialized || m_archiveScene || !m_runtime->GetFileScene().HasDocument() ||
        m_runtime->GetSceneSettings()->kind != SceneKind::Local)
    {
        if(errorMessage)
        {
            *errorMessage = "Environment overrides belong to an open, editable Local Level.";
        }

        return false;
    }

    const auto settings = m_runtime->GetSceneSettings();

    if(GetOverride(settings->environmentOverrides, group) == enabled)
    {
        return true;
    }

    auto& scene = m_runtime->GetViewSettings();
    auto lighting = scene.GetLightingSettings();

    // Sky and exposure live in the runtime Scene while edited: keep the Local Level's own values either way. The runtime Scene
    // changes here; the settings edit (8g-2: registry first, then the document) only writes header fields.
    if(enabled && group == EnvironmentGroup::Sky)
    {
        scene.SetEnvironmentReference(settings->environmentReference);
        lighting.environmentLuminanceScale = settings->lightingSettings.environmentLuminanceScale;
        lighting.environmentRotationDegrees = settings->lightingSettings.environmentRotationDegrees;
        scene.SetLightingSettings(lighting);
    }
    else if(enabled && group == EnvironmentGroup::Exposure)
    {
        lighting.referenceEV100 = settings->lightingSettings.referenceEV100;
        scene.SetLightingSettings(lighting);
    }

    const std::string environmentReference = scene.GetEnvironmentReference();
    m_runtime->EditSceneSettings("SetEnvironmentOverride", [&](SceneDocument& document)
        {
            switch(group)
            {
            case EnvironmentGroup::Sky:
                if(!enabled)
                {
                    document.environmentReference = environmentReference;
                    document.lightingSettings.environmentLuminanceScale = lighting.environmentLuminanceScale;
                    document.lightingSettings.environmentRotationDegrees = lighting.environmentRotationDegrees;
                }

                document.environmentOverrides.sky = enabled;
                break;
            case EnvironmentGroup::Exposure:
                if(!enabled)
                {
                    document.lightingSettings.referenceEV100 = lighting.referenceEV100;
                }

                document.environmentOverrides.exposure = enabled;
                break;
            case EnvironmentGroup::Haze:
                document.environmentOverrides.haze = enabled;
                break;
            case EnvironmentGroup::Mist:
                document.environmentOverrides.mist = enabled;
                break;
            case EnvironmentGroup::AirEnvironment:
                document.environmentOverrides.airEnvironment = enabled;
                break;
            case EnvironmentGroup::Wind:
                document.environmentOverrides.wind = enabled;
                break;
            }
        }, true);

    RefreshEnvironmentPreview(false);
    return true;
}
