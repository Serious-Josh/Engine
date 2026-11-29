#include "assets/CookedScene.h"
#include "DemoSceneManager.h"

#include "DemoContent/FileBackedDemoScene.h"
#include "Core/Log.h"
#include "assets/AssetRegistrySerializer.h"
#include "assets/ProjectAssetRegistry.h"
#include "Platform/Windows/WindowsWindow.h"
#include "Scene/SceneSerializer.h"

#include <algorithm>
#include <utility>

void DemoSceneManager::SetProjectAssets(
    const std::filesystem::path& root,
    const ProjectAssetRegistry& registry)
{
    m_projectRoot = root;
    m_registry = &registry;
}

void DemoSceneManager::ConfigureProjectAssets(IDemoScene& scene, bool builtin) const
{
    auto* fileScene = dynamic_cast<FileBackedDemoScene*>(&scene);

    if(!fileScene || fileScene->IsArchiveActivation())
    {
        return;
    }

    // ECS phase 9 (9h-6): a built-in scene resolves its assets in the Editor's shipped asset root, never the project's.
    if(builtin)
    {
        fileScene->SetProjectAssets(BuiltinRoot(), m_builtinRegistry);
        fileScene->SetBuiltin(true);
    }
    else if(m_registry)
    {
        fileScene->SetProjectAssets(m_projectRoot, *m_registry);
    }
    else
    {
        return;
    }

    fileScene->SetTextureStreamingEnabled(m_textureStreamingEnabled);
    fileScene->SetMeshCPUCache(m_meshCPUCache);
}

std::filesystem::path DemoSceneManager::BuiltinRoot()
{
    return WindowsWindow::GetExecutableDirectory() / "assets";
}

std::span<const std::string_view> DemoSceneManager::GetAvailableScenes() const
{
    static constexpr std::string_view Names[] = {"Sphere Grid", "Mirror Test"};
    return Names;
}

bool DemoSceneManager::LoadBuiltinDocument(std::string_view sceneName, SceneDocument& document, std::string& error)
{
    const auto names = GetAvailableScenes();

    if(std::ranges::find(names, sceneName) == names.end())
    {
        error = "There is no built-in scene named " + std::string(sceneName) + ".";
        return false;
    }

    if(!m_builtinRegistryLoaded)
    {
        if(!AssetRegistrySerializer::LoadFromFile(BuiltinRoot() / "Assets.registry.json", m_builtinRegistry, &error))
        {
            error = "The built-in asset registry cannot be read: " + error;
            return false;
        }

        m_builtinRegistryLoaded = true;
    }

    // The file name is the scene name without spaces (assets/Scenes/Builtin/SphereGrid.scene).
    std::string file(sceneName);
    std::erase(file, ' ');
    const std::filesystem::path path = BuiltinRoot() / "Scenes" / "Builtin" / (file + ".scene");

    if(!LoadSceneDocument(path, document, &error))
    {
        error = "The built-in scene " + std::string(sceneName) + " cannot be read: " + error;
        return false;
    }

    return true;
}

bool DemoSceneManager::Initialize(
    std::string_view sceneName,
    ID3D12Device* device,
    ResourceUploader& uploader,
    DescriptorHeap& descriptorHeap,
    const Shader* vertexShader,
    const Shader* pixelShader,
    float aspectRatio)
{
    m_aspectRatio = aspectRatio;
    SceneDocument document;
    std::string error;

    if(m_activeScene || !LoadBuiltinDocument(sceneName, document, error))
    {
        Log::Error(m_activeScene ? "A built-in initial scene requires no active scene." : error);
        return false;
    }

    auto scene = std::make_unique<FileBackedDemoScene>(std::move(document));
    ConfigureProjectAssets(*scene, true);

    if(!scene->Initialize(device, uploader, descriptorHeap, vertexShader, pixelShader))
    {
        Log::Error("Failed to initialize the built-in scene " + std::string(sceneName) + ".");
        scene->Shutdown();
        return false;
    }

    scene->SetAspectRatio(aspectRatio);
    m_activeFileName = scene->GetDisplayName();
    m_activeScene = std::move(scene);
    return true;
}

void DemoSceneManager::Shutdown()
{
    CancelFileSceneRequest();
    if (m_activeScene)
    {
        m_activeScene->Shutdown();
        m_activeScene.reset();
    }

    m_activeFileName.clear();

}

