// Asset editor tabs (stage 1): the Editor's side of the tab strip, the asset tabs and the shared material sessions.
// AssetEditorTabs draws the strip; MaterialDetailsPanel is one material's editing session; this file opens, closes,
// restores and draws the tabs, and runs every session's per-frame work.
#include "Editor.h"
#include "Editor/SubstanceEditorPanel.h"

#include "MeshDetailsPanel.h"
#include "DemoContent/DemoSceneManager.h"
#include "DemoContent/FileBackedDemoScene.h"
#include "Project/ProjectManifest.h"
#include "Project/ProjectPaths.h"
#include "assets/ProjectAssetRegistry.h"
#include "Core/Log.h"

#include "Renderer/Renderer.h"

#include "imgui_internal.h"

#include <algorithm>
#include <cstdlib>

namespace
{
    // Ctrl+Tab belongs to the tab strip: ImGui's own window switcher would take it otherwise.
    void ReleaseCtrlTabFromImGui()
    {
        ImGuiContext& context = *ImGui::GetCurrentContext();
        context.ConfigNavWindowingKeyNext = 0;
        context.ConfigNavWindowingKeyPrev = 0;
    }

    const char* TabTypeName(AssetEditorTabKind kind)
    {
        return kind == AssetEditorTabKind::Material ? "material" : kind == AssetEditorTabKind::Substance ? "substance" : "mesh";
    }

    void BeginFixedPanel(const char* name, const EditorWorkspaceRect& rectangle, ImGuiWindowFlags extraFlags)
    {
        ImGui::SetNextWindowPos(rectangle.position, ImGuiCond_Always);
        ImGui::SetNextWindowSize(rectangle.size, ImGuiCond_Always);
        const ImGuiWindowFlags flags = ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse |
            ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoFocusOnAppearing |
            ImGuiWindowFlags_NoTitleBar | extraFlags;
        ImGui::Begin(name, nullptr, flags);
        EditorWorkspace::KeepCurrentWindowBehindFloatingUI();
    }
}

const std::optional<MaterialPreviewRequest>& Editor::GetMaterialPreviewRequest()
{
    if(AssetEditorTab* tab = m_assetTabs.GetActiveTab())
    {
        if(tab->material && tab->material->IsLoaded())
        {
            return tab->viewport.Compose(tab->material->GetPreviewRequest());
        }

        // A mesh tab previews its mesh with a neutral material, or its selected slot's material (P5-1).
        if(tab->mesh)
        {
            tab->viewport.SetMeshSlot(tab->mesh->GetPreviewSlotIndex());
            return tab->viewport.Compose(tab->mesh->GetPreviewRequest(tab->projectRoot));
        }

        return m_noMaterialPreview;
    }

    return m_inspectorPanel.GetPreviewRequest();
}

// Asset editor stage 2: a Full request only while the active asset tab shows Full. Tabs open in Fast (ENGINE_ASSET_PREVIEW_FULL=1:
// in Full, AssetPreviewTabsOpenInFull), so the Full view runs only once it is picked in the tab's toolbar.
std::optional<AssetPreviewStageRequest> Editor::GetAssetPreviewStageRequest()
{
    AssetEditorTab* tab = m_workspace.IsAssetMode() ? m_assetTabs.GetActiveTab() : nullptr;

    if(!tab || !tab->viewport.IsFullView())
    {
        return std::nullopt;
    }

    AssetPreviewStageRequest request;
    request.projectRoot = tab->projectRoot;
    request.assetReference = tab->id.ToReference();
    request.meshTab = tab->mesh != nullptr;
    request.view = tab->viewport.GetView();
    tab->viewport.FillStageRequest(request);

    if(tab->material)
    {
        if(!tab->material->IsLoaded())
        {
            return std::nullopt;
        }

        request.draft = tab->material->GetWorkingMaterial();
        request.savedBytes = tab->material->GetSavedBytes();
    }
    else if(tab->substance)
    {
        // Matter MP3b: the working substance and the Preview section's emitter.
        if(!tab->substance->IsLoaded())
        {
            return std::nullopt;
        }

        request.substance = tab->substance->GetPreviewRequest();
    }
    else if(!tab->mesh)
    {
        return std::nullopt;
    }

    return request;
}