bool DemoSceneManager::RequestScene(std::string_view sceneName)
{
    if(HasPendingFileSceneRequest() || m_stagedFileScene)
    {
        Log::Error("A scene change request is already pending.");
        return false;
    }

    SceneDocument document;
    std::string error;

    if(!LoadBuiltinDocument(sceneName, document, error))
    {
        Log::Error(error);
        return false;
    }

    m_requestedUnsavedDocument = std::move(document);
    m_requestedMetadataOnly = true;
    m_requestedBuiltin = true;
    return true;
}

bool DemoSceneManager::HasPendingSceneChange() const
{
    return HasPendingFileSceneRequest();
}

void DemoSceneManager::SetAspectRatio(float aspectRatio)
{
    m_aspectRatio = aspectRatio;

    if (m_activeScene)
    {
        m_activeScene->SetAspectRatio(aspectRatio);
    }

    if (m_stagedFileScene)
    {
        m_stagedFileScene->SetAspectRatio(aspectRatio);
    }
}

IDemoScene& DemoSceneManager::GetActiveScene()
{
    return *m_activeScene;
}

const IDemoScene& DemoSceneManager::GetActiveScene() const
{
    return *m_activeScene;
}

IDemoScene* DemoSceneManager::TryGetActiveScene() noexcept
{
    return m_activeScene.get();
}

const IDemoScene* DemoSceneManager::TryGetActiveScene() const noexcept
{
    return m_activeScene.get();
}



std::string_view DemoSceneManager::GetActiveSceneName() const
{
    return m_activeFileName;
}

namespace
{
    std::string ProjectPathText(const std::filesystem::path& path)
    {
        const auto text = path.u8string();
        return {text.begin(), text.end()};
    }


    bool FailFileRequest(
        std::string* errorMessage,
        const std::string& message)
    {
        if (errorMessage)
        {
            *errorMessage = message;
        }

        return false;
    }
}

bool DemoSceneManager::RequestFileScene(
    const std::filesystem::path& path,
    std::string* errorMessage)
{
    if (HasPendingFileSceneRequest())
    {
        return FailFileRequest(errorMessage, "A scene change request is already pending.");
    }

    if(path.empty() || !path.is_absolute() || !ProjectAssetRegistry::PathsEqual(path.extension(), ".scene"))
    {
        return FailFileRequest(errorMessage, "An absolute .scene file path is required.");
    }

    std::error_code error;

    if (!std::filesystem::is_regular_file(path, error))
    {
        return FailFileRequest(errorMessage, "Scene path is not an accessible regular file: " +
            ProjectPathText(path) + (error ? " (" + error.message() + ")" : ""));
    }

    m_requestedFilePath = path;
    m_requestedMetadataOnly = true;

    if (errorMessage)
    {
        errorMessage->clear();
    }

    return true;
}

bool DemoSceneManager::RequestUnsavedScene(SceneDocument document, std::string* errorMessage)
{
    if (HasPendingFileSceneRequest() || m_stagedFileScene)
    {
        return FailFileRequest(errorMessage, "A scene change request is already pending.");
    }

    if (!m_registry)
    {
        return FailFileRequest(errorMessage, "An unsaved scene requires an active project.");
    }

    m_requestedUnsavedDocument = std::move(document);
    m_requestedMetadataOnly = true;

    if (errorMessage)
    {
        errorMessage->clear();
    }

    return true;
}

// W4: the composite stages exactly as an unsaved document (the same S0 steps and residency); the scene it creates is read-only.
bool DemoSceneManager::RequestCompositeWorld(std::shared_ptr<CompositeWorld> composite, std::string* errorMessage)
{
    if(!composite)
    {
        return FailFileRequest(errorMessage, "No composite World was supplied.");
    }

    if(!RequestUnsavedScene(composite->document, errorMessage))
    {
        return false;
    }

    m_requestedComposite = std::move(composite);
    return true;
}

bool DemoSceneManager::RequestArchiveScene(std::shared_ptr<const CookedScene::ArchiveScene> source, std::string* error)
{
    if(HasPendingFileSceneRequest() || m_stagedFileScene || !source || !source->ValidateReferences(error))
        return FailFileRequest(error,"Archive activation requires a validated source and no pending scene switch.");
    m_requestedArchive = std::move(source); m_requestedMetadataOnly = true;
    return true;
}