bool Editor::HasUnsavedAssetEdits() const
{
    if(m_inspectorPanel.HasUnsavedChanges())
    {
        return true;
    }

    return std::any_of(m_assetTabs.GetTabs().begin(), m_assetTabs.GetTabs().end(), [](const auto& tab)
    {
        return (tab->material && tab->material->HasUnsavedChanges()) || (tab->mesh && tab->mesh->HasUnsavedChanges()) ||
            (tab->substance && tab->substance->HasUnsavedChanges());
    });
}

std::string Editor::GetActiveProjectID() const
{
    const ProjectManifest* manifest = m_activeProject ? m_activeProject->GetManifest() : nullptr;

    if(manifest)
    {
        return manifest->GetProjectID().ToString();
    }

    // A project opened without a manifest (the built-in default project) is remembered by its folder.
    return m_activeProject ? "folder:" + m_activeProject->GetPaths().GetRoot().lexically_normal().generic_string() :
        std::string();
}

std::shared_ptr<MaterialDetailsPanel> Editor::FindMaterialSession(const std::filesystem::path& projectRoot,
    const AssetID& id) const
{
    const auto matches = [&](const std::shared_ptr<MaterialDetailsPanel>& session)
    {
        return session && session->IsLoaded() && session->GetRecord() && session->GetRecord()->id == id &&
            session->GetProjectRoot() == projectRoot;
    };

    if(matches(m_inspectorPanel.GetMaterialSession()))
    {
        return m_inspectorPanel.GetMaterialSession();
    }

    for(const auto& tab : m_assetTabs.GetTabs())
    {
        if(matches(tab->material))
        {
            return tab->material;
        }
    }

    return nullptr;
}

bool Editor::OpenAssetTab(const AssetRecord& record, const ProjectPaths& paths, const ProjectAssetRegistry& registry,
    bool showImport, std::string& error)
{
    if(record.type != AssetType::Material && record.type != AssetType::Mesh && record.type != AssetType::Substance)
    {
        error = "Only materials, meshes and substances open in asset tabs.";
        return false;
    }

    const AssetEditorTabKind kind = record.type == AssetType::Material ? AssetEditorTabKind::Material :
        record.type == AssetType::Substance ? AssetEditorTabKind::Substance : AssetEditorTabKind::Mesh;
    const int existing = m_assetTabs.Find(kind, paths.GetRoot(), record.id);

    if(existing >= 0)
    {
        m_assetTabs.Activate(existing);
        AssetEditorTab& tab = *m_assetTabs.GetTabs()[existing];

        if(tab.mesh && showImport)
        {
            tab.mesh->ShowImport();
        }

        return true;
    }

    auto tab = std::make_unique<AssetEditorTab>(kind, record.id);
    tab->projectRoot = paths.GetRoot();
    tab->name = record.relativePath.stem().string();

    if(kind == AssetEditorTabKind::Material)
    {
        // AE4: the Inspector may already edit this material; the tab shares its session (one working copy).
        std::shared_ptr<MaterialDetailsPanel> session = FindMaterialSession(paths.GetRoot(), record.id);

        if(!session)
        {
            session = std::make_shared<MaterialDetailsPanel>();
            session->SetServices(m_materialServices);

            if(!session->Load(record, paths, registry))
            {
                error = session->GetStatus();
                return false;
            }
        }

        session->AddTabReference();
        tab->material = std::move(session);
    }
    else if(kind == AssetEditorTabKind::Substance)
    {
        tab->substance = std::make_unique<SubstanceEditorPanel>();

        if(!tab->substance->Load(record, paths, error))
        {
            return false;
        }

        // Matter MP3b: the studio view (always Full: the particles need the engine's renderer).
        tab->viewport.MakeInteractiveSubstance();
    }
    else
    {
        tab->mesh = std::make_unique<MeshDetailsPanel>();

        if(!tab->mesh->Load(record, paths, registry, error))
        {
            return false;
        }

        // Validated against the registry and project of the drop's frame (the panel draws within it).
        tab->mesh->SetMaterialDropValidator([this](const MaterialDragPayload& payload, std::string& dropError)
            -> std::optional<AssetRecord>
        {
            if(!m_assetTabsPaths || !m_assetTabsRegistry)
            {
                dropError = "No project is open.";
                return std::nullopt;
            }

            return m_assetBrowser.ValidateMaterialDrag(payload, *m_assetTabsPaths, *m_assetTabsRegistry, dropError);
        });

        if(showImport)
        {
            tab->mesh->ShowImport();
        }
    }

    m_assetTabs.Activate(m_assetTabs.Add(std::move(tab)));
    return true;
}

void Editor::RequestCloseAssetTab(int index)
{
    if(index < 0 || index >= static_cast<int>(m_assetTabs.GetTabs().size()) ||
        m_materialLeaveAction != MaterialLeaveAction::None)
    {
        return;
    }

    AssetEditorTab& tab = *m_assetTabs.GetTabs()[index];

    // The Inspector keeps a session it shares: closing the tab then loses nothing.
    const bool inspectorKeeps = tab.material && m_inspectorPanel.GetMaterialSession() == tab.material;

    if(tab.substance && tab.substance->HasUnsavedChanges())
    {
        // Matter MP0: a substance tab closes once its changes are saved or reverted.
        m_assetTabs.Activate(index);
        ReportLifecycleMessage("Save or revert " + tab.name + " before closing its tab.");
        return;
    }

    if(tab.material && tab.material->HasUnsavedChanges() && !inspectorKeeps)
    {
        m_leaveSession = tab.material;
        m_leaveTab = &tab;
        m_materialLeaveAction = MaterialLeaveAction::CloseTab;
        return;
    }

    CloseAssetTab(&tab);
}

void Editor::CloseAssetTab(const AssetEditorTab* tab)
{
    auto& tabs = m_assetTabs.GetTabs();

    for(size_t index = 0; index < tabs.size(); ++index)
    {
        if(tabs[index].get() != tab)
        {
            continue;
        }

        if(tabs[index]->material)
        {
            tabs[index]->material->ReleaseTabReference();
        }

        m_assetTabs.Remove(static_cast<int>(index));
        return;
    }
}

void Editor::SaveFrontmost(IDemoScene& demoScene)
{
    if(m_assetTabs.IsLevelActive())
    {
        if(dynamic_cast<const FileBackedDemoScene*>(&demoScene))
        {
            QueueFileRequest(FileRequest{FileRequestType::Save, {}});
        }

        return;
    }

    AssetEditorTab* tab = m_assetTabs.GetActiveTab();

    if(!tab)
    {
        return;
    }

    if(tab->substance)
    {
        if(tab->substance->HasUnsavedChanges())
        {
            tab->substance->Save();
        }
    }
    else if(tab->material)
    {
        if(tab->material->IsLoaded() && tab->material->HasUnsavedChanges())
        {
            tab->material->RequestSaveNow();
        }
    }

    // A mesh tab saves its slot defaults and Wind/LOD edits as they are made; an Import draft still needs Apply and
    // Reimport, which Ctrl+S does not start.
}

void Editor::HandleAssetTabInput()
{
    ReleaseCtrlTabFromImGui();
    const AssetEditorTabs::StripActions actions = std::exchange(m_tabStripActions, {});
    const bool blocked = m_materialLeaveAction != MaterialLeaveAction::None ||
        ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);

    if(blocked)
    {
        return;
    }

    if(actions.close)
    {
        RequestCloseAssetTab(*actions.close);
    }
    else if(actions.activate)
    {
        m_assetTabs.Activate(*actions.activate);
    }

    const ImGuiIO& io = ImGui::GetIO();

    // Not while the mouse holds a drag (a slider, a splitter): the layout must not change under it.
    if(io.KeyCtrl && !ImGui::IsAnyItemActive())
    {
        if(ImGui::IsKeyPressed(ImGuiKey_Tab, true))
        {
            m_assetTabs.Cycle(io.KeyShift);
        }
        else if(ImGui::IsKeyPressed(ImGuiKey_W, false) && !m_assetTabs.IsLevelActive())
        {
            RequestCloseAssetTab(m_assetTabs.GetActive());
        }
    }
}