bool DemoSceneManager::RequestMetadataOnlyFileScene(const std::filesystem::path& path, std::string* errorMessage)
{
    return RequestFileScene(path, errorMessage);
}

#ifdef _DEBUG
bool DemoSceneManager::RequestSynchronousFileSceneDiagnostic(const std::filesystem::path& path, std::string* errorMessage)
{
    if (!RequestFileScene(path, errorMessage))
    {
        return false;
    }

    m_requestedMetadataOnly = false;
    return true;
}
#endif

bool DemoSceneManager::StageRequestedFileScene(
    ID3D12Device* device,
    ResourceUploader& uploader,
    DescriptorHeap& descriptorHeap,
    const Shader* vertexShader,
    const Shader* pixelShader,
    std::string* errorMessage)
{
    if (!HasPendingFileSceneRequest() || m_stagedFileScene)
    {
        return FailFileRequest(errorMessage, "An unstaged file scene request is required.");
    }

    std::unique_ptr<FileBackedDemoScene> candidate;

    try
    {
        if (m_requestedArchive)
        {
            candidate = std::make_unique<FileBackedDemoScene>(m_requestedArchive);
        }
        else if (m_requestedUnsavedDocument)
        {
            candidate = m_requestedComposite ? std::make_unique<FileBackedDemoScene>(m_requestedComposite) :
                std::make_unique<FileBackedDemoScene>(*m_requestedUnsavedDocument);
        }
        else
        {
            candidate = std::make_unique<FileBackedDemoScene>(m_requestedFilePath);
        }

        ConfigureProjectAssets(*candidate, m_requestedBuiltin);

        bool initialized = false;

#ifdef _DEBUG
        if (!m_requestedMetadataOnly)
        {
            initialized = candidate->InitializeSynchronousDiagnostic(device, uploader, descriptorHeap, vertexShader, pixelShader);
        }
        else
#endif
        {
            initialized = candidate->Initialize(device, uploader, descriptorHeap, vertexShader, pixelShader);
        }

        if(!initialized)
        {
            candidate->Shutdown();
            return FailFileRequest(errorMessage, "Failed to initialize file scene candidate: " +
                ProjectPathText(m_requestedFilePath) + ". See initialization diagnostics.");
        }

        candidate->SetAspectRatio(m_aspectRatio);
        m_stagedFileName = candidate->GetDisplayName();
        m_stagedFileScene = std::move(candidate);
    }
    catch (const std::exception& exception)
    {
        if (candidate)
        {
            candidate->Shutdown();
        }

        return FailFileRequest(errorMessage, exception.what());
    }

    if (errorMessage)
    {
        errorMessage->clear();
    }

    return true;
}

bool DemoSceneManager::AdvanceRequestedFileSceneStaging(
    ID3D12Device* device,
    ResourceUploader& uploader,
    DescriptorHeap& descriptorHeap,
    const Shader* vertexShader,
    const Shader* pixelShader,
    bool& staged,
    std::string* errorMessage)
{
    staged = false;

    if (!HasPendingFileSceneRequest() || m_stagedFileScene)
    {
        return FailFileRequest(errorMessage, "An unstaged file scene request is required.");
    }

#ifdef _DEBUG
    if (!m_requestedMetadataOnly)
    {
        const bool succeeded = StageRequestedFileScene(device, uploader, descriptorHeap, vertexShader, pixelShader, errorMessage);
        staged = succeeded;
        return succeeded;
    }
#endif

    try
    {
        if (!m_stagingFileScene)
        {
            if (m_requestedArchive)
            {
                m_stagingFileScene = std::make_unique<FileBackedDemoScene>(m_requestedArchive);
            }
            else if (m_requestedUnsavedDocument)
            {
                m_stagingFileScene = m_requestedComposite ? std::make_unique<FileBackedDemoScene>(m_requestedComposite) :
                    std::make_unique<FileBackedDemoScene>(*m_requestedUnsavedDocument);
            }
            else
            {
                m_stagingFileScene = std::make_unique<FileBackedDemoScene>(m_requestedFilePath);
            }

            ConfigureProjectAssets(*m_stagingFileScene, m_requestedBuiltin);
            m_stagingFileScene->BeginStagedInitialization(device, uploader, descriptorHeap, vertexShader, pixelShader);
        }

        bool done = false;

        if (!m_stagingFileScene->AdvanceStagedInitialization(done))
        {
            m_stagingFileScene->Shutdown();
            m_stagingFileScene.reset();
            return FailFileRequest(errorMessage, "Failed to initialize file scene candidate: " +
                ProjectPathText(m_requestedFilePath) + ". See initialization diagnostics.");
        }

        if (!done)
        {
            if (errorMessage)
            {
                errorMessage->clear();
            }

            return true;
        }

        m_stagingFileScene->SetAspectRatio(m_aspectRatio);
        m_stagedFileName = m_stagingFileScene->GetDisplayName();
        m_stagedFileScene = std::move(m_stagingFileScene);
        staged = true;
    }
    catch (const std::exception& exception)
    {
        if (m_stagingFileScene)
        {
            m_stagingFileScene->Shutdown();
            m_stagingFileScene.reset();
        }

        return FailFileRequest(errorMessage, exception.what());
    }

    if (errorMessage)
    {
        errorMessage->clear();
    }

    return true;
}