void Editor::DrawAssetEditorTabStrip(const DemoSceneManager& sceneManager)
{
    for(const auto& tab : m_assetTabs.GetTabs())
    {
        tab->unsaved = (tab->material && tab->material->HasUnsavedChanges()) ||
            (tab->mesh && (tab->mesh->HasUnsavedChanges() || tab->mesh->HasPendingDraft())) ||
            (tab->substance && tab->substance->HasUnsavedChanges());
    }

    const std::string_view sceneName = sceneManager.GetActiveSceneName();
    const std::string levelName = sceneName.empty() ? std::string("Level") : std::string(sceneName);
    const auto actions = m_assetTabs.DrawStrip(m_workspace.GetTabStrip(), levelName);

    if(actions.activate || actions.close)
    {
        m_tabStripActions = actions;
    }
}

void Editor::UpdateAssetEditorTabs(const ProjectPaths& paths, const ProjectAssetRegistry& registry,
    const EditorIcons& icons)
{
    m_materialServices = {&icons, &m_assetAvailability, m_materialDropRenderer, &m_detailsCategories};
    m_assetTabsPaths = &paths;
    m_assetTabsRegistry = &registry;

    const std::string projectID = GetActiveProjectID();

    if(m_assetTabsProject != paths.GetRoot() || m_assetTabsProjectID != projectID)
    {
        // Another project: its tabs replace this one's (leaving the project already asked about unsaved tabs).
        if(!m_assetTabsProjectID.empty())
        {
            m_assetEditorPreferences = GetAssetEditorPreferences();
        }

        while(!m_assetTabs.GetTabs().empty())
        {
            CloseAssetTab(m_assetTabs.GetTabs().back().get());
        }

        m_assetTabs.Activate(AssetEditorTabs::LevelTab);
        m_assetTabsProject = paths.GetRoot();
        m_assetTabsProjectID = projectID;
        m_inspectorPanel.SetMaterialSessionProvider([this](const AssetRecord& record) -> std::shared_ptr<MaterialDetailsPanel>
        {
            // A material open in a tab lends its session; otherwise the Inspector gets a fresh one.
            const auto root = m_assetTabsProject;
            auto session = FindMaterialSession(root, record.id);

            if(session && session->IsOpenInTab())
            {
                return session;
            }

            auto fresh = std::make_shared<MaterialDetailsPanel>();
            fresh->SetServices(m_materialServices);
            return fresh;
        });

        RestoreAssetTabs(paths, registry);
    }

    // Renames keep the AssetID: a tab follows its asset's new name; a deleted asset's tab closes.
    for(size_t index = 0; index < m_assetTabs.GetTabs().size();)
    {
        AssetEditorTab& tab = *m_assetTabs.GetTabs()[index];
        const AssetRecord* record = registry.Find(tab.id);
        const AssetType expected = tab.kind == AssetEditorTabKind::Material ? AssetType::Material :
            tab.kind == AssetEditorTabKind::Substance ? AssetType::Substance : AssetType::Mesh;

        if(!record || record->type != expected)
        {
            Log::Info("Closed the asset tab of " + tab.name + ": the asset is no longer registered.");
            CloseAssetTab(&tab);
            continue;
        }

        tab.name = record->relativePath.stem().string();

        if(tab.material)
        {
            tab.material->UpdateRecordPath(record->relativePath);
        }

        if(tab.mesh)
        {
            tab.mesh->UpdateRecord(*record);
        }

        if(tab.substance)
        {
            tab.substance->UpdateRecord(*record, paths);
        }

        ++index;
    }

    // Assets in any folder: material sessions outside tabs (the Inspector's) follow a material moved or renamed outside the
    // Editor too; a missing material keeps its last path.
    for(const auto& session : m_materialSessions)
    {
        if(!session || !session->GetRecord())
        {
            continue;
        }

        const AssetRecord& opened = *session->GetRecord();
        const AssetRecord* record = registry.Find(opened.id);

        if(record && record->type == AssetType::Material && record->relativePath != opened.relativePath)
        {
            session->UpdateRecordPath(record->relativePath);
        }
    }

    if(auto request = m_assetBrowser.TakeAssetTabRequest())
    {
        std::string error;

        if(!OpenAssetTab(request->record, paths, registry, request->showImport, error))
        {
            ReportLifecycleMessage("Cannot open " + request->record.relativePath.filename().string() + ": " + error);
        }
    }
}

std::optional<AssetBrowser::MeshImportUnitsRequest> Editor::TakeMeshImportUnitsRequest()
{
    for(const auto& tab : m_assetTabs.GetTabs())
    {
        if(!tab->mesh || !tab->mesh->GetRecord())
        {
            continue;
        }

        if(auto units = tab->mesh->TakeImportRequest())
        {
            return AssetBrowser::MeshImportUnitsRequest{tab->projectRoot, *tab->mesh->GetRecord(), *units};
        }
    }

    return m_assetBrowser.TakeMeshImportUnitsRequest();
}

void Editor::OnMeshImportUnitsCompleted(const AssetID& mesh, const std::string& error)
{
    m_assetBrowser.OnMeshImportUnitsCompleted(error);

    for(const auto& tab : m_assetTabs.GetTabs())
    {
        if(tab->mesh && tab->id == mesh)
        {
            tab->mesh->OnImportCompleted(error);
        }
    }
}

std::optional<MeshDefaultMaterialsRequest> Editor::TakeMeshDefaultMaterialsRequest()
{
    for(const auto& tab : m_assetTabs.GetTabs())
    {
        if(!tab->mesh)
        {
            continue;
        }

        if(auto defaults = tab->mesh->TakeDefaultMaterialsRequest())
        {
            return MeshDefaultMaterialsRequest{tab->projectRoot, tab->id, std::move(*defaults)};
        }
    }

    return std::nullopt;
}

std::optional<MeshDefaultUVTransformsRequest> Editor::TakeMeshDefaultUVTransformsRequest()
{
    for(const auto& tab : m_assetTabs.GetTabs())
    {
        if(!tab->mesh)
        {
            continue;
        }

        if(auto defaults = tab->mesh->TakeDefaultUVTransformsRequest())
        {
            return MeshDefaultUVTransformsRequest{tab->projectRoot, tab->id, std::move(*defaults)};
        }
    }

    return std::nullopt;
}

void Editor::OnMeshDefaultUVTransformsCompleted(const AssetID& mesh, const std::string& error)
{
    for(const auto& tab : m_assetTabs.GetTabs())
    {
        if(tab->mesh && tab->id == mesh)
        {
            tab->mesh->OnDefaultUVTransformsCompleted(error);
        }
    }
}

void Editor::OnMeshDefaultMaterialsCompleted(const AssetID& mesh, const std::string& error)
{
    for(const auto& tab : m_assetTabs.GetTabs())
    {
        if(tab->mesh && tab->id == mesh)
        {
            tab->mesh->OnDefaultMaterialsCompleted(error);
        }
    }
}

void Editor::RestoreAssetTabs(const ProjectPaths& paths, const ProjectAssetRegistry& registry)
{
    // An automated run starts from the level, whatever the person left open.
    if(m_assetTabsProjectID.empty() || std::getenv("ENGINE_NO_ERROR_DIALOGS"))
    {
        return;
    }

    const auto tabs = m_assetEditorPreferences.openTabs.find(m_assetTabsProjectID);

    if(tabs == m_assetEditorPreferences.openTabs.end())
    {
        return;
    }

    for(const AssetEditorTabPreference& entry : tabs->second)
    {
        const auto id = AssetID::ParseReference(entry.asset);
        const AssetRecord* record = id ? registry.Find(*id) : nullptr;
        const AssetType expected = entry.type == "mesh" ? AssetType::Mesh : entry.type == "substance" ? AssetType::Substance :
            AssetType::Material;
        std::string error;

        if(!record || record->type != expected || !OpenAssetTab(*record, paths, registry, false, error))
        {
            Log::Info("An asset tab from the last session was not reopened: " + entry.asset +
                (error.empty() ? std::string(" is no longer registered.") : " (" + error + ")"));
        }
    }

    const auto active = m_assetEditorPreferences.activeTab.find(m_assetTabsProjectID);
    m_assetTabs.Activate(active != m_assetEditorPreferences.activeTab.end() ? active->second - 1 : AssetEditorTabs::LevelTab);
}

AssetEditorPreferences Editor::GetAssetEditorPreferences() const
{
    AssetEditorPreferences preferences = m_assetEditorPreferences;
    preferences.detailsCategories = m_detailsCategories.open;

    if(!m_assetTabsProjectID.empty())
    {
        auto& tabs = preferences.openTabs[m_assetTabsProjectID];
        tabs.clear();

        for(const auto& tab : m_assetTabs.GetTabs())
        {
            tabs.push_back({TabTypeName(tab->kind), tab->id.ToReference()});
        }

        if(tabs.empty())
        {
            preferences.openTabs.erase(m_assetTabsProjectID);
            preferences.activeTab.erase(m_assetTabsProjectID);
        }
        else
        {
            preferences.activeTab[m_assetTabsProjectID] = m_assetTabs.GetActive() + 1;
        }
    }

    return preferences;
}