IDemoScene* DemoSceneManager::GetStagedFileScene() noexcept
{
    return m_stagedFileScene.get();
}

const IDemoScene* DemoSceneManager::GetStagedFileScene() const noexcept
{
    return m_stagedFileScene.get();
}

std::string_view DemoSceneManager::GetStagedFileSceneName() const noexcept
{
    return m_stagedFileName;
}

const std::filesystem::path& DemoSceneManager::GetRequestedFileScenePath() const noexcept
{
    return m_requestedFilePath;
}

bool DemoSceneManager::CommitStagedFileScene(std::string* errorMessage)
{
    if (!m_stagedFileScene || !HasPendingFileSceneRequest())
    {
        return FailFileRequest(errorMessage, "No staged file scene is available to commit.");
    }

    if (m_activeScene)
    {
        m_activeScene->Shutdown();
    }

    m_activeScene = std::move(m_stagedFileScene);
    m_activeFileName = std::move(m_stagedFileName);
    m_requestedFilePath.clear();
    m_requestedArchive.reset();
    m_requestedUnsavedDocument.reset();
    m_requestedComposite.reset();
    m_requestedMetadataOnly = false;
    m_requestedBuiltin = false;

    if (errorMessage)
    {
        errorMessage->clear();
    }

    return true;
}

void DemoSceneManager::CancelFileSceneRequest()
{
    if (m_stagedFileScene)
    {
        m_stagedFileScene->Shutdown();
        m_stagedFileScene.reset();
    }

    if (m_stagingFileScene)
    {
        m_stagingFileScene->Shutdown();
        m_stagingFileScene.reset();
    }

    m_stagedFileName.clear();
    m_requestedFilePath.clear();
    m_requestedArchive.reset();
    m_requestedUnsavedDocument.reset();
    m_requestedComposite.reset();
    m_requestedMetadataOnly = false;
    m_requestedBuiltin = false;
}

bool DemoSceneManager::InitializeUnsaved(
    SceneDocument document,
    ID3D12Device* device,
    ResourceUploader& uploader,
    DescriptorHeap& descriptorHeap,
    const Shader* vertexShader,
    const Shader* pixelShader,
    float aspectRatio)
{
    if (!m_registry || m_activeScene)
    {
        Log::Error("An unsaved initial scene requires project assets and no active scene.");
        return false;
    }

    m_aspectRatio = aspectRatio;

    auto scene = std::make_unique<FileBackedDemoScene>(std::move(document));
    ConfigureProjectAssets(*scene, false);

    if (!scene->Initialize(device, uploader, descriptorHeap, vertexShader, pixelShader))
    {
        Log::Error("Failed to initialize the unsaved scene.");
        scene->Shutdown();
        return false;
    }

    scene->SetAspectRatio(aspectRatio);
    m_activeFileName = scene->GetDisplayName();
    m_activeScene = std::move(scene);
    return true;
}

bool DemoSceneManager::InitializeArchive(std::shared_ptr<const CookedScene::ArchiveScene> source, ID3D12Device* device,
    ResourceUploader& uploader, DescriptorHeap& heap, const Shader* vertex, const Shader* pixel, float aspect)
{
    m_aspectRatio=aspect; m_registry=nullptr; m_projectRoot.clear();
    m_activeScene=std::make_unique<FileBackedDemoScene>(std::move(source));
    if(!m_activeScene->Initialize(device,uploader,heap,vertex,pixel)) return false;
    m_activeScene->SetAspectRatio(aspect); return true;
}