void Editor::ApplyAssetEditorPreferences(const AssetEditorPreferences& preferences)
{
    m_assetEditorPreferences = preferences;
    m_detailsCategories.open = preferences.detailsCategories;
}

void Editor::DrainMaterialSession(MaterialDetailsPanel& session, IDemoScene& demoScene, bool active)
{
    const auto* fileScene = dynamic_cast<const FileBackedDemoScene*>(&demoScene);

    for(auto& working : session.TakeWorkingMaterialRevisions(active))
    {
        const auto versions = fileScene ? fileScene->GetMaterialVersions(working.projectIdentity, working.assetID) :
            std::nullopt;

        if(versions && !versions->versions.empty())
        {
            m_workingMaterialRevisions.push_back({std::move(working), *versions});
        }
    }

    for(auto& saved : session.TakeSavedMaterialRevisions())
    {
        // Bind the owned receipt to this scene instance, never to an object selection.
        if(fileScene)
        {
            const auto versions = fileScene->GetMaterialVersions(saved.projectIdentity, saved.assetID);

            if(versions && !versions->versions.empty())
            {
                m_savedMaterialRevisions.push_back({std::move(saved), versions->catalogIdentity,
                    fileScene->GetRuntimeIdentity(), demoScene.GetScene().GetStructureRevision()});
            }
        }
    }

    if(const auto savedSource = session.TakeSavedMaterialSource())
    {
        m_assetBrowser.InvalidateMaterialSource(*savedSource);
    }
}

void Editor::ProcessMaterialSessions(IDemoScene& demoScene, const ProjectPaths& paths, const ProjectAssetRegistry& registry,
    bool protectedAction)
{
    // The live sessions: the Inspector's and the tabs' (a shared one once).
    std::vector<std::shared_ptr<MaterialDetailsPanel>> live;
    const auto addLive = [&live](const std::shared_ptr<MaterialDetailsPanel>& session)
    {
        if(session && std::find(live.begin(), live.end(), session) == live.end())
        {
            live.push_back(session);
        }
    };

    addLive(m_inspectorPanel.GetMaterialSession());

    for(const auto& tab : m_assetTabs.GetTabs())
    {
        addLive(tab->material);
    }

    // A session nobody holds any more leaves the scene's working-material state (the Leave revision).
    for(const auto& session : m_materialSessions)
    {
        if(std::find(live.begin(), live.end(), session) == live.end())
        {
            DrainMaterialSession(*session, demoScene, false);
        }
    }

    m_materialSessions = live;
    const auto& inspectorSession = m_inspectorPanel.GetMaterialSession();
    bool heightPrecisionChanged = false;

    for(const auto& session : m_materialSessions)
    {
        session->SetServices(m_materialServices);
        session->Update(paths, registry, protectedAction);
        session->DrawConflictPopup(paths, registry, protectedAction);

        if(session->TakeRefreshRequest() && session->GetRecord() && m_materialLeaveAction == MaterialLeaveAction::None)
        {
            if(session->HasUnsavedChanges())
            {
                m_leaveSession = session;
                m_materialLeaveAction = MaterialLeaveAction::SessionRefresh;
            }
            else
            {
                const AssetRecord record = *session->GetRecord();
                session->Load(record, paths, registry);
            }
        }

        if(session->TakeLocateRequest() && session->GetRecord())
        {
            std::string error;

            if(m_assetBrowser.RevealMaterial(session->GetRecord()->id, paths, registry, error))
            {
                m_workspace.AssetBrowserVisible() = true;
            }
            else
            {
                ReportLifecycleMessage("Cannot locate material: " + error);
            }
        }

        if(const auto height = session->TakeSixteenBitHeightRequest())
        {
            m_inspectorPanel.SwitchHeightTo16Bit(*height, paths, registry);
            heightPrecisionChanged = true;
        }

        const bool inspectorShows = session == inspectorSession && m_workspace.InspectorVisible() &&
            m_inspectorTarget == InspectorTarget::Asset;
        DrainMaterialSession(*session, demoScene, session->IsOpenInTab() || inspectorShows);
    }

    if(heightPrecisionChanged)
    {
        for(const auto& session : m_materialSessions)
        {
            session->InvalidateHeightPrecision();
        }
    }
}

void Editor::DrawActiveAssetTab(const ProjectPaths& paths, const ProjectAssetRegistry& registry,
    const std::optional<MaterialPreviewImage>& materialPreview, bool protectedAction)
{
    AssetEditorTab* tab = m_assetTabs.GetActiveTab();

    if(!tab)
    {
        return;
    }

    const EditorWorkspaceRect& viewport = m_workspace.GetAssetViewport();
    const EditorWorkspaceRect& details = m_workspace.GetAssetDetails();
    const std::string identity = tab->id.ToReference();

    if(protectedAction)
    {
        ImGui::BeginDisabled();
    }

    if(viewport.size.x > 0.0f && viewport.size.y > 0.0f)
    {
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1.0f, 1.0f));
        BeginFixedPanel(("##AssetViewport" + identity).c_str(), viewport, ImGuiWindowFlags_NoScrollbar |
            ImGuiWindowFlags_NoScrollWithMouse);

        AssetPreviewViewport::InteractiveContext context;
        context.renderer = m_materialDropRenderer;
        context.meshTab = tab->mesh != nullptr;
        // The Full image only while it shows this tab's asset as configured; Preparing otherwise.
        AssetPreviewStageStatus fullView = m_assetPreviewStatus;
        const auto request = GetAssetPreviewStageRequest();

        if(fullView.state == AssetPreviewStageStatus::State::Ready &&
            (!request || !(AssetPreviewStageSubject::Of(*request) == fullView.subject)))
        {
            fullView.state = AssetPreviewStageStatus::State::Preparing;
            fullView.imageHandle = 0;
        }

        context.fullView = &fullView;

        // Matter MP3b: a substance tab shows its studio view, with the sprite swatch in the corner.
        if(tab->substance)
        {
            context.substanceTab = true;
            SubstanceEditorPanel* panel = tab->substance.get();
            context.drawCorner = [panel](const ImVec2& corner) { panel->DrawSwatch(corner); };
        }

        if(tab->material)
        {
            const auto summary = tab->material->Summarize();
            context.materialFeatures = summary.features;
            context.materialTextures = summary.textures;
            context.validateMesh = [this, &paths, &registry](const MeshDragPayload& payload, std::string& error)
                -> std::optional<std::string>
            {
                const auto record = m_assetBrowser.ValidateMeshDrag(payload, paths, registry, error);
                return record ? std::optional<std::string>(record->id.ToReference()) : std::nullopt;
            };
        }

        if(tab->mesh && !tab->viewport.IsInteractive())
        {
            tab->viewport.MakeInteractive(tab->id.ToReference());
        }

        tab->viewport.DrawInteractive(materialPreview, context);

        ImGui::End();
        ImGui::PopStyleVar(2);
    }

    if(details.size.x > 0.0f && details.size.y > 0.0f)
    {
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1.0f, 1.0f));
        BeginFixedPanel(("Details##" + identity).c_str(), details, ImGuiWindowFlags_NoScrollbar |
            ImGuiWindowFlags_NoScrollWithMouse);

        if(tab->material)
        {
            if(tab->material->IsLoaded())
            {
                tab->material->Draw(paths, registry, protectedAction);
            }
            else
            {
                ImGui::TextWrapped("%s", tab->material->GetStatus().c_str());
            }
        }
        else if(tab->substance)
        {
            // The Details window itself never scrolls (like the material and mesh panels, which scroll their own child).
            ImGui::BeginChild("##SubstanceDetails", ImVec2(0.0f, 0.0f), false);
            tab->substance->Draw(registry);
            ImGui::EndChild();
        }
        else if(tab->mesh)
        {
            tab->mesh->Draw(paths, registry, protectedAction, m_materialDropRenderer ?
                m_materialDropRenderer->GetMaterialPreviewMeshInfo(tab->viewport.GetView().meshLevel) : nullptr);
        }

        ImGui::End();
        ImGui::PopStyleVar(2);
    }

    if(protectedAction)
    {
        ImGui::EndDisabled();
    }
}
